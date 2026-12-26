#pragma once

#include "common/link_phase.h"

#include <algorithm>
#include <cstdint>
#include <mutex>

namespace carplay {

// Decides when the wireless side may work: the cable always goes first. A phone taken from Wi-Fi
// straight to the cable may ignore the cable's CarPlay invitation while its wireless session is still
// up, so wireless gives way as soon as a phone is plugged in, not only once CarPlay runs there. It
// comes back when the phone is unplugged, or when the cable does not lead to CarPlay (not trusted,
// failed, blocked, just charging). Thread-safe; no clock of its own.
class LinkArbiter {
public:
    enum class Permit {
        Off,  // wired only: leave the car's Bluetooth and Wi-Fi alone
        Hold, // the cable has priority right now
        Go,
    };

    static constexpr uint64_t kCableWaitMs = 45000; // how long the cable may take
    static constexpr uint64_t kReplugMs = 2000;     // a loose plug is not worth switching links for
    static constexpr uint64_t kRestartMs = 10000;   // ditto our own reconnect, for new settings

    void set_wireless_enabled(bool on) {
        std::lock_guard<std::mutex> lk(mu_);
        enabled_ = on;
    }
    void cable_attached(uint64_t now) {
        std::lock_guard<std::mutex> lk(mu_);
        attached_ = true;
        cable_session_ = false;
        restart_until_ = 0;
        phase_ = LinkPhase::Connecting;
        hold_until_ = now + kCableWaitMs;
    }
    // The cable connection is about to be restarted by us: it goes away and comes back.
    void cable_restarting(uint64_t now) {
        std::lock_guard<std::mutex> lk(mu_);
        restart_until_ = now + kRestartMs;
    }
    void cable_detached(uint64_t now) {
        std::lock_guard<std::mutex> lk(mu_);
        hold_until_ = attached_ ? std::max(restart_until_, now + kReplugMs) : hold_until_;
        attached_ = cable_session_ = false;
        phase_ = LinkPhase::WaitingUsb;
    }
    void cable_phase(LinkPhase p, uint64_t now) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!attached_ || p == phase_) return;
        phase_ = p;
        if (p == LinkPhase::Connecting) hold_until_ = now + kCableWaitMs; // e.g. "Trust" was tapped
        if (p == LinkPhase::Failed || p == LinkPhase::Blocked) hold_until_ = 0;
    }
    void cable_session(bool active, uint64_t now) {
        std::lock_guard<std::mutex> lk(mu_);
        if (cable_session_ && !active) hold_until_ = now + kCableWaitMs; // it may come right back
        cable_session_ = active;
    }

    Permit wireless(uint64_t now) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (!enabled_) return Permit::Off;
        return cable_session_ || now < hold_until_ ? Permit::Hold : Permit::Go;
    }

private:
    mutable std::mutex mu_;
    bool enabled_ = false;
    bool attached_ = false;
    bool cable_session_ = false;
    LinkPhase phase_ = LinkPhase::WaitingUsb;
    uint64_t hold_until_ = 0;
    uint64_t restart_until_ = 0;
};

// Pause before calling the phone again after `failures` attempts in a row: 3, 6, 12, 15 seconds. When
// nothing has suggested for ten minutes (`quiet_ms`) that somebody is coming, up to a minute.
// No upper limit on attempts, unlike on the cable: the phone may simply be away for hours.
constexpr uint64_t wireless_retry_ms(int failures, uint64_t quiet_ms) {
    const uint64_t ms = 3000ull << (failures <= 1 ? 0 : failures > 6 ? 5 : failures - 1);
    const uint64_t most = quiet_ms < 10 * 60000 ? 15000 : 60000;
    return ms < most ? ms : most;
}

} // namespace carplay
