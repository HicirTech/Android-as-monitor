#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace aum {

// Under HKEY_CURRENT_USER: what Windows starts when this user signs in.
inline constexpr const wchar_t* kRunKeyPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// The program in quotes and its arguments quoted so that CommandLineToArgvW gives back exactly these arguments.
std::wstring AutostartCommand(const std::filesystem::path& program, const std::vector<std::wstring>& arguments);

// The command that starts at sign-in, or empty when none does. The key path is relative to HKEY_CURRENT_USER.
std::optional<std::wstring> ReadAutostart(const std::wstring& keyPath = kRunKeyPath);
// Throws with a message for the user when the registry refuses.
void TurnAutostartOn(const std::wstring& command, const std::wstring& keyPath = kRunKeyPath);
void TurnAutostartOff(const std::wstring& keyPath = kRunKeyPath);

}  // namespace aum
