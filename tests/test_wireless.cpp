#include "apple/iap2_link.h"
#include "apple/mfi_auth.h"
#include "common/bytes.h"
#include "common/log.h"
#include "tesla/factory_bluetooth.h"
#include "wireless/bsa_client.h"
#include "wireless/hotspot.h"
#include "wireless/iap2_wireless.h"
#include "wireless/mini_dhcp_mdns.h"
#include "wireless/wifi_p2p_ap.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace carplay;
using namespace carplay::wireless;

namespace {

int g_pass = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

int test_bd_addr_and_bt_store() {
    auto mac = parse_bd_addr("aa:bb:cc:11:22:33");
    CHECK(mac.has_value());
    CHECK(format_bd_addr(*mac) == "AA:BB:CC:11:22:33");
    CHECK(!parse_bd_addr("invalid").has_value());
    CHECK(!parse_bd_addr("AA:BB:CC:11:22").has_value());

    std::string path = "/tmp/test_wireless_bt_" + std::to_string(::getpid()) + ".properties";
    ::unlink(path.c_str());

    WirelessBtStore s1;
    PairedBtDevice dev;
    dev.addr = *mac;
    dev.name = "My iPhone";
    for (size_t i = 0; i < 16; ++i) dev.link_key[i] = static_cast<uint8_t>(0xa0 + i);
    dev.has_link_key = true;
    dev.key_type = 4;
    s1.upsert(dev);
    CHECK(s1.save(path));

    WirelessBtStore s2;
    CHECK(s2.load(path));
    auto loaded = s2.find(*mac);
    CHECK(loaded.has_value());
    CHECK(loaded->name == "My iPhone");
    CHECK(loaded->has_link_key);
    CHECK(loaded->key_type == 4);
    CHECK(loaded->link_key == dev.link_key);
    CHECK(s2.remove(*mac));
    CHECK(!s2.find(*mac).has_value());

    ::unlink(path.c_str());
    ++g_pass;
    return 0;
}

int test_freq_to_channel() {
    CHECK(freq_mhz_to_channel(5745) == 149);
    CHECK(freq_mhz_to_channel(5180) == 36);
    CHECK(freq_mhz_to_channel(2412) == 1);
    CHECK(freq_mhz_to_channel(2437) == 6);
    CHECK(freq_mhz_to_channel(2484) == 14);
    ++g_pass;
    return 0;
}

Bytes make_dhcp_req(uint8_t msg_type, const std::array<uint8_t, 6>& mac,
                    const std::array<uint8_t, 4>* req_ip = nullptr) {
    Bytes p(240, 0);
    p[0] = 1; // BOOTREQUEST
    p[1] = 1; // Ethernet
    p[2] = 6;
    p[4] = 0x12; p[5] = 0x34; p[6] = 0x56; p[7] = 0x78; // XID
    std::memcpy(p.data() + 28, mac.data(), 6);
    p[236] = 0x63; p[237] = 0x82; p[238] = 0x53; p[239] = 0x63;
    p.push_back(53); p.push_back(1); p.push_back(msg_type);
    if (req_ip) {
        p.push_back(50); p.push_back(4);
        append_bytes(p, req_ip->data(), 4);
    }
    p.push_back(255);
    return p;
}

bool dhcp_has_option(const Bytes& pkt, uint8_t target_opt, Bytes* out_val = nullptr) {
    size_t pos = 240;
    while (pos < pkt.size()) {
        uint8_t opt = pkt[pos++];
        if (opt == 0) continue;
        if (opt == 255) break;
        if (pos >= pkt.size()) break;
        uint8_t olen = pkt[pos++];
        if (pos + olen > pkt.size()) break;
        if (opt == target_opt) {
            if (out_val) out_val->assign(pkt.begin() + pos, pkt.begin() + pos + olen);
            return true;
        }
        pos += olen;
    }
    return false;
}

int test_dhcp_discover_request_no_router() {
    MiniDhcpServer dhcp;
    std::array<uint8_t, 6> mac = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};

