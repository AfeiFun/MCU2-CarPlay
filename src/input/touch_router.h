#pragma once

#include "airplay/hid.h"

#include <functional>
#include <mutex>
#include <vector>

namespace carplay {

// Decides per gesture (first finger down .. last finger up) whether it goes to the phone or to
// our own UI, so a gesture that spans the drawer opening or closing never leaks to the other side.
class TouchRouter {
public:
    using Contacts = std::vector<HidTouchContact>;
    using Sink = std::function<void(const Contacts&)>;

    // `on_note`: does a gesture that begins here belong to something small on top of the phone's picture?
    TouchRouter(std::function<bool()> ui_active, Sink to_phone, Sink to_ui,
                std::function<bool(const HidTouchContact&)> on_note = nullptr);

    void route(const Contacts& contacts); // empty = the window went away, gesture cancelled
    // Call after the UI opened without a touch: lifts fingers the phone still believes are down.
    void ui_opened();

private:
    enum class Owner { None, Phone, Ui, Note, Nobody };
    void release_phone_locked();

    std::function<bool()> ui_active_;
    Sink to_phone_, to_ui_;
    std::function<bool(const HidTouchContact&)> on_note_;
    std::mutex mu_;
    Owner owner_ = Owner::None;
    Contacts last_phone_;
};

} // namespace carplay
