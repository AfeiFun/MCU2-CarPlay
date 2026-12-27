#pragma once

#include "apple/iap2_stream.h"
#include "apple/usbmux_tcp.h"
#include "common/bplist.h"
#include "common/bytes.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>

typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct bio_st BIO;

namespace carplay {

struct LockdownPairRecord {
    std::string host_id;
    std::string system_buid;
    std::string wifi_mac;
    std::string device_pub_pem;
    std::string device_cert_pem;
    std::string host_key_pem;
    std::string host_cert_pem;
    std::string root_key_pem;
    std::string root_cert_pem;

    bool valid() const {
        return !host_id.empty() && !system_buid.empty() &&
               !host_key_pem.empty() && !host_cert_pem.empty() &&
               !root_cert_pem.empty() && !device_cert_pem.empty();
    }

    bool save_to_file(const std::string& path) const;
    static std::optional<LockdownPairRecord> load_from_file(const std::string& path);
};

// Pairing file naming, shared with the paired-phone list: "lockdown-<phone id>.properties".
std::string lockdown_phone_id(const std::string& udid);
std::string lockdown_pairing_file(const std::string& phone_id);
std::string lockdown_phone_id_from_file(const std::string& file_name); // "" if not a pairing file

// TLS-capable byte stream over a UsbmuxTcpStream (using OpenSSL memory BIOs).
class UsbmuxTlsStream : public IByteStream {
public:
    explicit UsbmuxTlsStream(std::shared_ptr<UsbmuxTcpStream> tcp);
    ~UsbmuxTlsStream() override;

    bool upgrade_to_tls(const LockdownPairRecord& rec, int timeout_ms = 10000);
    bool send(const uint8_t* data, size_t len);
    bool send(const Bytes& data) { return send(data.data(), data.size()); }
    int recv(uint8_t* buf, size_t max_len, int timeout_ms);
    bool recv_exact(uint8_t* buf, size_t len, int timeout_ms);
    void close();
    // IByteStream
    int read(uint8_t* dst, size_t max_len, int timeout_ms) override { return recv(dst, max_len, timeout_ms); }
    bool write(const uint8_t* data, size_t len) override { return send(data, len); }
    bool is_closed() const override { return !tcp_ || tcp_->is_closed(); }

private:
    bool pump_tls_io(int timeout_ms);
    bool flush_wbio();

    std::shared_ptr<UsbmuxTcpStream> tcp_;
    SSL_CTX* ssl_ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    BIO* rbio_ = nullptr;
    BIO* wbio_ = nullptr;
    bool tls_active_ = false;
};

struct CarKitConnection {
    std::shared_ptr<UsbmuxTlsStream> lockdown_keepalive; // Must remain open for carkit lifetime!
    std::shared_ptr<UsbmuxTlsStream> carkit_stream;
    LockdownPairRecord pair_record;
};

class LockdownClient {
public:
    using StatusCb = std::function<void(const std::string& phase)>;

    explicit LockdownClient(UsbmuxHost& mux, std::string pairings_dir, StatusCb on_status = {});

    // Pairs if needed (retrying on PairingDialogResponsePending until user taps Trust),
    // starts Lockdown TLS session, starts com.apple.carkit.service, and returns live carkit stream.
    // Without `may_pair`, only a pairing the phone already accepts is used.
    std::optional<CarKitConnection> open_carkit(const std::string& udid,
                                                const std::atomic<bool>& cancel_flag,
                                                bool may_pair = true);

    // Starts and stops one trusted Lockdown session, pairing first if needed. The phone keeps the
    // QuickTime (Valeria) interface silent until the host has done this on the current attachment.
    bool prove_trust(const std::string& udid, const std::atomic<bool>& cancel_flag);

    // Asked in a trusted session, before CarPlay is requested, with the phone's Bluetooth address ("" if
    // it does not say). False stops open_carkit there, and refused() tells so.
    using AdmitCb = std::function<bool(const std::string& bt_address)>;
    void set_admit(AdmitCb cb) { admit_ = std::move(cb); }
    bool refused() const { return refused_; }

private:
    std::optional<PlistValue> request(UsbmuxTlsStream& ch, const PlistValue& req, int timeout_ms = 10000);
    std::optional<LockdownPairRecord> pair_new(const std::atomic<bool>& cancel_flag);
    // Lockdown connection with a started (TLS) session, or null.
    std::shared_ptr<UsbmuxTlsStream> start_session(const LockdownPairRecord& rec, bool& invalid_record);
    std::optional<CarKitConnection> try_open_with_record(const LockdownPairRecord& rec,
                                                         bool& invalid_record);

    UsbmuxHost& mux_;
    std::string pairings_dir_;
    StatusCb on_status_;
    AdmitCb admit_;
    bool refused_ = false;
    std::string session_id_;
};

} // namespace carplay
