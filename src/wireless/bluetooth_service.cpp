#include "wireless/bluetooth_service.h"

#include "common/exec.h"
#include "common/log.h"

#include <sys/stat.h>

namespace carplay::wireless {

namespace {
constexpr const char* kTag = "bt_service";
constexpr const char* kSocket = "/var/run/bsa_server/bt-daemon-socket";

unsigned long long ms(uint64_t v) { return static_cast<unsigned long long>(v); }
} // namespace

BluetoothService::BluetoothService(Probe probe, Timing timing) : probe_(std::move(probe)), timing_(timing) {}

BluetoothService::Probe BluetoothService::car() {
    Probe p;
    p.server = []() -> uint64_t {
        struct stat st{};
        if (::stat(kSocket, &st) != 0 || !S_ISSOCK(st.st_mode)) return 0;
        // The time as well: a file system may give the same number again.
        const uint64_t made = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ull +
                              static_cast<uint64_t>(st.st_mtim.tv_nsec);
        const uint64_t id = static_cast<uint64_t>(st.st_ino) * 0x9E3779B97F4A7C15ull ^ made;
        return id ? id : 1;
    };
    p.stack = [] {
        return run_output("timeout 1 dbus-send --system --print-reply --reply-timeout=800 --dest=org.freedesktop.DBus "
                          "/org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner "
                          "string:com.tesla.BluetoothStack 2>/dev/null").find("boolean true") != std::string::npos;
    };
    return p;
}

BluetoothService::State BluetoothService::check(uint64_t now) {
    const uint64_t id = probe_.server();
    if (id == 0) {
        if (!down_logged_) LOGI(kTag, "the car's Bluetooth service is not running");
        down_logged_ = true;
        seen_ = 0;
        ready_ = false;
        return State::Down;
    }
    if (id != seen_) {
        if (down_logged_) LOGI(kTag, "the car's Bluetooth service has started");
        down_logged_ = false;
        seen_ = id;
        seen_since_ = now;
        next_look_ = 0;
        ready_ = false;
    }
    if (ready_) return State::Ready;
    if (now >= next_look_) {
        next_look_ = now + timing_.stack_ms;
        ready_ = probe_.stack();
        if (ready_) LOGI(kTag, "the car's Bluetooth is ready (%llu ms after it was seen)", ms(now - seen_since_));
    }
    if (!ready_ && now - seen_since_ >= timing_.alone_ms) {
        LOGW(kTag, "the car's own Bluetooth program is not there after %llu ms: going on without it", ms(now - seen_since_));
        ready_ = true;
    }
    return ready_ ? State::Ready : State::Starting;
}

bool BluetoothService::waiting(uint64_t now) {
    if (!waits_ || now - last_ > timing_.gap_ms) {
        waits_ = true;
        since_ = now;
    }
    last_ = now;
    return now - since_ >= timing_.error_ms;
}

void BluetoothService::usable(uint64_t now) {
    if (waits_) LOGI(kTag, "waited %llu ms for the car's Bluetooth", ms(now - since_));
    waits_ = false;
}

} // namespace carplay::wireless
