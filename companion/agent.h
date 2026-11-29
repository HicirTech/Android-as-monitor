#pragma once

#include "browser_access.h"
#include "discovery.h"
#include "greeter.h"
#include "screen_list.h"
#include "session_handoff.h"
#include "stream_connection.h"
#include "web_endpoint.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace aum {

struct AgentSettings {
    std::uint16_t port = kStreamPort;
    ListenOn listenOn = ListenOn::Network;
    // Where the paired screens, this PC's id and the session logs are kept.
    std::filesystem::path stateFolder;
    // The companion whose `session` command runs each session.
    std::filesystem::path sessionProgram;
    // Passed on to every session, such as --bitrate-mbps 150.
    std::vector<std::wstring> sessionOptions;
    // The browser client's files. Empty when no page is to be served, so that only the app can be a screen.
    std::filesystem::path webFolder;
    std::uint16_t webPort = kWebPort;
};

// Something the PC's user may want to know. Every event is a line for the log; the tray also shows some kinds as notifications.
struct AgentEvent {
    enum class Kind {
        Note,
        ScreenConnected,
        ScreenLeft,
        SessionFailed,
        ScreenWantsPairing,
    };
    Kind kind = Kind::Note;
    std::string text;
};

struct AgentStatus {
    bool paused = false;
    // The screen that is the monitor now, or empty.
    std::string showingOn;
    // Screens that asked a moment ago and fitted no pairing code, newest first: what the user is about to type a code for.
    std::vector<std::string> waitingToPair;
};

// The always-on part of the PC side. It listens for screens, lets in those that hold a pairing code this PC knows, and runs one
// session at a time, each in a process of its own. Its sink is called from its own threads.
class Agent {
public:
    using EventSink = std::function<void(const AgentEvent&)>;

    Agent(AgentSettings settings, EventSink sink);
    // Stops listening and ends the session as its user would.
    ~Agent();

    Agent(const Agent&) = delete;
    Agent& operator=(const Agent&) = delete;

    AgentStatus Status();
    // Ends the session for the PC's user. The screen is told so, and waits for a tap instead of dialling again at once.
    void StopSession();
    // While paused, no screen becomes the monitor. A session that runs is ended first.
    void SetPaused(bool paused);

    ScreenList& Screens() { return screens_; }
    // As browser-allow.txt says now: it is read again for every page, so that an address added there counts at the next try.
    BrowserAllowList AllowedBrowsers() const;
    const std::string& Name() const { return pcName_; }

private:
    struct Running {
        std::unique_ptr<SessionProcess> session;
        std::string deviceId;
        std::string name;
        std::filesystem::path log;
        // Set before the session is ended on purpose, so that its end is not reported as a failure.
        bool replaced = false;
        bool stopped = false;
    };
    struct Waiting {
        std::string deviceId;
        std::string name;
        std::int64_t askedNs = 0;
        // When the PC's user was last told about it.
        std::int64_t toldNs = 0;
    };

    void AcceptOn(StreamListener& listener, int Agent::* waiting, int most, void (Agent::* serve)(const AcceptedLink&));
    void Greet(const AcceptedLink& link);
    void ServePage(const AcceptedLink& link);
    void Admit(StreamConnection& connection, const Caller& caller, const std::string& peer);
    void NoteWaiting(const Caller& caller, const std::string& peer);
    void WatchUntilEnded(std::shared_ptr<Running> running);
    void EndCurrent(std::unique_lock<std::mutex>& lock, bool Running::* why);
    void StartWorker(std::function<void()> work);
    void Tell(AgentEvent::Kind kind, const std::string& text);
    std::filesystem::path NewSessionLog() const;

    AgentSettings settings_;
    EventSink sink_;
    std::string pcName_;
    std::string pcId_;
    ScreenList screens_;
    Greeter greeter_;
    StreamListener listener_;
    FindResponder responder_;
    std::optional<WebFiles> webFiles_;
    std::optional<StreamListener> webListener_;

    std::mutex mutex_;
    std::condition_variable workersDone_;
    int workers_ = 0;
    int greetings_ = 0;
    int pageRequests_ = 0;
    bool paused_ = false;
    std::shared_ptr<Running> current_;
    std::deque<Waiting> waiting_;

    std::atomic<bool> stopping_{false};
    std::thread acceptor_;
    std::thread pageAcceptor_;
};

}  // namespace aum
