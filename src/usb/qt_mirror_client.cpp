#include "usb/qt_mirror_client.h"
#include "common/log.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace carplay {

namespace {

constexpr const char* kTag = "qt-usb";
constexpr int kBulkInUrbs = 8;
constexpr size_t kBulkInBufSize = 16384;
constexpr size_t kMaxPacketLen = 32 * 1024 * 1024;

bool read_text_file(const std::string& path, std::string& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[256];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[--n] = '\0';
    }
    out.assign(buf, static_cast<size_t>(n));
    return true;
}

bool read_binary_file(const std::string& path, Bytes& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out.clear();
    uint8_t tmp[4096];
    for (;;) {
        ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        out.insert(out.end(), tmp, tmp + n);
        if (out.size() > 65536) break;
    }
    ::close(fd);
    return !out.empty();
}

bool write_text_file(const std::string& path, const std::string& val) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = ::write(fd, val.data(), val.size());
    ::close(fd);
    return n == static_cast<ssize_t>(val.size());
}

bool find_iphone_sysfs(std::string& out_dev) {
    DIR* dir = ::opendir("/sys/bus/usb/devices");
    if (!dir) return false;
    struct dirent* de = nullptr;
    while ((de = ::readdir(dir)) != nullptr) {
        const char* name = de->d_name;
        if (name[0] == '.' || std::strchr(name, ':') != nullptr) continue;
        std::string base = std::string("/sys/bus/usb/devices/") + name;
        std::string vid, pid;
        if (!read_text_file(base + "/idVendor", vid)) continue;
        if (vid != "05ac") continue;
        if (!read_text_file(base + "/idProduct", pid)) continue;
        if (pid.size() >= 4 && pid.compare(0, 2, "12") == 0) {
            out_dev = name;
            ::closedir(dir);
            return true;
        }
    }
    ::closedir(dir);
    return false;
}

bool resolve_usb_dev_node(const std::string& dev_name, std::string& out_node) {
    std::string base = "/sys/bus/usb/devices/" + dev_name;
    std::string bus, dev;
    if (!read_text_file(base + "/busnum", bus) || !read_text_file(base + "/devnum", dev)) {
        return false;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "/dev/bus/usb/%03d/%03d",
                  std::atoi(bus.c_str()), std::atoi(dev.c_str()));
    out_node = buf;
    return true;
}

int usb_control(int fd, uint8_t req_type, uint8_t req, uint16_t val, uint16_t idx,
                void* data, uint16_t len, unsigned int timeout_ms) {
    struct usbdevfs_ctrltransfer ctrl {};
    ctrl.bRequestType = req_type;
    ctrl.bRequest = req;
    ctrl.wValue = val;
    ctrl.wIndex = idx;
    ctrl.wLength = len;
    ctrl.timeout = timeout_ms;
    ctrl.data = data;
    return ::ioctl(fd, USBDEVFS_CONTROL, &ctrl);
}

bool usb_bulk_write_all(int fd, uint8_t ep_out, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = std::min<size_t>(len - sent, 16384);
        struct usbdevfs_bulktransfer bt {};
        bt.ep = ep_out;
        bt.len = static_cast<unsigned int>(chunk);
        bt.timeout = 2000;
        bt.data = const_cast<uint8_t*>(data + sent);
        int rc = ::ioctl(fd, USBDEVFS_BULK, &bt);
        if (rc < 0) {
            if (errno == EINTR) continue;
            LOGW(kTag, "bulk OUT ep=0x%02x failed (%d/%zu): %s", ep_out, rc, chunk, std::strerror(errno));
            return false;
        }
        if (rc == 0) return false;
        sent += static_cast<size_t>(rc);
    }
    return true;
}

