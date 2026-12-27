#include "apple/qt_mirror_protocol.h"
#include "common/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace carplay {

namespace {

constexpr const char* kTag = "qtmirror";

// Packet-level magics (all stored as little-endian uint32, matching quicktime_video_hack)
constexpr uint32_t kMagicPing = 0x70696E67; // "ping"
constexpr uint32_t kMagicSync = 0x73796E63; // "sync"
constexpr uint32_t kMagicRply = 0x72706C79; // "rply"
constexpr uint32_t kMagicAsyn = 0x6173796E; // "asyn"

// SYNC subtypes
constexpr uint32_t kSyncTime = 0x74696D65; // "time"
constexpr uint32_t kSyncCwpa = 0x63777061; // "cwpa"
constexpr uint32_t kSyncAfmt = 0x61666D74; // "afmt"
constexpr uint32_t kSyncCvrp = 0x63767270; // "cvrp"
constexpr uint32_t kSyncClok = 0x636C6F6B; // "clok"
constexpr uint32_t kSyncOg   = 0x676F2120; // "go! "
constexpr uint32_t kSyncSkew = 0x736B6577; // "skew"
constexpr uint32_t kSyncStop = 0x73746F70; // "stop"

// ASYN subtypes
constexpr uint32_t kAsynFeed = 0x66656564; // "feed"
constexpr uint32_t kAsynEat  = 0x65617421; // "eat!"
constexpr uint32_t kAsynTjmp = 0x746A6D70; // "tjmp"
constexpr uint32_t kAsynSrat = 0x73726174; // "srat"
constexpr uint32_t kAsynSprp = 0x73707270; // "sprp"
constexpr uint32_t kAsynTbas = 0x74626173; // "tbas"
constexpr uint32_t kAsynRels = 0x72656C73; // "rels"
constexpr uint32_t kAsynHpd1 = 0x68706431; // "hpd1"
constexpr uint32_t kAsynHpa1 = 0x68706131; // "hpa1"
constexpr uint32_t kAsynNeed = 0x6E656564; // "need"
constexpr uint32_t kAsynHpd0 = 0x68706430; // "hpd0"
constexpr uint32_t kAsynHpa0 = 0x68706130; // "hpa0"

// CoreMedia / Dict magics
constexpr uint32_t kMagicDict = 0x64696374; // "dict"
constexpr uint32_t kMagicKeyv = 0x6B657976; // "keyv"
constexpr uint32_t kMagicStrk = 0x7374726B; // "strk"
constexpr uint32_t kMagicIdxk = 0x6964786B; // "idxk"
constexpr uint32_t kMagicBulv = 0x62756C76; // "bulv"
constexpr uint32_t kMagicDatv = 0x64617476; // "datv"
constexpr uint32_t kMagicStrv = 0x73747276; // "strv"
constexpr uint32_t kMagicNmbv = 0x6E6D6276; // "nmbv"

constexpr uint32_t kMagicSbuf = 0x73627566; // "sbuf"
constexpr uint32_t kMagicOpts = 0x6F707473; // "opts"
constexpr uint32_t kMagicSdat = 0x73646174; // "sdat"
constexpr uint32_t kMagicFdsc = 0x66647363; // "fdsc"
constexpr uint32_t kMagicMdia = 0x6D646961; // "mdia"
constexpr uint32_t kMagicVide = 0x76696465; // "vide"
constexpr uint32_t kMagicSoun = 0x736F756E; // "soun"
constexpr uint32_t kMagicVdim = 0x7664696D; // "vdim"
constexpr uint32_t kMagicCodc = 0x636F6463; // "codc"
constexpr uint32_t kMagicExtn = 0x6578746E; // "extn"
constexpr uint32_t kMagicAsbd = 0x61736264; // "asbd"
constexpr uint32_t kAudioLpcm = 0x6C70636D; // "lpcm"

constexpr uint64_t kEmptyCfType = 1;
constexpr uint64_t kPingHeader = 0x0000000100000000ULL;
constexpr uint32_t kNanoScale = 1000000000U;

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_le64(const uint8_t* p) {
    return static_cast<uint64_t>(read_le32(p)) |
           (static_cast<uint64_t>(read_le32(p + 4)) << 32);
}

double read_le_f64(const uint8_t* p) {
    uint64_t bits = read_le64(p);
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

void append_le32(Bytes& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void append_le64(Bytes& out, uint64_t v) {
    append_le32(out, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    append_le32(out, static_cast<uint32_t>(v >> 32));
}

void append_le_f64(Bytes& out, double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    append_le64(out, bits);
}

uint64_t monotonic_ns() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

// --- CoreMedia Dict serialization helpers ---

Bytes make_box(uint32_t magic, const uint8_t* payload, size_t len) {
    Bytes b;
    b.reserve(8 + len);
    append_le32(b, static_cast<uint32_t>(8 + len));
    append_le32(b, magic);
    b.insert(b.end(), payload, payload + len);
    return b;
}

Bytes make_strk(const char* key) {
    const size_t n = std::strlen(key);
    return make_box(kMagicStrk, reinterpret_cast<const uint8_t*>(key), n);
}

Bytes make_kv(const char* key, const Bytes& val) {
    const Bytes k = make_strk(key);
    Bytes body;
    body.reserve(k.size() + val.size());
    body.insert(body.end(), k.begin(), k.end());
    body.insert(body.end(), val.begin(), val.end());
    return make_box(kMagicKeyv, body.data(), body.size());
}

Bytes make_val_bool(bool v) {
    uint8_t b = v ? 1 : 0;
    return make_box(kMagicBulv, &b, 1);
}

Bytes make_val_u32(uint32_t v) {
    Bytes body;
    body.reserve(5);
    body.push_back(3); // NSNumber type 3 = uint32
    append_le32(body, v);
    return make_box(kMagicNmbv, body.data(), body.size());
}

Bytes make_val_f64(double v) {
    Bytes body;
    body.reserve(9);
    body.push_back(6); // NSNumber type 6 = float64
    append_le_f64(body, v);
    return make_box(kMagicNmbv, body.data(), body.size());
}

Bytes make_val_str(const char* s) {
    const size_t n = std::strlen(s);
    return make_box(kMagicStrv, reinterpret_cast<const uint8_t*>(s), n);
}

Bytes make_val_data(const Bytes& d) {
    return make_box(kMagicDatv, d.data(), d.size());
}

Bytes make_dict(const std::vector<Bytes>& kvs) {
    Bytes body;
    for (const auto& kv : kvs) {
        body.insert(body.end(), kv.begin(), kv.end());
    }
    return make_box(kMagicDict, body.data(), body.size());
}

// --- Framed packet builders (start with 4-byte LE total length) ---

Bytes build_ping_reply() {
    Bytes p;
    p.reserve(16);
    append_le32(p, 16);
    append_le32(p, kMagicPing);
    append_le64(p, kPingHeader);
    return p;
}

Bytes build_clock_ref_reply(uint64_t correlation_id, uint64_t clock_ref) {
    Bytes p;
    p.reserve(28);
    append_le32(p, 28);
    append_le32(p, kMagicRply);
    append_le64(p, correlation_id);
    append_le32(p, 0);
    append_le64(p, clock_ref);
    return p;
}

Bytes build_zero_reply24(uint64_t correlation_id) {
    Bytes p;
    p.reserve(24);
    append_le32(p, 24);
    append_le32(p, kMagicRply);
    append_le64(p, correlation_id);
    append_le64(p, 0);
    return p;
}

Bytes build_afmt_reply(uint64_t correlation_id) {
    const Bytes dict = make_dict({make_kv("Error", make_val_u32(0))});
    Bytes p;
    p.reserve(20 + dict.size());
    append_le32(p, static_cast<uint32_t>(20 + dict.size()));
    append_le32(p, kMagicRply);
    append_le64(p, correlation_id);
    append_le32(p, 0);
    p.insert(p.end(), dict.begin(), dict.end());
    return p;
}

Bytes build_time_reply(uint64_t correlation_id, const QtMirrorProtocol::CMTime& t) {
    Bytes p;
    p.reserve(44);
    append_le32(p, 44);
    append_le32(p, kMagicRply);
    append_le64(p, correlation_id);
    append_le32(p, 0);
    append_le64(p, t.value);
    append_le32(p, t.timescale);
    append_le32(p, t.flags);
    append_le64(p, t.epoch);
    return p;
}

Bytes build_skew_reply(uint64_t correlation_id, double skew) {
    Bytes p;
    p.reserve(28);
    append_le32(p, 28);
    append_le32(p, kMagicRply);
    append_le64(p, correlation_id);
    append_le32(p, 0);
    append_le_f64(p, skew);
    return p;
}

Bytes build_asyn_dict(uint64_t clock_ref, uint32_t subtype, const Bytes& dict) {
    Bytes p;
    p.reserve(20 + dict.size());
    append_le32(p, static_cast<uint32_t>(20 + dict.size()));
    append_le32(p, kMagicAsyn);
    append_le64(p, clock_ref);
    append_le32(p, subtype);
    p.insert(p.end(), dict.begin(), dict.end());
    return p;
}

Bytes build_asyn_empty(uint64_t clock_ref, uint32_t subtype) {
    Bytes p;
    p.reserve(20);
    append_le32(p, 20);
    append_le32(p, kMagicAsyn);
    append_le64(p, clock_ref);
    append_le32(p, subtype);
    return p;
}

Bytes build_hpd1_packet(uint32_t width, uint32_t height) {
    const Bytes display_size = make_dict({
        make_kv("Width", make_val_f64(static_cast<double>(width))),
        make_kv("Height", make_val_f64(static_cast<double>(height))),
    });
    const Bytes dict = make_dict({
        make_kv("Valeria", make_val_bool(true)),
        make_kv("HEVCDecoderSupports444", make_val_bool(true)),
        make_kv("DisplaySize", display_size),
    });
    return build_asyn_dict(kEmptyCfType, kAsynHpd1, dict);
}

Bytes build_default_asbd_56() {
    Bytes b;
    b.reserve(56);
    append_le_f64(b, 48000.0);
    append_le32(b, kAudioLpcm);
    append_le32(b, 12); // kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked
    append_le32(b, 4);  // BytesPerPacket
    append_le32(b, 1);  // FramesPerPacket
    append_le32(b, 4);  // BytesPerFrame
    append_le32(b, 2);  // ChannelsPerFrame
    append_le32(b, 16); // BitsPerChannel
    append_le32(b, 0);  // Reserved
    append_le_f64(b, 48000.0);
    append_le_f64(b, 48000.0);
    return b;
}

Bytes build_hpa1_packet(uint64_t device_audio_clock_ref) {
    const Bytes dict = make_dict({
        make_kv("BufferAheadInterval", make_val_f64(0.07300000000000001)),
        make_kv("deviceUID", make_val_str("Valeria")),
        make_kv("ScreenLatency", make_val_f64(0.04)),
        make_kv("formats", make_val_data(build_default_asbd_56())),
        make_kv("EDIDAC3Support", make_val_u32(0)),
        make_kv("deviceName", make_val_str("Valeria")),
    });
    return build_asyn_dict(device_audio_clock_ref, kAsynHpa1, dict);
}

// Find an entry with numeric key `target_key` inside an IndexKeyDict box (body starts after 8B header).
bool find_index_dict_entry(const uint8_t* body, size_t body_len, uint16_t target_key,
                           uint32_t& out_val_magic, const uint8_t*& out_val_body, size_t& out_val_body_len) {
    size_t pos = 0;
    while (pos + 8 <= body_len) {
        uint32_t kv_len = read_le32(body + pos);
        uint32_t kv_magic = read_le32(body + pos + 4);
        if (kv_len < 8 || pos + kv_len > body_len || kv_magic != kMagicKeyv) return false;
        const uint8_t* kv = body + pos + 8;
        const size_t kv_body_len = kv_len - 8;
        if (kv_body_len >= 10) {
            uint32_t key_len = read_le32(kv);
            uint32_t key_magic = read_le32(kv + 4);
            if (key_len == 10 && key_magic == kMagicIdxk && kv_body_len >= key_len + 8) {
                uint16_t key_idx = read_le16(kv + 8);
                if (key_idx == target_key) {
                    const uint8_t* val = kv + key_len;
                    uint32_t vlen = read_le32(val);
                    uint32_t vmagic = read_le32(val + 4);
                    if (vlen >= 8 && key_len + vlen <= kv_body_len) {
                        out_val_magic = vmagic;
                        out_val_body = val + 8;
                        out_val_body_len = vlen - 8;
                        return true;
                    }
                }
            }
        }
        pos += kv_len;
    }
    return false;
}

bool parse_video_fdsc(const uint8_t* data, size_t len, uint32_t& out_w, uint32_t& out_h, Bytes& out_avcc) {
    if (len < 8) return false;
    uint32_t box_len = read_le32(data);
    uint32_t magic = read_le32(data + 4);
    if (magic != kMagicFdsc || box_len < 8 || box_len > len) return false;

    size_t pos = 8;
    bool is_video = false;
    while (pos + 8 <= box_len) {
        uint32_t sub_len = read_le32(data + pos);
        uint32_t sub_magic = read_le32(data + pos + 4);
        if (sub_len < 8 || pos + sub_len > box_len) break;
        const uint8_t* body = data + pos + 8;
        const size_t blen = sub_len - 8;

        if (sub_magic == kMagicMdia && blen >= 4) {
            is_video = (read_le32(body) == kMagicVide);
        } else if (sub_magic == kMagicVdim && blen >= 8) {
            out_w = read_le32(body);
            out_h = read_le32(body + 4);
        } else if (sub_magic == kMagicExtn) {
            // extn -> index key 49 (dict) -> index key 105 (datv: AVCDecoderConfigurationRecord / avcC)
            uint32_t m49 = 0;
            const uint8_t* b49 = nullptr;
            size_t l49 = 0;
            if (find_index_dict_entry(body, blen, 49, m49, b49, l49) && m49 == kMagicDict) {
                uint32_t m105 = 0;
                const uint8_t* b105 = nullptr;
                size_t l105 = 0;
                if (find_index_dict_entry(b49, l49, 105, m105, b105, l105) &&
                    m105 == kMagicDatv && l105 >= 11) {
                    out_avcc.assign(b105, b105 + l105);
                }
            }
        }
        pos += sub_len;
    }
    return is_video && !out_avcc.empty();
}

bool parse_audio_fdsc(const uint8_t* data, size_t len, QtAudioConfig& out_cfg) {
    if (len < 8) return false;
    uint32_t box_len = read_le32(data);
    uint32_t magic = read_le32(data + 4);
    if (magic != kMagicFdsc || box_len < 8 || box_len > len) return false;

    size_t pos = 8;
    bool is_sound = false;
    bool got_asbd = false;
    while (pos + 8 <= box_len) {
        uint32_t sub_len = read_le32(data + pos);
        uint32_t sub_magic = read_le32(data + pos + 4);
        if (sub_len < 8 || pos + sub_len > box_len) break;
        const uint8_t* body = data + pos + 8;
        const size_t blen = sub_len - 8;

        if (sub_magic == kMagicMdia && blen >= 4) {
            is_sound = (read_le32(body) == kMagicSoun);
        } else if (sub_magic == kMagicAsbd && blen >= 36) {
            double sr = read_le_f64(body);
            uint32_t ch = read_le32(body + 28);
            uint32_t bits = read_le32(body + 32);
            if (sr > 0) out_cfg.sample_rate = static_cast<uint32_t>(std::llround(sr));
            if (ch > 0 && ch <= 8) out_cfg.channels = ch;
            if (bits > 0) out_cfg.bits_per_channel = bits;
            got_asbd = true;
        }
        pos += sub_len;
    }
    return is_sound && got_asbd;
}

} // namespace

void QtSkewMeter::add(double sound_s, double local_s) {
    double delay = local_s - sound_s;
    if (started_ && std::fabs(delay - base_delay_ - last_delay_) > kBreakS) reset();
    if (!started_) {
        started_ = true;
        base_delay_ = delay;
        window_start_ = window_min_at_ = local_s;
        window_min_ = 0;
    }
    delay -= base_delay_;
    last_delay_ = delay;
    if (local_s - window_start_ >= kWindowS) {
        if (!have_first_) {
            have_first_ = true;
            first_min_ = window_min_;
            first_at_ = window_min_at_;
        }
        last_min_ = window_min_;
        last_at_ = window_min_at_;
        window_start_ = window_min_at_ = local_s;
        window_min_ = delay;
    } else if (delay < window_min_) {
        window_min_ = delay;
        window_min_at_ = local_s;
    }
}

double QtSkewMeter::rate() const {
    const double span = last_at_ - first_at_;
    if (!have_first_ || span < kMinSpanS) return 48000.0;
    return 48000.0 * (1.0 + std::clamp((last_min_ - first_min_) / span, -kMaxOff, kMaxOff));
}

QtMirrorProtocol::QtMirrorProtocol(QtMirrorCallbacks cbs, uint32_t display_width, uint32_t display_height)
    : cbs_(std::move(cbs)), display_width_(display_width), display_height_(display_height) {}

void QtMirrorProtocol::reset() {
    video_clock_start_ns_ = 0;
    audio_clock_start_ns_ = 0;
    device_audio_clock_ref_ = 0;
    need_clock_ref_ = 0;
    need_packet_.clear();
    skew_.reset();
    next_audio_value_ = 0;
    last_skew_ = 0;
    video_width_ = 0;
    video_height_ = 0;
    last_avcc_.clear();
    video_frames_ = 0;
    audio_frames_ = 0;
}

QtMirrorProtocol::CMTime QtMirrorProtocol::clock_now(uint64_t start_ns) const {
    const uint64_t now = monotonic_ns();
    CMTime t;
    t.value = (now >= start_ns) ? (now - start_ns) : 0;
    t.timescale = kNanoScale;
    t.flags = 1; // KCMTimeFlagsHasBeenRounded (matches quicktime_video_hack)
    t.epoch = 0;
    return t;
}

std::vector<Bytes> QtMirrorProtocol::build_stop_packets() const {
    std::vector<Bytes> pkts;
    if (device_audio_clock_ref_ != 0) {
        pkts.push_back(build_asyn_empty(device_audio_clock_ref_, kAsynHpa0));
    }
    pkts.push_back(build_asyn_empty(kEmptyCfType, kAsynHpd0));
    return pkts;
}

bool QtMirrorProtocol::on_usb_payload(const uint8_t* data, size_t len) {
    if (!data || len < 4) return false;
    const uint32_t magic = read_le32(data);
    switch (magic) {
        case kMagicPing:
            LOGI(kTag, "PING received, replying");
            if (cbs_.send_usb) cbs_.send_usb(build_ping_reply());
            return true;
        case kMagicSync:
            return handle_sync(data, len);
        case kMagicAsyn:
            return handle_asyn(data, len);
        default:
            LOGW(kTag, "unknown QuickTime USB packet magic=0x%08x len=%zu", magic, len);
            return false;
    }
}

bool QtMirrorProtocol::handle_sync(const uint8_t* data, size_t len) {
    if (len < 24) {
        LOGW(kTag, "truncated SYNC packet len=%zu", len);
        return false;
    }
    const uint64_t clock_ref = read_le64(data + 4);
    const uint32_t subtype = read_le32(data + 12);
    const uint64_t corr_id = read_le64(data + 16);
    const uint8_t* body = data + 24;
    const size_t body_len = len - 24;

    auto send = [&](const Bytes& pkt) {
        if (cbs_.send_usb) cbs_.send_usb(pkt);
    };

    switch (subtype) {
        case kSyncOg:
            LOGD(kTag, "SYNC OG corr=%llx", static_cast<unsigned long long>(corr_id));
            send(build_zero_reply24(corr_id));
            return true;

        case kSyncCwpa: {
            if (body_len < 8) return false;
            device_audio_clock_ref_ = read_le64(body);
            audio_clock_start_ns_ = monotonic_ns();
            const uint64_t local_audio_ref = device_audio_clock_ref_ + 1000;
            LOGI(kTag, "SYNC CWPA dev_audio_ref=%llx -> sending HPD1(%ux%u) + CWPA reply + HPA1",
                 static_cast<unsigned long long>(device_audio_clock_ref_),
                 display_width_, display_height_);
            const Bytes hpd1 = build_hpd1_packet(display_width_, display_height_);
            send(hpd1);
            send(hpd1);
            send(build_clock_ref_reply(corr_id, local_audio_ref));
            send(build_hpa1_packet(device_audio_clock_ref_));
            return true;
        }

        case kSyncCvrp: {
            if (body_len < 8) return false;
            need_clock_ref_ = read_le64(body);
            need_packet_ = build_asyn_empty(need_clock_ref_, kAsynNeed);
            const uint64_t local_video_ref = need_clock_ref_ + 0x1000AFULL;
            LOGI(kTag, "SYNC CVRP dev_video_ref=%llx -> sending NEED + CVRP reply",
                 static_cast<unsigned long long>(need_clock_ref_));
            send(need_packet_);
            send(build_clock_ref_reply(corr_id, local_video_ref));
            return true;
        }

        case kSyncClok: {
            video_clock_start_ns_ = monotonic_ns();
            const uint64_t local_ref = clock_ref + 0x10000ULL;
            LOGD(kTag, "SYNC CLOK ref=%llx -> reply %llx",
                 static_cast<unsigned long long>(clock_ref),
                 static_cast<unsigned long long>(local_ref));
            send(build_clock_ref_reply(corr_id, local_ref));
            return true;
        }

        case kSyncTime: {
            if (video_clock_start_ns_ == 0) video_clock_start_ns_ = monotonic_ns();
            send(build_time_reply(corr_id, clock_now(video_clock_start_ns_)));
            return true;
        }

        case kSyncAfmt: {
            if (body_len >= 36) {
                QtAudioConfig cfg;
                double sr = read_le_f64(body);
                uint32_t ch = read_le32(body + 28);
                uint32_t bits = read_le32(body + 32);
                if (sr > 0) cfg.sample_rate = static_cast<uint32_t>(std::llround(sr));
                if (ch > 0 && ch <= 8) cfg.channels = ch;
                if (bits > 0) cfg.bits_per_channel = bits;
                LOGI(kTag, "SYNC AFMT %uHz %uch %ubit", cfg.sample_rate, cfg.channels, cfg.bits_per_channel);
                if (cbs_.on_audio_config) cbs_.on_audio_config(cfg);
            }
            send(build_afmt_reply(corr_id));
            return true;
        }

        case kSyncSkew: {
            const double skew = skew_.rate();
            if (std::fabs(skew - last_skew_) > 5.0) LOGI(kTag, "sound clock %.1f Hz", skew);
            last_skew_ = skew;
            send(build_skew_reply(corr_id, skew));
            return true;
        }

        case kSyncStop:
            LOGI(kTag, "SYNC STOP received");
            skew_.reset();
            send(build_zero_reply24(corr_id));
            return true;

        default:
            LOGW(kTag, "unknown SYNC subtype=0x%08x len=%zu", subtype, len);
            return false;
    }
}

bool QtMirrorProtocol::parse_video_sbuf(const uint8_t* data, size_t len,
                                        uint32_t& out_w, uint32_t& out_h,
                                        Bytes& out_avcc, bool& out_has_fdsc,
                                        const uint8_t*& out_sdat, size_t& out_sdat_len) {
    out_w = 0;
    out_h = 0;
    out_avcc.clear();
    out_has_fdsc = false;
    out_sdat = nullptr;
    out_sdat_len = 0;

    if (!data || len < 8) return false;
    uint32_t total = read_le32(data);
    uint32_t magic = read_le32(data + 4);
    if (magic != kMagicSbuf || total < 8 || total > len) return false;

    size_t pos = 8;
    while (pos + 8 <= total) {
        uint32_t sub_len = read_le32(data + pos);
        uint32_t sub_magic = read_le32(data + pos + 4);
        if (sub_len < 8 || pos + sub_len > total) break;
        if (sub_magic == kMagicFdsc) {
            if (parse_video_fdsc(data + pos, sub_len, out_w, out_h, out_avcc)) {
                out_has_fdsc = true;
            }
        } else if (sub_magic == kMagicSdat) {
            out_sdat = data + pos + 8;
            out_sdat_len = sub_len - 8;
        }
        pos += sub_len;
    }
    return true;
}

bool QtMirrorProtocol::parse_audio_sbuf(const uint8_t* data, size_t len,
                                        CMTime& out_opts,
                                        QtAudioConfig& out_acfg, bool& out_has_fdsc,
                                        const uint8_t*& out_sdat, size_t& out_sdat_len) {
    out_opts = {};
    out_acfg = {};
    out_has_fdsc = false;
    out_sdat = nullptr;
    out_sdat_len = 0;

    if (!data || len < 8) return false;
    uint32_t total = read_le32(data);
    uint32_t magic = read_le32(data + 4);
    if (magic != kMagicSbuf || total < 8 || total > len) return false;

    size_t pos = 8;
    while (pos + 8 <= total) {
        uint32_t sub_len = read_le32(data + pos);
        uint32_t sub_magic = read_le32(data + pos + 4);
        if (sub_len < 8 || pos + sub_len > total) break;
        if (sub_magic == kMagicOpts && sub_len >= 32) {
            out_opts.value = read_le64(data + pos + 8);
            out_opts.timescale = read_le32(data + pos + 16);
            out_opts.flags = read_le32(data + pos + 20);
            out_opts.epoch = read_le64(data + pos + 24);
        } else if (sub_magic == kMagicFdsc) {
            if (parse_audio_fdsc(data + pos, sub_len, out_acfg)) {
                out_has_fdsc = true;
            }
        } else if (sub_magic == kMagicSdat) {
            out_sdat = data + pos + 8;
            out_sdat_len = sub_len - 8;
        }
        pos += sub_len;
    }
    return true;
}

bool QtMirrorProtocol::handle_asyn(const uint8_t* data, size_t len) {
    if (len < 16) return false;
    const uint32_t subtype = read_le32(data + 12);
    const uint8_t* body = data + 16;
    const size_t body_len = len - 16;

    switch (subtype) {
        case kAsynFeed: {
            uint32_t w = 0, h = 0;
            Bytes avcc;
            bool has_fdsc = false;
            const uint8_t* sdat = nullptr;
            size_t sdat_len = 0;
            if (parse_video_sbuf(body, body_len, w, h, avcc, has_fdsc, sdat, sdat_len)) {
                if (has_fdsc && !avcc.empty()) {
                    if (w > 0 && h > 0) {
                        video_width_ = w;
                        video_height_ = h;
                    }
                    if (avcc != last_avcc_) {
                        last_avcc_ = avcc;
                        LOGI(kTag, "video format %ux%u (avcC=%zuB)", video_width_, video_height_, avcc.size());
                    }
                    if (cbs_.on_video_config) {
                        cbs_.on_video_config(video_width_, video_height_, avcc);
                    }
                }
                if (sdat && sdat_len > 0) {
                    ++video_frames_;
                    if (cbs_.on_video_frame) cbs_.on_video_frame(sdat, sdat_len);
                }
            }
            // Always request next frame via NEED
            if (!need_packet_.empty() && cbs_.send_usb) {
                cbs_.send_usb(need_packet_);
            }
            return true;
        }

        case kAsynEat: {
            CMTime opts{};
            QtAudioConfig acfg{};
            bool has_fdsc = false;
            const uint8_t* sdat = nullptr;
            size_t sdat_len = 0;
            if (parse_audio_sbuf(body, body_len, opts, acfg, has_fdsc, sdat, sdat_len)) {
                if (audio_clock_start_ns_ == 0) audio_clock_start_ns_ = monotonic_ns();
                const CMTime local_t = clock_now(audio_clock_start_ns_);
                if (opts.timescale > 0) {
                    if (audio_frames_ > 0 && opts.value != next_audio_value_) {
                        LOGI(kTag, "sound jumps by %lld samples after packet %llu",
                             static_cast<long long>(opts.value - next_audio_value_),
                             static_cast<unsigned long long>(audio_frames_));
                    }
                    skew_.add(static_cast<double>(opts.value) / opts.timescale,
                              static_cast<double>(local_t.value) / local_t.timescale);
                }
                next_audio_value_ = opts.value + sdat_len / 4;
                if (has_fdsc && cbs_.on_audio_config) {
                    cbs_.on_audio_config(acfg);
                }
                if (sdat && sdat_len > 0) {
                    ++audio_frames_;
                    if (cbs_.on_audio_frame) cbs_.on_audio_frame(sdat, sdat_len);
                }
            }
            return true;
        }

        case kAsynSprp:
        case kAsynTjmp:
        case kAsynSrat:
        case kAsynTbas:
        case kAsynRels:
            return true;

        default:
            LOGD(kTag, "ignoring ASYN subtype=0x%08x len=%zu", subtype, len);
            return true;
    }
}

} // namespace carplay
