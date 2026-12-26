#pragma once

#include <atomic>
#include <cstdint>

// The part of the car that tests/fake_bsa.cpp plays: bsa_server as seen through libbsa.so.
struct FakeBsa {
    std::atomic<uint64_t> server{0}; // which one is running; 0 = none. A connection to another one is dead
    std::atomic<bool> refuses{false};
    std::atomic<bool> answers{true}; // to a request for its address
    std::atomic<int> ring_ms{20};    // until a call is reported unanswered
    std::atomic<int> opens{0}, refused{0}, closes{0};
    std::atomic<int> calls{0};       // to phones
    std::atomic<int> dead_calls{0};  // made over a dead connection
    std::atomic<int> listens{0};     // for pairing
};
