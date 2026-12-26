#pragma once

// Real BSD-socket implementation of INetStack for WIRELESS CarPlay.
//
// Unlike LwipStack (userspace lwIP over USB NCM, IPv6 link-local), this binds
// real kernel sockets on a Wi-Fi interface (the access point for the phone, IPv4). One io
// thread runs a poll(2) loop and executes every socket callback and every
// post()ed task, so AirPlayServer and its streams stay lock-free exactly as on
// lwIP. IPv4 peers are surfaced as IPv4-mapped IPv6 (::ffff:a.b.c.d) in
// Ip6Endpoint, so the session code is identical to the wired path.

#include "net/net_stack.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>

namespace carplay {

class PosixNetStack;

// Ports handed out for "any port" (event, screen, audio, timing...). A small fixed range, so the
// firewall can admit exactly these on the phone's access point.
constexpr uint16_t kPosixPortFirst = 50100;
constexpr uint16_t kPosixPortLast = 50227;

class PosixTcpConn : public ITcpConn {
public:
    PosixTcpConn() = default;
    ~PosixTcpConn() override;

    void set_callbacks(DataCb on_data, CloseCb on_close) override;
    bool send_now(const uint8_t* data, size_t len) override; // io thread only
    void close_now() override;                                // io thread only
    bool is_closed() const override { return closed_; }
    Ip6Endpoint remote_endpoint() const override { return remote_; }

private:
    friend class PosixNetStack;
    friend class PosixTcpServer;
    PosixNetStack* stack_ = nullptr;
    int fd_ = -1;
    Ip6Endpoint remote_;
    DataCb on_data_;
    CloseCb on_close_;
    Bytes tx_buf_;
    bool want_write_ = false;
    bool closed_ = false;
    std::shared_ptr<PosixTcpConn> self_hold_;

    void on_event(short revents);
    void flush_tx();
};

class PosixTcpServer : public ITcpServer {
public:
    PosixTcpServer() = default;
    ~PosixTcpServer() override;

    uint16_t local_port() const override { return local_port_; }
    void close_now() override; // io thread only

private:
    friend class PosixNetStack;
    PosixNetStack* stack_ = nullptr;
    int fd_ = -1;
    uint16_t local_port_ = 0;
    AcceptCb on_accept_;
    std::shared_ptr<PosixTcpServer> self_hold_;

    void on_event(short revents);
};

class PosixUdpSocket : public IUdpSocket {
public:
    PosixUdpSocket() = default;
    ~PosixUdpSocket() override;

    uint16_t local_port() const override { return local_port_; }
    bool send_to_now(const Ip6Endpoint& dst, const uint8_t* data, size_t len) override; // io thread only
    void close_now() override;                                                           // io thread only

private:
    friend class PosixNetStack;
    PosixNetStack* stack_ = nullptr;
    int fd_ = -1;
    uint16_t local_port_ = 0;
    RecvCb on_recv_;
    std::shared_ptr<PosixUdpSocket> self_hold_;

    void on_event(short revents);
};

class PosixNetStack : public INetStack {
public:
    // bind_ip: the local IPv4 to bind listeners/sockets to (e.g. "192.168.77.1").
    explicit PosixNetStack(std::string bind_ip);
    ~PosixNetStack() override;

    void start();            // spawns the io thread
    void stop();             // stops + joins the io thread

    // Periodic callback on the io thread (used for AirPlayServer::poll_timers). Before start() only.
    void set_tick(std::function<void()> cb, uint64_t interval_ms);

    // INetStack
    void post(std::function<void()> fn) override;
    std::shared_ptr<ITcpServer> listen_tcp(uint16_t port, ITcpServer::AcceptCb on_accept) override;
    std::shared_ptr<IUdpSocket> bind_udp(uint16_t port, IUdpSocket::RecvCb on_recv) override;
    std::string local_address() const override { return bind_ip_; }

private:
    friend class PosixTcpConn;
    friend class PosixTcpServer;
    friend class PosixUdpSocket;

    struct FdEntry {
        short events = 0;
        std::function<void(short)> cb;
        uint64_t gen = 0; // tells a new socket from a closed one whose fd number it got
    };

    void io_loop();
    void wake();
    // All io_* run on the io thread only.
    void io_register(int fd, short events, std::function<void(short)> cb);
    void io_update(int fd, short events);
    void io_unregister(int fd);
    // Creates and binds a socket; port 0 = any from our range. Returns the fd (port updated) or -1.
    int bind_socket(int type, uint16_t& port);

    std::string bind_ip_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    int wake_rd_ = -1;
    int wake_wr_ = -1;

    std::map<int, FdEntry> fds_; // io thread only
    uint64_t next_gen_ = 0;
    uint16_t next_port_ = kPosixPortFirst;

    std::mutex q_mu_;
    std::queue<std::function<void()>> tasks_;

    std::function<void()> tick_cb_;
    uint64_t tick_interval_ms_ = 0;
    uint64_t last_tick_ms_ = 0;
};

} // namespace carplay
