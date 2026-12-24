#pragma once

#include "common/bytes.h"

#include <string>

typedef struct evp_pkey_st EVP_PKEY;

namespace carplay {

// Offline MFi 3.0 ECDSA P-256 authenticator (iAP2 0xAA01/0xAA03 + AirPlay /auth-setup MFiSAP).
class MfiAuth {
public:
    MfiAuth() = default;
    ~MfiAuth();

    MfiAuth(const MfiAuth&) = delete;
    MfiAuth& operator=(const MfiAuth&) = delete;

    // Loads DER/PEM certificate.p7b and DER/PEM PKCS#8 EC P-256 identity.pk8, and runs sign/verify self-test.
    bool load(const std::string& cert_path, const std::string& key_path);
    bool is_loaded() const { return pkey_ != nullptr && !cert_der_.empty(); }

    const Bytes& certificate() const { return cert_der_; }

    // Raw ECDSA P-256 signature over an already-computed 32-byte digest (NO double-hashing!).
    // Returns 64-byte big-endian (r || s), or empty on error.
    Bytes sign_digest(const uint8_t* digest32, size_t len) const;
    bool verify_digest(const uint8_t* digest32, size_t len, const Bytes& sig64) const;

    // AirPlay POST /auth-setup handler:
    // Input:  [0x01][32B peerX25519Pub]
    // Output: [32B ownX25519Pub][u32be certLen][cert][u32be encSigLen][AES-128-CTR(sig)]
    Bytes handle_auth_setup(const uint8_t* req, size_t len) const;

private:
    EVP_PKEY* pkey_ = nullptr;
    Bytes cert_der_;
};

} // namespace carplay
