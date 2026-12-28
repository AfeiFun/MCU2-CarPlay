#include "usb/usbfs_util.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace carplay {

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

bool write_text_file(const std::string& path, const std::string& val) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = ::write(fd, val.data(), val.size());
    ::close(fd);
    return n == static_cast<ssize_t>(val.size());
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

void unbind_interface_driver(const std::string& dev_name, int config, uint8_t ifnum) {
    char intf[160];
    std::snprintf(intf, sizeof(intf), "%s:%u.%u", dev_name.c_str(), static_cast<unsigned>(config), ifnum);
    std::string drv = "/sys/bus/usb/devices/" + std::string(intf) + "/driver/unbind";
    write_text_file(drv, intf);
}

bool claim_interface_retry(int usb_fd, const std::string& dev_name, int config, uint8_t ifnum) {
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
        unbind_interface_driver(dev_name, config, ifnum);
        ::usleep(100000);
    }
    return false;
}

} // namespace carplay
