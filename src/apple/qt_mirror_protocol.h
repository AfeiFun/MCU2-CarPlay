#pragma once

#include "common/bytes.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace carplay {

struct QtAudioConfig {
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint32_t bits_per_channel = 16;
};

struct QtMirrorCallbacks {
    // Send a complete framed QuickTime USB packet (already starts with 4-byte LE total length).
    std::function<void(const Bytes& packet)> send_usb;
    // Called when a new video format descriptor (avcC extradata) arrives or resolution changes.
    std::function<void(uint32_t width, uint32_t height, const Bytes& avcc_extradata)> on_video_config;
    // Called for each video sample buffer (AVCC 4-byte big-endian length-prefixed H.264 NALUs).
    std::function<void(const uint8_t* data, size_t len)> on_video_frame;
    // Called when audio format arrives (typically 48kHz, 2ch, 16-bit LE LPCM).
    std::function<void(const QtAudioConfig& cfg)> on_audio_config;
    // Called for each audio sample buffer (raw 16-bit LE LPCM).
    std::function<void(const uint8_t* data, size_t len)> on_audio_frame;
};

// The rate the phone asks for with SKEW: how fast its sound arrives, measured with our clock.
// The phone corrects its sound by it, so a wrong value makes it send too much or too little.
// Transport jitter only ever adds delay, so only the smallest delay in each window counts, and a
// pause (the time goes on, the sound does not) starts over instead of being taken for a slow clock.
class QtSkewMeter {
public:
    void add(double sound_s, double local_s);
    double rate() const;
    void reset() { *this = QtSkewMeter{}; }

private:
    static constexpr double kWindowS = 2.0, kMinSpanS = 6.0, kMaxOff = 0.002, kBreakS = 0.25;
    bool started_ = false;
    double base_delay_ = 0, last_delay_ = 0;
    double window_start_ = 0, window_min_ = 0, window_min_at_ = 0;
    bool have_first_ = false;
    double first_min_ = 0, first_at_ = 0, last_min_ = 0, last_at_ = 0;
};

// Pure protocol state machine for Apple USB QuickTime / Valeria screen mirroring
// (USB Vendor Interface Class 0xFF, SubClass 0x2A).
// Receives length-stripped payloads (starting with PING/SYNC/ASYN magic) and emits
// framed USB replies plus H.264 video / LPCM audio callbacks.
class QtMirrorProtocol {
public:
    struct CMTime {
        uint64_t value = 0;
        uint32_t timescale = 1000000000;
        uint32_t flags = 1;
        uint64_t epoch = 0;
    };

    explicit QtMirrorProtocol(QtMirrorCallbacks cbs,
                              uint32_t display_width = 1920,
                              uint32_t display_height = 1200);

    // Process one complete USB message payload (after stripping the leading 4-byte LE total length).
    // Returns false if the message is malformed or unknown fatal type.
    bool on_usb_payload(const uint8_t* data, size_t len);

    // Build HPA0 + HPD0 stop packets so the iPhone exits screen mirroring cleanly.
    std::vector<Bytes> build_stop_packets() const;

    // Reset session state for a fresh attachment.
    void reset();

    uint64_t video_frames() const { return video_frames_; }
    uint64_t audio_frames() const { return audio_frames_; }
    uint32_t video_width() const { return video_width_; }
    uint32_t video_height() const { return video_height_; }

    // Exposed for unit testing: parse a CMSampleBuffer starting with [4B len]["sbuf"].
    static bool parse_video_sbuf(const uint8_t* data, size_t len,
                                 uint32_t& out_w, uint32_t& out_h,
                                 Bytes& out_avcc, bool& out_has_fdsc,
                                 const uint8_t*& out_sdat, size_t& out_sdat_len);
    static bool parse_audio_sbuf(const uint8_t* data, size_t len,
                                 CMTime& out_opts,
                                 QtAudioConfig& out_acfg, bool& out_has_fdsc,
                                 const uint8_t*& out_sdat, size_t& out_sdat_len);

private:
    bool handle_sync(const uint8_t* data, size_t len);
    bool handle_asyn(const uint8_t* data, size_t len);
    CMTime clock_now(uint64_t start_ns) const;

    QtMirrorCallbacks cbs_;
    uint32_t display_width_ = 1920;
    uint32_t display_height_ = 1200;

    uint64_t video_clock_start_ns_ = 0;
    uint64_t audio_clock_start_ns_ = 0;
    uint64_t device_audio_clock_ref_ = 0;
    uint64_t need_clock_ref_ = 0;
    Bytes need_packet_;

    QtSkewMeter skew_;
    uint64_t next_audio_value_ = 0;
    double last_skew_ = 0;

    uint32_t video_width_ = 0;
    uint32_t video_height_ = 0;
    Bytes last_avcc_;
    uint64_t video_frames_ = 0;
    uint64_t audio_frames_ = 0;
};

} // namespace carplay
