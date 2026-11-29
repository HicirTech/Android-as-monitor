#pragma once

#include "link_auth.h"
#include "screen_list.h"
#include "stream_connection.h"

#include <string>
#include <string_view>

namespace aum {

// A screen that has said who it is.
struct Caller {
    std::string hello;  // as it arrived, for whoever runs the session
    std::string deviceId;
    std::string name;
    bool takeOver = false;
    // The pairing code its proof fitted. Empty on a trusted link, which proves nothing.
    std::string code;
    LinkNonce challenge{};
    LinkNonce nonce{};
};

struct Greeting {
    enum class Result {
        Admitted,  // the caller may become the monitor; it still waits for a Welcome or a Goodbye
        Unpaired,  // no pairing code fits it; it has been told so and the link is finished
        Broken,    // the link ended or did not speak the protocol
    };
    Result result = Result::Broken;
    Caller caller;
};

// Tells a screen why its link ends, right before it does.
void SendGoodbye(StreamConnection& link, std::string_view pcName, const char* reason, const std::string& detail = {});

// The PC's side of the first exchange on a link, as stream_protocol.h describes it: who is asking, and over the network,
// whether it holds a pairing code this PC knows.
class Greeter {
public:
    // Long enough for a screen on a slow link, short enough that a stranger cannot hold a place at the door.
    static constexpr int kHelloTimeoutMs = 5000;

    Greeter(ScreenList& screens, std::string pcName, std::string pcId, int helloTimeoutMs = kHelloTimeoutMs);

    // `trusted` is a link that has nothing to prove: through adb, from this PC itself, or from a browser page this PC let in.
    Greeting Greet(StreamConnection& link, bool trusted) const;

    // Accepts the caller, proving to a screen on the network that this PC holds its code too.
    bool Welcome(StreamConnection& link, const Caller& caller) const;
    // Turns the caller away. A screen on the network believes the reason only with the same proof a Welcome carries.
    void Goodbye(StreamConnection& link, const Caller& caller, const char* reason, const std::string& detail = {}) const;

private:
    std::string ProofLine(const Caller& caller) const;

    ScreenList& screens_;
    std::string pcName_;
    std::string pcId_;
    int helloTimeoutMs_;
};

}  // namespace aum
