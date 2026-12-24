#include "apple/iap2_link.h"
#include "common/log.h"

#include <algorithm>
#include <cstring>

namespace carplay {

namespace {
constexpr uint8_t kIap2Marker[6] = {0xff, 0x55, 0x02, 0x00, 0xee, 0x10};
constexpr uint8_t kLinkStartHi = 0xff;
constexpr uint8_t kLinkStartLo = 0x5a;
constexpr size_t kLinkHeaderBytes = 9;
constexpr size_t kChecksumBytes = 1;
constexpr uint8_t kCtrlSyn = 0x80;
constexpr uint8_t kCtrlAck = 0x40;
constexpr uint8_t kCtrlEack = 0x20;
constexpr uint8_t kCtrlRst = 0x10;
constexpr uint8_t kSyncVersion = 1;
constexpr int kAckSlack = 10;

uint8_t iap2_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += data[i];
    return static_cast<uint8_t>((0u - sum) & 0xffu);
}

bool iap2_checksum_valid(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += data[i];
    return (sum & 0xffu) == 0;
}

int seq_dist(uint8_t seq, uint8_t prev) {
    return static_cast<int>(static_cast<uint8_t>(seq - prev));
}

uint8_t next_seq(uint8_t seq) {
    return static_cast<uint8_t>(seq + 1);
}
} // namespace

// --- Iap2Builder ---

Iap2Builder& Iap2Builder::add_raw(uint16_t id, const uint8_t* data, size_t len) {
    uint16_t total = static_cast<uint16_t>(4 + len);
    append_u16_be(body_, total);
    append_u16_be(body_, id);
    if (len > 0) append_bytes(body_, data, len);
    return *this;
}

Iap2Builder& Iap2Builder::add_void(uint16_t id) { return add_raw(id, nullptr, 0); }
Iap2Builder& Iap2Builder::add_u8(uint16_t id, uint8_t v) { return add_raw(id, &v, 1); }
Iap2Builder& Iap2Builder::add_u16(uint16_t id, uint16_t v) {
    uint8_t b[2]; write_u16_be(b, v); return add_raw(id, b, 2);
}
Iap2Builder& Iap2Builder::add_u32(uint16_t id, uint32_t v) {
    uint8_t b[4]; write_u32_be(b, v); return add_raw(id, b, 4);
}
Iap2Builder& Iap2Builder::add_u64(uint16_t id, uint64_t v) {
    uint8_t b[8]; write_u64_be(b, v); return add_raw(id, b, 8);
}
Iap2Builder& Iap2Builder::add_bytes(uint16_t id, const Bytes& v) {
    return add_raw(id, v.data(), v.size());
}
Iap2Builder& Iap2Builder::add_string(uint16_t id, const std::string& s) {
    Bytes b(s.begin(), s.end());
    b.push_back(0);
    return add_raw(id, b.data(), b.size());
}
Iap2Builder& Iap2Builder::add_strings(uint16_t id, const std::vector<std::string>& vals) {
    Bytes b;
    for (const auto& s : vals) {
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    }
    return add_raw(id, b.data(), b.size());
}
Iap2Builder& Iap2Builder::add_u16_list(uint16_t id, const std::vector<uint16_t>& vals) {
    Bytes b;
    b.reserve(vals.size() * 2);
    for (uint16_t v : vals) append_u16_be(b, v);
    return add_raw(id, b.data(), b.size());
}
Iap2Builder& Iap2Builder::add_group(uint16_t id, const Iap2Builder& child) {
    return add_raw(id, child.body_.data(), child.body_.size());
}

std::vector<Iap2Param> iap2_parse_params(const uint8_t* data, size_t len) {
    std::vector<Iap2Param> out;
    size_t pos = 0;
    while (pos + 4 <= len) {
        uint16_t plen = read_u16_be(data + pos);
        uint16_t pid = read_u16_be(data + pos + 2);
        if (plen < 4 || pos + plen > len) break;
        out.push_back(Iap2Param{pid, Bytes(data + pos + 4, data + pos + plen)});
        pos += plen;
    }
    return out;
}

