#include "apple/usbmux_tcp.h"
#include "common/log.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace carplay {

namespace {
constexpr const char* kTag = "usbmux";
constexpr uint32_t kProtoVersion = 0;
constexpr uint32_t kProtoSetup = 2;
constexpr uint32_t kProtoTcp = 6;
constexpr uint32_t kUsbmuxVersion = 2;
constexpr uint32_t kMuxMagic = 0xFEEDFACEu;
constexpr size_t kMuxHdrBytes = 16;
constexpr size_t kVersionMsgBytes = 20;
constexpr size_t kTcpHdrBytes = 20;
constexpr uint16_t kTcpWindow = 512; // matches Iap2UsbMuxHost.kt
constexpr size_t kMaxTcpChunk = 16000;

constexpr uint8_t kTcpFin = 0x01;
constexpr uint8_t kTcpSyn = 0x02;
constexpr uint8_t kTcpRst = 0x04;
constexpr uint8_t kTcpAck = 0x10;
} // namespace

// --- UsbmuxTcpStream ---

UsbmuxTcpStream::UsbmuxTcpStream(UsbmuxHost* host, uint16_t src_port, uint16_t dst_port)
    : host_(host), src_port_(src_port), dst_port_(dst_port) {}

UsbmuxTcpStream::~UsbmuxTcpStream() {
    close();
}

bool UsbmuxTcpStream::wait_connected(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return connected_ || closed_ || rst_;
    });
    return connected_ && !closed_ && !rst_;
}

bool UsbmuxTcpStream::send(const uint8_t* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = std::min(kMaxTcpChunk, len - offset);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (closed_ || !connected_) return false;
        }
        if (!send_segment(kTcpAck, data + offset, chunk)) return false;
        offset += chunk;
    }
    return true;
}

bool UsbmuxTcpStream::send_segment(uint8_t flags, const uint8_t* payload, size_t len) {
    std::lock_guard<std::mutex> tx(host_->tx_mu_);
    uint32_t seq = 0, ack = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        seq = tx_seq_;
        ack = rx_seq_;
    }
    Bytes tcp(kTcpHdrBytes + len, 0);
    write_u16_be(tcp.data() + 0, src_port_);
    write_u16_be(tcp.data() + 2, dst_port_);
    write_u32_be(tcp.data() + 4, seq);
    write_u32_be(tcp.data() + 8, ack);
    tcp[12] = static_cast<uint8_t>((kTcpHdrBytes / 4) << 4);
    tcp[13] = flags;
    write_u16_be(tcp.data() + 14, kTcpWindow);
    if (len > 0) std::memcpy(tcp.data() + kTcpHdrBytes, payload, len);
    if (!host_->send_mux_frame(kProtoTcp, tcp.data(), tcp.size())) return false;
    std::lock_guard<std::mutex> lk(mu_);
    tx_seq_ += static_cast<uint32_t>(len) + ((flags & (kTcpSyn | kTcpFin)) ? 1 : 0);
    return true;
}

int UsbmuxTcpStream::recv(uint8_t* buf, size_t max_len, int timeout_ms) {
    if (max_len == 0) return 0;
    std::unique_lock<std::mutex> lk(mu_);
    if (rx_buf_.empty() && !closed_) {
        if (timeout_ms > 0) {
            cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
                return !rx_buf_.empty() || closed_;
            });
        }
    }
    if (rx_buf_.empty()) {
        return closed_ ? -1 : 0;
    }
    size_t n = std::min(max_len, rx_buf_.size());
    for (size_t i = 0; i < n; ++i) {
        buf[i] = rx_buf_.front();
        rx_buf_.pop_front();
    }
    return static_cast<int>(n);
}

bool UsbmuxTcpStream::recv_exact(uint8_t* buf, size_t len, int timeout_ms) {
    size_t got = 0;
    uint64_t deadline = now_ms() + static_cast<uint64_t>(timeout_ms);
    while (got < len) {
        uint64_t now = now_ms();
        if (now >= deadline) return false;
        int rem = static_cast<int>(deadline - now);
        int rc = recv(buf + got, len - got, rem);
        if (rc < 0) return false;
        if (rc == 0) continue;
        got += static_cast<size_t>(rc);
    }
    return true;
}

