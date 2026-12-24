#pragma once

#include "common/bytes.h"

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace carplay {

struct Iap2Frame {
    uint16_t msg_id = 0;
    Bytes payload;
};

struct Iap2Param {
    uint16_t id = 0;
    Bytes payload;
};

// CSM TLV builder (u16 length | u16 id | payload, big-endian)
class Iap2Builder {
public:
    Iap2Builder& add_void(uint16_t id);
    Iap2Builder& add_u8(uint16_t id, uint8_t v);
    Iap2Builder& add_u16(uint16_t id, uint16_t v);
    Iap2Builder& add_u32(uint16_t id, uint32_t v);
    Iap2Builder& add_u64(uint16_t id, uint64_t v);
    Iap2Builder& add_bytes(uint16_t id, const Bytes& v);
    Iap2Builder& add_string(uint16_t id, const std::string& s); // NUL-terminated UTF-8
    Iap2Builder& add_strings(uint16_t id, const std::vector<std::string>& vals);
    Iap2Builder& add_u16_list(uint16_t id, const std::vector<uint16_t>& vals);
    Iap2Builder& add_group(uint16_t id, const Iap2Builder& child);

    const Bytes& body() const { return body_; }
    Iap2Frame build(uint16_t msg_id) const { return Iap2Frame{msg_id, body_}; }

private:
    Iap2Builder& add_raw(uint16_t id, const uint8_t* data, size_t len);
    Bytes body_;
};

std::vector<Iap2Param> iap2_parse_params(const uint8_t* data, size_t len);
inline std::vector<Iap2Param> iap2_parse_params(const Bytes& b) {
    return iap2_parse_params(b.data(), b.size());
}
const Iap2Param* iap2_find_param(const std::vector<Iap2Param>& params, uint16_t id);
std::string iap2_param_string(const Iap2Param& p);

// CSM Framer: 0x4040 | u16 length | u16 messageId | body
class Iap2CsmFramer {
public:
    static Bytes encode_frame(uint16_t msg_id, const Bytes& body);
    std::vector<Iap2Frame> offer(const uint8_t* data, size_t len);

private:
    Bytes buf_;
};

// iAP2 Link Engine (0xFF 0x5A)
class Iap2LinkEngine {
public:
    static constexpr uint8_t kControlSessionId = 10;
    static constexpr uint8_t kEaSessionId = 11;
    static constexpr uint8_t kFileTransferSessionId = 12;

    enum class State { Idle, Detecting, Negotiating, Normal, Dead };

    struct Event {
        enum class Kind { Control, FileTransfer, Writable, Dead };
        Kind kind;
        Bytes bytes;
        bool writable = false;
        std::string reason;
    };

    struct SessionDesc {
        uint8_t id = 0;
        uint8_t kind = 0;
        uint8_t version = 0;
    };

    struct SyncPayload {
        uint8_t max_outgoing = 30;
        uint16_t max_length = 0xffff;
        uint16_t retrans_timeout_ms = 4000;
        uint16_t ack_timeout_ms = 500;
        uint8_t max_retrans = 4;
        uint8_t max_acks = 3;
        std::vector<SessionDesc> sessions;

        Bytes encode() const;
        static std::optional<SyncPayload> decode(const uint8_t* data, size_t len);
    };

    Iap2LinkEngine();

    void start(bool wired_initiator, uint64_t now_ms);
    void feed(const uint8_t* data, size_t len, uint64_t now_ms);
    void feed_eof();
    void advance_time(uint64_t now_ms);

    bool send_control(const Bytes& payload, uint64_t now_ms);
    bool send_file_transfer(const Bytes& payload, uint64_t now_ms);

    State state() const { return state_; }
    bool is_normal() const { return state_ == State::Normal; }
    bool is_dead() const { return state_ == State::Dead; }
    size_t max_payload_bytes() const;

    Bytes take_output();
    std::optional<Event> poll_event();

private:
    struct Header {
        uint16_t length = 0;
        uint8_t control = 0;
        uint8_t sequence = 0;
        uint8_t ack = 0;
        uint8_t session_id = 0;
    };

    struct Packet {
        uint8_t sequence = 0;
        uint8_t session_id = 0;
        Bytes payload;
        int retrans = 0;
        uint64_t deadline_ms = 0;
    };

    SyncPayload local_sync() const;
    bool parse_available(uint64_t now_ms);
    void enter_negotiating(uint64_t now_ms);
    void process_frame(const Header& hdr, const Bytes* payload, uint64_t now_ms);
    void handle_sync(const SyncPayload& sync, uint8_t seq);
    void handle_ack(uint8_t ack, uint64_t now_ms);
    void handle_eack(const Bytes& missing);
    void handle_data(Packet pkt, uint64_t now_ms);
    void send_packet(Packet pkt, uint64_t now_ms);
    void retransmit_due(uint64_t now_ms);
    void send_sync();
    void send_ack();
    void send_eack(const std::vector<uint8_t>& missing);
    void send_data(uint8_t seq, uint8_t session_id, const Bytes& payload);
    void write_packet(const Bytes* payload, uint8_t seq, uint8_t ctrl, uint8_t session_id);
    void die(const std::string& reason);

    State state_ = State::Idle;
    SyncPayload peer_sync_;
    bool peer_sync_received_ = false;
    uint8_t sent_seq_ = 99;
    bool has_last_sent_ack_ = false;
    uint8_t last_sent_ack_ = 0;
    uint8_t last_rx_in_order_ = 0;
    bool has_last_acked_rx_ = false;
    uint8_t last_acked_rx_ = 0;
    int accum_acks_ = 0;
    bool writable_ = false;

    std::vector<Packet> unacked_;
    std::deque<Packet> queued_;
    std::vector<Packet> ooo_;
    std::deque<Event> events_;
    Bytes output_;
    Bytes rx_buf_;
    std::optional<Header> awaiting_payload_;

    uint64_t marker_deadline_ = 0;
    uint64_t sync_deadline_ = 0;
    uint64_t send_ack_deadline_ = 0;
    uint64_t rx_ack_deadline_ = 0;
};

} // namespace carplay
