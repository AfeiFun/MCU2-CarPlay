#pragma once

#include "apple/qt_mirror_protocol.h"
#include "common/bytes.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace carplay {

struct QtUsbLayout {
    bool found = false;
    uint8_t config_value = 0;
    uint8_t iface_num = 0;
    uint8_t ep_in = 0;
    uint8_t ep_out = 0;
    // usbmux (0xFF/0xFE) in the same configuration: the trusted Lockdown session runs over it.
    bool mux_found = false;
    uint8_t mux_iface = 0;
    uint8_t mux_ep_in = 0;
    uint8_t mux_ep_out = 0;
};

struct QtMirrorClientCallbacks {
    std::function<void(const std::string& state)> on_state; // "waiting" | "connecting" | "trust" | "streaming" | "unplugged" | "stopped"
    std::function<void(uint32_t width, uint32_t height, const Bytes& avcc)> on_video_config;
    std::function<void(const uint8_t* data, size_t len)> on_video_frame;
    std::function<void(const QtAudioConfig& cfg)> on_audio_config;
    std::function<void(const uint8_t* data, size_t len)> on_audio_frame;
};

// Pure Linux usbfs client for Apple USB QuickTime / Valeria screen mirroring.
// Only touches Apple iOS devices (05ac:12xx); never probes Delphi or other hubs.
class QtMirrorClient {
public:
    QtMirrorClient();
    ~QtMirrorClient();

    void set_callbacks(QtMirrorClientCallbacks cbs);
    // Lockdown pairing files, shared with wired CarPlay. Set before start().
    void set_pairings_dir(std::string dir) { pairings_dir_ = std::move(dir); }
    bool start(uint32_t display_width = 1920, uint32_t display_height = 1200);
    void stop();

    bool is_running() const { return running_.load(std::memory_order_acquire); }
    bool is_streaming() const { return streaming_.load(std::memory_order_acquire); }

    // Exposed for unit tests: parse raw Linux sysfs USB descriptors blob for Valeria (0xFF/0x2A).
    static QtUsbLayout parse_valeria_descriptors(const uint8_t* data, size_t len);

private:
    void run_loop(uint32_t display_w, uint32_t display_h);
    bool run_session(std::string& dev_name, uint32_t display_w, uint32_t display_h);
    bool prove_trust(int usb_fd, const std::string& dev_name, const QtUsbLayout& layout);
    void notify_state(const std::string& s);

    QtMirrorClientCallbacks cbs_;
    std::string pairings_dir_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> streaming_{false};
    int wake_fd_ = -1;
    std::thread worker_;
};

} // namespace carplay
