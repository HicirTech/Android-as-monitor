#pragma once

#include "stream_connection.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>

namespace aum {

// What a screen sends to find PCs. Anything else that arrives on the port gets no answer.
bool IsFindRequest(std::string_view datagram);

// This PC's answer: its name, an id that stays the same when its name or address changes, and the port screens dial.
std::string FindReply(std::string_view pcName, std::string_view pcId, std::uint16_t streamPort);

// The name screens show for this PC.
std::string PcName();

// What a screen knows this PC by even after its name or address changed. Made once and kept in the state folder.
std::string PcId(const std::filesystem::path& stateFolder);

// Answers screens that ask which PCs are here, for as long as it lives. A screen needs no address typed in, and finds the PC
// again after its address changed.
class FindResponder {
public:
    FindResponder(std::uint16_t port, ListenOn where, std::string reply);
    ~FindResponder();

    FindResponder(const FindResponder&) = delete;
    FindResponder& operator=(const FindResponder&) = delete;

private:
    void Run();

    SOCKET socket_;
    std::string reply_;
    std::thread thread_;
};

}  // namespace aum
