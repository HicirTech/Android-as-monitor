#include "../websocket.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

using ByteList = std::vector<std::uint8_t>;

static constexpr std::size_t kRoomyMessageBytes = 1 << 20;
static constexpr std::uint8_t kRfcMask[] = {0x37, 0xfa, 0x21, 0x3d};
static constexpr std::uint8_t kFinalText = 0x81;
static constexpr std::uint8_t kFinalBinary = 0x82;
static constexpr std::uint8_t kOpenText = 0x01;
static constexpr std::uint8_t kOpenBinary = 0x02;
static constexpr std::uint8_t kFinalContinuation = 0x80;
static constexpr std::uint8_t kFinalPing = 0x89;
static constexpr std::uint8_t kFinalClose = 0x88;

// What a socket would hold: the reader takes bytes from the front, and the test sees how far it got.
class Source {
public:
    explicit Source(ByteList bytes) : bytes_(std::move(bytes)) {}

    WebSocketReader Reader(std::size_t maxMessageBytes = kRoomyMessageBytes) {
        return WebSocketReader(
            [this](void* target, std::size_t size) {
                if (size > bytes_.size() - position_) {
                    position_ = bytes_.size();
                    return false;
                }
                std::memcpy(target, bytes_.data() + position_, size);
                position_ += size;
                return true;
            },
            maxMessageBytes);
    }

    std::size_t Position() const {
        return position_;
    }

private:
    ByteList bytes_;
    std::size_t position_ = 0;
};

static ByteList BytesOf(std::string_view text) {
    return ByteList(text.begin(), text.end());
}

static ByteList Join(std::initializer_list<ByteList> parts) {
    ByteList joined;
    for (const ByteList& part : parts) {
        joined.insert(joined.end(), part.begin(), part.end());
    }
    return joined;
}

// One frame as a browser sends it, in the shortest length form, masked with the RFC's example mask.
static ByteList MaskedFrame(std::uint8_t first, const ByteList& payload) {
    ByteList frame{first};
    const std::uint64_t size = payload.size();
    if (size <= 125) {
        frame.push_back(static_cast<std::uint8_t>(0x80 | size));
    } else if (size <= 0xFFFF) {
        frame.insert(frame.end(), {0x80 | 126, static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size)});
    } else {
        frame.push_back(0x80 | 127);
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<std::uint8_t>(size >> shift));
        }
    }
    frame.insert(frame.end(), std::begin(kRfcMask), std::end(kRfcMask));
    for (std::size_t index = 0; index < payload.size(); ++index) {
        frame.push_back(static_cast<std::uint8_t>(payload[index] ^ kRfcMask[index % 4]));
    }
    return frame;
}

static ByteList Pattern(std::size_t size) {
    ByteList bytes(size);
    for (std::size_t index = 0; index < size; ++index) {
        bytes[index] = static_cast<std::uint8_t>(index);
    }
    return bytes;
}

static bool IsMessage(const WebSocketMessage& message, WebSocketOpcode opcode, const ByteList& payload) {
    return message.opcode == opcode && message.payload == payload;
}

static void TheAcceptKeyIsTheRfcsExample() {
    Check(WebSocketAcceptKey("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "the RFC's key gives the RFC's accept value");
    Check(IsWebSocketKey("dGhlIHNhbXBsZSBub25jZQ=="), "the RFC's key has the right shape");
    Check(!IsWebSocketKey("dGhlIHNhbXBsZSBub25jZQ=") && !IsWebSocketKey("dGhlIHNhbXBsZSBub25jZQ===") && !IsWebSocketKey(""), "a wrong length is refused");
    Check(!IsWebSocketKey("dGhlIHNhbXBsZSBub25jZQAA") && !IsWebSocketKey("dGhlIHNhbXBsZSBub2=jZQ=="), "so is padding that is missing or in the middle");
    Check(!IsWebSocketKey("dGhlIHNhbXBsZSBub25j*Q==") && !IsWebSocketKey("dGhlIHNhbXBsZSBub25j Q=="), "and a character base64 does not have");
}

static void FrameHeadersUseTheShortestLengthForm() {
    const std::pair<std::uint64_t, ByteList> cases[] = {
        {0, {0x82, 0x00}},
        {125, {0x82, 0x7D}},
        {126, {0x82, 0x7E, 0x00, 0x7E}},
        {65535, {0x82, 0x7E, 0xFF, 0xFF}},
        {65536, {0x82, 0x7F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00}},
    };
    for (const auto& [size, expected] : cases) {
        std::uint8_t header[kMaxFrameHeaderBytes];
        const std::size_t length = WriteFrameHeader(WebSocketOpcode::Binary, size, header);
        Check(ByteList(header, header + length) == expected, "the header of a " + std::to_string(size) + " byte frame");
    }
    std::uint8_t header[kMaxFrameHeaderBytes];
    Check(WriteFrameHeader(WebSocketOpcode::Close, 2, header) == 2 && header[0] == 0x88 && header[1] == 0x02, "a final Close frame, unmasked");
}

static void ReadsTheRfcsSingleMaskedTextFrame() {
    Source source({0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58});
    WebSocketReader reader = source.Reader();
    WebSocketMessage message;
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Text, BytesOf("Hello")), "the RFC's masked frame is \"Hello\"");
    Check(!reader.Next(message), "and then the stream has ended");
}

static void JoinsTheFragmentsOfAMessage() {
    Source source(Join({MaskedFrame(kOpenText, BytesOf("Hel")), MaskedFrame(kFinalContinuation, BytesOf("lo"))}));
    WebSocketReader reader = source.Reader();
    WebSocketMessage message;
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Text, BytesOf("Hello")), "two fragments come back as one message");
}

