#include "wireless/wifi_p2p_ap.h"
#include "wireless/bsa_client.h"
#include "common/log.h"
#include "net/posix_stack.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace carplay::wireless {

namespace {
constexpr const char* kTag = "wifi_ap";

// Stable libdbus-1 C ABI definitions (unchanged since D-Bus 1.0)
constexpr int kDbusBusSystem = 1;
constexpr int kDbusTypeInvalid = 0;
constexpr int kDbusTypeByte = 'y';
constexpr int kDbusTypeUint16 = 'q';
constexpr int kDbusTypeInt32 = 'i';
constexpr int kDbusTypeUint32 = 'u';
constexpr int kDbusTypeString = 's';
constexpr int kDbusTypeObjectPath = 'o';
constexpr int kDbusTypeArray = 'a';
constexpr int kDbusTypeVariant = 'v';
constexpr int kDbusTypeDictEntry = 'e';

struct DBusConnection;
struct DBusMessage;

struct DBusError {
    const char* name;
    const char* message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void* padding1;
};

struct DBusMessageIter {
    void* dummy1;
    void* dummy2;
    uint32_t dummy3;
    int dummy4;
    int dummy5;
    int dummy6;
    int dummy7;
    int dummy8;
    int dummy9;
    int dummy10;
    int dummy11;
    int pad1;
    void* pad2;
    void* pad3;
};

constexpr const char* kWpaDest = "fi.w1.wpa_supplicant1";
constexpr const char* kWpaRootPath = "/fi/w1/wpa_supplicant1";
constexpr const char* kWpaRootIface = "fi.w1.wpa_supplicant1";
constexpr const char* kWpaIface = "fi.w1.wpa_supplicant1.Interface";
constexpr const char* kWpaP2pIface = "fi.w1.wpa_supplicant1.Interface.P2PDevice";
constexpr const char* kWpaGroupIface = "fi.w1.wpa_supplicant1.Group";
constexpr const char* kDbusPropsIface = "org.freedesktop.DBus.Properties";

int run_cmd(const std::string& cmd) {
    LOGD(kTag, "exec: %s", cmd.c_str());
    return std::system(cmd.c_str());
}

bool read_iface_mac(const std::string& ifname, std::array<uint8_t, 6>& out_mac) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ - 1);
    bool ok = (::ioctl(fd, SIOCGIFHWADDR, &ifr) == 0);
    ::close(fd);
    if (ok) std::memcpy(out_mac.data(), ifr.ifr_hwaddr.sa_data, 6);
    return ok;
}
} // namespace

uint8_t freq_mhz_to_channel(uint16_t freq_mhz) {
    if (freq_mhz == 2484) return 14;
    if (freq_mhz >= 2412 && freq_mhz <= 2472) {
        return static_cast<uint8_t>((freq_mhz - 2407) / 5);
    }
    if (freq_mhz >= 5180 && freq_mhz <= 5885) {
        return static_cast<uint8_t>((freq_mhz - 5000) / 5);
    }
    return 149;
}

struct WifiP2pAp::DbusApi {
    void (*dbus_error_init)(DBusError*) = nullptr;
    void (*dbus_error_free)(DBusError*) = nullptr;
    uint32_t (*dbus_error_is_set)(const DBusError*) = nullptr;
    DBusConnection* (*dbus_bus_get)(int type, DBusError*) = nullptr;
    void (*dbus_connection_unref)(DBusConnection*) = nullptr;
    DBusMessage* (*dbus_message_new_method_call)(const char* bus_name, const char* path,
                                                 const char* iface, const char* method) = nullptr;
    void (*dbus_message_unref)(DBusMessage*) = nullptr;
    DBusMessage* (*dbus_connection_send_with_reply_and_block)(
        DBusConnection*, DBusMessage*, int timeout_ms, DBusError*) = nullptr;

