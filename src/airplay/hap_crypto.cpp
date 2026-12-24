#include "airplay/hap_crypto.h"
#include "common/log.h"
#include "common/tlv8.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "hap-crypto";

constexpr const char* kSrp3072NHex =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74"
    "020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F1437"
    "4FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF05"
    "98DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB"
    "9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183"
    "995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A"
    "85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7AB"
    "F5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D8"
    "7602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E208"
    "E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";

constexpr size_t kSrpNBytes = 384;

std::string make_uuid_lower() {
    uint8_t b[16];
    RAND_bytes(b, sizeof(b));
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    char out[40];
    std::snprintf(out, sizeof(out),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  b[0],b[1],b[2],b[3], b[4],b[5], b[6],b[7], b[8],b[9],
                  b[10],b[11],b[12],b[13],b[14],b[15]);
    return out;
}

Bytes bn_to_bytes(const BIGNUM* bn) {
    int n = BN_num_bytes(bn);
    if (n == 0) return {0};
    Bytes out(static_cast<size_t>(n));
    BN_bn2bin(bn, out.data());
    return out;
}

Bytes bn_pad(const BIGNUM* bn, size_t width) {
    Bytes out(width, 0);
    BN_bn2binpad(bn, out.data(), static_cast<int>(width));
    return out;
}

} // namespace

// --- Primitives ---

Bytes sha512(const std::vector<Bytes>& parts) {
    Bytes digest(SHA512_DIGEST_LENGTH);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr);
    for (const auto& p : parts) {
        if (!p.empty()) EVP_DigestUpdate(ctx, p.data(), p.size());
    }
    unsigned int out_len = 0;
    EVP_DigestFinal_ex(ctx, digest.data(), &out_len);
    EVP_MD_CTX_free(ctx);
    return digest;
}

Bytes hkdf_sha512(const Bytes& ikm, const Bytes& salt, const Bytes& info, size_t out_len) {
    Bytes out(out_len);
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    size_t len = out_len;
    bool ok = ctx &&
              EVP_PKEY_derive_init(ctx) == 1 &&
              EVP_PKEY_CTX_set_hkdf_md(ctx, EVP_sha512()) == 1 &&
              EVP_PKEY_CTX_set1_hkdf_salt(ctx, salt.data(), static_cast<int>(salt.size())) == 1 &&
              EVP_PKEY_CTX_set1_hkdf_key(ctx, ikm.data(), static_cast<int>(ikm.size())) == 1 &&
              EVP_PKEY_CTX_add1_hkdf_info(ctx, info.data(), static_cast<int>(info.size())) == 1 &&
              EVP_PKEY_derive(ctx, out.data(), &len) == 1;
    if (ctx) EVP_PKEY_CTX_free(ctx);
    if (!ok) return {};
    out.resize(len);
    return out;
}

X25519KeyPair x25519_generate() {
    X25519KeyPair kp;
    EVP_PKEY* pkey = nullptr;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
    if (ctx && EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_keygen(ctx, &pkey) == 1) {
        size_t l1 = 32, l2 = 32;
        kp.priv.resize(32);
        kp.pub.resize(32);
        EVP_PKEY_get_raw_private_key(pkey, kp.priv.data(), &l1);
        EVP_PKEY_get_raw_public_key(pkey, kp.pub.data(), &l2);
        EVP_PKEY_free(pkey);
    }
    if (ctx) EVP_PKEY_CTX_free(ctx);
    return kp;
}

Bytes x25519_shared(const Bytes& priv, const Bytes& peer_pub) {
    if (priv.size() != 32 || peer_pub.size() != 32) return {};
    EVP_PKEY* own = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, priv.data(), 32);
    EVP_PKEY* peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peer_pub.data(), 32);
    Bytes shared(32);
    size_t slen = 32;
    bool ok = false;
    if (own && peer) {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(own, nullptr);
        if (ctx && EVP_PKEY_derive_init(ctx) == 1 &&
            EVP_PKEY_derive_set_peer(ctx, peer) == 1 &&
            EVP_PKEY_derive(ctx, shared.data(), &slen) == 1 && slen == 32) {
            ok = true;
        }
        if (ctx) EVP_PKEY_CTX_free(ctx);
    }
    EVP_PKEY_free(peer);
    EVP_PKEY_free(own);
    return ok ? shared : Bytes{};
}

