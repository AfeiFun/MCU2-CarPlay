#pragma once

#include "wireless/wifi_p2p_ap.h"

#include <cstdint>
#include <functional>
#include <string>

namespace carplay::wireless {

// What Hotspot needs from the car; the tests put a simulated car here.
class HotspotBackend {
public:
    enum class Wifi { Off, Idle, Joined, Unknown };

    virtual ~HotspotBackend() = default;
    // One attempt. A failed one may leave parts behind: remove() or forget() follows.
    virtual bool create(std::string& why) = 0;
    virtual void remove() = 0;       // the regular way, through wpa_supplicant
    virtual void forget() = 0;       // the car took it down already: only what we added elsewhere
    virtual void remove_stale() = 0; // access points of a run that was killed
    virtual bool alive() = 0;
    virtual int channel() = 0;       // of the running access point; 0 = unknown
    virtual Wifi wifi() = 0;         // the car's own Wi-Fi client
    // Identifies the running instance of the car's network service (connmand); 0 = none.
    virtual uint64_t network_service() = 0;
    virtual bool network_service_answers() = 0;
    virtual std::string driver_messages() = 0; // the kernel's last words about Wi-Fi, for the log
    virtual const WifiP2pApInfo& info() const = 0;
};

// The access point for the phone: made once, then kept and used again.
//
// Making one usually crashes the car's connmand 1.37 (it looks up the peer of a group that has none),
// which takes Wi-Fi and mobile data down until it is back a second or so later. What helps:
//   - Do not make one per call: only for a phone that has answered, and then keep it.
//   - After a crash leave the access point alone until the new connmand is up. It starts by removing
//     the access point; one made after that usually survives. Taking it down ourselves beforehand made
//     the next connmand crash as well, over and over.
class Hotspot {
public:
    enum class Result {
        Ready,
        WifiOff,    // the car's Wi-Fi is switched off
        WifiJoined, // the car is connected to a Wi-Fi: ours would be moved to that channel
        Failed,
        Cancelled,
    };
    struct Timing {
        int watch_ms = 2000;      // connmand crashes within this time, or not at all
        int restart_ms = 15000;   // it gets this long to come back
        int settle_ms = 1500;     // and this long to put its Wi-Fi in order
        int step_ms = 100;
    };
    using CancelFn = std::function<bool()>;

    Hotspot(HotspotBackend& car, int channel, Timing timing);
    Hotspot(HotspotBackend& car, int channel) : Hotspot(car, channel, Timing()) {}
    ~Hotspot() { stop(); }

    Hotspot(const Hotspot&) = delete;
    Hotspot& operator=(const Hotspot&) = delete;

    // Before a call: could there be one? Ready, WifiOff or WifiJoined. Changes nothing.
    Result check();
    // Makes sure that there is one. May take some seconds.
    Result ensure(const CancelFn& cancelled);
    void stop();
    // While it is in use, now and then: logs what changed. False = it is gone.
    bool watch();

    bool is_up() const { return up_; }
    const WifiP2pApInfo& info() const { return car_.info(); }
    int generation() const { return made_; } // another number = another access point
    int crashes() const { return crashes_; } // of connmand, right after we made an access point

private:
    enum class Watch { Fine, Crashed, Cancelled };
    Watch watch_service(uint64_t before, const CancelFn& cancelled);
    bool wait_service(uint64_t not_this, int timeout_ms, const CancelFn& cancelled);
    bool nap(int ms, const CancelFn& cancelled); // false = cancelled
    void take_down();

    HotspotBackend& car_;
    const int channel_;
    const Timing timing_;
    bool up_ = false;
    bool cleaned_ = false;
    int made_ = 0;
    int crashes_ = 0;
    uint64_t service_ = 0;
    int seen_channel_ = 0;
};

const char* hotspot_result_text(Hotspot::Result r);

// The real thing.
class CarHotspotBackend : public HotspotBackend {
public:
    CarHotspotBackend(int freq_mhz, std::string ip_addr, uint16_t airplay_port)
        : freq_mhz_(freq_mhz), ip_addr_(std::move(ip_addr)), airplay_port_(airplay_port) {}

    bool create(std::string& why) override;
    void remove() override;
    void forget() override;
    void remove_stale() override;
    bool alive() override;
    int channel() override;
    Wifi wifi() override;
    uint64_t network_service() override;
    bool network_service_answers() override;
    std::string driver_messages() override;
    const WifiP2pApInfo& info() const override { return ap_.info(); }

private:
    const int freq_mhz_;
    const std::string ip_addr_;
    const uint16_t airplay_port_;
    WifiP2pAp ap_;
    int joined_mhz_ = 0;
};

// For the backend and its tests.
int parse_iw_channel(const std::string& iw_info);
int parse_wl_channel(const std::string& wl_channel);
int parse_iw_joined_mhz(const std::string& iw_link); // 0 = not connected

} // namespace carplay::wireless
