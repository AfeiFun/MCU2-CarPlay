#include "wireless/hotspot.h"
#include "common/exec.h"
#include "common/log.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace carplay::wireless {

namespace {
constexpr const char* kTag = "hotspot";
constexpr int kMaxAttempts = 3;

unsigned long long id(uint64_t v) { return static_cast<unsigned long long>(v); }
} // namespace

const char* hotspot_result_text(Hotspot::Result r) {
    switch (r) {
        case Hotspot::Result::Ready: return "ready";
        case Hotspot::Result::WifiOff: return "the car's Wi-Fi is switched off";
        case Hotspot::Result::WifiJoined: return "the car is connected to a Wi-Fi";
        case Hotspot::Result::Failed: return "failed";
        case Hotspot::Result::Cancelled: return "cancelled";
    }
    return "?";
}

Hotspot::Hotspot(HotspotBackend& car, int channel, Timing timing)
    : car_(car), channel_(channel), timing_(timing) {}

bool Hotspot::nap(int ms, const CancelFn& cancelled) {
    for (const uint64_t end = now_ms() + static_cast<uint64_t>(ms); now_ms() < end;) {
        if (cancelled && cancelled()) return false;
        ::usleep(static_cast<useconds_t>(std::min(ms, timing_.step_ms)) * 1000);
    }
    return !cancelled || !cancelled();
}

Hotspot::Result Hotspot::check() {
    switch (car_.wifi()) {
        case HotspotBackend::Wifi::Off: return Result::WifiOff;
        case HotspotBackend::Wifi::Joined: return Result::WifiJoined;
        default: return Result::Ready;
    }
}

// Whether the connmand that saw the new access point is still the same one a little later.
Hotspot::Watch Hotspot::watch_service(uint64_t before, const CancelFn& cancelled) {
    const uint64_t start = now_ms();
    while (now_ms() - start < static_cast<uint64_t>(timing_.watch_ms)) {
        const uint64_t now = car_.network_service();
        if (now != before) {
            LOGW(kTag, "connmand crashed %llu ms after the access point came up", id(now_ms() - start));
            return Watch::Crashed;
        }
        if (!nap(timing_.step_ms, cancelled)) return Watch::Cancelled;
    }
    // A crashed one stays in the process list while its crash report is written.
    if (car_.network_service() == before && car_.network_service_answers()) return Watch::Fine;
    LOGW(kTag, "connmand does not answer after the access point came up: taken for crashed");
    return Watch::Crashed;
}

bool Hotspot::wait_service(uint64_t not_this, int timeout_ms, const CancelFn& cancelled) {
    const uint64_t start = now_ms();
    for (;;) {
        const uint64_t now = car_.network_service();
        if (now != 0 && now != not_this) return true;
        if (now_ms() - start >= static_cast<uint64_t>(timeout_ms)) return false;
        if (!nap(timing_.step_ms, cancelled)) return false;
    }
}

void Hotspot::take_down() {
    if (car_.alive()) {
        car_.remove();
    } else {
        car_.forget();
        cleaned_ = false; // half of it may still be there
    }
    up_ = false;
}

