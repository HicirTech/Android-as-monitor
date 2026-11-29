#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aum {

struct PairedScreen {
    std::string code;      // without dashes, in lower case
    std::string deviceId;  // empty until the screen that shows this code has connected once
    std::string added;     // the day the code was typed
    std::string name;      // what the screen called itself when it last connected
};

// What a paired screen is called to the PC's user: its name, or the start of its code until a screen has claimed it.
std::string ScreenLabel(const PairedScreen& screen);

// The screens this PC lets in from the network. A text file, read again for every question, so that a code typed a moment ago
// in another process counts at once: the pair command and the tray both write it while the listener runs.
class ScreenList {
public:
    explicit ScreenList(std::filesystem::path file);

    std::vector<PairedScreen> Read() const;

    // A code a screen shows, typed by its user. Throws when it cannot be one, which catches a mistyped character before the
    // screen is left waiting for a code that will never fit.
    void Add(std::string_view typedCode);

    // The code that `fits` this screen's proof: its own first, then the codes that no screen has claimed yet. One of those becomes
    // this screen's from now on and replaces any it had, as after the app was installed again. Empty when none fits.
    std::optional<std::string> ClaimCode(const std::string& deviceId, const std::string& name, const std::function<bool(const std::string& code)>& fits);

    // False when no screen has that code.
    bool Forget(std::string_view code);

private:
    void Write(const std::vector<PairedScreen>& screens) const;

    std::filesystem::path file_;
};

}  // namespace aum
