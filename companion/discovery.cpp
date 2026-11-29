#include "discovery.h"

#include "access_code.h"
#include "digest.h"
#include "key_values.h"
#include "win_error.h"

#include <ws2tcpip.h>

#include <stdexcept>

namespace aum {

static constexpr int kLargestRequestBytes = 256;
static constexpr std::size_t kPcIdBytes = 8;

bool IsFindRequest(std::string_view datagram) {
    return datagram == kFindRequest;
}

std::string FindReply(std::string_view pcName, std::string_view pcId, std::uint16_t streamPort) {
    return std::string(kFindReply) + KeyValueLine("pc", pcName) + KeyValueLine("pcId", pcId) + KeyValueLine("port", std::to_string(streamPort));
}

std::string PcName() {
    wchar_t name[256];
    DWORD size = ARRAYSIZE(name);
    return GetComputerNameExW(ComputerNameDnsHostname, name, &size) && size > 0 ? Narrow(name) : "this PC";
}

std::string PcId(const std::filesystem::path& stateFolder) {
    return FirstLineOrCreate(stateFolder / L"pc-id.txt", [] {
        std::array<std::uint8_t, kPcIdBytes> random;
        FillRandom(random);
        return ToHex(random);
    });
}

FindResponder::FindResponder(std::uint16_t port, ListenOn where, std::string reply) : reply_(std::move(reply)) {
    socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_ == INVALID_SOCKET) {
        throw std::runtime_error("socket failed");
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(where == ListenOn::Network ? INADDR_ANY : INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        closesocket(socket_);
        throw std::runtime_error("cannot answer screens on UDP port " + std::to_string(port) + ": is aum-agent or another companion already running?");
    }
    thread_ = std::thread([this] { Run(); });
}

FindResponder::~FindResponder() {
    // Closing the socket is what ends the thread's wait for the next request.
    closesocket(socket_);
    thread_.join();
}

void FindResponder::Run() {
    char request[kLargestRequestBytes];
    for (;;) {
        sockaddr_in sender{};
        int senderSize = sizeof(sender);
        const int received = recvfrom(socket_, request, sizeof(request), 0, reinterpret_cast<sockaddr*>(&sender), &senderSize);
        if (received < 0) {
            const int error = WSAGetLastError();
            // A request longer than any real one, or the echo of an answer nobody was listening for, is no reason to stop answering.
            if (error == WSAEMSGSIZE || error == WSAECONNRESET) {
                continue;
            }
            return;
        }
        if (IsFindRequest({request, static_cast<std::size_t>(received)})) {
            sendto(socket_, reply_.data(), static_cast<int>(reply_.size()), 0, reinterpret_cast<const sockaddr*>(&sender), senderSize);
        }
    }
}

}  // namespace aum
