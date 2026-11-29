#pragma once

#include "../stream_connection.h"

#include <ws2tcpip.h>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>

// Both ends of one TCP link on this PC, for tests that play the screen against the PC's code.
struct LoopbackLink {
    SOCKET pc = INVALID_SOCKET;
    SOCKET screen = INVALID_SOCKET;
};

// A fixed number could clash with a companion that is streaming.
inline std::uint16_t FreeLoopbackPort() {
    const SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    int length = sizeof(address);
    getsockname(probe, reinterpret_cast<sockaddr*>(&address), &length);
    closesocket(probe);
    return ntohs(address.sin_port);
}

inline SOCKET DialLoopback(std::uint16_t port) {
    const SOCKET dialled = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (connect(dialled, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        closesocket(dialled);
        throw std::runtime_error("the test could not dial its own listener");
    }
    return dialled;
}

inline LoopbackLink MakeLoopbackLink() {
    const std::uint16_t port = FreeLoopbackPort();
    aum::StreamListener listener(port, aum::ListenOn::ThisPcOnly);
    LoopbackLink link;
    link.screen = DialLoopback(port);
    const auto accepted = listener.Accept(5000);
    if (!accepted) {
        throw std::runtime_error("the test's listener saw no link");
    }
    link.pc = accepted->socket;
    return link;
}

inline void StartWinsockOrExit() {
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        std::puts("WSAStartup failed");
        std::exit(1);
    }
}
