#include "tray.h"

#include "autostart.h"
#include "win_error.h"

#include <cstdint>
#include <cwchar>
#include <memory>
#include <stdexcept>

namespace aum {

namespace {

constexpr const char* kStopLabel = "Stop the monitor";
constexpr const char* kPauseLabel = "Pause";
constexpr const char* kAddLabel = "Add a screen...";
constexpr const char* kScreensLabel = "Paired screens";
constexpr const char* kNoScreenLabel = "No screen is paired";
constexpr const char* kStartWithWindowsLabel = "Start with Windows";
constexpr const char* kOpenLogsLabel = "Open the log folder";
constexpr const char* kQuitLabel = "Quit";
constexpr const char* kLetInText = "That screen is let in from now on.";

// The icon is drawn on a 16 by 16 grid and scaled to the size the taskbar asks for.
constexpr int kGrid = 16;
struct GridBox {
    int left;
    int top;
    int right;
    int bottom;
};
// Each light shape sits on a dark one a grid step larger, which is the edge that keeps it legible on a light taskbar.
constexpr GridBox kDarkShapes[] = {{0, 0, 16, 12}, {6, 11, 10, 15}, {3, 13, 13, 16}};
constexpr GridBox kLightShapes[] = {{1, 1, 15, 11}, {7, 11, 9, 14}, {4, 14, 12, 15}};
constexpr GridBox kScreenEdge = {2, 2, 14, 10};
constexpr GridBox kScreen = {3, 3, 13, 9};
constexpr GridBox kPauseBarEdges[] = {{5, 3, 8, 9}, {8, 3, 11, 9}};
constexpr GridBox kPauseBars[] = {{6, 4, 7, 8}, {9, 4, 10, 8}};
constexpr COLORREF kLight = RGB(242, 242, 242);
constexpr COLORREF kDark = RGB(32, 32, 32);
// No shape uses it, so every pixel still this colour after drawing becomes transparent; GDI itself leaves alpha at zero.
constexpr COLORREF kClear = RGB(255, 0, 255);
constexpr std::uint32_t kClearPixel = 0x00FF00FF;
constexpr std::uint32_t kColourBits = 0x00FFFFFF;
constexpr std::uint32_t kOpaque = 0xFF000000;
constexpr int kLookCount = 3;

constexpr const wchar_t* kWindowClass = L"AndroidUsbMonitorTray";
constexpr UINT kIconMessage = WM_APP + 1;
constexpr UINT kEventMessage = WM_APP + 2;
constexpr UINT kIconId = 1;

constexpr const wchar_t* kAddDialogTitle = L"Add a screen";
constexpr const wchar_t* kAddDialogPrompt = L"Type the code the screen shows:";
constexpr const wchar_t* kDialogFont = L"Segoe UI";
constexpr WORD kDialogFontPoints = 9;
constexpr WORD kCodeEditId = 100;
constexpr WORD kNoControlId = 0xFFFF;
// In place of a class name: a class atom follows.
constexpr WORD kOrdinalMarker = 0xFFFF;
constexpr WPARAM kMostTypedCharacters = 63;
// Atoms of the predefined window classes, as a dialog template names them.
constexpr WORD kButtonClass = 0x0080;
constexpr WORD kEditClass = 0x0081;
constexpr WORD kStaticClass = 0x0082;

TrayMenuItem Item(std::string label, TrayCommand command, bool enabled = true, bool checked = false) {
    TrayMenuItem item;
    item.label = std::move(label);
    item.command = command;
    item.enabled = enabled;
    item.checked = checked;
    return item;
}

TrayMenuItem Separator() {
    TrayMenuItem item;
    item.kind = TrayMenuItem::Kind::Separator;
    return item;
}

template <std::size_t N>
void CopyText(wchar_t (&target)[N], const std::wstring& text) {
    wcsncpy_s(target, N, text.c_str(), _TRUNCATE);
}

// An & in a screen's name would otherwise underline the next letter instead of showing.
std::wstring MenuText(const std::string& label) {
    std::wstring text;
    for (const wchar_t character : Widen(label)) {
        text += character;
        if (character == L'&') {
            text += L'&';
        }
    }
    return text;
}

class GdiObject {
public:
    explicit GdiObject(HGDIOBJ object) : object_(object) {}
    ~GdiObject() {
        if (object_ != nullptr) {
            DeleteObject(object_);
        }
    }

