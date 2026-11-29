#include "../link_auth.h"

#include <cstdio>
#include <string>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr const char* kCode = "k7mqx2hd9vwa3bnp";

static LinkNonce Counting(std::uint8_t first) {
    LinkNonce bytes;
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        bytes[index] = static_cast<std::uint8_t>(first + index);
    }
    return bytes;
}

// The app's LinkAuthTest.kt checks the same two values, so the PC and the screen cannot drift apart unnoticed.
static void BothEndsAgreeOnTheProofs() {
    const LinkNonce challenge = Counting(0x00);
    const LinkNonce nonce = Counting(0x20);
    Check(ToHex(ScreenProof(kCode, challenge, nonce)) == "39fc4f4ef3c653cd24897eed97a99c813acad43e253846b48e6e5d59c3dfb8b6", "the screen's proof");
    Check(ToHex(PcProof(kCode, nonce, challenge)) == "fcdee870d46465e56c12d259a027390db737e26d208c4d3370b320c8949982ec", "the PC's proof");
}

static void AProofFitsOnlyItsOwnExchange() {
    const LinkNonce challenge = Counting(0x00);
    const LinkNonce nonce = Counting(0x20);
    const Sha256Digest proof = ScreenProof(kCode, challenge, nonce);
    Check(proof != ScreenProof("k7mqx2hd9vwa3bnq", challenge, nonce), "another code gives another proof");
    Check(proof != ScreenProof(kCode, Counting(0x01), nonce), "so does another challenge, which is what stops a recorded proof");
    Check(proof != ScreenProof(kCode, challenge, Counting(0x21)), "and another nonce");
    Check(proof != PcProof(kCode, nonce, challenge) && proof != PcProof(kCode, challenge, nonce), "the screen's proof cannot be sent back as the PC's");
}

int main() {
    BothEndsAgreeOnTheProofs();
    AProofFitsOnlyItsOwnExchange();
    std::printf(failures == 0 ? "link auth tests passed\n" : "%d link auth checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