static void HandsBackAPingBetweenFragmentsFirst() {
    Source source(Join({MaskedFrame(kOpenText, BytesOf("Hel")), MaskedFrame(kFinalPing, BytesOf("are you there")), MaskedFrame(kFinalContinuation, BytesOf("lo"))}));
    WebSocketReader reader = source.Reader();
    WebSocketMessage message;
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Ping, BytesOf("are you there")), "the Ping comes back as soon as it arrives");
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Text, BytesOf("Hello")), "and the data message still arrives whole");
}

static void ReadsTheLongerLengthForms() {
    const ByteList medium = Pattern(256);
    const ByteList large = Pattern(65536);
    const ByteList mediumFrame = MaskedFrame(kFinalBinary, medium);
    const ByteList largeFrame = MaskedFrame(kFinalBinary, large);
    Check(mediumFrame[1] == 0xFE && largeFrame[1] == 0xFF, "the frames use the 16-bit and the 64-bit length forms");
    Source source(Join({mediumFrame, largeFrame}));
    WebSocketReader reader = source.Reader();
    WebSocketMessage message;
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Binary, medium), "a 256 byte message");
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Binary, large), "a 65536 byte message");
}

static void ReadsACloseFrameWithItsStatus() {
    const ByteList payload = {0x03, 0xE8, 'b', 'y', 'e'};
    Source source(MaskedFrame(kFinalClose, payload));
    WebSocketReader reader = source.Reader();
    WebSocketMessage message;
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Close, payload), "a Close frame keeps its status code 1000 and reason");
}

static void ConsumesExactlyTheFramesItReturned() {
    const ByteList first = MaskedFrame(kFinalText, BytesOf("Hello"));
    Source source(Join({first, MaskedFrame(kFinalBinary, {1, 2, 3})}));
    WebSocketReader reader = source.Reader();
    WebSocketMessage message;
    Check(reader.Next(message) && source.Position() == first.size(), "after one message the next one is still unread");
    Check(reader.Next(message) && IsMessage(message, WebSocketOpcode::Binary, {1, 2, 3}), "and whoever reads next gets it whole");
}

static void RefusesEveryProtocolError() {
    const ByteList mask(std::begin(kRfcMask), std::end(kRfcMask));
    struct Case {
        const char* what;
        ByteList bytes;
        std::size_t maxMessageBytes = kRoomyMessageBytes;
    };
    const Case cases[] = {
        {"a frame without the mask bit", {0x81, 0x05, 'H', 'e', 'l', 'l', 'o'}},
        {"a reserved bit", MaskedFrame(0xC1, BytesOf("Hello"))},
        {"an unknown opcode", MaskedFrame(0x83, {})},
        {"a fragmented control frame", MaskedFrame(0x09, {})},
        {"a control frame over 125 bytes", MaskedFrame(kFinalPing, ByteList(126))},
        {"a continuation with no message to continue", MaskedFrame(kFinalContinuation, BytesOf("lo"))},
        {"a new data frame inside a fragmented message", Join({MaskedFrame(kOpenText, BytesOf("Hel")), MaskedFrame(kFinalText, BytesOf("lo"))})},
        {"the 16-bit form for less than 126 bytes", Join({{0x82, 0xFE, 0x00, 0x7D}, mask, ByteList(125)})},
        {"the 64-bit form for less than 65536 bytes", Join({{0x82, 0xFF, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF}, mask})},
        {"a 64-bit length with its top bit set", Join({{0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0}, mask})},
        {"a message whose fragments pass the limit", Join({MaskedFrame(kOpenBinary, ByteList(60)), MaskedFrame(kFinalContinuation, ByteList(60))}), 100},
    };
    for (const Case& refused : cases) {
        Source source(Join({refused.bytes, MaskedFrame(kFinalText, BytesOf("Hello"))}));
        WebSocketReader reader = source.Reader(refused.maxMessageBytes);
        WebSocketMessage message;
        const bool first = reader.Next(message);
        Check(!first, std::string("refuses ") + refused.what);
        Check(!reader.Next(message), std::string("and stays refused after ") + refused.what);
    }

    Source cut({0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f});
    WebSocketReader reader = cut.Reader();
    WebSocketMessage message;
    Check(!reader.Next(message), "a stream that ends inside a frame gives no message");
}

static void RefusesAnOversizedLengthWithoutReadingIt() {
    const ByteList huge = {0x82, 0xFF, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
    Source hugeSource(Join({huge, ByteList(kRfcMask, kRfcMask + 4)}));
    WebSocketReader hugeReader = hugeSource.Reader();
    WebSocketMessage message;
    Check(!hugeReader.Next(message) && hugeSource.Position() == huge.size(), "4 GiB is refused before its mask and payload are read");

    const ByteList medium = MaskedFrame(kFinalBinary, Pattern(256));
    Source mediumSource(medium);
    WebSocketReader mediumReader = mediumSource.Reader(255);
    Check(!mediumReader.Next(message) && mediumSource.Position() == 4, "one byte over a small limit is refused the same way");
}

int main() {
    TheAcceptKeyIsTheRfcsExample();
    FrameHeadersUseTheShortestLengthForm();
    ReadsTheRfcsSingleMaskedTextFrame();
    JoinsTheFragmentsOfAMessage();
    HandsBackAPingBetweenFragmentsFirst();
    ReadsTheLongerLengthForms();
    ReadsACloseFrameWithItsStatus();
    ConsumesExactlyTheFramesItReturned();
    RefusesEveryProtocolError();
    RefusesAnOversizedLengthWithoutReadingIt();
    std::printf(failures == 0 ? "websocket tests passed\n" : "%d websocket checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