const Iap2Param* iap2_find_param(const std::vector<Iap2Param>& params, uint16_t id) {
    for (const auto& p : params) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

std::string iap2_param_string(const Iap2Param& p) {
    size_t n = p.payload.size();
    while (n > 0 && p.payload[n - 1] == 0) --n;
    return std::string(reinterpret_cast<const char*>(p.payload.data()), n);
}

// --- Iap2CsmFramer ---

Bytes Iap2CsmFramer::encode_frame(uint16_t msg_id, const Bytes& body) {
    Bytes out;
    out.reserve(6 + body.size());
    append_u16_be(out, 0x4040);
    append_u16_be(out, static_cast<uint16_t>(6 + body.size()));
    append_u16_be(out, msg_id);
    append_bytes(out, body);
    return out;
}

std::vector<Iap2Frame> Iap2CsmFramer::offer(const uint8_t* data, size_t len) {
    std::vector<Iap2Frame> frames;
    if (len > 0) buf_.insert(buf_.end(), data, data + len);
    while (true) {
        while (buf_.size() >= 2 && !(buf_[0] == 0x40 && buf_[1] == 0x40)) {
            buf_.erase(buf_.begin());
        }
        if (buf_.size() < 6) break;
        uint16_t flen = read_u16_be(buf_.data() + 2);
        if (flen < 6) {
            buf_.erase(buf_.begin());
            continue;
        }
        if (buf_.size() < flen) break;
        uint16_t msg_id = read_u16_be(buf_.data() + 4);
        Bytes body(buf_.begin() + 6, buf_.begin() + flen);
        buf_.erase(buf_.begin(), buf_.begin() + flen);
        frames.push_back(Iap2Frame{msg_id, std::move(body)});
    }
    return frames;
}

// --- Iap2LinkEngine ---

Bytes Iap2LinkEngine::SyncPayload::encode() const {
    Bytes out;
    out.reserve(10 + sessions.size() * 3);
    out.push_back(kSyncVersion);
    out.push_back(max_outgoing);
    append_u16_be(out, max_length);
    append_u16_be(out, retrans_timeout_ms);
    append_u16_be(out, ack_timeout_ms);
    out.push_back(max_retrans);
    out.push_back(max_acks);
    for (const auto& s : sessions) {
        out.push_back(s.id);
        out.push_back(s.kind);
        out.push_back(s.version);
    }
    return out;
}

std::optional<Iap2LinkEngine::SyncPayload> Iap2LinkEngine::SyncPayload::decode(const uint8_t* data, size_t len) {
    if (len < 10 || data[0] != kSyncVersion) return std::nullopt;
    SyncPayload sp;
    sp.max_outgoing = data[1];
    sp.max_length = read_u16_be(data + 2);
    sp.retrans_timeout_ms = read_u16_be(data + 4);
    sp.ack_timeout_ms = read_u16_be(data + 6);
    sp.max_retrans = data[8];
    sp.max_acks = data[9];
    for (size_t off = 10; off + 3 <= len; off += 3) {
        sp.sessions.push_back(SessionDesc{data[off], data[off + 1], data[off + 2]});
    }
    return sp;
}

Iap2LinkEngine::Iap2LinkEngine() {
    peer_sync_ = local_sync();
}

Iap2LinkEngine::SyncPayload Iap2LinkEngine::local_sync() const {
    SyncPayload sp;
    sp.max_outgoing = 30;
    sp.max_length = 0xffff;
    sp.retrans_timeout_ms = 4000;
    sp.ack_timeout_ms = 500;
    sp.max_retrans = 4;
    sp.max_acks = 3;
    sp.sessions = {
        SessionDesc{kControlSessionId, 0, 1},
        SessionDesc{kEaSessionId, 2, 1},
        SessionDesc{kFileTransferSessionId, 1, 2},
    };
    return sp;
}

size_t Iap2LinkEngine::max_payload_bytes() const {
    if (peer_sync_.max_length <= kLinkHeaderBytes + kChecksumBytes) return 512;
    return peer_sync_.max_length - kLinkHeaderBytes - kChecksumBytes;
}

void Iap2LinkEngine::start(bool wired_initiator, uint64_t now_ms) {
    if (state_ != State::Idle) return;
    state_ = State::Detecting;
    append_bytes(output_, kIap2Marker, sizeof(kIap2Marker));
    marker_deadline_ = now_ms + 1000;
    if (wired_initiator && state_ != State::Dead) {
        enter_negotiating(now_ms);
    }
}

void Iap2LinkEngine::enter_negotiating(uint64_t now_ms) {
    state_ = State::Negotiating;
    marker_deadline_ = 0;
    send_sync();
    if (state_ != State::Dead) {
        sync_deadline_ = now_ms + 500;
    }
}

void Iap2LinkEngine::feed(const uint8_t* data, size_t len, uint64_t now_ms) {
    if (state_ == State::Dead || len == 0) return;
    rx_buf_.insert(rx_buf_.end(), data, data + len);
    while (parse_available(now_ms) && state_ != State::Dead) {}
}

void Iap2LinkEngine::feed_eof() {
    die("EOF");
}

void Iap2LinkEngine::advance_time(uint64_t now_ms) {
    if (state_ == State::Dead) return;
    if (marker_deadline_ && now_ms >= marker_deadline_) {
        marker_deadline_ = 0;
        if (state_ == State::Detecting) {
            append_bytes(output_, kIap2Marker, sizeof(kIap2Marker));
            marker_deadline_ = now_ms + 1000;
        }
    }
    if (sync_deadline_ && now_ms >= sync_deadline_) {
        sync_deadline_ = 0;
        if (state_ == State::Negotiating) {
            send_sync();
            sync_deadline_ = now_ms + 500;
        }
    }
    if (send_ack_deadline_ && now_ms >= send_ack_deadline_) {
        send_ack_deadline_ = 0;
        if (state_ == State::Normal) {
            last_acked_rx_ = last_rx_in_order_;
            has_last_acked_rx_ = true;
            send_ack();
        }
    }
    if (rx_ack_deadline_ && now_ms >= rx_ack_deadline_) {
        rx_ack_deadline_ = 0;
        retransmit_due(now_ms);
    }
}

bool Iap2LinkEngine::send_control(const Bytes& payload, uint64_t now_ms) {
    if (state_ == State::Dead) return false;
    Packet p;
    p.session_id = kControlSessionId;
    p.payload = payload;
    send_packet(std::move(p), now_ms);
    return state_ != State::Dead;
}

bool Iap2LinkEngine::send_file_transfer(const Bytes& payload, uint64_t now_ms) {
    if (state_ == State::Dead) return false;
    uint8_t ft_id = kFileTransferSessionId;
    for (const auto& s : peer_sync_.sessions) {
        if (s.kind == 1 && (s.version == 1 || s.version == 2)) {
            ft_id = s.id;
            break;
        }
    }
    Packet p;
    p.session_id = ft_id;
    p.payload = payload;
    send_packet(std::move(p), now_ms);
    return state_ != State::Dead;
}

Bytes Iap2LinkEngine::take_output() {
    Bytes out;
    out.swap(output_);
    return out;
}

std::optional<Iap2LinkEngine::Event> Iap2LinkEngine::poll_event() {
    if (events_.empty()) return std::nullopt;
    Event e = std::move(events_.front());
    events_.pop_front();
    return e;
}

bool Iap2LinkEngine::parse_available(uint64_t now_ms) {
    if (state_ == State::Dead) return false;
    if (state_ == State::Detecting) {
        if (rx_buf_.size() < sizeof(kIap2Marker)) return false;
        if (std::memcmp(rx_buf_.data(), kIap2Marker, sizeof(kIap2Marker)) != 0) {
            die("iAP2 marker mismatch");
            return false;
        }
        rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + sizeof(kIap2Marker));
        enter_negotiating(now_ms);
        return true;
    }

    if (awaiting_payload_) {
        size_t need = awaiting_payload_->length - kLinkHeaderBytes;
        if (rx_buf_.size() < need) return false;
        Bytes pwc(rx_buf_.begin(), rx_buf_.begin() + need);
        rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + need);
        Header hdr = *awaiting_payload_;
        awaiting_payload_.reset();
        if (iap2_checksum_valid(pwc.data(), pwc.size())) {
            pwc.pop_back(); // strip checksum
            process_frame(hdr, &pwc, now_ms);
        }
        return true;
    }

    bool discarded = false;
    while (rx_buf_.size() >= 2 && !(rx_buf_[0] == kLinkStartHi && rx_buf_[1] == kLinkStartLo)) {
        rx_buf_.erase(rx_buf_.begin());
        discarded = true;
    }
    if (rx_buf_.size() < kLinkHeaderBytes) return discarded;

    uint8_t raw_hdr[kLinkHeaderBytes];
    std::memcpy(raw_hdr, rx_buf_.data(), kLinkHeaderBytes);
    rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + kLinkHeaderBytes);

    if (!iap2_checksum_valid(raw_hdr, kLinkHeaderBytes)) return true;
    Header hdr;
    hdr.length = read_u16_be(raw_hdr + 2);
    hdr.control = raw_hdr[4];
    hdr.sequence = raw_hdr[5];
    hdr.ack = raw_hdr[6];
    hdr.session_id = raw_hdr[7];
    if (hdr.length < kLinkHeaderBytes) return true;
    if (hdr.length == kLinkHeaderBytes) {
        process_frame(hdr, nullptr, now_ms);
    } else {
        awaiting_payload_ = hdr;
    }
    return true;
}

