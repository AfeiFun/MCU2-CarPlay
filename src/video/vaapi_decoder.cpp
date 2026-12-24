#include "video/vaapi_decoder.h"
#include "common/log.h"

#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <va/va.h>
}

namespace carplay {

DecodedVideoFrame::~DecodedVideoFrame() {
    if (va_frame) {
        av_frame_free(&va_frame);
        va_frame = nullptr;
    }
}

namespace {
constexpr const char* kTag = "vaapi";

enum AVPixelFormat choose_vaapi_format(AVCodecContext*, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_VAAPI) return *p;
    }
    return pix_fmts[0];
}
} // namespace

VaapiDecoder::VaapiDecoder() = default;

VaapiDecoder::~VaapiDecoder() {
    stop();
}

void VaapiDecoder::set_callbacks(FrameReadyCb on_frame, NeedKeyframeCb on_need_keyframe) {
    on_frame_ = std::move(on_frame);
    on_need_keyframe_ = std::move(on_need_keyframe);
}

void VaapiDecoder::start() {
    if (worker_.joinable()) return;
    stop_.store(false);
    worker_ = std::thread(&VaapiDecoder::decode_loop, this);
}

void VaapiDecoder::stop() {
    stop_.store(true);
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    close_codec();
    if (hw_dev_) {
        av_buffer_unref(&hw_dev_);
        hw_dev_ = nullptr;
    }
}

void VaapiDecoder::push_config(VideoCodec codec, const Bytes& extradata) {
    std::lock_guard<std::mutex> lk(mu_);
    WorkItem w;
    w.is_config = true;
    w.codec = codec;
    w.data = extradata;
    queue_.push_back(std::move(w));
    cv_.notify_one();
}

void VaapiDecoder::push_packet(const Bytes& length_prefixed_nalus) {
    std::lock_guard<std::mutex> lk(mu_);
    // Never drop an individual P-frame from the middle of a GOP (breaks ref POCs!).
    // Only flush entire queue if severely backed up (>60 frames = 1 full second).
    if (queue_.size() > 60) {
        LOGW(kTag, "decode queue backlog (%zu), flushing and requesting keyframe", queue_.size());
        queue_.clear();
        if (on_need_keyframe_) on_need_keyframe_();
    }
    WorkItem w;
    w.data = length_prefixed_nalus;
    queue_.push_back(std::move(w));
    cv_.notify_one();
}

void VaapiDecoder::reset() {
    std::lock_guard<std::mutex> lk(mu_);
    queue_.clear();
    WorkItem w;
    w.is_reset = true;
    queue_.push_back(std::move(w));
    cv_.notify_one();
}

void VaapiDecoder::close_codec() {
    if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
    if (hw_frame_) { av_frame_free(&hw_frame_); hw_frame_ = nullptr; }
    if (sw_frame_) { av_frame_free(&sw_frame_); sw_frame_ = nullptr; }
    if (ctx_) { avcodec_free_context(&ctx_); ctx_ = nullptr; }
    vaapi_active_ = false;
    last_extradata_.clear();
    decoded_count_ = 0;
    consecutive_errors_ = 0;
}

bool VaapiDecoder::open_codec(VideoCodec codec, const Bytes& extradata) {
    // iPhone re-sends identical VideoConfig before every IDR keyframe: DO NOT reopen decoder!
    if (ctx_ && codec == last_codec_ && extradata == last_extradata_) {
        LOGD(kTag, "ignoring duplicate VideoConfig (%zuB)", extradata.size());
        return true;
    }
    close_codec();

    if (!hw_dev_) {
        int rc = av_hwdevice_ctx_create(&hw_dev_, AV_HWDEVICE_TYPE_VAAPI,
                                        "/dev/dri/renderD128", nullptr, 0);
        if (rc < 0) {
            LOGW(kTag, "VA-API /dev/dri/renderD128 unavailable (%d), using software decode", rc);
            hw_dev_ = nullptr;
        } else {
            LOGI(kTag, "VA-API hardware device opened (/dev/dri/renderD128)");
        }
    }

    const AVCodecID cid = (codec == VideoCodec::H265) ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    const AVCodec* dec = avcodec_find_decoder(cid);
    if (!dec) {
        LOGE(kTag, "libavcodec decoder not found for codec=%d", static_cast<int>(codec));
        return false;
    }

    ctx_ = avcodec_alloc_context3(dec);
    if (!ctx_) return false;

    if (!extradata.empty()) {
        ctx_->extradata = static_cast<uint8_t*>(
            av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!ctx_->extradata) { close_codec(); return false; }
        std::memcpy(ctx_->extradata, extradata.data(), extradata.size());
        ctx_->extradata_size = static_cast<int>(extradata.size());
    }

    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
    if (hw_dev_) {
        ctx_->hw_device_ctx = av_buffer_ref(hw_dev_);
        ctx_->get_format = choose_vaapi_format;
        ctx_->thread_count = 1; // VA-API single-threaded low-latency
        vaapi_active_ = true;
    } else {
        ctx_->thread_count = 2;
        vaapi_active_ = false;
    }

    int rc = avcodec_open2(ctx_, dec, nullptr);
    if (rc < 0) {
        LOGE(kTag, "avcodec_open2 failed rc=%d", rc);
        close_codec();
        return false;
    }

    hw_frame_ = av_frame_alloc();
    sw_frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    last_codec_ = codec;
    last_extradata_ = extradata;
    LOGI(kTag, "Decoder opened: %s (%s, extradata=%zuB)",
         codec == VideoCodec::H265 ? "HEVC" : "H264",
         vaapi_active_ ? "VA-API HW" : "SW",
         extradata.size());
    return true;
}

