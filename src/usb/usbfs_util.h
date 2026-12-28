#pragma once

// Small sysfs / usbfs helpers shared by the USB clients.

#include <cstdint>
#include <string>

namespace carplay {

bool read_text_file(const std::string& path, std::string& out); // without trailing white space
bool write_text_file(const std::string& path, const std::string& val);
bool resolve_usb_dev_node(const std::string& dev_name, std::string& out_node);
int usb_control(int fd, uint8_t req_type, uint8_t req, uint16_t val, uint16_t idx,
                void* data, uint16_t len, unsigned int timeout_ms);
void unbind_interface_driver(const std::string& dev_name, int config, uint8_t ifnum);
bool claim_interface_retry(int usb_fd, const std::string& dev_name, int config, uint8_t ifnum);

} // namespace carplay
