#include "wireless/mini_dhcp_mdns.h"
#include "common/log.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace carplay::wireless {

namespace {
constexpr const char* kDhcpTag = "dhcp";
constexpr const char* kMdnsTag = "mdns";

constexpr uint8_t kDhcpMagic[4] = {0x63, 0x82, 0x53, 0x63};
constexpr uint8_t kDhcpDiscover = 1;
constexpr uint8_t kDhcpOffer = 2;
constexpr uint8_t kDhcpRequest = 3;
constexpr uint8_t kDhcpAck = 5;
constexpr uint8_t kDhcpNak = 6;

std::string ip4_str(const std::array<uint8_t, 4>& ip) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return buf;
}

std::string mac6_str(const std::array<uint8_t, 6>& m) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  m[0], m[1], m[2], m[3], m[4], m[5]);
    return buf;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void append_dns_name(Bytes& out, const std::string& fqdn) {
    size_t pos = 0;
    while (pos < fqdn.size()) {
        size_t dot = fqdn.find('.', pos);
        if (dot == std::string::npos) dot = fqdn.size();
        size_t len = dot - pos;
        if (len > 0 && len <= 63) {
            out.push_back(static_cast<uint8_t>(len));
            out.insert(out.end(), fqdn.begin() + pos, fqdn.begin() + dot);
        }
        pos = (dot < fqdn.size()) ? (dot + 1) : fqdn.size();
    }
    out.push_back(0);
}

bool decode_dns_name(const uint8_t* pkt, size_t pkt_len, size_t& offset, std::string& out_name) {
    out_name.clear();
    size_t pos = offset;
    bool jumped = false;
    int jumps = 0;
    while (pos < pkt_len) {
        uint8_t len = pkt[pos];
        if (len == 0) {
            if (!jumped) offset = pos + 1;
            return true;
        }
        if ((len & 0xc0u) == 0xc0u) {
            if (pos + 1 >= pkt_len || ++jumps > 16) return false;
            uint16_t ptr = static_cast<uint16_t>(((len & 0x3fu) << 8) | pkt[pos + 1]);
            if (!jumped) offset = pos + 2;
            jumped = true;
            pos = ptr;
            continue;
        }
        if (pos + 1 + len > pkt_len) return false;
        if (!out_name.empty()) out_name.push_back('.');
        out_name.append(reinterpret_cast<const char*>(pkt + pos + 1), len);
        pos += 1 + len;
    }
    return false;
}

void append_dns_rr(Bytes& out, const std::string& name, uint16_t type, uint16_t cls,
                   uint32_t ttl, const Bytes& rdata) {
    append_dns_name(out, name);
    append_u16_be(out, type);
    append_u16_be(out, cls);
    append_u32_be(out, ttl);
    append_u16_be(out, static_cast<uint16_t>(rdata.size()));
    append_bytes(out, rdata);
}
} // namespace

// ============================================================================
// MiniDhcpServer
// ============================================================================

MiniDhcpServer::MiniDhcpServer(DhcpConfig cfg) : cfg_(std::move(cfg)) {}

MiniDhcpServer::~MiniDhcpServer() {
    stop();
}

std::array<uint8_t, 4> MiniDhcpServer::allocate_ip_locked(const std::array<uint8_t, 6>& mac) {
    auto it = leases_.find(mac);
    if (it != leases_.end()) return it->second;

    for (uint16_t last = cfg_.pool_start_last_octet; last <= cfg_.pool_end_last_octet; ++last) {
        std::array<uint8_t, 4> cand = {
            cfg_.server_ip[0], cfg_.server_ip[1], cfg_.server_ip[2], static_cast<uint8_t>(last)
        };
        bool used = false;
        for (const auto& kv : leases_) {
            if (kv.second == cand) {
                used = true;
                break;
            }
        }
        if (!used) {
            leases_[mac] = cand;
            return cand;
        }
    }
    // Pool full: recycle first address
    std::array<uint8_t, 4> fallback = {
        cfg_.server_ip[0], cfg_.server_ip[1], cfg_.server_ip[2], cfg_.pool_start_last_octet
    };
    leases_[mac] = fallback;
    return fallback;
}

