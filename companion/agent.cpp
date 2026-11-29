#include "agent.h"

#include "clock.h"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace aum {

namespace {

constexpr int kAcceptPollMs = 250;
// Links that may be at the door at once, not yet let in. More than this are turned away unheard, so strangers cannot use up the PC.
constexpr int kMostGreetings = 8;
// A page is several requests, each on a connection of its own.
constexpr int kMostPageRequests = 16;
constexpr DWORD kSessionEndWaitMs = 3000;
constexpr std::size_t kSessionLogsKept = 10;
constexpr std::size_t kMostWaitingScreens = 4;
// A screen that waits to be paired asks again every two seconds. It is announced once, and again only after this long.
constexpr std::int64_t kWaitingRepeatNs = 60'000'000'000;
// Once it has not asked for this long, it has gone away or been let in.
constexpr std::int64_t kWaitingForgottenNs = 15'000'000'000;
constexpr std::streamoff kLogTailBytes = 4096;
constexpr std::string_view kErrorPrefix = "error: ";
// What browser-allow.txt holds when the agent makes it: how to write it, and nothing that lets a browser in.
constexpr std::string_view kBrowserAllowTemplate =
    "# Browsers that may show this PC's screen, by the hardware (MAC) address of the device each one runs on. One address per\n"
    "# line, written 00-00-5E-00-53-01, 00:00:5e:00:53:01 or 00005E005301; whatever follows it on the line is a note. A page\n"
    "# that is refused shows the hardware address of its device. The list is read at every try, so a change counts at once.\n"
    "#\n"
    "# 00-00-5E-00-53-01 the car's centre screen\n"
    "#\n"
    "# A reverse proxy in front of this PC is named by its IP address. Only a proxy named here is believed when it says in\n"
    "# X-Real-IP which device a browser is on.\n"
    "#\n"
    "# proxy 192.0.2.10\n"
    "# proxy 2001:db8::10\n";

// What the session's own last words were, since they are what explains an exit code.
std::string LastErrorLine(const std::filesystem::path& log) {
    std::ifstream file(log, std::ios::binary | std::ios::ate);
    const std::streamoff size = file.tellg();
    file.seekg(std::max<std::streamoff>(0, size - kLogTailBytes));
    std::string line;
    std::string found;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind(kErrorPrefix, 0) == 0) {
            found = line.substr(kErrorPrefix.size());
        }
    }
    return found.empty() ? "the session ended without saying why; its log is " + log.string() : found;
}

// The owner's own list is never written over.
void CreateMissingBrowserAllowFile(const std::filesystem::path& file) {
    if (std::filesystem::exists(file)) {
        return;
    }
    std::ofstream created(file, std::ios::binary);
    created << kBrowserAllowTemplate;
    if (!created) {
        throw std::runtime_error("cannot write " + file.string());
    }
}

}  // namespace

Agent::Agent(AgentSettings settings, EventSink sink)
    : settings_(std::move(settings)),
      sink_(std::move(sink)),
      pcName_(PcName()),
      pcId_(PcId(settings_.stateFolder)),
      screens_(settings_.stateFolder / L"screens.txt"),
      greeter_(screens_, pcName_, pcId_),
      listener_(settings_.port, settings_.listenOn),
      responder_(settings_.port, settings_.listenOn, FindReply(pcName_, pcId_, settings_.port)) {
    if (!settings_.webFolder.empty()) {
        webFiles_.emplace(settings_.webFolder);
        CreateMissingBrowserAllowFile(settings_.stateFolder / kBrowserAllowFile);
        webListener_.emplace(settings_.webPort, settings_.listenOn);
    }
    acceptor_ = std::thread([this] { AcceptOn(listener_, &Agent::greetings_, kMostGreetings, &Agent::Greet); });
    if (webListener_) {
        pageAcceptor_ = std::thread([this] { AcceptOn(*webListener_, &Agent::pageRequests_, kMostPageRequests, &Agent::ServePage); });
    }
}

Agent::~Agent() {
    stopping_ = true;
    acceptor_.join();
    if (pageAcceptor_.joinable()) {
        pageAcceptor_.join();
    }
    std::unique_lock lock(mutex_);
    EndCurrent(lock, &Running::stopped);
    workersDone_.wait(lock, [this] { return workers_ == 0; });
}

