#pragma once

#include "common/bytes.h"

#include <cstdint>
#include <map>
#include <vector>

namespace carplay {

struct Tlv8Item {
    uint8_t type;
    Bytes value;
};

Bytes tlv8_encode(const std::vector<Tlv8Item>& items);
std::map<uint8_t, Bytes> tlv8_decode(const uint8_t* data, size_t len);
inline std::map<uint8_t, Bytes> tlv8_decode(const Bytes& b) {
    return tlv8_decode(b.data(), b.size());
}

} // namespace carplay
