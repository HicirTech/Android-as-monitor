#include "../session_handoff.h"

#include "loopback_link.h"

#include <cstdio>
#include <fstream>
#include <string>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr DWORD kPatientMs = 10000;
static constexpr DWORD kChildWaitsMs = 20000;
static constexpr const char* kPrintedByTheSession = "the session printed this";
static constexpr int kStoppedExitCode = 7;

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-session-handoff-test-" + std::to_string(GetCurrentProcessId()));
}

static std::filesystem::path Self() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

static std::string Utf8(const std::wstring& wide) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string narrow(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), narrow.data(), size, nullptr, nullptr);
    return narrow;
}

// What this program does when the test starts it as a session: it answers on the handed link with everything it was given,
// then waits to be stopped.
static int PlayTheSession(int argc, wchar_t** argv) {
    const HandedLink handed = ReceiveHandedLink();
    StreamConnection link(handed.socket);
    Packet sentBeforeTheHandoff;
    if (!link.Read(sentBeforeTheHandoff)) {
        return 2;
    }
    std::string answer = handed.hello + "|" + std::to_string(sentBeforeTheHandoff.timestamp);
    for (int index = 2; index < argc; ++index) {
        answer += "|" + Utf8(argv[index]);
    }
    link.SendText(PacketType::Start, answer);
    std::puts(kPrintedByTheSession);
    std::fflush(stdout);
    return WaitForSingleObject(handed.stopEvent, kChildWaitsMs) == WAIT_OBJECT_0 ? kStoppedExitCode : 3;
}

static std::string ReadText(StreamConnection& screen) {
    screen.SetReadTimeout(static_cast<int>(kPatientMs));
    Packet packet;
    return screen.Read(packet) ? std::string(packet.payload.begin(), packet.payload.end()) : std::string("(the link ended)");
}

static void TheSessionCarriesOnWhereTheListenerStopped() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection screen(link.screen);
    // In flight when the link changes hands: the session must still get it.
    screen.Send(PacketType::Ping, 0, 42, nullptr, 0);
    const std::string largeHello = "model=SM-X920\n" + std::string(64 * 1024, 'x');
    const std::filesystem::path log = ScratchRoot() / "logs" / "session.log";

    SessionProcess session(Self(), link.pc, StreamFraming::Packets, largeHello, {L"--bitrate-mbps", L"150", L"--audio-endpoint", L"Speakers (\"High\" Definition)\\", L""}, log);
    const std::string answer = ReadText(screen);
    Check(answer == largeHello + "|42|--bitrate-mbps|150|--audio-endpoint|Speakers (\"High\" Definition)\\|",
          "the session has the hello, the bytes that were in flight, and its options exactly as given, on the very link the screen dialled");

    session.Stop();
    Check(session.WaitForEnd(kPatientMs) && session.ExitCode() == kStoppedExitCode, "asking it to stop reaches it, and it ends by itself");
    std::ifstream written(log);
    std::string line;
    std::getline(written, line);
    Check(line == kPrintedByTheSession, "what it printed is in its log");
}

static void AScreenThatIsReplacedLosesItsLinkAtOnce() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection screen(link.screen);
    screen.Send(PacketType::Ping, 0, 1, nullptr, 0);
    SessionProcess session(Self(), link.pc, StreamFraming::Packets, "model=TV\n", {}, ScratchRoot() / "logs" / "killed.log");
    ReadText(screen);
    session.Kill();
    Check(session.WaitForEnd(kPatientMs), "a killed session ends without being asked twice");
    Packet packet;
    Check(!screen.Read(packet), "and its screen sees the link close");
}

static void ASessionDoesNotOutliveItsListener() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection screen(link.screen);
    screen.Send(PacketType::Ping, 0, 1, nullptr, 0);
    {
        SessionProcess session(Self(), link.pc, StreamFraming::Packets, "model=TV\n", {}, ScratchRoot() / "logs" / "orphan.log");
        ReadText(screen);
    }
    Packet packet;
    screen.SetReadTimeout(static_cast<int>(kPatientMs));
    Check(!screen.Read(packet), "when the listener lets go of a session, the session ends and the link closes");
}

static void AProgramThatIsNotThereLeavesTheLinkWithTheListener() {
    const LoopbackLink link = MakeLoopbackLink();
    StreamConnection screen(link.screen);
    bool refused = false;
    try {
        SessionProcess session(ScratchRoot() / "no-such-companion.exe", link.pc, StreamFraming::Packets, "model=TV\n", {}, ScratchRoot() / "logs" / "missing.log");
    } catch (const std::runtime_error&) {
        refused = true;
    }
    Check(refused, "a companion that cannot be started is reported");
    StreamConnection pc(link.pc);
    Packet packet;
    Check(pc.SendText(PacketType::Goodbye, "reason=failed\n") && screen.Read(packet) && packet.type == PacketType::Goodbye, "and the listener can still tell the screen why");
}

int wmain(int argc, wchar_t** argv) {
    StartWinsockOrExit();
    if (argc > 1 && std::wstring(argv[1]) == L"session") {
        return PlayTheSession(argc, argv);
    }
    TheSessionCarriesOnWhereTheListenerStopped();
    AScreenThatIsReplacedLosesItsLinkAtOnce();
    ASessionDoesNotOutliveItsListener();
    AProgramThatIsNotThereLeavesTheLinkWithTheListener();
    std::filesystem::remove_all(ScratchRoot());
    std::printf(failures == 0 ? "session handoff tests passed\n" : "%d session handoff checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
