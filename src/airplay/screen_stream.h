#pragma once

#include "common/bytes.h"
#include "net/net_stack.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace carplay {

enum class VideoCodec { H264, H265 };

class ScreenStream {
public:
    using ConfigCb = std::function<void(VideoCodec codec, const Bytes& extradata)>;
    using FrameCb = std::function<void(const Bytes& length_prefixed_nalus)>;
    using CloseCb = std::function<void()>;

    ScreenStream(INetStack& stack, Bytes key32);
    ~ScreenStream();

    // Must be called on the I/O thread
    uint16_t open(ConfigCb on_config, FrameCb on_frame, CloseCb on_close);
    void close();

private:
    void on_tcp_data(const uint8_t* data, size_t len);
    void process_message(const uint8_t* hdr, const uint8_t* body, size_t body_len);

    INetStack& stack_;
    Bytes key_;
    std::shared_ptr<ITcpServer> server_;
    std::shared_ptr<ITcpConn> conn_;
    ConfigCb on_config_;
    FrameCb on_frame_;
    CloseCb on_close_;

    Bytes rx_buf_;
    uint64_t frame_counter_ = 0;
    bool first_logged_ = false;
};

} // namespace carplay
