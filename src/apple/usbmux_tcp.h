#pragma once

#include "common/bytes.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

namespace carplay {

class UsbmuxHost;

class UsbmuxTcpStream {
public:
    ~UsbmuxTcpStream();

    bool send(const uint8_t* data, size_t len);
    bool send(const Bytes& data) { return send(data.data(), data.size()); }

    // Returns >0 bytes read, 0 on timeout, -1 on EOF/closed/error
    int recv(uint8_t* buf, size_t max_len, int timeout_ms);
    bool recv_exact(uint8_t* buf, size_t len, int timeout_ms);

    void close();
    bool is_closed() const;
    uint16_t src_port() const { return src_port_; }
    uint16_t dst_port() const { return dst_port_; }

private:
    friend class UsbmuxHost;
    UsbmuxTcpStream(UsbmuxHost* host, uint16_t src_port, uint16_t dst_port);

    void on_tcp_packet(uint8_t flags, uint32_t seq, uint32_t ack, const uint8_t* payload, size_t len);
    bool send_segment(uint8_t flags, const uint8_t* payload, size_t len);
    void force_close();
    bool wait_connected(int timeout_ms);

    UsbmuxHost* host_ = nullptr;
    uint16_t src_port_ = 0;
    uint16_t dst_port_ = 0;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool connected_ = false;
    bool closed_ = false;
    bool rst_ = false;
    uint32_t tx_seq_ = 0;
    uint32_t rx_seq_ = 0;
    std::deque<uint8_t> rx_buf_;
};

class UsbmuxHost {
public:
    using TxFn = std::function<bool(const uint8_t* data, size_t len)>;

    explicit UsbmuxHost(TxFn tx_fn);
    ~UsbmuxHost();

    // Feed raw USBMUX bulk IN bytes from UsbHost
    void on_usb_rx(const uint8_t* data, size_t len);

    // Perform USBMUX v2 version handshake + setup (blocking, up to timeout_ms)
    bool handshake(int timeout_ms = 5000);

    // Open a TCP connection over USBMUX to iPhone port (e.g. 62078 for lockdownd)
    std::shared_ptr<UsbmuxTcpStream> connect(uint16_t dst_port, int timeout_ms = 5000);

    void close();
    bool is_closed() const { return closed_.load(std::memory_order_acquire); }

private:
    friend class UsbmuxTcpStream;
    // Caller holds tx_mu_.
    bool send_mux_frame(uint32_t proto, const uint8_t* payload, size_t len);
    void remove_stream(uint16_t src_port);
    void dispatch_tcp(const uint8_t* data, size_t len);

    TxFn tx_fn_;
    std::atomic<bool> closed_{false};

    std::mutex mu_;
    std::condition_variable cv_;
    Bytes rx_accum_;
    bool version_ok_ = false;
    uint16_t next_mux_seq_ = 0;
    uint16_t next_mux_ack_ = 0;
    uint16_t next_src_port_ = 1024;
    std::map<uint16_t, std::shared_ptr<UsbmuxTcpStream>> streams_;

    // Held from reading the sequence numbers until the frame is handed over: ACKs go out on the USB
    // thread, data on others, and the phone does not recover from numbers that arrive out of order.
    // Taken before any other lock here.
    std::mutex tx_mu_;
};

} // namespace carplay