DhcpReply MiniDhcpServer::process_packet(const uint8_t* data, size_t len) {
    DhcpReply rep;
    if (!data || len < 240) return rep;
    if (data[0] != 1) return rep; // must be BOOTREQUEST
    if (data[1] != 1 || data[2] != 6) return rep; // Ethernet 6-byte MAC
    if (std::memcmp(data + 236, kDhcpMagic, 4) != 0) return rep;

    std::array<uint8_t, 6> mac{};
    std::memcpy(mac.data(), data + 28, 6);

    uint8_t msg_type = 0;
    bool has_req_ip = false;
    std::array<uint8_t, 4> req_ip{};
    bool has_server_id = false;
    std::array<uint8_t, 4> server_id{};

    size_t pos = 240;
    while (pos < len) {
        uint8_t opt = data[pos++];
        if (opt == 0) continue; // pad
        if (opt == 255) break;  // end
        if (pos >= len) break;
        uint8_t olen = data[pos++];
        if (pos + olen > len) break;
        if (opt == 53 && olen == 1) {
            msg_type = data[pos];
        } else if (opt == 50 && olen == 4) {
            has_req_ip = true;
            std::memcpy(req_ip.data(), data + pos, 4);
        } else if (opt == 54 && olen == 4) {
            has_server_id = true;
            std::memcpy(server_id.data(), data + pos, 4);
        }
        pos += olen;
    }

    if (msg_type != kDhcpDiscover && msg_type != kDhcpRequest) {
        return rep;
    }
    if (msg_type == kDhcpRequest && has_server_id && server_id != cfg_.server_ip) {
        return rep; // Request directed to another DHCP server
    }

    std::array<uint8_t, 4> yiaddr{};
    uint8_t reply_type = kDhcpOffer;
    {
        std::lock_guard<std::mutex> lk(mu_);
        yiaddr = allocate_ip_locked(mac);
        if (msg_type == kDhcpRequest) {
            if (has_req_ip &&
                (req_ip[0] != cfg_.server_ip[0] || req_ip[1] != cfg_.server_ip[1] ||
                 req_ip[2] != cfg_.server_ip[2])) {
                reply_type = kDhcpNak;
            } else {
                if (has_req_ip && req_ip[3] >= cfg_.pool_start_last_octet &&
                    req_ip[3] <= cfg_.pool_end_last_octet) {
                    yiaddr = req_ip;
                    leases_[mac] = yiaddr;
                }
                reply_type = kDhcpAck;
            }
        }
    }

    Bytes pkt(240, 0);
    pkt[0] = 2; // BOOTREPLY
    pkt[1] = 1; // Ethernet
    pkt[2] = 6; // HLEN
    pkt[3] = 0; // HOPS
    std::memcpy(pkt.data() + 4, data + 4, 4);   // XID
    std::memcpy(pkt.data() + 10, data + 10, 2); // FLAGS
    if (reply_type != kDhcpNak) {
        std::memcpy(pkt.data() + 16, yiaddr.data(), 4);         // YIADDR
        std::memcpy(pkt.data() + 20, cfg_.server_ip.data(), 4); // SIADDR
    }
    std::memcpy(pkt.data() + 28, data + 28, 16); // CHADDR
    std::memcpy(pkt.data() + 236, kDhcpMagic, 4);

    // Option 53: DHCP Message Type
    pkt.push_back(53);
    pkt.push_back(1);
    pkt.push_back(reply_type);

    // Option 54: Server Identifier
    pkt.push_back(54);
    pkt.push_back(4);
    append_bytes(pkt, cfg_.server_ip.data(), 4);

    if (reply_type != kDhcpNak) {
        // Option 51: IP Address Lease Time
        pkt.push_back(51);
        pkt.push_back(4);
        append_u32_be(pkt, cfg_.lease_time_sec);

        // Option 1: Subnet Mask
        pkt.push_back(1);
        pkt.push_back(4);
        append_bytes(pkt, cfg_.subnet_mask.data(), 4);

        // DELIBERATELY OMIT Option 3 (Router) & Option 6 (DNS) so iPhone stays on 4G/5G!
    }

    // End option
    pkt.push_back(255);
    if (pkt.size() < 300) pkt.resize(300, 0);

    rep.packet = std::move(pkt);
    rep.broadcast = true;
    rep.client_ip = yiaddr;
    rep.client_mac_str = mac6_str(mac);
    rep.client_ip_str = ip4_str(yiaddr);
    rep.msg_type = reply_type;
    return rep;
}

