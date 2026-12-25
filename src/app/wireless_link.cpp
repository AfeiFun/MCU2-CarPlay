#include "app/wireless_link.h"

#include "common/exec.h"
#include "common/log.h"
#include "net/posix_stack.h"
#include "wireless/iap2_wireless.h"
#include "wireless/mini_dhcp_mdns.h"
#include "wireless/wifi_p2p_ap.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <utility>

namespace carplay {

using namespace carplay::wireless;

namespace {
constexpr const char* kTag = "wl_link";
constexpr int kCallMs = 45000;           // a cold RFCOMM setup can take well over 15 s
constexpr int kBootstrapMs = 30000;
constexpr int kLingerMs = 2000;          // Bluetooth stays up this long after the invitation
constexpr int kJoinMs = 30000;           // from there to CarPlay over Wi-Fi
constexpr int kPairingMs = 60000;
constexpr uint64_t kStableMs = 30000;
constexpr uint32_t kSilenceMs = 15000;
constexpr int kMaxHotspotFailures = 3;   // every one may cost the car its network for a moment
constexpr uint64_t kCheckMs = 2000;      // for something the user has to do in the car
constexpr uint64_t kWatchMs = 10000;
constexpr uint64_t kExplainMs = 30000;   // to read why the phone just paired was not added

const char* phase_text(WirelessPhase p) {
    switch (p) {
        case WirelessPhase::Off: return "off";
        case WirelessPhase::NoPhone: return "no phone";
        case WirelessPhase::Waiting: return "waiting";
        case WirelessPhase::Connecting: return "connecting";
        case WirelessPhase::Unavailable: return "unavailable";
        case WirelessPhase::Pairing: return "pairing";
    }
    return "?";
}

const char* issue_text(WirelessIssue i) {
    switch (i) {
        case WirelessIssue::None: return "";
        case WirelessIssue::Bluetooth: return ": the car's Bluetooth service cannot be reached";
        case WirelessIssue::Hotspot: return ": no access point";
        case WirelessIssue::WifiOff: return ": the car's Wi-Fi is off";
        case WirelessIssue::WifiJoined: return ": the car is connected to a Wi-Fi";
        case WirelessIssue::FactoryPairing: return ": the phone is also paired with the car's own Bluetooth";
    }
    return "";
}

std::array<uint8_t, 4> ipv4_bytes(const std::string& s) {
    std::array<uint8_t, 4> out{};
    ::inet_pton(AF_INET, s.c_str(), out.data());
    return out;
}
} // namespace

// Song information arrives on a link of its own inside the session. The phone may open it again.
struct WirelessLink::Tunnel {
    Tunnel(const MfiAuth& mfi, Iap2CarPlayConfig cfg, const Hooks& hooks)
        : thread_([this, &mfi, cfg = std::move(cfg), &hooks] { run(mfi, cfg, hooks); }) {}
    ~Tunnel() {
        cancel_.store(true);
        cv_.notify_all();
        thread_.join();
    }
    void offer(std::shared_ptr<IapTunnel> stream) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            next_ = std::move(stream);
        }
        cv_.notify_all();
    }

private:
    void run(const MfiAuth& mfi, const Iap2CarPlayConfig& cfg, const Hooks& hooks) {
        while (!cancel_.load()) {
            std::shared_ptr<IapTunnel> stream;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(500), [&] { return cancel_.load() || next_; });
                stream = std::move(next_);
                next_.reset();
            }
            if (!stream || cancel_.load()) continue;
            Iap2SessionRunner runner(*stream, mfi, cfg);
            runner.set_callbacks([] { LOGI(kTag, "iAP2 tunnel ready"); }, hooks.on_now_playing, hooks.on_artwork);
            runner.run(cancel_);
            LOGI(kTag, "iAP2 tunnel ended");
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::shared_ptr<IapTunnel> next_;
    std::atomic<bool> cancel_{false};
    std::thread thread_; // last: it uses the rest
};

