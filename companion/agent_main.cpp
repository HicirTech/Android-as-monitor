#include "agent.h"
#include "autostart.h"
#include "command_line.h"
#include "commands.h"
#include "tray.h"
#include "win_error.h"

#include <winsock2.h>
#include <shellapi.h>

#include <ctime>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr const wchar_t* kInstanceMutex = L"Local\\AndroidUsbMonitor.Agent";
constexpr std::uintmax_t kMostLogBytes = 1024 * 1024;
constexpr const wchar_t* kAlreadyRunning =
    L"Android USB Monitor already runs. Its icon is in the notification area at the right end of the taskbar, "
    L"perhaps behind the ^ arrow; click it for the menu.";

// Every agent event as a line with its time, written from whichever of the agent's threads tells it.
class EventLog {
public:
    explicit EventLog(std::filesystem::path file) : file_(std::move(file)) {}

    void Write(const std::string& text) {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char time[24];
        std::strftime(time, sizeof(time), "%Y-%m-%d %H:%M:%S", &local);

        const std::lock_guard lock(mutex_);
        std::error_code missing;
        const std::uintmax_t size = std::filesystem::file_size(file_, missing);
        const bool full = !missing && size > kMostLogBytes;
        std::ofstream log(file_, std::ios::binary | (full ? std::ios::trunc : std::ios::app));
        log << time << ' ' << text << '\n';
    }

private:
    std::filesystem::path file_;
    std::mutex mutex_;
};

struct HandleCloser {
    void operator()(HANDLE handle) const {
        CloseHandle(handle);
    }
};

struct ArgvFreer {
    void operator()(wchar_t** argv) const {
        LocalFree(argv);
    }
};

void ShowError(const std::wstring& text) {
    MessageBoxW(nullptr, text.c_str(), aum::kProductName, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

int Run(HINSTANCE instance, int argc, wchar_t** argv) {
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        throw std::runtime_error("WSAStartup failed");
    }
    const aum::Options options(argc, argv, 1);
    const aum::AgentSettings settings = aum::AgentSettingsFrom(options);
    EventLog log(settings.stateFolder / L"agent.log");

    // Declared before the agent, so that it outlives the agent's threads, which post to it until the agent is gone.
    aum::Tray tray(instance, {aum::AutostartCommand(aum::RunningProgram(), std::vector<std::wstring>(argv + 1, argv + argc)), settings.stateFolder / L"logs"});
    aum::Agent agent(settings, [&](const aum::AgentEvent& event) {
        log.Write(event.text);
        tray.Post(event);
    });
    log.Write(agent.Name() + " takes screens on port " + std::to_string(settings.port) + (settings.listenOn == aum::ListenOn::Network ? " from the network" : " from this PC only"));
    tray.Show(agent);

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    log.Write("quit from the tray");
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const std::unique_ptr<void, HandleCloser> instanceMutex(CreateMutexW(nullptr, TRUE, kInstanceMutex));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, kAlreadyRunning, aum::kProductName, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return 0;
    }

    int argc = 0;
    const std::unique_ptr<wchar_t*, ArgvFreer> argv(CommandLineToArgvW(GetCommandLineW(), &argc));
    if (!argv) {
        ShowError(L"cannot read this program's command line");
        return 1;
    }
    try {
        return Run(instance, argc, argv.get());
    } catch (const std::exception& error) {
        ShowError(aum::Widen(error.what()));
        return 1;
    }
}