    void (*dbus_message_iter_init_append)(DBusMessage*, DBusMessageIter*) = nullptr;
    uint32_t (*dbus_message_iter_append_basic)(DBusMessageIter*, int type, const void* val) = nullptr;
    uint32_t (*dbus_message_iter_open_container)(DBusMessageIter*, int type,
                                                 const char* sig, DBusMessageIter* sub) = nullptr;
    uint32_t (*dbus_message_iter_close_container)(DBusMessageIter*, DBusMessageIter* sub) = nullptr;

    uint32_t (*dbus_message_iter_init)(DBusMessage*, DBusMessageIter*) = nullptr;
    int (*dbus_message_iter_get_arg_type)(DBusMessageIter*) = nullptr;
    int (*dbus_message_iter_get_element_type)(DBusMessageIter*) = nullptr;
    uint32_t (*dbus_message_iter_next)(DBusMessageIter*) = nullptr;
    void (*dbus_message_iter_recurse)(DBusMessageIter*, DBusMessageIter* sub) = nullptr;
    void (*dbus_message_iter_get_basic)(DBusMessageIter*, void* value) = nullptr;
    void (*dbus_message_iter_get_fixed_array)(DBusMessageIter*, void* value, int* n_elements) = nullptr;
};

WifiP2pAp::~WifiP2pAp() {
    if (conn_ && dbus_ && dbus_->dbus_connection_unref) {
        dbus_->dbus_connection_unref(static_cast<DBusConnection*>(conn_));
        conn_ = nullptr;
    }
    delete dbus_;
    dbus_ = nullptr;
}

