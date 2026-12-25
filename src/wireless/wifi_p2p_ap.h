#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace carplay::wireless {

struct WifiP2pApInfo {
    std::string ifname;             // e.g. "p2p-wlan0-0"
    std::string ssid;               // e.g. "DIRECT-z4"
    std::string passphrase;         // WPA2-PSK passphrase from wpa_supplicant P2P-GO
    std::array<uint8_t, 6> bssid{}; // AP BSSID
    uint16_t frequency_mhz = 5745;  // e.g. 5745 MHz (ch 149)
    uint8_t channel = 149;          // IEEE 802.11 channel number
    std::string ip_address;         // e.g. "192.168.77.1"
    std::string dbus_iface_path;    // /fi/w1/wpa_supplicant1/Interfaces/N
};

// Converts 2.4/5 GHz center frequency in MHz to IEEE 802.11 channel number.
uint8_t freq_mhz_to_channel(uint16_t freq_mhz);

// The factory wpa_supplicant's P2P group as a 5 GHz access point next to the car's own Wi-Fi client, over
// D-Bus (loads libdbus-1.so.3 at run time). Single steps only; when to do what is up to Hotspot.
class WifiP2pAp {
public:
    WifiP2pAp() = default;
    ~WifiP2pAp();

    WifiP2pAp(const WifiP2pAp&) = delete;
    WifiP2pAp& operator=(const WifiP2pAp&) = delete;

    // Starts a group on `freq_mhz`, configures `ip_addr`/24 and admits what CarPlay needs on its
    // interface: DHCP, mDNS, AirPlay (`airplay_port` and the port range of PosixNetStack). Anything
    // else is up to the factory firewall. A failure is not undone: see error(), then remove().
    bool create(int freq_mhz, const std::string& ip_addr, uint16_t airplay_port);
    const std::string& error() const { return error_; }

    // Has wpa_supplicant remove the group, and with it the driver's interface.
    void remove();
    // For a group that is gone already: only the firewall rules are left to remove.
    void forget();
    // Groups left behind by a run that was killed.
    void remove_stale();

    bool group_exists(); // according to wpa_supplicant
    const WifiP2pApInfo& info() const { return info_; }

private:
    bool load_dbus();
    bool connect();
    bool fail(std::string why);
    // False if there was an error, which is in `error` then.
    bool call(const std::string& path, const char* iface, const char* method, const std::string& object_arg,
              std::string* error);
    void* get_property(const std::string& path, const char* iface, const char* prop); // DBusMessage*, to unref
    std::string get_string(const std::string& path, const char* iface, const char* prop);
    std::vector<uint8_t> get_bytes(const std::string& path, const char* iface, const char* prop);
    uint16_t get_u16(const std::string& path, const char* iface, const char* prop, uint16_t def);
    std::vector<std::string> interfaces();
    void remove_group(const std::string& path, const std::string& ifname);
    bool install_ip_and_firewall(const std::string& ifname, const std::string& ip_addr, uint16_t airplay_port);
    void remove_firewall();

    void* dl_dbus_ = nullptr;
    struct DbusApi;
    DbusApi* dbus_ = nullptr;
    void* conn_ = nullptr; // DBusConnection*

    std::vector<std::string> firewall_rules_; // as installed, without the -A/-D
    std::string error_;
    WifiP2pApInfo info_;
};

} // namespace carplay::wireless