void UsbmuxTcpStream::close() {
    bool send_fin = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) return;
        send_fin = connected_ && !rst_;
        closed_ = true;
    }
    cv_.notify_all();
    if (send_fin && host_ && !host_->is_closed()) {
        send_segment(kTcpFin | kTcpAck, nullptr, 0);
    }
    if (host_) host_->remove_stream(src_port_);
}

bool UsbmuxTcpStream::is_closed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return closed_;
}

void UsbmuxTcpStream::force_close() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        closed_ = true;
    }
    cv_.notify_all();
}

void UsbmuxTcpStream::on_tcp_packet(uint8_t flags, uint32_t seq, uint32_t /*ack*/,
                                    const uint8_t* payload, size_t len) {
    bool need_ack = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) return;
        if (flags & kTcpRst) {
            rst_ = true;
            closed_ = true;
            cv_.notify_all();
            return;
        }
        if ((flags & (kTcpSyn | kTcpAck)) == (kTcpSyn | kTcpAck) && !connected_) {
            rx_seq_ = seq + 1;
            connected_ = true;
            need_ack = true;
            cv_.notify_all();
        } else if (connected_) {
            if (len > 0) {
                rx_buf_.insert(rx_buf_.end(), payload, payload + len);
                rx_seq_ = seq + static_cast<uint32_t>(len);
                need_ack = true;
                cv_.notify_all();
            }
            if (flags & kTcpFin) {
                rx_seq_ = seq + static_cast<uint32_t>(len) + 1;
                need_ack = true;
                closed_ = true;
                cv_.notify_all();
            }
        }
    }
    if (need_ack && host_ && !host_->is_closed()) {
        send_segment(kTcpAck, nullptr, 0);
    }
}

// --- UsbmuxHost ---

UsbmuxHost::UsbmuxHost(TxFn tx_fn) : tx_fn_(std::move(tx_fn)) {}

UsbmuxHost::~UsbmuxHost() {
    close();
}

void UsbmuxHost::close() {
    if (closed_.exchange(true)) return;
    std::map<uint16_t, std::shared_ptr<UsbmuxTcpStream>> copy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        copy.swap(streams_);
    }
    for (auto& kv : copy) {
        kv.second->force_close();
    }
    cv_.notify_all();
}

bool UsbmuxHost::handshake(int timeout_ms) {
    uint8_t ver[kVersionMsgBytes] = {0};
    write_u32_be(ver + 0, kProtoVersion);
    write_u32_be(ver + 4, kVersionMsgBytes);
    write_u32_be(ver + 8, kUsbmuxVersion);
    {
        std::lock_guard<std::mutex> lk(tx_mu_);
        if (!tx_fn_ || !tx_fn_(ver, sizeof(ver))) {
            LOGE(kTag, "failed to transmit USBMUX version packet");
            return false;
        }
    }

    std::unique_lock<std::mutex> lk(mu_);
    bool ok = cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return version_ok_ || closed_.load();
    });
    if (!ok || !version_ok_) {
        LOGE(kTag, "timed out waiting for USBMUX version reply");
        return false;
    }
    lk.unlock();

    uint8_t setup_val = 0x07;
    std::lock_guard<std::mutex> tx(tx_mu_);
    if (!send_mux_frame(kProtoSetup, &setup_val, 1)) {
        LOGE(kTag, "failed to send USBMUX setup frame");
        return false;
    }
    LOGI(kTag, "USBMUX v2 handshake complete");
    return true;
}

