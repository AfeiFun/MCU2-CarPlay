#include "config/phone_book.h"
#include "apple/lockdown.h"
#include "common/log.h"
#include "config/settings.h"
#include "tesla/factory_bluetooth.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "phones";

std::map<std::string, std::string> read_properties(const std::string& path) {
    std::map<std::string, std::string> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos || eq == 0) continue;
        out[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}

// Phones choose these texts: nothing in them may break the files they are written to.
std::string printable(const std::string& s) {
    std::string out;
    for (char c : s) if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) out += c;
    return out;
}

std::string id_text(const std::string& s) {
    std::string out;
    for (char c : printable(s)) if (c != '|' && c != ' ') out += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

bool is_wireless(const std::string& pairing_id) { return pairing_id.rfind(kWirelessIdPrefix, 0) == 0; }
} // namespace

PhoneBook::PhoneBook(std::string state_dir)
    : pairings_dir_(state_dir + "/pairings"), names_path_(state_dir + "/phones.properties"),
      ids_path_(state_dir + "/phone_ids.properties"), names_(read_properties(names_path_)) {
    for (const auto& kv : read_properties(ids_path_)) {
        const size_t bar = kv.second.find('|');
        if (bar != std::string::npos) ids_[kv.first] = {kv.second.substr(0, bar), kv.second.substr(bar + 1)};
    }
}

std::string PhoneBook::name_locked(const std::string& id) const {
    const auto it = names_.find(id);
    return it == names_.end() ? std::string() : it->second;
}

// The phone named the same device over both links, or over the cable the Bluetooth address we paired.
bool PhoneBook::same_device_locked(const std::string& wired_id, const std::string& wireless_id) const {
    const auto w = ids_.find(wired_id);
    if (w == ids_.end() || w->second.device.empty()) return false;
    if (kWirelessIdPrefix + w->second.device == wireless_id) return true;
    const auto a = ids_.find(wireless_id);
    return a != ids_.end() && a->second.device == w->second.device;
}

// Weaker: two phones of one person might share the controller id, so the name has to agree as well.
bool PhoneBook::same_owner_locked(const PairedPhone& wired, const PairedPhone& wireless) const {
    const auto w = ids_.find(wired.wired_id), a = ids_.find(wireless.wireless_id);
    return w != ids_.end() && a != ids_.end() && !w->second.controller.empty() &&
           w->second.controller == a->second.controller && !wired.name.empty() && wired.name == wireless.name;
}

std::vector<PairedPhone> PhoneBook::list(const std::vector<PairedPhone>& wireless) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<PairedPhone> out;
    if (DIR* d = ::opendir(pairings_dir_.c_str())) {
        while (struct dirent* e = ::readdir(d)) {
            const std::string id = lockdown_phone_id_from_file(e->d_name);
            if (!id.empty()) out.push_back({name_locked(id), id, ""});
        }
        ::closedir(d);
    }
    std::vector<PairedPhone> air = wireless;
    for (auto& a : air) {
        const std::string known = name_locked(a.wireless_id); // newer than the name from pairing
        if (!known.empty()) a.name = known;
    }
    // Certain matches first, so that a weaker one cannot take their place.
    const std::function<bool(const PairedPhone&, const PairedPhone&)> rules[] = {
        [&](const PairedPhone& w, const PairedPhone& a) { return same_device_locked(w.wired_id, a.wireless_id); },
        [&](const PairedPhone& w, const PairedPhone& a) { return same_owner_locked(w, a); },
    };
    for (const auto& same : rules) {
        for (auto a = air.begin(); a != air.end();) {
            const auto w = std::find_if(out.begin(), out.end(), [&](const PairedPhone& p) {
                return p.wireless_id.empty() && same(p, *a);
            });
            if (w == out.end()) { ++a; continue; }
            w->wireless_id = a->wireless_id;
            if (w->name.empty()) w->name = a->name;
            a = air.erase(a);
        }
    }
    out.insert(out.end(), air.begin(), air.end());
    std::sort(out.begin(), out.end(), [](const PairedPhone& a, const PairedPhone& b) {
        if (a.name.empty() != b.name.empty()) return b.name.empty();
        if (a.name != b.name) return a.name < b.name;
        return a.wired_id != b.wired_id ? a.wired_id < b.wired_id : a.wireless_id < b.wireless_id;
    });
    return out;
}

void PhoneBook::remember(const std::string& pairing_id, const std::string& name,
                         const std::string& controller_id, const std::string& device_id) {
    if (pairing_id.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    Identity id{id_text(controller_id), id_text(device_id)};
    if (!(id == Identity{}) && !(ids_[pairing_id] == id)) {
        ids_[pairing_id] = id;
        if (!save_ids_locked()) LOGW(kTag, "cannot save phone ids");
    }
    const std::string clean = printable(name), before = name_locked(pairing_id);
    if (clean.empty() || clean == before) return;
    // Renamed: its other pairing goes along, or the two would fall apart.
    if (!before.empty() && !id.controller.empty()) {
        for (const auto& kv : ids_) {
            if (kv.second.controller == id.controller && name_locked(kv.first) == before) names_[kv.first] = clean;
        }
    }
    names_[pairing_id] = clean;
    if (!save_names_locked()) LOGW(kTag, "cannot save phone names");
}

std::string PhoneBook::bluetooth_address(const std::string& pairing_id) const {
    if (is_wireless(pairing_id)) return normalize_bt_address(pairing_id.substr(std::strlen(kWirelessIdPrefix)));
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = ids_.find(pairing_id);
    return it == ids_.end() ? std::string() : normalize_bt_address(it->second.device);
}

bool PhoneBook::forget(const std::string& pairing_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!is_wireless(pairing_id)) {
        const std::string file = pairings_dir_ + "/" + lockdown_pairing_file(pairing_id);
        if (::unlink(file.c_str()) != 0 && errno != ENOENT) {
            LOGE(kTag, "cannot remove pairing: %s", std::strerror(errno));
            return false;
        }
    }
    if (names_.erase(pairing_id) > 0) save_names_locked();
    if (ids_.erase(pairing_id) > 0) save_ids_locked();
    LOGI(kTag, "%s pairing removed at the user's request", is_wireless(pairing_id) ? "wireless" : "cable");
    return true;
}

bool PhoneBook::save_names_locked() const {
    std::string out;
    for (const auto& kv : names_) out += kv.first + "=" + kv.second + "\n";
    return write_file_atomic(names_path_, out);
}

bool PhoneBook::save_ids_locked() const {
    std::string out;
    for (const auto& kv : ids_) out += kv.first + "=" + kv.second.controller + "|" + kv.second.device + "\n";
    return write_file_atomic(ids_path_, out);
}

} // namespace carplay
