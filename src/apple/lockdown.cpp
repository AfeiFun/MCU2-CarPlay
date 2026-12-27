#include "apple/lockdown.h"
#include "common/log.h"
#include "common/plist_xml.h"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "lockdown";
constexpr uint16_t kLockdownPort = 62078;
constexpr const char* kLabel = "TeslaCarPlay";

std::string make_uuid() {
    uint8_t b[16];
    RAND_bytes(b, sizeof(b));
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    char out[40];
    std::snprintf(out, sizeof(out),
                  "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  b[0],b[1],b[2],b[3], b[4],b[5], b[6],b[7], b[8],b[9],
                  b[10],b[11],b[12],b[13],b[14],b[15]);
    return out;
}

std::string pkey_to_pem(EVP_PKEY* key) {
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) return {};
    PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
    char* ptr = nullptr;
    long len = BIO_get_mem_data(bio, &ptr);
    std::string s(ptr, static_cast<size_t>(len));
    BIO_free(bio);
    return s;
}

std::string x509_to_pem(X509* cert) {
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) return {};
    PEM_write_bio_X509(bio, cert);
    char* ptr = nullptr;
    long len = BIO_get_mem_data(bio, &ptr);
    std::string s(ptr, static_cast<size_t>(len));
    BIO_free(bio);
    return s;
}

EVP_PKEY* generate_rsa_2048() {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!ctx) return nullptr;
    EVP_PKEY* pkey = nullptr;
    if (EVP_PKEY_keygen_init(ctx) != 1 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) != 1 ||
        EVP_PKEY_keygen(ctx, &pkey) != 1) {
        pkey = nullptr;
    }
    EVP_PKEY_CTX_free(ctx);
    return pkey;
}

EVP_PKEY* parse_device_pubkey_pem(const std::string& pem) {
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) return nullptr;
    // Try PKCS#1 RSA PUBLIC KEY first, then SubjectPublicKeyInfo PUBLIC KEY
    EVP_PKEY* key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    if (!key) {
        BIO_reset(bio);
        RSA* rsa = PEM_read_bio_RSAPublicKey(bio, nullptr, nullptr, nullptr);
        if (rsa) {
            key = EVP_PKEY_new();
            EVP_PKEY_assign_RSA(key, rsa);
        }
    }
    BIO_free(bio);
    return key;
}

bool add_x509_ext(X509* cert, X509* issuer, int nid, const char* value) {
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, issuer ? issuer : cert, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3ctx, nid, value);
    if (!ext) return false;
    bool ok = (X509_add_ext(cert, ext, -1) == 1);
    X509_EXTENSION_free(ext);
    return ok;
}

X509* sign_cert(EVP_PKEY* subject_key, const char* subject_cn,
                X509* issuer_cert, EVP_PKEY* issuer_key,
                long serial_num, bool is_ca, bool is_device) {
    X509* cert = X509_new();
    if (!cert) return nullptr;
    X509_set_version(cert, 2); // X.509 v3
    ASN1_INTEGER_set(X509_get_serialNumber(cert), serial_num);
    X509_gmtime_adj(X509_getm_notBefore(cert), -86400L);
    X509_gmtime_adj(X509_getm_notAfter(cert), 10L * 365L * 86400L);
    X509_set_pubkey(cert, subject_key);

    X509_NAME* name = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>(subject_cn), -1, -1, 0);
    if (issuer_cert) {
        X509_set_issuer_name(cert, X509_get_subject_name(issuer_cert));
    } else {
        X509_set_issuer_name(cert, name);
    }

    if (is_ca) {
        add_x509_ext(cert, nullptr, NID_basic_constraints, "critical,CA:TRUE");
        add_x509_ext(cert, nullptr, NID_subject_key_identifier, "hash");
    } else {
        add_x509_ext(cert, issuer_cert, NID_basic_constraints, "critical,CA:FALSE");
        add_x509_ext(cert, issuer_cert, NID_subject_key_identifier, "hash");
        if (is_device) {
            add_x509_ext(cert, issuer_cert, NID_key_usage, "critical,digitalSignature,keyEncipherment");
        } else {
            add_x509_ext(cert, issuer_cert, NID_key_usage, "critical,digitalSignature,keyEncipherment");
        }
    }

    if (X509_sign(cert, issuer_key, EVP_sha256()) <= 0) {
        X509_free(cert);
        return nullptr;
    }
    return cert;
}