Ed25519KeyPair ed25519_generate() {
    Ed25519KeyPair kp;
    EVP_PKEY* pkey = nullptr;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    if (ctx && EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_keygen(ctx, &pkey) == 1) {
        size_t l1 = 32, l2 = 32;
        kp.priv.resize(32);
        kp.pub.resize(32);
        EVP_PKEY_get_raw_private_key(pkey, kp.priv.data(), &l1);
        EVP_PKEY_get_raw_public_key(pkey, kp.pub.data(), &l2);
        EVP_PKEY_free(pkey);
    }
    if (ctx) EVP_PKEY_CTX_free(ctx);
    return kp;
}

Bytes ed25519_sign(const Bytes& priv32, const Bytes& msg) {
    if (priv32.size() != 32) return {};
    EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, priv32.data(), 32);
    if (!key) return {};
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    Bytes sig(64);
    size_t slen = 64;
    bool ok = ctx &&
              EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
              EVP_DigestSign(ctx, sig.data(), &slen, msg.data(), msg.size()) == 1 &&
              slen == 64;
    if (ctx) EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    return ok ? sig : Bytes{};
}

bool ed25519_verify(const Bytes& pub32, const Bytes& msg, const Bytes& sig64) {
    if (pub32.size() != 32 || sig64.size() != 64) return false;
    EVP_PKEY* key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pub32.data(), 32);
    if (!key) return false;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    bool ok = ctx &&
              EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
              EVP_DigestVerify(ctx, sig64.data(), sig64.size(), msg.data(), msg.size()) == 1;
    if (ctx) EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    return ok;
}

Bytes hap_nonce_label(const char* label8) {
    Bytes n(12, 0);
    std::memcpy(n.data() + 4, label8, std::min<size_t>(8, std::strlen(label8)));
    return n;
}

Bytes hap_nonce_u64(uint64_t counter) {
    Bytes n(12, 0);
    write_u64_le(n.data() + 4, counter);
    return n;
}

Bytes chacha_seal(const Bytes& key32, const Bytes& nonce12, const uint8_t* pt, size_t pt_len,
                  const uint8_t* aad, size_t aad_len) {
    if (key32.size() != 32 || nonce12.size() != 12) return {};
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return {};
    Bytes out(pt_len + 16);
    int len1 = 0, len2 = 0;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx, nullptr, nullptr, key32.data(), nonce12.data()) == 1;
    if (ok && aad && aad_len > 0) {
        int alen = 0;
        ok = EVP_EncryptUpdate(ctx, nullptr, &alen, aad, static_cast<int>(aad_len)) == 1;
    }
    if (ok && pt_len > 0) {
        ok = EVP_EncryptUpdate(ctx, out.data(), &len1, pt, static_cast<int>(pt_len)) == 1;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, out.data() + len1, &len2) == 1 &&
             EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, out.data() + len1 + len2) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return {};
    out.resize(static_cast<size_t>(len1 + len2) + 16);
    return out;
}

std::optional<Bytes> chacha_open(const Bytes& key32, const Bytes& nonce12,
                                 const uint8_t* ct_tag, size_t len,
                                 const uint8_t* aad, size_t aad_len) {
    if (key32.size() != 32 || nonce12.size() != 12 || len < 16) return std::nullopt;
    size_t ct_len = len - 16;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;
    Bytes out(ct_len);
    int len1 = 0, len2 = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx, nullptr, nullptr, key32.data(), nonce12.data()) == 1;
    if (ok && aad && aad_len > 0) {
        int alen = 0;
        ok = EVP_DecryptUpdate(ctx, nullptr, &alen, aad, static_cast<int>(aad_len)) == 1;
    }
    if (ok && ct_len > 0) {
        ok = EVP_DecryptUpdate(ctx, out.data(), &len1, ct_tag, static_cast<int>(ct_len)) == 1;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16,
                                 const_cast<uint8_t*>(ct_tag + ct_len)) == 1 &&
             EVP_DecryptFinal_ex(ctx, out.data() + len1, &len2) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return std::nullopt;
    out.resize(static_cast<size_t>(len1 + len2));
    return out;
}

