#include "access_code.h"

#include <windows.h>

#include <fstream>
#include <stdexcept>

namespace aum {

namespace {

// No l, o, 0 or 1, which look alike on a screen and on a touch keyboard.
constexpr std::string_view kAlphabet = "abcdefghijkmnpqrstuvwxyz23456789";
constexpr std::size_t kGroupLength = 4;

}  // namespace

std::string NormalizeCode(std::string_view text) {
    std::string normalized;
    for (const char character : text) {
        if (character == '-' || character == ' ' || character == '\t' || character == '\r' || character == '\n') {
            continue;
        }
        normalized += character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
    }
    return normalized;
}

std::string GroupCode(std::string_view normalized) {
    std::string grouped;
    for (std::size_t index = 0; index < normalized.size(); ++index) {
        if (index > 0 && index % kGroupLength == 0) {
            grouped += '-';
        }
        grouped += normalized[index];
    }
    return grouped;
}

bool IsGeneratedCode(std::string_view normalized) {
    return normalized.size() == kAccessCodeLength && normalized.find_first_not_of(kAlphabet) == std::string_view::npos;
}

std::string FirstLineOrCreate(const std::filesystem::path& path, const std::function<std::string()>& make) {
    std::ifstream existing(path);
    std::string line;
    if (existing && std::getline(existing, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        if (!line.empty()) {
            return line;
        }
    }
    existing.close();

    const std::string made = make();
    std::filesystem::create_directories(path.parent_path());
    std::ofstream created(path, std::ios::trunc);
    created << made << '\n';
    if (!created) {
        throw std::runtime_error("cannot write " + path.string());
    }
    return made;
}

std::filesystem::path StateFolder() {
    wchar_t home[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        throw std::runtime_error("USERPROFILE is not set, so there is nowhere to keep this PC's screens");
    }
    std::filesystem::path folder = std::filesystem::path(home) / L".android-usb-monitor";
    std::filesystem::create_directories(folder);
    return folder;
}

}  // namespace aum