    // 1. DISCOVER -> OFFER 192.168.77.10
    Bytes disc = make_dhcp_req(1, mac);
    DhcpReply offer = dhcp.process_packet(disc.data(), disc.size());
    CHECK(!offer.packet.empty());
    CHECK(offer.msg_type == 2); // OFFER
    CHECK(offer.client_ip_str == "192.168.77.10");
    CHECK(offer.packet[0] == 2); // BOOTREPLY
    CHECK(offer.packet[16] == 192 && offer.packet[17] == 168 &&
          offer.packet[18] == 77 && offer.packet[19] == 10);
    // CRITICAL: Must NOT advertise Option 3 (Router) or Option 6 (DNS)!
    CHECK(!dhcp_has_option(offer.packet, 3));
    CHECK(!dhcp_has_option(offer.packet, 6));
    Bytes mask;
    CHECK(dhcp_has_option(offer.packet, 1, &mask));
    CHECK(mask.size() == 4 && mask[0] == 255 && mask[1] == 255 && mask[2] == 255 && mask[3] == 0);

    // 2. REQUEST -> ACK 192.168.77.10
    Bytes req = make_dhcp_req(3, mac, &offer.client_ip);
    DhcpReply ack = dhcp.process_packet(req.data(), req.size());
    CHECK(!ack.packet.empty());
    CHECK(ack.msg_type == 5); // ACK
    CHECK(ack.client_ip_str == "192.168.77.10");
    CHECK(!dhcp_has_option(ack.packet, 3));
    CHECK(!dhcp_has_option(ack.packet, 6));

    // 3. REQUEST wrong subnet -> NAK
    std::array<uint8_t, 4> wrong_ip = {10, 0, 0, 5};
    Bytes bad_req = make_dhcp_req(3, mac, &wrong_ip);
    DhcpReply nak = dhcp.process_packet(bad_req.data(), bad_req.size());
    CHECK(!nak.packet.empty());
    CHECK(nak.msg_type == 6); // NAK

    ++g_pass;
    return 0;
}

int test_mdns_announcement_and_query() {
    MdnsConfig cfg;
    cfg.device_id = "02:11:22:33:44:55";
    cfg.pairing_id = "11111111-2222-3333-4444-555555555555";
    cfg.public_key_hex = "deadbeef";
    MiniMdnsAdvertiser mdns(cfg);

    Bytes ann = mdns.build_announcement(false);
    CHECK(ann.size() > 100);
    CHECK(read_u16_be(ann.data() + 2) == 0x8400); // QR=1, AA=1
    CHECK(read_u16_be(ann.data() + 6) == 9);      // 9 answer RRs

    std::string raw(reinterpret_cast<const char*>(ann.data()), ann.size());
    CHECK(raw.find("_airplay") != std::string::npos);
    CHECK(raw.find("_carplay-ctrl") != std::string::npos);
    CHECK(raw.find("deviceid=02:11:22:33:44:55") != std::string::npos);
    CHECK(raw.find("pk=deadbeef") != std::string::npos);

    // Build a DNS query for _airplay._tcp.local
    Bytes q;
    append_u16_be(q, 0);      // ID
    append_u16_be(q, 0x0000); // Query (QR=0)
    append_u16_be(q, 1);      // QDCOUNT=1
    append_u16_be(q, 0);
    append_u16_be(q, 0);
    append_u16_be(q, 0);
    const char* labels[] = {"_airplay", "_tcp", "local"};
    for (const char* l : labels) {
        q.push_back(static_cast<uint8_t>(std::strlen(l)));
        q.insert(q.end(), l, l + std::strlen(l));
    }
    q.push_back(0);
    append_u16_be(q, 12); // PTR
    append_u16_be(q, 1);  // IN

    CHECK(mdns.matches_query(q.data(), q.size()));
    CHECK(!mdns.matches_query(ann.data(), ann.size())); // Responses ignored

    ++g_pass;
    return 0;
}

