#pragma once

#include <cstdint>
#include <functional>

namespace carplay::wireless {

// Whether the car's Bluetooth service (bsa_server) can be used right now.
//
// The car stops it whenever it goes to sleep and starts a new one when it wakes up; it also resets its
// Bluetooth by itself, about 36 s after a failure. A connection to the old one is worthless then, and
// libbsa does not say so. So the service is recognized by the socket it listens on: gone = stopped,
// another one = started again. Right after its start the car's own Bluetooth program (btd) sets it up;
// we stay out of the way until that is done.
//
// All times are now_ms(), which stands still while the car sleeps. Not thread-safe, except server().
class BluetoothService {
public:
    enum class State { Down, Starting, Ready };
    struct Probe {
        std::function<uint64_t()> server; // identifies the running service; 0 = none. Asked often, any thread
        std::function<bool()> stack;      // btd has set it up
    };
    struct Timing {
        uint64_t error_ms = 45000; // not usable for so long: an error. Longer than the car's own reset takes
        uint64_t alone_ms = 10000; // btd is not seen for so long: go on without it
        uint64_t stack_ms = 500;   // between two looks at btd
        uint64_t gap_ms = 30000;   // nobody waited for so long: the next wait is a new one
    };

    BluetoothService(Probe probe, Timing timing);

    static Probe car(); // the real one

    uint64_t server() const { return probe_.server(); }
    State check(uint64_t now);

    // Called while it is needed but cannot be used, whatever the reason. True once that is an error.
    bool waiting(uint64_t now);
    void usable(uint64_t now); // ends the wait

private:
    const Probe probe_;
    const Timing timing_;
    uint64_t seen_ = 0;       // the service check() saw last
    uint64_t seen_since_ = 0;
    uint64_t next_look_ = 0;
    bool ready_ = false;
    bool down_logged_ = false;
    uint64_t since_ = 0, last_ = 0; // of the wait
    bool waits_ = false;
};

} // namespace carplay::wireless
