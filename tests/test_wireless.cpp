#include "apple/iap2_link.h"
#include "apple/mfi_auth.h"
#include "common/bytes.h"
#include "common/log.h"
#include "wireless/bsa_client.h"
#include "wireless/iap2_wireless.h"
#include "wireless/mini_dhcp_mdns.h"
#include "wireless/wifi_p2p_ap.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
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

} // namespace

int main() {
    set_log_level(LogLevel::Warn);
    if (test_bd_addr_and_bt_store() != 0) return 1;
    if (test_freq_to_channel() != 0) return 1;
    if (test_dhcp_discover_request_no_router() != 0) return 1;
    if (test_mdns_announcement_and_query() != 0) return 1;
    if (test_wireless_iap2_frames() != 0) return 1;
    if (test_wireless_iap2_bootstrap_handshake() != 0) return 1;
    std::printf("ALL %d wireless unit tests PASSED\n", g_pass);
    return 0;
}