int test_wireless_iap2_frames() {
    Iap2WirelessConfig cfg;
    cfg.bt_mac = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    cfg.wifi_ssid = "DIRECT-z4";
    cfg.wifi_passphrase = "test-pass";
    cfg.wifi_bssid = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    cfg.wifi_channel = 149;
    cfg.wifi_security = 2;
    cfg.wifi_ip = "192.168.77.1";
    cfg.airplay_port = 7000;
    cfg.device_identifier = "02:AA:BB:CC:DD:EE";
    cfg.airplay_pubkey_hex = "0123456789abcdef";

    // 1. 0x1D01 Wireless Identification
    Iap2Frame idf = Iap2WirelessBootstrap::build_wireless_identification(cfg);
    CHECK(idf.msg_id == 0x1d01);
    auto params = iap2_parse_params(idf.payload);

    // Must have Group 17 (BluetoothTransport) & Group 24 (WirelessCarPlayTransport), NOT Group 16
    CHECK(iap2_find_param(params, 16) == nullptr);
    const Iap2Param* g17 = iap2_find_param(params, 17);
    CHECK(g17 != nullptr);
    auto bt_sub = iap2_parse_params(g17->payload);
    const Iap2Param* bt_mac_p = iap2_find_param(bt_sub, 3);
    CHECK(bt_mac_p && bt_mac_p->payload.size() == 6 &&
          std::memcmp(bt_mac_p->payload.data(), cfg.bt_mac.data(), 6) == 0);

    const Iap2Param* g24 = iap2_find_param(params, 24);
    CHECK(g24 != nullptr);
    auto wf_sub = iap2_parse_params(g24->payload);
    const Iap2Param* wf_ssid_p = iap2_find_param(wf_sub, 1);
    CHECK(wf_ssid_p && iap2_param_string(*wf_ssid_p) == "DIRECT-z4");

    // PowerProvidingCapability (param 8) must be 0
    const Iap2Param* p8 = iap2_find_param(params, 8);
    CHECK(p8 && p8->payload.size() == 1 && p8->payload[0] == 0);

    // sent_msgs (param 6) must include 0x5703 and NOT 0xAE03
    const Iap2Param* p6 = iap2_find_param(params, 6);
    CHECK(p6 != nullptr);
    bool has_5703 = false, has_ae03 = false;
    for (size_t i = 0; i + 1 < p6->payload.size(); i += 2) {
        uint16_t m = read_u16_be(p6->payload.data() + i);
        if (m == 0x5703) has_5703 = true;
        if (m == 0xae03) has_ae03 = true;
    }
    CHECK(has_5703 && !has_ae03);

    // 2. 0x5703 AccessoryWiFiConfiguration
    Iap2Frame wf = Iap2WirelessBootstrap::build_wifi_config(cfg);
    CHECK(wf.msg_id == 0x5703);
    auto wfp = iap2_parse_params(wf.payload);
    CHECK(iap2_find_param(wfp, 0) && iap2_find_param(wfp, 0)->payload.size() == 6);
    CHECK(iap2_find_param(wfp, 1) && iap2_param_string(*iap2_find_param(wfp, 1)) == "DIRECT-z4");
    CHECK(iap2_find_param(wfp, 2) && iap2_param_string(*iap2_find_param(wfp, 2)) == "test-pass");
    CHECK(iap2_find_param(wfp, 3) && iap2_find_param(wfp, 3)->payload[0] == 2);
    CHECK(iap2_find_param(wfp, 4) && iap2_find_param(wfp, 4)->payload[0] == 149);

    // 3. 0x4301 Wireless CarPlayStartSession
    Iap2Frame cs = Iap2WirelessBootstrap::build_wireless_carplay_start(cfg);
    CHECK(cs.msg_id == 0x4301);
    auto csp = iap2_parse_params(cs.payload);
    CHECK(iap2_find_param(csp, 0) == nullptr); // NOT wired group 0
    const Iap2Param* g1 = iap2_find_param(csp, 1);
    CHECK(g1 != nullptr);
    auto g1p = iap2_parse_params(g1->payload);
    CHECK(iap2_find_param(g1p, 0) && iap2_param_string(*iap2_find_param(g1p, 0)) == "DIRECT-z4");
    CHECK(iap2_find_param(g1p, 1) && iap2_param_string(*iap2_find_param(g1p, 1)) == "test-pass");
    CHECK(iap2_find_param(g1p, 2) && iap2_find_param(g1p, 2)->payload[0] == 149);
    CHECK(iap2_find_param(g1p, 3) && iap2_param_string(*iap2_find_param(g1p, 3)) == "192.168.77.1");
    CHECK(iap2_find_param(g1p, 4) && iap2_find_param(g1p, 4)->payload[0] == 2);
    const Iap2Param* port_p = iap2_find_param(csp, 2);
    CHECK(port_p && port_p->payload.size() == 4 && read_u32_be(port_p->payload.data()) == 7000);

    ++g_pass;
    return 0;
}

