#include "stream_connection.h"

#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

namespace aum {

// Small enough that a saturated link blocks send() quickly, which stalls the encoder and drops frames before
// encoding instead of letting stale frames queue up in front of the phone.
static constexpr int kSendBufferBytes = 512 * 1024;
static constexpr int kPendingLinks = 8;
// The first byte of every address that means this PC itself.
static constexpr std::uint32_t kLoopbackNet = 127;
// Nothing a page sends comes near this: frame statistics, pongs, its hello.
static constexpr std::size_t kLargestWebSocketMessageBytes = 1024 * 1024;
static constexpr std::size_t kLargestScreenNoteBytes = 400;
static constexpr std::size_t kCloseCodeBytes = 2;

StreamConnection::StreamConnection(SOCKET socket, StreamFraming framing)
    : socket_(socket), framing_(framing), webSocket_([this](void* target, std::size_t size) { return ReadExactly(target, size); }, kLargestWebSocketMessageBytes) {
    const BOOL noDelay = TRUE;
    setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&kSendBufferBytes), sizeof(kSendBufferBytes));
}

StreamConnection::~StreamConnection() {
    Close();
}

void StreamConnection::Close() {
    const SOCKET socket = socket_;
    socket_ = INVALID_SOCKET;
    if (socket != INVALID_SOCKET) {
        shutdown(socket, SD_BOTH);
        closesocket(socket);
    }
}

SOCKET StreamConnection::Release() {
    const SOCKET socket = socket_;
    socket_ = INVALID_SOCKET;
    return socket;
}

void StreamConnection::SetReadTimeout(int milliseconds) {
    const DWORD timeout = static_cast<DWORD>(milliseconds);
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
}

bool StreamConnection::Send(PacketType type, std::uint8_t flags, std::uint64_t timestamp, const void* data, std::uint32_t size) {
    PacketHeader header{};
    header.type = static_cast<std::uint8_t>(type);
    header.flags = flags;
    header.length = size;
    header.timestamp = timestamp;

    // One send for the frame's header, the packet's header and its payload, so that no other thread's packet lands in between.
    std::uint8_t frame[kMaxFrameHeaderBytes];
    WSABUF buffers[3];
    DWORD count = 0;
    DWORD total = 0;
    const auto add = [&](const void* bytes, std::size_t length) {
        buffers[count].buf = const_cast<char*>(static_cast<const char*>(bytes));
        buffers[count].len = static_cast<ULONG>(length);
        total += buffers[count++].len;
    };
    if (framing_ == StreamFraming::WebSocket) {
        add(frame, WriteFrameHeader(WebSocketOpcode::Binary, sizeof(header) + size, frame));
    }
    add(&header, sizeof(header));
    if (size > 0) {
        add(data, size);
    }

    const std::lock_guard lock(sendMutex_);
    DWORD sent = 0;
    if (WSASend(socket_, buffers, count, &sent, 0, nullptr, nullptr) != 0) {
        return false;
    }
    return sent == total;
}

bool StreamConnection::SendControl(WebSocketOpcode opcode, const std::uint8_t* data, std::size_t size) {
    std::uint8_t frame[kMaxFrameHeaderBytes];
    WSABUF buffers[2];
    buffers[0].buf = reinterpret_cast<char*>(frame);
    buffers[0].len = static_cast<ULONG>(WriteFrameHeader(opcode, size, frame));
    buffers[1].buf = const_cast<char*>(reinterpret_cast<const char*>(data));
    buffers[1].len = static_cast<ULONG>(size);

    const std::lock_guard lock(sendMutex_);
    DWORD sent = 0;
    return WSASend(socket_, buffers, size > 0 ? 2 : 1, &sent, 0, nullptr, nullptr) == 0;
}

bool StreamConnection::SendText(PacketType type, std::string_view text) {
    return Send(type, 0, 0, text.data(), static_cast<std::uint32_t>(text.size()));
}

