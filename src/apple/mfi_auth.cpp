#include "apple/mfi_auth.h"
#include "common/log.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>

namespace carplay {

namespace {
constexpr const char* kTag = "mfi-auth";

bool read_file_bytes(const std::string& path, Bytes& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return !out.empty();
}
} // namespace

MfiAuth::~MfiAuth() {
    if (pkey_) {
        EVP_PKEY_free(pkey_);
        pkey_ = nullptr;
    }
}

bool MfiAuth::load(const std::string& cert_path, const std::string& key_path) {
    if (pkey_) {
        EVP_PKEY_free(pkey_);
        pkey_ = nullptr;
    }
    cert_der_.clear();

    if (!read_file_bytes(cert_path, cert_der_)) {
        LOGE(kTag, "failed to read MFi certificate: %s", cert_path.c_str());
        return false;
    }

    Bytes key_bytes;
    if (!read_file_bytes(key_path, key_bytes)) {
        LOGE(kTag, "failed to read MFi private key: %s", key_path.c_str());
        return false;
    }

    // Try DER PKCS#8 first, then PEM fallback
    const unsigned char* p = key_bytes.data();
    pkey_ = d2i_AutoPrivateKey(nullptr, &p, static_cast<long>(key_bytes.size()));
    if (!pkey_) {
        BIO* bio = BIO_new_mem_buf(key_bytes.data(), static_cast<int>(key_bytes.size()));
        if (bio) {
            pkey_ = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
            BIO_free(bio);
        }
    }
    // Zeroize raw key buffer immediately
    OPENSSL_cleanse(key_bytes.data(), key_bytes.size());

    if (!pkey_) {
        LOGE(kTag, "failed to parse MFi private key (PKCS#8 DER/PEM): %s", key_path.c_str());
        cert_der_.clear();
        return false;
    }

    // Self-test raw 32-byte digest sign + verify
    uint8_t test_digest[32];
    for (int i = 0; i < 32; ++i) test_digest[i] = static_cast<uint8_t>(i * 7 + 3);
    Bytes sig = sign_digest(test_digest, sizeof(test_digest));
    if (sig.size() != 64 || !verify_digest(test_digest, sizeof(test_digest), sig)) {
        LOGE(kTag, "MFi key sign/verify self-test FAILED");
        EVP_PKEY_free(pkey_);
        pkey_ = nullptr;
        cert_der_.clear();
        return false;
    }

    LOGI(kTag, "Offline MFi 3.0 loaded: cert=%zu bytes, EC P-256 self-test OK", cert_der_.size());
    return true;
}

Bytes MfiAuth::sign_digest(const uint8_t* digest32, size_t len) const {
    if (!pkey_ || len != 32) return {};
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(pkey_, nullptr);
    if (!ctx) return {};

    Bytes der_sig;
    size_t sig_len = 0;
    bool ok = (EVP_PKEY_sign_init(ctx) == 1) &&
              (EVP_PKEY_sign(ctx, nullptr, &sig_len, digest32, len) == 1);
    if (ok && sig_len > 0) {
        der_sig.resize(sig_len);
        ok = (EVP_PKEY_sign(ctx, der_sig.data(), &sig_len, digest32, len) == 1);
        der_sig.resize(sig_len);
    }
    EVP_PKEY_CTX_free(ctx);
    if (!ok || der_sig.empty()) return {};

    // Convert ASN.1 DER ECDSA_SIG to fixed 64-byte big-endian (r || s)
    const unsigned char* p = der_sig.data();
    ECDSA_SIG* esig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der_sig.size()));
    if (!esig) return {};

    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(esig, &r, &s);

    Bytes raw64(64, 0);
    int rlen = BN_bn2binpad(r, raw64.data(), 32);
    int slen = BN_bn2binpad(s, raw64.data() + 32, 32);
    ECDSA_SIG_free(esig);
    if (rlen != 32 || slen != 32) return {};
    return raw64;
}

bool MfiAuth::verify_digest(const uint8_t* digest32, size_t len, const Bytes& sig64) const {
    if (!pkey_ || len != 32 || sig64.size() != 64) return false;

    ECDSA_SIG* esig = ECDSA_SIG_new();
    if (!esig) return false;
    BIGNUM* r = BN_bin2bn(sig64.data(), 32, nullptr);
    BIGNUM* s = BN_bin2bn(sig64.data() + 32, 32, nullptr);
    if (!r || !s || ECDSA_SIG_set0(esig, r, s) != 1) {
        BN_free(r);
        BN_free(s);
        ECDSA_SIG_free(esig);
        return false;
    }

    int der_len = i2d_ECDSA_SIG(esig, nullptr);
    if (der_len <= 0) {
        ECDSA_SIG_free(esig);
        return false;
    }
    Bytes der(static_cast<size_t>(der_len));
    unsigned char* p = der.data();
    i2d_ECDSA_SIG(esig, &p);
    ECDSA_SIG_free(esig);

    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(pkey_, nullptr);
    if (!ctx) return false;
    bool ok = (EVP_PKEY_verify_init(ctx) == 1) &&
              (EVP_PKEY_verify(ctx, der.data(), der.size(), digest32, len) == 1);
    EVP_PKEY_CTX_free(ctx);
    return ok;
}

