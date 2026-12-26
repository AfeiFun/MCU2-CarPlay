#pragma once

#include <string>

namespace carplay {

// How a phone is connected.
enum class LinkKind { None, Wired, Wireless };

// Where the cable connection to the phone stands while no CarPlay picture is showing.
// Blocked: this phone is also paired with the car's own Bluetooth, which has to end first.
enum class LinkPhase { WaitingUsb, WaitingTrust, Connecting, Failed, Blocked };

// The same for the wireless side, which works independently of the cable.
enum class WirelessPhase {
    Off,         // wired only
    NoPhone,     // on, but no phone has been paired over Bluetooth yet
    Waiting,     // calling the paired phone now and then, or giving way to the cable
    Connecting,  // the phone answered
    Unavailable, // the car's Bluetooth or Wi-Fi cannot be used at the moment
    Pairing,     // visible to new phones
};

// Why it is Unavailable.
enum class WirelessIssue {
    None,
    BluetoothStarting, // the car's Bluetooth service is not ready yet, as after every sleep of the car
    Bluetooth,      // it is still not ready after a long time
    Hotspot,        // no access point; tried again when the user looks
    WifiOff,        // the car's Wi-Fi is switched off
    PhoneForgot,    // the phone has no pairing with this car any more: it has to be paired again
    NotAllowed,     // the phone answers, but does not offer wireless CarPlay to this car
    FactoryPairing, // the phone is also paired with the car's own Bluetooth
};

struct WirelessStatus {
    WirelessPhase phase = WirelessPhase::Off;
    std::string car_name; // Pairing: what the phone lists the car as
    std::string passkey;  // Pairing: the code to compare; empty until a phone asks
    WirelessIssue issue = WirelessIssue::None; // Unavailable; Pairing: BluetoothStarting or None
    std::string phone = {}; // FactoryPairing, PhoneForgot, NotAllowed: its name. Pairing: the phones the car's own Bluetooth knows

    bool operator==(const WirelessStatus& o) const {
        return phase == o.phase && car_name == o.car_name && passkey == o.passkey && issue == o.issue &&
               phone == o.phone;
    }
};

} // namespace carplay
