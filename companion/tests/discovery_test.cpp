#include "../discovery.h"

#include "../key_values.h"
#include "loopback_link.h"

#include <windows.h>

#include <cstdio>
#include <string>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr DWORD kReplyWaitMs = 2000;
static constexpr DWORD kNoReplyWaitMs = 300;

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-discovery-test-" + std::to_string(GetCurrentProcessId()));
}

static std::uint16_t FreeUdpPort() {
    const SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    int length = sizeof(address);
    getsockname(probe, reinterpret_cast<sockaddr*>(&address), &length);
    closesocket(probe);
    return ntohs(address.sin_port);
}

// Sends one datagram to the responder and returns its answer, or nothing when none came in time.
static std::string Ask(std::uint16_t port, const std::string& datagram, DWORD waitMs) {
    const SOCKET screen = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    setsockopt(screen, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&waitMs), sizeof(waitMs));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    sendto(screen, datagram.data(), static_cast<int>(datagram.size()), 0, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    char reply[512];
    const int received = recv(screen, reply, sizeof(reply), 0);
    closesocket(screen);
    return received > 0 ? std::string(reply, static_cast<std::size_t>(received)) : std::string{};
}

static void TheReplySaysWhereToDial() {
    const std::string reply = FindReply("DESK\nTOP", "0011223344556677", 27183);
    Check(reply.rfind(kFindReply, 0) == 0, "it starts with the line a screen looks for");
    const auto fields = ParseKeyValues(reply.substr(std::string(kFindReply).size()));
    Check(ValueOr(fields, "pc") == "DESK TOP" && ValueOr(fields, "pcId") == "0011223344556677" && ValueOr(fields, "port") == "27183",
          "then the PC's name on one line, its id and its port");
}

static void OnlyAFindRequestIsOne() {
    Check(IsFindRequest(kFindRequest), "the agreed request is one");
    Check(!IsFindRequest("aum-find 2\n") && !IsFindRequest("aum-find 1") && !IsFindRequest("") && !IsFindRequest(std::string(kFindRequest) + "x"), "nothing else is");
}

static void AScreenThatAsksIsAnswered() {
    const std::uint16_t port = FreeUdpPort();
    const std::string reply = FindReply("DESK", "0011223344556677", 27183);
    {
        FindResponder responder(port, ListenOn::ThisPcOnly, reply);
        Check(Ask(port, "who is there?", kNoReplyWaitMs).empty(), "what is no request gets no answer");
        Check(Ask(port, std::string(4096, 'x'), kNoReplyWaitMs).empty(), "nor does a datagram larger than any request");
        Check(Ask(port, kFindRequest, kReplyWaitMs) == reply, "a request is answered with this PC's reply");
        Check(Ask(port, kFindRequest, kReplyWaitMs) == reply, "and so is the next one");
    }
    Check(Ask(port, kFindRequest, kNoReplyWaitMs).empty(), "once the responder is gone, nothing answers");
}

static void ThePcKeepsItsId() {
    const std::filesystem::path folder = ScratchRoot() / "id";
    const std::string id = PcId(folder);
    Check(id.size() == 16 && id.find_first_not_of("0123456789abcdef") == std::string::npos, "an id is 16 hex digits: " + id);
    Check(PcId(folder) == id, "the same on every start");
    Check(PcId(ScratchRoot() / "other") != id, "and another PC's differs");
    Check(!PcName().empty(), "the PC has a name to show");
}

int main() {
    StartWinsockOrExit();
    TheReplySaysWhereToDial();
    OnlyAFindRequestIsOne();
    AScreenThatAsksIsAnswered();
    ThePcKeepsItsId();
    std::filesystem::remove_all(ScratchRoot());
    std::printf(failures == 0 ? "discovery tests passed\n" : "%d discovery checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