WirelessLink::WirelessLink(const MfiAuth& mfi, AirPlayPairingStore& hap_store, AirPlayServerConfig cfg,
                           Params params, Hooks hooks)
    : mfi_(mfi), hap_store_(hap_store), cfg_([&] { cfg.peer_timeout_ms = kSilenceMs; return std::move(cfg); }()),
      params_(std::move(params)), hooks_(std::move(hooks)),
      store_path_(params_.state_dir + "/wireless_bt.properties"),
      car_wifi_(params_.freq_mhz, params_.ap_ip, cfg_.port),
      hotspot_(car_wifi_, freq_mhz_to_channel(static_cast<uint16_t>(params_.freq_mhz))) {
    store_.load(store_path_);
}

WirelessLink::~WirelessLink() {
    stop();
}

void WirelessLink::start() {
    if (thread_.joinable()) return;
    stop_.store(false);
    thread_ = std::thread([this] { worker(); });
}

void WirelessLink::request_stop() {
    stop_.store(true);
    kick();
}

void WirelessLink::stop() {
    request_stop();
    if (thread_.joinable()) thread_.join();
}

void WirelessLink::kick() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        kicked_ = true;
    }
    cv_.notify_all();
}

void WirelessLink::pause(int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return kicked_; });
    kicked_ = false;
}

void WirelessLink::restart_session() {
    restart_.store(true);
    kick();
}

void WirelessLink::call_now() {
    call_now_.store(true);
    kick();
}

void WirelessLink::set_pairing(bool on) {
    if (on && session_live_.load()) return;
    pairing_.store(on);
    kick();
}

bool WirelessLink::interrupted() const {
    return stop_.load() || restart_.load() || (pairing_.load() && !session_live_.load()) ||
           hooks_.permit() != LinkArbiter::Permit::Go;
}

bool WirelessLink::wait_closed(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !open_; });
}

// --- Phones -----------------------------------------------------------------------------------

std::vector<PairedPhone> WirelessLink::phones() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<PairedPhone> out;
    for (const auto& d : store_.list()) out.push_back({d.name, "", kWirelessIdPrefix + format_bd_addr(d.addr)});
    return out;
}

std::string WirelessLink::current_phone_id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_ ? kWirelessIdPrefix + format_bd_addr(*current_) : std::string();
}

void WirelessLink::forget(const std::string& id) {
    if (id.rfind(kWirelessIdPrefix, 0) != 0) return;
    const auto addr = parse_bd_addr(id.substr(std::strlen(kWirelessIdPrefix)));
    if (!addr) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!store_.remove(*addr)) return;
        if (!store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        forgotten_.push_back(*addr);
    }
    LOGI(kTag, "wireless phone removed at the user's request");
    kick();
}

// The phone that worked last, otherwise one after the other. Not one that is blocked.
std::optional<BdAddr> WirelessLink::next_target() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BdAddr> all;
    const auto only = parse_bd_addr(params_.bt_mac);
    for (const auto& d : store_.list()) {
        if ((!only || d.addr == *only) && !blocked_.count(d.addr)) all.push_back(d.addr);
    }
    if (all.empty()) return std::nullopt;
    auto it = last_target_ ? std::find(all.begin(), all.end(), *last_target_) : all.end();
    if (it == all.end()) return all.front();
    if (target_worked_ || ++it != all.end()) return *it;
    return all.front();
}

// --- Worker -----------------------------------------------------------------------------------

void WirelessLink::set_status(WirelessPhase phase, WirelessIssue issue, std::string phone) {
    WirelessStatus s;
    s.phase = phase;
    s.issue = issue;
    s.phone = std::move(phone);
    publish(std::move(s));
}

void WirelessLink::publish(WirelessStatus s) {
    if (s == status_) return;
    if (s.phase != status_.phase || s.issue != status_.issue) {
        LOGI(kTag, "state: %s%s", phase_text(s.phase), issue_text(s.issue));
    }
    status_ = s;
    if (hooks_.on_status) hooks_.on_status(s);
}

WirelessIssue WirelessLink::issue_of(Hotspot::Result r) {
    return r == Hotspot::Result::WifiOff ? WirelessIssue::WifiOff
         : r == Hotspot::Result::WifiJoined ? WirelessIssue::WifiJoined : WirelessIssue::Hotspot;
}

