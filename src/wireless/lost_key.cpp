#include "wireless/lost_key.h"

#include "common/log.h"

#include <fstream>
#include <memory>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace carplay::wireless {

namespace {
constexpr uint64_t kWaitMs = 1600; // bsa_server's log is up to a second late, btd's is not
constexpr off_t kMaxRead = 512 * 1024;

off_t size_of(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
}

std::string since(const std::string& path, off_t mark) {
    const off_t size = size_of(path);
    if (size < 0) return {};
    off_t from = mark < 0 || size < mark ? 0 : mark; // a new file was begun
    if (size - from > kMaxRead) from = size - kMaxRead;
    std::ifstream in(path, std::ios::binary);
    in.seekg(from);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}
} // namespace

bool btd_says_key_missing(const std::string& btd_log, const std::string& id) {
    std::istringstream in(btd_log);
    for (std::string line; std::getline(in, line);) {
        if (line.find("KEY_MISSING") != std::string::npos && line.find('"' + id + '"') != std::string::npos) return true;
    }
    return false;
}

bool bsa_says_key_missing(const std::string& bsa_log) {
    return bsa_log.find("Reason : 0x06") != std::string::npos;
}

LostKeyCheck LostKeyCheck::car(const std::string& log_dir) {
    struct Marks { off_t btd = -1, bsa = -1; };
    const auto marks = std::make_shared<Marks>();
    const std::string btd = log_dir + "/btd/current", bsa = log_dir + "/bsa_server/current";
    LostKeyCheck c;
    c.mark = [=] { *marks = {size_of(btd), size_of(bsa)}; };
    c.lost = [=](const std::array<uint8_t, 6>& phone, const std::function<bool()>& cancelled) {
        const std::string id = hex_encode(phone.data(), phone.size());
        const uint64_t start = now_ms();
        while (size_of(btd) >= 0 || size_of(bsa) >= 0) {
            // Nobody else calls phones while we do: what bsa_server says is about ours.
            if (btd_says_key_missing(since(btd, marks->btd), id) || bsa_says_key_missing(since(bsa, marks->bsa))) return true;
            if (now_ms() - start >= kWaitMs || (cancelled && cancelled())) break;
            ::usleep(100000);
        }
        return false;
    };
    return c;
}

} // namespace carplay::wireless