bool generate_pair_record(const std::string& host_id, const std::string& system_buid,
                          const std::string& wifi_mac, const std::string& device_pub_pem,
                          LockdownPairRecord& out) {
    EVP_PKEY* dev_pub = parse_device_pubkey_pem(device_pub_pem);
    if (!dev_pub) {
        LOGE(kTag, "failed to parse DevicePublicKey PEM");
        return false;
    }
    EVP_PKEY* root_key = generate_rsa_2048();
    EVP_PKEY* host_key = generate_rsa_2048();
    if (!root_key || !host_key) {
        EVP_PKEY_free(dev_pub);
        EVP_PKEY_free(root_key);
        EVP_PKEY_free(host_key);
        return false;
    }

    X509* root_cert = sign_cert(root_key, "CarPlay Root", nullptr, root_key, 1, true, false);
    X509* host_cert = root_cert ? sign_cert(host_key, "CarPlay Host", root_cert, root_key, 2, false, false) : nullptr;
    X509* dev_cert = root_cert ? sign_cert(dev_pub, "Device", root_cert, root_key, 3, false, true) : nullptr;

    bool ok = root_cert && host_cert && dev_cert;
    if (ok) {
        out.host_id = host_id;
        out.system_buid = system_buid;
        out.wifi_mac = wifi_mac;
        out.device_pub_pem = device_pub_pem;
        out.root_key_pem = pkey_to_pem(root_key);
        out.root_cert_pem = x509_to_pem(root_cert);
        out.host_key_pem = pkey_to_pem(host_key);
        out.host_cert_pem = x509_to_pem(host_cert);
        out.device_cert_pem = x509_to_pem(dev_cert);
    }

    X509_free(dev_cert);
    X509_free(host_cert);
    X509_free(root_cert);
    EVP_PKEY_free(host_key);
    EVP_PKEY_free(root_key);
    EVP_PKEY_free(dev_pub);
    return ok && out.valid();
}

} // namespace

// --- LockdownPairRecord persistence (key=hex properties format) ---

bool LockdownPairRecord::save_to_file(const std::string& path) const {
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;

    auto write_kv = [&](const char* k, const std::string& v) {
        std::string line = std::string(k) + "=" + v + "\n";
        ssize_t r = ::write(fd, line.data(), line.size());
        (void)r;
    };
    auto hex_str = [](const std::string& s) {
        return hex_encode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    };
    write_kv("hostId", host_id);
    write_kv("systemBuid", system_buid);
    write_kv("wifiMacAddress", wifi_mac);
    write_kv("devicePublicKey", hex_str(device_pub_pem));
    write_kv("deviceCertificate", hex_str(device_cert_pem));
    write_kv("hostPrivateKey", hex_str(host_key_pem));
    write_kv("hostCertificate", hex_str(host_cert_pem));
    write_kv("rootPrivateKey", hex_str(root_key_pem));
    write_kv("rootCertificate", hex_str(root_cert_pem));
    ::fsync(fd);
    ::close(fd);
    return ::rename(tmp.c_str(), path.c_str()) == 0;
}

std::optional<LockdownPairRecord> LockdownPairRecord::load_from_file(const std::string& path) {
    std::ifstream f(path);
    if (!f) return std::nullopt;
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    auto from_hex = [&](const char* k) -> std::string {
        auto it = kv.find(k);
        if (it == kv.end()) return {};
        return bytes_to_str(hex_decode(it->second));
    };
    LockdownPairRecord r;
    r.host_id = kv["hostId"];
    r.system_buid = kv["systemBuid"];
    r.wifi_mac = kv["wifiMacAddress"];
    r.device_pub_pem = from_hex("devicePublicKey");
    r.device_cert_pem = from_hex("deviceCertificate");
    r.host_key_pem = from_hex("hostPrivateKey");
    r.host_cert_pem = from_hex("hostCertificate");
    r.root_key_pem = from_hex("rootPrivateKey");
    r.root_cert_pem = from_hex("rootCertificate");
    if (!r.valid()) return std::nullopt;
    return r;
}

