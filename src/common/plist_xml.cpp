#include "common/plist_xml.h"

#include <cctype>
#include <cstdlib>
#include <sstream>

namespace carplay {

namespace {

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string xml_unescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (s.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (s.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (s.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (s.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

void write_value(std::ostringstream& os, const PlistValue& v) {
    switch (v.type) {
        case PlistValue::Type::Bool:
            os << (v.bool_val ? "<true/>" : "<false/>");
            break;
        case PlistValue::Type::Int:
            os << "<integer>" << v.int_val << "</integer>";
            break;
        case PlistValue::Type::UInt:
            os << "<integer>" << v.uint_val << "</integer>";
            break;
        case PlistValue::Type::Real:
            os << "<real>" << v.real_val << "</real>";
            break;
        case PlistValue::Type::String:
            os << "<string>" << xml_escape(v.str_val) << "</string>";
            break;
        case PlistValue::Type::Data:
            os << "<data>" << base64_encode(v.data_val.data(), v.data_val.size()) << "</data>";
            break;
        case PlistValue::Type::Array:
            os << "<array>";
            for (const auto& elem : v.array_val) write_value(os, elem);
            os << "</array>";
            break;
        case PlistValue::Type::Dict:
            os << "<dict>";
            for (const auto& kv : v.dict_val) {
                os << "<key>" << xml_escape(kv.first) << "</key>";
                write_value(os, kv.second);
            }
            os << "</dict>";
            break;
        case PlistValue::Type::Null:
            os << "<string></string>";
            break;
    }
}

struct XmlCursor {
    const std::string& s;
    size_t pos = 0;

    void skip_ws() {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
    }

    bool skip_prolog() {
        while (pos < s.size()) {
            skip_ws();
            if (pos + 2 <= s.size() && s[pos] == '<' && (s[pos + 1] == '?' || s[pos + 1] == '!')) {
                if (s.compare(pos, 4, "<!--") == 0) {
                    size_t end = s.find("-->", pos + 4);
                    if (end == std::string::npos) return false;
                    pos = end + 3;
                } else {
                    size_t end = s.find('>', pos + 2);
                    if (end == std::string::npos) return false;
                    pos = end + 1;
                }
            } else {
                break;
            }
        }
        return true;
    }

    bool read_tag(std::string& name, bool& closing, bool& self_closing) {
        if (!skip_prolog()) return false;
        skip_ws();
        if (pos >= s.size() || s[pos] != '<') return false;
        size_t end = s.find('>', pos + 1);
        if (end == std::string::npos) return false;
        std::string inner = s.substr(pos + 1, end - pos - 1);
        pos = end + 1;
        closing = (!inner.empty() && inner[0] == '/');
        self_closing = (!inner.empty() && inner.back() == '/');
        size_t start = closing ? 1 : 0;
        size_t stop = self_closing ? inner.size() - 1 : inner.size();
        while (start < stop && std::isspace(static_cast<unsigned char>(inner[start]))) ++start;
        size_t name_end = start;
        while (name_end < stop && !std::isspace(static_cast<unsigned char>(inner[name_end]))) ++name_end;
        name = inner.substr(start, name_end - start);
        return true;
    }

    std::optional<std::string> read_text_until_close(const std::string& expected_tag) {
        std::string close_tok = "</" + expected_tag + ">";
        size_t end = s.find(close_tok, pos);
        if (end == std::string::npos) return std::nullopt;
        std::string text = s.substr(pos, end - pos);
        pos = end + close_tok.size();
        return text;
    }
};

std::optional<PlistValue> parse_node(XmlCursor& cur, int depth) {
    if (depth > 32) return std::nullopt;
    std::string tag;
    bool closing = false, self_closing = false;
    if (!cur.read_tag(tag, closing, self_closing)) return std::nullopt;
    if (closing) return std::nullopt;

    if (tag == "plist") {
        auto inner = parse_node(cur, depth + 1);
        if (!inner) return std::nullopt;
        std::string end_tag;
        bool c2 = false, sc2 = false;
        cur.read_tag(end_tag, c2, sc2);
        return inner;
    }
    if (tag == "true") return PlistValue::make_bool(true);
    if (tag == "false") return PlistValue::make_bool(false);
    if (tag == "string") {
        if (self_closing) return PlistValue::make_string("");
        auto txt = cur.read_text_until_close("string");
        if (!txt) return std::nullopt;
        return PlistValue::make_string(xml_unescape(*txt));
    }
    if (tag == "integer") {
        if (self_closing) return PlistValue::make_int(0);
        auto txt = cur.read_text_until_close("integer");
        if (!txt) return std::nullopt;
        return PlistValue::make_int(std::strtoll(txt->c_str(), nullptr, 10));
    }
    if (tag == "real") {
        if (self_closing) return PlistValue::make_real(0.0);
        auto txt = cur.read_text_until_close("real");
        if (!txt) return std::nullopt;
        return PlistValue::make_real(std::strtod(txt->c_str(), nullptr));
    }
    if (tag == "data") {
        if (self_closing) return PlistValue::make_data({});
        auto txt = cur.read_text_until_close("data");
        if (!txt) return std::nullopt;
        return PlistValue::make_data(base64_decode(*txt));
    }
    if (tag == "date") {
        if (self_closing) return PlistValue::make_string("");
        auto txt = cur.read_text_until_close("date");
        if (!txt) return std::nullopt;
        return PlistValue::make_string(*txt);
    }
    if (tag == "array") {
        PlistValue arr = PlistValue::make_array();
        if (self_closing) return arr;
        while (true) {
            cur.skip_prolog();
            cur.skip_ws();
            if (cur.s.compare(cur.pos, 8, "</array>") == 0) {
                cur.pos += 8;
                return arr;
            }
            auto elem = parse_node(cur, depth + 1);
            if (!elem) return std::nullopt;
            arr.array_val.push_back(std::move(*elem));
        }
    }
    if (tag == "dict") {
        PlistValue dict = PlistValue::make_dict();
        if (self_closing) return dict;
        while (true) {
            cur.skip_prolog();
            cur.skip_ws();
            if (cur.s.compare(cur.pos, 7, "</dict>") == 0) {
                cur.pos += 7;
                return dict;
            }
            std::string ktag;
            bool kc = false, ksc = false;
            if (!cur.read_tag(ktag, kc, ksc) || kc || ktag != "key") return std::nullopt;
            std::string key;
            if (!ksc) {
                auto kt = cur.read_text_until_close("key");
                if (!kt) return std::nullopt;
                key = xml_unescape(*kt);
            }
            auto val = parse_node(cur, depth + 1);
            if (!val) return std::nullopt;
            dict.set(key, std::move(*val));
        }
    }
    return std::nullopt;
}

} // namespace

std::string plist_xml_encode(const PlistValue& root) {
    std::ostringstream os;
    os << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
       << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
       << "<plist version=\"1.0\">\n";
    write_value(os, root);
    os << "\n</plist>\n";
    return os.str();
}

std::optional<PlistValue> plist_xml_decode(const std::string& xml) {
    XmlCursor cur{xml, 0};
    return parse_node(cur, 0);
}

} // namespace carplay
