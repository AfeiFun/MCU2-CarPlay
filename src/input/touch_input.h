#pragma once

#include "airplay/hid.h"
#include "video/egl_renderer.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace carplay {

// Passive Mode 2 touch reader (/dev/input/event1, NO EVIOCGRAB).
class TouchInput {
public:
    using TouchCb = std::function<void(const std::vector<HidTouchContact>&)>;

    TouchInput(std::string evdev_path, const EglRenderer& renderer, TouchCb on_touch);
    ~TouchInput();

    bool start();
    void stop();

private:
    void run_loop();

    std::string evdev_path_;
    const EglRenderer& renderer_;
    TouchCb on_touch_;
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

} // namespace carplay