Hotspot::Result Hotspot::ensure(const CancelFn& cancelled) {
    if (up_) {
        const int ch = car_.channel();
        if (car_.alive() && (ch == 0 || ch == channel_)) {
            LOGI(kTag, "using the access point again (%s, channel %d)", car_.info().ifname.c_str(), ch);
            return Result::Ready;
        }
        LOGW(kTag, "the access point cannot be used again (alive=%d channel=%d): making a new one",
             car_.alive() ? 1 : 0, ch);
        take_down();
    }
    const Result possible = check();
    if (possible != Result::Ready) return possible;
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (cancelled && cancelled()) return Result::Cancelled;
        if (!wait_service(0, timing_.restart_ms, cancelled)) {
            if (cancelled && cancelled()) return Result::Cancelled;
            LOGE(kTag, "connmand is not running, no access point without it");
            return Result::Failed;
        }
        if (!cleaned_) {
            cleaned_ = true;
            car_.remove_stale();
        }
        // The restarted connmand may have joined a Wi-Fi it knows. Another attempt could crash it for nothing.
        if (attempt > 1) {
            const Result still = check();
            if (still != Result::Ready) return still;
        }
        const uint64_t before = car_.network_service();
        std::string why;
        const uint64_t t = now_ms();
        const bool made = car_.create(why);
        ++made_;
        if (!made && car_.network_service() == before && car_.network_service_answers()) {
            LOGE(kTag, "attempt %d: no access point after %llu ms: %s", attempt, id(now_ms() - t), why.c_str());
            const std::string kernel = car_.driver_messages();
            if (!kernel.empty()) LOGE(kTag, "the Wi-Fi driver said:\n%s", kernel.c_str());
            car_.remove();
            return Result::Failed;
        }
        if (!made) LOGE(kTag, "attempt %d: connmand crashed before the access point was ready: %s", attempt, why.c_str());
        const Watch seen = made ? watch_service(before, cancelled) : Watch::Crashed;
        if (seen == Watch::Fine) {
            service_ = before;
            seen_channel_ = car_.channel();
            LOGI(kTag, "access point %s is up after %llu ms (attempt %d, channel %d, connmand %llu unharmed; "
                       "since start: %d made, %d crashes)",
                 car_.info().ifname.c_str(), id(now_ms() - t), attempt, seen_channel_, id(before), made_, crashes_);
            if (seen_channel_ != 0 && seen_channel_ != channel_) {
                LOGE(kTag, "it is on channel %d instead of %d", seen_channel_, channel_);
                take_down();
                return check() == Result::WifiJoined ? Result::WifiJoined : Result::Failed;
            }
            up_ = true;
            return Result::Ready;
        }
        if (seen == Watch::Cancelled) {
            // Keep it: the next call can use it, and taking it down now could be the wrong moment.
            up_ = true;
            return Result::Cancelled;
        }

        ++crashes_;
        const uint64_t down = now_ms();
        const bool back = wait_service(before, timing_.restart_ms, nullptr); // not cut short: see above
        LOGW(kTag, "attempt %d: connmand %llu -> %llu after %llu ms%s", attempt, id(before),
             id(car_.network_service()), id(now_ms() - down), back ? "" : ", it did not come back in time");
        nap(timing_.settle_ms, nullptr);
        if (car_.alive() && !made) {
            // It has no address, firewall rules or password: of no use to a phone.
            LOGW(kTag, "a half-made access point outlived the restart of connmand: removing it");
            car_.remove();
        } else if (car_.alive()) {
            LOGI(kTag, "the access point outlived the restart of connmand");
            service_ = car_.network_service();
            seen_channel_ = car_.channel();
            if (seen_channel_ == 0 || seen_channel_ == channel_) {
                up_ = true;
                return Result::Ready;
            }
            car_.remove();
        } else {
            LOGI(kTag, "the restarted connmand removed the access point, as expected");
            car_.forget();
        }
        if (!back) return Result::Failed;
    }
    LOGE(kTag, "connmand crashed %d times in a row: giving up for now", kMaxAttempts);
    return Result::Failed;
}

void Hotspot::stop() {
    if (!up_) return;
    LOGI(kTag, "taking the access point down");
    take_down();
}

bool Hotspot::watch() {
    if (!up_) return false;
    const uint64_t service = car_.network_service();
    if (service != service_) {
        LOGW(kTag, "connmand changed while the access point was in use: %llu -> %llu", id(service_), id(service));
        service_ = service;
    }
    const int ch = car_.channel();
    if (ch != seen_channel_) {
        LOGW(kTag, "the access point moved from channel %d to %d", seen_channel_, ch);
        seen_channel_ = ch;
    }
    if (car_.alive()) return true;
    LOGW(kTag, "the access point is gone");
    return false;
}

// --- The car ----------------------------------------------------------------------------------

int parse_iw_channel(const std::string& iw_info) {
    const size_t at = iw_info.find("channel ");
    return at == std::string::npos ? 0 : std::atoi(iw_info.c_str() + at + 8);
}

