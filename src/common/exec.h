#pragma once

#include <cstddef>
#include <string>

namespace carplay {

// Runs a shell command and returns what it printed, cut off after `max`. The command has to limit its
// own run time (`timeout 3 ...`). Never pass on text that a phone or the network chose.
std::string run_output(const std::string& command, size_t max = 16384);

} // namespace carplay