bool WirelessLink::ensure_bluetooth() {
    if (bsa_.is_connected()) return true;
    if (!overlay_done_ && !params_.bt_overlay_script.empty()) {
        // Does nothing when it is already in place; otherwise the car's Bluetooth restarts once.
        const int rc = std::system(("sh '" + params_.bt_overlay_script + "' apply").c_str());
        if (rc != 0) LOGW(kTag, "Bluetooth overlay script failed (%d)", rc);
        overlay_done_ = true; // also after a failure: every try could interrupt the car's Bluetooth
    }
    if (!bsa_.connect()) {
        LOGE(kTag, "cannot reach the car's Bluetooth service");
        return false;
    }
    bsa_.get_local_config(car_mac_, &car_name_);
    std::vector<PairedBtDevice> devices;
    {
        std::lock_guard<std::mutex> lk(mu_);
        devices = store_.list();
    }
    for (const auto& d : devices) if (d.has_link_key) bsa_.add_device_link_key(d);
    return true;
}

void WirelessLink::drop_bluetooth() {
    if (bsa_.is_connected()) bsa_.disconnect();
}

void WirelessLink::close_hotspot() {
    dhcp_.reset();
    hotspot_.stop();
}

// The car would keep calling this phone with a link key of its own. Its entry only does no harm if it
// has the very key we use.
bool WirelessLink::blocked(const PairedBtDevice& dev) {
    if (!params_.factory) return false;
    const std::string addr = format_bd_addr(dev.addr);
    const auto listed = params_.factory->paired(addr);
    const bool same = listed == FactoryBluetooth::Listed::Yes && dev.has_link_key &&
                      params_.factory->same_key(addr, hex_encode(dev.link_key.data(), dev.link_key.size()));
    LOGI(kTag, "phone %s in the car's own Bluetooth list: %s%s", mask_bt_address(addr).c_str(), listed_text(listed),
         same ? ", with the same key as ours" : listed == FactoryBluetooth::Listed::Yes ? ", with another key" : "");
    if (listed != FactoryBluetooth::Listed::Yes || same) return false;
    std::string name = dev.name;
    for (const auto& p : params_.factory->phones()) if (p.address == addr && !p.name.empty()) name = p.name;
    blocked_[dev.addr] = {name, 0};
    last_blocked_ = dev.addr;
    next_blocked_check_ = now_ms() + 1000;
    return true;
}

void WirelessLink::show_blocked() {
    const auto it = blocked_.find(last_blocked_);
    set_status(WirelessPhase::Unavailable, WirelessIssue::FactoryPairing,
               (it != blocked_.end() ? it : blocked_.begin())->second.name);
}

void WirelessLink::show_waiting() {
    if (blocked_.empty()) set_status(WirelessPhase::Waiting);
    else show_blocked();
}

