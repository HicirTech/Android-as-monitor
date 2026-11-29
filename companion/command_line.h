#pragma once

#include <filesystem>
#include <string>

namespace aum {

// The program this process runs.
std::filesystem::path RunningProgram();

// One argument the way a command line carries it, so that CommandLineToArgvW in the started program gives the same text back.
std::wstring QuoteArgument(const std::wstring& argument);

}  // namespace aum