class MockRfcommStream : public IByteStream {
public:
    MockRfcommStream(Iap2LinkEngine& phone_link, Iap2CsmFramer& phone_framer,
                     std::function<void(const Iap2Frame&)> on_frame)
        : phone_link_(phone_link), phone_framer_(phone_framer), on_frame_(std::move(on_frame)) {}

    int read(uint8_t* dst, size_t max_len, int /*timeout_ms*/) override {
        if (to_acc_.empty()) return 0;
        size_t n = std::min(max_len, to_acc_.size());
        for (size_t i = 0; i < n; ++i) {
            dst[i] = to_acc_.front();
            to_acc_.pop_front();
        }
        return static_cast<int>(n);
    }

    bool write(const uint8_t* data, size_t len) override {
        uint64_t t = now_ms();
        // Mirror iPhone BT detection: echo marker on first 6-byte FF 55 02 00 EE 10
        static constexpr uint8_t kMarker[6] = {0xff, 0x55, 0x02, 0x00, 0xee, 0x10};
        if (!started_ && len >= 6 && std::memcmp(data, kMarker, 6) == 0) {
            started_ = true;
            phone_link_.start(false, t); // emits marker back to accessory
            drain_phone_tx();
            phone_link_.feed(data, len, t);
        } else {
            phone_link_.feed(data, len, t);
        }
        drain_phone_events(t);
        drain_phone_tx();
        return true;
    }

    bool is_closed() const override { return closed_; }

    void send_csm_to_acc(const Iap2Frame& f) {
        Bytes wire = Iap2CsmFramer::encode_frame(f.msg_id, f.payload);
        phone_link_.send_control(wire, now_ms());
        drain_phone_tx();
    }

    void close() { closed_ = true; }

private:
    void drain_phone_tx() {
        Bytes out = phone_link_.take_output();
        to_acc_.insert(to_acc_.end(), out.begin(), out.end());
    }

    void drain_phone_events(uint64_t t) {
        while (auto ev = phone_link_.poll_event()) {
            if (ev->kind == Iap2LinkEngine::Event::Kind::Writable && ev->writable && !sent_start_id_) {
                sent_start_id_ = true;
                Iap2Builder empty;
                send_csm_to_acc(empty.build(0x1d00));
            } else if (ev->kind == Iap2LinkEngine::Event::Kind::Control) {
                for (const auto& f : phone_framer_.offer(ev->bytes.data(), ev->bytes.size())) {
                    if (on_frame_) on_frame_(f);
                }
            }
        }
        phone_link_.advance_time(t);
    }

    Iap2LinkEngine& phone_link_;
    Iap2CsmFramer& phone_framer_;
    std::function<void(const Iap2Frame&)> on_frame_;
    std::deque<uint8_t> to_acc_;
    bool started_ = false;
    bool sent_start_id_ = false;
    bool closed_ = false;
};

