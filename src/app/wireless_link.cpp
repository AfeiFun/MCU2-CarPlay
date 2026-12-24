#include "app/wireless_link.h"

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
      store_path_(params_.state_dir + "/wireless_bt.properties") {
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

// The phone that worked last, otherwise one after the other.
std::optional<BdAddr> WirelessLink::next_target() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BdAddr> all;
    const auto only = parse_bd_addr(params_.bt_mac);
    for (const auto& d : store_.list()) if (!only || d.addr == *only) all.push_back(d.addr);
    if (all.empty()) return std::nullopt;
    auto it = last_target_ ? std::find(all.begin(), all.end(), *last_target_) : all.end();
    if (it == all.end()) return all.front();
    if (target_worked_ || ++it != all.end()) return *it;
    return all.front();
}

// --- Worker -----------------------------------------------------------------------------------

void WirelessLink::set_status(WirelessPhase phase, std::string car_name, std::string passkey) {
    WirelessStatus s{phase, std::move(car_name), std::move(passkey)};
    if (s == status_) return;
    status_ = s;
    if (hooks_.on_status) hooks_.on_status(s);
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

void WirelessLink::worker() {
    using Permit = LinkArbiter::Permit;
    bool held = false;
    while (!stop_.load()) {
        restart_.store(false);
        const Permit permit = hooks_.permit();
        if (permit == Permit::Off) {
            pairing_.store(false);
            drop_bluetooth();
            failures_ = 0;
            next_call_ = 0;
            overlay_done_ = false;
            set_status(WirelessPhase::Off);
            pause(250);
            continue;
        }
        // Whoever pulls the cable is in the car with the phone: call at once.
        if (std::exchange(held, permit == Permit::Hold) && permit == Permit::Go) {
            failures_ = 0;
            next_call_ = 0;
        }
        std::vector<BdAddr> forgotten;
        {
            std::lock_guard<std::mutex> lk(mu_);
            forgotten.swap(forgotten_);
        }
        if (bsa_.is_connected()) for (const auto& a : forgotten) bsa_.remove_device(a);

        if (pairing_.load()) {
            run_pairing();
            continue;
        }
        const auto target = next_target();
        if (!target) {
            set_status(WirelessPhase::NoPhone);
            pause(250);
            continue;
        }
        if (call_now_.exchange(false)) next_call_ = std::min<uint64_t>(next_call_, now_ms() + 500);
        if (permit == Permit::Hold || now_ms() < next_call_) {
            if (status_.phase != WirelessPhase::Unavailable || permit == Permit::Hold) set_status(WirelessPhase::Waiting);
            pause(250);
            continue;
        }
        run_session(*target);
    }
    drop_bluetooth();
    LOGI(kTag, "wireless link stopped");
}

void WirelessLink::run_pairing() {
    if (!ensure_bluetooth()) {
        pairing_.store(false);
        set_status(WirelessPhase::Unavailable);
        next_call_ = now_ms() + wireless_retry_ms(++failures_);
        return;
    }
    set_status(WirelessPhase::Pairing, car_name_);
    const auto dev = bsa_.listen_for_pair(
        std::nullopt, kPairingMs,
        [this] { return stop_.load() || !pairing_.load() || hooks_.permit() == LinkArbiter::Permit::Off; },
        [this](const std::string&, const std::string& code) {
            // On a Bluetooth thread while this one waits: status_ is not touched.
            hooks_.on_status({WirelessPhase::Pairing, car_name_, code});
        });
    const bool wanted = pairing_.exchange(false);
    if (dev) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            store_.upsert(*dev);
            if (!store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        }
        LOGI(kTag, "paired with a new phone");
        last_target_ = dev->addr;
        target_worked_ = true;
        failures_ = 0;
        next_call_ = 0;
    }
    if ((dev || wanted) && hooks_.on_pairing_done) hooks_.on_pairing_done(dev.has_value());
    // Gives pairing requests back to the car's own Bluetooth screen, and reloads the Link Keys.
    drop_bluetooth();
    status_ = {WirelessPhase::Pairing, "", ""}; // whatever comes next is news
}

