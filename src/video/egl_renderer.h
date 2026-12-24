#pragma once

#include "ui/app_ui.h"
#include "video/vaapi_decoder.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace carplay {

struct ScreenRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool operator==(const ScreenRect& o) const {
        return x == o.x && y == o.y && w == o.w && h == o.h;
    }
    bool operator!=(const ScreenRect& o) const { return !(*this == o); }
};

struct WindowLiveState {
    bool visible = false;
    ScreenRect rect;
    std::vector<ScreenRect> occlusions; // screen-space partial occlusion rects
    int active_view_area = 0; // ViewAreaIndex
};

class EglRenderer {
public:
    using ViewAreaCb = std::function<void(int area_index)>;
    using VisibleCb = std::function<void(bool visible)>;

    // When shell_sock_path is non-empty, runs in Direct Composite mode (renders directly
    // into WebApp.tesla.carplay on demand from carplay-shell so QtCar composites live video
    // during expand/collapse animations and natively stacks popups on top).
    // When shell_sock_path is empty, falls back to legacy TeslaTest overlay mode.
    EglRenderer(std::string geom_path, AppUi& ui,
                std::string shell_sock_path = "/run/thirdparty/carplay/shell.sock");
    ~EglRenderer();

    void set_callbacks(ViewAreaCb on_view_area, VisibleCb on_visible);
    bool start();
    void stop();

    // Thread-safe: toggle ~4 FPS background Pixmap refresh while collapsed
    void set_bg_render(bool enable);

    // Thread-safe: push decoded NV12 video frame
    void push_frame(std::shared_ptr<DecodedVideoFrame> frame);
    void clear_video();

    // Thread-safe snapshot of current window rect & visibility for TouchInput
    WindowLiveState live_state() const;

private:
    void render_loop_composite();
    void render_loop_overlay();
    void wake_render_thread();

    std::string geom_path_;
    AppUi& ui_;
    std::string shell_sock_path_;
    ViewAreaCb on_view_area_;
    VisibleCb on_visible_;

    std::atomic<bool> stop_{false};
    std::atomic<bool> bg_render_{false};
    std::thread worker_;
    int wake_pipe_[2] = {-1, -1};

    mutable std::mutex frame_mu_;
    std::shared_ptr<DecodedVideoFrame> latest_frame_;
    uint64_t frame_gen_ = 0;

    mutable std::mutex state_mu_;
    WindowLiveState state_;
};

} // namespace carplay
