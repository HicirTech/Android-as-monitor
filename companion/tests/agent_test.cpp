#include "../agent.h"

#include "../key_values.h"
#include "loopback_link.h"

#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr int kPatientMs = 10000;
static constexpr DWORD kSessionWaitsMs = 30000;
static constexpr const char* kFailingModel = "Failing";
static constexpr const char* kSessionsOwnWords = "the display driver is not running";

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-agent-test-" + std::to_string(GetCurrentProcessId()));
}

static std::filesystem::path Self() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

// What this program does when the agent under test starts it as a session: it stands in for the companion, without a GPU or a
// driver. It answers with the screen's model, then ends as a real session does when it is stopped.
static int PlayTheSession() {
    const HandedLink handed = ReceiveHandedLink();
    StreamConnection link(handed.socket);
    const std::string model = ValueOr(ParseKeyValues(handed.hello), "model");
    if (model == kFailingModel) {
        std::fprintf(stderr, "error: %s\n", kSessionsOwnWords);
        return 1;
    }
    link.SendText(PacketType::Start, KeyValueLine("model", model));
    if (WaitForSingleObject(handed.stopEvent, kSessionWaitsMs) == WAIT_OBJECT_0) {
        SendGoodbye(link, "the session", kGoodbyeStopped);
    }
    return 0;
}

// The agent under test, with what it reported.
struct Pc {
    std::mutex mutex;
    std::vector<AgentEvent> events;
    std::uint16_t port = FreeLoopbackPort();
    std::unique_ptr<Agent> agent;

    explicit Pc(const char* name, const std::filesystem::path& sessionProgram = Self()) {
        AgentSettings settings;
        settings.port = port;
        settings.listenOn = ListenOn::ThisPcOnly;
        settings.stateFolder = ScratchRoot() / name;
        settings.sessionProgram = sessionProgram;
        agent = std::make_unique<Agent>(settings, [this](const AgentEvent& event) {
            const std::lock_guard lock(mutex);
            events.push_back(event);
        });
    }

    bool Reported(AgentEvent::Kind kind, const std::string& part) {
        for (int waited = 0; waited < kPatientMs; waited += 20) {
            {
                const std::lock_guard lock(mutex);
                for (const AgentEvent& event : events) {
                    if (event.kind == kind && event.text.find(part) != std::string::npos) {
                        return true;
                    }
                }
            }
            Sleep(20);
        }
        return false;
    }
};

// A screen on this PC: its link, opened with its hello already sent.
struct Screen {
    StreamConnection link;

    Screen(const Pc& pc, const std::string& deviceId, const std::string& model, bool takeOver = false) : link(DialLoopback(pc.port)) {
        link.SetReadTimeout(kPatientMs);
        link.SendText(PacketType::Hello, KeyValueLine("deviceId", deviceId) + KeyValueLine("model", model) + (takeOver ? KeyValueLine("takeOver", "true") : std::string{}));
    }

    // The next packet's type and fields, or type 0 when the link ended.
    std::pair<PacketType, std::map<std::string, std::string>> Next() {
        Packet packet;
        if (!link.Read(packet)) {
            return {PacketType{}, {}};
        }
        return {packet.type, ParseKeyValues(std::string(packet.payload.begin(), packet.payload.end()))};
    }

    bool IsWelcomedAndStreamsAs(const std::string& model) {
        const auto welcome = Next();
        const auto start = Next();
        return welcome.first == PacketType::Welcome && start.first == PacketType::Start && ValueOr(start.second, "model") == model;
    }

    bool LinkEnded() { return Next().first == PacketType{}; }
};

