#include "airplay/rtsp.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace carplay {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const char* default_status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 500: return "Internal Server Error";
        default:  return "OK";
    }
}

} // namespace

std::vector<RtspRequest> rtsp_parse_messages(Bytes& buf) {
    std::vector<RtspRequest> out;
    size_t offset = 0;
    while (offset < buf.size()) {
        // Find \r\n\r\n
        size_t hdr_end = std::string::npos;
        for (size_t i = offset; i + 4 <= buf.size(); ++i) {
            if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
                hdr_end = i;
                break;
            }
        }
        if (hdr_end == std::string::npos) break;

        std::string hdr_text(reinterpret_cast<const char*>(buf.data() + offset), hdr_end - offset);
        size_t body_start = hdr_end + 4;

        RtspRequest req;
        size_t line_start = 0;
        bool first_line = true;
        while (line_start <= hdr_text.size()) {
            size_t crlf = hdr_text.find("\r\n", line_start);
            std::string line = (crlf == std::string::npos)
                ? hdr_text.substr(line_start)
                : hdr_text.substr(line_start, crlf - line_start);
            if (first_line) {
                first_line = false;
                size_t sp1 = line.find(' ');
                if (sp1 != std::string::npos) {
                    req.method = line.substr(0, sp1);
                    size_t sp2 = line.find(' ', sp1 + 1);
                    if (sp2 != std::string::npos) {
                        req.path = line.substr(sp1 + 1, sp2 - sp1 - 1);
                        req.protocol = line.substr(sp2 + 1);
                    } else {
                        req.path = line.substr(sp1 + 1);
                    }
                } else {
                    req.method = line;
                }
            } else {
                size_t col = line.find(':');
                if (col != std::string::npos) {
                    req.headers[to_lower(trim(line.substr(0, col)))] = trim(line.substr(col + 1));
                }
            }
            if (crlf == std::string::npos) break;
            line_start = crlf + 2;
        }

        size_t clen = 0;
        auto it = req.headers.find("content-length");
        if (it != req.headers.end()) {
            long v = std::strtol(it->second.c_str(), nullptr, 10);
            if (v > 0) clen = static_cast<size_t>(v);
        }
        if (body_start + clen > buf.size()) break;

        req.body.assign(buf.begin() + body_start, buf.begin() + body_start + clen);
        out.push_back(std::move(req));
        offset = body_start + clen;
    }

    if (offset > 0) {
        buf.erase(buf.begin(), buf.begin() + offset);
    }
    return out;
}

Bytes rtsp_build_response(const RtspRequest& req, const RtspResponse& resp) {
    std::ostringstream os;
    const std::string& proto = resp.protocol.empty() ? req.protocol : resp.protocol;
    const char* stxt = resp.status_text.empty() ? default_status_text(resp.status) : resp.status_text.c_str();
    os << proto << " " << resp.status << " " << stxt << "\r\n";
    for (const auto& kv : resp.headers) {
        os << kv.first << ": " << kv.second << "\r\n";
    }
    auto cseq = req.headers.find("cseq");
    if (cseq != req.headers.end() && resp.headers.find("CSeq") == resp.headers.end()) {
        os << "CSeq: " << cseq->second << "\r\n";
    }
    os << "Content-Length: " << resp.body.size() << "\r\n\r\n";
    std::string head = os.str();
    Bytes out(head.begin(), head.end());
    append_bytes(out, resp.body);
    return out;
}

Bytes rtsp_build_request(const std::string& method, const std::string& path,
                         int cseq, const std::string& content_type, const Bytes& body) {
    std::ostringstream os;
    os << method << " " << path << " RTSP/1.0\r\n"
       << "CSeq: " << cseq << "\r\n";
    if (!content_type.empty()) {
        os << "Content-Type: " << content_type << "\r\n";
    }
    os << "Content-Length: " << body.size() << "\r\n\r\n";
    std::string head = os.str();
    Bytes out(head.begin(), head.end());
    append_bytes(out, body);
    return out;
}

} // namespace carplay
