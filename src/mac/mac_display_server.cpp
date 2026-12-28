#include "mac/mac_display_server.h"
#include "common/log.h"

namespace carplay {

using mac_proto::ByeReason;
using mac_proto::Msg;

namespace {
constexpr const char* kTag = "mac-display";
constexpr uint64_t kSilenceMs = 5000; // the Mac pings every second
} // namespace

MacDisplayServer::MacDisplayServer(INetStack& stack, MacDisplayMode mode, MacDisplayCallbacks cbs)
    : stack_(stack), mode_(mode), cbs_(std::move(cbs)) {}

MacDisplayServer::~MacDisplayServer() { close(); }

bool MacDisplayServer::listen(uint16_t port) {
    if (server_) return true;
    server_ = stack_.listen_tcp(port, [this](std::shared_ptr<ITcpConn> c) { on_accept(std::move(c)); });
    return server_ != nullptr;
}

void MacDisplayServer::close() {
    if (server_) {
        server_->close_now();
        server_.reset();
    }
    drop("closed");
}

void MacDisplayServer::drop(const char* why) {
    if (auto c = std::move(conn_)) {
        conn_.reset();
        c->set_callbacks(nullptr, nullptr);
        c->close_now();
        LOGI(kTag, "connection ended: %s", why);
    }
    on_closed();
}

void MacDisplayServer::on_closed() {
    conn_.reset();
    rx_.clear();
    decoding_.clear();
    configured_ = false;
    if (audio_on_) {
        audio_on_ = false;
        cbs_.on_audio_stopped();
    }
    if (started_) {
        started_ = false;
        cbs_.on_ended();
    }
}

void MacDisplayServer::on_accept(std::shared_ptr<ITcpConn> conn) {
    drop("replaced by a new one"); // a Mac that lost the link comes back before the old one times out
    conn_ = std::move(conn);
    last_rx_ms_ = now_ms();
    LOGI(kTag, "connection from %s", conn_->remote_endpoint().str().c_str());
    conn_->set_callbacks([this](const uint8_t* d, size_t n) { on_data(d, n); },
                         [this] {
                             LOGI(kTag, "the Mac closed the connection");
                             on_closed();
                         });
}

void MacDisplayServer::on_data(const uint8_t* data, size_t len) {
    last_rx_ms_ = now_ms();
    append_bytes(rx_, data, len);
    size_t off = 0;
    while (rx_.size() - off >= mac_proto::kHeaderLen) {
        const uint8_t* h = rx_.data() + off;
        const size_t n = read_u32_le(h);
        if (n > mac_proto::kMaxPayload) return drop("oversized message");
        if (rx_.size() - off < mac_proto::kHeaderLen + n) break;
        if (!handle(static_cast<Msg>(h[4]), h[5], h + mac_proto::kHeaderLen, n)) return drop("protocol error");
        if (!conn_) return; // ended while handling: rx_ is gone
        off += mac_proto::kHeaderLen + n;
    }
    if (off > 0) rx_.erase(rx_.begin(), rx_.begin() + static_cast<std::ptrdiff_t>(off));
}

bool MacDisplayServer::handle(Msg type, uint8_t flags, const uint8_t* p, size_t len) {
    if (!started_ && type != Msg::Hello) return false;
    switch (type) {
        case Msg::Hello: {
            if (started_ || len < 6 || read_u32_le(p) != mac_proto::kMagic) return false;
            const uint16_t version = read_u16_le(p + 4);
            if (version != mac_proto::kVersion) {
                LOGW(kTag, "the Mac app speaks version %u, not %u", version, mac_proto::kVersion);
                say_bye(ByeReason::Version);
                return true;
            }
            if (cbs_.may_start && !cbs_.may_start()) {
                say_bye(ByeReason::Busy);
                return true;
            }
            started_ = true;
            Bytes w;
            for (int v : {static_cast<int>(mac_proto::kVersion), mode_.width, mode_.height, mode_.fps, mode_.width_mm,
                          mode_.height_mm}) {
                append_u16_le(w, static_cast<uint16_t>(v));
            }
            send(Msg::Welcome, w);
            cbs_.on_started(std::string(reinterpret_cast<const char*>(p + 6), std::min<size_t>(len - 6, 128)));
            return true;
        }
        case Msg::VideoConfig: {
            if (len < 7 || p[0] > 1) return false;
            configured_ = true;
            const VideoCodec codec = p[0] == 1 ? VideoCodec::H265 : VideoCodec::H264;
            cbs_.on_video_config(codec, Bytes(p + 6, p + len), read_u16_le(p + 2), read_u16_le(p + 4));
            return true;
        }
        case Msg::VideoFrame:
            if (len < 5 || !configured_) return false;
            if (flags & mac_proto::kFlagKeyframe) decoding_.clear(); // whatever got lost before is settled
            decoding_.push_back(read_u32_le(p));
            cbs_.on_video_frame(Bytes(p + 4, p + len));
            return true;
        case Msg::AudioStart: {
            if (len < 6) return false;
            const uint32_t rate = read_u32_le(p);
            const uint16_t channels = read_u16_le(p + 4);
            if (rate < 8000 || rate > 96000 || channels < 1 || channels > 2) return false;
            audio_on_ = true;
            cbs_.on_audio_started(static_cast<int>(rate), channels);
            return true;
        }
        case Msg::Audio:
            if (audio_on_ && len > 0) cbs_.on_audio(p, len);
            return true;
        case Msg::AudioStop:
            if (audio_on_) {
                audio_on_ = false;
                cbs_.on_audio_stopped();
            }
            return true;
        case Msg::Ping:
            send(Msg::Pong);
            return true;
        default:
            return true; // from a newer app
    }
}

void MacDisplayServer::send(Msg type, const Bytes& payload) {
    if (!conn_) return;
    Bytes m;
    append_u32_le(m, static_cast<uint32_t>(payload.size()));
    m.push_back(static_cast<uint8_t>(type));
    m.insert(m.end(), 3, 0);
    append_bytes(m, payload);
    const auto conn = conn_; // a failed send ends the connection
    conn->send_now(m.data(), m.size());
}

void MacDisplayServer::say_bye(ByeReason reason) {
    if (!conn_) return;
    send(Msg::Bye, Bytes{static_cast<uint8_t>(reason)});
    drop("said goodbye");
}

void MacDisplayServer::poll(uint64_t now) {
    if (conn_ && now > last_rx_ms_ + kSilenceMs) drop("nothing heard from the Mac");
}

void MacDisplayServer::send_touch(std::vector<MacTouch> touches) {
    stack_.post([this, touches = std::move(touches)] {
        if (!started_) return;
        Bytes p{static_cast<uint8_t>(touches.size())};
        for (const auto& t : touches) {
            p.push_back(t.id);
            p.push_back(t.down ? 1 : 0);
            append_u16_le(p, t.x);
            append_u16_le(p, t.y);
        }
        send(Msg::Touch, p);
    });
}

void MacDisplayServer::frame_shown() {
    stack_.post([this] {
        if (!started_ || decoding_.empty()) return;
        Bytes p;
        append_u32_le(p, decoding_.front());
        decoding_.pop_front();
        send(Msg::FrameShown, p);
    });
}

void MacDisplayServer::request_keyframe() {
    stack_.post([this] {
        if (started_) send(Msg::KeyframeRequest);
    });
}

} // namespace carplay
