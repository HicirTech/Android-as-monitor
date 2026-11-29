#include "../autostart.h"

#include "../command_line.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

// Never the real Run key: a test must not make anything start with Windows.
static std::wstring ScratchKey() {
    return L"Software\\AndroidUsbMonitorTest-" + std::to_wstring(GetCurrentProcessId());
}

static std::vector<std::wstring> SplitLikeWindows(const std::wstring& command) {
    int count = 0;
    wchar_t** split = CommandLineToArgvW(command.c_str(), &count);
    std::vector<std::wstring> arguments(split, split + count);
    LocalFree(split);
    return arguments;
}

static void NothingStartsUntilTurnedOn() {
    Check(!ReadAutostart(ScratchKey()).has_value(), "off while the key does not even exist");
    TurnAutostartOff(ScratchKey());
    Check(!ReadAutostart(ScratchKey()).has_value(), "turning off what is off is no error");
}

static void TheCommandComesBackAsItWasStarted() {
    const std::wstring program = L"C:\\Program Files\\Android USB Monitor\\aum-agent.exe";
    const std::vector<std::wstring> arguments = {L"--listen", L"this-pc", L"--state-folder", L"C:\\Users\\me\\My State\\", L"--name", L"say \"hi\"", L"--empty", L""};
    TurnAutostartOn(AutostartCommand(program, arguments), ScratchKey());
    const std::optional<std::wstring> command = ReadAutostart(ScratchKey());
    Check(command.has_value(), "on once turned on");
    if (!command) {
        return;
    }
    Check(command->rfind(L"\"" + program + L"\" --listen this-pc ", 0) == 0, "the path is quoted and plain options stay plain");
    std::vector<std::wstring> expected = {program};
    expected.insert(expected.end(), arguments.begin(), arguments.end());
    Check(SplitLikeWindows(*command) == expected, "Windows splits it back into the program and every option, spaces, quotes and backslashes included");
}

static void TurningOffRemovesIt() {
    TurnAutostartOff(ScratchKey());
    Check(!ReadAutostart(ScratchKey()).has_value(), "off once turned off");
}

static void TheRunningProgramIsThisTest() {
    Check(RunningProgram().filename() == L"autostart_test.exe", "the running program is this one");
}

int main() {
    NothingStartsUntilTurnedOn();
    TheCommandComesBackAsItWasStarted();
    TurningOffRemovesIt();
    TheRunningProgramIsThisTest();
    RegDeleteTreeW(HKEY_CURRENT_USER, ScratchKey().c_str());
    std::printf(failures == 0 ? "autostart tests passed\n" : "%d autostart checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