int test_wireless_iap2_bootstrap_handshake() {
    MfiAuth mfi; // Empty MfiAuth is fine here; mock phone checks 0x1D01 -> 0x5703 -> 0x4301
    Iap2WirelessConfig cfg;
    cfg.bt_mac = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    cfg.wifi_ssid = "DIRECT-z4";
    cfg.wifi_passphrase = "test-pass";
    cfg.wifi_channel = 149;
    cfg.wifi_ip = "192.168.77.1";
    cfg.airplay_port = 7000;
    cfg.device_identifier = "02:AA:BB:CC:DD:EE";
    cfg.airplay_pubkey_hex = "0123456789abcdef";

    Iap2LinkEngine phone_link;
    Iap2CsmFramer phone_framer;
    bool got_1d01 = false;
    bool got_5703 = false;
    bool got_4301 = false;
    int sub_count = 0;

    MockRfcommStream* mock_ptr = nullptr;
    MockRfcommStream mock(phone_link, phone_framer, [&](const Iap2Frame& f) {
        Iap2Builder empty;
        if (f.msg_id == 0x1d01) {
            got_1d01 = true;
            mock_ptr->send_csm_to_acc(empty.build(0x1d02)); // IdentificationAccepted
            mock_ptr->send_csm_to_acc(empty.build(0xaa05)); // AuthSucceeded
        } else if (f.msg_id == 0x5000 || f.msg_id == 0x5200 || f.msg_id == 0xae00 ||
                   f.msg_id == 0x4157 || f.msg_id == 0x4154) {
            ++sub_count;
            if (sub_count == 5) {
                mock_ptr->send_csm_to_acc(empty.build(0x5702)); // RequestAccessoryWiFiConfiguration
            }
        } else if (f.msg_id == 0x5703) {
            got_5703 = true;
            mock_ptr->send_csm_to_acc(empty.build(0x4300)); // CarPlayAvailability
        } else if (f.msg_id == 0x4301) {
            got_4301 = true;
        }
    });
    mock_ptr = &mock;

    Iap2WirelessBootstrap boot(mock, mfi, cfg);
    std::atomic<bool> cancel{false};
    bool ok = boot.run([&] { return cancel.load(); }, /*timeout_ms=*/3000, /*linger_after_handoff_ms=*/50);
    CHECK(ok);
    CHECK(got_1d01);
    CHECK(sub_count == 5);
    CHECK(got_5703);
    CHECK(got_4301);
    CHECK(boot.identified() && boot.authenticated() &&
          boot.wifi_config_sent() && boot.carplay_start_sent());

    ++g_pass;
    return 0;
}

// A car whose connmand crashes the way the logs of two cars show it: at the first access point it sees,
// unless one was there when it started. The restarted one removes what it finds.
class SimCar : public HotspotBackend {
public:
    Wifi wifi_state = Wifi::Idle;
    bool refuses = false;        // GroupAdd fails
    bool always_crashes = false; // even a connmand that should be immune
    bool stays_dead = false;
    int half_made = 0;           // so many times the group appears, but create() fails as connmand crashes
    bool spares = false;         // the restarted connmand leaves the group alone
    bool joins_after_crash = false;
    int on_channel = 149;
    int created = 0, removed = 0, forgotten = 0, crashes = 0, stale = 0;
    std::vector<std::string> events;

    bool create(std::string& why) override {
        tick();
        ++created;
        if (refuses) { why = "refused"; return false; }
        up_ = true;
        info_.ifname = "p2p-wlan0-" + std::to_string(created);
        events.push_back("create");
        if (!immune_ || always_crashes) {
            crash_at_ = now_ms() + 5;
            ++crashes;
        }
        if (half_made > 0) {
            --half_made;
            ::usleep(6000);
            why = "address or firewall refused";
            return false;
        }
        return true;
    }
    void remove() override { tick(); ++removed; if (up_) events.push_back(dead() ? "remove-while-dead" : "remove"); up_ = false; info_ = {}; }
    void forget() override { ++forgotten; info_ = {}; }
    void remove_stale() override { ++stale; }
    bool alive() override { tick(); return up_; }
    int channel() override { return up_ ? on_channel : 0; }
    Wifi wifi() override { return wifi_state; }
    uint64_t network_service() override { tick(); return pid_; }
    bool network_service_answers() override { tick(); return pid_ != 0 && !dead(); }
    std::string driver_messages() override { return "Multi p2p not supported"; }
    const WifiP2pApInfo& info() const override { return info_; }
    void vanish() { up_ = false; }

private:
    bool dead() { return crash_at_ != 0 && now_ms() >= crash_at_; }
    void tick() {
        if (!dead()) return;
        if (now_ms() < crash_at_ + 15) return;        // the crash report is being written: still listed
        if (now_ms() < crash_at_ + 40 || stays_dead) { pid_ = 0; return; }
        crash_at_ = 0;
        pid_ = ++last_pid_;
        immune_ = up_;
        if (joins_after_crash) wifi_state = Wifi::Joined;
        if (spares) return;
        if (up_) events.push_back("connmand-removes");
        up_ = false;
    }
    bool up_ = false, immune_ = false;
    uint64_t pid_ = 100, last_pid_ = 100, crash_at_ = 0;
    WifiP2pApInfo info_;
};

