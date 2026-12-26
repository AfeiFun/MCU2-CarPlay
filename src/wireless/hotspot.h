#pragma once

#include "wireless/wifi_ap.h"

#include <cstdint>
#include <functional>
#include <string>

namespace carplay::wireless {

// What Hotspot needs from the car; the tests put a simulated car here.
class HotspotBackend {
public:
    enum class Wifi { Off, Idle, Joined, Unknown };

    virtual ~HotspotBackend() = default;
    // One attempt. A failed one may leave parts behind: remove() follows.
    virtual bool create(int channel, std::string& why) = 0;
    virtual void remove() = 0;
    virtual void remove_old() = 0;   // access points of a run that was killed
    virtual bool alive() = 0;
    virtual int channel() = 0;       // of the running access point; 0 = unknown
    virtual Wifi wifi() = 0;         // the car's own Wi-Fi client
    virtual int wifi_channel() = 0;  // while it is Joined; 0 = unknown
    // Identifies the running instance of the car's network service (connmand); 0 = none.
    virtual uint64_t network_service() = 0;
    virtual std::string driver_messages() = 0; // the kernel's last words about Wi-Fi, for the log
    virtual const WifiApInfo& info() const = 0;
};

// The access point for the phone: made for the first phone that answers, then kept and used again.
//
// The car's Wi-Fi chip has a single channel for everything. While the car is connected to a Wi-Fi, the
// access point is on that one's channel, whatever we ask for, and it moves along when the car changes to
// another one. It does not move back by itself.
class Hotspot {
public:
    enum class Result {
        Ready,
        WifiOff, // the car's Wi-Fi is switched off
        Failed,
        Cancelled,
    };
    using CancelFn = std::function<bool()>;

    Hotspot(HotspotBackend& car, int channel) : car_(car), channel_(channel) {}
    ~Hotspot() { stop(); }

    Hotspot(const Hotspot&) = delete;
    Hotspot& operator=(const Hotspot&) = delete;

    // Before a call: could there be one? Ready or WifiOff. Changes nothing.
    Result check();
    // Makes sure that there is one. Takes a second or two.
    Result ensure(const CancelFn& cancelled);
    void stop();
    // While it is in use, now and then: logs what changed. False = it is gone.
    bool watch();

    bool is_up() const { return up_; }
    const WifiApInfo& info() const { return car_.info(); }
    int channel() const { return seen_channel_; } // as of the last ensure() or watch()
    // On 2.4 GHz because the car is connected to such a Wi-Fi: CarPlay may stutter.
    bool slowed_by_wifi();
    // Left on 2.4 GHz by such a Wi-Fi, which is gone: ensure() would make a better one.
    bool stranded();
    int generation() const { return made_; } // another number = another access point

private:
    void take_down();
    bool stranded(int channel, HotspotBackend::Wifi wifi) const;

    HotspotBackend& car_;
    const int channel_; // without a Wi-Fi
    bool up_ = false;
    bool cleaned_ = false;
    int made_ = 0;
    uint64_t service_ = 0;
    int seen_channel_ = 0;
};

const char* hotspot_result_text(Hotspot::Result r);

// The real thing.
class CarHotspotBackend : public HotspotBackend {
public:
    CarHotspotBackend(std::string ip_addr, uint16_t airplay_port)
        : ip_addr_(std::move(ip_addr)), airplay_port_(airplay_port) {}

    bool create(int channel, std::string& why) override;
    void remove() override;
    void remove_old() override;
    bool alive() override;
    int channel() override;
    Wifi wifi() override;
    int wifi_channel() override;
    uint64_t network_service() override;
    std::string driver_messages() override;
    // The way the car's own switch does it. Returns when it can be used, after some seconds.
    bool switch_wifi_on(const std::function<bool()>& cancelled);
    const WifiApInfo& info() const override { return ap_.info(); }

private:
    const std::string ip_addr_;
    const uint16_t airplay_port_;
    WifiAp ap_;
    int joined_channel_ = 0; // as logged last
};

// For the backend and its tests.
bool parse_iw_joined(const std::string& iw_link);

} // namespace carplay::wireless
