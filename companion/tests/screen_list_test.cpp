#include "../screen_list.h"

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <string>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr const char* kTabletCode = "k7mqx2hd9vwa3bnp";
static constexpr const char* kTvCode = "abcdefghijkmnpqr";

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-screen-list-test-" + std::to_string(GetCurrentProcessId()));
}

static ScreenList FreshList(const char* name) {
    return ScreenList(ScratchRoot() / name / "screens.txt");
}

static auto Only(const std::string& code) {
    return [code](const std::string& candidate) { return candidate == code; };
}

static void ATypedCodeWaitsForItsScreen() {
    ScreenList list = FreshList("typed");
    list.Add("K7MQ-x2hd 9vwa-3bnp");
    list.Add(kTabletCode);
    const auto screens = list.Read();
    Check(screens.size() == 1 && screens[0].code == kTabletCode && screens[0].deviceId.empty(), "a typed code is kept once, however it was typed, with no screen yet");
    Check(!screens.empty() && screens[0].added.size() == 10, "with the day it was typed");
}

static void AMistypedCodeIsRefusedAtOnce() {
    ScreenList list = FreshList("mistyped");
    for (const char* wrong : {"k7mq-x2hd-9vwa", "k7mq-x2hd-9vwa-3bn0", ""}) {
        bool refused = false;
        try {
            list.Add(wrong);
        } catch (const std::runtime_error&) {
            refused = true;
        }
        Check(refused, std::string("not a code: \"") + wrong + "\"");
    }
    Check(list.Read().empty(), "and nothing was kept");
}

static void TheScreenThatFitsACodeOwnsItFromThenOn() {
    ScreenList list = FreshList("claimed");
    list.Add(kTabletCode);
    Check(!list.ClaimCode("tv", "TV", Only(kTvCode)), "a screen that fits no code gets none");
    Check(list.ClaimCode("tablet", "SM-X920", Only(kTabletCode)) == kTabletCode, "the screen that fits the typed code gets it");
    const auto screens = list.Read();
    Check(screens.size() == 1 && screens[0].deviceId == "tablet" && screens[0].name == "SM-X920", "and the list now says whose it is");
    Check(!list.ClaimCode("tv", "TV", Only(kTabletCode)), "another screen cannot use a code that is already someone's");
    Check(list.ClaimCode("tablet", "SM-X920", Only(kTabletCode)) == kTabletCode, "its owner fits it every time");
}

static void AScreenWhoseAppWasInstalledAgainPairsAnew() {
    ScreenList list = FreshList("again");
    list.Add(kTabletCode);
    list.ClaimCode("tablet", "SM-X920", Only(kTabletCode));
    Check(!list.ClaimCode("tablet", "SM-X920", Only(kTvCode)), "its new code fits nothing until it has been typed");
    list.Add(kTvCode);
    Check(list.ClaimCode("tablet", "SM-X920", Only(kTvCode)) == kTvCode, "then it fits");
    const auto screens = list.Read();
    Check(screens.size() == 1 && screens[0].code == kTvCode, "and the code it had is gone, so it is not left as a second way in");
}

static void AScreenIsForgottenByItsCode() {
    ScreenList list = FreshList("forgotten");
    list.Add(kTabletCode);
    list.Add(kTvCode);
    Check(list.Forget("ABCD-efgh-ijkm-npqr") && list.Read().size() == 1 && list.Read()[0].code == kTabletCode, "the named screen goes and the other stays");
    Check(!list.Forget(kTvCode), "forgetting it twice says so");
}

static void AScreensNameCannotAddALineOrAColumn() {
    ScreenList list = FreshList("names");
    list.Add(kTabletCode);
    list.ClaimCode("tablet", std::string("SM\tX920\n") + kTvCode + "\t\t2026-01-01\tsneaked in", Only(kTabletCode));
    const auto screens = list.Read();
    Check(screens.size() == 1 && screens[0].deviceId == "tablet", "a name with tabs and line breaks stays one screen");
}

static void TheFileCanBeEditedByHand() {
    const std::filesystem::path file = ScratchRoot() / "edited" / "screens.txt";
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << "# my screens\r\n\r\nK7MQ-X2HD-9VWA-3BNP\ttablet\t2026-11-28\tSM-X920\r\n";
    const auto screens = ScreenList(file).Read();
    Check(screens.size() == 1 && screens[0].code == kTabletCode && screens[0].name == "SM-X920", "comments, blank lines and Windows line ends are all read as intended");
}

int main() {
    ATypedCodeWaitsForItsScreen();
    AMistypedCodeIsRefusedAtOnce();
    TheScreenThatFitsACodeOwnsItFromThenOn();
    AScreenWhoseAppWasInstalledAgainPairsAnew();
    AScreenIsForgottenByItsCode();
    AScreensNameCannotAddALineOrAColumn();
    TheFileCanBeEditedByHand();
    std::filesystem::remove_all(ScratchRoot());
    std::printf(failures == 0 ? "screen list tests passed\n" : "%d screen list checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