const Hotspot::Timing kFast{60, 300, 10, 2};

int test_hotspot_survives_connmand() {
    using R = Hotspot::Result;
    SimCar car;
    Hotspot h(car, 149, kFast);
    CHECK(h.ensure(nullptr) == R::Ready);
    // One crash, and never taken down by us while connmand was gone: that would crash the next one too.
    CHECK(car.crashes == 1 && car.created == 2 && h.crashes() == 1 && car.removed == 0);
    CHECK((car.events == std::vector<std::string>{"create", "connmand-removes", "create"}));
    const std::string ifname = h.info().ifname;
    const int generation = h.generation();
    for (int i = 0; i < 5; ++i) CHECK(h.ensure(nullptr) == R::Ready); // the next calls use the same one
    CHECK(car.created == 2 && h.info().ifname == ifname && h.generation() == generation && h.watch());
    // Lost (say the car slept): noticed, and made again, without another crash.
    car.vanish();
    CHECK(!h.watch());
    CHECK(h.ensure(nullptr) == R::Ready && car.created == 3 && car.crashes == 1 && h.generation() != generation);
    CHECK(car.stale == 2);
    h.stop();
    CHECK(car.removed == 1 && !h.is_up());
    h.stop();
    CHECK(car.removed == 1);
    ++g_pass;
    return 0;
}

int test_hotspot_gives_up() {
    using R = Hotspot::Result;
    {
        SimCar car;
        car.always_crashes = true;
        Hotspot h(car, 149, kFast);
        CHECK(h.ensure(nullptr) == R::Failed && car.created == 3); // not forever
    }
    {
        SimCar car;
        car.refuses = true;
        Hotspot h(car, 149, kFast);
        CHECK(h.ensure(nullptr) == R::Failed && car.created == 1 && !h.is_up());
    }
    {
        SimCar car;
        car.stays_dead = true;
        Hotspot h(car, 149, kFast);
        CHECK(h.ensure(nullptr) == R::Ready && car.created == 1); // nobody removed it: good enough
        car.vanish();
        CHECK(h.ensure(nullptr) == R::Failed && car.created == 1); // no connmand, no new one
    }
    {
        SimCar car;
        Hotspot h(car, 149, kFast);
        car.wifi_state = HotspotBackend::Wifi::Joined;
        CHECK(h.check() == R::WifiJoined && h.ensure(nullptr) == R::WifiJoined && car.created == 0);
        car.wifi_state = HotspotBackend::Wifi::Off;
        CHECK(h.ensure(nullptr) == R::WifiOff && car.created == 0);
        car.wifi_state = HotspotBackend::Wifi::Unknown; // connmand did not say: worth a try
        CHECK(h.ensure(nullptr) == R::Ready);
        // Moved to the channel of a Wi-Fi the car joined meanwhile: not used, the user is told.
        car.on_channel = 6;
        car.wifi_state = HotspotBackend::Wifi::Joined;
        CHECK(h.ensure(nullptr) == R::WifiJoined && !h.is_up());
    }
    {
        // The group is there, but without address or firewall, and outlives the crash: not usable.
        SimCar car;
        car.half_made = 1;
        car.spares = true;
        Hotspot h(car, 149, kFast);
        CHECK(h.ensure(nullptr) == R::Ready && car.created == 2 && car.removed == 1);
        CHECK((car.events == std::vector<std::string>{"create", "remove", "create"})); // not while connmand was dead
    }
    {
        // The same, and connmand does not come back.
        SimCar car;
        car.half_made = 1;
        car.stays_dead = true;
        Hotspot h(car, 149, kFast);
        CHECK(h.ensure(nullptr) == R::Failed && car.created == 1 && car.removed == 1 && !h.is_up());
    }
    {
        // The restarted connmand joins a Wi-Fi it knows: no second crash for nothing.
        SimCar car;
        car.joins_after_crash = true;
        Hotspot h(car, 149, kFast);
        CHECK(h.ensure(nullptr) == R::WifiJoined && car.created == 1 && !h.is_up());
    }
    {
        SimCar car;
        Hotspot h(car, 149, kFast);
        const uint64_t t = now_ms();
        CHECK(h.ensure([&] { return now_ms() - t > 5; }) == R::Cancelled);
        CHECK(car.removed == 0); // left alone in the critical moment ...
        CHECK(h.ensure(nullptr) == R::Ready); // ... and sorted out by the next call
    }
    ++g_pass;
    return 0;
}