void Iap2LinkEngine::process_frame(const Header& hdr, const Bytes* payload, uint64_t now_ms) {
    if (hdr.control & kCtrlRst) {
        die("peer sent iAP2 reset");
        return;
    }
    if (hdr.control & kCtrlSyn) {
        if (payload) {
            auto sp = SyncPayload::decode(payload->data(), payload->size());
            if (sp) handle_sync(*sp, hdr.sequence);
        }
    }
    if (hdr.control & kCtrlAck) {
        accum_acks_ += 1;
        handle_ack(hdr.ack, now_ms);
    }
    if ((hdr.control & kCtrlEack) && payload) {
        handle_eack(*payload);
    }
    if (((hdr.control & ~kCtrlAck) == 0) && payload) {
        Packet p;
        p.sequence = hdr.sequence;
        p.session_id = hdr.session_id;
        p.payload = *payload;
        handle_data(std::move(p), now_ms);
    }
    if (peer_sync_.max_acks > 0 && accum_acks_ >= peer_sync_.max_acks) {
        accum_acks_ = 0;
        last_acked_rx_ = last_rx_in_order_;
        has_last_acked_rx_ = true;
        send_ack();
    }
}

void Iap2LinkEngine::handle_sync(const SyncPayload& sync, uint8_t seq) {
    if (state_ != State::Negotiating) return;
    peer_sync_ = sync;
    peer_sync_received_ = true;
    last_rx_in_order_ = seq;
    last_acked_rx_ = seq;
    has_last_acked_rx_ = true;
    send_ack();
}

