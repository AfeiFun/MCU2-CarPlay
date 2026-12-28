// The car as a Mac's display, without either: USB descriptors, touch mapping, and the protocol over loopback
// with this program playing the Mac app.
#include "common/log.h"
#include "mac/mac_display.h"
#include "mac/mac_display_server.h"
#include "net/posix_stack.h"

extern "C" {
#include "usb/ncm_codec.h"
}

#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace carplay;
using mac_proto::Msg;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

namespace {

bool eventually(const std::function<bool()>& ok, int ms = 3000) {
    for (const uint64_t end = now_ms() + static_cast<uint64_t>(ms); now_ms() < end; ::usleep(2000)) if (ok()) return true;
    return ok();
}

void add(Bytes& b, std::initializer_list<uint8_t> v) { b.insert(b.end(), v); }

void add_ncm(Bytes& d, uint8_t ctrl, uint8_t in, uint8_t out, uint8_t mac_str) {
    const uint8_t data = static_cast<uint8_t>(ctrl + 1);
    add(d, {9, 4, ctrl, 0, 0, 0x02, 0x0d, 0, 0});   // control interface, no endpoint at all
    add(d, {5, 0x24, 0x00, 0x10, 0x01});            // header
    add(d, {5, 0x24, 0x06, ctrl, data});            // union
    add(d, {13, 0x24, 0x0f, mac_str, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0}); // Ethernet
    add(d, {6, 0x24, 0x1a, 0x00, 0x01, 0});         // NCM
    add(d, {9, 4, data, 0, 0, 0x0a, 0, 1, 0});
    add(d, {9, 4, data, 1, 2, 0x0a, 0, 1, 0});
    add(d, {7, 5, in, 2, 0, 2, 0});
    add(d, {7, 5, out, 2, 0, 2, 0});
}

void test_descriptors() {
    Bytes d;
    add(d, {18, 1, 0x10, 2, 0, 0, 0, 64, 0xac, 0x05, 0x05, 0x19, 6, 0x14, 1, 2, 3, 1}); // 05ac:1905 "Mac"
    add(d, {9, 2, 0, 0, 4, 1, 0, 0xc0, 0});
    add_ncm(d, 0, 0x81, 0x01, 5);
    add_ncm(d, 2, 0x82, 0x02, 6);
    ncm_function_t f{};
    uint8_t config = 0;
    CHECK(parse_mac_descriptors(d.data(), d.size(), &f, &config) == 0);
    CHECK(config == 1 && f.control_if == 0 && f.data_if == 1); // the public interface, not the private one
    CHECK(f.in_ep == 0x81 && f.out_ep == 0x01 && f.status_ep == 0 && f.mac_str_idx == 5);
    // Neither is it taken for an iPhone, nor does a cut-off blob do harm.
    carplay_usb_layout_t phone;
    CHECK(parse_carplay_descriptors(d.data(), d.size(), &phone) != 0);
    for (size_t n = 0; n < 60; ++n) CHECK(parse_mac_descriptors(d.data(), n, &f, &config) != 0);
}

void test_touch_mapping() {
    const auto at = [](int x, int y, int vw, int vh, int pw, int ph) {
        HidTouchContact c;
        c.x = static_cast<uint16_t>(x);
        c.y = static_cast<uint16_t>(y);
        c.down = true;
        return MacDisplay::map_touch(c, vw, vh, pw, ph);
    };
    MacTouch t = at(960, 600, 1920, 1200, 1920, 1200);
    CHECK(t.down && t.x == 32768 && t.y == 32768);
    t = at(1920, 0, 1920, 1200, 1920, 1200);
    CHECK(t.x == 65535 && t.y == 0);
    // A 16:9 picture in the 16:10 window has 60 px bars above and below.
    t = at(0, 60, 1920, 1200, 1920, 1080);
    CHECK(t.x == 0 && t.y == 0);
    t = at(0, 30, 1920, 1200, 1920, 1080);
    CHECK(t.y == 0);
    t = at(960, 1140, 1920, 1200, 1920, 1080);
    CHECK(t.y == 65535);
    CHECK(at(5, 5, 1920, 1200, 0, 0).x == 0);
}

struct FakeMac {
    int fd = -1;
    Bytes rx;