    GdiObject(const GdiObject&) = delete;
    GdiObject& operator=(const GdiObject&) = delete;

    HGDIOBJ Get() const {
        return object_;
    }

private:
    HGDIOBJ object_;
};

// A memory device context with a bitmap selected into it until it goes.
class BitmapCanvas {
public:
    explicit BitmapCanvas(HBITMAP bitmap) : dc_(CreateCompatibleDC(nullptr)), previous_(SelectObject(dc_, bitmap)) {}
    ~BitmapCanvas() {
        SelectObject(dc_, previous_);
        DeleteDC(dc_);
    }

    BitmapCanvas(const BitmapCanvas&) = delete;
    BitmapCanvas& operator=(const BitmapCanvas&) = delete;

    void Fill(const GridBox& box, COLORREF colour, int size) const {
        const RECT scaled{box.left * size / kGrid, box.top * size / kGrid, box.right * size / kGrid, box.bottom * size / kGrid};
        const GdiObject brush(CreateSolidBrush(colour));
        FillRect(dc_, &scaled, static_cast<HBRUSH>(brush.Get()));
    }

private:
    HDC dc_;
    HGDIOBJ previous_;
};

class MenuHandle {
public:
    MenuHandle() : menu_(CreatePopupMenu()) {}
    ~MenuHandle() {
        DestroyMenu(menu_);
    }

    MenuHandle(const MenuHandle&) = delete;
    MenuHandle& operator=(const MenuHandle&) = delete;

    HMENU Get() const {
        return menu_;
    }

private:
    HMENU menu_;
};

// Item ids are positions in `byId`; a submenu belongs to its parent, which destroys it.
void AppendItems(HMENU menu, const std::vector<TrayMenuItem>& items, std::vector<const TrayMenuItem*>& byId) {
    for (const TrayMenuItem& item : items) {
        if (item.kind == TrayMenuItem::Kind::Separator) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            continue;
        }
        const std::wstring label = MenuText(item.label);
        const UINT flags = MF_STRING | (item.enabled ? MF_ENABLED : MF_GRAYED) | (item.checked ? MF_CHECKED : MF_UNCHECKED);
        if (item.kind == TrayMenuItem::Kind::Submenu) {
            const HMENU submenu = CreatePopupMenu();
            AppendItems(submenu, item.children, byId);
            AppendMenuW(menu, flags | MF_POPUP, reinterpret_cast<UINT_PTR>(submenu), label.c_str());
            continue;
        }
        byId.push_back(&item);
        AppendMenuW(menu, flags, byId.size() - 1, label.c_str());
    }
}

// A dialog in memory instead of a resource: DLGTEMPLATE, then each DLGITEMTEMPLATE on a DWORD boundary, strings in UTF-16.
class DialogTemplate {
public:
    DialogTemplate(DWORD style, short width, short height, const wchar_t* title) {
        DWord(style | DS_SETFONT);
        DWord(0);
        words_.push_back(0);
        Rectangle(0, 0, width, height);
        words_.push_back(0);   // no menu
        words_.push_back(0);   // the standard dialog class
        Text(title);
        words_.push_back(kDialogFontPoints);
        Text(kDialogFont);
    }

    void Add(DWORD style, short x, short y, short width, short height, WORD id, WORD windowClass, const wchar_t* text) {
        if (words_.size() % 2 != 0) {
            words_.push_back(0);
        }
        DWord(style | WS_CHILD | WS_VISIBLE);
        DWord(0);
        Rectangle(x, y, width, height);
        words_.push_back(id);
        words_.push_back(kOrdinalMarker);
        words_.push_back(windowClass);
        Text(text);
        words_.push_back(0);   // no creation data
        ++words_[kItemCountIndex];
    }

    LPCDLGTEMPLATEW Get() const {
        return reinterpret_cast<LPCDLGTEMPLATEW>(words_.data());
    }

private:
    static constexpr std::size_t kItemCountIndex = 4;

    void DWord(DWORD value) {
        words_.push_back(LOWORD(value));
        words_.push_back(HIWORD(value));
    }

