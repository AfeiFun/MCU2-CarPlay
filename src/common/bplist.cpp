#include "common/bplist.h"

#include <cstring>
#include <stdexcept>

namespace carplay {

namespace {

constexpr uint8_t kMagic[8] = {'b','p','l','i','s','t','0','0'};

uint64_t read_be_n(const uint8_t* p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

void append_be_n(Bytes& out, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xff));
    }
}

void append_marker(Bytes& out, uint8_t type_hi, size_t count) {
    if (count < 0x0f) {
        out.push_back(static_cast<uint8_t>((type_hi << 4) | count));
        return;
    }
    out.push_back(static_cast<uint8_t>((type_hi << 4) | 0x0f));
    int size = (count > 0xffff) ? 4 : (count > 0xff ? 2 : 1);
    uint8_t log = (size == 4) ? 2 : (size == 2 ? 1 : 0);
    out.push_back(static_cast<uint8_t>(0x10 | log));
    append_be_n(out, count, size);
}

void append_uint_obj(Bytes& out, uint64_t v) {
    int size = (v > 0xffffffffULL) ? 8 : (v > 0xffffULL ? 4 : (v > 0xffULL ? 2 : 1));
    uint8_t log = (size == 8) ? 3 : (size == 4 ? 2 : (size == 2 ? 1 : 0));
    out.push_back(static_cast<uint8_t>(0x10 | log));
    append_be_n(out, v, size);
}

void append_real_obj(Bytes& out, double d) {
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(d));
    std::memcpy(&bits, &d, sizeof(bits));
    out.push_back(0x23);
    append_be_n(out, bits, 8);
}

// Convert UTF-8 string to UTF-16BE code units
std::vector<uint16_t> utf8_to_utf16(const std::string& s) {
    std::vector<uint16_t> out;
    size_t i = 0;
    while (i < s.size()) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0;
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c & 0xe0) == 0xc0 && i + 1 < s.size()) {
            cp = ((c & 0x1f) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3f);
            i += 2;
        } else if ((c & 0xf0) == 0xe0 && i + 2 < s.size()) {
            cp = ((c & 0x0f) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3f) << 6) |
                 (static_cast<uint8_t>(s[i + 2]) & 0x3f);
            i += 3;
        } else if ((c & 0xf8) == 0xf0 && i + 3 < s.size()) {
            cp = ((c & 0x07) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3f) << 12) |
                 ((static_cast<uint8_t>(s[i + 2]) & 0x3f) << 6) |
                 (static_cast<uint8_t>(s[i + 3]) & 0x3f);
            i += 4;
        } else {
            cp = '?';
            i += 1;
        }
        if (cp <= 0xffff) {
            out.push_back(static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<uint16_t>(0xd800 | (cp >> 10)));
            out.push_back(static_cast<uint16_t>(0xdc00 | (cp & 0x3ff)));
        }
    }
    return out;
}

std::string utf16be_to_utf8(const uint8_t* p, size_t code_units) {
    std::string out;
    out.reserve(code_units);
    for (size_t i = 0; i < code_units; ++i) {
        uint32_t u = (static_cast<uint32_t>(p[i * 2]) << 8) | p[i * 2 + 1];
        if (u >= 0xd800 && u <= 0xdbff && i + 1 < code_units) {
            uint32_t lo = (static_cast<uint32_t>(p[(i + 1) * 2]) << 8) | p[(i + 1) * 2 + 1];
            if (lo >= 0xdc00 && lo <= 0xdfff) {
                u = 0x10000 + (((u - 0xd800) << 10) | (lo - 0xdc00));
                ++i;
            }
        }
        if (u < 0x80) {
            out.push_back(static_cast<char>(u));
        } else if (u < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (u >> 6)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3f)));
        } else if (u < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (u >> 12)));
            out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (u >> 18)));
            out.push_back(static_cast<char>(0x80 | ((u >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3f)));
        }
    }
    return out;
}

struct Node {
    bool is_container = false;
    Bytes body;
    std::vector<uint32_t> refs;
};

