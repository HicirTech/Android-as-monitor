#include "../latency_stats.h"

#include <io.h>
#include <process.h>

#include <cstdio>
#include <filesystem>
#include <string>

using namespace aum;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr std::int64_t kMs = 1'000'000;
static constexpr std::int64_t kSecond = 1'000'000'000;

// A summary prints its stage table, which is no part of a test's output.
static RunSummary SummarizeQuietly(LatencyStats& stats) {
    std::fflush(stdout);
    const int console = _dup(_fileno(stdout));
    FILE* nowhere = nullptr;
    freopen_s(&nowhere, "NUL", "w", stdout);
    const RunSummary summary = stats.Summarize();
    std::fflush(stdout);
    _dup2(console, _fileno(stdout));
    _close(console);
    return summary;
}

// A frame as the PC follows it until it is on the link, 1 ms a stage.
static void SendFrame(LatencyStats& stats, std::uint64_t frameId, std::int64_t capturedNs) {
    stats.OnSubmitted(frameId, capturedNs, capturedNs + kMs, capturedNs + 2 * kMs);
    stats.OnEncoded(frameId, capturedNs + 3 * kMs, 1000);
    stats.OnSent(frameId, capturedNs + 4 * kMs);
}

static void AFrameTheScreenDroppedIsNotCountedAsDecoded() {
    LatencyStats stats(nullptr);
    // The screen's clock runs with the PC's here: a ping answered at once.
    stats.OnPong(0, 0, 0);
    for (std::uint64_t frameId = 1; frameId <= 4; ++frameId) {
        SendFrame(stats, frameId, static_cast<std::int64_t>(frameId) * 10 * kMs);
    }
    const auto arrived = [](std::uint64_t frameId) { return static_cast<std::int64_t>(frameId) * 10 * kMs + 5 * kMs; };

    stats.OnPhoneStats(1, {arrived(1), arrived(1) + kMs, arrived(1) + 2 * kMs, arrived(1) + 8 * kMs});
    Check(SummarizeQuietly(stats).skippedByPhone == 0, "a frame that was decoded and shown is not a skipped one");

    stats.OnPhoneStats(2, {arrived(2), arrived(2) + kMs, arrived(2) + 2 * kMs, 0});
    Check(SummarizeQuietly(stats).skippedByPhone == 1, "a frame that was decoded and then given no vsync is");

    stats.OnPhoneStats(3, {arrived(3), 0, 0, 0});
    stats.OnPhoneStats(4, {arrived(4), arrived(4) + kMs, 0, 0});
    const RunSummary summary = SummarizeQuietly(stats);
    Check(summary.skippedByPhone == 3, "and so is one the screen dropped before decoding it, on arrival or out of its decoder's queue");
    // Two decoded frames give a rate; four would give another, since the rate runs from the first report to the last.
    Check(summary.decodedFps > 0, "the frames that were decoded still give a decoding rate");
}

static void APingThatStoodBehindAFrameDoesNotSetTheClocks() {
    LatencyStats stats(nullptr);
    // The screen's clock is a second ahead of the PC's, and a ping takes 2 ms each way unless it is held up on its way there.
    const auto ping = [&](std::int64_t sentNs, std::int64_t thereNs, std::int64_t heldUpNs) {
        stats.OnPong(sentNs, sentNs + thereNs + heldUpNs + kSecond, sentNs + 2 * thereNs + heldUpNs);
    };
    // The first is a little faster than all that follow, so it is the best for as long as it is kept.
    ping(0, 2 * kMs - kMs / 10, 0);
    for (std::int64_t sentNs = 200 * kMs; sentNs <= 5 * kSecond; sentNs += 200 * kMs) {
        ping(sentNs, 2 * kMs, 0);
    }
    // The first one after the best has expired stood behind a frame for 12 ms.
    ping(5200 * kMs, 2 * kMs, 12 * kMs);
    Check(stats.LinkDelayNs() == 2 * kMs, "the link's own delay stays that of the pings that stood behind nothing, " + std::to_string(stats.LinkDelayNs() / 1000) + " us");
    Check(stats.PcTimeOf(kSecond + 7 * kSecond) == 7 * kSecond, "and a time on the screen's clock is still the same time on the PC's");
}

static void AFrameIsTimedFromTheFastestWayThere() {
    LatencyStats stats(nullptr);
    // The screen's clock is a second ahead. A ping takes 2 ms there and 4 ms back.
    const auto ping = [&](std::int64_t sentNs, std::int64_t thereNs, std::int64_t backNs) {
        stats.OnPong(sentNs, sentNs + thereNs + kSecond, sentNs + thereNs + backNs);
    };
    for (std::int64_t sentNs = 0; sentNs < kSecond; sentNs += 50 * kMs) {
        ping(sentNs, 2 * kMs, 4 * kMs);
    }
    // One stood behind a frame for 3 ms on its way there and came back faster than any other: the fastest round trip of all.
    ping(kSecond, 5 * kMs, kMs / 2);
    // A frame that leaves the PC at 2 s and is held up nowhere is on the screen 2 ms later.
    const std::int64_t arrivedOnScreenNs = 2 * kSecond + 2 * kMs + kSecond;
    const std::int64_t leftNs = *stats.PcTimeOf(arrivedOnScreenNs) - stats.LinkDelayNs();
    Check(leftNs == 2 * kSecond, "a frame that was held up nowhere took no longer than the fastest ping's way there, whatever that ping's way back, off by " +
                                     std::to_string((leftNs - 2 * kSecond) / 1000) + " us");
}

static void TheTimeAFrameIsHeldBackIsNotDecoding() {
    // The stage times of a frame are what the per-frame file holds.
    const std::filesystem::path path = std::filesystem::temp_directory_path() / ("aum-latency-stats-test-" + std::to_string(_getpid()) + ".csv");
    FILE* csv = nullptr;
    _wfopen_s(&csv, path.c_str(), L"w+");
    {
        LatencyStats stats(csv);
        stats.OnPong(0, 0, 0);
        SendFrame(stats, 1, 10 * kMs);
        // It arrived at 15 ms, was held 250 ms for its sound, took 1 ms to decode and was shown 8 ms after that.
        const std::int64_t arrivedNs = 15 * kMs;
        stats.OnPhoneStats(1, {arrivedNs, arrivedNs + 250 * kMs, arrivedNs + 251 * kMs, arrivedNs + 259 * kMs});
    }
    std::rewind(csv);
    char header[256]{};
    double decodeMs = -1;
    double totalMs = -1;
    const bool read = std::fgets(header, sizeof(header), csv) != nullptr &&
                      std::fscanf(csv, "%*u,%*u,%*lf,%*lf,%*lf,%*lf,%*lf,%lf,%*lf,%lf", &decodeMs, &totalMs) == 2;
    std::fclose(csv);
    std::filesystem::remove(path);
    Check(read && decodeMs == 1.0, "a frame the screen held back for 250 ms and decoded in 1 ms took 1 ms to decode, not " + std::to_string(decodeMs));
    Check(read && totalMs == 264.0, "and from its capture to its vsync the hold counts in full, " + std::to_string(totalMs) + " ms");
}

int main() {
    AFrameTheScreenDroppedIsNotCountedAsDecoded();
    APingThatStoodBehindAFrameDoesNotSetTheClocks();
    AFrameIsTimedFromTheFastestWayThere();
    TheTimeAFrameIsHeldBackIsNotDecoding();
    std::printf(failures == 0 ? "latency stats tests passed\n" : "%d latency stats checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
