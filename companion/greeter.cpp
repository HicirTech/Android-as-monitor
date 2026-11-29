#include "greeter.h"

#include "key_values.h"

#include <algorithm>

namespace aum {

namespace {

// A real Hello is under 2 KiB. This is what a link may make the PC read before it has proved anything.
constexpr std::uint32_t kLargestHelloBytes = 16 * 1024;
// Slows down whoever tries codes one after another, without a real screen noticing: it shows its pairing instructions meanwhile.
constexpr DWORD kRefusalDelayMs = 500;

bool ReadNonce(const std::map<std::string, std::string>& fields, const char* key, LinkNonce& nonce) {
    const auto bytes = FromHex(ValueOr(fields, key));
    if (!bytes || bytes->size() != nonce.size()) {
        return false;
    }
    std::copy(bytes->begin(), bytes->end(), nonce.begin());
    return true;
}

}  // namespace

void SendGoodbye(StreamConnection& link, std::string_view pcName, const char* reason, const std::string& detail) {
    link.SendText(PacketType::Goodbye, KeyValueLine("reason", reason) + KeyValueLine("pc", pcName) + KeyValueLine("detail", detail));
}

Greeter::Greeter(ScreenList& screens, std::string pcName, std::string pcId, int helloTimeoutMs)
    : screens_(screens), pcName_(std::move(pcName)), pcId_(std::move(pcId)), helloTimeoutMs_(helloTimeoutMs) {}

Greeting Greeter::Greet(StreamConnection& link, bool trusted) const {
    Greeting greeting;
    Caller& caller = greeting.caller;
    if (!trusted) {
        FillRandom(caller.challenge);
        if (!link.Send(PacketType::Challenge, 0, 0, caller.challenge.data(), static_cast<std::uint32_t>(caller.challenge.size()))) {
            return greeting;
        }
    }

    link.SetReadTimeout(helloTimeoutMs_);
    Packet packet;
    if (!link.Read(packet, kLargestHelloBytes) || packet.type != PacketType::Hello) {
        return greeting;
    }
    link.SetReadTimeout(0);

    caller.hello.assign(packet.payload.begin(), packet.payload.end());
    const auto fields = ParseKeyValues(caller.hello);
    caller.deviceId = ValueOr(fields, "deviceId");
    caller.name = ValueOr(fields, "model", "a screen");
    caller.takeOver = ValueOr(fields, "takeOver") == "true";
    if (caller.deviceId.empty()) {
        SendGoodbye(link, pcName_, kGoodbyeFailed, "the screen did not say which device it is");
        return greeting;
    }
    if (trusted) {
        greeting.result = Greeting::Result::Admitted;
        return greeting;
    }

    LinkNonce proof;
    if (!ReadNonce(fields, "nonce", caller.nonce) || !ReadNonce(fields, "proof", proof)) {
        SendGoodbye(link, pcName_, kGoodbyeFailed, "the screen sent no proof of its pairing code: its app is older than this PC's");
        return greeting;
    }
    const auto code = screens_.ClaimCode(caller.deviceId, caller.name, [&](const std::string& candidate) {
        return SameBytes(ScreenProof(candidate, caller.challenge, caller.nonce), proof);
    });
    if (!code) {
        Sleep(kRefusalDelayMs);
        SendGoodbye(link, pcName_, kGoodbyeUnpaired);
        greeting.result = Greeting::Result::Unpaired;
        return greeting;
    }
    caller.code = *code;
    greeting.result = Greeting::Result::Admitted;
    return greeting;
}

std::string Greeter::ProofLine(const Caller& caller) const {
    return caller.code.empty() ? std::string{} : KeyValueLine("proof", ToHex(PcProof(caller.code, caller.nonce, caller.challenge)));
}

bool Greeter::Welcome(StreamConnection& link, const Caller& caller) const {
    return link.SendText(PacketType::Welcome, KeyValueLine("pc", pcName_) + KeyValueLine("pcId", pcId_) + ProofLine(caller));
}

void Greeter::Goodbye(StreamConnection& link, const Caller& caller, const char* reason, const std::string& detail) const {
    link.SendText(PacketType::Goodbye, KeyValueLine("reason", reason) + KeyValueLine("pc", pcName_) + KeyValueLine("detail", detail) + ProofLine(caller));
}

}  // namespace aum