bool claim_interface_retry(int usb_fd, const std::string& dev_name, uint8_t cfg_val, uint8_t ifnum) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        struct usbdevfs_disconnect_claim dc {};
        dc.interface = ifnum;
        dc.flags = 0;
        if (::ioctl(usb_fd, USBDEVFS_DISCONNECT_CLAIM, &dc) == 0) return true;
        if (errno == ENOTTY || errno == EINVAL) {
            unsigned int uif = ifnum;
            struct usbdevfs_ioctl dio {};
            dio.ifno = ifnum;
            dio.ioctl_code = USBDEVFS_DISCONNECT;
            dio.data = nullptr;
            ::ioctl(usb_fd, USBDEVFS_IOCTL, &dio);
            if (::ioctl(usb_fd, USBDEVFS_CLAIMINTERFACE, &uif) == 0) return true;
        }
        char intf[160];
        std::snprintf(intf, sizeof(intf), "%s:%u.%u", dev_name.c_str(), cfg_val, ifnum);
        write_text_file("/sys/bus/usb/devices/" + std::string(intf) + "/driver/unbind", intf);
        ::usleep(100000);
    }
    return false;
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool probe_valeria_layout(const std::string& dev_name, QtUsbLayout& out) {
    Bytes raw;
    if (!read_binary_file("/sys/bus/usb/devices/" + dev_name + "/descriptors", raw)) {
        return false;
    }
    out = QtMirrorClient::parse_valeria_descriptors(raw.data(), raw.size());
    return out.found;
}

bool activate_valeria_config(std::string& dev_name, QtUsbLayout& layout, const std::atomic<bool>& stop_flag) {
    std::string base = "/sys/bus/usb/devices/" + dev_name;
    write_text_file(base + "/power/control", "on\n");

    if (!probe_valeria_layout(dev_name, layout)) {
        std::string node;
        if (!resolve_usb_dev_node(dev_name, node)) {
            LOGE(kTag, "cannot resolve USB node for %s", dev_name.c_str());
            return false;
        }
        int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            LOGE(kTag, "open %s failed: %s", node.c_str(), std::strerror(errno));
            return false;
        }
        int rc = usb_control(fd, 0x40, 0x52, 0x00, 0x02, nullptr, 0, 1000);
        ::close(fd);
        LOGI(kTag, "sent Apple QuickTime Valeria switch (0x40/0x52 wIndex=2): rc=%d", rc);

        const uint64_t deadline = now_ms() + 8000;
        bool ready = false;
        while (!stop_flag.load() && now_ms() < deadline) {
            ::usleep(150000);
            std::string found;
            if (!find_iphone_sysfs(found)) continue;
            QtUsbLayout candidate;
            if (probe_valeria_layout(found, candidate)) {
                dev_name = found;
                base = "/sys/bus/usb/devices/" + dev_name;
                layout = candidate;
                ready = true;
                break;
            }
        }
        if (!ready) {
            LOGE(kTag, "iPhone did not re-enumerate with QuickTime Valeria (0xFF/0x2A) interface");
            return false;
        }
    }

    write_text_file(base + "/power/control", "on\n");
    std::string cur_cfg_str;
    read_text_file(base + "/bConfigurationValue", cur_cfg_str);
    if (std::atoi(cur_cfg_str.c_str()) != layout.config_value) {
        LOGI(kTag, "selecting QuickTime USB configuration %u on %s", layout.config_value, dev_name.c_str());
        if (!write_text_file(base + "/bConfigurationValue", std::to_string(layout.config_value) + "\n")) {
            LOGE(kTag, "failed to write bConfigurationValue=%u: %s", layout.config_value, std::strerror(errno));
            return false;
        }
        ::usleep(250000);
    }
    return true;
}

} // namespace

