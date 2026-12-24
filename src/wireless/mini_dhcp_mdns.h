#pragma once

#include "common/bytes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace carplay::wireless {

struct DhcpConfig {
    std::string ifname = "p2p-wlan0-0";
    std::array<uint8_t, 4> server_ip = {192, 168, 77, 1};
    std::array<uint8_t, 4> subnet_mask = {255, 255, 255, 0};
    uint8_t pool_start_last_octet = 10; // 192.168.77.10
    uint8_t pool_end_last_octet = 20;   // 192.168.77.20
    uint32_t lease_time_sec = 3600;
};

struct DhcpReply {
    Bytes packet;
    bool broadcast = true;
    std::array<uint8_t, 4> client_ip{};
    std::string client_mac_str;
    std::string client_ip_str;
    uint8_t msg_type = 0; // 2=OFFER, 5=ACK, 6=NAK
};

// Lightweight pure-C++ UDP DHCPv4 responder bound exclusively to p2p-wlan0-*.
// Deliberately omits Option 3 (Router) and Option 6 (DNS) so iPhone keeps cellular 4G/5G active.
class MiniDhcpServer {
public:
    using LeaseCb = std::function<void(const std::string& mac, const std::string& ip)>;

    explicit MiniDhcpServer(DhcpConfig cfg = {});
    ~MiniDhcpServer();

    MiniDhcpServer(const MiniDhcpServer&) = delete;
    MiniDhcpServer& operator=(const MiniDhcpServer&) = delete;

    // Pure packet processor (testable offline without sockets/root).
    // Returns empty packet in reply if request should be ignored.
    DhcpReply process_packet(const uint8_t* data, size_t len);

    bool start(LeaseCb on_lease = nullptr);
    void stop();
    bool is_running() const { return running_.load(); }

private:
    std::array<uint8_t, 4> allocate_ip_locked(const std::array<uint8_t, 6>& mac);
    void loop();

    DhcpConfig cfg_;
    LeaseCb on_lease_;
    std::mutex mu_;
    std::map<std::array<uint8_t, 6>, std::array<uint8_t, 4>> leases_;

    int sock_fd_ = -1;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

struct MdnsConfig {
    std::string ifname = "p2p-wlan0-0";
    std::string instance_name = "TeslaCarPlay";
    std::string host_name = "TeslaCarPlay"; // advertised as <host_name>.local
    std::array<uint8_t, 4> ipv4 = {192, 168, 77, 1};
    uint16_t port = 7000;
    std::string device_id = "02:00:00:00:00:01";
    std::string pairing_id = "00000000-0000-0000-0000-000000000001";
    std::string public_key_hex;
    std::string model = "TeslaCarPlay1,1";
    std::string features = "0x44540380,0x61";
    std::string flags = "0x4";
    std::string srcvers = "366.0";
    std::string protovers = "1.1";
};

// Minimal RFC 6762 mDNS advertiser for _airplay._tcp.local & _carplay-ctrl._tcp.local.
class MiniMdnsAdvertiser {
public:
    explicit MiniMdnsAdvertiser(MdnsConfig cfg = {});
    ~MiniMdnsAdvertiser();

    MiniMdnsAdvertiser(const MiniMdnsAdvertiser&) = delete;
    MiniMdnsAdvertiser& operator=(const MiniMdnsAdvertiser&) = delete;

    // Pure wire-format builders/parsers (testable offline without sockets).
    Bytes build_announcement(bool goodbye = false) const;
    bool matches_query(const uint8_t* data, size_t len) const;

    bool start();
    void stop();
    bool is_running() const { return running_.load(); }

private:
    void send_packet(const Bytes& pkt);
    void loop();

    MdnsConfig cfg_;
    int sock_fd_ = -1;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace carplay::wireless
