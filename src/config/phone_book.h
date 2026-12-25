#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace carplay {

// Pairing ids of the wireless side: this and the phone's Bluetooth address.
constexpr const char* kWirelessIdPrefix = "bt:";

// One phone, however it is paired.
struct PairedPhone {
    std::string name;        // empty until the phone has connected once
    std::string wired_id;    // as in the Lockdown pairing file name; empty = not paired for the cable
    std::string wireless_id; // "bt:<address>"; empty = not paired for wireless
    bool operator==(const PairedPhone& o) const {
        return name == o.name && wired_id == o.wired_id && wireless_id == o.wireless_id;
    }
};

// Paired phones: Lockdown pairing files in <state>/pairings for the cable, joined with the wireless
// ones (WirelessLink keeps those). What the phones say about themselves is kept next to them: names in
// <state>/phones.properties, ids in <state>/phone_ids.properties. Thread-safe.
class PhoneBook {
public:
    explicit PhoneBook(std::string state_dir);

    // Each phone once, if it has been seen over both links; until then its two pairings are separate.
    std::vector<PairedPhone> list(const std::vector<PairedPhone>& wireless = {}) const;
    // A session came up over this pairing. The ids are the phone's (see SessionPhone).
    void remember(const std::string& pairing_id, const std::string& name,
                  const std::string& controller_id = "", const std::string& device_id = "");
    // The phone's Bluetooth address as far as an earlier session over this pairing told; "" if not.
    std::string bluetooth_address(const std::string& pairing_id) const;
    // Removes a cable pairing; of a wireless one what is kept here.
    bool forget(const std::string& pairing_id);

private:
    struct Identity {
        std::string controller;
        std::string device;
        bool operator==(const Identity& o) const { return controller == o.controller && device == o.device; }
    };

    std::string name_locked(const std::string& id) const;
    bool same_device_locked(const std::string& wired_id, const std::string& wireless_id) const;
    bool same_owner_locked(const PairedPhone& wired, const PairedPhone& wireless) const;
    bool save_names_locked() const;
    bool save_ids_locked() const;

    std::string pairings_dir_;
    std::string names_path_;
    std::string ids_path_;
    mutable std::mutex mu_;
    std::map<std::string, std::string> names_; // by pairing id
    std::map<std::string, Identity> ids_;      // by pairing id
};

} // namespace carplay
