#pragma once

#include "airplay/screen_stream.h"
#include "common/bytes.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace carplay {

struct DecodedVideoFrame {
    int width = 0;
    int height = 0;
    bool is_vaapi = false;
    bool aspect_fit = false;      // true for USB screen mirroring: preserve aspect ratio with black bars
    void* va_display = nullptr;   // VADisplay when is_vaapi == true
    AVFrame* va_frame = nullptr;  // Owned AVFrame ref keeping VASurfaceID alive
    std::vector<uint8_t> y_plane; // Used only in SW fallback
    std::vector<uint8_t> uv_plane;

    ~DecodedVideoFrame();
};

class VaapiDecoder {
public:
    using FrameReadyCb = std::function<void(std::shared_ptr<DecodedVideoFrame>)>;
    using NeedKeyframeCb = std::function<void()>;

    VaapiDecoder();
    ~VaapiDecoder();

    void set_callbacks(FrameReadyCb on_frame, NeedKeyframeCb on_need_keyframe);
    void start();
    void stop();

    // Thread-safe: called from lwIP ScreenStream thread
    void push_config(VideoCodec codec, const Bytes& extradata);
    void push_packet(const Bytes& length_prefixed_nalus);
    void reset();

private:
    struct WorkItem {
        bool is_config = false;
        bool is_reset = false;
        VideoCodec codec = VideoCodec::H264;
        Bytes data;
    };

    void decode_loop();
    bool open_codec(VideoCodec codec, const Bytes& extradata);
    void close_codec();
    void decode_packet(const Bytes& data);

    FrameReadyCb on_frame_;
    NeedKeyframeCb on_need_keyframe_;

    std::atomic<bool> stop_{false};
    std::thread worker_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<WorkItem> queue_;

    AVBufferRef* hw_dev_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* hw_frame_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    bool vaapi_active_ = false;
    VideoCodec last_codec_ = VideoCodec::H264;
    Bytes last_extradata_;
    uint64_t decoded_count_ = 0;
    int consecutive_errors_ = 0;
    uint64_t last_kf_req_ms_ = 0;
};

} // namespace carplay