// --- AirPlayPairingStore ---

bool AirPlayPairingStore::load_or_create(const std::string& state_file) {
    file_path_ = state_file;
    std::ifstream f(state_file);
    if (f) {
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            if (k == "pairingId") identity_.pairing_id = v;
            else if (k == "privateKey") identity_.private_key = hex_decode(v);
            else if (k == "publicKey") identity_.public_key = hex_decode(v);
            else if (k.compare(0, 5, "peer:") == 0) {
                controllers_[k.substr(5)] = hex_decode(v);
            }
        }
    }
    if (identity_.pairing_id.empty() || identity_.private_key.size() != 32 || identity_.public_key.size() != 32) {
        auto kp = ed25519_generate();
        identity_.pairing_id = make_uuid_lower();
        identity_.private_key = std::move(kp.priv);
        identity_.public_key = std::move(kp.pub);
        save();
        LOGI(kTag, "generated new AirPlay Ed25519 identity");
    }
    return identity_.private_key.size() == 32 && identity_.public_key.size() == 32;
}

bool AirPlayPairingStore::save() const {
    if (file_path_.empty()) return true;
    std::string tmp = file_path_ + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    auto write_kv = [&](const std::string& k, const std::string& v) {
        std::string line = k + "=" + v + "\n";
        ssize_t r = ::write(fd, line.data(), line.size());
        (void)r;
    };
    write_kv("pairingId", identity_.pairing_id);
    write_kv("privateKey", hex_encode(identity_.private_key.data(), identity_.private_key.size()));
    write_kv("publicKey", hex_encode(identity_.public_key.data(), identity_.public_key.size()));
    for (const auto& kv : controllers_) {
        write_kv("peer:" + kv.first, hex_encode(kv.second.data(), kv.second.size()));
    }
    ::fsync(fd);
    ::close(fd);
    return ::rename(tmp.c_str(), file_path_.c_str()) == 0;
}

void AirPlayPairingStore::put_controller(const std::string& id, const Bytes& ltpk) {
    std::lock_guard<std::mutex> lk(mu_);
    controllers_[id] = ltpk;
    save();
}

std::optional<Bytes> AirPlayPairingStore::get_controller(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = controllers_.find(id);
    if (it == controllers_.end()) return std::nullopt;
    return it->second;
}

// --- ControlCipher ---

ControlCipher::ControlCipher(Bytes read_key32, Bytes write_key32)
    : read_key_(std::move(read_key32)), write_key_(std::move(write_key32)) {}

Bytes ControlCipher::encrypt(const uint8_t* pt, size_t len) {
    Bytes out;
    size_t off = 0;
    while (off < len) {
        size_t chunk = std::min<size_t>(1024, len - off);
        uint8_t hdr[2];
        write_u16_le(hdr, static_cast<uint16_t>(chunk));
        Bytes nonce = hap_nonce_u64(write_nonce_++);
        Bytes sealed = chacha_seal(write_key_, nonce, pt + off, chunk, hdr, 2);
        append_bytes(out, hdr, 2);
        append_bytes(out, sealed);
        off += chunk;
    }
    return out;
}

bool ControlCipher::decrypt_append(const uint8_t* data, size_t len, Bytes& out_pt) {
    if (len > 0) rx_buf_.insert(rx_buf_.end(), data, data + len);
    while (rx_buf_.size() >= 2) {
        uint16_t clen = read_u16_le(rx_buf_.data());
        size_t frame_len = 2 + static_cast<size_t>(clen) + 16;
        if (rx_buf_.size() < frame_len) break;
        Bytes nonce = hap_nonce_u64(read_nonce_++);
        auto pt = chacha_open(read_key_, nonce, rx_buf_.data() + 2, clen + 16, rx_buf_.data(), 2);
        if (!pt) return false;
        append_bytes(out_pt, *pt);
        rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + frame_len);
    }
    return true;
}