bool StreamConnection::ReadExactly(void* target, std::size_t size) {
    auto* cursor = static_cast<char*>(target);
    std::size_t remaining = size;
    while (remaining > 0) {
        const int received = recv(socket_, cursor, static_cast<int>(remaining), 0);
        if (received <= 0) {
            return false;
        }
        cursor += received;
        remaining -= static_cast<std::size_t>(received);
    }
    return true;
}

bool StreamConnection::ReadFromWebSocket(Packet& packet, std::uint32_t maxPayloadBytes) {
    WebSocketMessage message;
    while (webSocket_.Next(message)) {
        switch (message.opcode) {
        case WebSocketOpcode::Binary: {
            PacketHeader header{};
            if (message.payload.size() < sizeof(header)) {
                return false;
            }
            std::memcpy(&header, message.payload.data(), sizeof(header));
            if (header.length != message.payload.size() - sizeof(header) || header.length > maxPayloadBytes) {
                return false;
            }
            packet.type = static_cast<PacketType>(header.type);
            packet.flags = header.flags;
            packet.timestamp = header.timestamp;
            packet.payload.assign(message.payload.begin() + sizeof(header), message.payload.end());
            return true;
        }
        case WebSocketOpcode::Text: {
            const std::lock_guard lock(noteMutex_);
            screenNote_.assign(message.payload.begin(), message.payload.begin() + std::min(message.payload.size(), kLargestScreenNoteBytes));
            break;
        }
        case WebSocketOpcode::Ping:
            SendControl(WebSocketOpcode::Pong, message.payload.data(), message.payload.size());
            break;
        case WebSocketOpcode::Close:
            // The browser waits for its close code to come back before it lets go of the connection.
            SendControl(WebSocketOpcode::Close, message.payload.data(), std::min(message.payload.size(), kCloseCodeBytes));
            return false;
        default:
            break;
        }
    }
    return false;
}

std::string StreamConnection::TakeScreenNote() {
    const std::lock_guard lock(noteMutex_);
    return std::exchange(screenNote_, {});
}

bool StreamConnection::Read(Packet& packet, std::uint32_t maxPayloadBytes) {
    if (framing_ == StreamFraming::WebSocket) {
        return ReadFromWebSocket(packet, maxPayloadBytes);
    }
    PacketHeader header{};
    if (!ReadExactly(&header, sizeof(header)) || header.length > maxPayloadBytes) {
        return false;
    }
    packet.type = static_cast<PacketType>(header.type);
    packet.flags = header.flags;
    packet.timestamp = header.timestamp;
    packet.payload.resize(header.length);
    return header.length == 0 || ReadExactly(packet.payload.data(), header.length);
}

StreamListener::StreamListener(std::uint16_t port, ListenOn where) {
    socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET) {
        throw std::runtime_error("socket failed");
    }
    // Without it another program on this PC could bind the same port more narrowly and take the links meant for this one.
    const BOOL exclusive = TRUE;
    setsockopt(socket_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(where == ListenOn::Network ? INADDR_ANY : INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(socket_, kPendingLinks) != 0) {
        closesocket(socket_);
        throw std::runtime_error("cannot listen on port " + std::to_string(port) + ": is aum-agent or another companion already running?");
    }
}

StreamListener::~StreamListener() {
    closesocket(socket_);
}

std::optional<AcceptedLink> StreamListener::Accept(int timeoutMs) {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(socket_, &readable);
    timeval timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    if (select(0, &readable, nullptr, nullptr, &timeout) <= 0) {
        return std::nullopt;
    }
    sockaddr_in peer{};
    int peerSize = sizeof(peer);
    const SOCKET accepted = accept(socket_, reinterpret_cast<sockaddr*>(&peer), &peerSize);
    if (accepted == INVALID_SOCKET) {
        return std::nullopt;
    }
    char text[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &peer.sin_addr, text, sizeof(text));
    // Nothing from outside arrives with such a source address.
    return AcceptedLink{accepted, text, (ntohl(peer.sin_addr.s_addr) >> 24) == kLoopbackNet};
}

}  // namespace aum
