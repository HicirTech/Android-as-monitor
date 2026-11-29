#include "session_handoff.h"

#include "command_line.h"

#include <stdexcept>

namespace aum {

namespace {

constexpr std::uint32_t kHandoffMagic = 0x534D5541;  // "AUMS"
// Raised whenever HandoffHeader changes, so that a listener and a companion from different builds refuse each other.
constexpr std::uint32_t kHandoffVersion = 1;
constexpr std::uint32_t kLargestHelloBytes = 1024 * 1024;

struct HandoffHeader {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint64_t stopEvent;
    StreamFraming framing;
    std::uint32_t helloBytes;
    WSAPROTOCOL_INFOW socket;
};

class OwnedHandle {
public:
    OwnedHandle() = default;
    explicit OwnedHandle(HANDLE handle) : handle_(handle) {}
    ~OwnedHandle() {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    OwnedHandle(const OwnedHandle&) = delete;
    OwnedHandle& operator=(const OwnedHandle&) = delete;

    HANDLE Get() const { return handle_; }
    HANDLE* Receive() { return &handle_; }
    bool Valid() const { return handle_ && handle_ != INVALID_HANDLE_VALUE; }
    HANDLE Release() {
        const HANDLE handle = handle_;
        handle_ = nullptr;
        return handle;
    }

private:
    HANDLE handle_ = nullptr;
};

[[noreturn]] void Fail(const char* what) {
    throw std::runtime_error(std::string("cannot start the session: ") + what + ", error " + std::to_string(GetLastError()));
}

bool ReadAll(HANDLE file, void* target, DWORD size) {
    auto* cursor = static_cast<char*>(target);
    while (size > 0) {
        DWORD read = 0;
        if (!ReadFile(file, cursor, size, &read, nullptr) || read == 0) {
            return false;
        }
        cursor += read;
        size -= read;
    }
    return true;
}

}  // namespace

std::filesystem::path SessionProgram() {
    return RunningProgram().parent_path() / L"aum-companion.exe";
}

SessionProcess::SessionProcess(const std::filesystem::path& program, SOCKET link, StreamFraming framing, const std::string& hello,
                               const std::vector<std::wstring>& options, const std::filesystem::path& log) {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    OwnedHandle pipeRead;
    OwnedHandle pipeWrite;
    if (!CreatePipe(pipeRead.Receive(), pipeWrite.Receive(), &inherit, 0)) {
        Fail("CreatePipe failed");
    }
    SetHandleInformation(pipeWrite.Get(), HANDLE_FLAG_INHERIT, 0);
    OwnedHandle stopEvent(CreateEventW(&inherit, TRUE, FALSE, nullptr));
    std::filesystem::create_directories(log.parent_path());
    OwnedHandle logFile(CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!stopEvent.Valid() || !logFile.Valid()) {
        Fail("its stop event or its log could not be made");
    }

    OwnedHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    // If the listener dies, so does the session, and with it the monitor: nothing is left streaming that nobody can stop.
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.Valid() || !SetInformationJobObject(job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        Fail("its job could not be made");
    }

    // Only these three handles cross: nothing else the listener holds, its listening sockets least of all.
    HANDLE inherited[] = {pipeRead.Get(), stopEvent.Get(), logFile.Get()};
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<char> attributeBuffer(attributeBytes);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes)) {
        Fail("its handle list could not be made");
    }
    const BOOL listed = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr);

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = pipeRead.Get();
    startup.StartupInfo.hStdOutput = logFile.Get();
    startup.StartupInfo.hStdError = logFile.Get();
    startup.lpAttributeList = attributes;

    std::wstring command = QuoteArgument(program.wstring()) + L" session";
    for (const std::wstring& option : options) {
        command += L" " + QuoteArgument(option);
    }
    PROCESS_INFORMATION started{};
    // Suspended until it is in the job, so that it cannot outlive the listener even for its first instant.
    const BOOL created = listed && CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE,
                                                  CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, nullptr, &startup.StartupInfo, &started);
    const DWORD createError = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    if (!created) {
        SetLastError(createError);
        Fail("the companion next to this program did not start");
    }
    OwnedHandle process(started.hProcess);
    OwnedHandle thread(started.hThread);

    HandoffHeader header{};
    header.magic = kHandoffMagic;
    header.version = kHandoffVersion;
    header.stopEvent = reinterpret_cast<std::uint64_t>(stopEvent.Get());
    header.framing = framing;
    header.helloBytes = static_cast<std::uint32_t>(hello.size());
    DWORD written = 0;
    // It runs before it is written to: it reads as the bytes come, so a hello larger than the pipe's buffer cannot block here.
    const bool handed = AssignProcessToJobObject(job.Get(), process.Get()) && ResumeThread(thread.Get()) != static_cast<DWORD>(-1) &&
                        WSADuplicateSocketW(link, started.dwProcessId, &header.socket) == 0 &&
                        WriteFile(pipeWrite.Get(), &header, sizeof(header), &written, nullptr) &&
                        WriteFile(pipeWrite.Get(), hello.data(), static_cast<DWORD>(hello.size()), &written, nullptr);
    if (!handed) {
        const DWORD handError = GetLastError();
        TerminateProcess(process.Get(), 1);
        SetLastError(handError);
        Fail("the link could not be handed to it");
    }
    // The session has its own descriptor for the link from the moment of the duplication, whether or not it has read this yet.
    closesocket(link);

    process_ = process.Release();
    job_ = job.Release();
    stopEvent_ = stopEvent.Release();
}

SessionProcess::~SessionProcess() {
    Kill();
    CloseHandle(stopEvent_);
    CloseHandle(job_);
    CloseHandle(process_);
}

void SessionProcess::Stop() {
    SetEvent(stopEvent_);
}

void SessionProcess::Kill() {
    TerminateJobObject(job_, 1);
}

bool SessionProcess::WaitForEnd(DWORD milliseconds) const {
    return WaitForSingleObject(process_, milliseconds) == WAIT_OBJECT_0;
}

DWORD SessionProcess::ExitCode() const {
    DWORD code = STILL_ACTIVE;
    GetExitCodeProcess(process_, &code);
    return code;
}

HandedLink ReceiveHandedLink() {
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    HandoffHeader header{};
    if (!ReadAll(input, &header, sizeof(header)) || header.magic != kHandoffMagic) {
        throw std::runtime_error("the session command is started by aum-agent or `aum-companion serve`, which hand it a screen's link");
    }
    if (header.version != kHandoffVersion || header.helloBytes > kLargestHelloBytes) {
        throw std::runtime_error("the listener and this companion are from different builds: install both from the same one");
    }
    HandedLink link;
    link.hello.resize(header.helloBytes);
    if (!ReadAll(input, link.hello.data(), header.helloBytes)) {
        throw std::runtime_error("the listener went away before it had handed the link over");
    }
    link.stopEvent = reinterpret_cast<HANDLE>(header.stopEvent);
    link.framing = header.framing;
    link.socket = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &header.socket, 0, 0);
    if (link.socket == INVALID_SOCKET) {
        throw std::runtime_error("cannot open the handed link, error " + std::to_string(WSAGetLastError()));
    }
    return link;
}

}  // namespace aum