void Iap2LinkEngine::handle_ack(uint8_t ack, uint64_t now_ms) {
    if (state_ == State::Negotiating) {
        if (!peer_sync_received_) return;
        state_ = State::Normal;
        sync_deadline_ = 0;
        if (!writable_) {
            writable_ = true;
            Event ev;
            ev.kind = Event::Kind::Writable;
            ev.writable = true;
            events_.push_back(std::move(ev));
        }
    }
    last_sent_ack_ = ack;
    has_last_sent_ack_ = true;

    bool rearmed = false;
    while (!unacked_.empty()) {
        int dist = seq_dist(unacked_.front().sequence, last_sent_ack_);
        if (dist > 0 && dist <= peer_sync_.max_acks + kAckSlack) {
            rx_ack_deadline_ = unacked_.front().deadline_ms;
            rearmed = true;
            break;
        }
        unacked_.erase(unacked_.begin());
    }
    if (!rearmed) rx_ack_deadline_ = 0;

    while (!queued_.empty() &&
           (!has_last_sent_ack_ || seq_dist(sent_seq_, last_sent_ack_) < peer_sync_.max_outgoing)) {
        Packet p = std::move(queued_.front());
        queued_.pop_front();
        send_packet(std::move(p), now_ms);
    }
}

void Iap2LinkEngine::handle_eack(const Bytes& missing) {
    if (state_ != State::Normal) return;
    for (auto& pkt : unacked_) {
        if (std::find(missing.begin(), missing.end(), pkt.sequence) == missing.end()) continue;
        pkt.retrans += 1;
        if (peer_sync_.max_retrans > 0 && pkt.retrans >= peer_sync_.max_retrans) {
            die("iAP2 packet unacknowledged (EACK)");
            return;
        }
        send_data(pkt.sequence, pkt.session_id, pkt.payload);
        send_ack_deadline_ = 0;
        rx_ack_deadline_ = pkt.deadline_ms;
    }
}