bool MiniDhcpServer::start(LeaseCb on_lease) {
    if (running_.load()) return true;
    on_lease_ = std::move(on_lease);

    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOGE(kDhcpTag, "socket() failed: %s", std::strerror(errno));
        return false;
    }

    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    if (!cfg_.ifname.empty()) {
        if (::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
                         cfg_.ifname.c_str(), static_cast<socklen_t>(cfg_.ifname.size() + 1)) != 0) {
            LOGE(kDhcpTag, "SO_BINDTODEVICE(%s) failed: %s", cfg_.ifname.c_str(), std::strerror(errno));
            ::close(fd);
            return false;
        }
    }

    struct sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(67);
    sin.sin_addr.s_addr = INADDR_ANY;
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin)) != 0) {
        LOGE(kDhcpTag, "bind(:67 on %s) failed: %s", cfg_.ifname.c_str(), std::strerror(errno));
        ::close(fd);
        return false;
    }

    sock_fd_ = fd;
    running_.store(true);
    thread_ = std::thread(&MiniDhcpServer::loop, this);
    LOGI(kDhcpTag, "DHCPv4 server listening on %s:67 (pool %u.%u.%u.%u-%u, no router/DNS)",
         cfg_.ifname.c_str(), cfg_.server_ip[0], cfg_.server_ip[1], cfg_.server_ip[2],
         cfg_.pool_start_last_octet, cfg_.pool_end_last_octet);
    return true;
}

void MiniDhcpServer::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join(); // before the socket goes: the thread polls it
    if (sock_fd_ >= 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
}

void MiniDhcpServer::loop() {
    uint8_t buf[2048];
    while (running_.load()) {
        struct pollfd pfd{};
        pfd.fd = sock_fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 250);
        if (pr <= 0) continue;

        struct sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        ssize_t n = ::recvfrom(sock_fd_, buf, sizeof(buf), 0,
                               reinterpret_cast<struct sockaddr*>(&from), &from_len);
        if (n <= 0) continue;

        DhcpReply rep = process_packet(buf, static_cast<size_t>(n));
        if (rep.packet.empty()) continue;

        struct sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(68);
        dst.sin_addr.s_addr = INADDR_BROADCAST;

        ssize_t sent = ::sendto(sock_fd_, rep.packet.data(), rep.packet.size(), 0,
                                reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
        const char* kind = (rep.msg_type == kDhcpOffer) ? "OFFER"
                           : (rep.msg_type == kDhcpAck) ? "ACK"
                                                        : "NAK";
        LOGI(kDhcpTag, "DHCP %s -> %s sent=%zd",
             kind, rep.client_ip_str.c_str(), sent);

        if (rep.msg_type == kDhcpAck && on_lease_) {
            on_lease_(rep.client_mac_str, rep.client_ip_str);
        }
    }
}

// ============================================================================
// MiniMdnsAdvertiser
// ============================================================================

MiniMdnsAdvertiser::MiniMdnsAdvertiser(MdnsConfig cfg) : cfg_(std::move(cfg)) {}

MiniMdnsAdvertiser::~MiniMdnsAdvertiser() {
    stop();
}