bool WifiP2pAp::load_dbus() {
    if (dbus_) return true;
    dl_dbus_ = ::dlopen("libdbus-1.so.3", RTLD_LAZY);
    if (!dl_dbus_) dl_dbus_ = ::dlopen("/usr/lib64/libdbus-1.so.3", RTLD_LAZY);
    if (!dl_dbus_) dl_dbus_ = ::dlopen("/lib64/libdbus-1.so.3", RTLD_LAZY);
    if (!dl_dbus_) {
        LOGE(kTag, "dlopen(libdbus-1.so.3) failed: %s", ::dlerror());
        return false;
    }

    auto* api = new DbusApi();
#define LOAD_DBUS(fn) \
    do { \
        api->fn = reinterpret_cast<decltype(api->fn)>(::dlsym(dl_dbus_, #fn)); \
        if (!api->fn) { \
            LOGE(kTag, "dlsym(%s) failed", #fn); \
            delete api; \
            return false; \
        } \
    } while (0)

    LOAD_DBUS(dbus_error_init);
    LOAD_DBUS(dbus_error_free);
    LOAD_DBUS(dbus_error_is_set);
    LOAD_DBUS(dbus_bus_get);
    LOAD_DBUS(dbus_connection_unref);
    LOAD_DBUS(dbus_message_new_method_call);
    LOAD_DBUS(dbus_message_unref);
    LOAD_DBUS(dbus_connection_send_with_reply_and_block);
    LOAD_DBUS(dbus_message_iter_init_append);
    LOAD_DBUS(dbus_message_iter_append_basic);
    LOAD_DBUS(dbus_message_iter_open_container);
    LOAD_DBUS(dbus_message_iter_close_container);
    LOAD_DBUS(dbus_message_iter_init);
    LOAD_DBUS(dbus_message_iter_get_arg_type);
    LOAD_DBUS(dbus_message_iter_get_element_type);
    LOAD_DBUS(dbus_message_iter_next);
    LOAD_DBUS(dbus_message_iter_recurse);
    LOAD_DBUS(dbus_message_iter_get_basic);
    LOAD_DBUS(dbus_message_iter_get_fixed_array);
#undef LOAD_DBUS

    dbus_ = api;
    return true;
}

bool WifiP2pAp::connect() {
    if (conn_) return true;
    if (!load_dbus()) return false;
    DBusError err{};
    dbus_->dbus_error_init(&err);
    conn_ = dbus_->dbus_bus_get(kDbusBusSystem, &err);
    if (!conn_ || dbus_->dbus_error_is_set(&err)) {
        LOGE(kTag, "dbus_bus_get(SYSTEM) failed: %s", err.message ? err.message : "unknown");
        dbus_->dbus_error_free(&err);
        conn_ = nullptr;
        return false;
    }
    return true;
}

bool WifiP2pAp::fail(std::string why) {
    error_ = std::move(why);
    return false;
}

bool WifiP2pAp::call(const std::string& path, const char* iface, const char* method, const std::string& object_arg,
                     std::string* error) {
    DBusMessage* req = dbus_->dbus_message_new_method_call(kWpaDest, path.c_str(), iface, method);
    if (!req) return false;
    if (!object_arg.empty()) {
        DBusMessageIter it{};
        dbus_->dbus_message_iter_init_append(req, &it);
        const char* obj = object_arg.c_str();
        dbus_->dbus_message_iter_append_basic(&it, kDbusTypeObjectPath, &obj);
    }
    DBusError err{};
    dbus_->dbus_error_init(&err);
    DBusMessage* rep = dbus_->dbus_connection_send_with_reply_and_block(static_cast<DBusConnection*>(conn_), req, 3000, &err);
    dbus_->dbus_message_unref(req);
    const bool ok = rep && !dbus_->dbus_error_is_set(&err);
    if (!ok && error) *error = err.message ? err.message : "no reply";
    if (rep) dbus_->dbus_message_unref(rep);
    dbus_->dbus_error_free(&err);
    return ok;
}

void* WifiP2pAp::get_property(const std::string& path, const char* iface, const char* prop) {
    DBusMessage* req = dbus_->dbus_message_new_method_call(kWpaDest, path.c_str(), kDbusPropsIface, "Get");
    if (!req) return nullptr;
    DBusMessageIter it{};
    dbus_->dbus_message_iter_init_append(req, &it);
    dbus_->dbus_message_iter_append_basic(&it, kDbusTypeString, &iface);
    dbus_->dbus_message_iter_append_basic(&it, kDbusTypeString, &prop);
    DBusError e{};
    dbus_->dbus_error_init(&e);
    DBusMessage* rep = dbus_->dbus_connection_send_with_reply_and_block(static_cast<DBusConnection*>(conn_), req, 4000, &e);
    dbus_->dbus_message_unref(req);
    if (rep && dbus_->dbus_error_is_set(&e)) {
        dbus_->dbus_message_unref(rep);
        rep = nullptr;
    }
    dbus_->dbus_error_free(&e);
    return rep;
}

std::string WifiP2pAp::get_string(const std::string& path, const char* iface, const char* prop) {
    auto* rep = static_cast<DBusMessage*>(get_property(path, iface, prop));
    if (!rep) return {};
    std::string out;
    DBusMessageIter it{}, var{};
    if (dbus_->dbus_message_iter_init(rep, &it) &&
        dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeVariant) {
        dbus_->dbus_message_iter_recurse(&it, &var);
        const int vt = dbus_->dbus_message_iter_get_arg_type(&var);
        if (vt == kDbusTypeString || vt == kDbusTypeObjectPath) {
            const char* s = nullptr;
            dbus_->dbus_message_iter_get_basic(&var, &s);
            if (s) out = s;
        }
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

std::vector<uint8_t> WifiP2pAp::get_bytes(const std::string& path, const char* iface, const char* prop) {
    auto* rep = static_cast<DBusMessage*>(get_property(path, iface, prop));
    if (!rep) return {};
    std::vector<uint8_t> out;
    DBusMessageIter it{}, var{}, arr{};
    if (dbus_->dbus_message_iter_init(rep, &it) &&
        dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeVariant) {
        dbus_->dbus_message_iter_recurse(&it, &var);
        if (dbus_->dbus_message_iter_get_arg_type(&var) == kDbusTypeArray &&
            dbus_->dbus_message_iter_get_element_type(&var) == kDbusTypeByte) {
            dbus_->dbus_message_iter_recurse(&var, &arr);
            const uint8_t* ptr = nullptr;
            int n = 0;
            dbus_->dbus_message_iter_get_fixed_array(&arr, &ptr, &n);
            if (ptr && n > 0) out.assign(ptr, ptr + n);
        }
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

uint16_t WifiP2pAp::get_u16(const std::string& path, const char* iface, const char* prop, uint16_t def) {
    auto* rep = static_cast<DBusMessage*>(get_property(path, iface, prop));
    if (!rep) return def;
    uint16_t out = def;
    DBusMessageIter it{}, var{};
    if (dbus_->dbus_message_iter_init(rep, &it) &&
        dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeVariant) {
        dbus_->dbus_message_iter_recurse(&it, &var);
        const int vt = dbus_->dbus_message_iter_get_arg_type(&var);
        if (vt == kDbusTypeUint16) {
            dbus_->dbus_message_iter_get_basic(&var, &out);
        } else if (vt == kDbusTypeInt32) {
            int32_t v = 0;
            dbus_->dbus_message_iter_get_basic(&var, &v);
            out = static_cast<uint16_t>(v);
        } else if (vt == kDbusTypeUint32) {
            uint32_t v = 0;
            dbus_->dbus_message_iter_get_basic(&var, &v);
            out = static_cast<uint16_t>(v);
        }
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

std::vector<std::string> WifiP2pAp::interfaces() {
    std::vector<std::string> out;
    auto* rep = static_cast<DBusMessage*>(get_property(kWpaRootPath, kWpaRootIface, "Interfaces"));
    if (!rep) return out;
    DBusMessageIter it{}, var{}, arr{};
    if (dbus_->dbus_message_iter_init(rep, &it) &&
        dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeVariant) {
        dbus_->dbus_message_iter_recurse(&it, &var);
        if (dbus_->dbus_message_iter_get_arg_type(&var) == kDbusTypeArray) {
            dbus_->dbus_message_iter_recurse(&var, &arr);
            while (dbus_->dbus_message_iter_get_arg_type(&arr) == kDbusTypeObjectPath) {
                const char* p = nullptr;
                dbus_->dbus_message_iter_get_basic(&arr, &p);
                if (p) out.emplace_back(p);
                dbus_->dbus_message_iter_next(&arr);
            }
        }
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

bool WifiP2pAp::create(int freq_mhz, const std::string& ip_addr, uint16_t airplay_port) {
    info_ = WifiP2pApInfo{};
    error_.clear();
    if (!connect()) return fail("no system D-Bus");

    std::string wlan0_path;
    for (const auto& p : interfaces()) if (get_string(p, kWpaIface, "Ifname") == "wlan0") wlan0_path = p;
    if (wlan0_path.empty()) return fail("wpa_supplicant does not have wlan0 (is the car's Wi-Fi on?)");

    // P2PDevice.GroupAdd({'frequency': int32(freq_mhz)}) on wlan0.
    DBusMessage* req = dbus_->dbus_message_new_method_call(kWpaDest, wlan0_path.c_str(), kWpaP2pIface, "GroupAdd");
    if (!req) return fail("out of memory");
    {
        DBusMessageIter it{}, dict{}, entry{}, var{};
        dbus_->dbus_message_iter_init_append(req, &it);
        dbus_->dbus_message_iter_open_container(&it, kDbusTypeArray, "{sv}", &dict);
        dbus_->dbus_message_iter_open_container(&dict, kDbusTypeDictEntry, nullptr, &entry);
        const char* key = "frequency";
        dbus_->dbus_message_iter_append_basic(&entry, kDbusTypeString, &key);
        dbus_->dbus_message_iter_open_container(&entry, kDbusTypeVariant, "i", &var);
        int32_t f32 = static_cast<int32_t>(freq_mhz);
        dbus_->dbus_message_iter_append_basic(&var, kDbusTypeInt32, &f32);
        dbus_->dbus_message_iter_close_container(&entry, &var);
        dbus_->dbus_message_iter_close_container(&dict, &entry);
        dbus_->dbus_message_iter_close_container(&it, &dict);
    }
    DBusError err{};
    dbus_->dbus_error_init(&err);
    DBusMessage* rep = dbus_->dbus_connection_send_with_reply_and_block(static_cast<DBusConnection*>(conn_), req, 5000, &err);
    dbus_->dbus_message_unref(req);
    if (!rep || dbus_->dbus_error_is_set(&err)) {
        // wpa_supplicant says "Did not receive correct message arguments" whatever went wrong.
        const std::string text = err.message ? err.message : "no reply";
        dbus_->dbus_error_free(&err);
        if (rep) dbus_->dbus_message_unref(rep);
        return fail("P2PDevice.GroupAdd(freq=" + std::to_string(freq_mhz) + ") refused: " + text +
                    " (it says so for any reason; the driver knows better)");
    }
    dbus_->dbus_message_unref(rep);
    LOGI(kTag, "P2PDevice.GroupAdd(freq=%d) accepted, waiting for p2p-wlan0-*...", freq_mhz);

    // The interface and its Group object appear after about 100 ms.
    std::string group_path;
    for (int i = 0; i < 40 && group_path.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        for (const auto& p : interfaces()) {
            const std::string ifn = get_string(p, kWpaIface, "Ifname");
            if (ifn.rfind("p2p-wlan0-", 0) != 0) continue;
            info_.dbus_iface_path = p;
            info_.ifname = ifn;
            const std::string gp = get_string(p, kWpaP2pIface, "Group");
            if (gp.empty() || gp == "/") continue;
            group_path = gp;
            break; // info_ has to stay with this one
        }
    }
    if (group_path.empty()) {
        return fail(info_.ifname.empty() ? "no p2p-wlan0-* interface appeared" : info_.ifname + " appeared, but no group on it");
    }

    const auto ssid_bytes = get_bytes(group_path, kWpaGroupIface, "SSID");
    const auto bssid_bytes = get_bytes(group_path, kWpaGroupIface, "BSSID");
    info_.ssid.assign(reinterpret_cast<const char*>(ssid_bytes.data()), ssid_bytes.size());
    info_.passphrase = get_string(group_path, kWpaGroupIface, "Passphrase");
    info_.frequency_mhz = get_u16(group_path, kWpaGroupIface, "Frequency", static_cast<uint16_t>(freq_mhz));
    info_.channel = freq_mhz_to_channel(info_.frequency_mhz);
    info_.ip_address = ip_addr;
    if (bssid_bytes.size() == 6) std::memcpy(info_.bssid.data(), bssid_bytes.data(), 6);
    else read_iface_mac(info_.ifname, info_.bssid);
    if (info_.ssid.empty() || info_.passphrase.empty()) return fail("the group has no SSID or passphrase");

    if (!install_ip_and_firewall(info_.ifname, ip_addr, airplay_port)) return fail("address or firewall refused");
    LOGI(kTag, "P2P group ready: if=%s freq=%u (channel %u) ip=%s", info_.ifname.c_str(), info_.frequency_mhz,
         info_.channel, info_.ip_address.c_str());
    return true;
}

bool WifiP2pAp::group_exists() {
    if (info_.dbus_iface_path.empty() || !connect()) return false;
    const std::string gp = get_string(info_.dbus_iface_path, kWpaP2pIface, "Group");
    return !gp.empty() && gp != "/" && get_string(info_.dbus_iface_path, kWpaIface, "Ifname") == info_.ifname;
}

bool WifiP2pAp::install_ip_and_firewall(const std::string& ifname, const std::string& ip_addr,
                                        uint16_t airplay_port) {
    if (run_cmd("ip addr flush dev " + ifname + " && ip addr add " + ip_addr +
                "/24 dev " + ifname + " && ip link set " + ifname + " up") != 0) {
        LOGE(kTag, "Failed to assign %s/24 to %s", ip_addr.c_str(), ifname.c_str());
        return false;
    }
    // Earlier versions admitted everything on the interface, and a killed run leaves its rule behind.
    run_cmd("while iptables -D INPUT -i " + ifname + " -j ACCEPT 2>/dev/null; do :; done");
    const std::string range = std::to_string(kPosixPortFirst) + ":" + std::to_string(kPosixPortLast);
    for (const std::string& match : {std::string("-p udp --dport 67"), std::string("-p udp --dport 5353"),
                                     "-p tcp --dport " + std::to_string(airplay_port),
                                     "-p tcp --dport " + range, "-p udp --dport " + range}) {
        const std::string rule = "INPUT -i " + ifname + " " + match + " -j ACCEPT";
        if (run_cmd("iptables -C " + rule + " 2>/dev/null || iptables -I " + rule) != 0) {
            LOGE(kTag, "iptables refused: %s", rule.c_str());
            remove_firewall();
            return false;
        }
        firewall_rules_.push_back(rule);
    }
    return true;
}

void WifiP2pAp::remove_firewall() {
    for (const auto& rule : firewall_rules_) run_cmd("iptables -D " + rule + " 2>/dev/null || true");
    firewall_rules_.clear();
}

// P2PDevice.Disconnect on the group's own interface is wpa_supplicant's regular removal: it also has the
// driver remove its interface. On wlan0 the same call would only disconnect the car from its Wi-Fi.
void WifiP2pAp::remove_group(const std::string& path, const std::string& ifname) {
    if (ifname.rfind("p2p-wlan0-", 0) != 0) return;
    const std::string sys = "/sys/class/net/" + ifname;
    const auto gone = [&] { return ::access(sys.c_str(), F_OK) != 0; };
    const uint64_t t = now_ms();
    std::string err;
    if (!path.empty() && connect()) {
        if (!call(path, kWpaP2pIface, "Disconnect", "", &err)) LOGW(kTag, "Disconnect(%s): %s", ifname.c_str(), err.c_str());
        for (int i = 0; i < 20 && !gone(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!gone()) {
            LOGW(kTag, "%s is still there, removing it the hard way", ifname.c_str());
            call(kWpaRootPath, kWpaRootIface, "RemoveInterface", path, &err);
        }
    }
    if (!gone()) run_cmd("iw dev " + ifname + " del 2>/dev/null || true");
    LOGI(kTag, "%s %s after %llu ms", ifname.c_str(), gone() ? "removed" : "COULD NOT BE REMOVED",
         static_cast<unsigned long long>(now_ms() - t));
}

void WifiP2pAp::remove() {
    remove_firewall();
    if (!info_.ifname.empty()) remove_group(info_.dbus_iface_path, info_.ifname);
    info_ = WifiP2pApInfo{};
}

void WifiP2pAp::forget() {
    remove_firewall();
    info_ = WifiP2pApInfo{};
}

void WifiP2pAp::remove_stale() {
    if (connect()) {
        for (const auto& p : interfaces()) {
            const std::string ifn = get_string(p, kWpaIface, "Ifname");
            if (ifn.rfind("p2p-wlan0-", 0) != 0) continue;
            LOGW(kTag, "%s is left over from before, removing it", ifn.c_str());
            remove_group(p, ifn);
        }
    }
    // What wpa_supplicant does not know (any more).
    if (DIR* d = ::opendir("/sys/class/net")) {
        std::vector<std::string> left;
        while (const dirent* e = ::readdir(d)) if (std::string(e->d_name).rfind("p2p-wlan0-", 0) == 0) left.push_back(e->d_name);
        ::closedir(d);
        for (const auto& ifn : left) remove_group("", ifn);
    }
}

} // namespace carplay::wireless
