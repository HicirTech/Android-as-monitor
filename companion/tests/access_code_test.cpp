#include "../access_code.h"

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

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-access-code-test-" + std::to_string(GetCurrentProcessId()));
}

static std::string FirstLine(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

static void AGeneratedCodeHasTheAgreedShape() {
    Check(IsGeneratedCode("k7mqx2hd9vwa3bnp"), "16 characters, all from the alphabet");
    Check(GroupCode("k7mqx2hd9vwa3bnp") == "k7mq-x2hd-9vwa-3bnp", "shown in groups of four");
    Check(!IsGeneratedCode("k7mqx2hd9vwa3bn") && !IsGeneratedCode("k7mqx2hd9vwa3bn0"), "a short code or a foreign character is not a generated code");
}

static void AMissingFileGetsWhatIsMadeAndLaterStartsReuseIt() {
    const std::filesystem::path path = ScratchRoot() / "fresh" / "nested" / "pc-id.txt";
    const std::string made = FirstLineOrCreate(path, [] { return std::string("made-first"); });
    Check(made == "made-first" && FirstLine(path) == made, "what is made is written where it was asked for");
    Check(FirstLineOrCreate(path, [] { return std::string("made-again"); }) == made, "the next start reads it");
}

static void ALineTheUserWroteIsKept() {
    const std::filesystem::path path = ScratchRoot() / "chosen" / "pc-id.txt";
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "chosen-by-hand\r\nnotes\r\n";
    Check(FirstLineOrCreate(path, [] { return std::string("made"); }) == "chosen-by-hand", "its first line is kept, whatever line ending follows it");
}

static void TheStateFolderIsInTheHomeFolder() {
    const std::wstring folder = StateFolder().wstring();
    wchar_t home[MAX_PATH];
    GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    Check(folder.rfind(home, 0) == 0 && folder.find(L"AppData") == std::wstring::npos,
          "which Windows never redirects for packaged apps the way it does AppData");
}

int main() {
    AGeneratedCodeHasTheAgreedShape();
    AMissingFileGetsWhatIsMadeAndLaterStartsReuseIt();
    ALineTheUserWroteIsKept();
    TheStateFolderIsInTheHomeFolder();
    std::filesystem::remove_all(ScratchRoot());
    std::printf(failures == 0 ? "access code tests passed\n" : "%d access code checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