// --- UsbmuxTlsStream ---

UsbmuxTlsStream::UsbmuxTlsStream(std::shared_ptr<UsbmuxTcpStream> tcp) : tcp_(std::move(tcp)) {}

UsbmuxTlsStream::~UsbmuxTlsStream() {
    close();
}

void UsbmuxTlsStream::close() {
    tls_active_ = false;
    if (ssl_) {
        SSL_free(ssl_); // frees attached rbio_/wbio_
        ssl_ = nullptr;
        rbio_ = nullptr;
        wbio_ = nullptr;
    }
    if (ssl_ctx_) {
        SSL_CTX_free(ssl_ctx_);
        ssl_ctx_ = nullptr;
    }
    if (tcp_) {
        tcp_->close();
    }
}

bool UsbmuxTlsStream::flush_wbio() {
    if (!wbio_ || !tcp_) return false;
    uint8_t buf[16384];
    while (BIO_ctrl_pending(wbio_) > 0) {
        int n = BIO_read(wbio_, buf, sizeof(buf));
        if (n <= 0) break;
        if (!tcp_->send(buf, static_cast<size_t>(n))) return false;
    }
    return true;
}

bool UsbmuxTlsStream::pump_tls_io(int timeout_ms) {
    if (!flush_wbio()) return false;
    uint8_t buf[16384];
    int n = tcp_->recv(buf, sizeof(buf), timeout_ms);
    if (n < 0) return false;
    if (n > 0) {
        BIO_write(rbio_, buf, n);
    }
    return true;
}

bool UsbmuxTlsStream::upgrade_to_tls(const LockdownPairRecord& rec, int timeout_ms) {
    if (!tcp_ || tcp_->is_closed()) return false;
    ssl_ctx_ = SSL_CTX_new(TLS_client_method());
    if (!ssl_ctx_) return false;
    SSL_CTX_set_min_proto_version(ssl_ctx_, TLS1_2_VERSION);
    SSL_CTX_set_verify(ssl_ctx_, SSL_VERIFY_NONE, nullptr);

    // Load Host certificate and private key
    BIO* cbio = BIO_new_mem_buf(rec.host_cert_pem.data(), static_cast<int>(rec.host_cert_pem.size()));
    X509* hcert = cbio ? PEM_read_bio_X509(cbio, nullptr, nullptr, nullptr) : nullptr;
    BIO_free(cbio);

    BIO* kbio = BIO_new_mem_buf(rec.host_key_pem.data(), static_cast<int>(rec.host_key_pem.size()));
    EVP_PKEY* hkey = kbio ? PEM_read_bio_PrivateKey(kbio, nullptr, nullptr, nullptr) : nullptr;
    BIO_free(kbio);

    if (!hcert || !hkey ||
        SSL_CTX_use_certificate(ssl_ctx_, hcert) != 1 ||
        SSL_CTX_use_PrivateKey(ssl_ctx_, hkey) != 1) {
        X509_free(hcert);
        EVP_PKEY_free(hkey);
        LOGE(kTag, "failed to load Lockdown Host cert/key into SSL_CTX");
        return false;
    }
    X509_free(hcert);
    EVP_PKEY_free(hkey);

    ssl_ = SSL_new(ssl_ctx_);
    rbio_ = BIO_new(BIO_s_mem());
    wbio_ = BIO_new(BIO_s_mem());
    SSL_set_bio(ssl_, rbio_, wbio_);
    SSL_set_connect_state(ssl_);

    uint64_t deadline = now_ms() + static_cast<uint64_t>(timeout_ms);
    while (true) {
        int rc = SSL_do_handshake(ssl_);
        if (!flush_wbio()) return false;
        if (rc == 1) {
            tls_active_ = true;
            LOGD(kTag, "TLS handshake succeeded (%s)", SSL_get_version(ssl_));
            return true;
        }
        int err = SSL_get_error(ssl_, rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            uint64_t now = now_ms();
            if (now >= deadline) {
                LOGE(kTag, "TLS handshake timed out");
                return false;
            }
            if (!pump_tls_io(static_cast<int>(std::min<uint64_t>(200, deadline - now)))) {
                return false;
            }
            continue;
        }
        LOGE(kTag, "TLS handshake failed err=%d ssl_err=0x%lx", err, ERR_get_error());
        return false;
    }
}