int test_hotspot_parsers() {
    CHECK(parse_iw_channel("Interface p2p-wlan0-0\n\ttype P2P-GO\n\tchannel 149 (5745 MHz), width: 20 MHz\n") == 149);
    CHECK(parse_iw_channel("Interface wlan0\n\ttype managed\n") == 0);
    CHECK(parse_wl_channel("No scan in progress.\ncurrent mac channel\t149\ntarget channel\t149\n") == 149);
    CHECK(parse_wl_channel("") == 0);
    CHECK(parse_iw_joined_mhz("Not connected.\n") == 0 && parse_iw_joined_mhz("") == 0);
    CHECK(parse_iw_joined_mhz("Connected to 02:00:00:00:00:01 (on wlan0)\n\tSSID: x\n\tfreq: 2437\n") == 2437);
    CHECK(parse_iw_joined_mhz("Connected to 02:00:00:00:00:01 (on wlan0)\n") > 0);
    ++g_pass;
    return 0;
}

int test_factory_bluetooth() {
    using L = FactoryBluetooth::Listed;
    char dir[] = "/tmp/carplay_test_btd_XXXXXX";
    CHECK(::mkdtemp(dir) != nullptr);
    const std::string d = dir, addr = "11:22:33:AA:BB:CC";
    std::string asked, answer = "(true,)\n";
    FactoryBluetooth bt(d, [&](const std::string& id) { asked = id; return answer; });
    CHECK(bt.phones().empty() && bt.own_address().empty() && bt.own_name().empty());
    CHECK(bt.paired(addr) == L::Yes && asked == "112233aabbcc");
    CHECK(bt.paired("11-22-33-aa-bb-cc") == L::Yes);
    answer = "(false,)";
    CHECK(bt.paired(addr) == L::No);
    answer = "Error: GDBus.Error:com.tesla.BluetoothStack.error_1000002: Unknown device\n";
    CHECK(bt.paired(addr) == L::No);
    // The service does not answer: without its file nothing is known, and nobody gets blocked.
    answer = "Error: GDBus.Error:org.freedesktop.DBus.Error.ServiceUnknown\n";
    CHECK(bt.paired(addr) == L::Unknown);
    for (const char* bad : {"", "00:00:00:00:00:00", "11:22:33:AA:BB", "$(reboot)", "11:22:33:AA:BB:CC;x"}) {
        asked.clear();
        CHECK(bt.paired(bad) == L::Unknown && asked.empty()); // never reaches a shell
    }
    const auto device = [](const char* a, const char* name, const char* key, const char* present) {
        return std::string("    <device value = \"0\">\n      <bd_addr>") + a + "</bd_addr>\n      <device_name>" + name +
               "</device_name>\n      <link_key>" + key + "</link_key>\n      <Link_key_present>" + present + "</Link_key_present>\n    </device>\n";
    };
    const char* key = "01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:10";
    {
        std::ofstream f(d + "/bt_devices.xml");
        f << "<X_CYPRESS_COM_BluetoothAdapter>\n  <bt_devices>\n" << device("11:22:33:AA:BB:CC", "Test iPhone", key, "1")
          << device("22:22:33:AA:BB:CC", "half", key, "0") << "  </bt_devices>\n</X_CYPRESS_COM_BluetoothAdapter>\n";
        std::ofstream c(d + "/bt_config.xml");
        c << "<x>\n    <local_name>My Car</local_name>\n    <bd_addr>02:00:00:aa:bb:01</bd_addr>\n</x>\n";
    }
    CHECK(bt.phones().size() == 1 && bt.phones()[0].name == "Test iPhone" && bt.phones()[0].address == addr);
    CHECK(bt.paired(addr) == L::Yes && bt.paired("22:22:33:AA:BB:CC") == L::No);
    CHECK(bt.own_address() == "02:00:00:AA:BB:01" && bt.own_name() == "My Car");
    CHECK(bt.same_key(addr, "0102030405060708090a0b0c0d0e0f10") && bt.same_key(addr, "100f0e0d0c0b0a090807060504030201"));
    CHECK(!bt.same_key(addr, "ffffffffffffffffffffffffffffffff") && !bt.same_key(addr, ""));
    { std::ofstream f(d + "/bt_devices.xml"); f << "<X>\n  <bt_devices>\n  </bt_devices>\n</X>\n"; }
    CHECK(bt.paired(addr) == L::No); // as on a car whose own Bluetooth knows no phone
    CHECK(mask_bt_address(addr) == "..BB:CC" && mask_bt_address("") == "unknown");
    CHECK(std::system(("rm -rf " + d).c_str()) == 0);
    ++g_pass;
    return 0;
}

