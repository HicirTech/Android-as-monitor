#pragma once

#include "options.h"

#include <filesystem>

namespace aum {

struct AgentSettings;

int RunEncoderBench(const Options& options);
int RunMonitor(const Options& options);
int RunHandedSession(const Options& options);
int RunServe(const Options& options);
int RunPair(const Options& options);
int RunScreens(const Options& options);
int RunInspectDisplays();
int RunInstallDevice();

// --state-folder, or this user's own.
std::filesystem::path StateFolderFor(const Options& options);
// What `serve` was asked for, which the tray program is asked the same way.
AgentSettings AgentSettingsFrom(const Options& options);

}  // namespace aum
