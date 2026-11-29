#include "loopback_link.h"

#include <cstdio>
#include <string>
#include <thread>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr int kImpatientMs = 100;
static constexpr int kSilenceMs = 200;
static constexpr DWORD kPatientMs = 5000;
static constexpr std::uint8_t kFinalBit = 0x80;
static constexpr std::uint8_t kMaskBit = 0x80;
static constexpr std::size_t kLongestShortFrame = 125;

static void APacketArrivesWhole() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection pc(link.pc);
    StreamConnection screen(link.screen);
    constexpr std::uint64_t kTimestamp = 42;
    Check(pc.Send(PacketType::Ping, 0, kTimestamp, nullptr, 0), "the stream can send on an accepted link");
    Packet packet;
    Check(screen.Read(packet) && packet.type == PacketType::Ping && packet.timestamp == kTimestamp, "and the packet arrives whole");
    Check(pc.SendText(PacketType::Goodbye, "reason=busy\n") && screen.Read(packet) && packet.type == PacketType::Goodbye &&
              std::string(packet.payload.begin(), packet.payload.end()) == "reason=busy\n",
          "a text packet carries its text");
}

static void ALinkOnThisPcIsToldApartFromTheNetwork() {
    const std::uint16_t port = FreeLoopbackPort();
    StreamListener listener(port, ListenOn::Network);
    const SOCKET dialled = DialLoopback(port);
    const auto accepted = listener.Accept(5000);
    Check(accepted && accepted->fromThisPc && accepted->peer == "127.0.0.1", "a link from 127.0.0.1 counts as this PC, also on a listener open to the network");
    if (accepted) {
        closesocket(accepted->socket);
    }
    closesocket(dialled);
    Check(!listener.Accept(kImpatientMs), "waiting for a link ends when none comes");
}

static void OnlyOneListenerHoldsThePort() {
    const std::uint16_t port = FreeLoopbackPort();
    StreamListener first(port, ListenOn::Network);
    bool refused = false;
    try {
        StreamListener second(port, ListenOn::ThisPcOnly);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    Check(refused, "a second listener cannot take this PC's end of a port that one already holds");
}

static void AStrangerCannotMakeThePcReadForEver() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection pc(link.pc);
    StreamConnection screen(link.screen);
    pc.SetReadTimeout(kSilenceMs);
    Packet packet;
    Check(!pc.Read(packet), "a read with a timeout ends when nothing arrives");

    const LoopbackLink second = MakeLoopbackLink();
    StreamConnection secondPc(second.pc);
    StreamConnection secondScreen(second.screen);
    constexpr std::uint32_t kLimit = 16;
    const std::string large(kLimit + 1, 'x');
    secondScreen.SendText(PacketType::Hello, large);
    Check(!secondPc.Read(packet, kLimit), "a packet that claims more than the limit is refused");
}

static void AReleasedLinkStaysOpen() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection screen(link.screen);
    SOCKET kept;
    {
        StreamConnection pc(link.pc);
        kept = pc.Release();
    }
    StreamConnection again(kept);
    Packet packet;
    Check(again.Send(PacketType::Ping, 0, 7, nullptr, 0) && screen.Read(packet) && packet.timestamp == 7, "a released socket outlives its connection object");
}

// A whole frame as a browser sends it, which is always masked.
static void SendFromBrowser(SOCKET browser, WebSocketOpcode opcode, const std::string& payload) {
    static constexpr std::uint8_t kMask[] = {0x37, 0xfa, 0x21, 0x3d};
    std::string frame;
    frame += static_cast<char>(kFinalBit | static_cast<std::uint8_t>(opcode));
    if (payload.size() > kLongestShortFrame) {
        throw std::runtime_error("this test only sends short frames");
    }
    frame += static_cast<char>(kMaskBit | payload.size());
    frame.append(reinterpret_cast<const char*>(kMask), sizeof(kMask));
    for (std::size_t index = 0; index < payload.size(); ++index) {
        frame += static_cast<char>(payload[index] ^ kMask[index % sizeof(kMask)]);
    }
    send(browser, frame.data(), static_cast<int>(frame.size()), 0);
}

// The next `size` bytes the browser's end receives, or fewer when the link ended or stayed silent.
static std::string ReceiveInBrowser(SOCKET browser, std::size_t size) {
    setsockopt(browser, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&kPatientMs), sizeof(kPatientMs));
    std::string bytes(size, '\0');
    std::size_t received = 0;
    while (received < size) {
        const int count = recv(browser, bytes.data() + received, static_cast<int>(size - received), 0);
        if (count <= 0) {
            break;
        }
        received += static_cast<std::size_t>(count);
    }
    bytes.resize(received);
    return bytes;
}

