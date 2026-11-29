#include "../tray.h"

#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr std::size_t kStatusLine = 0;
static constexpr std::size_t kStop = 1;
static constexpr std::size_t kPause = 2;
static constexpr std::size_t kFirstSeparator = 3;
static constexpr std::size_t kAdd = 4;
static constexpr std::size_t kPaired = 5;
static constexpr std::size_t kSecondSeparator = 6;
static constexpr std::size_t kStartWithWindows = 7;
static constexpr std::size_t kOpenLogs = 8;
static constexpr std::size_t kQuit = 9;
static constexpr std::size_t kMenuLength = 10;
static constexpr int kIconSizes[] = {16, 20, 24, 32};

static bool IsItem(const TrayMenuItem& item, const std::string& label, TrayCommand command, bool enabled, bool checked) {
    return item.kind == TrayMenuItem::Kind::Item && item.label == label && item.command == command && item.enabled == enabled && item.checked == checked;
}

static PairedScreen Claimed() {
    return {"k7mqx2hd9vwa3bnp", "device-1", "2026-11-20", "Galaxy Tab S10 Ultra"};
}

static PairedScreen Unclaimed() {
    return {"p3nqr8st2uvw4xyz", "", "2026-11-28", ""};
}

static void TheMenuHasItsFixedShape() {
    const std::vector<TrayMenuItem> menu = BuildTrayMenu({}, {}, false);
    Check(menu.size() == kMenuLength, "ten lines");
    if (menu.size() != kMenuLength) {
        return;
    }
    Check(menu[kFirstSeparator].kind == TrayMenuItem::Kind::Separator && menu[kSecondSeparator].kind == TrayMenuItem::Kind::Separator, "two separators");
    Check(IsItem(menu[kOpenLogs], "Open the log folder", TrayCommand::OpenLogFolder, true, false), "the log folder");
    Check(IsItem(menu[kQuit], "Quit", TrayCommand::Quit, true, false), "and Quit last");
}

static void IdleWaitsForAScreen() {
    const std::vector<TrayMenuItem> menu = BuildTrayMenu({}, {}, false);
    Check(IsItem(menu[kStatusLine], "Waiting for a screen", TrayCommand::None, false, false), "the status line says it waits, and cannot be chosen");
    Check(IsItem(menu[kStop], "Stop the monitor", TrayCommand::StopMonitor, false, false), "nothing to stop");
    Check(IsItem(menu[kPause], "Pause", TrayCommand::TogglePause, true, false), "Pause is offered unticked");
    Check(IsItem(menu[kAdd], "Add a screen...", TrayCommand::AddScreen, true, false), "Add a screen without a waiting one");
    Check(IsItem(menu[kStartWithWindows], "Start with Windows", TrayCommand::ToggleStartWithWindows, true, false), "Start with Windows unticked when off");
    Check(TrayStatusLine({}) == "Waiting for a screen" && LookOf({}) == TrayLook::Idle, "the idle look");
}

static void ShowingCanBeStopped() {
    AgentStatus status;
    status.showingOn = "Galaxy Tab S10 Ultra";
    const std::vector<TrayMenuItem> menu = BuildTrayMenu(status, {}, true);
    Check(IsItem(menu[kStatusLine], "Showing on Galaxy Tab S10 Ultra", TrayCommand::None, false, false), "the status line names the screen");
    Check(IsItem(menu[kStop], "Stop the monitor", TrayCommand::StopMonitor, true, false), "the monitor can be stopped");
    Check(IsItem(menu[kStartWithWindows], "Start with Windows", TrayCommand::ToggleStartWithWindows, true, true), "Start with Windows ticked when on");
    Check(LookOf(status) == TrayLook::Showing, "the showing look");
}

static void PausedIsTicked() {
    AgentStatus status;
    status.paused = true;
    const std::vector<TrayMenuItem> menu = BuildTrayMenu(status, {}, false);
    Check(IsItem(menu[kStatusLine], "Paused", TrayCommand::None, false, false), "the status line says paused");
    Check(IsItem(menu[kStop], "Stop the monitor", TrayCommand::StopMonitor, false, false), "nothing to stop");
    Check(IsItem(menu[kPause], "Pause", TrayCommand::TogglePause, true, true), "Pause is ticked");
    Check(LookOf(status) == TrayLook::Paused, "the paused look");
}