// --- Srp6aServer ---

struct Srp6aServer::Impl {
    BIGNUM* N = nullptr;
    BIGNUM* g = nullptr;
    BIGNUM* k = nullptr;
    BIGNUM* v = nullptr;
    BIGNUM* b = nullptr;
    BIGNUM* B = nullptr;
    BN_CTX* bn_ctx = nullptr;

    ~Impl() {
        BN_free(N); BN_free(g); BN_free(k);
        BN_free(v); BN_free(b); BN_free(B);
        BN_CTX_free(bn_ctx);
    }
};

Srp6aServer::Srp6aServer() : impl_(std::make_unique<Impl>()) {}
Srp6aServer::~Srp6aServer() = default;

bool Srp6aServer::start(const std::string& username, const std::string& password) {
    impl_->bn_ctx = BN_CTX_new();
    BN_hex2bn(&impl_->N, kSrp3072NHex);
    impl_->g = BN_new();
    BN_set_word(impl_->g, 5);

    Bytes k_hash = sha512({bn_to_bytes(impl_->N), bn_pad(impl_->g, kSrpNBytes)});
    impl_->k = BN_bin2bn(k_hash.data(), static_cast<int>(k_hash.size()), nullptr);

    salt_.resize(16);
    RAND_bytes(salt_.data(), 16);
    identifier_ = str_to_bytes(username);
    Bytes colon = {':'};
    Bytes pass = str_to_bytes(password);

    Bytes inner = sha512({identifier_, colon, pass});
    Bytes x_hash = sha512({salt_, inner});
    BIGNUM* x = BN_bin2bn(x_hash.data(), static_cast<int>(x_hash.size()), nullptr);

    impl_->v = BN_new();
    BN_mod_exp(impl_->v, impl_->g, x, impl_->N, impl_->bn_ctx);
    BN_free(x);

    uint8_t b_rand[32];
    RAND_bytes(b_rand, sizeof(b_rand));
    impl_->b = BN_bin2bn(b_rand, sizeof(b_rand), nullptr);

    BIGNUM* kv = BN_new();
    BIGNUM* gb = BN_new();
    impl_->B = BN_new();
    BN_mod_mul(kv, impl_->k, impl_->v, impl_->N, impl_->bn_ctx);
    BN_mod_exp(gb, impl_->g, impl_->b, impl_->N, impl_->bn_ctx);
    BN_mod_add(impl_->B, kv, gb, impl_->N, impl_->bn_ctx);
    BN_free(kv);
    BN_free(gb);

    pub_b_ = bn_pad(impl_->B, kSrpNBytes);
    return true;
}