void WirelessLink::run_session(const BdAddr& target) {
    if (last_target_ != target) target_worked_ = false;
    last_target_ = target;
    {
        std::lock_guard<std::mutex> lk(mu_);
        open_ = true;
    }
    const auto closed = [this] {
        {
            std::lock_guard<std::mutex> lk(mu_);
            open_ = false;
        }
        cv_.notify_all();
    };
    const auto unavailable = [&](const char* what) {
        LOGE(kTag, "%s; wireless CarPlay is not available", what);
        next_call_ = now_ms() + wireless_retry_ms(++failures_);
        set_status(WirelessPhase::Unavailable);
        closed();
    };
    const auto cancelled = [this] { return interrupted(); };

    if (!ensure_bluetooth()) return unavailable("no Bluetooth");

    // 1. The access point, with DHCP (no router/DNS, so the phone keeps using its mobile data) and mDNS.
    WifiP2pAp ap;
    if (!ap.start(params_.freq_mhz, params_.ap_ip, cfg_.port)) return unavailable("no 5 GHz access point");
    const WifiP2pApInfo info = ap.info();
    const std::string dev_id = format_bd_addr(info.bssid);

    DhcpConfig dcfg;
    dcfg.ifname = info.ifname;
    dcfg.server_ip = ipv4_bytes(info.ip_address);
    MiniDhcpServer dhcp(dcfg);

    MdnsConfig mcfg;
    mcfg.ifname = info.ifname;
    mcfg.port = cfg_.port;
    mcfg.ipv4 = dcfg.server_ip;
    mcfg.device_id = dev_id;
    mcfg.pairing_id = hap_store_.identity().pairing_id;
    mcfg.public_key_hex = hap_store_.identity().public_key_hex();
    mcfg.srcvers = cfg_.source_version;
    MiniMdnsAdvertiser mdns(mcfg);

    if (!dhcp.start([](const std::string&, const std::string& ip) {
            LOGI(kTag, "phone joined with address %s", ip.c_str());
        })) return unavailable("no DHCP server");
    // The invitation carries our address as well, so this one is not essential.
    if (!mdns.start()) LOGW(kTag, "no mDNS; the phone has to rely on the invitation");

    // 2. The AirPlay server there.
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

    // 3. Call the phone and hand it over to Wi-Fi.
    bool invited = false;
    bool was_live = false;
    uint64_t live_since = 0;
    if (ready) {
        set_status(WirelessPhase::Waiting);
        if (bsa_.open_rfcomm(target, kAppleIap2PhoneServerUuid, kCallMs, cancelled)) {
            bt_failures_ = 0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                current_ = target;
            }
            set_status(WirelessPhase::Connecting);
            BsaRfcommStream stream(bsa_);
            Iap2WirelessBootstrap boot(stream, mfi_, wcfg);
            invited = boot.run(cancelled, kBootstrapMs, kLingerMs);
            LOGI(kTag, "invitation: sent=%d id=%d auth=%d wifi=%d start=%d", invited ? 1 : 0,
                 boot.identified() ? 1 : 0, boot.authenticated() ? 1 : 0, boot.wifi_config_sent() ? 1 : 0,
                 boot.carplay_start_sent() ? 1 : 0);
            bsa_.close_rfcomm();
        } else if (!interrupted()) {
            LOGI(kTag, "the phone does not answer");
            // Usually the phone is away. It could also be a bsa_server that was restarted meanwhile.
            if (++bt_failures_ % 3 == 0) drop_bluetooth();
        }
    }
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
            while (!interrupted() && airplay.is_session_active()) pause(100);
            LOGI(kTag, "wireless CarPlay ended after %llu s",
                 static_cast<unsigned long long>((now_ms() - live_since) / 1000));
        } else if (!interrupted()) {
            LOGW(kTag, "the phone took the invitation but did not start CarPlay");
        }
    }

    // 4. Tear down: first nobody may call the server any more, then its I/O thread ends, then its
    // session, and with that the tunnel's thread, which still uses the network stack.
    hooks_.on_server(nullptr);
    net.stop();
    airplay.stop_listening();
    tunnel.reset();
    session_live_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        current_.reset();
    }
    closed();
    set_status(ready ? WirelessPhase::Waiting : WirelessPhase::Unavailable);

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