void Agent::Tell(AgentEvent::Kind kind, const std::string& text) {
    sink_({kind, text});
}

void Agent::StartWorker(std::function<void()> work) {
    {
        const std::lock_guard lock(mutex_);
        ++workers_;
    }
    std::thread([this, work = std::move(work)] {
        work();
        const std::lock_guard lock(mutex_);
        --workers_;
        workersDone_.notify_all();
    }).detach();
}

// Each link is served on a thread of its own, at most `most` of them at once: past that, links are turned away unheard.
void Agent::AcceptOn(StreamListener& listener, int Agent::* waiting, int most, void (Agent::* serve)(const AcceptedLink&)) {
    while (!stopping_) {
        const auto link = listener.Accept(kAcceptPollMs);
        if (!link) {
            continue;
        }
        {
            const std::lock_guard lock(mutex_);
            if (this->*waiting >= most) {
                closesocket(link->socket);
                continue;
            }
            ++(this->*waiting);
        }
        StartWorker([this, link = *link, waiting, serve] {
            (this->*serve)(link);
            const std::lock_guard lock(mutex_);
            --(this->*waiting);
        });
    }
}

void Agent::ServePage(const AcceptedLink& link) {
    const auto access = [this](const std::string& peerAddress, const std::string* realIp, std::string_view host) {
        return DecideBrowserAccess(peerAddress, realIp, host, AllowedBrowsers(), HardwareAddressOf);
    };
    const auto page = ServeWebConnection(link.socket, link.peer, *webFiles_, access, [this](const std::string& line) { Tell(AgentEvent::Kind::Note, line); });
    if (!page) {
        return;
    }
    StreamConnection connection(page->socket, StreamFraming::WebSocket);
    // A page proves no pairing code: its browser was let in by the hardware address of its device, or runs on this PC itself.
    const Greeting greeting = greeter_.Greet(connection, true);
    if (greeting.result == Greeting::Result::Admitted) {
        Admit(connection, greeting.caller, page->remote);
    }
}

BrowserAllowList Agent::AllowedBrowsers() const {
    std::ifstream file(settings_.stateFolder / kBrowserAllowFile, std::ios::binary);
    return ParseBrowserAllowList(std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()));
}

void Agent::Greet(const AcceptedLink& link) {
    StreamConnection connection(link.socket);
    const Greeting greeting = greeter_.Greet(connection, link.fromThisPc);
    if (greeting.result == Greeting::Result::Unpaired) {
        NoteWaiting(greeting.caller, link.peer);
    } else if (greeting.result == Greeting::Result::Admitted) {
        Admit(connection, greeting.caller, link.peer);
    }
}

void Agent::NoteWaiting(const Caller& caller, const std::string& peer) {
    bool announce = false;
    {
        const std::lock_guard lock(mutex_);
        const std::int64_t now = NowNs();
        const auto known = std::find_if(waiting_.begin(), waiting_.end(), [&](const Waiting& waiting) { return waiting.deviceId == caller.deviceId; });
        if (known == waiting_.end()) {
            waiting_.push_front({caller.deviceId, caller.name, now, now});
            if (waiting_.size() > kMostWaitingScreens) {
                waiting_.pop_back();
            }
            announce = true;
        } else {
            known->name = caller.name;
            known->askedNs = now;
            announce = now - known->toldNs > kWaitingRepeatNs;
            if (announce) {
                known->toldNs = now;
            }
        }
    }
    if (announce) {
        Tell(AgentEvent::Kind::ScreenWantsPairing, caller.name + " at " + peer + " is not paired with this PC: to let it in, type the code it shows (aum-companion pair --code <code>)");
    }
}