Srp6aServer::VerifyResult Srp6aServer::verify(const Bytes& client_pub_a, const Bytes& client_proof) const {
    VerifyResult res;
    if (!impl_ || !impl_->N) return res;
    BIGNUM* A = BN_bin2bn(client_pub_a.data(), static_cast<int>(client_pub_a.size()), nullptr);
    BIGNUM* rem = BN_new();
    BN_nnmod(rem, A, impl_->N, impl_->bn_ctx);
    bool zero = BN_is_zero(rem);
    BN_free(rem);
    if (zero) {
        BN_free(A);
        return res;
    }

    Bytes a_pad = bn_pad(A, kSrpNBytes);
    Bytes u_hash = sha512({a_pad, pub_b_});
    BIGNUM* u = BN_bin2bn(u_hash.data(), static_cast<int>(u_hash.size()), nullptr);

    BIGNUM* vu = BN_new();
    BIGNUM* avu = BN_new();
    BIGNUM* S = BN_new();
    BN_mod_exp(vu, impl_->v, u, impl_->N, impl_->bn_ctx);
    BN_mod_mul(avu, A, vu, impl_->N, impl_->bn_ctx);
    BN_mod_exp(S, avu, impl_->b, impl_->N, impl_->bn_ctx);

    Bytes session_key = sha512({bn_pad(S, kSrpNBytes)});

    BN_free(A);
    BN_free(u);
    BN_free(vu);
    BN_free(avu);
    BN_free(S);

    Bytes hn = sha512({bn_to_bytes(impl_->N)});
    Bytes hg = sha512({bn_to_bytes(impl_->g)});
    Bytes hxor(hn.size());
    for (size_t i = 0; i < hn.size(); ++i) hxor[i] = hn[i] ^ hg[i];

    Bytes expected = sha512({hxor, sha512({identifier_}), salt_, a_pad, pub_b_, session_key});
    if (expected != client_proof) return res;

    res.ok = true;
    res.session_key = std::move(session_key);
    res.server_proof = sha512({a_pad, client_proof, res.session_key});
    return res;
}

// --- PairSetup ---

PairSetup::PairSetup(AirPlayPairingStore& store) : store_(store) {}

Bytes PairSetup::err_tlv(uint8_t state) {
    return tlv8_encode({{0x06, {state}}, {0x07, {0x02}}});
}

Bytes PairSetup::handle(const uint8_t* body, size_t len) {
    auto tlv = tlv8_decode(body, len);
    auto st_it = tlv.find(0x06);
    if (st_it == tlv.end() || st_it->second.empty()) return err_tlv(0);
    uint8_t state = st_it->second[0];

    if (state == 1) {
        srp_ = std::make_unique<Srp6aServer>();
        srp_->start("Pair-Setup", "3939");
        return tlv8_encode({
            {0x06, {2}},
            {0x03, srp_->public_key_b()},
            {0x02, srp_->salt()},
        });
    }
    if (state == 3) {
        if (!srp_ || !tlv.count(0x03) || !tlv.count(0x04)) return err_tlv(4);
        auto vr = srp_->verify(tlv[0x03], tlv[0x04]);
        if (!vr.ok) return err_tlv(4);
        session_key_ = std::move(vr.session_key);
        return tlv8_encode({
            {0x06, {4}},
            {0x04, vr.server_proof},
        });
    }
    if (state == 5) {
        if (session_key_.empty() || !tlv.count(0x05)) return err_tlv(6);
        Bytes enc_key = hkdf_sha512(session_key_, str_to_bytes("Pair-Setup-Encrypt-Salt"),
                                    str_to_bytes("Pair-Setup-Encrypt-Info"), 32);
        auto plain = chacha_open(enc_key, hap_nonce_label("PS-Msg05"),
                                 tlv[0x05].data(), tlv[0x05].size());
        if (!plain) return err_tlv(6);
        auto sub = tlv8_decode(*plain);
        if (!sub.count(0x01) || !sub.count(0x03) || !sub.count(0x0a)) return err_tlv(6);

        Bytes ctrl_sign_key = hkdf_sha512(session_key_, str_to_bytes("Pair-Setup-Controller-Sign-Salt"),
                                          str_to_bytes("Pair-Setup-Controller-Sign-Info"), 32);
        Bytes verify_msg;
        append_bytes(verify_msg, ctrl_sign_key);
        append_bytes(verify_msg, sub[0x01]);
        append_bytes(verify_msg, sub[0x03]);
        if (!ed25519_verify(sub[0x03], verify_msg, sub[0x0a])) return err_tlv(6);

        store_.put_controller(bytes_to_str(sub[0x01]), sub[0x03]);

        Bytes acc_id = str_to_bytes(store_.identity().pairing_id);
        Bytes acc_sign_key = hkdf_sha512(session_key_, str_to_bytes("Pair-Setup-Accessory-Sign-Salt"),
                                         str_to_bytes("Pair-Setup-Accessory-Sign-Info"), 32);
        Bytes acc_msg;
        append_bytes(acc_msg, acc_sign_key);
        append_bytes(acc_msg, acc_id);
        append_bytes(acc_msg, store_.identity().public_key);
        Bytes acc_sig = ed25519_sign(store_.identity().private_key, acc_msg);

        Bytes sub_resp = tlv8_encode({
            {0x01, acc_id},
            {0x03, store_.identity().public_key},
            {0x0a, acc_sig},
        });
        Bytes sealed = chacha_seal(enc_key, hap_nonce_label("PS-Msg06"),
                                   sub_resp.data(), sub_resp.size());
        complete_ = true;
        return tlv8_encode({
            {0x06, {6}},
            {0x05, sealed},
        });
    }
    return err_tlv(state);
}

