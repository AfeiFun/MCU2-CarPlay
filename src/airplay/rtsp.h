#pragma once

#include "common/bytes.h"

#include <map>
#include <string>
#include <vector>

namespace carplay {

struct RtspRequest {
    std::string method;
    std::string path;
    std::string protocol = "RTSP/1.0";
    std::map<std::string, std::string> headers; // lowercased keys
    Bytes body;
};

struct RtspResponse {
    std::string protocol; // empty -> echo request protocol
    int status = 200;
    std::string status_text;
    std::map<std::string, std::string> headers;
    Bytes body;
};

// Parses all complete RTSP/HTTP messages from `buf`, erasing consumed bytes from `buf`.
std::vector<RtspRequest> rtsp_parse_messages(Bytes& buf);

// Builds wire response echoing request protocol & CSeq.
Bytes rtsp_build_response(const RtspRequest& req, const RtspResponse& resp);

// Builds an outbound RTSP request (used on the event channel for commands/HID).
Bytes rtsp_build_request(const std::string& method, const std::string& path,
                         int cseq, const std::string& content_type, const Bytes& body);

} // namespace carplay
