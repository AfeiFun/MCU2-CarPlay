#pragma once

#include "common/bplist.h"

#include <optional>
#include <string>

namespace carplay {

std::string plist_xml_encode(const PlistValue& root);
std::optional<PlistValue> plist_xml_decode(const std::string& xml);

} // namespace carplay
