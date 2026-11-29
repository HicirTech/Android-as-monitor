#include "../digest.h"

#include <cstdio>
#include <string>
#include <utility>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static void TheHashesMatchTheirPublishedExamples() {
    Check(ToHex(Sha256(AsBytes("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of abc, from FIPS 180");
    Check(ToHex(Sha1(AsBytes("abc"))) == "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA-1 of abc, from FIPS 180");
    Check(ToHex(HmacSha256("Jefe", {AsBytes("what do ya want for nothing?")})) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
          "HMAC-SHA256, test case 2 of RFC 4231");
}

static void PartsAreHashedAsIfJoined() {
    Check(HmacSha256("Jefe", {AsBytes("what do ya "), AsBytes("want for "), AsBytes("nothing?")}) == HmacSha256("Jefe", {AsBytes("what do ya want for nothing?")}),
          "a message in parts gives the digest of the whole message");
}

static void HexGoesBothWays() {
    const std::uint8_t bytes[] = {0x00, 0x1f, 0xa0, 0xff};
    Check(ToHex(bytes) == "001fa0ff", "bytes become lower-case hex");
    const auto back = FromHex("001FA0ff");
    Check(back && back->size() == 4 && (*back)[1] == 0x1f && (*back)[3] == 0xff, "hex of either case becomes the bytes again");
    Check(FromHex("") && FromHex("")->empty(), "no digits are no bytes");
    Check(!FromHex("abc"), "half a byte is refused");
    Check(!FromHex("zz"), "what is no hex digit is refused");
}

static void Base64MatchesRfc4648() {
    const std::pair<const char*, const char*> examples[] = {{"", ""},          {"f", "Zg=="},        {"fo", "Zm8="},        {"foo", "Zm9v"},
                                                            {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}};
    for (const auto& [plain, encoded] : examples) {
        Check(ToBase64(AsBytes(plain)) == encoded, std::string("base64 of \"") + plain + "\"");
    }
}

static void ComparingTellsOnlyEqualOrNot() {
    Check(SameBytes(AsBytes("proof"), AsBytes("proof")), "equal bytes are the same");
    Check(!SameBytes(AsBytes("proof"), AsBytes("proog")), "one different byte is not");
    Check(!SameBytes(AsBytes("proof"), AsBytes("proo")), "nor is a different length");
}

static void RandomBytesDiffer() {
    std::array<std::uint8_t, 32> first{};
    std::array<std::uint8_t, 32> second{};
    FillRandom(first);
    FillRandom(second);
    Check(first != second, "two random fills differ");
    Check(first != std::array<std::uint8_t, 32>{}, "and a fill is not left as zeros");
}

int main() {
    TheHashesMatchTheirPublishedExamples();
    PartsAreHashedAsIfJoined();
    HexGoesBothWays();
    Base64MatchesRfc4648();
    ComparingTellsOnlyEqualOrNot();
    RandomBytesDiffer();
    std::printf(failures == 0 ? "digest tests passed\n" : "%d digest checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
