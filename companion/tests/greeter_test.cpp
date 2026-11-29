#include "../greeter.h"

#include "../key_values.h"
#include "loopback_link.h"

#include <windows.h>

#include <cstdio>
#include <string>
#include <thread>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr const char* kCode = "k7mqx2hd9vwa3bnp";
static constexpr const char* kOtherCode = "abcdefghijkmnpqr";
static constexpr const char* kPcName = "DESK";
static constexpr const char* kPcId = "0011223344556677";
static constexpr int kStrangerTimeoutMs = 200;

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-greeter-test-" + std::to_string(GetCurrentProcessId()));
}

static std::string TextOf(const Packet& packet) {
    return {packet.payload.begin(), packet.payload.end()};
}

// One greeting with the test playing the screen. `screen` runs on the test's thread, the PC's Greet on another.
struct Exchange {
    ScreenList screens;
    Greeter greeter;
    Greeting greeting;

    explicit Exchange(const char* name) : screens(ScratchRoot() / name / "screens.txt"), greeter(screens, kPcName, kPcId, kStrangerTimeoutMs) {}

    // `busyWith` is the screen the PC is already showing on; empty lets the caller in.
    template <typename Screen>
    void Run(bool fromThisPc, const std::string& busyWith, Screen&& screen) {
        const LoopbackLink link = MakeLoopbackLink();
        StreamConnection screenEnd(link.screen);
        std::thread pc([&] {
            StreamConnection pcEnd(link.pc);
            greeting = greeter.Greet(pcEnd, fromThisPc);
            if (greeting.result != Greeting::Result::Admitted) {
                return;
            }
            if (busyWith.empty()) {
                greeter.Welcome(pcEnd, greeting.caller);
            } else {
                greeter.Goodbye(pcEnd, greeting.caller, kGoodbyeBusy, busyWith);
            }
        });
        screen(screenEnd);
        pc.join();
    }
};

static std::string HelloOf(const std::string& deviceId, const std::string& extra = {}) {
    return "protocol=2\nmodel=SM-X920\ndeviceId=" + deviceId + "\n" + extra;
}

// What a paired screen does: read the challenge, answer with a nonce and the proof of `code`.
static LinkNonce AnswerChallenge(StreamConnection& screen, const std::string& code, LinkNonce& challenge, const std::string& extra = {}) {
    Packet packet;
    Check(screen.Read(packet) && packet.type == PacketType::Challenge && packet.payload.size() == kChallengeBytes, "the PC speaks first, with a challenge");
    std::copy_n(packet.payload.begin(), std::min(packet.payload.size(), challenge.size()), challenge.begin());
    LinkNonce nonce;
    FillRandom(nonce);
    screen.SendText(PacketType::Hello, HelloOf("tablet", "nonce=" + ToHex(nonce) + "\nproof=" + ToHex(ScreenProof(code, challenge, nonce)) + "\n" + extra));
    return nonce;
}

static void ALinkFromThisPcProvesNothing() {
    Exchange exchange("local");
    exchange.Run(true, {}, [](StreamConnection& screen) {
        screen.SendText(PacketType::Hello, HelloOf("tablet"));
        Packet packet;
        Check(screen.Read(packet) && packet.type == PacketType::Welcome, "it is welcomed");
        const auto welcome = ParseKeyValues(TextOf(packet));
        Check(ValueOr(welcome, "pc") == kPcName && ValueOr(welcome, "pcId") == kPcId && welcome.count("proof") == 0, "with the PC's name and id, and no proof either way");
    });
    Check(exchange.greeting.result == Greeting::Result::Admitted && exchange.greeting.caller.deviceId == "tablet" && exchange.greeting.caller.name == "SM-X920" &&
              exchange.greeting.caller.code.empty() && !exchange.greeting.caller.takeOver,
          "the PC knows who called");
    Check(exchange.greeting.caller.hello == HelloOf("tablet"), "and keeps the hello as it arrived, for the session");
}

static void APairedScreenAndThePcProveTheCodeToEachOther() {
    Exchange exchange("paired");
    exchange.screens.Add(kCode);
    exchange.Run(false, {}, [](StreamConnection& screen) {
        LinkNonce challenge{};
        const LinkNonce nonce = AnswerChallenge(screen, kCode, challenge, "takeOver=true\n");
        Packet packet;
        Check(screen.Read(packet) && packet.type == PacketType::Welcome, "a screen whose proof fits a typed code is welcomed");
        Check(ValueOr(ParseKeyValues(TextOf(packet)), "proof") == ToHex(PcProof(kCode, nonce, challenge)), "and the PC proves that it holds the code too");
    });
    Check(exchange.greeting.result == Greeting::Result::Admitted && exchange.greeting.caller.code == kCode && exchange.greeting.caller.takeOver, "the PC admits it and sees the take-over wish");
    const auto screens = exchange.screens.Read();
    Check(screens.size() == 1 && screens[0].deviceId == "tablet", "the typed code is that screen's from now on");
}

