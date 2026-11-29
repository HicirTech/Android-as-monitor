#include "autostart.h"

#include "command_line.h"

#include <windows.h>

#include <stdexcept>

namespace aum {

namespace {

constexpr const wchar_t* kValueName = L"Android USB Monitor";

class RegistryKey {
public:
    explicit RegistryKey(HKEY key) : key_(key) {}
    ~RegistryKey() {
        RegCloseKey(key_);
    }

    RegistryKey(const RegistryKey&) = delete;
    RegistryKey& operator=(const RegistryKey&) = delete;

    HKEY Get() const {
        return key_;
    }

private:
    HKEY key_;
};

[[noreturn]] void ThrowRegistryError(const char* what, LSTATUS status) {
    throw std::runtime_error(std::string("cannot ") + what + " the list of programs that start with Windows (error " + std::to_string(status) + ")");
}

}  // namespace

std::wstring AutostartCommand(const std::filesystem::path& program, const std::vector<std::wstring>& arguments) {
    // A path cannot hold a quote, and CommandLineToArgvW reads the program's name up to the next quote without escapes.
    std::wstring command = L"\"" + program.wstring() + L"\"";
    for (const std::wstring& argument : arguments) {
        command += L' ';
        command += QuoteArgument(argument);
    }
    return command;
}

std::optional<std::wstring> ReadAutostart(const std::wstring& keyPath) {
    DWORD bytes = 0;
    LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, keyPath.c_str(), kValueName, RRF_RT_REG_SZ, nullptr, nullptr, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) {
        return std::nullopt;
    }
    if (status != ERROR_SUCCESS) {
        ThrowRegistryError("read", status);
    }
    std::wstring command(bytes / sizeof(wchar_t), L'\0');
    status = RegGetValueW(HKEY_CURRENT_USER, keyPath.c_str(), kValueName, RRF_RT_REG_SZ, nullptr, command.data(), &bytes);
    if (status != ERROR_SUCCESS) {
        ThrowRegistryError("read", status);
    }
    command.resize(bytes / sizeof(wchar_t));
    while (!command.empty() && command.back() == L'\0') {
        command.pop_back();
    }
    return command;
}

void TurnAutostartOn(const std::wstring& command, const std::wstring& keyPath) {
    HKEY created = nullptr;
    LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, keyPath.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &created, nullptr);
    if (status != ERROR_SUCCESS) {
        ThrowRegistryError("open", status);
    }
    const RegistryKey key(created);
    status = RegSetValueExW(key.Get(), kValueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()), static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    if (status != ERROR_SUCCESS) {
        ThrowRegistryError("change", status);
    }
}

void TurnAutostartOff(const std::wstring& keyPath) {
    const LSTATUS status = RegDeleteKeyValueW(HKEY_CURRENT_USER, keyPath.c_str(), kValueName);
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
        ThrowRegistryError("change", status);
    }
}

}  // namespace aum