static std::string PacketBytes(PacketType type, std::uint64_t timestamp, const std::string& payload, std::uint32_t claimedLength) {
    PacketHeader header{};
    header.type = static_cast<std::uint8_t>(type);
    header.length = claimedLength;
    header.timestamp = timestamp;
    return std::string(reinterpret_cast<const char*>(&header), sizeof(header)) + payload;
}

static void APacketTravelsInsideOneWebSocketMessage() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection pc(link.pc, StreamFraming::WebSocket);
    Check(pc.Send(PacketType::Ping, 0, 42, nullptr, 0), "the PC sends a packet to a page");
    const std::string frame = ReceiveInBrowser(link.screen, 2 + sizeof(PacketHeader));
    Check(frame.size() == 2 + sizeof(PacketHeader) && static_cast<std::uint8_t>(frame[0]) == 0x82 && frame[1] == static_cast<char>(sizeof(PacketHeader)),
          "the page gets one whole, unmasked binary message of the packet's size");
    Check(frame.substr(2) == PacketBytes(PacketType::Ping, 42, {}, 0), "that holds the packet as any other link carries it");

    SendFromBrowser(link.screen, WebSocketOpcode::Binary, PacketBytes(PacketType::Pong, 42, "abc", 3));
    Packet packet;
    Check(pc.Read(packet) && packet.type == PacketType::Pong && packet.timestamp == 42 && std::string(packet.payload.begin(), packet.payload.end()) == "abc",
          "and a packet from the page comes out of its message");
    closesocket(link.screen);
}

static void WhatAPageSaysAboutItselfIsNoPacket() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection pc(link.pc, StreamFraming::WebSocket);
    SendFromBrowser(link.screen, WebSocketOpcode::Text, "{\"drawn\":60}");
    SendFromBrowser(link.screen, WebSocketOpcode::Ping, "hi");
    SendFromBrowser(link.screen, WebSocketOpcode::Binary, PacketBytes(PacketType::Ready, 0, {}, 0));
    Packet packet;
    Check(pc.Read(packet) && packet.type == PacketType::Ready, "a read skips the page's text and its ping, and returns the packet behind them");
    Check(pc.TakeScreenNote() == "{\"drawn\":60}" && pc.TakeScreenNote().empty(), "the text is kept aside and handed out once");
    Check(ReceiveInBrowser(link.screen, 4) == std::string("\x8A\x02hi", 4), "and the ping was answered with its own bytes");

    SendFromBrowser(link.screen, WebSocketOpcode::Close, std::string("\x03\xE8", 2));
    Check(!pc.Read(packet), "a close from the page ends the link");
    Check(ReceiveInBrowser(link.screen, 4) == std::string("\x88\x02\x03\xE8", 4), "after its close code was sent back, which a browser waits for");
    closesocket(link.screen);
}

static void AMessageThatIsNoWholePacketEndsTheLink() {
    const std::string wrong[] = {"short", PacketBytes(PacketType::Pong, 0, "abc", 10), PacketBytes(PacketType::Hello, 0, std::string(32, 'x'), 32)};
    constexpr std::uint32_t kLimit = 16;
    for (const std::string& message : wrong) {
        const LoopbackLink link = MakeLoopbackLink();
        StreamConnection pc(link.pc, StreamFraming::WebSocket);
        SendFromBrowser(link.screen, WebSocketOpcode::Binary, message);
        Packet packet;
        Check(!pc.Read(packet, kLimit), "a message of " + std::to_string(message.size()) + " bytes that is shorter than a header, disagrees with it, or is over the limit");
        closesocket(link.screen);
    }
}

int main() {
    StartWinsockOrExit();
    APacketArrivesWhole();
    APacketTravelsInsideOneWebSocketMessage();
    WhatAPageSaysAboutItselfIsNoPacket();
    AMessageThatIsNoWholePacketEndsTheLink();
    ALinkOnThisPcIsToldApartFromTheNetwork();
    OnlyOneListenerHoldsThePort();
    AStrangerCannotMakeThePcReadForEver();
    AReleasedLinkStaysOpen();
    std::printf(failures == 0 ? "stream connection tests passed\n" : "%d stream connection checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
