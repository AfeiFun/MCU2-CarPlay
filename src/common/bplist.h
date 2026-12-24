#pragma once

#include "common/bytes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace carplay {

struct PlistValue {
    enum class Type {
        Null,
        Bool,
        Int,
        UInt,
        Real,
        String,
        Data,
        Array,
        Dict
    };

    using Array = std::vector<PlistValue>;
    using Dict = std::vector<std::pair<std::string, PlistValue>>;

    Type type = Type::Null;
    bool bool_val = false;
    int64_t int_val = 0;
    uint64_t uint_val = 0;
    double real_val = 0.0;
    std::string str_val;
    Bytes data_val;
    Array array_val;
    Dict dict_val;

    static PlistValue make_bool(bool v) { PlistValue p; p.type = Type::Bool; p.bool_val = v; return p; }
    static PlistValue make_int(int64_t v) { PlistValue p; p.type = Type::Int; p.int_val = v; return p; }
    static PlistValue make_uint(uint64_t v) { PlistValue p; p.type = Type::UInt; p.uint_val = v; return p; }
    static PlistValue make_real(double v) { PlistValue p; p.type = Type::Real; p.real_val = v; return p; }
    static PlistValue make_string(std::string v) { PlistValue p; p.type = Type::String; p.str_val = std::move(v); return p; }
    static PlistValue make_data(Bytes v) { PlistValue p; p.type = Type::Data; p.data_val = std::move(v); return p; }
    static PlistValue make_array(Array v = {}) { PlistValue p; p.type = Type::Array; p.array_val = std::move(v); return p; }
    static PlistValue make_dict(Dict v = {}) { PlistValue p; p.type = Type::Dict; p.dict_val = std::move(v); return p; }

    void set(const std::string& key, PlistValue val) {
        if (type != Type::Dict) type = Type::Dict;
        for (auto& kv : dict_val) {
            if (kv.first == key) {
                kv.second = std::move(val);
                return;
            }
        }
        dict_val.emplace_back(key, std::move(val));
    }

    const PlistValue* get(const std::string& key) const {
        if (type != Type::Dict) return nullptr;
        for (const auto& kv : dict_val) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    std::string as_string(const std::string& def = "") const {
        return type == Type::String ? str_val : def;
    }
    int64_t as_int(int64_t def = 0) const {
        if (type == Type::Int) return int_val;
        if (type == Type::UInt) return static_cast<int64_t>(uint_val);
        if (type == Type::Real) return static_cast<int64_t>(real_val);
        if (type == Type::Bool) return bool_val ? 1 : 0;
        return def;
    }
    uint64_t as_uint(uint64_t def = 0) const {
        if (type == Type::UInt) return uint_val;
        if (type == Type::Int) return static_cast<uint64_t>(int_val);
        if (type == Type::Bool) return bool_val ? 1 : 0;
        return def;
    }
    bool as_bool(bool def = false) const {
        if (type == Type::Bool) return bool_val;
        if (type == Type::Int) return int_val != 0;
        if (type == Type::UInt) return uint_val != 0;
        return def;
    }
    double as_real(double def = 0.0) const {
        if (type == Type::Real) return real_val;
        if (type == Type::Int) return static_cast<double>(int_val);
        if (type == Type::UInt) return static_cast<double>(uint_val);
        return def;
    }
};

Bytes bplist_encode(const PlistValue& root);
std::optional<PlistValue> bplist_decode(const uint8_t* data, size_t len);
inline std::optional<PlistValue> bplist_decode(const Bytes& b) {
    return bplist_decode(b.data(), b.size());
}

} // namespace carplay
