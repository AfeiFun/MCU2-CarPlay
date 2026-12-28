#include "mac/mac_usb_link.h"
#include "common/log.h"
#include "usb/usbfs_util.h"

extern "C" {
#include "usb/ncm_codec.h"
}

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <memory>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

namespace carplay {

namespace {

constexpr const char* kTag = "mac-usb";
constexpr int kInUrbs = 4;
constexpr int kOutUrbs = 16;
constexpr size_t kOutBufSize = 2048;
constexpr size_t kMaxQueuedFrames = 128;

struct Urb {
    bool in = false;
    bool active = false;
    std::vector<uint8_t> buf;
    struct usbdevfs_urb urb {};
};

bool find_mac(std::string& out_dev) {
    DIR* dir = ::opendir("/sys/bus/usb/devices");
    if (!dir) return false;
    bool found = false;
    while (struct dirent* de = ::readdir(dir)) {
        const char* name = de->d_name;
        if (name[0] == '.' || std::strchr(name, ':') != nullptr) continue;
        const std::string base = std::string("/sys/bus/usb/devices/") + name;
        std::string vid, pid;
        if (!read_text_file(base + "/idVendor", vid) || vid != "05ac") continue;
        if (!read_text_file(base + "/idProduct", pid) || pid.compare(0, 3, "190") != 0) continue;
        out_dev = name;
        found = true;
        break;
    }
    ::closedir(dir);
    return found;
}

bool submit(int fd, Urb& u, uint8_t ep, size_t len) {
    std::memset(&u.urb, 0, sizeof(u.urb));
    u.urb.type = USBDEVFS_URB_TYPE_BULK;
    u.urb.endpoint = ep;
    u.urb.buffer = u.buf.data();
    u.urb.buffer_length = static_cast<int>(len);
    u.urb.usercontext = &u;
    u.active = ::ioctl(fd, USBDEVFS_SUBMITURB, &u.urb) == 0;
    return u.active;
}

bool set_alt(int fd, uint8_t iface, uint8_t alt) {
    struct usbdevfs_setinterface si {};
    si.interface = iface;
    si.altsetting = alt;
    return ::ioctl(fd, USBDEVFS_SETINTERFACE, &si) == 0;
}

} // namespace

MacUsbLink::MacUsbLink(Callbacks cbs) : cbs_(std::move(cbs)) {
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

MacUsbLink::~MacUsbLink() {
    stop();
    if (wake_fd_ >= 0) ::close(wake_fd_);
}

void MacUsbLink::start() {
    if (worker_.joinable()) return;
    stop_.store(false);
    worker_ = std::thread(&MacUsbLink::run_loop, this);
}

void MacUsbLink::stop() {
    stop_.store(true);
    wake();
    if (worker_.joinable()) worker_.join();
}

void MacUsbLink::wake() {
    const uint64_t one = 1;
    ssize_t r = ::write(wake_fd_, &one, sizeof(one));
    (void)r;
}

void MacUsbLink::drain_wake() {
    uint64_t v = 0;
    ssize_t r = ::read(wake_fd_, &v, sizeof(v));
    (void)r;
}

bool MacUsbLink::send_frame(const uint8_t* frame, size_t len) {
    if (!up_ || len == 0 || len > 1600 || tx_q_.size() >= kMaxQueuedFrames) return false;
    tx_q_.emplace(frame, frame + len);
    return true;
}

void MacUsbLink::run_loop() {
    ::setpriority(PRIO_PROCESS, 0, -8); // this thread only; as UsbHost, see there
    LOGI(kTag, "waiting for a Mac on USB...");
    while (!stop_.load()) {
        std::string dev;
        if (find_mac(dev)) run_session(dev);
        struct pollfd p { wake_fd_, POLLIN, 0 };
        if (!stop_.load() && ::poll(&p, 1, 500) > 0) drain_wake();
    }
}

void MacUsbLink::run_session(const std::string& dev_name) {
    const std::string base = "/sys/bus/usb/devices/" + dev_name;
    write_text_file(base + "/power/control", "on\n");

    uint8_t desc[4096];
    ssize_t desc_len = 0;
    {
        const int dfd = ::open((base + "/descriptors").c_str(), O_RDONLY | O_CLOEXEC);
        if (dfd >= 0) {
            desc_len = ::read(dfd, desc, sizeof(desc));
            ::close(dfd);
        }
    }
    ncm_function_t ncm {};
    uint8_t config = 0;
    if (desc_len <= 0 || parse_mac_descriptors(desc, static_cast<size_t>(desc_len), &ncm, &config) != 0) {
        LOGE(kTag, "%s: no NCM function in its descriptors (%zd bytes)", dev_name.c_str(), desc_len);
        return;
    }
    std::string text;
    read_text_file(base + "/bConfigurationValue", text);
    if (std::atoi(text.c_str()) != config) {
        if (!write_text_file(base + "/bConfigurationValue", std::to_string(config) + "\n")) {
            LOGE(kTag, "cannot select configuration %u: %s", config, std::strerror(errno));
            return;
        }
        ::usleep(200000);
    }
    std::string speed;
    read_text_file(base + "/speed", speed);
    LOGI(kTag, "Mac %s: %s Mbit/s, config %u, NCM (%u,%u) in=0x%02x out=0x%02x", dev_name.c_str(), speed.c_str(),
         config, ncm.control_if, ncm.data_if, ncm.in_ep, ncm.out_ep);

    std::string node;
    if (!resolve_usb_dev_node(dev_name, node)) return;
    const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOGE(kTag, "open %s failed: %s", node.c_str(), std::strerror(errno));
        return;
    }
    if (!claim_interface_retry(fd, dev_name, config, ncm.control_if) ||
        !claim_interface_retry(fd, dev_name, config, ncm.data_if)) {
        LOGE(kTag, "claiming the NCM interfaces failed: %s", std::strerror(errno));
        ::close(fd);
        return;
    }

    // The order the NCM specification asks for: parameters while the data interface is idle (alt 0).
    set_alt(fd, ncm.data_if, 0);
    uint8_t ntb[28] = {0};
    if (usb_control(fd, 0xA1, 0x80, 0, ncm.control_if, ntb, sizeof(ntb), 1000) >= 8) {
        const uint32_t in_max = read_u32_le(ntb + 4);
        LOGI(kTag, "NTB: formats=0x%x in_max=%u", read_u16_le(ntb + 2), in_max);
        if (in_max > NCM_READ_CHUNK) {
            uint8_t size[4];
            write_u32_le(size, NCM_READ_CHUNK);
            if (usb_control(fd, 0x21, 0x86, 0, ncm.control_if, size, sizeof(size), 1000) < 0) {
                LOGW(kTag, "SET_NTB_INPUT_SIZE refused: %s", std::strerror(errno));
            }
        }
    } else {
        LOGW(kTag, "GET_NTB_PARAMETERS failed: %s", std::strerror(errno));
    }
    if (!set_alt(fd, ncm.data_if, 1)) {
        LOGE(kTag, "activating the data interface failed: %s", std::strerror(errno));
        ::close(fd);
        return;
    }
    usb_control(fd, 0x21, 0x43, 0x0E, ncm.control_if, nullptr, 0, 500); // directed, broadcast, multicast; optional

    std::array<uint8_t, 6> mac{0x02, 0x43, 0x50, 0x00, 0x00, 0x03};
    uint8_t sd[255] = {0};
    char mac_str[18] = {0};
    const int sd_len = usb_control(fd, 0x80, 0x06, static_cast<uint16_t>(0x0300u | ncm.mac_str_idx), 0x0409,
                                   sd, sizeof(sd), 1000);
    if (sd_len > 0 && format_utf16le_mac(sd, static_cast<size_t>(sd_len), mac_str) == 0) {
        for (int i = 0; i < 6; ++i) mac[i] = static_cast<uint8_t>(std::strtoul(mac_str + i * 3, nullptr, 16));
    } else {
        LOGW(kTag, "no MAC address string, using a fixed one");
    }

    std::vector<std::unique_ptr<Urb>> in, out;
    std::string end;
    for (int i = 0; i < kInUrbs; ++i) {
        in.push_back(std::make_unique<Urb>());
        in.back()->in = true;
        in.back()->buf.resize(NCM_READ_CHUNK);
        if (!submit(fd, *in.back(), ncm.in_ep, NCM_READ_CHUNK)) end = std::string("read: ") + std::strerror(errno);
    }
    for (int i = 0; i < kOutUrbs; ++i) {
        out.push_back(std::make_unique<Urb>());
        out.back()->buf.resize(kOutBufSize);
    }

    uint16_t seq = 0;
    if (end.empty()) {
        up_ = true;
        LOGI(kTag, "cable to the Mac is up");
        cbs_.on_up(mac);
    }
    while (!stop_.load() && end.empty()) {
        cbs_.on_tick();
        for (auto& u : out) {
            if (tx_q_.empty()) break;
            if (u->active) continue;
            const Bytes frame = std::move(tx_q_.front());
            tx_q_.pop();
            const size_t n = ntb16_build_single(u->buf.data(), u->buf.size(), frame.data(), frame.size(), seq++);
            if (n > 0 && !submit(fd, *u, ncm.out_ep, n)) end = std::string("write: ") + std::strerror(errno);
        }

        struct pollfd p[2] = {{fd, POLLOUT, 0}, {wake_fd_, POLLIN, 0}};
        if (::poll(p, 2, 5) < 0 && errno != EINTR) end = std::string("poll: ") + std::strerror(errno);
        if (p[1].revents & POLLIN) drain_wake();
        if (p[0].revents & (POLLERR | POLLHUP)) end = "unplugged";
        while (end.empty() && !stop_.load()) {
            struct usbdevfs_urb* done = nullptr;
            if (::ioctl(fd, USBDEVFS_REAPURBNDELAY, &done) < 0) {
                if (errno != EAGAIN) end = errno == ENODEV ? "unplugged" : std::string("reap: ") + std::strerror(errno);
                break;
            }
            Urb& u = *static_cast<Urb*>(done->usercontext);
            u.active = false;
            if (done->status != 0) {
                end = std::string(u.in ? "read: " : "write: ") + std::strerror(-done->status);
            } else if (u.in) {
                ntb16_parse(u.buf.data(), static_cast<size_t>(done->actual_length),
                            [](const uint8_t* frame, size_t len, void* ctx) {
                                static_cast<MacUsbLink*>(ctx)->cbs_.on_frame(frame, len);
                            }, this);
                if (!submit(fd, u, ncm.in_ep, NCM_READ_CHUNK)) end = std::string("read: ") + std::strerror(errno);
            }
        }
    }

    if (up_) {
        cbs_.on_down();
        up_ = false;
    }
    tx_q_ = {};
    // Every URB must be back before its buffer goes away.
    for (auto* list : {&in, &out}) {
        for (auto& u : *list) if (u->active) ::ioctl(fd, USBDEVFS_DISCARDURB, &u->urb);
    }
    set_alt(fd, ncm.data_if, 0); // tells the Mac that the link is down
    ::close(fd);
    LOGI(kTag, "cable session ended: %s", end.empty() ? "stopped" : end.c_str());
}

} // namespace carplay