std::shared_ptr<UsbmuxTcpStream> UsbmuxHost::connect(uint16_t dst_port, int timeout_ms) {
    if (closed_.load()) return nullptr;
    uint16_t src_port = 0;
    std::shared_ptr<UsbmuxTcpStream> stream;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_.load()) return nullptr;
        for (int tries = 0; tries < 60000; ++tries) {
            uint16_t cand = next_src_port_++;
            if (next_src_port_ < 1024) next_src_port_ = 1024;
            if (streams_.find(cand) == streams_.end()) {
                src_port = cand;
                break;
            }
        }
        if (src_port == 0) return nullptr;
        stream = std::shared_ptr<UsbmuxTcpStream>(new UsbmuxTcpStream(this, src_port, dst_port));
        streams_[src_port] = stream;
    }

    if (!stream->send_segment(kTcpSyn, nullptr, 0)) {
        remove_stream(src_port);
        return nullptr;
    }
    if (!stream->wait_connected(timeout_ms)) {
        LOGW(kTag, "USBMUX TCP connect to port %u timed out", dst_port);
        stream->close();
        return nullptr;
    }
    LOGD(kTag, "USBMUX TCP connected src=%u -> dst=%u", src_port, dst_port);
    return stream;
}

void UsbmuxHost::remove_stream(uint16_t src_port) {
    std::lock_guard<std::mutex> lk(mu_);
    streams_.erase(src_port);
}

bool UsbmuxHost::send_mux_frame(uint32_t proto, const uint8_t* payload, size_t len) {
    if (closed_.load()) return false;
    uint16_t seq = 0, ack = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        seq = next_mux_seq_;
        ack = next_mux_ack_;
    }
    Bytes frame(kMuxHdrBytes + len);
    write_u32_be(frame.data() + 0, proto);
    write_u32_be(frame.data() + 4, static_cast<uint32_t>(frame.size()));
    write_u32_be(frame.data() + 8, kMuxMagic);
    write_u16_be(frame.data() + 12, seq);
    write_u16_be(frame.data() + 14, ack);
    if (len > 0) std::memcpy(frame.data() + kMuxHdrBytes, payload, len);

    if (!tx_fn_ || !tx_fn_(frame.data(), frame.size())) return false;
    std::lock_guard<std::mutex> lk(mu_);
    ++next_mux_seq_;
    return true;
}

void UsbmuxHost::on_usb_rx(const uint8_t* data, size_t len) {
    if (closed_.load() || len == 0) return;
    std::vector<Bytes> tcp_packets;
    {
        std::lock_guard<std::mutex> lk(mu_);
        rx_accum_.insert(rx_accum_.end(), data, data + len);
        while (rx_accum_.size() >= kMuxHdrBytes) {
            uint32_t proto = read_u32_be(rx_accum_.data() + 0);
            uint32_t flen = read_u32_be(rx_accum_.data() + 4);
            uint32_t word8 = read_u32_be(rx_accum_.data() + 8);
            if (flen < kMuxHdrBytes || flen > (1u << 20)) {
                LOGW(kTag, "invalid USBMUX frame len=%u, dropping buffer", flen);
                rx_accum_.clear();
                break;
            }
            if (rx_accum_.size() < flen) break;

            next_mux_ack_ = read_u16_be(rx_accum_.data() + 12);
            if (proto == kProtoVersion && flen == kVersionMsgBytes && word8 == kUsbmuxVersion) {
                version_ok_ = true;
                cv_.notify_all();
            } else if (proto == kProtoTcp && flen > kMuxHdrBytes) {
                tcp_packets.emplace_back(rx_accum_.begin() + kMuxHdrBytes, rx_accum_.begin() + flen);
            }
            rx_accum_.erase(rx_accum_.begin(), rx_accum_.begin() + flen);
        }
    }
    for (const auto& pkt : tcp_packets) {
        dispatch_tcp(pkt.data(), pkt.size());
    }
}

void UsbmuxHost::dispatch_tcp(const uint8_t* data, size_t len) {
    if (len < kTcpHdrBytes) return;
    size_t hdr_len = static_cast<size_t>((data[12] >> 4) & 0x0f) * 4;
    if (hdr_len < kTcpHdrBytes || hdr_len > len) return;
    uint16_t dst_port = read_u16_be(data + 2);
    uint32_t seq = read_u32_be(data + 4);
    uint32_t ack = read_u32_be(data + 8);
    uint8_t flags = data[13];

    std::shared_ptr<UsbmuxTcpStream> stream;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = streams_.find(dst_port);
        if (it != streams_.end()) stream = it->second;
    }
    if (stream) {
        stream->on_tcp_packet(flags, seq, ack, data + hdr_len, len - hdr_len);
    }
}

} // namespace carplay