Bytes MiniMdnsAdvertiser::build_announcement(bool goodbye) const {
    const uint32_t ttl = goodbye ? 0u : 120u;
    const std::string host_fqdn = cfg_.host_name + ".local";
    const std::string airplay_svc = "_airplay._tcp.local";
    const std::string carplay_svc = "_carplay-ctrl._tcp.local";
    const std::string airplay_inst = cfg_.instance_name + "." + airplay_svc;
    const std::string carplay_inst = cfg_.instance_name + "." + carplay_svc;
    const std::string dns_sd = "_services._dns-sd._udp.local";

    // TXT rdata
    Bytes txt_rdata;
    auto add_txt = [&](const std::string& kv) {
        if (kv.size() > 255) return;
        txt_rdata.push_back(static_cast<uint8_t>(kv.size()));
        append_str(txt_rdata, kv);
    };
    add_txt("deviceid=" + cfg_.device_id);
    add_txt("features=" + cfg_.features);
    add_txt("flags=" + cfg_.flags);
    add_txt("model=" + cfg_.model);
    add_txt("srcvers=" + cfg_.srcvers);
    add_txt("protovers=" + cfg_.protovers);
    add_txt("pi=" + cfg_.pairing_id);
    if (!cfg_.public_key_hex.empty()) {
        add_txt("pk=" + cfg_.public_key_hex);
    }

    // SRV rdata
    Bytes srv_rdata;
    append_u16_be(srv_rdata, 0); // priority
    append_u16_be(srv_rdata, 0); // weight
    append_u16_be(srv_rdata, cfg_.port);
    append_dns_name(srv_rdata, host_fqdn);

    // A rdata
    Bytes a_rdata(cfg_.ipv4.begin(), cfg_.ipv4.end());

    // Build 9 answer records
    Bytes pkt;
    append_u16_be(pkt, 0);      // ID = 0
    append_u16_be(pkt, 0x8400); // QR=1, AA=1
    append_u16_be(pkt, 0);      // QDCOUNT
    append_u16_be(pkt, 9);      // ANCOUNT
    append_u16_be(pkt, 0);      // NSCOUNT
    append_u16_be(pkt, 0);      // ARCOUNT

    auto ptr_rdata = [](const std::string& target) {
        Bytes r;
        append_dns_name(r, target);
        return r;
    };

    constexpr uint16_t kTypeA = 1;
    constexpr uint16_t kTypePtr = 12;
    constexpr uint16_t kTypeTxt = 16;
    constexpr uint16_t kTypeSrv = 33;
    constexpr uint16_t kClassIn = 0x0001;
    constexpr uint16_t kClassInFlush = 0x8001;

    append_dns_rr(pkt, dns_sd, kTypePtr, kClassIn, ttl, ptr_rdata(airplay_svc));
    append_dns_rr(pkt, dns_sd, kTypePtr, kClassIn, ttl, ptr_rdata(carplay_svc));
    append_dns_rr(pkt, airplay_svc, kTypePtr, kClassIn, ttl, ptr_rdata(airplay_inst));
    append_dns_rr(pkt, carplay_svc, kTypePtr, kClassIn, ttl, ptr_rdata(carplay_inst));
    append_dns_rr(pkt, airplay_inst, kTypeSrv, kClassInFlush, ttl, srv_rdata);
    append_dns_rr(pkt, carplay_inst, kTypeSrv, kClassInFlush, ttl, srv_rdata);
    append_dns_rr(pkt, airplay_inst, kTypeTxt, kClassInFlush, ttl, txt_rdata);
    append_dns_rr(pkt, carplay_inst, kTypeTxt, kClassInFlush, ttl, txt_rdata);
    append_dns_rr(pkt, host_fqdn, kTypeA, kClassInFlush, ttl, a_rdata);

    return pkt;
}

bool MiniMdnsAdvertiser::matches_query(const uint8_t* data, size_t len) const {
    if (!data || len < 12) return false;
    uint16_t flags = read_u16_be(data + 2);
    if ((flags & 0x8000u) != 0) return false; // Ignore responses (QR=1)
    uint16_t qdcount = read_u16_be(data + 4);
    if (qdcount == 0) return false;

    const std::string host_l = to_lower_ascii(cfg_.host_name + ".local");
    const std::string inst_l = to_lower_ascii(cfg_.instance_name);

    size_t pos = 12;
    for (uint16_t i = 0; i < qdcount && pos < len; ++i) {
        std::string qname;
        if (!decode_dns_name(data, len, pos, qname)) return false;
        if (pos + 4 > len) return false;
        pos += 4; // qtype + qclass

        std::string ql = to_lower_ascii(qname);
        if (ql == "_airplay._tcp.local" ||
            ql == "_carplay-ctrl._tcp.local" ||
            ql == "_services._dns-sd._udp.local" ||
            ql == host_l ||
            ql.rfind(inst_l + ".", 0) == 0) {
            return true;
        }
    }
    return false;
}

