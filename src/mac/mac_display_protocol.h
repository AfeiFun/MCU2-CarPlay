#pragma once

// What the Mac app (mac/ in this repository) and carplayd say to each other. The Mac connects to the car.
// Keep in step with mac/Sources/CarDisplayCore/Protocol.swift.
//
// Every message: u32 payload length, u8 type, u8 flags, u16 zero; then the payload. Little endian.
// Pictures and sound are only ever sent by the Mac, touches only by the car.

#include <cstddef>
#include <cstdint>

namespace carplay::mac_proto {

constexpr uint16_t kPort = 47110;
constexpr uint16_t kVersion = 1;
constexpr uint32_t kMagic = 0x50444D54; // "TMDP"
constexpr size_t kHeaderLen = 8;
constexpr size_t kMaxPayload = 8 * 1024 * 1024;
constexpr uint8_t kFlagKeyframe = 1; // of VideoFrame

enum class Msg : uint8_t {
    // Mac -> car
    Hello = 0x01,       // u32 magic, u16 version, UTF-8 name of the Mac
    VideoConfig = 0x02, // u8 codec (0 = H.264, 1 = H.265), u8 zero, u16 width, u16 height, avcC / hvcC
    VideoFrame = 0x03,  // u32 sequence, NAL units with 4-byte big-endian lengths
    AudioStart = 0x04,  // u32 sample rate, u16 channels
    Audio = 0x05,       // interleaved s16le
    AudioStop = 0x06,
    Ping = 0x07,

    // car -> Mac
    Welcome = 0x81,         // u16 version, u16 width, u16 height, u16 fps, u16 width mm, u16 height mm
    FrameShown = 0x82,      // u32 sequence: decoded. The Mac only keeps a few frames under way.
    KeyframeRequest = 0x83,
    Touch = 0x84,           // u8 count, then per finger u8 id, u8 down, u16 x, u16 y (0..65535 of the picture);
                            // count 0 = the gesture is cancelled
    Bye = 0x85,             // u8 ByeReason, then the car closes
    Pong = 0x86,
};

enum class ByeReason : uint8_t {
    Stopped = 0, // the user left screen mirroring, or the car left Park
    Busy = 1,    // something else is on the screen
    Version = 2,
};

} // namespace carplay::mac_proto
