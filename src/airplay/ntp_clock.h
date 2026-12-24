#pragma once

#include "net/net_stack.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace carplay {

// CarPlay RTCP-style NTP clock sync over UDP.
class NtpClock {
public:
    explicit NtpClock(INetStack& stack);
    ~NtpClock();

    // Must be called on the I/O thread; returns local UDP port
    uint16_t open();
    void start_peer(const Ip6Endpoint& peer);
    void poll_send(uint64_t now_ms);
    void close();
    // When the peer was last heard from (now_ms clock); 0 = not yet. I/O thread only.
    uint64_t last_rx_ms() const { return last_rx_ms_; }

    // Current synchronized NTP 64-bit timestamp (32.32 fixed-point)
    uint64_t synced_ntp() const;

private:
    void on_udp_rx(const Ip6Endpoint& from, const uint8_t* data, size_t len);
    void respond_request(const Ip6Endpoint& from, const uint8_t* req);
    void handle_response(const uint8_t* resp);
    void send_request();

    INetStack& stack_;
    std::shared_ptr<IUdpSocket> sock_;
    bool has_peer_ = false;
    Ip6Endpoint peer_;
    uint64_t last_tx_ms_ = 0;
    uint64_t last_rx_ms_ = 0;

    mutable std::mutex mu_;
    int64_t clock_offset_ns_ = 0;
    uint64_t pending_t1_ = 0;
    bool has_pending_t1_ = false;
    bool synced_ = false;
};

} // namespace carplay