int parse_wl_channel(const std::string& wl_channel) {
    const std::string key = "current mac channel";
    const size_t at = wl_channel.find(key);
    return at == std::string::npos ? 0 : std::atoi(wl_channel.c_str() + at + key.size());
}

int parse_iw_joined_mhz(const std::string& iw_link) {
    if (iw_link.rfind("Connected", 0) != 0) return 0;
    const size_t at = iw_link.find("freq:");
    return at == std::string::npos ? 1 : std::max(1, std::atoi(iw_link.c_str() + at + 5));
}

namespace {
std::string connman_wifi_properties() {
    return run_output("timeout 3 dbus-send --system --print-reply --reply-timeout=2500 --dest=net.connman "
                      "/net/connman/technology/wifi net.connman.Technology.GetProperties 2>&1");
}

// 1, 0, or -1 if connmand does not say.
int wifi_powered(const std::string& properties) {
    const size_t at = properties.find("\"Powered\"");
    if (at == std::string::npos) return -1;
    const size_t t = properties.find("boolean ", at);
    return t == std::string::npos ? -1 : properties.compare(t + 8, 4, "true") == 0 ? 1 : 0;
}
} // namespace

bool CarHotspotBackend::create(std::string& why) {
    if (ap_.create(freq_mhz_, ip_addr_, airplay_port_)) return true;
    why = ap_.error();
    return false;
}

void CarHotspotBackend::remove() { ap_.remove(); }
void CarHotspotBackend::forget() { ap_.forget(); }
void CarHotspotBackend::remove_stale() { ap_.remove_stale(); }

bool CarHotspotBackend::alive() {
    const std::string& ifname = ap_.info().ifname;
    return !ifname.empty() && ::access(("/sys/class/net/" + ifname).c_str(), F_OK) == 0 && ap_.group_exists();
}

int CarHotspotBackend::channel() {
    const std::string& ifname = ap_.info().ifname;
    if (ifname.empty()) return 0;
    const int ch = parse_iw_channel(run_output("timeout 3 iw dev " + ifname + " info 2>/dev/null"));
    // iw leaves it out now and then with this chip.
    return ch ? ch : parse_wl_channel(run_output("timeout 3 wl -i " + ifname + " channel 2>/dev/null"));
}

HotspotBackend::Wifi CarHotspotBackend::wifi() {
    const int powered = wifi_powered(connman_wifi_properties());
    if (powered == 0) return Wifi::Off;
    const int mhz = parse_iw_joined_mhz(run_output("timeout 3 iw dev wlan0 link 2>/dev/null"));
    if (mhz != joined_mhz_) { // asked every few seconds
        if (mhz > 0) LOGI(kTag, "the car is connected to a Wi-Fi at %d MHz", mhz);
        else LOGI(kTag, "the car is no longer connected to a Wi-Fi");
        joined_mhz_ = mhz;
    }
    if (mhz > 0) return Wifi::Joined;
    return powered == 1 ? Wifi::Idle : Wifi::Unknown;
}

uint64_t CarHotspotBackend::network_service() {
    uint64_t found = 0;
    DIR* d = ::opendir("/proc");
    if (!d) return 0;
    while (const dirent* e = ::readdir(d)) {
        if (!std::isdigit(static_cast<unsigned char>(e->d_name[0]))) continue;
        std::ifstream in(std::string("/proc/") + e->d_name + "/comm");
        std::string comm;
        if (std::getline(in, comm) && comm == "connmand-worker") found = std::max<uint64_t>(found, std::strtoull(e->d_name, nullptr, 10));
    }
    ::closedir(d);
    return found;
}

bool CarHotspotBackend::network_service_answers() { return wifi_powered(connman_wifi_properties()) >= 0; }

std::string CarHotspotBackend::driver_messages() {
    std::string out = run_output("dmesg | tail -n 300 | grep -aiE 'CFG80211|CFGP2P|p2p|dhd|wlan|AP/GO|creation failed|not supported' "
                                 "| grep -avE 'audit|flow_ring|reg_notifier|country' | tail -n 14", 1900);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

} // namespace carplay::wireless
