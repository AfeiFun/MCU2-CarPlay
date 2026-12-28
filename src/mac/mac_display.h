#pragma once

#include "airplay/hid.h"
#include "mac/mac_display_server.h"
#include "mac/mac_usb_link.h"
#include "net/lwip_stack.h"
#include "net/posix_stack.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace carplay {

// The car as an extra display of a Mac. While started, a Mac can come in two ways:
//   - by cable: lwIP on the Mac's USB network adapter, the car is fe80::2;
//   - on 127.0.0.1, which is where Tailscale in the car hands over connections from the owner's other
//     machines. The port is not open on any network, so there is nothing to pair.
// One Mac at a time. Uses lwIP, so UsbHost has to be paused and idle.
class MacDisplay {
public:
    struct Callbacks : MacDisplayCallbacks {
        std::function<void()> on_unplugged; // the cable, while its Mac was in use
    };

    explicit MacDisplay(Callbacks cbs);
    ~MacDisplay();

    void start(MacDisplayMode mode);
    void stop();

    // Any thread
    bool active() const { return owner_.load() != nullptr; }
    void send_touch(const std::vector<HidTouchContact>& contacts, int view_w, int view_h);
    void frame_shown();
    void request_keyframe();

    // From view-area pixels to the picture, which is shown whole and centred there.
    static MacTouch map_touch(const HidTouchContact& c, int view_w, int view_h, int pic_w, int pic_h);

private:
    MacDisplayCallbacks callbacks_for(std::unique_ptr<MacDisplayServer>& server);
    template <typename Fn> void to_owner(Fn fn);

    const Callbacks cbs_;
    LwipStack lwip_;
    MacUsbLink usb_;
    std::unique_ptr<PosixNetStack> loopback_;
    std::unique_ptr<MacDisplayServer> usb_server_, loopback_server_;
    std::atomic<MacDisplayServer*> owner_{nullptr};
    std::atomic<int> pic_w_{0}, pic_h_{0};
    bool running_ = false;
    std::mutex mu_; // servers do not go away while one is being called from outside
};

} // namespace carplay
