// Receives one display session of the Mac app, decodes it in software, reports frame rate and gaps, and
// can save the last picture and send touches back. Over TCP it plays the car on any Linux computer; with
// --cable it tries the USB cable to the Mac, also in the car (while carplayd is not mirroring).
#include "common/log.h"
#include "mac/mac_display.h"
#include "mac/mac_display_server.h"
#include "net/posix_stack.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <string>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
}

using namespace carplay;

namespace {

struct Decoder {
    AVCodecContext* ctx = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    int errors = 0;

    void open(VideoCodec codec, const Bytes& extra) { // same flags as VaapiDecoder
        avcodec_free_context(&ctx);
        const AVCodec* dec = avcodec_find_decoder(codec == VideoCodec::H265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
        ctx = avcodec_alloc_context3(dec);
        ctx->extradata = static_cast<uint8_t*>(av_mallocz(extra.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        std::memcpy(ctx->extradata, extra.data(), extra.size());
        ctx->extradata_size = static_cast<int>(extra.size());
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        ctx->thread_count = 1;
        if (avcodec_open2(ctx, dec, nullptr) < 0) std::fprintf(stderr, "cannot open the decoder\n");
    }

    int decode(const Bytes& nalus) { // returns the number of pictures; the last one stays in `frame`
        if (!ctx || av_new_packet(pkt, static_cast<int>(nalus.size())) < 0) return 0;
        std::memcpy(pkt->data, nalus.data(), nalus.size());
        const int rc = avcodec_send_packet(ctx, pkt);
        av_packet_unref(pkt);
        if (rc < 0) ++errors;
        int n = 0;
        AVFrame* got = av_frame_alloc();
        while (avcodec_receive_frame(ctx, got) == 0) {
            av_frame_unref(frame);
            av_frame_move_ref(frame, got);
            ++n;
        }
        av_frame_free(&got);
        return n;
    }
};

bool save_yuv(const AVFrame* f, const std::string& path) {
    FILE* out = std::fopen(path.c_str(), "wb");
    if (!out) return false;
    for (int plane = 0; plane < 3; ++plane) {
        const int w = plane ? f->width / 2 : f->width, h = plane ? f->height / 2 : f->height;
        for (int y = 0; y < h; ++y) std::fwrite(f->data[plane] + y * f->linesize[plane], 1, static_cast<size_t>(w), out);
    }
    std::fclose(out);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::string ip = "127.0.0.1", out;
    int seconds = 15, port = mac_proto::kPort, slow_ms = 0;
    bool touch = false, cable = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (a == "--bind" && i + 1 < argc) ip = argv[++i];
        else if (a == "--port" && i + 1 < argc) port = std::atoi(argv[++i]);
        else if (a == "--save" && i + 1 < argc) out = argv[++i]; // yuv420p
        else if (a == "--slow" && i + 1 < argc) slow_ms = std::atoi(argv[++i]); // extra time per picture
        else if (a == "--cable") cable = true;
        else if (a == "--touch") touch = true;                   // a tap in the middle of the picture
        else {
            std::fprintf(stderr, "usage: %s [--seconds N] [--cable | --bind IP --port N] [--save FILE.yuv] [--slow MS] [--touch]\n", argv[0]);
            return 2;
        }
    }

    PosixNetStack stack(ip);
    Decoder dec;
    std::function<void()> shown;
    std::atomic<bool> live{false};
    long frames = 0, pictures = 0, video_bytes = 0, audio_bytes = 0, max_gap = 0;
    int audio_peak = 0;
    uint64_t first = 0, last = 0;

    MacDisplay::Callbacks cbs; // all on the link's thread
    cbs.on_started = [&](const std::string& name) {
        std::printf("started: \"%s\"\n", name.c_str());
        live = true;
    };
    cbs.on_ended = [&] {
        std::printf("ended\n");
        live = false;
    };
    cbs.on_video_config = [&](VideoCodec codec, const Bytes& extra, int w, int h) {
        std::printf("video: %s %dx%d, %zu bytes of parameters\n", codec == VideoCodec::H265 ? "H.265" : "H.264", w, h,
                    extra.size());
        dec.open(codec, extra);
    };
    cbs.on_video_frame = [&](const Bytes& nalus) {
        const uint64_t now = now_ms();
        if (!first) first = now;
        else max_gap = std::max(max_gap, static_cast<long>(now - last));
        last = now;
        ++frames;
        video_bytes += static_cast<long>(nalus.size());
        const int n = dec.decode(nalus);
        if (slow_ms > 0) ::usleep(static_cast<useconds_t>(slow_ms) * 1000);
        pictures += n;
        for (int i = 0; i < n; ++i) shown();
    };
    cbs.on_audio_started = [](int rate, int ch) { std::printf("audio: %d Hz, %d channels\n", rate, ch); };
    cbs.on_audio = [&](const uint8_t* pcm, size_t len) {
        audio_bytes += static_cast<long>(len);
        for (size_t i = 0; i + 1 < len; i += 2) {
            audio_peak = std::max(audio_peak, std::abs(static_cast<int>(static_cast<int16_t>(read_u16_le(pcm + i)))));
        }
    };
    cbs.on_audio_stopped = [] { std::printf("audio stopped\n"); };
    cbs.on_unplugged = [] { std::printf("unplugged\n"); };

    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const auto watch = [&](const std::function<void(bool down)>& tap) {
        for (int waited = 0; !live && waited < 1200; ++waited) ::usleep(100000);
        for (int t = 0; t < seconds * 10 && live; ++t) {
            ::usleep(100000);
            if (!touch || t != seconds * 5) continue;
            tap(true);
            ::usleep(50000);
            tap(false);
        }
    };
    if (cable) {
        MacDisplay display(cbs);
        shown = [&] { display.frame_shown(); };
        display.start(MacDisplayMode{});
        std::printf("waiting for a Mac on USB\n");
        watch([&](bool down) {
            HidTouchContact c;
            c.x = 960;
            c.y = 600;
            c.down = down;
            display.send_touch({c}, 1920, 1200);
        });
        display.stop();
    } else {
        MacDisplayServer server(stack, MacDisplayMode{}, cbs);
        shown = [&] { server.frame_shown(); };
        stack.set_tick([&] { server.poll(now_ms()); }, 500);
        stack.start();
        stack.post([&] { if (!server.listen(static_cast<uint16_t>(port))) std::fprintf(stderr, "cannot listen\n"); });
        std::printf("waiting on port %d\n", port);
        watch([&](bool down) { server.send_touch({{0, down, 32768, 32768}}); });
        std::promise<void> done;
        stack.post([&] {
            server.say_bye(mac_proto::ByeReason::Stopped);
            server.close();
            done.set_value();
        });
        done.get_future().wait();
        stack.stop();
    }

    const double secs = last > first ? static_cast<double>(last - first) / 1000.0 : 0;
    std::printf("%ld frames, %ld pictures, %d decoder errors in %.1f s = %.1f fps, %.1f Mbit/s, longest gap %ld ms\n",
                frames, pictures, dec.errors, secs, secs > 0 ? static_cast<double>(frames - 1) / secs : 0,
                secs > 0 ? static_cast<double>(video_bytes) * 8 / secs / 1e6 : 0, max_gap);
    std::printf("audio: %ld bytes, peak %d\n", audio_bytes, audio_peak);
    if (!out.empty() && dec.frame->width > 0 && save_yuv(dec.frame, out)) {
        std::printf("saved %dx%d (format %d) to %s\n", dec.frame->width, dec.frame->height, dec.frame->format, out.c_str());
    }
    return frames > 0 && frames == pictures && dec.errors == 0 ? 0 : 1;
}