static void AScreenThatDialsBecomesTheMonitor() {
    Pc pc("dial");
    Screen tablet(pc, "a", "Tablet");
    const auto welcome = tablet.Next();
    Check(welcome.first == PacketType::Welcome && ValueOr(welcome.second, "pc") == pc.agent->Name(), "it is welcomed by name");
    const auto start = tablet.Next();
    Check(start.first == PacketType::Start && ValueOr(start.second, "model") == "Tablet", "and a session answers on the very link it dialled");
    Check(pc.agent->Status().showingOn == "Tablet", "the PC says which screen is the monitor");
    Check(pc.Reported(AgentEvent::Kind::ScreenConnected, "Tablet"), "and reported it");
}

static void TheMonitorMovesOnlyWhenAsked() {
    Pc pc("move");
    Screen tablet(pc, "a", "Tablet");
    Check(tablet.IsWelcomedAndStreamsAs("Tablet"), "the first screen is the monitor");

    Screen tv(pc, "b", "TV");
    const auto busy = tv.Next();
    Check(busy.first == PacketType::Goodbye && ValueOr(busy.second, "reason") == kGoodbyeBusy && ValueOr(busy.second, "detail") == "Tablet",
          "a second screen is told which screen the PC is showing on");
    Check(pc.agent->Status().showingOn == "Tablet", "and the first keeps the monitor");

    Screen tvAgain(pc, "b", "TV", true);
    Check(tvAgain.IsWelcomedAndStreamsAs("TV"), "once it asks to take over, it gets the monitor");
    Check(tablet.LinkEnded(), "and the first screen's link ends");
    Check(pc.agent->Status().showingOn == "TV" && pc.Reported(AgentEvent::Kind::Note, "Tablet made way"), "the PC reports the move, not a failure");
}

static void AScreenThatDialsAgainReplacesItsOwnOldLink() {
    Pc pc("again");
    Screen before(pc, "a", "Tablet");
    Check(before.IsWelcomedAndStreamsAs("Tablet"), "a screen is the monitor");
    Screen after(pc, "a", "Tablet");
    Check(after.IsWelcomedAndStreamsAs("Tablet"), "the same device dialling again is let in without asking to take over");
    Check(before.LinkEnded(), "because its old link is the one that goes");
}

static void StoppingTellsTheScreenAndFreesTheMonitor() {
    Pc pc("stop");
    Screen tablet(pc, "a", "Tablet");
    Check(tablet.IsWelcomedAndStreamsAs("Tablet"), "a screen is the monitor");
    pc.agent->StopSession();
    const auto goodbye = tablet.Next();
    Check(goodbye.first == PacketType::Goodbye && ValueOr(goodbye.second, "reason") == kGoodbyeStopped, "the screen is told that the PC's user stopped it");
    Check(pc.agent->Status().showingOn.empty() && pc.Reported(AgentEvent::Kind::ScreenLeft, "stopped on this PC"), "and the PC is free again");
}

static void APausedPcTakesNoScreens() {
    Pc pc("pause");
    Screen tablet(pc, "a", "Tablet");
    Check(tablet.IsWelcomedAndStreamsAs("Tablet"), "a screen is the monitor");
    pc.agent->SetPaused(true);
    Check(tablet.Next().first == PacketType::Goodbye && pc.agent->Status().paused && pc.agent->Status().showingOn.empty(), "pausing ends the session that runs");

    Screen refused(pc, "a", "Tablet");
    const auto paused = refused.Next();
    Check(paused.first == PacketType::Goodbye && ValueOr(paused.second, "reason") == kGoodbyePaused, "and a screen that dials meanwhile is told the PC is paused");

    pc.agent->SetPaused(false);
    Screen later(pc, "a", "Tablet");
    Check(later.IsWelcomedAndStreamsAs("Tablet"), "after the pause it is let in again");
}

static void ASessionThatFailsIsReportedInItsOwnWords() {
    Pc pc("fail");
    Screen screen(pc, "a", kFailingModel);
    Check(screen.Next().first == PacketType::Welcome && screen.LinkEnded(), "the screen's link ends when its session cannot run");
    Check(pc.Reported(AgentEvent::Kind::SessionFailed, kSessionsOwnWords), "and the PC reports what the session said was wrong");
    Check(pc.agent->Status().showingOn.empty(), "with no screen left as the monitor");

    Screen next(pc, "b", "Tablet");
    Check(next.IsWelcomedAndStreamsAs("Tablet"), "the next screen is served as if nothing had happened");
}

