#include "screen_list.h"

#include "access_code.h"

#include <windows.h>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace aum {

namespace {

constexpr char kSeparator = '\t';
constexpr const char* kHeader = "# Screens that may connect to this PC, one per line: pairing code, device id, day added, name. Delete a line to forget that screen.\n";
constexpr DWORD kLockWaitMs = 5000;
// Enough of a code to tell two screens apart, and too little to be of use to whoever reads it off the PC's screen.
constexpr std::size_t kCodeHintLength = 4;

// Two processes change the file: without this, a code typed while a screen claims another could be lost.
class FileLock {
public:
    FileLock() : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\AndroidUsbMonitor.Screens")) {
        if (!mutex_ || WaitForSingleObject(mutex_, kLockWaitMs) == WAIT_TIMEOUT) {
            throw std::runtime_error("another program has been changing the list of screens for too long");
        }
    }
    ~FileLock() {
        ReleaseMutex(mutex_);
        CloseHandle(mutex_);
    }

    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    HANDLE mutex_;
};

std::string Today() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char text[16];
    std::strftime(text, sizeof(text), "%Y-%m-%d", &local);
    return text;
}

// A name comes from the screen itself, so it must not be able to add a line or a column.
std::string OneField(std::string_view text) {
    std::string field;
    for (const char character : text) {
        field += character == kSeparator || character == '\n' || character == '\r' ? ' ' : character;
    }
    return field;
}

}  // namespace

std::string ScreenLabel(const PairedScreen& screen) {
    if (screen.deviceId.empty() || screen.name.empty()) {
        return "code " + screen.code.substr(0, kCodeHintLength) + "-...";
    }
    return screen.name;
}

ScreenList::ScreenList(std::filesystem::path file) : file_(std::move(file)) {}

std::vector<PairedScreen> ScreenList::Read() const {
    std::vector<PairedScreen> screens;
    std::ifstream file(file_);
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        std::istringstream fields(line);
        PairedScreen screen;
        std::getline(fields, screen.code, kSeparator);
        std::getline(fields, screen.deviceId, kSeparator);
        std::getline(fields, screen.added, kSeparator);
        std::getline(fields, screen.name);
        screen.code = NormalizeCode(screen.code);
        if (!screen.code.empty()) {
            screens.push_back(std::move(screen));
        }
    }
    return screens;
}

void ScreenList::Write(const std::vector<PairedScreen>& screens) const {
    std::filesystem::create_directories(file_.parent_path());
    // Written next to the file and then swapped in, so that a reader never sees half a list.
    std::filesystem::path fresh = file_;
    fresh += L".new";
    {
        std::ofstream file(fresh, std::ios::trunc | std::ios::binary);
        file << kHeader;
        for (const PairedScreen& screen : screens) {
            file << GroupCode(screen.code) << kSeparator << screen.deviceId << kSeparator << screen.added << kSeparator << OneField(screen.name) << '\n';
        }
        if (!file) {
            throw std::runtime_error("cannot write " + fresh.string());
        }
    }
    if (!MoveFileExW(fresh.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        throw std::runtime_error("cannot replace " + file_.string() + ", error " + std::to_string(GetLastError()));
    }
}

void ScreenList::Add(std::string_view typedCode) {
    const std::string code = NormalizeCode(typedCode);
    if (!IsGeneratedCode(code)) {
        throw std::runtime_error("that is not a pairing code: a screen shows 16 letters and digits, never l, o, 0 or 1");
    }
    const FileLock lock;
    std::vector<PairedScreen> screens = Read();
    if (std::none_of(screens.begin(), screens.end(), [&](const PairedScreen& screen) { return screen.code == code; })) {
        screens.push_back({code, {}, Today(), {}});
        Write(screens);
    }
}

std::optional<std::string> ScreenList::ClaimCode(const std::string& deviceId, const std::string& name, const std::function<bool(const std::string& code)>& fits) {
    const FileLock lock;
    std::vector<PairedScreen> screens = Read();
    const auto own = std::find_if(screens.begin(), screens.end(), [&](const PairedScreen& screen) { return screen.deviceId == deviceId; });
    if (own != screens.end() && fits(own->code)) {
        if (own->name != name) {
            own->name = name;
            Write(screens);
        }
        return own->code;
    }
    const auto unclaimed = std::find_if(screens.begin(), screens.end(), [&](const PairedScreen& screen) { return screen.deviceId.empty() && fits(screen.code); });
    if (unclaimed == screens.end()) {
        return std::nullopt;
    }
    PairedScreen claimed = *unclaimed;
    claimed.deviceId = deviceId;
    claimed.name = name;
    // Its earlier code goes: the app made a new one, so the old one would only be a second way in.
    std::erase_if(screens, [&](const PairedScreen& screen) { return screen.deviceId == deviceId || screen.code == claimed.code; });
    screens.push_back(claimed);
    Write(screens);
    return claimed.code;
}

bool ScreenList::Forget(std::string_view code) {
    const std::string wanted = NormalizeCode(code);
    const FileLock lock;
    std::vector<PairedScreen> screens = Read();
    if (std::erase_if(screens, [&](const PairedScreen& screen) { return screen.code == wanted; }) == 0) {
        return false;
    }
    Write(screens);
    return true;
}

}  // namespace aum
