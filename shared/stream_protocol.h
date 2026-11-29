#pragma once

#include <cstddef>
#include <cstdint>

namespace aum {

// Screens dial the PC on this TCP port, and look for PCs by sending a datagram to it.
inline constexpr std::uint16_t kStreamPort = 27183;
// Browser pages are served on this one, and switch their connection to WebSocket on it. TLS belongs to the proxy in front.
inline constexpr std::uint16_t kWebPort = 27190;

// The phone's end of the adb tunnel is a Unix socket, not TCP. adbd leaves Nagle's algorithm on for a socket it accepts from
// `adb reverse tcp:`, so with sound and small frames on one link, frames wait for delayed ACKs and arrive in 40 ms bursts.
inline constexpr const char* kStreamSocketName = "android_usb_monitor";

// One connection carries picture, sound and control together, the way HDMI carries audio inside the video signal,
// so both share one link and one clock. Mirrored in android/.../Wire.kt and browser/wire.js.
enum class PacketType : std::uint8_t {
    Hello = 1,            // screen -> PC: key=value panel description; over the network also nonce= and proof=
    Start = 2,            // PC -> screen: key=value stream parameters
    Ready = 3,            // screen -> PC: decoder and audio track are running
    VideoFrame = 4,       // PC -> screen: timestamp = frame id, payload = Annex B access unit
    AudioPcm = 5,         // PC -> screen: timestamp = PC nanoseconds, payload = interleaved float32
    Ping = 6,             // PC -> screen: timestamp = PC nanoseconds
    Pong = 7,             // screen -> PC: timestamp = echoed PC nanoseconds, payload = screen nanoseconds (int64)
    FrameStats = 8,       // screen -> PC: timestamp = frame id, payload = FrameStatsPayload
    KeyframeRequest = 9,  // screen -> PC
    Challenge = 10,       // PC -> screen, first on a link from the network: payload = kChallengeBytes random bytes
    Welcome = 11,         // PC -> screen, answering a Hello it accepts: key=value pc=, pcId=, over the network also proof=
    Goodbye = 12,         // PC -> screen, before it closes the link: key=value reason=, pc= and detail=, and proof= as in a Welcome
    FrameArrived = 13,    // screen -> PC, at once, from a screen that shows frames some time after it has them: timestamp = frame id,
                          // payload = screen nanoseconds (int64). Its FrameStats for the frame follow when it has shown it.
};

inline constexpr std::uint8_t kFlagKeyframe = 0x01;

// A link from the network proves both ends before any picture crosses it. Each screen has its own pairing code, which it shows
// and its user types on the PC once. Neither end ever sends the code:
//   the screen's proof = HMAC-SHA256(code, "aum screen" + the PC's challenge + the screen's nonce), in its Hello
//   the PC's proof     = HMAC-SHA256(code, "aum pc" + the screen's nonce + the PC's challenge), in its Welcome
// The code is its 16 characters without dashes, in lower case. Nonce and proofs travel as lower-case hex.
// A PC that holds the code proves it in a Goodbye as well. A screen believes nothing else from a PC that has not proved itself:
// a goodbye without proof can only mean that this PC does not know the screen, whatever reason it gives.
// A link through adb or from the PC itself proves nothing: whoever can open one already has the PC.
inline constexpr std::size_t kChallengeBytes = 32;
inline constexpr const char* kScreenProofLabel = "aum screen";
inline constexpr const char* kPcProofLabel = "aum pc";

// Why the PC ends a link, as reason= in a Goodbye. The screen keeps trying after the first three, which can end without it,
// and waits for a tap after the last two.
inline constexpr const char* kGoodbyeUnpaired = "unpaired";  // the PC has no pairing code that fits this screen
inline constexpr const char* kGoodbyeBusy = "busy";          // another screen is the monitor; detail= names it, takeOver=true in a Hello moves it
inline constexpr const char* kGoodbyePaused = "paused";      // the PC takes no screens for now
inline constexpr const char* kGoodbyeStopped = "stopped";    // the PC's user ended the session
inline constexpr const char* kGoodbyeFailed = "failed";      // the monitor could not start or run; detail= says why

// How a screen finds PCs: it sends kFindRequest to the broadcast address of each of its networks, and every PC that hears it
// answers the sender with kFindReply followed by key=value lines pc=, pcId= and port=.
inline constexpr const char* kFindRequest = "aum-find 1\n";
inline constexpr const char* kFindReply = "aum-here 1\n";

#pragma pack(push, 1)
struct PacketHeader {
    std::uint8_t type;
    std::uint8_t flags;
    std::uint16_t reserved;
    std::uint32_t length;
    std::uint64_t timestamp;
};

struct FrameStatsPayload {
    std::int64_t receivedNs;
    std::int64_t queuedNs;
    std::int64_t decodedNs;  // 0 when the screen dropped the frame without decoding it, as when its decoder had fallen behind.
    std::int64_t presentNs;  // The vsync the phone gave this frame, or 0 when it skipped the frame to keep latency down.
};
#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 16);
static_assert(sizeof(FrameStatsPayload) == 32);

}  // namespace aum
