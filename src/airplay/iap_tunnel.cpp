#include "airplay/iap_tunnel.h"
#include "common/log.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace carplay {

namespace {
constexpr const char* kTag = "iaptunnel";
constexpr size_t kPackageHeader = 32; // u32 size (header included) ... u32 message type at 16
constexpr size_t kMaxPackage = 4 * 1024 * 1024;
constexpr size_t kMaxPending = 1024 * 1024;
constexpr uint32_t kTypeComm = 0x636f6d6d; // "comm"
constexpr int kPeerConnectMs = 15000;
} // namespace

IapTunnel::IapTunnel(INetStack& stack, Bytes read_key32, SendFn send)
    : stack_(stack), key_(std::move(read_key32)), send_(std::move(send)) {}

IapTunnel::~IapTunnel() = default; // the session closes it on the I/O thread

uint16_t IapTunnel::open() {
    // The callbacks do not own this object: close() silences them before the session lets go of it.
    server_ = stack_.listen_tcp(0, [this](std::shared_ptr<ITcpConn> c) {
        if (conn_) {
            conn_->set_callbacks(nullptr, nullptr);
            conn_->close_now();
        }
        conn_ = std::move(c);
        cipher_ = std::make_unique<ControlCipher>(key_, Bytes());
        packages_.clear();
        conn_->set_callbacks([this](const uint8_t* data, size_t len) { on_tcp_data(data, len); },
                             [this]() {
                                 conn_.reset();
                                 finish();
                             });
        {
            std::lock_guard<std::mutex> lk(mu_);
            connected_ = true;
        }
        cv_.notify_all();
    });
    return server_ ? server_->local_port() : 0;
}

void IapTunnel::close() {
    finish();
    if (conn_) {
        conn_->set_callbacks(nullptr, nullptr);
        conn_->close_now();
        conn_.reset();
    }
    if (server_) {
        server_->close_now();
        server_.reset();
    }
}

void IapTunnel::finish() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        closed_ = true;
        send_ = nullptr;
    }
    cv_.notify_all();
}

void IapTunnel::on_tcp_data(const uint8_t* data, size_t len) {
    if (!cipher_->decrypt_append(data, len, packages_)) {
        LOGW(kTag, "decrypt failed; no song information for the rest of this session");
        conn_->close_now();
        return;
    }
    size_t off = 0;
    bool ok = true;
    {
        std::lock_guard<std::mutex> lk(mu_);
        while (packages_.size() - off >= kPackageHeader) {
            const uint8_t* p = packages_.data() + off;
            const size_t size = read_u32_be(p);
            if (size < kPackageHeader || size > kMaxPackage) { ok = false; break; }
            if (packages_.size() - off < size) break;
            if (read_u32_be(p + 16) == kTypeComm) append_bytes(rx_, p + kPackageHeader, size - kPackageHeader);
            off += size;
        }
        if (rx_.size() > kMaxPending) ok = false;
    }
    packages_.erase(packages_.begin(), packages_.begin() + static_cast<std::ptrdiff_t>(off));
    cv_.notify_all();
    if (!ok) {
        LOGW(kTag, "unexpected data; no song information for the rest of this session");
        conn_->close_now();
    }
}

int IapTunnel::read(uint8_t* dst, size_t max_len, int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return closed_ || !rx_.empty(); });
    if (rx_.empty()) return closed_ ? -1 : 0;
    const size_t n = std::min(max_len, rx_.size());
    std::memcpy(dst, rx_.data(), n);
    rx_.erase(rx_.begin(), rx_.begin() + static_cast<std::ptrdiff_t>(n));
    return static_cast<int>(n);
}

bool IapTunnel::write(const uint8_t* data, size_t len) {
    SendFn send;
    {
        // The phone opens its connection after it has read our SETUP answer.
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(kPeerConnectMs), [&] { return closed_ || connected_; });
        if (closed_ || !connected_) return false;
        send = send_;
    }
    return send(Bytes(data, data + len));
}

bool IapTunnel::is_closed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return closed_;
}

} // namespace carplay