Bytes MfiAuth::handle_auth_setup(const uint8_t* req, size_t len) const {
    if (!is_loaded() || len != 33 || req[0] != 0x01) {
        LOGW(kTag, "invalid /auth-setup request len=%zu hdr=0x%02x", len, len > 0 ? req[0] : 0);
        return {};
    }
    const uint8_t* peer_pub = req + 1;

    // 1. Ephemeral X25519 keypair
    EVP_PKEY* own_kp = nullptr;
    EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
    if (!kctx || EVP_PKEY_keygen_init(kctx) != 1 || EVP_PKEY_keygen(kctx, &own_kp) != 1) {
        if (kctx) EVP_PKEY_CTX_free(kctx);
        return {};
    }
    EVP_PKEY_CTX_free(kctx);

    uint8_t own_pub[32] = {0};
    size_t pub_len = sizeof(own_pub);
    EVP_PKEY_get_raw_public_key(own_kp, own_pub, &pub_len);

    // 2. X25519 shared secret
    EVP_PKEY* peer_kp = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peer_pub, 32);
    uint8_t shared[32] = {0};
    size_t shared_len = sizeof(shared);
    bool dh_ok = false;
    if (peer_kp) {
        EVP_PKEY_CTX* dctx = EVP_PKEY_CTX_new(own_kp, nullptr);
        if (dctx && EVP_PKEY_derive_init(dctx) == 1 &&
            EVP_PKEY_derive_set_peer(dctx, peer_kp) == 1 &&
            EVP_PKEY_derive(dctx, shared, &shared_len) == 1 && shared_len == 32) {
            dh_ok = true;
        }
        if (dctx) EVP_PKEY_CTX_free(dctx);
        EVP_PKEY_free(peer_kp);
    }
    EVP_PKEY_free(own_kp);
    if (!dh_ok) return {};

    // 3. AES-128-CTR key/IV = SHA1("AES-KEY" || shared)[0..15], SHA1("AES-IV" || shared)[0..15]
    auto sha1_prefix = [&](const char* label) {
        uint8_t h[SHA_DIGEST_LENGTH];
        Bytes msg;
        append_bytes(msg, reinterpret_cast<const uint8_t*>(label), std::strlen(label));
        append_bytes(msg, shared, 32);
        SHA1(msg.data(), msg.size(), h);
        return Bytes(h, h + 16);
    };
    Bytes aes_key = sha1_prefix("AES-KEY");
    Bytes aes_iv = sha1_prefix("AES-IV");

    // 4. Sign SHA256(own_pub || peer_pub) with offline MFi 3.0 ECDSA P-256
    uint8_t pub_concat[64];
    std::memcpy(pub_concat, own_pub, 32);
    std::memcpy(pub_concat + 32, peer_pub, 32);
    uint8_t digest[32];
    SHA256(pub_concat, 64, digest);

    Bytes sig = sign_digest(digest, 32);
    if (sig.size() != 64) return {};

    // 5. Encrypt signature with AES-128-CTR
    Bytes enc_sig(sig.size());
    int out_len = 0, fin_len = 0;
    EVP_CIPHER_CTX* cctx = EVP_CIPHER_CTX_new();
    bool enc_ok = cctx &&
                  EVP_EncryptInit_ex(cctx, EVP_aes_128_ctr(), nullptr, aes_key.data(), aes_iv.data()) == 1 &&
                  EVP_EncryptUpdate(cctx, enc_sig.data(), &out_len, sig.data(), static_cast<int>(sig.size())) == 1 &&
                  EVP_EncryptFinal_ex(cctx, enc_sig.data() + out_len, &fin_len) == 1;
    if (cctx) EVP_CIPHER_CTX_free(cctx);
    if (!enc_ok) return {};
    enc_sig.resize(static_cast<size_t>(out_len + fin_len));

    // 6. Wire response: [32B own_pub][u32be certLen][cert][u32be encSigLen][encSig]
    Bytes out;
    out.reserve(32 + 4 + cert_der_.size() + 4 + enc_sig.size());
    append_bytes(out, own_pub, 32);
    append_u32_be(out, static_cast<uint32_t>(cert_der_.size()));
    append_bytes(out, cert_der_);
    append_u32_be(out, static_cast<uint32_t>(enc_sig.size()));
    append_bytes(out, enc_sig);
    return out;
}

} // namespace carplay