QtUsbLayout QtMirrorClient::parse_valeria_descriptors(const uint8_t* data, size_t len) {
    QtUsbLayout result;
    if (!data || len < 18) return result;

    uint8_t cur_cfg = 0;
    bool in_valeria_if = false;
    uint8_t cur_if = 0;
    uint8_t ep_in = 0;
    uint8_t ep_out = 0;

    size_t pos = 0;
    while (pos + 2 <= len) {
        uint8_t dlen = data[pos];
        uint8_t dtype = data[pos + 1];
        if (dlen < 2 || pos + dlen > len) break;

        if (dtype == 0x02 && dlen >= 9) { // Configuration descriptor
            if (in_valeria_if && ep_in && ep_out) break;
            cur_cfg = data[pos + 5];
            in_valeria_if = false;
            ep_in = 0;
            ep_out = 0;
        } else if (dtype == 0x04 && dlen >= 9) { // Interface descriptor
            if (in_valeria_if && ep_in && ep_out) break;
            uint8_t ifnum = data[pos + 2];
            uint8_t alt = data[pos + 3];
            uint8_t iclass = data[pos + 5];
            uint8_t isub = data[pos + 6];
            if (alt == 0 && iclass == 0xFF && isub == 0x2A) {
                in_valeria_if = true;
                cur_if = ifnum;
                ep_in = 0;
                ep_out = 0;
            } else {
                in_valeria_if = false;
            }
        } else if (dtype == 0x05 && dlen >= 7 && in_valeria_if) { // Endpoint descriptor
            uint8_t addr = data[pos + 2];
            uint8_t attr = data[pos + 3];
            if ((attr & 0x03) == 0x02) { // Bulk endpoint
                if (addr & 0x80) ep_in = addr;
                else ep_out = addr;
                if (ep_in && ep_out) {
                    result.found = true;
                    result.config_value = cur_cfg;
                    result.iface_num = cur_if;
                    result.ep_in = ep_in;
                    result.ep_out = ep_out;
                    return result;
                }
            }
        }
        pos += dlen;
    }
    return result;
}