void WirelessLink::check_blocked() {
    if (blocked_.empty() || now_ms() < next_blocked_check_) return;
    next_blocked_check_ = now_ms() + 1000;
    for (auto it = blocked_.begin(); it != blocked_.end();) {
        const std::string addr = format_bd_addr(it->first);
        const bool gone = params_.factory->paired(addr) == FactoryBluetooth::Listed::No;
        it->second.clear = gone ? it->second.clear + 1 : 0;
        if (it->second.clear < 2) { ++it; continue; } // the service may just be restarting
        LOGI(kTag, "phone %s was removed from the car's own Bluetooth; it has to be paired here again",
             mask_bt_address(addr).c_str());
        if (bsa_.is_connected()) bsa_.remove_device(it->first);
        {
            // "Forget" on the phone means this car altogether, so our key is of no use any more.
            std::lock_guard<std::mutex> lk(mu_);
            if (store_.remove(it->first) && !store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        }
        it = blocked_.erase(it);
        next_call_ = 0;
        if (hooks_.on_unblocked) hooks_.on_unblocked(kWirelessIdPrefix + addr);
    }
}

// Why the car's Bluetooth chip lost or refused connections lately, in its own words.
void WirelessLink::log_bluetooth_reasons(uint64_t since_ms) {
    const std::string out = run_output(
        "tail -c 60000 /var/log/bsa_server/current 2>/dev/null | grep -aoE 'Reason : 0x[0-9a-fA-F]+ \\([^)]*\\)' "
        "| tail -n 4 | uniq -c | tr -s ' \n' ' '", 400);
    LOGI(kTag, "call ended after %llu ms with status %u; last disconnect reasons of the Bluetooth chip:%s",
         static_cast<unsigned long long>(now_ms() - since_ms), bsa_.last_open_status(), out.empty() ? " none" : out.c_str());
}

void WirelessLink::worker() {
    using Permit = LinkArbiter::Permit;
    bool held = false;
    while (!stop_.load()) {
        restart_.store(false);
        const Permit permit = hooks_.permit();
        if (permit == Permit::Off) {
            pairing_.store(false);
            close_hotspot();
            drop_bluetooth();
            blocked_.clear();
            hotspot_failures_ = 0;
            failures_ = 0;
            next_call_ = 0;
            overlay_done_ = false;
            set_status(WirelessPhase::Off);
            pause(250);
            continue;
        }
        // Whoever pulls the cable is in the car with the phone: call at once.
        if (std::exchange(held, permit == Permit::Hold) && permit == Permit::Go) {
            hotspot_failures_ = 0;
            failures_ = 0;
            next_call_ = 0;
        }
        std::vector<BdAddr> forgotten;
        {
            std::lock_guard<std::mutex> lk(mu_);
            forgotten.swap(forgotten_);
        }
        for (const auto& a : forgotten) {
            blocked_.erase(a);
            if (bsa_.is_connected()) bsa_.remove_device(a);
        }

        if (pairing_.load()) {
            run_pairing();
            continue;
        }
        if (permit == Permit::Go) check_blocked();
        const auto target = next_target();
        if (!target) {
            if (!blocked_.empty() && permit == Permit::Go) show_blocked();
            else set_status(WirelessPhase::NoPhone);
            pause(250);
            continue;
        }
        if (call_now_.exchange(false)) {
            next_call_ = std::min<uint64_t>(next_call_, now_ms() + 500);
            if (hotspot_failures_ >= kMaxHotspotFailures) {
                LOGI(kTag, "the user is looking: one more try for the access point");
                hotspot_failures_ = kMaxHotspotFailures - 1;
            }
        }
        if (permit == Permit::Go && hotspot_failures_ >= kMaxHotspotFailures) {
            set_status(WirelessPhase::Unavailable, WirelessIssue::Hotspot);
            pause(250);
            continue;
        }
        if (permit == Permit::Hold || now_ms() < next_call_) {
            if (permit == Permit::Hold) set_status(WirelessPhase::Waiting);
            else if (status_.phase != WirelessPhase::Unavailable || status_.issue == WirelessIssue::FactoryPairing) show_waiting();
            pause(250);
            continue;
        }
        run_session(*target);
    }
    close_hotspot();
    drop_bluetooth();
    LOGI(kTag, "wireless link stopped");
}

void WirelessLink::run_pairing() {
    if (!ensure_bluetooth()) {
        pairing_.store(false);
        set_status(WirelessPhase::Unavailable, WirelessIssue::Bluetooth);
        next_call_ = now_ms() + wireless_retry_ms(++failures_);
        return;
    }
    WirelessStatus shown;
    shown.phase = WirelessPhase::Pairing;
    shown.car_name = car_name_;
    if (params_.factory) {
        const auto known = params_.factory->phones();
        for (const auto& p : known) shown.phone += (shown.phone.empty() ? "" : "、") + (p.name.empty() ? "iPhone" : p.name);
        LOGI(kTag, "pairing opened; the car's own Bluetooth knows %zu phone(s)", known.size());
    }
    publish(shown);
    const auto dev = bsa_.listen_for_pair(
        std::nullopt, kPairingMs,
        [this] { return stop_.load() || !pairing_.load() || hooks_.permit() == LinkArbiter::Permit::Off; },
        [this, shown](const std::string&, const std::string& code) {
            // On a Bluetooth thread while this one waits: status_ is not touched.
            WirelessStatus s = shown;
            s.passkey = code;
            hooks_.on_status(s);
        });
    const bool wanted = pairing_.exchange(false);
    LOGI(kTag, "pairing ended: %s", dev ? "paired with a phone" : wanted ? "no phone" : "cancelled");
    // Two pairings of one phone with this car cannot both work. Ours is not kept then: the user is told
    // to remove the other one, on the phone as well, which ends both.
    const bool twice = dev && blocked(*dev);
    if (twice) {
        // Neither another phone's CarPlay nor an older problem may cover the explanation.
        next_call_ = now_ms() + kExplainMs;
        hotspot_failures_ = 0;
    }
    if (dev && !twice) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            store_.upsert(*dev);
            if (!store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        }
        blocked_.erase(dev->addr);
        hotspot_failures_ = 0;
        last_target_ = dev->addr;
        target_worked_ = true;
        failures_ = 0;
        next_call_ = 0;
    }
    if ((dev || wanted) && !twice && hooks_.on_pairing_done) hooks_.on_pairing_done(dev.has_value());
    // Gives pairing requests back to the car's own Bluetooth screen, and reloads the Link Keys.
    drop_bluetooth();
    status_ = WirelessStatus{}; // whatever comes next is news
    status_.phase = WirelessPhase::Pairing;
}

