#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aum {

// RFC 6455, server side only.
enum class WebSocketOpcode : std::uint8_t { Continuation = 0x0, Text = 0x1, Binary = 0x2, Close = 0x8, Ping = 0x9, Pong = 0xA };

// The Sec-WebSocket-Accept value for a client's Sec-WebSocket-Key.
std::string WebSocketAcceptKey(std::string_view clientKey);
// Whether a Sec-WebSocket-Key has the shape the RFC asks for: 16 bytes in base64, so 24 characters ending in "==".
bool IsWebSocketKey(std::string_view key);

inline constexpr std::size_t kMaxFrameHeaderBytes = 10;
// Writes the header of one whole, unmasked frame, which is what a server sends, and returns the header's length.
std::size_t WriteFrameHeader(WebSocketOpcode opcode, std::uint64_t payloadBytes, std::uint8_t header[kMaxFrameHeaderBytes]);

struct WebSocketMessage {
    WebSocketOpcode opcode{};   // Text or Binary for data; Close, Ping or Pong for control
    std::vector<std::uint8_t> payload;
};

// Reads whole messages from a client. It reads exactly the bytes of the frames it returns, so the socket can change hands between
// two messages, and it never writes: answering a Ping or a Close is its caller's job.
class WebSocketReader {
public:
    // Fills `target` with exactly `size` bytes, or returns false when the stream ended first.
    using ReadExactly = std::function<bool(void* target, std::size_t size)>;
    WebSocketReader(ReadExactly read, std::size_t maxMessageBytes);

    // A control frame comes back as soon as it arrives, even between the fragments of a data message, which then continues on a
    // later call. False when the stream ended or the client broke the protocol, and from then on.
    bool Next(WebSocketMessage& message);

private:
    struct Frame {
        bool final = false;
        WebSocketOpcode opcode{};
        std::uint64_t length = 0;
    };

    bool ReadMessage(WebSocketMessage& message);
    bool ReadFrameHeader(Frame& frame);
    bool ReadPayload(const Frame& frame, std::uint8_t* target);

    ReadExactly read_;
    std::size_t maxMessageBytes_;
    bool failed_ = false;
    std::optional<WebSocketOpcode> openOpcode_;   // of the fragmented data message still being joined
    std::vector<std::uint8_t> partial_;
};

}  // namespace aum
