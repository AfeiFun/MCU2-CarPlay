#include "common/log.h"
#include "usb/qt_mirror_client.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

namespace {
std::atomic<bool> g_stop{false};
void on_sig(int) { g_stop.store(true); }
} // namespace

int main(int argc, char** argv) {
    using namespace carplay;

    int seconds = 10;
    std::string pairings = "/home/thirdparty/carplay/state/pairings";
    std::string dump_path, pcm_path;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--seconds" && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
        } else if (arg == "--pairings" && i + 1 < argc) {
            pairings = argv[++i];
        } else if (arg == "--dump" && i + 1 < argc) {
            dump_path = argv[++i]; // avcC, then length-prefixed access units
        } else if (arg == "--pcm" && i + 1 < argc) {
            pcm_path = argv[++i]; // raw sound as the phone sends it
        } else if (arg == "--debug") {
            set_log_level(LogLevel::Debug);
        } else if (arg == "--help" || arg == "-h") {
            std::printf("Usage: %s [--seconds N] [--pairings DIR] [--dump FILE] [--pcm FILE] [--debug]\n", argv[0]);
            return 0;
        }
    }

    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);

    std::atomic<uint64_t> vframes{0}, vbytes{0}, aframes{0}, abytes{0};
    std::atomic<uint32_t> width{0}, height{0}, srate{0};

    QtMirrorClient client;
    client.set_pairings_dir(pairings);
    std::unique_ptr<std::FILE, int (*)(std::FILE*)> dump(
        dump_path.empty() ? nullptr : std::fopen(dump_path.c_str(), "wb"), &std::fclose);
    std::unique_ptr<std::FILE, int (*)(std::FILE*)> pcm(
        pcm_path.empty() ? nullptr : std::fopen(pcm_path.c_str(), "wb"), &std::fclose);
    QtMirrorClientCallbacks cbs;
    cbs.on_state = [](const std::string& st) {
        std::printf("[qt-probe] state -> %s\n", st.c_str());
        std::fflush(stdout);
    };
    cbs.on_video_config = [&](uint32_t w, uint32_t h, const Bytes& avcc) {
        width.store(w);
        height.store(h);
        std::printf("[qt-probe] VIDEO CONFIG %ux%u (avcC=%zu bytes)\n", w, h, avcc.size());
        if (dump) {
            const uint32_t n = static_cast<uint32_t>(avcc.size());
            std::fwrite("CONF", 1, 4, dump.get());
            std::fwrite(&n, 4, 1, dump.get());
            std::fwrite(avcc.data(), 1, avcc.size(), dump.get());
        }
        std::fflush(stdout);
    };
    cbs.on_video_frame = [&](const uint8_t* data, size_t len) {
        if (dump) {
            const uint32_t n = static_cast<uint32_t>(len);
            std::fwrite("FRAM", 1, 4, dump.get());
            std::fwrite(&n, 4, 1, dump.get());
            std::fwrite(data, 1, len, dump.get());
        }
        vframes.fetch_add(1);
        vbytes.fetch_add(len);
    };
    cbs.on_audio_config = [&](const QtAudioConfig& cfg) {
        srate.store(cfg.sample_rate);
        std::printf("[qt-probe] AUDIO CONFIG %uHz %uch %ubit\n",
                    cfg.sample_rate, cfg.channels, cfg.bits_per_channel);
        std::fflush(stdout);
    };
    cbs.on_audio_frame = [&](const uint8_t* data, size_t len) {
        if (pcm) std::fwrite(data, 1, len, pcm.get());
        aframes.fetch_add(1);
        abytes.fetch_add(len);
    };

    client.set_callbacks(std::move(cbs));
    std::printf("[qt-probe] Starting Apple USB QuickTime Valeria probe for %ds...\n", seconds);
    std::fflush(stdout);
    client.start(1920, 1200);

    uint64_t prev_vf = 0, prev_vb = 0, prev_af = 0;
    for (int t = 0; !g_stop.load() && (seconds <= 0 || t < seconds); ++t) {
        ::sleep(1);
        uint64_t vf = vframes.load();
        uint64_t vb = vbytes.load();
        uint64_t af = aframes.load();
        double mbps = static_cast<double>(vb - prev_vb) * 8.0 / 1000000.0;
        std::printf("[qt-probe] %2ds | %ux%u | fps=%llu | %.2f Mbps | audio=%llu pkt/s (%u Hz)\n",
                    t + 1, width.load(), height.load(),
                    static_cast<unsigned long long>(vf - prev_vf), mbps,
                    static_cast<unsigned long long>(af - prev_af), srate.load());
        std::fflush(stdout);
        prev_vf = vf;
        prev_vb = vb;
        prev_af = af;
    }

    std::printf("[qt-probe] Stopping and restoring iPhone USB configuration...\n");
    std::fflush(stdout);
    client.stop();
    std::printf("[qt-probe] Done. Total video=%llu frames (%llu KB), audio=%llu frames (%llu KB)\n",
                static_cast<unsigned long long>(vframes.load()),
                static_cast<unsigned long long>(vbytes.load() / 1024),
                static_cast<unsigned long long>(aframes.load()),
                static_cast<unsigned long long>(abytes.load() / 1024));
    return vframes.load() > 0 ? 0 : 1;
}
