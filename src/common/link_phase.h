#pragma once

#include <string>

namespace carplay {

// How a phone is connected.
enum class LinkKind { None, Wired, Wireless };

// Where the cable connection to the phone stands while no CarPlay picture is showing.
enum class LinkPhase { WaitingUsb, WaitingTrust, Connecting, Failed };

// The same for the wireless side, which works independently of the cable.
enum class WirelessPhase {
    Off,         // wired only
    NoPhone,     // on, but no phone has been paired over Bluetooth yet
    Waiting,     // calling the paired phone now and then, or giving way to the cable
    Connecting,  // the phone answered
    Unavailable, // the car's Bluetooth or Wi-Fi cannot be used at the moment
    Pairing,     // visible to new phones
};

struct WirelessStatus {
    WirelessPhase phase = WirelessPhase::Off;
    std::string car_name; // Pairing: what the phone lists the car as
    std::string passkey;  // Pairing: the code to compare; empty until a phone asks

    bool operator==(const WirelessStatus& o) const {
        return phase == o.phase && car_name == o.car_name && passkey == o.passkey;
    }
};

} // namespace carplay