int test_log_rotation() {
    char dir[] = "/tmp/carplay_test_log_XXXXXX";
    CHECK(::mkdtemp(dir) != nullptr);
    const std::string file = std::string(dir) + "/x.log";
    std::fflush(stderr);
    const int keep = ::dup(STDERR_FILENO);
    CHECK(std::freopen(file.c_str(), "a", stderr) != nullptr);
    set_log_limit(2000);
    for (int i = 0; i < 100; ++i) LOGW("test", "line %d ........................................", i);
    set_log_limit(0);
    std::fflush(stderr);
    ::dup2(keep, STDERR_FILENO);
    ::close(keep);
    struct stat st{};
    for (const char* suffix : {"", ".1", ".2"}) {
        CHECK(::stat((file + suffix).c_str(), &st) == 0 && st.st_size > 0 && st.st_size < 2300);
    }
    std::ifstream in(file);
    std::string line, last;
    while (std::getline(in, line)) last = line;
    CHECK(last.find("line 99") != std::string::npos && last.find("] W/test") != std::string::npos);
    CHECK(last.size() > 20 && last[2] == '-' && last[5] == '_' && last[14] == '.'); // 12-24_22:40:53.123
    CHECK(std::system((std::string("rm -rf ") + dir).c_str()) == 0);
    ++g_pass;
    return 0;
}

} // namespace

int main() {
    set_log_level(LogLevel::Warn);
    if (test_bd_addr_and_bt_store() != 0) return 1;
    if (test_freq_to_channel() != 0) return 1;
    if (test_factory_bluetooth() != 0) return 1;
    if (test_hotspot_parsers() != 0) return 1;
    if (test_log_rotation() != 0) return 1;
    set_log_level(LogLevel::Error);
    if (test_hotspot_survives_connmand() != 0) return 1;
    if (test_hotspot_gives_up() != 0) return 1;
    set_log_level(LogLevel::Warn);
    if (test_dhcp_discover_request_no_router() != 0) return 1;
    if (test_mdns_announcement_and_query() != 0) return 1;
    if (test_wireless_iap2_frames() != 0) return 1;
    if (test_wireless_iap2_bootstrap_handshake() != 0) return 1;
    std::printf("ALL %d wireless unit tests PASSED\n", g_pass);
    return 0;
}
