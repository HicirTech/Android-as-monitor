#include "access_code.h"
#include "agent.h"
#include "commands.h"
#include "win_error.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

namespace aum {

namespace {

// How often a session started by the listener reports, when the user did not say: often enough to read back what happened,
// rare enough that a monitor left on for a day does not fill the disk.
constexpr const wchar_t* kQuietReportSeconds = L"10";

HANDLE stopEvent = nullptr;

BOOL WINAPI OnConsoleControl(DWORD) {
    SetEvent(stopEvent);
    return TRUE;
}

void PrintWithTime(const std::string& text) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char time[16];
    std::strftime(time, sizeof(time), "%H:%M:%S", &local);
    std::printf("%s %s\n", time, text.c_str());
    std::fflush(stdout);
}

ScreenList ScreensOf(const Options& options) {
    return ScreenList(StateFolderFor(options) / L"screens.txt");
}

std::string Counted(std::size_t count, const char* one, const char* many) {
    return std::to_string(count) + " " + (count == 1 ? one : many);
}

std::string AllowListSummary(const BrowserAllowList& list) {
    std::string summary = std::string(kBrowserAllowFile) + ", which holds " + Counted(list.hardwareAddresses.size(), "hardware address", "hardware addresses") +
                          " and " + Counted(list.proxies.size(), "proxy", "proxies");
    if (!list.unreadable.empty()) {
        summary += "; " + Counted(list.unreadable.size(), "line in it could not be read", "lines in it could not be read");
    }
    return summary;
}

}  // namespace

std::filesystem::path StateFolderFor(const Options& options) {
    const std::wstring chosen = options.Text(L"state-folder");
    return chosen.empty() ? StateFolder() : std::filesystem::path(chosen);
}

AgentSettings AgentSettingsFrom(const Options& options) {
    const std::wstring listen = options.Text(L"listen", L"network");
    if (listen != L"network" && listen != L"this-pc") {
        throw std::runtime_error("--listen is network or this-pc");
    }
    AgentSettings settings;
    settings.listenOn = listen == L"network" ? ListenOn::Network : ListenOn::ThisPcOnly;
    settings.stateFolder = StateFolderFor(options);
    settings.sessionProgram = SessionProgram();
    settings.sessionOptions = options.Without({L"listen", L"state-folder", L"web", L"web-folder"});
    const std::wstring web = options.Text(L"web", L"on");
    if (web != L"on" && web != L"off") {
        throw std::runtime_error("--web is on or off");
    }
    if (web == L"on") {
        // In the repository and in a release alike, the programs are in out\companion and the browser client in browser.
        const std::filesystem::path shipped = settings.sessionProgram.parent_path().parent_path().parent_path() / L"browser";
        const std::wstring chosen = options.Text(L"web-folder");
        if (!chosen.empty()) {
            settings.webFolder = chosen;
        } else if (std::filesystem::exists(shipped / L"index.html")) {
            settings.webFolder = shipped;
        }
    }
    if (options.Text(L"report-seconds").empty()) {
        settings.sessionOptions.insert(settings.sessionOptions.end(), {L"--report-seconds", kQuietReportSeconds});
    }
    return settings;
}

int RunServe(const Options& options) {
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleControl, TRUE);

    const AgentSettings settings = AgentSettingsFrom(options);
    Agent agent(settings, [](const AgentEvent& event) { PrintWithTime(event.text); });
    const std::size_t paired = agent.Screens().Read().size();
    PrintWithTime(agent.Name() + " takes screens on port " + std::to_string(settings.port) +
                  (settings.listenOn == ListenOn::Network ? " from the network" : " from this PC only") + "; " + std::to_string(paired) +
                  (paired == 1 ? " pairing code is known. " : " pairing codes are known. ") +
                  (settings.webFolder.empty() ? "No browser client was found, so pages cannot be screens. "
                                              : "Browser pages are served on port " + std::to_string(settings.webPort) + " and let in by " + AllowListSummary(agent.AllowedBrowsers()) + ". ") +
                  "Ctrl+C stops it");
    WaitForSingleObject(stopEvent, INFINITE);
    return 0;
}

int RunPair(const Options& options) {
    const std::wstring code = options.Text(L"code");
    if (code.empty()) {
        throw std::runtime_error("give the code the screen shows: aum-companion pair --code k7mq-x2hd-9vwa-3bnp");
    }
    ScreensOf(options).Add(Narrow(code));
    std::puts("that screen is let in from now on; it connects by itself within a few seconds if its app is open");
    return 0;
}

int RunScreens(const Options& options) {
    ScreenList list = ScreensOf(options);
    const std::vector<PairedScreen> screens = list.Read();
    const std::string forget = Narrow(options.Text(L"forget"));
    if (forget.empty()) {
        if (screens.empty()) {
            std::puts("no screen is paired; a screen shows its code when it finds this PC, and `aum-companion pair --code <code>` lets it in");
        }
        for (const PairedScreen& screen : screens) {
            std::printf("%-24s added %s%s\n", ScreenLabel(screen).c_str(), screen.added.c_str(), screen.deviceId.empty() ? ", waits for its screen to connect" : "");
        }
        return 0;
    }

    // By its name, or by the start of its code, which is what the list shows for a code no screen has claimed yet.
    std::vector<PairedScreen> meant;
    std::copy_if(screens.begin(), screens.end(), std::back_inserter(meant), [&](const PairedScreen& screen) {
        return screen.name == forget || screen.code.rfind(NormalizeCode(forget), 0) == 0;
    });
    if (meant.size() != 1) {
        throw std::runtime_error(meant.empty() ? "no paired screen has that name or a code that starts so"
                                               : "more than one screen fits that: give the start of its code as `aum-companion screens` prints it");
    }
    list.Forget(meant[0].code);
    std::printf("%s is forgotten: it has to be paired again before it can connect\n", meant[0].name.empty() ? "that code" : meant[0].name.c_str());
    return 0;
}

}  // namespace aum