uint32_t add_node(std::vector<Node>& nodes, const PlistValue& v) {
    uint32_t idx = static_cast<uint32_t>(nodes.size());
    nodes.emplace_back();
    switch (v.type) {
        case PlistValue::Type::Null:
            nodes[idx].body = {0x00};
            break;
        case PlistValue::Type::Bool:
            nodes[idx].body = {static_cast<uint8_t>(v.bool_val ? 0x09 : 0x08)};
            break;
        case PlistValue::Type::Int:
            if (v.int_val >= 0) {
                append_uint_obj(nodes[idx].body, static_cast<uint64_t>(v.int_val));
            } else {
                // Match BplistCodec.kt / Apple bplist00: negative signed int as 8-byte int (0x13) or real
                nodes[idx].body.push_back(0x13);
                append_be_n(nodes[idx].body, static_cast<uint64_t>(v.int_val), 8);
            }
            break;
        case PlistValue::Type::UInt:
            append_uint_obj(nodes[idx].body, v.uint_val);
            break;
        case PlistValue::Type::Real:
            append_real_obj(nodes[idx].body, v.real_val);
            break;
        case PlistValue::Type::String: {
            bool ascii = true;
            for (unsigned char c : v.str_val) {
                if (c > 0x7f) { ascii = false; break; }
            }
            if (ascii) {
                append_marker(nodes[idx].body, 0x5, v.str_val.size());
                append_str(nodes[idx].body, v.str_val);
            } else {
                auto u16 = utf8_to_utf16(v.str_val);
                append_marker(nodes[idx].body, 0x6, u16.size());
                for (uint16_t ch : u16) append_u16_be(nodes[idx].body, ch);
            }
            break;
        }
        case PlistValue::Type::Data:
            append_marker(nodes[idx].body, 0x4, v.data_val.size());
            append_bytes(nodes[idx].body, v.data_val);
            break;
        case PlistValue::Type::Array: {
            std::vector<uint32_t> refs;
            refs.reserve(v.array_val.size());
            for (const auto& elem : v.array_val) refs.push_back(add_node(nodes, elem));
            nodes[idx].is_container = true;
            append_marker(nodes[idx].body, 0xa, v.array_val.size());
            nodes[idx].refs = std::move(refs);
            break;
        }
        case PlistValue::Type::Dict: {
            std::vector<uint32_t> krefs, vrefs;
            krefs.reserve(v.dict_val.size());
            vrefs.reserve(v.dict_val.size());
            for (const auto& kv : v.dict_val) krefs.push_back(add_node(nodes, PlistValue::make_string(kv.first)));
            for (const auto& kv : v.dict_val) vrefs.push_back(add_node(nodes, kv.second));
            nodes[idx].is_container = true;
            append_marker(nodes[idx].body, 0xd, v.dict_val.size());
            nodes[idx].refs.reserve(krefs.size() + vrefs.size());
            nodes[idx].refs.insert(nodes[idx].refs.end(), krefs.begin(), krefs.end());
            nodes[idx].refs.insert(nodes[idx].refs.end(), vrefs.begin(), vrefs.end());
            break;
        }
    }
    return idx;
}

std::optional<PlistValue> decode_obj(
    const uint8_t* data, size_t len,
    const std::vector<uint64_t>& offsets,
    int ref_size, uint64_t index, int depth)
{
    if (depth > 32 || index >= offsets.size()) return std::nullopt;
    uint64_t pos = offsets[index];
    if (pos >= len) return std::nullopt;

    uint8_t marker = data[pos++];
    uint8_t type = marker >> 4;
    uint8_t nibble = marker & 0x0f;

    auto read_count = [&]() -> std::optional<size_t> {
        if (nibble != 0x0f) return static_cast<size_t>(nibble);
        if (pos >= len) return std::nullopt;
        uint8_t sm = data[pos++];
        if ((sm >> 4) != 0x1) return std::nullopt;
        int nbytes = 1 << (sm & 0x0f);
        if (nbytes > 8 || pos + nbytes > len) return std::nullopt;
        uint64_t cnt = read_be_n(data + pos, nbytes);
        pos += nbytes;
        return static_cast<size_t>(cnt);
    };

    switch (type) {
        case 0x0:
            if (nibble == 0x00) return PlistValue{};
            if (nibble == 0x08) return PlistValue::make_bool(false);
            if (nibble == 0x09) return PlistValue::make_bool(true);
            return std::nullopt;
        case 0x1: {
            int nbytes = 1 << nibble;
            if (nbytes > 16 || pos + nbytes > len) return std::nullopt;
            if (nbytes == 16) {
                // 128-bit unsigned int: take low 8 bytes
                uint64_t v = read_be_n(data + pos + 8, 8);
                return PlistValue::make_uint(v);
            }
            uint64_t v = read_be_n(data + pos, nbytes);
            if (nbytes == 8 && (v & (1ULL << 63))) {
                return PlistValue::make_uint(v);
            }
            return PlistValue::make_int(static_cast<int64_t>(v));
        }
        case 0x2: {
            int nbytes = 1 << nibble;
            if (pos + nbytes > len) return std::nullopt;
            if (nbytes == 4) {
                uint32_t bits = static_cast<uint32_t>(read_be_n(data + pos, 4));
                float f = 0;
                std::memcpy(&f, &bits, 4);
                return PlistValue::make_real(static_cast<double>(f));
            }
            if (nbytes == 8) {
                uint64_t bits = read_be_n(data + pos, 8);
                double d = 0;
                std::memcpy(&d, &bits, 8);
                return PlistValue::make_real(d);
            }
            return std::nullopt;
        }
        case 0x3: {
            // Date (8-byte BE double)
            if (pos + 8 > len) return std::nullopt;
            uint64_t bits = read_be_n(data + pos, 8);
            double d = 0;
            std::memcpy(&d, &bits, 8);
            return PlistValue::make_real(d);
        }
        case 0x4: {
            auto cnt = read_count();
            if (!cnt || pos + *cnt > len) return std::nullopt;
            return PlistValue::make_data(Bytes(data + pos, data + pos + *cnt));
        }
        case 0x5: {
            auto cnt = read_count();
            if (!cnt || pos + *cnt > len) return std::nullopt;
            return PlistValue::make_string(std::string(reinterpret_cast<const char*>(data + pos), *cnt));
        }
        case 0x6: {
            auto cnt = read_count();
            if (!cnt || pos + (*cnt) * 2 > len) return std::nullopt;
            return PlistValue::make_string(utf16be_to_utf8(data + pos, *cnt));
        }
        case 0xa: {
            auto cnt = read_count();
            if (!cnt || pos + (*cnt) * ref_size > len) return std::nullopt;
            PlistValue::Array arr;
            arr.reserve(*cnt);
            for (size_t i = 0; i < *cnt; ++i) {
                uint64_t ref = read_be_n(data + pos + i * ref_size, ref_size);
                auto elem = decode_obj(data, len, offsets, ref_size, ref, depth + 1);
                if (!elem) return std::nullopt;
                arr.push_back(std::move(*elem));
            }
            return PlistValue::make_array(std::move(arr));
        }
        case 0xd: {
            auto cnt = read_count();
            if (!cnt || pos + (*cnt) * 2 * ref_size > len) return std::nullopt;
            PlistValue::Dict dict;
            dict.reserve(*cnt);
            for (size_t i = 0; i < *cnt; ++i) {
                uint64_t kref = read_be_n(data + pos + i * ref_size, ref_size);
                uint64_t vref = read_be_n(data + pos + (*cnt + i) * ref_size, ref_size);
                auto k = decode_obj(data, len, offsets, ref_size, kref, depth + 1);
                auto v = decode_obj(data, len, offsets, ref_size, vref, depth + 1);
                if (!k || !v) return std::nullopt;
                dict.emplace_back(k->as_string(), std::move(*v));
            }
            return PlistValue::make_dict(std::move(dict));
        }
        default:
            return std::nullopt;
    }
}

} // namespace