static void AMissingCompanionIsToldToTheScreen() {
    Pc pc("missing", ScratchRoot() / "no-such-companion.exe");
    Screen screen(pc, "a", "Tablet");
    Check(screen.Next().first == PacketType::Welcome, "the PC had accepted the screen");
    const auto goodbye = screen.Next();
    Check(goodbye.first == PacketType::Goodbye && ValueOr(goodbye.second, "reason") == kGoodbyeFailed && !ValueOr(goodbye.second, "detail").empty(),
          "then it says that the session could not start, and why");
    Check(pc.Reported(AgentEvent::Kind::SessionFailed, "Tablet"), "and reports it");
}

static void ThePcThatQuitsEndsItsSession() {
    auto pc = std::make_unique<Pc>("quit");
    Screen tablet(*pc, "a", "Tablet");
    Check(tablet.IsWelcomedAndStreamsAs("Tablet"), "a screen is the monitor");
    pc.reset();
    const auto goodbye = tablet.Next();
    Check(goodbye.first == PacketType::Goodbye && ValueOr(goodbye.second, "reason") == kGoodbyeStopped && tablet.LinkEnded(),
          "quitting stops the session the way its user would, so the screen waits for a tap instead of dialling a PC that is gone");
}

static void AServedPageComesWithAListThatLetsNoBrowserInYet() {
    AgentSettings settings;
    settings.listenOn = ListenOn::ThisPcOnly;
    settings.stateFolder = ScratchRoot() / "web";
    settings.sessionProgram = Self();
    settings.webFolder = ScratchRoot() / "browser";
    std::filesystem::create_directories(settings.webFolder);
    std::ofstream(settings.webFolder / "index.html") << "<!doctype html>\n";
    const auto start = [&settings] {
        settings.port = FreeLoopbackPort();
        settings.webPort = FreeLoopbackPort();
        return std::make_unique<Agent>(settings, [](const AgentEvent&) {});
    };
    const std::filesystem::path list = settings.stateFolder / "browser-allow.txt";

    auto agent = start();
    const BrowserAllowList made = agent->AllowedBrowsers();
    Check(std::filesystem::exists(list) && made.hardwareAddresses.empty() && made.proxies.empty() && made.unreadable.empty(),
          "the agent makes browser-allow.txt, with nothing in it but comments");
    std::ofstream(list, std::ios::binary) << "00-00-5E-00-53-01 the car\nproxy 192.0.2.10\n";
    const BrowserAllowList edited = agent->AllowedBrowsers();
    Check(edited.hardwareAddresses.size() == 1 && edited.proxies.size() == 1, "an address added while it runs counts at the next try");

    agent.reset();
    agent = start();
    Check(agent->AllowedBrowsers().hardwareAddresses.size() == 1, "and the next start leaves the owner's list as it is");
}

int wmain(int argc, wchar_t** argv) {
    StartWinsockOrExit();
    if (argc > 1 && std::wstring(argv[1]) == L"session") {
        return PlayTheSession();
    }
    AScreenThatDialsBecomesTheMonitor();
    TheMonitorMovesOnlyWhenAsked();
    AScreenThatDialsAgainReplacesItsOwnOldLink();
    StoppingTellsTheScreenAndFreesTheMonitor();
    APausedPcTakesNoScreens();
    ASessionThatFailsIsReportedInItsOwnWords();
    AMissingCompanionIsToldToTheScreen();
    ThePcThatQuitsEndsItsSession();
    AServedPageComesWithAListThatLetsNoBrowserInYet();
    std::error_code ignored;
    std::filesystem::remove_all(ScratchRoot(), ignored);
    std::printf(failures == 0 ? "agent tests passed\n" : "%d agent checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
