#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace aum {

// The codes people read off one screen and type on another: a screen's pairing code.
// 80 bits, written in groups of four so that they are easier to read off.
inline constexpr std::size_t kAccessCodeLength = 16;

// Case, spaces and dashes do not count, so a code matches however it was grouped or capitalised when it was typed.
std::string NormalizeCode(std::string_view text);

// k7mqx2hd9vwa3bnp as k7mq-x2hd-9vwa-3bnp.
std::string GroupCode(std::string_view normalized);

// Whether a screen could have made it: the right length, and no character that is left out because it looks like another.
bool IsGeneratedCode(std::string_view normalized);

// The first line of the file. When the file is missing or empty, what `make` gives is written there first.
std::string FirstLineOrCreate(const std::filesystem::path& path, const std::function<std::string()>& make);

// Where this user's paired screens, allowed browsers and logs are kept. The home folder rather than AppData: Windows redirects what a packaged
// app's processes write to AppData into the package's own folder, where the user never looks, and such a process then reads that copy.
std::filesystem::path StateFolder();

}  // namespace aum