    void Rectangle(short x, short y, short width, short height) {
        for (const short value : {x, y, width, height}) {
            words_.push_back(static_cast<WORD>(value));
        }
    }

    void Text(const wchar_t* text) {
        for (; *text != L'\0'; ++text) {
            words_.push_back(static_cast<WORD>(*text));
        }
        words_.push_back(0);
    }

    std::vector<WORD> words_;
};

// Restores the flag it found, so that a question asked from inside a dialog does not clear the dialog's own mark.
class BusyScope {
public:
    explicit BusyScope(bool& flag) : flag_(flag), before_(flag) {
        flag_ = true;
    }
    ~BusyScope() {
        flag_ = before_;
    }

    BusyScope(const BusyScope&) = delete;
    BusyScope& operator=(const BusyScope&) = delete;

private:
    bool& flag_;
    bool before_;
};

}  // namespace

std::string TrayStatusLine(const AgentStatus& status) {
    if (status.paused) {
        return "Paused";
    }
    return status.showingOn.empty() ? "Waiting for a screen" : "Showing on " + status.showingOn;
}

std::vector<TrayMenuItem> BuildTrayMenu(const AgentStatus& status, const std::vector<PairedScreen>& screens, bool startsWithWindows) {
    std::vector<TrayMenuItem> menu;
    menu.push_back(Item(TrayStatusLine(status), TrayCommand::None, false));
    menu.push_back(Item(kStopLabel, TrayCommand::StopMonitor, !status.showingOn.empty()));
    menu.push_back(Item(kPauseLabel, TrayCommand::TogglePause, true, status.paused));
    menu.push_back(Separator());
    menu.push_back(Item(status.waitingToPair.empty() ? std::string(kAddLabel) : std::string(kAddLabel) + " (" + status.waitingToPair.front() + " is waiting)",
                        TrayCommand::AddScreen));

    TrayMenuItem paired = Item(kScreensLabel, TrayCommand::None);
    paired.kind = TrayMenuItem::Kind::Submenu;
    for (const PairedScreen& screen : screens) {
        TrayMenuItem forget = Item(ScreenLabel(screen) + (screen.deviceId.empty() ? ", waits for its screen" : ", added " + screen.added), TrayCommand::ForgetScreen);
        forget.screen = screen;
        paired.children.push_back(std::move(forget));
    }
    if (screens.empty()) {
        paired.children.push_back(Item(kNoScreenLabel, TrayCommand::None, false));
    }
    menu.push_back(std::move(paired));

    menu.push_back(Separator());
    menu.push_back(Item(kStartWithWindowsLabel, TrayCommand::ToggleStartWithWindows, true, startsWithWindows));
    menu.push_back(Item(kOpenLogsLabel, TrayCommand::OpenLogFolder));
    menu.push_back(Item(kQuitLabel, TrayCommand::Quit));
    return menu;
}

std::optional<std::string> NotificationFor(const AgentEvent& event, const AgentStatus& status) {
    switch (event.kind) {
    case AgentEvent::Kind::ScreenConnected:
    case AgentEvent::Kind::SessionFailed:
        return event.text;
    case AgentEvent::Kind::ScreenWantsPairing:
        return (status.waitingToPair.empty() ? std::string("A screen") : status.waitingToPair.front()) +
               " wants to be a screen of this PC. Click to type the code it shows.";
    case AgentEvent::Kind::ScreenLeft:
    case AgentEvent::Kind::Note:
        break;
    }
    return std::nullopt;
}

TrayLook LookOf(const AgentStatus& status) {
    if (status.paused) {
        return TrayLook::Paused;
    }
    return status.showingOn.empty() ? TrayLook::Idle : TrayLook::Showing;
}