    explicit FakeMac(uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
    }
    ~FakeMac() { if (fd >= 0) ::close(fd); }

    static Bytes message(Msg type, const Bytes& payload, uint8_t flags = 0) {
        Bytes m;
        append_u32_le(m, static_cast<uint32_t>(payload.size()));
        add(m, {static_cast<uint8_t>(type), flags, 0, 0});
        append_bytes(m, payload);
        return m;
    }
    void send(Msg type, const Bytes& payload = {}, uint8_t flags = 0) {
        const Bytes m = message(type, payload, flags);
        CHECK(::send(fd, m.data(), m.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(m.size()));
    }
    static Bytes hello(uint16_t version = mac_proto::kVersion) {
        Bytes p;
        append_u32_le(p, mac_proto::kMagic);
        append_u16_le(p, version);
        append_str(p, "Test Mac");
        return p;
    }
    // The next message; false = the car closed the connection.
    bool next(Msg& type, Bytes& payload) {
        for (;;) {
            if (rx.size() >= 8 && rx.size() >= 8 + read_u32_le(rx.data())) {
                const size_t n = read_u32_le(rx.data());
                type = static_cast<Msg>(rx[4]);
                payload.assign(rx.begin() + 8, rx.begin() + 8 + static_cast<std::ptrdiff_t>(n));
                rx.erase(rx.begin(), rx.begin() + 8 + static_cast<std::ptrdiff_t>(n));
                return true;
            }
            struct pollfd p { fd, POLLIN, 0 };
            CHECK(::poll(&p, 1, 3000) == 1);
            uint8_t buf[4096];
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return false;
            append_bytes(rx, buf, static_cast<size_t>(n));
        }
    }
    Bytes expect(Msg want) {
        Msg type{};
        Bytes p;
        CHECK(next(type, p));
        CHECK(type == want);
        return p;
    }
    bool closed() {
        Msg t{};
        Bytes p;
        return !next(t, p);
    }
};

struct Car {
    PosixNetStack stack{"127.0.0.1"};
    std::atomic<int> started{0}, ended{0}, frames{0}, audio_starts{0}, audio_stops{0};
    std::atomic<size_t> audio_bytes{0}, big_frame{0};
    std::atomic<bool> allow{true};
    std::atomic<int> width{0};
    std::unique_ptr<MacDisplayServer> server;
    uint16_t port = 0;

