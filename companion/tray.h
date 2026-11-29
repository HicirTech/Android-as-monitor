#pragma once

#include "agent.h"

#include <windows.h>
#include <shellapi.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace aum {

inline constexpr const wchar_t* kProductName = L"Android USB Monitor";

enum class TrayCommand { None, StopMonitor, TogglePause, AddScreen, ForgetScreen, ToggleStartWithWindows, OpenLogFolder, Quit };

// One line of the tray's menu, as data, so that what the menu offers in each state can be tested without a window.
struct TrayMenuItem {
    enum class Kind { Item, Separator, Submenu };
    Kind kind = Kind::Item;
    std::string label;
    bool enabled = true;
    bool checked = false;
    TrayCommand command = TrayCommand::None;
    PairedScreen screen;                   // the one ForgetScreen forgets
    std::vector<TrayMenuItem> children;    // of a Submenu
};

std::string TrayStatusLine(const AgentStatus& status);
std::vector<TrayMenuItem> BuildTrayMenu(const AgentStatus& status, const std::vector<PairedScreen>& screens, bool startsWithWindows);
// What a notification says for an event, or empty when the event is for the log only.
std::optional<std::string> NotificationFor(const AgentEvent& event, const AgentStatus& status);

enum class TrayLook { Idle, Showing, Paused };
TrayLook LookOf(const AgentStatus& status);
// A monitor with a stand, square, `size` pixels wide, light with a dark edge so that it reads on any taskbar. The caller destroys it.
HICON DrawTrayIcon(TrayLook look, int size);

struct TraySettings {
    // What the Run key gets when the user ticks Start with Windows.
    std::wstring autostartCommand;
    std::filesystem::path logFolder;
};

// The notification-area icon and its menu, in a hidden window of the thread that runs the message loop. Quit removes the icon and
// ends that loop.
class Tray {
public:
    // The window exists from here on, so events can be posted before the icon shows.
    Tray(HINSTANCE instance, TraySettings settings);
    ~Tray();

    Tray(const Tray&) = delete;
    Tray& operator=(const Tray&) = delete;

    // Thread safe; called from the agent's threads.
    void Post(const AgentEvent& event);
    // Puts the icon up. The agent must outlive the message loop.
    void Show(Agent& agent);

private:
    static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    static INT_PTR CALLBACK AddDialogProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam);

    LRESULT Handle(UINT message, WPARAM wParam, LPARAM lParam);
    void OnEvent(const AgentEvent& event);
    void OnIconEvent(UINT iconEvent);
    void OpenMenu();
    void Run(const TrayMenuItem& item);
    void Quit();
    void OpenAddDialog();
    NOTIFYICONDATAW IconData(UINT flags) const;
    void AddIcon();
    void RemoveIcon();
    void Refresh();
    void ShowNotification(const std::string& text, bool opensAddDialog);
    void Tell(const std::string& text, UINT icon);

    HINSTANCE instance_;
    TraySettings settings_;
    UINT taskbarCreated_;
    HWND window_ = nullptr;
    Agent* agent_ = nullptr;
    HICON icons_[3] = {};
    bool iconShown_ = false;
    // Set while a dialog or question is open, so that a second click does not stack another on top.
    bool busy_ = false;
    bool notificationOpensAddDialog_ = false;
};

}  // namespace aum
