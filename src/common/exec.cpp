#include "common/exec.h"

#include <algorithm>
#include <cstdio>

namespace carplay {

std::string run_output(const std::string& command, size_t max) {
    std::string out;
    FILE* p = ::popen(command.c_str(), "re");
    if (!p) return out;
    char buf[1024];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0) {
        if (out.size() < max) out.append(buf, std::min(n, max - out.size()));
    }
    ::pclose(p);
    return out;
}

} // namespace carplay
