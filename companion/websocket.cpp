#include "websocket.h"

#include "digest.h"

#include <algorithm>
#include <utility>

namespace aum {

// RFC 6455 section 1.3: the server appends this to the client's key before hashing it.
static constexpr std::string_view kAcceptGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
static constexpr std::size_t kKeyLength = 24;
static constexpr std::string_view kKeyPadding = "==";

static constexpr std::size_t kBaseHeaderBytes = 2;
static constexpr std::size_t kMaskBytes = 4;
static constexpr std::uint8_t kFinalBit = 0x80;
static constexpr std::uint8_t kReservedBits = 0x70;
static constexpr std::uint8_t kOpcodeBits = 0x0F;
static constexpr std::uint8_t kControlOpcodeBit = 0x08;
static constexpr std::uint8_t kMaskBit = 0x80;
static constexpr std::uint8_t kLengthBits = 0x7F;
static constexpr std::uint8_t kLength16Marker = 126;
static constexpr std::uint8_t kLength64Marker = 127;
static constexpr std::uint64_t kMaxLength7 = 125;
static constexpr std::uint64_t kMaxLength16 = 0xFFFF;
static constexpr std::uint64_t kLength64TopBit = std::uint64_t{1} << 63;
static constexpr std::size_t kLength16Bytes = 2;
static constexpr std::size_t kLength64Bytes = 8;

static bool IsBase64Digit(char character) {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '+' ||
           character == '/';
}

static bool IsKnownOpcode(std::uint8_t opcode) {
    switch (static_cast<WebSocketOpcode>(opcode)) {
    case WebSocketOpcode::Continuation:
    case WebSocketOpcode::Text:
    case WebSocketOpcode::Binary:
    case WebSocketOpcode::Close:
    case WebSocketOpcode::Ping:
    case WebSocketOpcode::Pong:
        return true;
    }
    return false;
}

static bool IsControl(WebSocketOpcode opcode) {
    return (static_cast<std::uint8_t>(opcode) & kControlOpcodeBit) != 0;
}

static std::uint64_t ReadBigEndian(const std::uint8_t* bytes, std::size_t count) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < count; ++index) {
        value = value << 8 | bytes[index];
    }
    return value;
}

static void WriteBigEndian(std::uint64_t value, std::uint8_t* bytes, std::size_t count) {
    for (std::size_t index = count; index > 0; --index) {
        bytes[index - 1] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

std::string WebSocketAcceptKey(std::string_view clientKey) {
    std::string keyed(clientKey);
    keyed += kAcceptGuid;
    return ToBase64(Sha1(AsBytes(keyed)));
}

bool IsWebSocketKey(std::string_view key) {
    return key.size() == kKeyLength && key.ends_with(kKeyPadding) && std::ranges::all_of(key.substr(0, kKeyLength - kKeyPadding.size()), IsBase64Digit);
}

std::size_t WriteFrameHeader(WebSocketOpcode opcode, std::uint64_t payloadBytes, std::uint8_t header[kMaxFrameHeaderBytes]) {
    header[0] = static_cast<std::uint8_t>(kFinalBit | static_cast<std::uint8_t>(opcode));
    if (payloadBytes <= kMaxLength7) {
        header[1] = static_cast<std::uint8_t>(payloadBytes);
        return kBaseHeaderBytes;
    }
    const bool fitsIn16 = payloadBytes <= kMaxLength16;
    const std::size_t lengthBytes = fitsIn16 ? kLength16Bytes : kLength64Bytes;
    header[1] = fitsIn16 ? kLength16Marker : kLength64Marker;
    WriteBigEndian(payloadBytes, header + kBaseHeaderBytes, lengthBytes);
    return kBaseHeaderBytes + lengthBytes;
}

WebSocketReader::WebSocketReader(ReadExactly read, std::size_t maxMessageBytes) : read_(std::move(read)), maxMessageBytes_(maxMessageBytes) {}

bool WebSocketReader::Next(WebSocketMessage& message) {
    if (failed_ || !ReadMessage(message)) {
        failed_ = true;
        partial_.clear();
        return false;
    }
    return true;
}

bool WebSocketReader::ReadMessage(WebSocketMessage& message) {
    for (;;) {
        Frame frame;
        if (!ReadFrameHeader(frame)) {
            return false;
        }
        if (IsControl(frame.opcode)) {
            message.opcode = frame.opcode;
            message.payload.resize(static_cast<std::size_t>(frame.length));
            return ReadPayload(frame, message.payload.data());
        }
        if (frame.opcode == WebSocketOpcode::Continuation) {
            if (!openOpcode_) {
                return false;
            }
        } else {
            if (openOpcode_) {
                return false;
            }
            openOpcode_ = frame.opcode;
        }
        // Before anything is allocated or read, so a hostile length costs nothing.
        if (frame.length > maxMessageBytes_ - partial_.size()) {
            return false;
        }
        const std::size_t start = partial_.size();
        partial_.resize(start + static_cast<std::size_t>(frame.length));
        if (!ReadPayload(frame, partial_.data() + start)) {
            return false;
        }
        if (frame.final) {
            message.opcode = *openOpcode_;
            message.payload = std::move(partial_);
            partial_.clear();
            openOpcode_.reset();
            return true;
        }
    }
}

bool WebSocketReader::ReadFrameHeader(Frame& frame) {
    std::uint8_t start[kBaseHeaderBytes];
    if (!read_(start, sizeof(start))) {
        return false;
    }
    const auto opcode = static_cast<std::uint8_t>(start[0] & kOpcodeBits);
    if ((start[0] & kReservedBits) != 0 || (start[1] & kMaskBit) == 0 || !IsKnownOpcode(opcode)) {
        return false;
    }
    frame.final = (start[0] & kFinalBit) != 0;
    frame.opcode = static_cast<WebSocketOpcode>(opcode);
    const auto shortLength = static_cast<std::uint8_t>(start[1] & kLengthBits);
    if (IsControl(frame.opcode) && (!frame.final || shortLength > kMaxLength7)) {
        return false;
    }

    std::uint8_t extended[kLength64Bytes];
    if (shortLength == kLength16Marker) {
        if (!read_(extended, kLength16Bytes)) {
            return false;
        }
        frame.length = ReadBigEndian(extended, kLength16Bytes);
        return frame.length > kMaxLength7;
    }
    if (shortLength == kLength64Marker) {
        if (!read_(extended, kLength64Bytes)) {
            return false;
        }
        frame.length = ReadBigEndian(extended, kLength64Bytes);
        return (frame.length & kLength64TopBit) == 0 && frame.length > kMaxLength16;
    }
    frame.length = shortLength;
    return true;
}

bool WebSocketReader::ReadPayload(const Frame& frame, std::uint8_t* target) {
    std::uint8_t mask[kMaskBytes];
    if (!read_(mask, sizeof(mask))) {
        return false;
    }
    const auto size = static_cast<std::size_t>(frame.length);
    if (size > 0 && !read_(target, size)) {
        return false;
    }
    for (std::size_t index = 0; index < size; ++index) {
        target[index] = static_cast<std::uint8_t>(target[index] ^ mask[index % kMaskBytes]);
    }
    return true;
}

}  // namespace aum
