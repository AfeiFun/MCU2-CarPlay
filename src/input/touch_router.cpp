#include "input/touch_router.h"

#include <algorithm>

namespace carplay {

TouchRouter::TouchRouter(std::function<bool()> ui_active, Sink to_phone, Sink to_ui,
                         std::function<bool(const HidTouchContact&)> on_note)
    : ui_active_(std::move(ui_active)), to_phone_(std::move(to_phone)), to_ui_(std::move(to_ui)),
      on_note_(std::move(on_note)) {}

void TouchRouter::release_phone_locked() {
    for (auto& c : last_phone_) c.down = false;
    if (!last_phone_.empty()) to_phone_(last_phone_);
    last_phone_.clear();
    owner_ = Owner::Nobody;
}

void TouchRouter::ui_opened() {
    std::lock_guard<std::mutex> lk(mu_);
    if (owner_ == Owner::Phone) release_phone_locked();
}

void TouchRouter::route(const Contacts& contacts) {
    std::lock_guard<std::mutex> lk(mu_);
    if (contacts.empty()) {
        if (owner_ == Owner::Ui || owner_ == Owner::Note) to_ui_({});
        else to_phone_({});
        last_phone_.clear();
        owner_ = Owner::None;
        return;
    }
    const bool any_down = std::any_of(contacts.begin(), contacts.end(),
                                      [](const HidTouchContact& c) { return c.down; });
    const bool ui = ui_active_();
    if (owner_ == Owner::None) {
        if (!any_down) return;
        owner_ = ui ? Owner::Ui : on_note_ && on_note_(contacts.front()) ? Owner::Note : Owner::Phone;
    } else if (owner_ == Owner::Phone && ui) {
        release_phone_locked();
    } else if (owner_ == Owner::Ui && !ui) {
        to_ui_({});
        owner_ = Owner::Nobody;
    }

    if (owner_ == Owner::Phone) {
        last_phone_ = contacts;
        to_phone_(contacts);
    } else if (owner_ == Owner::Ui || owner_ == Owner::Note) {
        to_ui_(contacts);
    }
    if (!any_down) {
        last_phone_.clear();
        owner_ = Owner::None;
    }
}

} // namespace carplay
