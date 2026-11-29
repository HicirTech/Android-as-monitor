#include "commands.h"
#include "win_error.h"

#include <winsock2.h>
#include <mfapi.h>
#include <objbase.h>

#include <cstdio>
#include <exception>
#include <string>

static void PrintUsage() {
    std::puts(
        "aum-companion serve          [--listen network|this-pc] [--web on|off] [--web-folder PATH] [--state-folder PATH] and what every session gets:\n"
        "                             [--codec auto|hevc|h264] [--bitrate-mbps N] [--compose-multiple N] [--audio-endpoint NAME|tone|off] [--render-adapter NAME]\n"
        "                             [--gpu-hold N] [--report-seconds N] [--follow-link off]\n"
        "aum-companion pair           --code CODE [--state-folder PATH]\n"
        "aum-companion screens        [--forget NAME|START-OF-CODE] [--state-folder PATH]\n"
        "aum-companion run            [--link adb|network] [--source virtual|dda|pattern] [--seconds N] [--codec auto|hevc|h264] [--bitrate-mbps N] [--compose-multiple N]\n"
        "                             [--audio-endpoint NAME|tone|off] [--render-adapter NAME] [--pattern bands|scroll|wander] [--decoder NAME] [--gpu-hold N] [--report-seconds N]\n"
        "                             [--follow-link off] [--phone-checks on] [--serial S] [--adb PATH] [--csv PATH] [--state-folder PATH]\n"
        "aum-companion encoder-bench  [--adapter NAME] [--codec hevc|h264] [--width W] [--height H] [--fps F] [--seconds N]\n"
        "                             [--bitrate-mbps N] [--peak-mbps N] [--largest-frame-kbit N] [--pattern bands|scroll|wander] [--dump FILE]\n"
        "                             [--keyframe-at-second N] [--gpu-hold N] [--dda-output \\\\.\\DISPLAYn]\n"
        "aum-companion inspect-displays\n"
        "aum-companion install-device (elevated; tools\\install-driver.ps1 calls this)");
}

// What captures, encodes or lists displays needs COM and Media Foundation. The listener and the pairing commands do not, and the
// listener stays up all day.
static void StartMedia() {
    aum::ThrowIfFailed(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "CoInitializeEx");
    aum::ThrowIfFailed(MFStartup(MF_VERSION), "MFStartup");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        PrintUsage();
        return 2;
    }
    const std::wstring command = argv[1];
    try {
        WSADATA winsock;
        if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }

        const aum::Options options(argc, argv, 2);
        if (command == L"serve") {
            return aum::RunServe(options);
        }
        if (command == L"pair") {
            return aum::RunPair(options);
        }
        if (command == L"screens") {
            return aum::RunScreens(options);
        }
        if (command == L"install-device") {
            return aum::RunInstallDevice();
        }
        if (command != L"run" && command != L"session" && command != L"encoder-bench" && command != L"inspect-displays") {
            PrintUsage();
            return 2;
        }
        StartMedia();
        if (command == L"run") {
            return aum::RunMonitor(options);
        }
        // Not in the usage text: the listener starts it for each screen and hands it the link.
        if (command == L"session") {
            return aum::RunHandedSession(options);
        }
        if (command == L"encoder-bench") {
            return aum::RunEncoderBench(options);
        }
        return aum::RunInspectDisplays();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
}
