#pragma once

#include "websocket.h"

#include "../shared/stream_protocol.h"

#include <winsock2.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aum {

struct Packet {
    PacketType type{};
    std::uint8_t flags = 0;
    std::uint64_t timestamp = 0;
    std::vector<std::uint8_t> payload;
};

// How packets travel on a link.
enum class StreamFraming : std::uint32_t {
    Packets,    // one after another, as the app reads them
    WebSocket,  // each in a binary message of its own, which is all a browser page can speak
};

class StreamConnection {
public:
    explicit StreamConnection(SOCKET socket, StreamFraming framing = StreamFraming::Packets);
    ~StreamConnection();

    StreamConnection(const StreamConnection&) = delete;
    StreamConnection& operator=(const StreamConnection&) = delete;

    // Thread safe; returns false once the link is gone.
    bool Send(PacketType type, std::uint8_t flags, std::uint64_t timestamp, const void* data, std::uint32_t size);
    // The key=value packets: Start, Welcome, Goodbye.
    bool SendText(PacketType type, std::string_view text);
    // False once the link is gone, when the read timeout passed, or when the packet claims more than maxPayloadBytes.
    bool Read(Packet& packet, std::uint32_t maxPayloadBytes = kMaxPayloadBytes);
    // 0 waits for ever, which a stream wants; a link whose other end is still a stranger gets a limit.
    void SetReadTimeout(int milliseconds);
    void Close();
    // Gives the socket up without closing it, for handing the link to another process.
    SOCKET Release();

    StreamFraming Framing() const { return framing_; }
    // What a browser page last said about itself in a text message, such as its own frame counts, handed out once.
    // Read() keeps it aside, because it is no packet.
    std::string TakeScreenNote();

    static constexpr std::uint32_t kMaxPayloadBytes = 64 * 1024 * 1024;

private:
    bool ReadExactly(void* target, std::size_t size);
    bool ReadFromWebSocket(Packet& packet, std::uint32_t maxPayloadBytes);
    bool SendControl(WebSocketOpcode opcode, const std::uint8_t* data, std::size_t size);

    SOCKET socket_;
    StreamFraming framing_;
    std::mutex sendMutex_;
    WebSocketReader webSocket_;
    std::mutex noteMutex_;
    std::string screenNote_;
};

enum class ListenOn {
    ThisPcOnly,  // adb's tunnel and programs on this PC
    Network,     // also screens that dial in from the network
};

struct AcceptedLink {
    SOCKET socket;
    std::string peer;
    // Through adb's tunnel or from a program on this PC, as opposed to from the network.
    bool fromThisPc;
};

class StreamListener {
public:
    StreamListener(std::uint16_t port, ListenOn where);
    ~StreamListener();

    StreamListener(const StreamListener&) = delete;
    StreamListener& operator=(const StreamListener&) = delete;

    std::optional<AcceptedLink> Accept(int timeoutMs);

private:
    SOCKET socket_;
};

}  // namespace aum
