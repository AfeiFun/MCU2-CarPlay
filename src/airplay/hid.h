#pragma once

#include "common/bplist.h"
#include "common/bytes.h"

#include <cstdint>
#include <string>
#include <vector>

namespace carplay {

struct HidTouchContact {
    uint8_t slot = 0;
    uint16_t x = 0; // in display pixel coordinates (0..widthPixels)
    uint16_t y = 0; // in display pixel coordinates (0..heightPixels)
    bool down = false;
};

// Consumer Control HID indices matching media_descriptor
enum class HidMediaKey : uint8_t {
    Release = 0,
    Play = 1,
    Pause = 2,
    PlayPause = 3,
    NextTrack = 4,
    PrevTrack = 5,
    Home = 6,
};

namespace airplay_hid {

constexpr uint32_t kTouchUid = 0x2a2a2a2a;
constexpr uint32_t kKnobUid = 0x2a2a2a2b;
constexpr uint32_t kMediaUid = 0x2a2a2a2c;
constexpr uint32_t kTelephonyUid = 0x2a2a2a2d;

PlistValue touch_device(int x_max, int y_max, const std::string& display_uuid);
PlistValue knob_device(const std::string& display_uuid);
PlistValue media_device(const std::string& display_uuid);
PlistValue telephony_device(const std::string& display_uuid);

Bytes touch_report(const std::vector<HidTouchContact>& contacts);
Bytes media_report(HidMediaKey key);
std::string uid_hex(uint32_t uid);

} // namespace airplay_hid

} // namespace carplay
