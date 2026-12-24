#include "common/tlv8.h"

#include <algorithm>

namespace carplay {

Bytes tlv8_encode(const std::vector<Tlv8Item>& items) {
    Bytes out;
    int prev_type = -1;
    for (const auto& item : items) {
        if (prev_type == static_cast<int>(item.type)) {
            out.push_back(0xff);
            out.push_back(0x00);
        }
        size_t offset = 0;
        do {
            size_t chunk = std::min<size_t>(255, item.value.size() - offset);
            out.push_back(item.type);
            out.push_back(static_cast<uint8_t>(chunk));
            if (chunk > 0) {
                out.insert(out.end(), item.value.begin() + offset, item.value.begin() + offset + chunk);
            }
            offset += chunk;
        } while (offset < item.value.size());
        prev_type = item.type;
    }
    return out;
}

std::map<uint8_t, Bytes> tlv8_decode(const uint8_t* data, size_t len) {
    std::map<uint8_t, Bytes> out;
    size_t pos = 0;
    int last_type = -1;
    size_t last_len = 0;
    while (pos + 2 <= len) {
        uint8_t type = data[pos];
        uint8_t flen = data[pos + 1];
        pos += 2;
        if (pos + flen > len) break;
        if (type == 0xff && flen == 0) {
            last_type = -1;
            last_len = 0;
            continue;
        }
        if (static_cast<int>(type) == last_type && last_len == 255) {
            auto& existing = out[type];
            existing.insert(existing.end(), data + pos, data + pos + flen);
        } else {
            out[type] = Bytes(data + pos, data + pos + flen);
        }
        pos += flen;
        last_type = type;
        last_len = flen;
    }
    return out;
}

} // namespace carplay