bool UsbmuxTlsStream::send(const uint8_t* data, size_t len) {
    if (!tcp_ || tcp_->is_closed()) return false;
    if (!tls_active_) return tcp_->send(data, len);
    size_t sent = 0;
    while (sent < len) {
        int rc = SSL_write(ssl_, data + sent, static_cast<int>(len - sent));
        if (!flush_wbio()) return false;
        if (rc > 0) {
            sent += static_cast<size_t>(rc);
            continue;
        }
        int err = SSL_get_error(ssl_, rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            if (!pump_tls_io(500)) return false;
            continue;
        }
        return false;
    }
    return true;
}

int UsbmuxTlsStream::recv(uint8_t* buf, size_t max_len, int timeout_ms) {
    if (!tcp_ || tcp_->is_closed()) return -1;
    if (!tls_active_) return tcp_->recv(buf, max_len, timeout_ms);

    uint64_t deadline = now_ms() + static_cast<uint64_t>(timeout_ms);
    while (true) {
        int rc = SSL_read(ssl_, buf, static_cast<int>(max_len));
        flush_wbio();
        if (rc > 0) return rc;
        int err = SSL_get_error(ssl_, rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            uint64_t now = now_ms();
            if (now >= deadline) return 0;
            if (!pump_tls_io(static_cast<int>(std::min<uint64_t>(200, deadline - now)))) {
                return -1;
            }
            continue;
        }
        return -1;
    }
}

bool UsbmuxTlsStream::recv_exact(uint8_t* buf, size_t len, int timeout_ms) {
    size_t got = 0;
    uint64_t deadline = now_ms() + static_cast<uint64_t>(timeout_ms);
    while (got < len) {
        uint64_t now = now_ms();
        if (now >= deadline) return false;
        int rc = recv(buf + got, len - got, static_cast<int>(deadline - now));
        if (rc < 0) return false;
        if (rc == 0) continue;
        got += static_cast<size_t>(rc);
    }
    return true;
}

// --- LockdownClient ---

namespace {
const std::string kPairPrefix = "lockdown-";
const std::string kPairSuffix = ".properties";
} // namespace

std::string lockdown_phone_id(const std::string& udid) {
    std::string safe_id = udid.empty() ? "default" : udid;
    for (char& c : safe_id) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
    }
    return safe_id;
}

std::string lockdown_pairing_file(const std::string& phone_id) {
    return kPairPrefix + phone_id + kPairSuffix;
}

std::string lockdown_phone_id_from_file(const std::string& file_name) {
    if (file_name.size() <= kPairPrefix.size() + kPairSuffix.size() ||
        file_name.compare(0, kPairPrefix.size(), kPairPrefix) != 0 ||
        file_name.compare(file_name.size() - kPairSuffix.size(), kPairSuffix.size(), kPairSuffix) != 0) {
        return {};
    }
    return file_name.substr(kPairPrefix.size(),
                            file_name.size() - kPairPrefix.size() - kPairSuffix.size());
}

LockdownClient::LockdownClient(UsbmuxHost& mux, std::string pairings_dir, StatusCb on_status)
    : mux_(mux), pairings_dir_(std::move(pairings_dir)), on_status_(std::move(on_status)) {}

std::optional<PlistValue> LockdownClient::request(UsbmuxTlsStream& ch, const PlistValue& req, int timeout_ms) {
    std::string xml = plist_xml_encode(req);
    Bytes frame(4 + xml.size());
    write_u32_be(frame.data(), static_cast<uint32_t>(xml.size()));
    std::memcpy(frame.data() + 4, xml.data(), xml.size());
    if (!ch.send(frame)) return std::nullopt;

    uint8_t len_hdr[4];
    if (!ch.recv_exact(len_hdr, 4, timeout_ms)) return std::nullopt;
    uint32_t resp_len = read_u32_be(len_hdr);
    if (resp_len == 0 || resp_len > 2 * 1024 * 1024) return std::nullopt;
    std::string resp_xml(resp_len, '\0');
    if (!ch.recv_exact(reinterpret_cast<uint8_t*>(&resp_xml[0]), resp_len, timeout_ms)) {
        return std::nullopt;
    }
    return plist_xml_decode(resp_xml);
}