Bytes bplist_encode(const PlistValue& root) {
    std::vector<Node> nodes;
    uint32_t top = add_node(nodes, root);

    int ref_size = (nodes.size() > 0xffff) ? 4 : (nodes.size() > 0xff ? 2 : 1);

    Bytes out;
    out.insert(out.end(), kMagic, kMagic + 8);
    std::vector<uint64_t> offsets;
    offsets.reserve(nodes.size());
    for (const auto& n : nodes) {
        offsets.push_back(out.size());
        append_bytes(out, n.body);
        if (n.is_container) {
            for (uint32_t r : n.refs) append_be_n(out, r, ref_size);
        }
    }

    uint64_t offset_table_pos = out.size();
    int offset_size = (offset_table_pos > 0xffffffffULL) ? 8 :
                      (offset_table_pos > 0xffffULL ? 4 :
                      (offset_table_pos > 0xffULL ? 2 : 1));
    for (uint64_t off : offsets) append_be_n(out, off, offset_size);

    uint8_t trailer[32] = {0};
    trailer[6] = static_cast<uint8_t>(offset_size);
    trailer[7] = static_cast<uint8_t>(ref_size);
    write_u64_be(trailer + 8, nodes.size());
    write_u64_be(trailer + 16, top);
    write_u64_be(trailer + 24, offset_table_pos);
    append_bytes(out, trailer, 32);
    return out;
}

std::optional<PlistValue> bplist_decode(const uint8_t* data, size_t len) {
    if (len < 40 || std::memcmp(data, kMagic, 8) != 0) return std::nullopt;
    const uint8_t* tr = data + (len - 32);
    int offset_size = tr[6];
    int ref_size = tr[7];
    uint64_t num_objs = read_u64_be(tr + 8);
    uint64_t top_obj = read_u64_be(tr + 16);
    uint64_t off_tbl = read_u64_be(tr + 24);

    if (offset_size < 1 || offset_size > 8 || ref_size < 1 || ref_size > 8) return std::nullopt;
    if (num_objs == 0 || num_objs > 65536 || top_obj >= num_objs) return std::nullopt;
    if (off_tbl + num_objs * offset_size > len - 32) return std::nullopt;

    std::vector<uint64_t> offsets(num_objs);
    for (uint64_t i = 0; i < num_objs; ++i) {
        offsets[i] = read_be_n(data + off_tbl + i * offset_size, offset_size);
    }
    return decode_obj(data, len, offsets, ref_size, top_obj, 0);
}

} // namespace carplay