HICON DrawTrayIcon(TrayLook look, int size) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;   // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const GdiObject colour(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (colour.Get() == nullptr) {
        throw std::runtime_error("cannot draw the tray icon");
    }
    {
        const BitmapCanvas canvas(static_cast<HBITMAP>(colour.Get()));
        canvas.Fill({0, 0, kGrid, kGrid}, kClear, size);
        for (const GridBox& box : kDarkShapes) {
            canvas.Fill(box, kDark, size);
        }
        for (const GridBox& box : kLightShapes) {
            canvas.Fill(box, kLight, size);
        }
        canvas.Fill(kScreenEdge, kDark, size);
        canvas.Fill(kScreen, look == TrayLook::Showing ? kLight : kClear, size);
        if (look == TrayLook::Paused) {
            for (const GridBox& box : kPauseBarEdges) {
                canvas.Fill(box, kDark, size);
            }
            for (const GridBox& box : kPauseBars) {
                canvas.Fill(box, kLight, size);
            }
        }
    }
    GdiFlush();
    auto* pixels = static_cast<std::uint32_t*>(bits);
    for (int index = 0; index < size * size; ++index) {
        pixels[index] = (pixels[index] & kColourBits) == kClearPixel ? 0 : pixels[index] | kOpaque;
    }

    // Windows takes the alpha channel of a 32-bit colour bitmap and ignores the mask, but CreateIconIndirect still wants one.
    const std::vector<std::uint8_t> clearMask(static_cast<std::size_t>((size + 15) / 16 * 2 * size), 0);
    const GdiObject mask(CreateBitmap(size, size, 1, 1, clearMask.data()));
    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = static_cast<HBITMAP>(mask.Get());
    iconInfo.hbmColor = static_cast<HBITMAP>(colour.Get());
    const HICON icon = CreateIconIndirect(&iconInfo);
    if (icon == nullptr) {
        throw std::runtime_error("cannot draw the tray icon");
    }
    return icon;
}

Tray::Tray(HINSTANCE instance, TraySettings settings)
    : instance_(instance), settings_(std::move(settings)), taskbarCreated_(RegisterWindowMessageW(L"TaskbarCreated")) {
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hInstance = instance_;
    windowClass.lpszClassName = kWindowClass;
    if (RegisterClassExW(&windowClass) == 0) {
        throw std::runtime_error("cannot register the tray's window class");
    }
    // Top-level but never shown: a message-only window would not hear TaskbarCreated, which is broadcast.
    window_ = CreateWindowExW(0, kWindowClass, kProductName, WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, instance_, this);
    if (window_ == nullptr) {
        UnregisterClassW(kWindowClass, instance_);
        throw std::runtime_error("cannot create the tray's window");
    }
}

Tray::~Tray() {
    RemoveIcon();
    // Events the agent posted after the loop ended, while it was being destroyed.
    MSG message;
    while (PeekMessageW(&message, window_, kEventMessage, kEventMessage, PM_REMOVE)) {
        delete reinterpret_cast<AgentEvent*>(message.lParam);
    }
    DestroyWindow(window_);
    UnregisterClassW(kWindowClass, instance_);
    for (const HICON icon : icons_) {
        if (icon != nullptr) {
            DestroyIcon(icon);
        }
    }
}

void Tray::Post(const AgentEvent& event) {
    auto copy = std::make_unique<AgentEvent>(event);
    if (PostMessageW(window_, kEventMessage, 0, reinterpret_cast<LPARAM>(copy.get()))) {
        // The window's thread owns it now: it deletes it when it handles the message, or when ~Tray drains the queue.
        static_cast<void>(copy.release());
    }
}

void Tray::Show(Agent& agent) {
    const int size = GetSystemMetrics(SM_CXSMICON);
    for (int look = 0; look < kLookCount; ++look) {
        icons_[look] = DrawTrayIcon(static_cast<TrayLook>(look), size);
    }
    agent_ = &agent;
    AddIcon();
}

LRESULT CALLBACK Tray::WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lParam)->lpCreateParams));
    }
    auto* tray = reinterpret_cast<Tray*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (tray == nullptr || tray->window_ == nullptr) {
        return DefWindowProcW(window, message, wParam, lParam);
    }
    return tray->Handle(message, wParam, lParam);
}