std::optional<LockdownPairRecord> LockdownClient::pair_new(const std::atomic<bool>& cancel_flag) {
    auto tcp = mux_.connect(kLockdownPort, 5000);
    if (!tcp) {
        LOGE(kTag, "cannot connect to lockdownd for pairing");
        return std::nullopt;
    }
    UsbmuxTlsStream ch(tcp);

    std::string host_id = make_uuid();
    std::string system_buid = make_uuid();

    // 1. SetValue(UntrustedHostBUID)
    {
        PlistValue req = PlistValue::make_dict();
        req.set("Label", PlistValue::make_string(kLabel));
        req.set("Request", PlistValue::make_string("SetValue"));
        req.set("Key", PlistValue::make_string("UntrustedHostBUID"));
        req.set("Value", PlistValue::make_string(system_buid));
        request(ch, req, 5000);
    }

    // 2. GetValue(DevicePublicKey)
    std::string dev_pub_pem;
    {
        PlistValue req = PlistValue::make_dict();
        req.set("Label", PlistValue::make_string(kLabel));
        req.set("Request", PlistValue::make_string("GetValue"));
        req.set("Key", PlistValue::make_string("DevicePublicKey"));
        auto resp = request(ch, req, 5000);
        if (!resp || !resp->get("Value") || resp->get("Value")->type != PlistValue::Type::Data) {
            LOGE(kTag, "GetValue(DevicePublicKey) failed");
            return std::nullopt;
        }
        dev_pub_pem = bytes_to_str(resp->get("Value")->data_val);
    }

    // 3. GetValue(WiFiAddress)
    std::string wifi_mac = "00:00:00:00:00:00";
    {
        PlistValue req = PlistValue::make_dict();
        req.set("Label", PlistValue::make_string(kLabel));
        req.set("Request", PlistValue::make_string("GetValue"));
        req.set("Key", PlistValue::make_string("WiFiAddress"));
        auto resp = request(ch, req, 5000);
        if (resp && resp->get("Value")) {
            std::string v = resp->get("Value")->as_string();
            if (!v.empty()) wifi_mac = v;
        }
    }

    // 4. Generate Root / Host / Device RSA-2048 cert chain
    LockdownPairRecord rec;
    if (!generate_pair_record(host_id, system_buid, wifi_mac, dev_pub_pem, rec)) {
        return std::nullopt;
    }

    // 5. Pair loop (waits for user to tap "Trust" on iPhone)
    if (on_status_) on_status_("trust");
    LOGI(kTag, "Pairing with iPhone — please unlock iPhone and tap 'Trust' on screen...");

    uint64_t deadline = now_ms() + 180000ULL;
    while (!cancel_flag.load() && now_ms() < deadline) {
        PlistValue pr = PlistValue::make_dict();
        pr.set("DeviceCertificate", PlistValue::make_data(str_to_bytes(rec.device_cert_pem)));
        pr.set("HostCertificate", PlistValue::make_data(str_to_bytes(rec.host_cert_pem)));
        pr.set("HostID", PlistValue::make_string(rec.host_id));
        pr.set("RootCertificate", PlistValue::make_data(str_to_bytes(rec.root_cert_pem)));
        pr.set("SystemBUID", PlistValue::make_string(rec.system_buid));

        PlistValue opts = PlistValue::make_dict();
        opts.set("ExtendedPairingErrors", PlistValue::make_bool(true));

        PlistValue req = PlistValue::make_dict();
        req.set("Label", PlistValue::make_string(kLabel));
        req.set("ProtocolVersion", PlistValue::make_string("2"));
        req.set("Request", PlistValue::make_string("Pair"));
        req.set("PairRecord", std::move(pr));
        req.set("PairingOptions", std::move(opts));

        auto resp = request(ch, req, 5000);
        if (!resp) {
            LOGW(kTag, "Lockdown Pair request lost connection");
            return std::nullopt;
        }
        const PlistValue* err = resp->get("Error");
        if (!err) {
            LOGI(kTag, "iPhone paired successfully!");
            return rec;
        }
        std::string err_str = err->as_string();
        if (err_str == "PairingDialogResponsePending" || err_str == "PasswordProtected") {
            if (on_status_) on_status_("trust");
            LOGI(kTag, "Lockdown Pair waiting (%s)...", err_str.c_str());
            for (int i = 0; i < 10 && !cancel_flag.load(); ++i) ::usleep(100000);
            continue;
        }
        LOGE(kTag, "Lockdown Pair rejected: %s", err_str.c_str());
        return std::nullopt;
    }
    return std::nullopt;
}