void WirelessLink::run_session(const BdAddr& target) {
    if (last_target_ != target) target_worked_ = false;
    last_target_ = target;
    PairedBtDevice device;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& d : store_.list()) if (d.addr == target) device = d;
    }
    const auto unavailable = [&](WirelessIssue issue) {
        next_call_ = now_ms() + wireless_retry_ms(++failures_);
        set_status(WirelessPhase::Unavailable, issue);
    };
    const auto cancelled = [this] { return interrupted(); };

    // 1. Everything that would stop us later on, before the phone is bothered.
    if (blocked(device)) return show_blocked();
    const Hotspot::Result possible = hotspot_.check();
    if (possible != Hotspot::Result::Ready) {
        if (status_.issue != issue_of(possible)) LOGW(kTag, "not calling the phone: %s", hotspot_result_text(possible));
        next_call_ = now_ms() + kCheckMs;
        set_status(WirelessPhase::Unavailable, issue_of(possible));
        return;
    }
    if (!ensure_bluetooth()) return unavailable(WirelessIssue::Bluetooth);
    // The car's own Bluetooth works with the same service and may have replaced it meanwhile.
    if (device.has_link_key) bsa_.add_device_link_key(device);

    {
        std::lock_guard<std::mutex> lk(mu_);
        open_ = true;
    }
    const auto closed = [this] {
        {
            std::lock_guard<std::mutex> lk(mu_);
            open_ = false;
            current_.reset();
        }
        cv_.notify_all();
    };

    // 2. Call the phone. Only one that answers is worth an access point.
    show_waiting();
    const uint64_t called = now_ms();
    LOGI(kTag, "call %d to phone %s", ++calls_, mask_bt_address(format_bd_addr(target)).c_str());
    if (!bsa_.open_rfcomm(target, kAppleIap2PhoneServerUuid, kCallMs, cancelled)) {
        closed();
        if (interrupted()) {
            LOGI(kTag, "call broken off");
            next_call_ = 0;
            return;
        }
        log_bluetooth_reasons(called);
        // Usually the phone is away. It could also be a bsa_server that was restarted meanwhile.
        if (++bt_failures_ % 3 == 0) drop_bluetooth();
        target_worked_ = false;
        next_call_ = now_ms() + wireless_retry_ms(++failures_);
        LOGI(kTag, "the phone does not answer; next call in %llu s",
             static_cast<unsigned long long>((next_call_ - now_ms() + 999) / 1000));
        return;
    }
    bt_failures_ = 0;
    LOGI(kTag, "the phone answered after %llu ms", static_cast<unsigned long long>(now_ms() - called));
    {
        std::lock_guard<std::mutex> lk(mu_);
        current_ = target;
    }
    set_status(WirelessPhase::Connecting);

    // 3. The access point, with DHCP (no router/DNS, so the phone keeps using its mobile data).
    const uint64_t asked = now_ms();
    const int made_before = hotspot_.generation();
    const Hotspot::Result hotspot = hotspot_.ensure(cancelled);
    if (hotspot != Hotspot::Result::Ready) {
        LOGE(kTag, "no access point after %llu ms: %s", static_cast<unsigned long long>(now_ms() - asked),
             hotspot_result_text(hotspot));
        bsa_.close_rfcomm();
        closed();
        if (hotspot == Hotspot::Result::Cancelled) { next_call_ = 0; return; }
        // One that was made in vain counts, whatever the reason: it may have cost the car its network.
        const bool in_vain = hotspot == Hotspot::Result::Failed || hotspot_.generation() != made_before;
        if (in_vain && ++hotspot_failures_ >= kMaxHotspotFailures) {
            LOGE(kTag, "%d failures in a row: no more tries until the user looks", hotspot_failures_);
        }
        if (hotspot == Hotspot::Result::Failed) return unavailable(WirelessIssue::Hotspot);
        // The user has to do something about the car's Wi-Fi. Step 1 waits for it without calling the phone.
        next_call_ = now_ms() + kCheckMs;
        return set_status(WirelessPhase::Unavailable, issue_of(hotspot));
    }
    hotspot_failures_ = 0;
    const WifiP2pApInfo info = hotspot_.info();
    const std::string dev_id = format_bd_addr(info.bssid);

    if (!dhcp_ || dhcp_for_ != hotspot_.generation() || !dhcp_->is_running()) {
        dhcp_for_ = hotspot_.generation();
        DhcpConfig dcfg;
        dcfg.ifname = info.ifname;
        dcfg.server_ip = ipv4_bytes(info.ip_address);
        dhcp_.reset();
        dhcp_ = std::make_unique<MiniDhcpServer>(dcfg);
        if (!dhcp_->start([](const std::string&, const std::string& ip) {
                LOGI(kTag, "phone joined with address %s", ip.c_str());
            })) {
            LOGE(kTag, "no DHCP server on %s", info.ifname.c_str());
            dhcp_.reset();
            bsa_.close_rfcomm();
            closed();
            return unavailable(WirelessIssue::Hotspot);
        }
    }

    MdnsConfig mcfg;
    mcfg.ifname = info.ifname;
    mcfg.port = cfg_.port;
    mcfg.ipv4 = ipv4_bytes(info.ip_address);
    mcfg.device_id = dev_id;
    mcfg.pairing_id = hap_store_.identity().pairing_id;
    mcfg.public_key_hex = hap_store_.identity().public_key_hex();
    mcfg.srcvers = cfg_.source_version;
    MiniMdnsAdvertiser mdns(mcfg);
    // The invitation carries our address as well, so this one is not essential.
    if (!mdns.start()) LOGW(kTag, "no mDNS; the phone has to rely on the invitation");

    // 4. The AirPlay server there.
    Iap2WirelessConfig wcfg;
    wcfg.bt_mac = car_mac_;
    wcfg.wifi_ssid = info.ssid;
    wcfg.wifi_passphrase = info.passphrase;
    wcfg.wifi_bssid = info.bssid;
    wcfg.wifi_channel = info.channel;
    wcfg.wifi_ip = info.ip_address;
    wcfg.airplay_port = cfg_.port;
    wcfg.device_identifier = dev_id;
    wcfg.airplay_pubkey_hex = hap_store_.identity().public_key_hex();
    wcfg.airplay_source_version = cfg_.source_version;

    Iap2CarPlayConfig tunnel_cfg;
    tunnel_cfg.wireless = Iap2WirelessBootstrap::tunnel_frames(wcfg);
    auto tunnel = std::make_unique<Tunnel>(mfi_, std::move(tunnel_cfg), hooks_);
    AirPlayCallbacks cbs = hooks_.session;
    cbs.on_iap_tunnel = [t = tunnel.get()](std::shared_ptr<IapTunnel> stream) { t->offer(std::move(stream)); };

    PosixNetStack net(info.ip_address);
    AirPlayServerConfig server_cfg = cfg_;
    server_cfg.bluetooth_id = format_bd_addr(car_mac_);
    AirPlayServer airplay(net, mfi_, hap_store_, server_cfg, std::move(cbs));
    airplay.update_device_id(dev_id);
    const Display d = hooks_.display();
    airplay.configure_display(d.size, d.fps, d.hevc);
    net.set_tick([&airplay] { airplay.poll_timers(now_ms()); }, 5);
    net.start();
    std::promise<bool> listening;
    net.post([&] { listening.set_value(airplay.start_listening()); });
    const bool ready = listening.get_future().get();
    if (ready) hooks_.on_server(&airplay);

    // 5. Hand the phone over to Wi-Fi.
    bool invited = false;
    bool was_live = false;
    uint64_t live_since = 0;
    if (ready) {
        BsaRfcommStream stream(bsa_);
        Iap2WirelessBootstrap boot(stream, mfi_, wcfg);
        invited = boot.run(cancelled, kBootstrapMs, kLingerMs);
        LOGI(kTag, "invitation: sent=%d id=%d auth=%d wifi=%d start=%d (%llu ms after the phone answered)", invited ? 1 : 0,
             boot.identified() ? 1 : 0, boot.authenticated() ? 1 : 0, boot.wifi_config_sent() ? 1 : 0,
             boot.carplay_start_sent() ? 1 : 0, static_cast<unsigned long long>(now_ms() - asked));
    } else {
        LOGE(kTag, "the AirPlay server did not start");
    }
    bsa_.close_rfcomm();
    if (invited) {
        const uint64_t deadline = now_ms() + kJoinMs;
        while (!interrupted() && !airplay.is_session_active() && now_ms() < deadline) pause(100);
        if (airplay.is_session_active()) {
            was_live = true;
            live_since = now_ms();
            session_live_.store(true);
            // Everything runs over Wi-Fi from here on.
            bsa_.close_acl(target);
            LOGI(kTag, "wireless CarPlay is running");
            uint64_t next_watch = now_ms() + kWatchMs;
            while (!interrupted() && airplay.is_session_active()) {
                pause(100);
                if (now_ms() < next_watch) continue;
                if (!hotspot_.watch()) break;
                next_watch = now_ms() + kWatchMs;
            }
            LOGI(kTag, "wireless CarPlay ended after %llu s (%s)",
                 static_cast<unsigned long long>((now_ms() - live_since) / 1000),
                 interrupted() ? "by us" : airplay.is_session_active() ? "access point lost" : "by the phone");
        } else if (!interrupted()) {
            LOGW(kTag, "the phone took the invitation but did not start CarPlay within %d s", kJoinMs / 1000);
            hotspot_.watch();
        }
    }

    // 6. Tear down, except for the access point: first nobody may call the server any more, then its I/O thread ends, then its
    // session, and with that the tunnel's thread, which still uses the network stack.
    hooks_.on_server(nullptr);
    net.stop();
    airplay.stop_listening();
    tunnel.reset();
    session_live_.store(false);
    closed();
    if (ready) set_status(WirelessPhase::Waiting);
    else set_status(WirelessPhase::Unavailable, WirelessIssue::Hotspot);

    const bool ours_to_end = restart_.load() || hooks_.permit() != LinkArbiter::Permit::Go;
    target_worked_ = was_live || (target_worked_ && ours_to_end);
    if (ours_to_end) { // nothing went wrong
        next_call_ = 0;
    } else if (was_live && now_ms() - live_since >= kStableMs) {
        failures_ = 0;
        next_call_ = now_ms() + 1000;
    } else {
        next_call_ = now_ms() + wireless_retry_ms(++failures_);
    }
}

} // namespace carplay
