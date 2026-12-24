#pragma once

#include "common/bytes.h"
#include "common/log.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace carplay {

// Persistent Ed25519 identity + controller pairing store for AirPlay HAP.
struct AirPlayIdentity {
    std::string pairing_id;   // UUID string
    Bytes private_key;        // 32-byte raw Ed25519 seed
    Bytes public_key;         // 32-byte raw Ed25519 public key
    std::string public_key_hex() const { return hex_encode(public_key.data(), public_key.size()); }
};

class AirPlayPairingStore {
public:
    bool load_or_create(const std::string& state_file);
    bool save() const;

    const AirPlayIdentity& identity() const { return identity_; }
    // Any thread: the wired and the wireless server share one store.
    void put_controller(const std::string& id, const Bytes& ltpk);
    std::optional<Bytes> get_controller(const std::string& id) const;

private:
    std::string file_path_;
    AirPlayIdentity identity_;
    mutable std::mutex mu_; // controllers_ and the file
    std::map<std::string, Bytes> controllers_;
};

// Low-level HAP crypto helpers (OpenSSL 3)
Bytes sha512(const std::vector<Bytes>& parts);
Bytes hkdf_sha512(const Bytes& ikm, const Bytes& salt, const Bytes& info, size_t out_len = 32);

struct X25519KeyPair {
    Bytes priv; // 32B
    Bytes pub;  // 32B
};
X25519KeyPair x25519_generate();
Bytes x25519_shared(const Bytes& priv, const Bytes& peer_pub);

struct Ed25519KeyPair {
    Bytes priv; // 32B
    Bytes pub;  // 32B
};
Ed25519KeyPair ed25519_generate();
Bytes ed25519_sign(const Bytes& priv32, const Bytes& msg);
bool ed25519_verify(const Bytes& pub32, const Bytes& msg, const Bytes& sig64);

// Nonce helpers: 4 zero bytes + 8-byte ASCII label OR 4 zero bytes + u64le counter
Bytes hap_nonce_label(const char* label8);
Bytes hap_nonce_u64(uint64_t counter);

// ChaCha20-Poly1305 AEAD: seal returns ct || tag16; open takes ct || tag16
Bytes chacha_seal(const Bytes& key32, const Bytes& nonce12, const uint8_t* pt, size_t pt_len,
                  const uint8_t* aad = nullptr, size_t aad_len = 0);
std::optional<Bytes> chacha_open(const Bytes& key32, const Bytes& nonce12, const uint8_t* ct_tag, size_t len,
                                 const uint8_t* aad = nullptr, size_t aad_len = 0);

// HAP frame cipher for RTSP control & event channels: [u16le len][ct][16B tag]
class ControlCipher {
public:
    ControlCipher(Bytes read_key32, Bytes write_key32);

    Bytes encrypt(const uint8_t* pt, size_t len);
    Bytes encrypt(const Bytes& pt) { return encrypt(pt.data(), pt.size()); }

    // Feeds encrypted bytes, appends decrypted plaintext to `out_pt`. Returns false on auth failure.
    bool decrypt_append(const uint8_t* data, size_t len, Bytes& out_pt);

private:
    Bytes read_key_;
    Bytes write_key_;
    uint64_t read_nonce_ = 0;
    uint64_t write_nonce_ = 0;
    Bytes rx_buf_;
};

// SRP-6a RFC 5054 3072-bit server for Pair-Setup (PIN "3939")
class Srp6aServer {
public:
    Srp6aServer();
    ~Srp6aServer();
    Srp6aServer(const Srp6aServer&) = delete;
    Srp6aServer& operator=(const Srp6aServer&) = delete;

    bool start(const std::string& username, const std::string& password);
    const Bytes& salt() const { return salt_; }
    const Bytes& public_key_b() const { return pub_b_; }

    struct VerifyResult {
        bool ok = false;
        Bytes session_key;
        Bytes server_proof;
    };
    VerifyResult verify(const Bytes& client_pub_a, const Bytes& client_proof) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Bytes salt_;
    Bytes pub_b_;
    Bytes identifier_;
};

// HAP Pair-Setup responder (M1..M6)
class PairSetup {
public:
    PairSetup(AirPlayPairingStore& store);
    Bytes handle(const uint8_t* body, size_t len);
    bool is_complete() const { return complete_; }

private:
    Bytes err_tlv(uint8_t state);
    AirPlayPairingStore& store_;
    std::unique_ptr<Srp6aServer> srp_;
    Bytes session_key_;
    bool complete_ = false;
};

// HAP Pair-Verify responder (M1..M4)
class PairVerify {
public:
    PairVerify(const AirPlayPairingStore& store);
    Bytes handle(const uint8_t* body, size_t len);
    bool is_verified() const { return verified_; }
    const Bytes& shared_secret() const { return shared_; }
    const Bytes& read_key() const { return read_key_; }
    const Bytes& write_key() const { return write_key_; }
    const std::string& controller_id() const { return controller_id_; }

private:
    Bytes err_tlv(uint8_t state);
    const AirPlayPairingStore& store_;
    Bytes eph_pub_;
    Bytes client_eph_pub_;
    Bytes shared_;
    Bytes enc_key_;
    Bytes read_key_;
    Bytes write_key_;
    std::string controller_id_;
    bool verified_ = false;
};

} // namespace carplay