void Iap2LinkEngine::handle_data(Packet pkt, uint64_t now_ms) {
    int dist = seq_dist(pkt.sequence, last_rx_in_order_);
    if (dist == 0 || dist > peer_sync_.max_outgoing + kAckSlack) {
        send_ack();
        return;
    }
    for (const auto& existing : ooo_) {
        if (existing.sequence == pkt.sequence) return;
    }
    ooo_.push_back(std::move(pkt));
    if (dist > 1) {
        if (dist >= peer_sync_.max_outgoing) {
            std::vector<uint8_t> missing;
            uint8_t s = last_rx_in_order_;
            while (seq_dist(ooo_.back().sequence, s) > 1) {
                s = next_seq(s);
                missing.push_back(s);
            }
            send_ack_deadline_ = 0;
            send_eack(missing);
        }
        return;
    }

    std::sort(ooo_.begin(), ooo_.end(), [&](const Packet& a, const Packet& b) {
        return seq_dist(a.sequence, last_rx_in_order_) < seq_dist(b.sequence, last_rx_in_order_);
    });

    while (!ooo_.empty() && seq_dist(ooo_.front().sequence, last_rx_in_order_) == 1) {
        Packet in_order = std::move(ooo_.front());
        ooo_.erase(ooo_.begin());
        last_rx_in_order_ = in_order.sequence;
        if (in_order.session_id == kControlSessionId) {
            Event ev;
            ev.kind = Event::Kind::Control;
            ev.bytes = std::move(in_order.payload);
            events_.push_back(std::move(ev));
        } else {
            // Check if file transfer session (default 12 or peer-declared kind==1)
            bool is_ft = (in_order.session_id == kFileTransferSessionId);
            for (const auto& s : peer_sync_.sessions) {
                if (s.kind == 1 && s.id == in_order.session_id) is_ft = true;
            }
            if (is_ft) {
                Event ev;
                ev.kind = Event::Kind::FileTransfer;
                ev.bytes = std::move(in_order.payload);
                events_.push_back(std::move(ev));
            }
        }
    }

    if (peer_sync_.max_acks == 0) return;
    int win = std::max(1, static_cast<int>(peer_sync_.max_outgoing));
    if (!has_last_acked_rx_ || seq_dist(last_rx_in_order_, last_acked_rx_) >= win) {
        send_ack_deadline_ = 0;
        last_acked_rx_ = last_rx_in_order_;
        has_last_acked_rx_ = true;
        send_ack();
    } else {
        send_ack_deadline_ = now_ms + peer_sync_.ack_timeout_ms;
    }
}

