#include "airplay/screen_stream.h"
#include "airplay/hap_crypto.h"
#include "common/log.h"

#include <cstring>

namespace carplay {

namespace {
constexpr const char* kTag = "screen";
constexpr size_t kHeaderLen = 128;
constexpr size_t kMaxBody = 8 * 1024 * 1024;
constexpr uint8_t kOpVideoFrame = 0;
constexpr uint8_t kOpVideoConfig = 1;

bool looks_like_avcc(const uint8_t* p, size_t len) {
    if (len < 9) return false;
    if ((p[5] & 0x1f) < 1) return false;
    uint16_t sps_len = read_u16_be(p + 6);
    if (8u + sps_len > len) return false;
    return (p[8] & 0x1f) == 7;
}

std::pair<VideoCodec, Bytes> detect_video_config(const uint8_t* p, size_t len) {
    if (len >= 8) {
        for (size_t i = 4; i + 4 <= len; ++i) {
            if (std::memcmp(p + i, "hvcC", 4) == 0) {
                return {VideoCodec::H265, Bytes(p + i + 4, p + len)};
            }
            if (std::memcmp(p + i, "avcC", 4) == 0) {
                return {VideoCodec::H264, Bytes(p + i + 4, p + len)};
            }
        }
    }
    if (looks_like_avcc(p, len)) {
        return {VideoCodec::H264, Bytes(p, p + len)};
    }
    return {VideoCodec::H265, Bytes(p, p + len)};
}
} // namespace

ScreenStream::ScreenStream(INetStack& stack, Bytes key32)
    : stack_(stack), key_(std::move(key32)) {}

ScreenStream::~ScreenStream() {
    close();
}

uint16_t ScreenStream::open(ConfigCb on_config, FrameCb on_frame, CloseCb on_close) {
    close();
    on_config_ = std::move(on_config);
    on_frame_ = std::move(on_frame);
    on_close_ = std::move(on_close);
    frame_counter_ = 0;
    first_logged_ = false;
    rx_buf_.clear();

    server_ = stack_.listen_tcp(0, [this](std::shared_ptr<ITcpConn> c) {
        LOGI(kTag, "ScreenStream client connected from %s", c->remote_endpoint().str().c_str());
        if (conn_) conn_->close_now();
        conn_ = std::move(c);
        conn_->set_callbacks(
            [this](const uint8_t* data, size_t len) { on_tcp_data(data, len); },
            [this]() {
                LOGI(kTag, "ScreenStream TCP closed");
                conn_.reset();
                if (on_close_) on_close_();
            });
    });
    return server_ ? server_->local_port() : 0;
}

void ScreenStream::close() {
    if (conn_) {
        conn_->set_callbacks(nullptr, nullptr);
        conn_->close_now();
        conn_.reset();
    }
    if (server_) {
        server_->close_now();
        server_.reset();
    }
    rx_buf_.clear();
}

void ScreenStream::on_tcp_data(const uint8_t* data, size_t len) {
    rx_buf_.insert(rx_buf_.end(), data, data + len);
    while (rx_buf_.size() >= kHeaderLen) {
        uint32_t body_size = read_u32_le(rx_buf_.data());
        if (body_size > kMaxBody) {
            LOGE(kTag, "ScreenStream invalid body_size=%u", body_size);
            rx_buf_.clear();
            if (conn_) conn_->close_now();
            return;
        }
        size_t total = kHeaderLen + static_cast<size_t>(body_size);
        if (rx_buf_.size() < total) break;
        process_message(rx_buf_.data(), rx_buf_.data() + kHeaderLen, body_size);
        rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + total);
    }
}

void ScreenStream::process_message(const uint8_t* hdr, const uint8_t* body, size_t body_len) {
    uint8_t op = hdr[4];
    if (op == kOpVideoConfig) {
        auto [codec, extra] = detect_video_config(body, body_len);
        LOGI(kTag, "VideoConfig codec=%s raw=%zu extra=%zu",
             codec == VideoCodec::H265 ? "H265" : "H264", body_len, extra.size());
        if (on_config_) on_config_(codec, extra);
    } else if (op == kOpVideoFrame) {
        if (body_len < 16) return;
        Bytes nonce = hap_nonce_u64(frame_counter_++);
        auto plain = chacha_open(key_, nonce, body, body_len, hdr, kHeaderLen);
        if (!plain) {
            LOGW(kTag, "ScreenStream decrypt failed frame=%llu len=%zu",
                 static_cast<unsigned long long>(frame_counter_ - 1), body_len);
            return;
        }
        if (!first_logged_) {
            first_logged_ = true;
            LOGI(kTag, "First video frame decrypted! plain=%zu head=%s",
                 plain->size(), hex_encode(plain->data(), plain->size(), 16).c_str());
        }
        if (on_frame_) on_frame_(*plain);
    }
}

} // namespace carplay
