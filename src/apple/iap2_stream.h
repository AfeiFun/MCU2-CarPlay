#pragma once

#include <cstddef>
#include <cstdint>

namespace carplay {

// What an iAP2 link runs over: carkit TLS on the cable, Bluetooth RFCOMM while a wireless session is
// being set up, the tunnel inside AirPlay once it runs.
class IByteStream {
public:
    virtual ~IByteStream() = default;
    // Returns >0 bytes read, 0 on timeout, -1 on EOF/error.
    virtual int read(uint8_t* dst, size_t max_len, int timeout_ms) = 0;
    virtual bool write(const uint8_t* data, size_t len) = 0;
    virtual bool is_closed() const = 0;
};

} // namespace carplay