LRESULT Tray::Handle(UINT message, WPARAM wParam, LPARAM lParam) {
    // Nothing may unwind through the window procedure into Windows.
    try {
        if (message == kEventMessage) {
            const std::unique_ptr<AgentEvent> event(reinterpret_cast<AgentEvent*>(lParam));
            OnEvent(*event);
            return 0;
        }
        if (message == kIconMessage) {
            OnIconEvent(LOWORD(lParam));
            return 0;
        }
        // What `taskkill /im aum-agent.exe` sends, and how a script ends the program as its user would, before it replaces it.
        if (message == WM_CLOSE) {
            Quit();
            return 0;
        }
        // Explorer started again and has forgotten every icon.
        if (taskbarCreated_ != 0 && message == taskbarCreated_) {
            if (agent_ != nullptr) {
                AddIcon();
            }
            return 0;
        }
    } catch (const std::exception& error) {
        Tell(error.what(), MB_ICONERROR);
        return 0;
    }
    return DefWindowProcW(window_, message, wParam, lParam);
}

void Tray::OnEvent(const AgentEvent& event) {
    if (agent_ == nullptr) {
        return;
    }
    Refresh();
    if (const std::optional<std::string> text = NotificationFor(event, agent_->Status())) {
        ShowNotification(*text, event.kind == AgentEvent::Kind::ScreenWantsPairing);
    }
}

void Tray::OnIconEvent(UINT iconEvent) {
    if (iconEvent == NIN_SELECT || iconEvent == NIN_KEYSELECT || iconEvent == WM_CONTEXTMENU) {
        OpenMenu();
    } else if (iconEvent == NIN_BALLOONUSERCLICK && notificationOpensAddDialog_) {
        notificationOpensAddDialog_ = false;
        OpenAddDialog();
    }
}

void Tray::OpenMenu() {
    if (busy_ || agent_ == nullptr) {
        return;
    }
    const std::vector<TrayMenuItem> menu = BuildTrayMenu(agent_->Status(), agent_->Screens().Read(), ReadAutostart().has_value());
    std::vector<const TrayMenuItem*> byId(1, nullptr);
    std::size_t chosen = 0;
    {
        const BusyScope busy(busy_);
        const MenuHandle popup;
        AppendItems(popup.Get(), menu, byId);
        POINT cursor{};
        GetCursorPos(&cursor);
        const UINT alignment = GetSystemMetrics(SM_MENUDROPALIGNMENT) != 0 ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
        // Without being in front, the menu would not close when the user clicks elsewhere; the WM_NULL after it is the documented
        // second half of that workaround.
        SetForegroundWindow(window_);
        chosen = static_cast<std::size_t>(TrackPopupMenuEx(popup.Get(), TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | alignment, cursor.x, cursor.y, window_, nullptr));
        PostMessageW(window_, WM_NULL, 0, 0);
    }
    if (chosen > 0 && chosen < byId.size()) {
        Run(*byId[chosen]);
    }
}

void Tray::Run(const TrayMenuItem& item) {
    switch (item.command) {
    case TrayCommand::StopMonitor:
        agent_->StopSession();
        break;
    case TrayCommand::TogglePause:
        agent_->SetPaused(!item.checked);
        break;
    case TrayCommand::AddScreen:
        OpenAddDialog();
        break;
    case TrayCommand::ForgetScreen: {
        const BusyScope busy(busy_);
        const std::wstring question = Widen("Forget " + ScreenLabel(item.screen) + "? It has to be paired again before it can connect.");
        if (MessageBoxW(window_, question.c_str(), kProductName, MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES) {
            agent_->Screens().Forget(item.screen.code);
        }
        break;
    }
    case TrayCommand::ToggleStartWithWindows:
        if (item.checked) {
            TurnAutostartOff();
        } else {
            TurnAutostartOn(settings_.autostartCommand);
        }
        break;
    case TrayCommand::OpenLogFolder:
        std::filesystem::create_directories(settings_.logFolder);
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", settings_.logFolder.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
            throw std::runtime_error("cannot open " + Narrow(settings_.logFolder.wstring()));
        }
        break;
    case TrayCommand::Quit:
        Quit();
        return;
    case TrayCommand::None:
        break;
    }
    Refresh();
}

void Tray::Quit() {
    RemoveIcon();
    agent_ = nullptr;
    PostQuitMessage(0);
}