void VaapiDecoder::decode_packet(const Bytes& data) {
    if (!ctx_ || data.empty()) return;

    if (av_new_packet(pkt_, static_cast<int>(data.size())) < 0) return;
    std::memcpy(pkt_->data, data.data(), data.size());

    int rc = avcodec_send_packet(ctx_, pkt_);
    av_packet_unref(pkt_);
    if (rc < 0) {
        uint64_t t = now_ms();
        if (++consecutive_errors_ >= 5 && on_need_keyframe_ && (t - last_kf_req_ms_ >= 1500)) {
            last_kf_req_ms_ = t;
            LOGW(kTag, "decode errors (%d), requesting keyframe", rc);
            on_need_keyframe_();
        }
        return;
    }

    while (true) {
        rc = avcodec_receive_frame(ctx_, hw_frame_);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
        if (rc < 0) {
            uint64_t t = now_ms();
            if (++consecutive_errors_ >= 5 && on_need_keyframe_ && (t - last_kf_req_ms_ >= 1500)) {
                last_kf_req_ms_ = t;
                on_need_keyframe_();
            }
            break;
        }
        consecutive_errors_ = 0;

        const int w = hw_frame_->width;
        const int h = hw_frame_->height;
        if (w <= 0 || h <= 0) {
            av_frame_unref(hw_frame_);
            continue;
        }

        auto out = std::make_shared<DecodedVideoFrame>();
        out->width = w;
        out->height = h;

        if (hw_frame_->format == AV_PIX_FMT_VAAPI && hw_dev_) {
            // Zero-copy VA-API path: sync surface and hand AVFrame ref straight to EGL DMA-BUF import!
            auto* hwctx = reinterpret_cast<AVHWDeviceContext*>(hw_dev_->data);
            auto* vactx = reinterpret_cast<AVVAAPIDeviceContext*>(hwctx->hwctx);
            VASurfaceID surf = static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(hw_frame_->data[3]));
            vaSyncSurface(vactx->display, surf);

            out->is_vaapi = true;
            out->va_display = vactx->display;
            out->va_frame = av_frame_alloc();
            if (!out->va_frame || av_frame_ref(out->va_frame, hw_frame_) < 0) {
                av_frame_unref(hw_frame_);
                continue;
            }
        } else {
            AVFrame* src = hw_frame_;
            if (src->format == AV_PIX_FMT_NV12) {
                out->y_plane.resize(static_cast<size_t>(w) * h);
                out->uv_plane.resize(static_cast<size_t>(w) * (h / 2));
                for (int r = 0; r < h; ++r) {
                    std::memcpy(out->y_plane.data() + static_cast<size_t>(r) * w,
                                src->data[0] + static_cast<size_t>(r) * src->linesize[0], w);
                }
                for (int r = 0; r < h / 2; ++r) {
                    std::memcpy(out->uv_plane.data() + static_cast<size_t>(r) * w,
                                src->data[1] + static_cast<size_t>(r) * src->linesize[1], w);
                }
            } else if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) {
                out->y_plane.resize(static_cast<size_t>(w) * h);
                out->uv_plane.resize(static_cast<size_t>(w) * (h / 2));
                for (int r = 0; r < h; ++r) {
                    std::memcpy(out->y_plane.data() + static_cast<size_t>(r) * w,
                                src->data[0] + static_cast<size_t>(r) * src->linesize[0], w);
                }
                int cw = w / 2;
                int ch = h / 2;
                for (int r = 0; r < ch; ++r) {
                    const uint8_t* urow = src->data[1] + static_cast<size_t>(r) * src->linesize[1];
                    const uint8_t* vrow = src->data[2] + static_cast<size_t>(r) * src->linesize[2];
                    uint8_t* dst = out->uv_plane.data() + static_cast<size_t>(r) * w;
                    for (int c = 0; c < cw; ++c) {
                        dst[c * 2] = urow[c];
                        dst[c * 2 + 1] = vrow[c];
                    }
                }
            } else {
                av_frame_unref(hw_frame_);
                continue;
            }
        }

        if (++decoded_count_ == 1) {
            LOGI(kTag, "First video frame decoded: %dx%d (%s)",
                 w, h, out->is_vaapi ? "VA-API zero-copy DMA-BUF" : "SW");
        }
        av_frame_unref(hw_frame_);
        if (on_frame_) on_frame_(std::move(out));
    }
}

void VaapiDecoder::decode_loop() {
    while (!stop_.load()) {
        WorkItem item;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return stop_.load() || !queue_.empty(); });
            if (stop_.load()) break;
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        if (item.is_reset) {
            close_codec();
        } else if (item.is_config) {
            open_codec(item.codec, item.data);
        } else {
            decode_packet(item.data);
        }
    }
}

} // namespace carplay
