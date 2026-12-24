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

// Controls factory wpa_supplicant's P2P-GO concurrent 5 GHz AP over system D-Bus
// (dynamically loads libdbus-1.so.3, zero extra build-time headers required).
class WifiP2pAp {
public:
    WifiP2pAp() = default;
    ~WifiP2pAp();

    WifiP2pAp(const WifiP2pAp&) = delete;
    WifiP2pAp& operator=(const WifiP2pAp&) = delete;

    // Starts P2P-GO on `freq_mhz` (default 5745 MHz, ch 149 non-DFS), configures `ip_addr/24`,
    // and admits what CarPlay needs on the p2p interface: DHCP, mDNS, AirPlay (`airplay_port` and
    // the port range of PosixNetStack). Anything else is up to the factory firewall.
    bool start(int freq_mhz = 5745, const std::string& ip_addr = "192.168.77.1",
               uint16_t airplay_port = 7000);

    // Removes the iptables rules and calls P2PDevice.Disconnect() to restore factory Wi-Fi state.
    void stop();

    bool is_running() const { return running_; }
    const WifiP2pApInfo& info() const { return info_; }

private:
    bool load_dbus();
    bool install_ip_and_firewall(const std::string& ifname, const std::string& ip_addr, uint16_t airplay_port);
    void remove_firewall();

    void* dl_dbus_ = nullptr;
    struct DbusApi;
    DbusApi* dbus_ = nullptr;
    void* conn_ = nullptr; // DBusConnection*

    bool running_ = false;
    std::vector<std::string> firewall_rules_; // as installed, without the -A/-D
    std::string wlan0_dbus_path_;
    WifiP2pApInfo info_;
};

} // namespace carplay::wireless