std::shared_ptr<UsbmuxTlsStream> LockdownClient::start_session(
    const LockdownPairRecord& rec, bool& invalid_record)
{
    invalid_record = false;
    auto tcp = mux_.connect(kLockdownPort, 5000);
    if (!tcp) return nullptr;
    auto ch = std::make_shared<UsbmuxTlsStream>(tcp);

    PlistValue req = PlistValue::make_dict();
    req.set("Label", PlistValue::make_string(kLabel));
    req.set("ProtocolVersion", PlistValue::make_string("2"));
    req.set("Request", PlistValue::make_string("StartSession"));
    req.set("HostID", PlistValue::make_string(rec.host_id));
    req.set("SystemBUID", PlistValue::make_string(rec.system_buid));

    auto resp = request(*ch, req, 5000);
    if (!resp) return nullptr;
    if (const PlistValue* err = resp->get("Error")) {
        std::string es = err->as_string();
        LOGW(kTag, "StartSession error: %s", es.c_str());
        if (es.find("InvalidHostID") != std::string::npos ||
            es.find("InvalidPairRecord") != std::string::npos) {
            invalid_record = true;
        }
        return nullptr;
    }

    session_id_ = resp->get("SessionID") ? resp->get("SessionID")->as_string() : std::string();
    if (resp->get("EnableSessionSSL") && resp->get("EnableSessionSSL")->as_bool()) {
        if (!ch->upgrade_to_tls(rec, 10000)) {
            LOGE(kTag, "Lockdown TLS upgrade failed");
            return nullptr;
        }
    }
    return ch;
}

std::optional<CarKitConnection> LockdownClient::try_open_with_record(
    const LockdownPairRecord& rec, bool& invalid_record)
{
    // 1. StartSession
    auto ch = start_session(rec, invalid_record);
    if (!ch) return std::nullopt;

    if (admit_) {
        PlistValue areq = PlistValue::make_dict();
        areq.set("Label", PlistValue::make_string(kLabel));
        areq.set("Request", PlistValue::make_string("GetValue"));
        areq.set("Key", PlistValue::make_string("BluetoothAddress"));
        auto aresp = request(*ch, areq, 5000);
        const PlistValue* value = aresp ? aresp->get("Value") : nullptr;
        if (!value) {
            const PlistValue* err = aresp ? aresp->get("Error") : nullptr;
            LOGW(kTag, "GetValue(BluetoothAddress): %s", err ? err->as_string().c_str() : "no answer");
        }
        refused_ = !admit_(value ? value->as_string() : std::string());
        if (refused_) return std::nullopt;
    }

    // 2. StartService("com.apple.carkit.service")
    PlistValue sreq = PlistValue::make_dict();
    sreq.set("Label", PlistValue::make_string(kLabel));
    sreq.set("Request", PlistValue::make_string("StartService"));
    sreq.set("Service", PlistValue::make_string("com.apple.carkit.service"));

    auto sresp = request(*ch, sreq, 5000);
    if (!sresp) return std::nullopt;
    if (const PlistValue* err = sresp->get("Error")) {
        LOGE(kTag, "StartService(carkit) error: %s", err->as_string().c_str());
        return std::nullopt;
    }
    const PlistValue* port_v = sresp->get("Port");
    if (!port_v) {
        LOGE(kTag, "StartService(carkit) missing Port");
        return std::nullopt;
    }
    uint16_t ck_port = static_cast<uint16_t>(port_v->as_int());
    bool use_ssl = sresp->get("EnableServiceSSL") && sresp->get("EnableServiceSSL")->as_bool();
    LOGI(kTag, "com.apple.carkit.service ready on USBMUX port %u (ssl=%d)", ck_port, use_ssl ? 1 : 0);

    // 3. Connect to carkit port over USBMUX (keeping Lockdown session `ch` open!)
    auto ck_tcp = mux_.connect(ck_port, 5000);
    if (!ck_tcp) return std::nullopt;
    auto ck = std::make_shared<UsbmuxTlsStream>(ck_tcp);
    if (use_ssl) {
        if (!ck->upgrade_to_tls(rec, 10000)) {
            LOGE(kTag, "carkit TLS upgrade failed");
            return std::nullopt;
        }
    }

    CarKitConnection conn;
    conn.lockdown_keepalive = std::move(ch);
    conn.carkit_stream = std::move(ck);
    conn.pair_record = rec;
    return conn;
}