// --- PairVerify ---

PairVerify::PairVerify(const AirPlayPairingStore& store) : store_(store) {}

Bytes PairVerify::err_tlv(uint8_t state) {
    return tlv8_encode({{0x06, {state}}, {0x07, {0x02}}});
}

Bytes PairVerify::handle(const uint8_t* body, size_t len) {
    auto tlv = tlv8_decode(body, len);
    auto st_it = tlv.find(0x06);
    if (st_it == tlv.end() || st_it->second.empty()) return err_tlv(0);
    uint8_t state = st_it->second[0];

    if (state == 1) {
        if (!tlv.count(0x03)) return err_tlv(2);
        client_eph_pub_ = tlv[0x03];
        auto kp = x25519_generate();
        eph_pub_ = kp.pub;
        shared_ = x25519_shared(kp.priv, client_eph_pub_);
        if (shared_.size() != 32) return err_tlv(2);

        enc_key_ = hkdf_sha512(shared_, str_to_bytes("Pair-Verify-Encrypt-Salt"),
                               str_to_bytes("Pair-Verify-Encrypt-Info"), 32);
        Bytes acc_id = str_to_bytes(store_.identity().pairing_id);
        Bytes msg;
        append_bytes(msg, eph_pub_);
        append_bytes(msg, acc_id);
        append_bytes(msg, client_eph_pub_);
        Bytes sig = ed25519_sign(store_.identity().private_key, msg);

        Bytes sub = tlv8_encode({{0x01, acc_id}, {0x0a, sig}});
        Bytes sealed = chacha_seal(enc_key_, hap_nonce_label("PV-Msg02"), sub.data(), sub.size());
        return tlv8_encode({
            {0x06, {2}},
            {0x03, eph_pub_},
            {0x05, sealed},
        });
    }
    if (state == 3) {
        if (enc_key_.empty() || !tlv.count(0x05)) return err_tlv(4);
        auto plain = chacha_open(enc_key_, hap_nonce_label("PV-Msg03"),
                                 tlv[0x05].data(), tlv[0x05].size());
        if (!plain) return err_tlv(4);
        auto sub = tlv8_decode(*plain);
        if (!sub.count(0x01) || !sub.count(0x0a)) return err_tlv(4);

        std::string cid = bytes_to_str(sub[0x01]);
        auto ltpk = store_.get_controller(cid);
        if (!ltpk) {
            LOGW(kTag, "pair-verify from an unknown controller");
            return err_tlv(4);
        }
        Bytes msg;
        append_bytes(msg, client_eph_pub_);
        append_bytes(msg, sub[0x01]);
        append_bytes(msg, eph_pub_);
        if (!ed25519_verify(*ltpk, msg, sub[0x0a])) return err_tlv(4);

        read_key_ = hkdf_sha512(shared_, str_to_bytes("Control-Salt"),
                                str_to_bytes("Control-Write-Encryption-Key"), 32);
        write_key_ = hkdf_sha512(shared_, str_to_bytes("Control-Salt"),
                                 str_to_bytes("Control-Read-Encryption-Key"), 32);
        controller_id_ = cid;
        verified_ = true;
        return tlv8_encode({{0x06, {4}}});
    }
    return err_tlv(state);
}

} // namespace carplay