bool MiniMdnsAdvertiser::start() {
    if (running_.load()) return true;

    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOGE(kMdnsTag, "socket() failed: %s", std::strerror(errno));
        return false;
    }

    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (!cfg_.ifname.empty()) {
        if (::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
                         cfg_.ifname.c_str(), static_cast<socklen_t>(cfg_.ifname.size() + 1)) != 0) {
            LOGE(kMdnsTag, "SO_BINDTODEVICE(%s) failed: %s", cfg_.ifname.c_str(), std::strerror(errno));
            ::close(fd);
            return false;
        }
    }

    auto try_bind = [&](uint32_t addr_be, uint16_t port) -> bool {
        struct sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = htons(port);
        sin.sin_addr.s_addr = addr_be;
        return ::bind(fd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin)) == 0;
    };

    uint32_t mcast_be = 0;
    ::inet_pton(AF_INET, "224.0.0.251", &mcast_be);
    uint32_t local_be = 0;
    std::memcpy(&local_be, cfg_.ipv4.data(), 4);

    if (try_bind(INADDR_ANY, 5353)) {
        LOGD(kMdnsTag, "bound 0.0.0.0:5353 on %s", cfg_.ifname.c_str());
    } else if (try_bind(mcast_be, 5353)) {
        LOGI(kMdnsTag, "bound 224.0.0.251:5353 on %s (coexisting with QtCar :5353)", cfg_.ifname.c_str());
    } else if (try_bind(local_be, 5353)) {
        LOGI(kMdnsTag, "bound %s:5353 on %s (TX-priority)", ip4_str(cfg_.ipv4).c_str(), cfg_.ifname.c_str());
    } else if (try_bind(local_be, 0)) {
        LOGW(kMdnsTag, "port 5353 busy; bound %s:0 (unsolicited mDNS announce mode)",
             ip4_str(cfg_.ipv4).c_str());
    } else {
        LOGE(kMdnsTag, "bind(:5353 on %s) failed: %s", cfg_.ifname.c_str(), std::strerror(errno));
        ::close(fd);
        return false;
    }

    struct in_addr local_if{};
    std::memcpy(&local_if.s_addr, cfg_.ipv4.data(), 4);
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &local_if, sizeof(local_if));

    unsigned char ttl = 255;
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct ip_mreqn mreq{};
    ::inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
    mreq.imr_address = local_if;
    mreq.imr_ifindex = static_cast<int>(::if_nametoindex(cfg_.ifname.c_str()));
    if (::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
        LOGW(kMdnsTag, "IP_ADD_MEMBERSHIP(224.0.0.251 on %s) failed: %s",
             cfg_.ifname.c_str(), std::strerror(errno));
    }

    sock_fd_ = fd;
    running_.store(true);
    thread_ = std::thread(&MiniMdnsAdvertiser::loop, this);
    LOGI(kMdnsTag, "mDNS advertising _airplay._tcp & _carplay-ctrl._tcp on %s (%s:%u)",
         cfg_.ifname.c_str(), ip4_str(cfg_.ipv4).c_str(), cfg_.port);
    return true;
}

void MiniMdnsAdvertiser::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join(); // before the socket goes: the thread polls it
    if (sock_fd_ >= 0) {
        send_packet(build_announcement(true)); // TTL=0 goodbye
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
}

void MiniMdnsAdvertiser::send_packet(const Bytes& pkt) {
    if (sock_fd_ < 0 || pkt.empty()) return;
    struct sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(5353);
    ::inet_pton(AF_INET, "224.0.0.251", &dst.sin_addr);
    ::sendto(sock_fd_, pkt.data(), pkt.size(), 0,
             reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
}

void MiniMdnsAdvertiser::loop() {
    Bytes ann = build_announcement(false);
    // Initial 3x burst so iPhone sees Bonjour immediately on Wi-Fi association
    for (int i = 0; i < 3 && running_.load(); ++i) {
        send_packet(ann);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    uint64_t next_announce = now_ms() + 3000;
    uint8_t buf[2048];
    while (running_.load()) {
        struct pollfd pfd{};
        pfd.fd = sock_fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 300);
        if (pr > 0) {
            ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
            if (n > 0 && matches_query(buf, static_cast<size_t>(n))) {
                LOGD(kMdnsTag, "mDNS query matched -> sending announcement");
                send_packet(ann);
            }
        }
        uint64_t t = now_ms();
        if (t >= next_announce) {
            send_packet(ann);
            next_announce = t + 3000;
        }
    }
}

} // namespace carplay::wireless