void Agent::Admit(StreamConnection& connection, const Caller& caller, const std::string& peer) {
    std::optional<AgentEvent> event;
    {
        std::unique_lock lock(mutex_);
        std::erase_if(waiting_, [&](const Waiting& waiting) { return waiting.deviceId == caller.deviceId; });
        if (paused_) {
            greeter_.Goodbye(connection, caller, kGoodbyePaused);
            return;
        }
        if (current_) {
            // The same device dialling again has lost its old link, whatever this PC still believes about it.
            if (current_->deviceId != caller.deviceId && !caller.takeOver) {
                greeter_.Goodbye(connection, caller, kGoodbyeBusy, current_->name);
                return;
            }
            EndCurrent(lock, &Running::replaced);
        }
        if (!greeter_.Welcome(connection, caller)) {
            return;
        }

        auto running = std::make_shared<Running>();
        running->deviceId = caller.deviceId;
        running->name = caller.name;
        running->log = NewSessionLog();
        const StreamFraming framing = connection.Framing();
        const SOCKET socket = connection.Release();
        try {
            running->session = std::make_unique<SessionProcess>(settings_.sessionProgram, socket, framing, caller.hello, settings_.sessionOptions, running->log);
            current_ = running;
            event = AgentEvent{AgentEvent::Kind::ScreenConnected, caller.name + " at " + peer + " is the monitor now"};
        } catch (const std::exception& error) {
            StreamConnection stillOurs(socket, framing);
            greeter_.Goodbye(stillOurs, caller, kGoodbyeFailed, error.what());
            event = AgentEvent{AgentEvent::Kind::SessionFailed, caller.name + ": " + error.what()};
        }
        if (current_ == running) {
            lock.unlock();
            StartWorker([this, running] { WatchUntilEnded(running); });
        }
    }
    Tell(event->kind, event->text);
}

void Agent::WatchUntilEnded(std::shared_ptr<Running> running) {
    running->session->WaitForEnd(INFINITE);
    AgentEvent event;
    {
        const std::lock_guard lock(mutex_);
        if (current_ == running) {
            current_.reset();
        }
        if (running->replaced) {
            event = {AgentEvent::Kind::Note, running->name + " made way for another screen"};
        } else if (running->stopped) {
            event = {AgentEvent::Kind::ScreenLeft, running->name + " is no longer the monitor: the session was stopped on this PC"};
        } else if (running->session->ExitCode() != 0) {
            event = {AgentEvent::Kind::SessionFailed, running->name + ": " + LastErrorLine(running->log)};
        } else {
            event = {AgentEvent::Kind::ScreenLeft, running->name + " is no longer the monitor"};
        }
    }
    Tell(event.kind, event.text);
}

void Agent::EndCurrent(std::unique_lock<std::mutex>&, bool Running::* why) {
    if (!current_) {
        return;
    }
    (*current_).*why = true;
    if (why == &Running::stopped) {
        current_->session->Stop();
        if (!current_->session->WaitForEnd(kSessionEndWaitMs)) {
            current_->session->Kill();
        }
    } else {
        current_->session->Kill();
    }
    // The driver unplugs the monitor when this process is gone, and the next session waits for that.
    current_->session->WaitForEnd(kSessionEndWaitMs);
    current_.reset();
}

AgentStatus Agent::Status() {
    const std::lock_guard lock(mutex_);
    const std::int64_t now = NowNs();
    std::erase_if(waiting_, [&](const Waiting& waiting) { return now - waiting.askedNs > kWaitingForgottenNs; });
    AgentStatus status;
    status.paused = paused_;
    status.showingOn = current_ ? current_->name : std::string{};
    for (const Waiting& waiting : waiting_) {
        status.waitingToPair.push_back(waiting.name);
    }
    return status;
}

void Agent::StopSession() {
    std::unique_lock lock(mutex_);
    EndCurrent(lock, &Running::stopped);
}

void Agent::SetPaused(bool paused) {
    std::unique_lock lock(mutex_);
    paused_ = paused;
    if (paused) {
        EndCurrent(lock, &Running::stopped);
    }
}

std::filesystem::path Agent::NewSessionLog() const {
    const std::filesystem::path folder = settings_.stateFolder / L"logs";
    std::filesystem::create_directories(folder);
    std::vector<std::filesystem::path> logs;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        if (entry.path().extension() == L".log") {
            logs.push_back(entry.path());
        }
    }
    // Their names sort by time, so the oldest come first.
    std::sort(logs.begin(), logs.end());
    for (std::size_t index = 0; index + kSessionLogsKept <= logs.size(); ++index) {
        std::error_code ignored;
        std::filesystem::remove(logs[index], ignored);
    }

    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    wchar_t name[40];
    std::wcsftime(name, ARRAYSIZE(name), L"session-%Y%m%d-%H%M%S.log", &local);
    return folder / name;
}

}  // namespace aum