std::optional<CarKitConnection> LockdownClient::open_carkit(
    const std::string& udid, const std::atomic<bool>& cancel_flag, bool may_pair)
{
    refused_ = false;
    ::mkdir(pairings_dir_.c_str(), 0700);
    std::string file_path = pairings_dir_ + "/" + lockdown_pairing_file(lockdown_phone_id(udid));

    auto rec = LockdownPairRecord::load_from_file(file_path);
    if (rec) {
        bool invalid = false;
        auto conn = try_open_with_record(*rec, invalid);
        if (conn) return conn;
        if (refused_ || !invalid || !may_pair) return std::nullopt;
        LOGI(kTag, "stored Lockdown pair record invalid; re-pairing...");
    }
    if (!may_pair) return std::nullopt;

    auto fresh = pair_new(cancel_flag);
    if (!fresh) return std::nullopt;
    if (!fresh->save_to_file(file_path)) {
        LOGW(kTag, "could not persist pair record to %s", file_path.c_str());
    }
    if (on_status_) on_status_("starting");

    bool invalid = false;
    return try_open_with_record(*fresh, invalid);
}

bool LockdownClient::prove_trust(const std::string& udid, const std::atomic<bool>& cancel_flag) {
    ::mkdir(pairings_dir_.c_str(), 0700);
    const std::string file_path = pairings_dir_ + "/" + lockdown_pairing_file(lockdown_phone_id(udid));

    std::shared_ptr<UsbmuxTlsStream> ch;
    bool invalid = false;
    if (auto rec = LockdownPairRecord::load_from_file(file_path)) {
        ch = start_session(*rec, invalid);
        if (!ch && !invalid) return false;
    }
    if (!ch) {
        auto fresh = pair_new(cancel_flag);
        if (!fresh) return false;
        if (!fresh->save_to_file(file_path)) {
            LOGW(kTag, "could not persist pair record to %s", file_path.c_str());
        }
        ch = start_session(*fresh, invalid);
        if (!ch) return false;
    }

    PlistValue lreq = PlistValue::make_dict();
    lreq.set("Label", PlistValue::make_string(kLabel));
    lreq.set("Request", PlistValue::make_string("GetValue"));
    lreq.set("Key", PlistValue::make_string("PasswordProtected"));
    if (auto r = request(*ch, lreq, 2000)) {
        const PlistValue* v = r->get("Value");
        LOGI(kTag, "phone screen is %s", !v ? "?" : v->as_bool() ? "LOCKED (unlock it to mirror)" : "unlocked");
    }

    // The session id is optional here: closing the connection ends the session as well.
    PlistValue req = PlistValue::make_dict();
    req.set("Label", PlistValue::make_string(kLabel));
    req.set("Request", PlistValue::make_string("StopSession"));
    if (!session_id_.empty()) req.set("SessionID", PlistValue::make_string(session_id_));
    request(*ch, req, 2000);
    ch->close();
    return true;
}

} // namespace carplay
