#pragma once

#include "airplay/screen_stream.h"
#include "common/bytes.h"
#include "mac/mac_display_protocol.h"
#include "net/net_stack.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace carplay {

struct MacDisplayMode {
    int width = 1920;
    int height = 1200;
    int fps = 60;
    int width_mm = 330;
    int height_mm = 206;
};

struct MacTouch {
    uint8_t id = 0;
    bool down = false;
    uint16_t x = 0, y = 0; // 0..65535 of the picture
};

struct MacDisplayCallbacks {
    std::function<bool()> may_start; // null = always
    std::function<void(const std::string& mac_name)> on_started;
    std::function<void()> on_ended; // only after on_started
    std::function<void(VideoCodec codec, const Bytes& extradata, int width, int height)> on_video_config;
    std::function<void(const Bytes& length_prefixed_nalus)> on_video_frame;
    std::function<void(int sample_rate, int channels)> on_audio_started;
    std::function<void(const uint8_t* pcm, size_t len)> on_audio;
    std::function<void()> on_audio_stopped;
};

// The car's end of one link to the Mac app: a TCP server for a single Mac. Belongs to the I/O thread of
// its network stack; what may be called from elsewhere says so.
class MacDisplayServer {
public:
    MacDisplayServer(INetStack& stack, MacDisplayMode mode, MacDisplayCallbacks cbs);
    ~MacDisplayServer();

    bool listen(uint16_t port = mac_proto::kPort);
    void close(); // without a goodbye
    void poll(uint64_t now_ms);
    void say_bye(mac_proto::ByeReason reason); // ends the session
    bool active() const { return started_; }
    uint16_t port() const { return server_ ? server_->local_port() : 0; }

    // Any thread, as long as the stack lives and runs its tasks before this object goes away.
    void send_touch(std::vector<MacTouch> touches);
    void frame_shown(); // the decoder has put out one more picture
    void request_keyframe();

private:
    void on_accept(std::shared_ptr<ITcpConn> conn);
    void on_data(const uint8_t* data, size_t len);
    void on_closed();
    bool handle(mac_proto::Msg type, uint8_t flags, const uint8_t* p, size_t len); // false = protocol error
    void send(mac_proto::Msg type, const Bytes& payload = {});
    void drop(const char* why);

    INetStack& stack_;
    const MacDisplayMode mode_;
    const MacDisplayCallbacks cbs_;
    std::shared_ptr<ITcpServer> server_;
    std::shared_ptr<ITcpConn> conn_;
    Bytes rx_;
    bool started_ = false;
    bool configured_ = false;
    bool audio_on_ = false;
    uint64_t last_rx_ms_ = 0;
    std::deque<uint32_t> decoding_; // sequence numbers of the frames the decoder still has
};

} // namespace carplay
