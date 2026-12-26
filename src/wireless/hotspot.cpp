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

unsigned long long id(uint64_t v) { return static_cast<unsigned long long>(v); }
bool is_24ghz(int channel) { return channel >= 1 && channel <= 14; }
} // namespace

const char* hotspot_result_text(Hotspot::Result r) {
    switch (r) {
        case Hotspot::Result::Ready: return "ready";
        case Hotspot::Result::WifiOff: return "the car's Wi-Fi is switched off";
        case Hotspot::Result::Failed: return "failed";
        case Hotspot::Result::Cancelled: return "cancelled";
    }
    return "?";
}

Hotspot::Result Hotspot::check() {
    return car_.wifi() == HotspotBackend::Wifi::Off ? Result::WifiOff : Result::Ready;
}

bool Hotspot::slowed_by_wifi() {
    return up_ && is_24ghz(seen_channel_) && car_.wifi() == HotspotBackend::Wifi::Joined;
}

bool Hotspot::stranded(int channel, HotspotBackend::Wifi wifi) const {
    return is_24ghz(channel) && !is_24ghz(channel_) && wifi == HotspotBackend::Wifi::Idle;
}

bool Hotspot::stranded() { return up_ && is_24ghz(seen_channel_) && stranded(seen_channel_, car_.wifi()); }

void Hotspot::take_down() {
    car_.remove();
    up_ = false;
    seen_channel_ = 0;
}

Hotspot::Result Hotspot::ensure(const CancelFn& cancelled) {
    const HotspotBackend::Wifi wifi = car_.wifi();
    if (up_) {
        const int ch = car_.channel();
        const bool left_behind = stranded(ch, wifi);
        if (car_.alive() && !left_behind) {
            if (ch != 0) seen_channel_ = ch;
            LOGI(kTag, "using the access point again (%s, channel %d)", car_.info().ifname.c_str(), seen_channel_);
            return Result::Ready;
        }
        LOGW(kTag, "%s: making a new access point", left_behind ? "left on a 2.4 GHz channel" : "the access point is gone");
        take_down();
    }
    if (wifi == HotspotBackend::Wifi::Off) return Result::WifiOff;
    if (cancelled && cancelled()) return Result::Cancelled;
    if (!cleaned_) {
        cleaned_ = true;
        car_.remove_old();
    }
    const int joined = wifi == HotspotBackend::Wifi::Joined ? car_.wifi_channel() : 0;
    service_ = car_.network_service();
    std::string why;
    const uint64_t t = now_ms();
    const bool made = car_.create(joined ? joined : channel_, why);
    ++made_;
    if (!made) {
        LOGE(kTag, "no access point after %llu ms: %s", id(now_ms() - t), why.c_str());
        const std::string kernel = car_.driver_messages();
        if (!kernel.empty()) LOGE(kTag, "the Wi-Fi driver said:\n%s", kernel.c_str());
        car_.remove();
        return Result::Failed;
    }
    up_ = true;
    seen_channel_ = car_.info().channel;
    LOGI(kTag, "access point is up after %llu ms on channel %d (the car's Wi-Fi: %s%s)", id(now_ms() - t), seen_channel_,
         joined ? "channel " : "not connected", joined ? std::to_string(joined).c_str() : "");
    return Result::Ready;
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
        LOGW(kTag, "connmand changed while the access point was up: %llu -> %llu", id(service_), id(service));
        service_ = service;
    }
    const int ch = car_.channel();
    if (ch != 0 && ch != seen_channel_) {
        LOGW(kTag, "the access point moved from channel %d to %d", seen_channel_, ch);
        seen_channel_ = ch;
    }
    if (car_.alive()) return true;
    LOGW(kTag, "the access point is gone");
    return false;
}

// --- The car ----------------------------------------------------------------------------------

bool parse_iw_joined(const std::string& iw_link) { return iw_link.rfind("Connected", 0) == 0; }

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

bool CarHotspotBackend::create(int channel, std::string& why) {
    if (ap_.create(channel, ip_addr_, airplay_port_)) return true;
    why = ap_.error();
    return false;
}

void CarHotspotBackend::remove() { ap_.remove(); }

void CarHotspotBackend::remove_old() {
    ap_.remove_old_groups();
    ap_.remove();
}

bool CarHotspotBackend::alive() { return ap_.exists(); }

int CarHotspotBackend::channel() {
    const std::string& ifname = ap_.info().ifname;
    return ifname.empty() ? 0 : wifi_chip_channel(ifname);
}

int CarHotspotBackend::wifi_channel() { return wifi_chip_channel("wlan0"); }

HotspotBackend::Wifi CarHotspotBackend::wifi() {
    const int powered = wifi_powered(connman_wifi_properties());
    if (powered == 0) return Wifi::Off;
    const bool joined = parse_iw_joined(run_output("timeout 3 iw dev wlan0 link 2>/dev/null"));
    const int ch = joined ? std::max(1, wifi_channel()) : 0;
    if (ch != joined_channel_) { // asked every few seconds
        if (joined) LOGI(kTag, "the car is connected to a Wi-Fi on channel %d", ch);
        else LOGI(kTag, "the car is no longer connected to a Wi-Fi");
        joined_channel_ = ch;
    }
    return joined ? Wifi::Joined : powered == 1 ? Wifi::Idle : Wifi::Unknown;
}

bool CarHotspotBackend::switch_wifi_on(const std::function<bool()>& cancelled) {
    // The first value switches, the second one is what the car's own screen shows.
    const std::string out = run_output("PATH=$PATH:/usr/local/bin; timeout 6 sdv LINK_wifiEnabled true 2>&1; "
                                       "timeout 6 sdv LINK_wifiUserSelectedEnabled true 2>&1", 400);
    if (!out.empty()) LOGW(kTag, "switching the car's Wi-Fi on: %s", out.c_str());
    // The car may connect to a Wi-Fi it knows right away. An access point made before that would be moved.
    const uint64_t start = now_ms();
    uint64_t on_since = 0;
    while (now_ms() - start < 10000 && !(cancelled && cancelled())) {
        const Wifi w = wifi();
        if (w == Wifi::Joined) break;
        if (w == Wifi::Off) on_since = 0;
        else if (on_since == 0) on_since = now_ms();
        else if (now_ms() - on_since >= 4000) break;
        ::usleep(250000);
    }
    const bool on = wifi() != Wifi::Off;
    LOGI(kTag, "the car's Wi-Fi %s after %llu ms", on ? "is on" : "STAYS OFF", id(now_ms() - start));
    return on;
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

std::string CarHotspotBackend::driver_messages() {
    std::string out = run_output("dmesg | tail -n 300 | grep -aiE 'CFG80211|CFGP2P|p2p|dhd|wlan|vtap|AP/GO|creation failed|not supported' "
                                 "| grep -avE 'audit|flow_ring|reg_notifier|country' | tail -n 14", 1900);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

} // namespace carplay::wireless