    Car() {
        MacDisplayCallbacks c;
        c.may_start = [this] { return allow.load(); };
        c.on_started = [this](const std::string& name) { CHECK(name == "Test Mac"); ++started; };
        c.on_ended = [this] { ++ended; };
        c.on_video_config = [this](VideoCodec codec, const Bytes& extra, int w, int h) {
            CHECK(codec == VideoCodec::H264 && extra == Bytes({1, 2, 3}) && h == 1200);
            width = w;
        };
        c.on_video_frame = [this](const Bytes& n) {
            if (n.size() > 1000) big_frame = n.size();
            ++frames;
        };
        c.on_audio_started = [this](int rate, int ch) { CHECK(rate == 48000 && ch == 2); ++audio_starts; };
        c.on_audio = [this](const uint8_t*, size_t n) { audio_bytes += n; };
        c.on_audio_stopped = [this] { ++audio_stops; };
        server = std::make_unique<MacDisplayServer>(stack, MacDisplayMode{}, std::move(c));
        stack.start();
        run([this] {
            CHECK(server->listen(0));
            port = server->port();
        });
    }
    ~Car() {
        run([this] { server->close(); });
        stack.stop();
    }
    void run(const std::function<void()>& fn) {
        std::promise<void> done;
        stack.post([&] { fn(); done.set_value(); });
        done.get_future().wait();
    }
};

Bytes config_payload() {
    Bytes p{0, 0};
    append_u16_le(p, 1920);
    append_u16_le(p, 1200);
    add(p, {1, 2, 3});
    return p;
}

Bytes frame_payload(uint32_t seq, size_t size = 32) {
    Bytes p;
    append_u32_le(p, seq);
    p.insert(p.end(), size, 0xAB);
    return p;
}

void test_session() {
    Car car;
    {
        FakeMac mac(car.port);
        mac.send(Msg::Hello, FakeMac::hello());
        const Bytes w = mac.expect(Msg::Welcome);
        CHECK(w.size() == 12 && read_u16_le(w.data()) == mac_proto::kVersion && read_u16_le(w.data() + 2) == 1920 &&
              read_u16_le(w.data() + 4) == 1200 && read_u16_le(w.data() + 6) == 60);
        mac.send(Msg::VideoConfig, config_payload());
        mac.send(Msg::VideoFrame, frame_payload(7), mac_proto::kFlagKeyframe);
        mac.send(Msg::VideoFrame, frame_payload(8, 300000)); // many reads
        CHECK(eventually([&] { return car.frames == 2; }));
        CHECK(car.width == 1920 && car.big_frame == 300000u);

        // Pictures are reported in order, and never more of them than came in.
        for (int i = 0; i < 3; ++i) car.server->frame_shown();
        CHECK(read_u32_le(mac.expect(Msg::FrameShown).data()) == 7);
        CHECK(read_u32_le(mac.expect(Msg::FrameShown).data()) == 8);
        car.server->request_keyframe();
        mac.expect(Msg::KeyframeRequest);
        // A keyframe settles what the decoder never answered for.
        mac.send(Msg::VideoFrame, frame_payload(9));
        mac.send(Msg::VideoFrame, frame_payload(10), mac_proto::kFlagKeyframe);
        CHECK(eventually([&] { return car.frames == 4; }));
        car.server->frame_shown();
        CHECK(read_u32_le(mac.expect(Msg::FrameShown).data()) == 10);

        car.server->send_touch({{0, true, 100, 200}, {1, false, 65535, 0}});
        const Bytes t = mac.expect(Msg::Touch);
        CHECK(t.size() == 13 && t[0] == 2 && t[1] == 0 && t[2] == 1 && read_u16_le(&t[3]) == 100 &&
              read_u16_le(&t[5]) == 200 && t[7] == 1 && t[8] == 0 && read_u16_le(&t[9]) == 65535);

        Bytes a;
        append_u32_le(a, 48000);
        append_u16_le(a, 2);
        mac.send(Msg::Audio, Bytes(64)); // before its start: ignored
        mac.send(Msg::AudioStart, a);
        mac.send(Msg::Audio, Bytes(1920));
        mac.send(Msg::Ping);
        mac.expect(Msg::Pong);
        CHECK(car.audio_starts == 1 && car.audio_bytes == 1920u && car.audio_stops == 0);
        mac.send(static_cast<Msg>(0x55), Bytes(10)); // from a newer app
        mac.send(Msg::Ping);
        mac.expect(Msg::Pong);
    }
    // The Mac went away: sound and session both end, once.
    CHECK(eventually([&] { return car.ended == 1; }));
    CHECK(car.started == 1 && car.audio_stops == 1);
}

void test_refusals() {
    Car car;
    {
        FakeMac mac(car.port); // not our app
        const char junk[] = "GET / HTTP/1.1\r\nHost: car\r\n\r\n";
        CHECK(::send(mac.fd, junk, sizeof(junk), MSG_NOSIGNAL) > 0);
        CHECK(mac.closed());
    }
    {
        FakeMac mac(car.port); // pictures without a greeting
        mac.send(Msg::VideoFrame, frame_payload(1));
        CHECK(mac.closed());
    }
    {
        FakeMac mac(car.port);
        mac.send(Msg::Hello, FakeMac::hello(99));
        CHECK(mac.expect(Msg::Bye) == Bytes{static_cast<uint8_t>(mac_proto::ByeReason::Version)});
        CHECK(mac.closed());
    }
    car.allow = false;
    {
        FakeMac mac(car.port);
        mac.send(Msg::Hello, FakeMac::hello());
        CHECK(mac.expect(Msg::Bye) == Bytes{static_cast<uint8_t>(mac_proto::ByeReason::Busy)});
        CHECK(mac.closed());
    }
    CHECK(car.started == 0 && car.ended == 0);
    car.allow = true;
    {
        FakeMac mac(car.port);
        mac.send(Msg::Hello, FakeMac::hello());
        mac.expect(Msg::Welcome);
        mac.send(Msg::VideoFrame, frame_payload(1)); // before the decoder's parameters
        CHECK(mac.closed());
        CHECK(eventually([&] { return car.ended == 1; }));
    }
    {
        FakeMac old(car.port);
        old.send(Msg::Hello, FakeMac::hello());
        old.expect(Msg::Welcome);
        FakeMac again(car.port); // came back before the car noticed that the old link is dead
        again.send(Msg::Hello, FakeMac::hello());
        again.expect(Msg::Welcome);
        CHECK(old.closed());
        car.run([&] { car.server->poll(now_ms() + 4000); });
        CHECK(car.server->active());
        car.run([&] { car.server->poll(now_ms() + 6000); }); // silent for too long
        CHECK(again.closed());
        CHECK(car.started == 3 && car.ended == 3);
    }
    {
        FakeMac mac(car.port);
        mac.send(Msg::Hello, FakeMac::hello());
        mac.expect(Msg::Welcome);
        car.run([&] { car.server->say_bye(mac_proto::ByeReason::Stopped); });
        CHECK(mac.expect(Msg::Bye) == Bytes{static_cast<uint8_t>(mac_proto::ByeReason::Stopped)});
        CHECK(mac.closed());
    }
}

// The whole thing as carplayd uses it: starts, serves, stops with a goodbye, and starts again.
void test_facade() {
    std::atomic<int> started{0}, ended{0}, frames{0};
    MacDisplay::Callbacks c;
    c.on_started = [&](const std::string&) { ++started; };
    c.on_ended = [&] { ++ended; };
    c.on_video_config = [](VideoCodec, const Bytes&, int, int) {};
    c.on_video_frame = [&](const Bytes&) { ++frames; };
    c.on_audio_started = [](int, int) {};
    c.on_audio = [](const uint8_t*, size_t) {};
    c.on_audio_stopped = [] {};
    c.on_unplugged = [] {};
    MacDisplay display(std::move(c));
    for (int round = 1; round <= 2; ++round) {
        CHECK(!display.active());
        display.frame_shown(); // nobody there: nothing happens
        display.start(MacDisplayMode{});
        ::usleep(100000);
        FakeMac mac(mac_proto::kPort);
        mac.send(Msg::Hello, FakeMac::hello());
        mac.expect(Msg::Welcome);
        mac.send(Msg::VideoConfig, config_payload());
        mac.send(Msg::VideoFrame, frame_payload(1), mac_proto::kFlagKeyframe);
        CHECK(eventually([&] { return frames == round; }));
        CHECK(display.active() && started == round);
        HidTouchContact finger;
        finger.x = 960;
        finger.y = 600;
        finger.down = true;
        display.send_touch({finger}, 1920, 1200);
        CHECK(read_u16_le(&mac.expect(Msg::Touch)[3]) == 32768);
        display.frame_shown();
        mac.expect(Msg::FrameShown);
        display.stop();
        mac.expect(Msg::Bye);
        CHECK(mac.closed());
        CHECK(ended == round && !display.active());
    }
}

} // namespace

int main() {
    set_log_level(LogLevel::Error);
    test_descriptors();
    test_touch_mapping();
    test_session();
    test_refusals();
    test_facade();
    std::printf("test_mac_display: all passed\n");
    return 0;
}