static void AKnownScreenThatIsTurnedAwayIsGivenProofWithTheReason() {
    Exchange exchange("busy");
    exchange.screens.Add(kCode);
    exchange.Run(false, "TV", [](StreamConnection& screen) {
        LinkNonce challenge{};
        const LinkNonce nonce = AnswerChallenge(screen, kCode, challenge);
        Packet packet;
        Check(screen.Read(packet) && packet.type == PacketType::Goodbye, "it gets a goodbye");
        const auto goodbye = ParseKeyValues(TextOf(packet));
        Check(ValueOr(goodbye, "reason") == kGoodbyeBusy && ValueOr(goodbye, "detail") == "TV", "that names the screen the PC is showing on");
        Check(ValueOr(goodbye, "proof") == ToHex(PcProof(kCode, nonce, challenge)), "with the proof that lets the screen believe it");
    });

    exchange.Run(true, "TV", [](StreamConnection& screen) {
        screen.SendText(PacketType::Hello, HelloOf("tablet"));
        Packet packet;
        Check(screen.Read(packet) && packet.type == PacketType::Goodbye && ParseKeyValues(TextOf(packet)).count("proof") == 0,
              "a link from this PC is turned away without proof, as it was let in without any");
    });
}

static void AScreenWithoutAFittingCodeIsToldToPair() {
    Exchange exchange("unpaired");
    exchange.screens.Add(kOtherCode);
    exchange.Run(false, {}, [](StreamConnection& screen) {
        LinkNonce challenge{};
        AnswerChallenge(screen, kCode, challenge);
        Packet packet;
        Check(screen.Read(packet) && packet.type == PacketType::Goodbye, "it gets a goodbye instead of a welcome");
        const auto goodbye = ParseKeyValues(TextOf(packet));
        Check(ValueOr(goodbye, "reason") == kGoodbyeUnpaired && ValueOr(goodbye, "pc") == kPcName && goodbye.count("proof") == 0,
              "that says it is not paired, and with which PC, with no proof, since the PC holds no code of this screen");
        Check(TextOf(packet).find(kOtherCode) == std::string::npos, "and gives no code away");
    });
    Check(exchange.greeting.result == Greeting::Result::Unpaired && exchange.greeting.caller.name == "SM-X920", "the PC can say which screen is waiting to be paired");
    Check(exchange.screens.Read()[0].deviceId.empty(), "the code that did not fit stays unclaimed");
}

static void AScreenThatProvesNothingOverTheNetworkIsTurnedAway() {
    Exchange exchange("noproof");
    exchange.screens.Add(kCode);
    exchange.Run(false, {}, [](StreamConnection& screen) {
        Packet packet;
        screen.Read(packet);
        screen.SendText(PacketType::Hello, HelloOf("tablet"));
        Check(screen.Read(packet) && packet.type == PacketType::Goodbye && ValueOr(ParseKeyValues(TextOf(packet)), "reason") == kGoodbyeFailed, "a hello without proof fails, with the reason");
    });
    Check(exchange.greeting.result == Greeting::Result::Broken, "and is not admitted");

    exchange.Run(false, {}, [](StreamConnection& screen) {
        Packet packet;
        screen.Read(packet);
        screen.SendText(PacketType::Hello, "protocol=2\nmodel=nameless\nnonce=00\nproof=00\n");
        Check(screen.Read(packet) && packet.type == PacketType::Goodbye, "nor is a hello that does not say which device it is");
    });
    Check(exchange.greeting.result == Greeting::Result::Broken, "whatever else it says");
}

static void AStrangerCannotHoldTheDoor() {
    Exchange exchange("stranger");
    exchange.Run(false, {}, [](StreamConnection& screen) {
        Packet packet;
        screen.Read(packet);
        Check(!screen.Read(packet), "a link that says nothing is closed once the time has passed");
    });
    Check(exchange.greeting.result == Greeting::Result::Broken, "and nobody is admitted");

    exchange.Run(false, {}, [](StreamConnection& screen) {
        Packet packet;
        screen.Read(packet);
        screen.SendText(PacketType::Hello, std::string(64 * 1024, 'x'));
        Check(!screen.Read(packet), "a hello far larger than any real one is not read");
    });
    Check(exchange.greeting.result == Greeting::Result::Broken, "and admits nobody");

    exchange.Run(false, {}, [](StreamConnection& screen) {
        Packet packet;
        screen.Read(packet);
        screen.Send(PacketType::Ready, 0, 0, nullptr, 0);
        Check(!screen.Read(packet), "anything but a hello ends the link");
    });
    Check(exchange.greeting.result == Greeting::Result::Broken, "without an answer");
}

int main() {
    StartWinsockOrExit();
    ALinkFromThisPcProvesNothing();
    APairedScreenAndThePcProveTheCodeToEachOther();
    AKnownScreenThatIsTurnedAwayIsGivenProofWithTheReason();
    AScreenWithoutAFittingCodeIsToldToPair();
    AScreenThatProvesNothingOverTheNetworkIsTurnedAway();
    AStrangerCannotHoldTheDoor();
    std::filesystem::remove_all(ScratchRoot());
    std::printf(failures == 0 ? "greeter tests passed\n" : "%d greeter checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
