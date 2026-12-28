#pragma once

#include "common/bytes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <queue>
#include <string>
#include <thread>

namespace carplay {

// The USB cable to a Mac. An Apple silicon Mac plugged into a USB host (the car) shows up as a CDC NCM
// network adapter; this drives it through usbfs, without a kernel driver, as UsbHost does for iPhones.
// Only runs while screen mirroring is on, and never touches iPhones (05ac:12xx).
class MacUsbLink {
public:
    struct Callbacks { // all on the link's thread
        std::function<void(const std::array<uint8_t, 6>& mac)> on_up; // `mac` = the address we have to use
        std::function<void()> on_down;
        std::function<void(const uint8_t* frame, size_t len)> on_frame;
        std::function<void()> on_tick; // at least every 5 ms while up
    };

    explicit MacUsbLink(Callbacks cbs);
    ~MacUsbLink();

    void start();
    void stop();
    void wake(); // any thread: run on_tick now
    bool send_frame(const uint8_t* frame, size_t len); // the link's thread only

private:
    void run_loop();
    void run_session(const std::string& dev_name);
    void drain_wake();

    Callbacks cbs_;
    std::atomic<bool> stop_{false};
    int wake_fd_ = -1;
    bool up_ = false;
    std::queue<Bytes> tx_q_;
    std::thread worker_;
};

} // namespace carplay
