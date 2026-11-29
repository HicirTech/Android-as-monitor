#pragma once

#include "stream_connection.h"

#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace aum {

// What a session needs to carry on from where the listener stopped.
struct HandedLink {
    SOCKET socket = INVALID_SOCKET;
    StreamFraming framing = StreamFraming::Packets;
    std::string hello;
    // Signalled when the PC's user ends the session.
    HANDLE stopEvent = nullptr;
};

// The companion that sits next to the running program: sessions are always its `session` command, whoever listens.
std::filesystem::path SessionProgram();

// One session in a process of its own. A crash in it then unplugs the monitor, because the driver sees its pipe close, and leaves
// the listener standing; and the listener holds no GPU while no screen is connected.
class SessionProcess {
public:
    // Starts `program session <options>` and hands it the link; what it prints goes to `log`. On success the link is the
    // session's and the caller's socket is closed. When this throws, the link is still the caller's.
    SessionProcess(const std::filesystem::path& program, SOCKET link, StreamFraming framing, const std::string& hello,
                   const std::vector<std::wstring>& options, const std::filesystem::path& log);
    // Ends the session at once if it still runs.
    ~SessionProcess();

    SessionProcess(const SessionProcess&) = delete;
    SessionProcess& operator=(const SessionProcess&) = delete;

    // Asks the session to end as its user would have it: it says goodbye to the screen and unplugs the monitor.
    void Stop();
    // Ends it at once, for a screen whose place another takes: that screen then just sees its link close.
    void Kill();
    bool WaitForEnd(DWORD milliseconds) const;
    DWORD ExitCode() const;

private:
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    HANDLE stopEvent_ = nullptr;
};

// The session's side: the link its listener handed over on standard input.
HandedLink ReceiveHandedLink();

}  // namespace aum