void Iap2LinkEngine::send_packet(Packet pkt, uint64_t now_ms) {
    if (state_ != State::Normal ||
        (has_last_sent_ack_ && seq_dist(sent_seq_, last_sent_ack_) > peer_sync_.max_outgoing)) {
        if (queued_.size() >= 128) {
            die("iAP2 outbound queue overflow");
        } else {
            queued_.push_back(std::move(pkt));
        }
        return;
    }
    sent_seq_ = next_seq(sent_seq_);
    pkt.sequence = sent_seq_;
    pkt.retrans = 0;
    pkt.deadline_ms = now_ms + peer_sync_.retrans_timeout_ms;
    send_ack_deadline_ = 0;
    send_data(pkt.sequence, pkt.session_id, pkt.payload);
    last_acked_rx_ = last_rx_in_order_;
    has_last_acked_rx_ = true;
    if (peer_sync_.max_retrans > 0) {
        if (rx_ack_deadline_ == 0) rx_ack_deadline_ = pkt.deadline_ms; // older packets are due first
        unacked_.push_back(std::move(pkt));
    } else {
        last_sent_ack_ = sent_seq_;
        has_last_sent_ack_ = true;
    }
}

void Iap2LinkEngine::retransmit_due(uint64_t now_ms) {
    if (state_ != State::Normal || unacked_.empty()) return;
    auto it = std::min_element(unacked_.begin(), unacked_.end(),
                               [](const Packet& a, const Packet& b) { return a.deadline_ms < b.deadline_ms; });
    it->deadline_ms = now_ms + peer_sync_.retrans_timeout_ms;
    it->retrans += 1;
    if (it->retrans >= peer_sync_.max_retrans) {
        die("iAP2 packet retransmit limit exceeded (seq=" + std::to_string(it->sequence) +
            " session=" + std::to_string(it->session_id) + " peer_ack=" + std::to_string(last_sent_ack_) +
            " sent=" + std::to_string(sent_seq_) + " unacked=" + std::to_string(unacked_.size()) + ")");
        return;
    }
    send_data(it->sequence, it->session_id, it->payload);
    uint64_t next_dl = it->deadline_ms;
    for (const auto& p : unacked_) {
        if (p.deadline_ms < next_dl) next_dl = p.deadline_ms;
    }
    rx_ack_deadline_ = next_dl;
}

void Iap2LinkEngine::send_sync() {
    Bytes sp = local_sync().encode();
    write_packet(&sp, sent_seq_, kCtrlSyn, 0);
}
void Iap2LinkEngine::send_ack() {
    write_packet(nullptr, sent_seq_, kCtrlAck, 0);
}
void Iap2LinkEngine::send_eack(const std::vector<uint8_t>& missing) {
    write_packet(&missing, sent_seq_, kCtrlEack, 0);
}
void Iap2LinkEngine::send_data(uint8_t seq, uint8_t session_id, const Bytes& payload) {
    write_packet(&payload, seq, kCtrlAck, session_id);
}

void Iap2LinkEngine::write_packet(const Bytes* payload, uint8_t seq, uint8_t ctrl, uint8_t session_id) {
    if (state_ == State::Dead) return;
    accum_acks_ = 0;
    uint16_t total_len = static_cast<uint16_t>(
        payload ? (kLinkHeaderBytes + payload->size() + kChecksumBytes) : kLinkHeaderBytes);
    uint8_t hdr[kLinkHeaderBytes];
    hdr[0] = kLinkStartHi;
    hdr[1] = kLinkStartLo;
    write_u16_be(hdr + 2, total_len);
    hdr[4] = ctrl;
    hdr[5] = seq;
    hdr[6] = last_rx_in_order_;
    hdr[7] = session_id;
    hdr[8] = iap2_checksum(hdr, kLinkHeaderBytes - 1);
    append_bytes(output_, hdr, kLinkHeaderBytes);
    if (payload) {
        append_bytes(output_, *payload);
        output_.push_back(iap2_checksum(payload->data(), payload->size()));
    }
}

void Iap2LinkEngine::die(const std::string& reason) {
    if (state_ == State::Dead) return;
    state_ = State::Dead;
    marker_deadline_ = sync_deadline_ = send_ack_deadline_ = rx_ack_deadline_ = 0;
    writable_ = false;
    output_.clear();
    events_.clear();
    Event ev;
    ev.kind = Event::Kind::Dead;
    ev.reason = reason;
    events_.push_back(std::move(ev));
}

} // namespace carplay