void Tray::OpenAddDialog() {
    if (busy_ || agent_ == nullptr) {
        return;
    }
    const BusyScope busy(busy_);
    constexpr DWORD kDialogStyle = DS_MODALFRAME | DS_CENTER | DS_SETFOREGROUND | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    DialogTemplate dialog(kDialogStyle, 200, 62, kAddDialogTitle);
    dialog.Add(SS_LEFT, 7, 7, 186, 9, kNoControlId, kStaticClass, kAddDialogPrompt);
    dialog.Add(WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 7, 19, 186, 14, kCodeEditId, kEditClass, L"");
    dialog.Add(WS_TABSTOP | BS_DEFPUSHBUTTON, 89, 41, 50, 14, IDOK, kButtonClass, L"OK");
    dialog.Add(WS_TABSTOP | BS_PUSHBUTTON, 143, 41, 50, 14, IDCANCEL, kButtonClass, L"Cancel");
    if (DialogBoxIndirectParamW(instance_, dialog.Get(), window_, AddDialogProcedure, reinterpret_cast<LPARAM>(this)) == IDOK) {
        ShowNotification(kLetInText, false);
    }
}

INT_PTR CALLBACK Tray::AddDialogProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        SendDlgItemMessageW(dialog, kCodeEditId, EM_LIMITTEXT, kMostTypedCharacters, 0);
        return TRUE;
    }
    if (message != WM_COMMAND) {
        return FALSE;
    }
    if (LOWORD(wParam) == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wParam) != IDOK) {
        return FALSE;
    }
    const auto* tray = reinterpret_cast<const Tray*>(GetWindowLongPtrW(dialog, DWLP_USER));
    wchar_t typed[kMostTypedCharacters + 1] = {};
    GetDlgItemTextW(dialog, kCodeEditId, typed, ARRAYSIZE(typed));
    try {
        tray->agent_->Screens().Add(Narrow(typed));
    } catch (const std::exception& error) {
        // The dialog stays, with what was typed, so that one wrong character is fixed rather than typed again.
        MessageBoxW(dialog, Widen(error.what()).c_str(), kProductName, MB_OK | MB_ICONWARNING);
        SetFocus(GetDlgItem(dialog, kCodeEditId));
        return TRUE;
    }
    EndDialog(dialog, IDOK);
    return TRUE;
}

// With NIF_ICON, also the look and the tooltip for the agent's status now.
NOTIFYICONDATAW Tray::IconData(UINT flags) const {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window_;
    data.uID = kIconId;
    data.uFlags = flags;
    if ((flags & NIF_ICON) != 0) {
        const AgentStatus status = agent_->Status();
        data.uFlags |= NIF_TIP | NIF_SHOWTIP;
        data.hIcon = icons_[static_cast<int>(LookOf(status))];
        CopyText(data.szTip, std::wstring(kProductName) + L": " + Widen(TrayStatusLine(status)));
    }
    return data;
}

void Tray::AddIcon() {
    NOTIFYICONDATAW data = IconData(NIF_MESSAGE | NIF_ICON);
    data.uCallbackMessage = kIconMessage;
    // Fails while Explorer is not up yet, as early in a sign-in; TaskbarCreated then brings the icon.
    iconShown_ = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (iconShown_) {
        data.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &data);
    }
}

void Tray::RemoveIcon() {
    if (iconShown_) {
        NOTIFYICONDATAW data = IconData(0);
        Shell_NotifyIconW(NIM_DELETE, &data);
        iconShown_ = false;
    }
}

void Tray::Refresh() {
    if (agent_ == nullptr || !iconShown_) {
        return;
    }
    NOTIFYICONDATAW data = IconData(NIF_ICON);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void Tray::ShowNotification(const std::string& text, bool opensAddDialog) {
    if (!iconShown_) {
        return;
    }
    NOTIFYICONDATAW data = IconData(NIF_INFO);
    data.dwInfoFlags = NIIF_INFO;
    CopyText(data.szInfoTitle, kProductName);
    CopyText(data.szInfo, Widen(text));
    notificationOpensAddDialog_ = opensAddDialog;
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void Tray::Tell(const std::string& text, UINT icon) {
    const BusyScope busy(busy_);
    MessageBoxW(window_, Widen(text).c_str(), kProductName, MB_OK | MB_SETFOREGROUND | icon);
}

}  // namespace aum
