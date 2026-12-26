#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>

namespace carplay::wireless {

// Whether a call failed because the phone has forgotten its pairing with this car ("Key Missing").
//
// libbsa reports the same error as for a phone that is away, and calling such a phone again is harmful:
// the car's own Bluetooth program (btd) crashes over the answer, and the car resets its Bluetooth. What
// tells the two apart are the logs of the car's Bluetooth services.
struct LostKeyCheck {
    std::function<void()> mark; // right before a call
    // After it failed. May wait for more than a second: the logs lag behind.
    std::function<bool(const std::array<uint8_t, 6>& phone, const std::function<bool()>& cancelled)> lost;

    static LostKeyCheck car(const std::string& log_dir = "/var/log"); // the real one
};

// What the logs said since the call. `id`: the phone's address, 12 lower case hex digits.
bool btd_says_key_missing(const std::string& btd_log, const std::string& id);
bool bsa_says_key_missing(const std::string& bsa_log); // about whom it does not say

} // namespace carplay::wireless
