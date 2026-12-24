#pragma once

#include "airplay/hap_crypto.h"
#include "apple/iap2_stream.h"
#include "net/net_stack.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

namespace carplay {

// iAP2 inside a wireless CarPlay session (AirPlay stream type 130). Bluetooth is only used to set the
// session up; song information and artwork arrive through here. The phone's bytes come over a TCP
// connection of their own (HAP frames holding 32-byte-header packages), ours go back as
// "iAPSendMessage" commands on the event channel.
class IapTunnel : public IByteStream {
public:
    static constexpr const char* kClientTypeUuid = "E9459FD0-BCAD-4C45-820F-1E72447EF2F2";
    // Hands bytes to the event channel; called on the reader's thread, false = the session is over.
    using SendFn = std::function<bool(Bytes data)>;

    IapTunnel(INetStack& stack, Bytes read_key32, SendFn send);
    ~IapTunnel() override;

    // I/O thread only
    uint16_t open();
    void close();

    // Any thread
    int read(uint8_t* dst, size_t max_len, int timeout_ms) override;
    bool write(const uint8_t* data, size_t len) override;
    bool is_closed() const override;

private:
    void on_tcp_data(const uint8_t* data, size_t len);
    void finish(); // wakes the reader for good

    INetStack& stack_;
    const Bytes key_;

    // I/O thread
    std::shared_ptr<ITcpServer> server_;
    std::shared_ptr<ITcpConn> conn_;
    std::unique_ptr<ControlCipher> cipher_;
    Bytes packages_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    SendFn send_;
    Bytes rx_;
    bool connected_ = false;
    bool closed_ = false;
};

} // namespace carplay