QtMirrorClient::QtMirrorClient() {
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

QtMirrorClient::~QtMirrorClient() {
    stop();
    if (wake_fd_ >= 0) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
}

void QtMirrorClient::set_callbacks(QtMirrorClientCallbacks cbs) {
    cbs_ = std::move(cbs);
}

void QtMirrorClient::notify_state(const std::string& s) {
    if (cbs_.on_state) cbs_.on_state(s);
}

bool QtMirrorClient::start(uint32_t display_width, uint32_t display_height) {
    if (worker_.joinable()) return true;
    stop_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    streaming_.store(false, std::memory_order_release);
    worker_ = std::thread(&QtMirrorClient::run_loop, this, display_width, display_height);
    return true;
}

void QtMirrorClient::stop() {
    stop_.store(true, std::memory_order_release);
    if (wake_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t ignored = ::write(wake_fd_, &one, sizeof(one));
        (void)ignored;
    }
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
    streaming_.store(false, std::memory_order_release);
}

void QtMirrorClient::run_loop(uint32_t display_w, uint32_t display_h) {
    notify_state("waiting");
    while (!stop_.load(std::memory_order_acquire)) {
        std::string dev_name;
        if (!find_iphone_sysfs(dev_name)) {
            struct pollfd pfd {wake_fd_, POLLIN, 0};
            ::poll(&pfd, 1, 300);
            if (pfd.revents & POLLIN) {
                uint64_t v = 0;
                ssize_t ignored = ::read(wake_fd_, &v, sizeof(v));
                (void)ignored;
            }
            continue;
        }
        notify_state("connecting");
        run_session(dev_name, display_w, display_h);
        streaming_.store(false, std::memory_order_release);
        if (!stop_.load(std::memory_order_acquire)) {
            notify_state("waiting");
            struct pollfd pfd {wake_fd_, POLLIN, 0};
            ::poll(&pfd, 1, 800);
            if (pfd.revents & POLLIN) {
                uint64_t v = 0;
                ssize_t ignored = ::read(wake_fd_, &v, sizeof(v));
                (void)ignored;
            }
        }
    }
    notify_state("stopped");
}

bool QtMirrorClient::run_session(std::string& dev_name, uint32_t display_w, uint32_t display_h) {
    QtUsbLayout layout;
    if (!activate_valeria_config(dev_name, layout, stop_)) return false;
    if (stop_.load(std::memory_order_acquire)) return false;

    std::string node;
    if (!resolve_usb_dev_node(dev_name, node)) {
        LOGE(kTag, "cannot resolve USB node after Valeria switch");
        return false;
    }

    int usb_fd = ::open(node.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (usb_fd < 0) {
        LOGE(kTag, "open %s failed: %s", node.c_str(), std::strerror(errno));
        return false;
    }

    if (!claim_interface_retry(usb_fd, dev_name, layout.config_value, layout.iface_num)) {
        LOGE(kTag, "failed to claim Valeria interface %u on %s", layout.iface_num, dev_name.c_str());
        ::close(usb_fd);
        return false;
    }

    LOGI(kTag, "claimed Valeria cfg=%u if=%u ep_in=0x%02x ep_out=0x%02x on %s",
         layout.config_value, layout.iface_num, layout.ep_in, layout.ep_out, node.c_str());

    // Clear endpoint halts (matches quicktime_video_hack clearFeature)
    usb_control(usb_fd, 0x02, 0x01, 0, layout.ep_in, nullptr, 0, 500);
    usb_control(usb_fd, 0x02, 0x01, 0, layout.ep_out, nullptr, 0, 500);

    QtMirrorCallbacks pcbs;
    pcbs.send_usb = [&](const Bytes& pkt) {
        usb_bulk_write_all(usb_fd, layout.ep_out, pkt.data(), pkt.size());
    };
    pcbs.on_video_config = [&](uint32_t w, uint32_t h, const Bytes& avcc) {
        if (!streaming_.exchange(true, std::memory_order_acq_rel)) {
            notify_state("streaming");
        }
        if (cbs_.on_video_config) cbs_.on_video_config(w, h, avcc);
    };
    pcbs.on_video_frame = [&](const uint8_t* data, size_t len) {
        if (cbs_.on_video_frame) cbs_.on_video_frame(data, len);
    };
    pcbs.on_audio_config = [&](const QtAudioConfig& cfg) {
        if (cbs_.on_audio_config) cbs_.on_audio_config(cfg);
    };
    pcbs.on_audio_frame = [&](const uint8_t* data, size_t len) {
        if (cbs_.on_audio_frame) cbs_.on_audio_frame(data, len);
    };

    QtMirrorProtocol proto(std::move(pcbs), display_w, display_h);

    struct InUrb {
        std::vector<uint8_t> buf;
        bool active = false;
        struct usbdevfs_urb urb {};
    };
    std::vector<InUrb> urbs(kBulkInUrbs);

    auto submit_urb = [&](InUrb& u) -> bool {
        std::memset(&u.urb, 0, sizeof(u.urb));
        u.urb.type = USBDEVFS_URB_TYPE_BULK;
        u.urb.endpoint = layout.ep_in;
        u.urb.buffer = u.buf.data();
        u.urb.buffer_length = static_cast<int>(u.buf.size());
        u.urb.usercontext = &u;
        if (::ioctl(usb_fd, USBDEVFS_SUBMITURB, &u.urb) == 0) {
            u.active = true;
            return true;
        }
        return false;
    };

    int submitted = 0;
    for (auto& u : urbs) {
        u.buf.resize(kBulkInBufSize);
        if (submit_urb(u)) ++submitted;
    }
    if (submitted == 0) {
        LOGE(kTag, "failed to submit any QuickTime bulk IN URBs: %s", std::strerror(errno));
        unsigned int uif = layout.iface_num;
        ::ioctl(usb_fd, USBDEVFS_RELEASEINTERFACE, &uif);
        ::close(usb_fd);
        return false;
    }

    Bytes rx_acc;
    rx_acc.reserve(256 * 1024);
    size_t rx_head = 0;
    bool fatal = false;

    while (!stop_.load(std::memory_order_acquire) && !fatal) {
        struct pollfd pfds[2] = {
            {usb_fd, POLLOUT, 0},
            {wake_fd_, POLLIN, 0},
        };
        int prc = ::poll(pfds, 2, 100);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[1].revents & POLLIN) {
            uint64_t v = 0;
            ssize_t ignored = ::read(wake_fd_, &v, sizeof(v));
            (void)ignored;
            if (stop_.load(std::memory_order_acquire)) break;
        }
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            LOGI(kTag, "QuickTime USB device disconnected");
            break;
        }
        if (pfds[0].revents & POLLOUT) {
            for (;;) {
                struct usbdevfs_urb* reaped = nullptr;
                if (::ioctl(usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) {
                    if (errno == EAGAIN) break;
                    fatal = true;
                    break;
                }
                if (!reaped) break;
                auto* slot = static_cast<InUrb*>(reaped->usercontext);
                slot->active = false;
                if (reaped->status == 0 && reaped->actual_length > 0) {
                    const uint8_t* ptr = slot->buf.data();
                    rx_acc.insert(rx_acc.end(), ptr, ptr + reaped->actual_length);

                    // Extract complete [4B LE total_len][payload] frames
                    while (rx_acc.size() - rx_head >= 4) {
                        uint32_t total = read_le32(rx_acc.data() + rx_head);
                        if (total < 8 || total > kMaxPacketLen) {
                            LOGE(kTag, "invalid QuickTime frame length=%u", total);
                            fatal = true;
                            break;
                        }
                        if (rx_acc.size() - rx_head < total) break;
                        const uint8_t* payload = rx_acc.data() + rx_head + 4;
                        const size_t payload_len = total - 4;
                        if (!proto.on_usb_payload(payload, payload_len)) {
                            LOGW(kTag, "protocol rejected frame len=%zu", payload_len);
                        }
                        rx_head += total;
                    }
                    if (rx_head > 0 && (rx_head >= rx_acc.size() || rx_head > 256 * 1024)) {
                        if (rx_head >= rx_acc.size()) {
                            rx_acc.clear();
                        } else {
                            rx_acc.erase(rx_acc.begin(), rx_acc.begin() + static_cast<std::ptrdiff_t>(rx_head));
                        }
                        rx_head = 0;
                    }
                } else if (reaped->status != 0 && reaped->status != -ENOENT) {
                    LOGW(kTag, "QuickTime bulk IN URB error status=%d", reaped->status);
                    if (reaped->status == -ENODEV || reaped->status == -ESHUTDOWN || reaped->status == -EPROTO) {
                        fatal = true;
                        break;
                    }
                }
                if (!fatal && !stop_.load(std::memory_order_acquire)) {
                    if (!submit_urb(*slot)) {
                        fatal = true;
                        break;
                    }
                }
            }
        }
    }

    // Graceful teardown: send HPA0 + HPD0 so iPhone leaves mirroring cleanly
    for (const auto& pkt : proto.build_stop_packets()) {
        usb_bulk_write_all(usb_fd, layout.ep_out, pkt.data(), pkt.size());
    }
    ::usleep(120000);

    for (auto& u : urbs) {
        if (u.active) ::ioctl(usb_fd, USBDEVFS_DISCARDURB, &u.urb);
    }
    for (int i = 0; i < kBulkInUrbs; ++i) {
        struct usbdevfs_urb* reaped = nullptr;
        if (::ioctl(usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) break;
    }

    unsigned int uif = layout.iface_num;
    ::ioctl(usb_fd, USBDEVFS_RELEASEINTERFACE, &uif);

    // Disable hidden QuickTime config so iPhone returns to standard USB/CarPlay mode cleanly
    usb_control(usb_fd, 0x40, 0x52, 0x00, 0x00, nullptr, 0, 500);
    ::close(usb_fd);
    LOGI(kTag, "QuickTime mirror session ended (video=%llu frames, audio=%llu frames)",
         static_cast<unsigned long long>(proto.video_frames()),
         static_cast<unsigned long long>(proto.audio_frames()));
    return true;
}

} // namespace carplay