static void AWaitingScreenIsNamedAtAdd() {
    AgentStatus status;
    status.waitingToPair = {"Pixel 9", "Galaxy Tab S10 Ultra"};
    const std::vector<TrayMenuItem> menu = BuildTrayMenu(status, {}, false);
    Check(IsItem(menu[kAdd], "Add a screen... (Pixel 9 is waiting)", TrayCommand::AddScreen, true, false), "the newest waiting screen is named");
}

static void PairedScreensCanBeForgotten() {
    const std::vector<TrayMenuItem> menu = BuildTrayMenu({}, {Claimed(), Unclaimed()}, false);
    const TrayMenuItem& paired = menu[kPaired];
    Check(paired.kind == TrayMenuItem::Kind::Submenu && paired.label == "Paired screens" && paired.enabled, "a submenu of paired screens");
    Check(paired.children.size() == 2, "one line per screen");
    if (paired.children.size() != 2) {
        return;
    }
    Check(IsItem(paired.children[0], "Galaxy Tab S10 Ultra, added 2026-11-20", TrayCommand::ForgetScreen, true, false), "a claimed screen by name and day");
    Check(paired.children[0].screen.code == Claimed().code, "carrying the code it forgets");
    Check(IsItem(paired.children[1], "code p3nq-..., waits for its screen", TrayCommand::ForgetScreen, true, false), "an unclaimed code by its start");
    Check(paired.children[1].screen.code == Unclaimed().code, "carrying its code too");
    Check(ScreenLabel(Claimed()) == "Galaxy Tab S10 Ultra" && ScreenLabel(Unclaimed()) == "code p3nq-...", "what the forget question calls them");
}

static void AnEmptyListSaysSo() {
    const TrayMenuItem paired = BuildTrayMenu({}, {}, false)[kPaired];
    Check(paired.children.size() == 1 && IsItem(paired.children[0], "No screen is paired", TrayCommand::None, false, false), "one disabled line");
}

static void NotificationsGoByKind() {
    AgentStatus status;
    status.waitingToPair = {"Pixel 9"};
    Check(NotificationFor({AgentEvent::Kind::ScreenConnected, "Pixel 9 is the monitor now"}, status) == "Pixel 9 is the monitor now", "a connection shows its text");
    Check(NotificationFor({AgentEvent::Kind::SessionFailed, "the session failed"}, status) == "the session failed", "so does a failure");
    Check(NotificationFor({AgentEvent::Kind::ScreenWantsPairing, "log text"}, status) == "Pixel 9 wants to be a screen of this PC. Click to type the code it shows.",
          "a screen that wants pairing is named");
    Check(!NotificationFor({AgentEvent::Kind::ScreenLeft, "left"}, status) && !NotificationFor({AgentEvent::Kind::Note, "note"}, status), "the rest is for the log only");
}

static void EveryLookIsAnIcon() {
    for (const int size : kIconSizes) {
        for (const TrayLook look : {TrayLook::Idle, TrayLook::Showing, TrayLook::Paused}) {
            const HICON icon = DrawTrayIcon(look, size);
            ICONINFO info{};
            BITMAP colour{};
            const bool valid = icon != nullptr && GetIconInfo(icon, &info) && GetObjectW(info.hbmColor, sizeof(colour), &colour) != 0;
            Check(valid && colour.bmWidth == size && colour.bmHeight == size && colour.bmBitsPixel == 32,
                  "a 32-bit icon of " + std::to_string(size) + " pixels for look " + std::to_string(static_cast<int>(look)));
            DeleteObject(info.hbmColor);
            DeleteObject(info.hbmMask);
            DestroyIcon(icon);
        }
    }
}

int main() {
    TheMenuHasItsFixedShape();
    IdleWaitsForAScreen();
    ShowingCanBeStopped();
    PausedIsTicked();
    AWaitingScreenIsNamedAtAdd();
    PairedScreensCanBeForgotten();
    AnEmptyListSaysSo();
    NotificationsGoByKind();
    EveryLookIsAnIcon();
    std::printf(failures == 0 ? "tray tests passed\n" : "%d tray checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
