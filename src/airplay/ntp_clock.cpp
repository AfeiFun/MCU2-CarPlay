#include "airplay/ntp_clock.h"
#include "common/bytes.h"
#include "common/log.h"

#include <cmath>
#include <cstring>
#include <ctime>

namespace carplay {

namespace {
constexpr uint8_t kPtRequest = 210;
constexpr uint8_t kPtResponse = 211;
constexpr size_t kNtpBytes = 32;
constexpr uint64_t kNtpEpochOffset = 2208988800ULL;

uint64_t wall_ntp64() {
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t sec = static_cast<uint64_t>(ts.tv_sec) + kNtpEpochOffset;
    uint64_t frac = (static_cast<uint64_t>(ts.tv_nsec) << 32) / 1000000000ULL;
    return (sec << 32) | (frac & 0xffffffffULL);
}

uint64_t ntp_from_ns(uint64_t total_ns) {
    uint64_t sec = total_ns / 1000000000ULL;
    uint64_t rem = total_ns % 1000000000ULL;
    uint64_t frac = (rem << 32) / 1000000000ULL;
    return (sec << 32) | (frac & 0xffffffffULL);
}
} // namespace

NtpClock::NtpClock(INetStack& stack) : stack_(stack) {
    uint64_t wall = wall_ntp64();
    uint64_t wall_sec = wall >> 32;
    uint64_t wall_ns = wall_sec * 1000000000ULL +
                       (((wall & 0xffffffffULL) * 1000000000ULL) >> 32);
    clock_offset_ns_ = static_cast<int64_t>(wall_ns) - static_cast<int64_t>(now_ns());
}

NtpClock::~NtpClock() {
    close();
}

uint16_t NtpClock::open() {
    close();
    sock_ = stack_.bind_udp(0, [this](const Ip6Endpoint& from, const uint8_t* data, size_t len) {
        on_udp_rx(from, data, len);
    });
    return sock_ ? sock_->local_port() : 0;
}

void NtpClock::start_peer(const Ip6Endpoint& peer) {
    peer_ = peer;
    has_peer_ = (peer.port > 0);
    last_tx_ms_ = 0;
}

void NtpClock::close() {
    has_peer_ = false;
    if (sock_) {
        sock_->close_now();
        sock_.reset();
    }
}

uint64_t NtpClock::synced_ntp() const {
    std::lock_guard<std::mutex> lk(mu_);
    int64_t adj = static_cast<int64_t>(now_ns()) + clock_offset_ns_;
    if (adj < 0) adj = 0;
    return ntp_from_ns(static_cast<uint64_t>(adj));
}

void NtpClock::poll_send(uint64_t now) {
    if (!has_peer_ || !sock_) return;
    if (last_tx_ms_ == 0 || now - last_tx_ms_ >= 1000) {
        last_tx_ms_ = now;
        send_request();
    }
}

void NtpClock::send_request() {
    if (!sock_ || !has_peer_) return;
    uint8_t pkt[kNtpBytes] = {0};
    pkt[0] = 0x80;
    pkt[1] = kPtRequest;
    write_u16_be(pkt + 2, 7);
    uint64_t t1 = synced_ntp();
    {
        std::lock_guard<std::mutex> lk(mu_);
        pending_t1_ = t1;
        has_pending_t1_ = true;
    }
    write_u64_be(pkt + 24, t1);
    sock_->send_to_now(peer_, pkt, sizeof(pkt));
}

void NtpClock::on_udp_rx(const Ip6Endpoint& from, const uint8_t* data, size_t len) {
    if (len < kNtpBytes) return;
    last_rx_ms_ = now_ms();
    uint8_t pt = data[1];
    if (pt == kPtRequest) {
        respond_request(from, data);
    } else if (pt == kPtResponse) {
        handle_response(data);
    }
}

void NtpClock::respond_request(const Ip6Endpoint& from, const uint8_t* req) {
    if (!sock_) return;
    uint8_t resp[kNtpBytes] = {0};
    resp[0] = 0x80;
    resp[1] = kPtResponse;
    write_u16_be(resp + 2, 7);
    std::memcpy(resp + 8, req + 24, 8);
    uint64_t t = synced_ntp();
    write_u64_be(resp + 16, t);
    write_u64_be(resp + 24, synced_ntp());
    sock_->send_to_now(from, resp, sizeof(resp));
}

void NtpClock::handle_response(const uint8_t* resp) {
    uint64_t t4 = synced_ntp();
    uint64_t t1 = read_u64_be(resp + 8);
    uint64_t t2 = read_u64_be(resp + 16);
    uint64_t t3 = read_u64_be(resp + 24);

    std::lock_guard<std::mutex> lk(mu_);
    if (!has_pending_t1_ || pending_t1_ != t1) return;
    has_pending_t1_ = false;

    double d1 = static_cast<double>(static_cast<int64_t>(t2 - t1));
    double d2 = static_cast<double>(static_cast<int64_t>(t3 - t4));
    double offset_sec = 0.5 * (d1 + d2) / 4294967296.0;
    double rtt_sec = (static_cast<double>(static_cast<int64_t>(t4 - t1)) -
                      static_cast<double>(static_cast<int64_t>(t3 - t2))) / 4294967296.0;
    if (rtt_sec < 0.0 || rtt_sec > 2.0) return;

    bool step = !synced_ || std::fabs(offset_sec) > 0.128;
    double applied = step ? offset_sec : (offset_sec * 0.125);
    clock_offset_ns_ += static_cast<int64_t>(std::llround(applied * 1e9));
    if (step) synced_ = true;
}

} // namespace carplay
