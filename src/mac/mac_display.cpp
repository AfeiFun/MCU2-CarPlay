#include "mac/mac_display.h"
#include "common/log.h"

#include <algorithm>
#include <future>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "mac-display";
}

MacDisplay::MacDisplay(Callbacks cbs)
    : cbs_(std::move(cbs)),
      usb_({[this](const std::array<uint8_t, 6>& mac) {
                lwip_.bring_up(mac);
                usb_server_->listen();
            },
            [this] {
                const bool in_use = owner_.load() == usb_server_.get();
                usb_server_->close();
                lwip_.bring_down();
                if (in_use) cbs_.on_unplugged();
            },
            [this](const uint8_t* frame, size_t len) { lwip_.input_ethernet(frame, len); },
            [this] {
                lwip_.poll();
                usb_server_->poll(now_ms());
            }}) {
    lwip_.set_io([this](const uint8_t* frame, size_t len) { return usb_.send_frame(frame, len); },
                 [this] { usb_.wake(); });
}

MacDisplay::~MacDisplay() { stop(); }

MacDisplayCallbacks MacDisplay::callbacks_for(std::unique_ptr<MacDisplayServer>& server) {
    MacDisplayCallbacks c = cbs_;
    c.may_start = [this, &server] {
        if (cbs_.may_start && !cbs_.may_start()) return false;
        MacDisplayServer* none = nullptr;
        return owner_.compare_exchange_strong(none, server.get());
    };
    c.on_ended = [this] {
        owner_.store(nullptr);
        cbs_.on_ended();
    };
    c.on_video_config = [this](VideoCodec codec, const Bytes& extra, int w, int h) {
        pic_w_.store(w);
        pic_h_.store(h);
        cbs_.on_video_config(codec, extra, w, h);
    };
    return c;
}

void MacDisplay::start(MacDisplayMode mode) {
    if (running_) return;
    running_ = true;
    {
        std::lock_guard<std::mutex> lk(mu_);
        loopback_ = std::make_unique<PosixNetStack>("127.0.0.1");
        usb_server_ = std::make_unique<MacDisplayServer>(lwip_, mode, callbacks_for(usb_server_));
        loopback_server_ = std::make_unique<MacDisplayServer>(*loopback_, mode, callbacks_for(loopback_server_));
    }
    loopback_->set_tick([this] { loopback_server_->poll(now_ms()); }, 500);
    loopback_->start();
    loopback_->post([this] {
        if (!loopback_server_->listen()) LOGW(kTag, "port %u is taken: cable only", mac_proto::kPort);
    });
    usb_.start();
}

void MacDisplay::stop() {
    if (!running_) return;
    running_ = false;
    // Say goodbye first: a Mac that only loses the link would keep trying with its display still there.
    const bool was_active = active();
    lwip_.post([this] { usb_server_->say_bye(mac_proto::ByeReason::Stopped); });
    std::promise<void> closed;
    loopback_->post([&] {
        loopback_server_->say_bye(mac_proto::ByeReason::Stopped);
        loopback_server_->close();
        closed.set_value();
    });
    closed.get_future().wait();
    if (was_active) ::usleep(60000); // for lwIP to get it out
    usb_.stop();
    loopback_->stop();
    std::lock_guard<std::mutex> lk(mu_);
    lwip_.poll(); // no thread runs it any more: whatever was still posted refers to the server
    owner_.store(nullptr);
    usb_server_.reset();
    loopback_server_.reset();
    loopback_.reset();
}

template <typename Fn> void MacDisplay::to_owner(Fn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    if (MacDisplayServer* s = owner_.load()) fn(*s);
}

MacTouch MacDisplay::map_touch(const HidTouchContact& c, int view_w, int view_h, int pic_w, int pic_h) {
    MacTouch t;
    t.id = c.slot;
    t.down = c.down;
    if (view_w <= 0 || view_h <= 0 || pic_w <= 0 || pic_h <= 0) return t;
    const float scale = std::min(static_cast<float>(view_w) / pic_w, static_cast<float>(view_h) / pic_h);
    const auto axis = [&](float pos, int view, int pic) {
        const float shown = pic * scale;
        const float at = (pos - (view - shown) / 2) / shown;
        return static_cast<uint16_t>(std::clamp(at, 0.0f, 1.0f) * 65535.0f + 0.5f);
    };
    t.x = axis(c.x, view_w, pic_w);
    t.y = axis(c.y, view_h, pic_h);
    return t;
}

void MacDisplay::send_touch(const std::vector<HidTouchContact>& contacts, int view_w, int view_h) {
    std::vector<MacTouch> out;
    for (const auto& c : contacts) out.push_back(map_touch(c, view_w, view_h, pic_w_.load(), pic_h_.load()));
    to_owner([&](MacDisplayServer& s) { s.send_touch(std::move(out)); });
}

void MacDisplay::frame_shown() {
    to_owner([](MacDisplayServer& s) { s.frame_shown(); });
}

void MacDisplay::request_keyframe() {
    to_owner([](MacDisplayServer& s) { s.request_keyframe(); });
}

} // namespace carplay
