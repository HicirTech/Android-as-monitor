#include "../link_rate_control.h"

#include <cstdio>
#include <functional>
#include <queue>
#include <string>
#include <vector>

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
static constexpr std::uint32_t kCeilingBps = 100'000'000;
static constexpr Rational k60Hz{60, 1};
static constexpr Rational k120Hz{120, 1};

static std::int64_t PeriodNs(Rational refresh) {
    return static_cast<std::int64_t>(refresh.denominator * kSecond / refresh.numerator);
}

// A link that carries so many bits a second: a frame leaves once the one before it has left, and takes its size over that rate.
// The report of its arrival takes the link's own delay to come back.
class ModelLink {
public:
    ModelLink(double capacityBps, std::int64_t delayNs) : capacityBps_(capacityBps), delayNs_(delayNs) {}

    void SetCapacity(double capacityBps) { capacityBps_ = capacityBps; }
    // Nothing gets through before `untilNs`: what is sent meanwhile, frames and pings alike, waits and then passes in its order.
    void StandUntil(std::int64_t untilNs) { freeAtNs_ = std::max(freeAtNs_, untilNs); }
    // How much later than it arrived the screen says a frame arrived: a screen that is busy takes it in late.
    void SetScreenDelay(std::function<std::int64_t(std::uint64_t)> delayNs) { screenDelayNs_ = std::move(delayNs); }
    // How much later than it took a frame in the screen reports it: one that shows frames slowly reports when it has shown them.
    void SetReportDelay(std::int64_t delayNs) { reportDelayNs_ = delayNs; }

    // A ping goes behind what is on the link, and its answer takes the link's own delay to come back.
    void Ping(std::int64_t sentNs) { pongs_.push({std::max(sentNs, freeAtNs_) + 2 * delayNs_, sentNs}); }

    // Returns how long the frame takes beyond the link's own delay.
    std::int64_t Send(std::uint64_t frameId, std::int64_t readyNs, std::uint32_t bytes) {
        const std::int64_t startNs = std::max(readyNs, freeAtNs_);
        freeAtNs_ = startNs + static_cast<std::int64_t>(static_cast<double>(bytes) * 8e9 / capacityBps_);
        const std::int64_t takenInNs = freeAtNs_ + delayNs_ + (screenDelayNs_ ? screenDelayNs_(frameId) : 0);
        reports_.push({takenInNs + delayNs_ + reportDelayNs_, frameId, takenInNs});
        return freeAtNs_ - readyNs;
    }

    // Hands over every answer and every report that has come back by `nowNs`.
    void Deliver(std::int64_t nowNs, LinkRateControl& control) {
        while (!pongs_.empty() && pongs_.top().first <= nowNs) {
            control.OnLinkAnswered(pongs_.top().second);
            pongs_.pop();
        }
        while (!reports_.empty() && reports_.top().reportedNs <= nowNs) {
            const Report report = reports_.top();
            reports_.pop();
            control.OnFrameArrived(report.frameId, report.arrivedNs, delayNs_);
        }
    }

private:
    struct Report {
        std::int64_t reportedNs;
        std::uint64_t frameId;
        std::int64_t arrivedNs;
        bool operator>(const Report& other) const { return reportedNs > other.reportedNs; }
    };

    double capacityBps_;
    std::int64_t delayNs_;
    std::function<std::int64_t(std::uint64_t)> screenDelayNs_;
    std::int64_t reportDelayNs_ = 0;
    std::int64_t freeAtNs_ = 0;
    using Pong = std::pair<std::int64_t, std::int64_t>;  // when it is back, and when its ping was sent
    std::priority_queue<Pong, std::vector<Pong>, std::greater<Pong>> pongs_;
    std::priority_queue<Report, std::vector<Report>, std::greater<Report>> reports_;
};

struct Outcome {
    EncoderRates rates{};
    std::uint32_t lowestBitrateBps = UINT32_MAX;
    std::uint32_t highestBitrateBps = 0;
    std::int64_t medianWaitNs = 0;   // of the last five seconds
    std::int64_t firstWaitNs = 0;    // of the stream's first frame, when this run sent it
    std::int64_t longestWaitNs = 0;  // of the frames after the stream's first quarter second
    std::int64_t longestLateWaitNs = 0;  // of the last five seconds
    std::uint64_t heldBack = 0;
    double leastPeakFramesInLargestFrame = 1e9;  // how many frames at the peak rate the largest frame had room for, at the least
    double longestLargestFrameLinkPeriods = 0;   // how many frame periods the largest frame took on the link as it was believed to be, at most
    double mostPeakOverAverage = 0;              // on a link that was measured: the peak rate as a multiple of the average, at most
};

// What a picture asks of the encoder, frame by frame.
struct Picture {
    // A frame as large as the encoder allows comes this often: a change of scene. 0 for never.
    int sceneChangeEveryFrames = 0;
    // Every frame is this size, whatever the encoder allows. 0 for a picture that uses what it is given.
    std::uint32_t stillFrameBytes = 0;
    // The share of what it is given that a moving picture uses.
    double usedShare = 1.0;
    // How far a frame's size is from the usual one at most, as a share of it: 0.4 for frames from 0.6 to 1.4 of the usual size.
    double sizeSpread = 0;
};

// Between 0 and 1, the same for the same frame in every run.
static double Scatter(std::uint64_t frameId) {
    return static_cast<double>((frameId * 2654435761u) % 1000) / 1000.0;
}

// One stream over one link, which can be continued: the encoder's first frame is a keyframe as large as it may be, and
// every other frame is as large as the average rate allows.
class Run {
public:
    Run(LinkRateControl& control, ModelLink& link, Rational refresh) : control_(control), link_(link), periodNs_(PeriodNs(refresh)) {}

    Outcome Stream(double seconds, const Picture& picture = {}) {
        Outcome outcome;
        std::vector<std::int64_t> lateWaits;
        const std::int64_t endNs = nowNs_ + static_cast<std::int64_t>(seconds * kSecond);
        for (; nowNs_ < endNs; nowNs_ += periodNs_) {
            link_.Deliver(nowNs_, control_);
            const EncoderRates rates = control_.Rates();
            outcome.lowestBitrateBps = std::min(outcome.lowestBitrateBps, rates.averageBps);
            outcome.leastPeakFramesInLargestFrame = std::min(outcome.leastPeakFramesInLargestFrame, static_cast<double>(rates.largestFrameBits) * kSecond /
                                                                                                            (static_cast<double>(rates.peakBps) * static_cast<double>(periodNs_)));
            if (const std::uint32_t linkBps = control_.LinkBps(); linkBps > 0) {
                outcome.longestLargestFrameLinkPeriods = std::max(outcome.longestLargestFrameLinkPeriods, static_cast<double>(rates.largestFrameBits) * kSecond /
                                                                                                              (static_cast<double>(linkBps) * static_cast<double>(periodNs_)));
                outcome.mostPeakOverAverage = std::max(outcome.mostPeakOverAverage, static_cast<double>(rates.peakBps) / static_cast<double>(rates.averageBps));
            }
            if (!control_.HasRoom(nowNs_)) {
                ++outcome.heldBack;
                continue;
            }
            const bool sceneChange = picture.sceneChangeEveryFrames > 0 && frameId_ % static_cast<std::uint64_t>(picture.sceneChangeEveryFrames) == 0;
            if (nowNs_ >= nextPingNs_) {
                link_.Ping(nowNs_);
                nextPingNs_ = nowNs_ + kPingEveryNs;
            }
            const double share = picture.usedShare * (1 + picture.sizeSpread * (2 * Scatter(frameId_) - 1));
            std::uint32_t bytes = static_cast<std::uint32_t>(share * static_cast<double>(std::uint64_t{rates.averageBps} * static_cast<std::uint64_t>(periodNs_) / kSecond / 8));
            outcome.highestBitrateBps = std::max(outcome.highestBitrateBps, rates.averageBps);
            if (picture.stillFrameBytes > 0) {
                bytes = picture.stillFrameBytes;
            } else if (frameId_ == 0 || sceneChange) {
                bytes = rates.largestFrameBits / 8;
            }
            control_.OnFrameReady(frameId_, nowNs_, bytes);
            const std::int64_t waitNs = link_.Send(frameId_, nowNs_, bytes);
            if (frameId_ == 0) {
                outcome.firstWaitNs = waitNs;
            }
            if (nowNs_ >= kSecond / 4) {
                outcome.longestWaitNs = std::max(outcome.longestWaitNs, waitNs);
            }
            if (nowNs_ >= endNs - 5 * kSecond) {
                lateWaits.push_back(waitNs);
                outcome.longestLateWaitNs = std::max(outcome.longestLateWaitNs, waitNs);
            }
            ++frameId_;
        }
        outcome.rates = control_.Rates();
        if (!lateWaits.empty()) {
            std::nth_element(lateWaits.begin(), lateWaits.begin() + static_cast<std::ptrdiff_t>(lateWaits.size() / 2), lateWaits.end());
            outcome.medianWaitNs = lateWaits[lateWaits.size() / 2];
        }
        return outcome;
    }

    // The frame the next call sends first, and when.
    std::uint64_t NextFrame() const { return frameId_; }
    std::int64_t NowNs() const { return nowNs_; }

private:
    LinkRateControl& control_;
    ModelLink& link_;
    static constexpr std::int64_t kPingEveryNs = 50 * kMs;

    std::int64_t periodNs_;
    std::int64_t nowNs_ = 0;
    std::int64_t nextPingNs_ = 0;
    std::uint64_t frameId_ = 0;
};

static std::string Mbps(double bps) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f Mbps", bps / 1e6);
    return text;
}

static std::string Ms(std::int64_t ns) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f ms", static_cast<double>(ns) / 1e6);
    return text;
}

static void ALinkWithRoomGetsThePictureItHadBefore() {
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(1e9, 4 * kMs);
    Run run(control, link, k60Hz);
    const Outcome start = run.Stream(0.5, {.sceneChangeEveryFrames = 120});
    Check(start.rates.averageBps == kCeilingBps, "a link ten times as fast as the stream has its full rate within half a second, " + Mbps(start.rates.averageBps));
    const Outcome outcome = run.Stream(20, {.sceneChangeEveryFrames = 120});
    Check(outcome.lowestBitrateBps == kCeilingBps, "and keeps it, lowest " + Mbps(outcome.lowestBitrateBps));
    Check(outcome.rates == RatesWithoutLinkLimit(kCeilingBps, k60Hz), "with the peak rate and the largest frame of a link without a limit, largest frame " +
                                                                           std::to_string(outcome.rates.largestFrameBits / 8000) + " kB");
    Check(outcome.heldBack == 0, "and no frame held back");
}

static void TheStreamTestsItsLink() {
    for (const double linkBps : {112e6, 40e6, 20e6}) {
        LinkRateControl control(kCeilingBps, k60Hz);
        ModelLink link(linkBps, 4 * kMs);
        Run run(control, link, k60Hz);
        const Outcome start = run.Stream(2, {.sceneChangeEveryFrames = 120});
        const std::string name = "a " + Mbps(linkBps) + " link";
        Check(start.firstWaitNs < 100 * kMs, name + " passes the first frame, which is its test, in under a tenth of a second: " + Ms(start.firstWaitNs));
        Check(start.longestWaitNs < 3 * PeriodNs(k60Hz), name + " is asked for no frame that takes three frame periods once that test is back: longest " + Ms(start.longestWaitNs));
        Check(start.rates.averageBps > 0.4 * linkBps && start.rates.averageBps < 0.75 * linkBps, name + " has its stream inside it after two seconds, at " + Mbps(start.rates.averageBps));
        const Outcome outcome = run.Stream(20, {.sceneChangeEveryFrames = 120});
        Check(outcome.rates.averageBps > 0.4 * linkBps && outcome.rates.averageBps < 0.75 * linkBps, name + " keeps it there, at " + Mbps(outcome.rates.averageBps));
        Check(std::abs(static_cast<double>(control.LinkBps()) - linkBps) < 0.1 * linkBps, name + " is measured to within a tenth, as " + Mbps(control.LinkBps()));
        Check(outcome.medianWaitNs < PeriodNs(k60Hz) * 3 / 4, name + " passes a usual frame well within a frame period, in " + Ms(outcome.medianWaitNs));
        Check(outcome.longestLateWaitNs < PeriodNs(k60Hz) * 5 / 4, name + " passes a change of scene in about one frame period, in " + Ms(outcome.longestLateWaitNs));
    }
}

static void TheLinkIsMeasuredByHowMuchLongerLargerFramesTake() {
    // A page whose thread is busy says of every frame that it arrived a few milliseconds later than it did.
    for (const std::int64_t lateNs : {0 * kMs, 3 * kMs}) {
        LinkRateControl control(kCeilingBps, k60Hz);
        ModelLink link(112e6, 4 * kMs);
        link.SetScreenDelay([lateNs](std::uint64_t) { return lateNs; });
        Run run(control, link, k60Hz);
        const Outcome outcome = run.Stream(20, {.sizeSpread = 0.4});
        const std::string name = "with every frame taken in " + Ms(lateNs) + " late, a 112 Mbps link";
        Check(std::abs(static_cast<double>(control.LinkBps()) - 112e6) < 0.1 * 112e6, name + " is measured to within a tenth, as " + Mbps(control.LinkBps()));
        // The stream is kept where a usual frame takes a little over half a frame period with what the screen adds, and
        // never above what leaves its largest frame room for a few average ones.
        Check(outcome.rates.averageBps > 0.3 * 112e6 && outcome.rates.averageBps < 0.55 * 112e6, name + " has its stream where it belongs, at " + Mbps(outcome.rates.averageBps));
        Check(outcome.longestLateWaitNs < 2 * PeriodNs(k60Hz), name + " passes every frame within two frame periods, longest " + Ms(outcome.longestLateWaitNs));
    }

    // A link with room, frames of every size, and a screen that takes one frame in five in 6 ms late: nothing to measure.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink fast(2e9, 1 * kMs);
    fast.SetScreenDelay([](std::uint64_t frameId) { return frameId % 5 == 0 ? 6 * kMs : 0; });
    Run run(control, fast, k60Hz);
    const Outcome outcome = run.Stream(20, {.sizeSpread = 0.4});
    Check(outcome.rates == RatesWithoutLinkLimit(kCeilingBps, k60Hz), "frames of every size that a busy screen takes in late leave a fast link its rates, largest frame " +
                                                                          std::to_string(outcome.rates.largestFrameBits / 8000) + " kB, link " + Mbps(control.LinkBps()));
}

static void ACableIsMeasuredThroughFramesThatAllPassQuickly() {
    // 300 Mbps at 120 Hz: no usual frame takes 4 ms, and the larger ones still take longer than the smaller ones.
    LinkRateControl control(kCeilingBps, k120Hz);
    ModelLink link(300e6, 1 * kMs);
    Run run(control, link, k120Hz);
    const Outcome outcome = run.Stream(20, {.sceneChangeEveryFrames = 240, .sizeSpread = 0.4});
    Check(std::abs(static_cast<double>(control.LinkBps()) - 300e6) < 0.1 * 300e6, "a 300 Mbps link at 120 Hz is measured to within a tenth, as " + Mbps(control.LinkBps()));
    Check(outcome.rates.averageBps == kCeilingBps, "and keeps the full rate, " + Mbps(outcome.rates.averageBps));
    Check(outcome.longestLateWaitNs < PeriodNs(k120Hz) * 5 / 4, "with a largest frame that passes in about one frame period, " + Ms(outcome.longestLateWaitNs));
}

static void FramesOfOneSizeThatAreHeldUpDoNotMakeTheLinkLookFaster() {
    // A link that hands its data on in bursts: every frame is held up for anything up to 6 ms, the same frame by the same time
    // in every run. One frame in a few passes at once, and that one says nothing more about the link than the others.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    link.SetScreenDelay([](std::uint64_t frameId) { return static_cast<std::int64_t>(Scatter(frameId) * 6 * kMs); });
    Run run(control, link, k60Hz);
    run.Stream(3);
    std::uint32_t leastBps = UINT32_MAX;
    std::uint32_t mostBps = 0;
    for (int quarter = 0; quarter < 80; ++quarter) {
        run.Stream(0.25);
        leastBps = std::min(leastBps, control.LinkBps());
        mostBps = std::max(mostBps, control.LinkBps());
    }
    Check(mostBps < 1.05 * 112e6, "a 112 Mbps link whose frames are held up is never taken to carry more than it does, most " + Mbps(mostBps));
    Check(leastBps > 0.75 * 112e6, "nor much less, least " + Mbps(leastBps));
}

static void ALinkWhoseOwnDelayIsLongerThanAFramePeriodIsMeasuredAllTheSame() {
    // 25 ms each way, as between a house and a car: every frame arrives after the next one has left.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 25 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(10);
    // Less, and not by so much that frames stand: only the time each frame takes shows it.
    link.SetCapacity(85e6);
    const Outcome outcome = run.Stream(10);
    Check(std::abs(static_cast<double>(control.LinkBps()) - 85e6) < 0.1 * 85e6, "a link 25 ms away that now carries 85 Mbps is measured to within a tenth, as " + Mbps(control.LinkBps()));
    Check(outcome.rates.averageBps > 0.4 * 85e6 && outcome.rates.averageBps < 0.52 * 85e6, "and leaves its stream what its largest frame has room for, " + Mbps(outcome.rates.averageBps));
    Check(outcome.heldBack == 0, "with no frame held back, " + std::to_string(outcome.heldBack));
}

static void FramesThatOnlyArriveLateDoNotShowALinkThatCarriesLess() {
    // A picture that uses half of what it may. `lateNs` says how late the frames from `first` on arrive, each a third of a
    // frame period less late than the one before it once `steadyFrames` have passed: nothing came through for a moment, and what
    // had waited then arrives closer together than it was sent.
    const Picture half{.usedShare = 0.5};
    // `unsteadyNs` is how much later still a frame may arrive, the same frame by the same time in every run, and `laterNs` how
    // much later still the frame `laterFrame` after the first arrives: 12 ms at 117 ms into a row of late frames is under a
    // tenth of the time the row has taken by then.
    struct Case { const char* name; std::int64_t lateNs; std::uint64_t steadyFrames; std::int64_t unsteadyNs; std::uint64_t laterFrame; std::int64_t laterNs; };
    for (const Case& c : {Case{"a link that stood for a moment", 60 * kMs, 0, 0, 0, 0}, Case{"a link that is 80 ms later for half a second", 80 * kMs, 30, 0, 0, 0},
                          Case{"a screen that takes every frame in 40 to 47 ms late for a second", 40 * kMs, 60, 7 * kMs, 0, 0},
                          Case{"a screen that is 40 ms late with every frame and 12 ms later still with one of them", 40 * kMs, 60, 0, 7, 12 * kMs}}) {
        LinkRateControl control(kCeilingBps, k60Hz);
        ModelLink link(112e6, 4 * kMs);
        Run run(control, link, k60Hz);
        run.Stream(10, half);
        const std::uint32_t before = control.Rates().averageBps;
        const std::uint64_t first = run.NextFrame();
        link.SetScreenDelay([c, first](std::uint64_t frameId) -> std::int64_t {
            if (frameId < first) {
                return 0;
            }
            const std::uint64_t sinceSteady = frameId - first < c.steadyFrames ? 0 : frameId - first - c.steadyFrames;
            const std::int64_t lateNs = c.lateNs - static_cast<std::int64_t>(sinceSteady) * PeriodNs(k60Hz) / 3;
            if (lateNs <= 0) {
                return 0;
            }
            return lateNs + static_cast<std::int64_t>(Scatter(frameId) * static_cast<double>(c.unsteadyNs)) + (frameId - first == c.laterFrame ? c.laterNs : 0);
        });
        std::uint32_t leastLinkBps = UINT32_MAX;
        std::uint32_t leastBps = UINT32_MAX;
        for (int tenth = 0; tenth < 30; ++tenth) {
            const Outcome outcome = run.Stream(0.1, half);
            leastLinkBps = std::min(leastLinkBps, control.LinkBps());
            leastBps = std::min(leastBps, outcome.lowestBitrateBps);
        }
        Check(leastLinkBps > 0.9 * 112e6, std::string(c.name) + " is not taken to carry what happened to be sent, least " + Mbps(leastLinkBps));
        Check(leastBps > 0.5 * before, std::string(c.name) + " does not halve a rate the picture did not use, least " + Mbps(leastBps) + " of " + Mbps(before));
    }
}

static void ALinkThatStandsForAMomentIsNotAskedForLess() {
    // Wi-Fi does this about once a minute: nothing for a fifth of a second, then everything that waited.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(10);
    const std::uint32_t before = control.Rates().averageBps;
    link.StandUntil(run.NowNs() + 200 * kMs);
    std::uint32_t leastBps = UINT32_MAX;
    std::uint32_t leastLinkBps = UINT32_MAX;
    std::uint64_t heldBack = 0;
    for (int tenth = 0; tenth < 30; ++tenth) {
        const Outcome outcome = run.Stream(0.1);
        leastBps = std::min(leastBps, outcome.lowestBitrateBps);
        leastLinkBps = std::min(leastLinkBps, control.LinkBps());
        heldBack += outcome.heldBack;
    }
    Check(heldBack > 0, "while a link stands for 200 ms, frames are held back, " + std::to_string(heldBack));
    Check(leastBps == before, "and when it comes back the stream has the rate it had, least " + Mbps(leastBps) + " of " + Mbps(before));
    Check(leastLinkBps > 0.9 * 112e6, "and the link is taken to carry what it did, least " + Mbps(leastLinkBps));
}

static void WhatEveryFrameTakesBeyondItsBytesIsNotTakenForASlowLink() {
    // A link needs a moment to get going for any frame at all, 3 ms here. Frames that differ in size show that, and frames of
    // one size afterwards are read with it in mind: without it, 9.5 ms of bytes and 3 ms on top looked like 85 Mbps.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    link.SetScreenDelay([](std::uint64_t) { return 3 * kMs; });
    Run run(control, link, k60Hz);
    run.Stream(10, {.sizeSpread = 0.4});
    Check(std::abs(static_cast<double>(control.LinkBps()) - 112e6) < 0.1 * 112e6, "frames of many sizes show a link that takes 3 ms more for every frame to carry what it does, " + Mbps(control.LinkBps()));
    std::uint32_t leastLinkBps = UINT32_MAX;
    for (int second = 0; second < 20; ++second) {
        run.Stream(1);
        if (second >= 12) {
            leastLinkBps = std::min(leastLinkBps, control.LinkBps());
        }
    }
    Check(leastLinkBps > 0.9 * 112e6, "and frames of one size after them still do, least " + Mbps(leastLinkBps));
}

static void OneWindowThatSeemsTooFastToMeasureIsNotBelieved() {
    // For two seconds the larger frames happen to take no longer than the smaller ones: each frame is held up by as much as it
    // is smaller than the usual one. Taken alone, those two seconds say that the link is faster than these frames can show.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    Run run(control, link, k60Hz);
    const Picture manySizes{.sizeSpread = 0.4};
    run.Stream(10, manySizes);
    const std::uint64_t first = run.NextFrame();
    const std::int64_t usualTookNs = static_cast<std::int64_t>(control.Rates().averageBps / 112e6 * static_cast<double>(PeriodNs(k60Hz)));
    link.SetScreenDelay([first, usualTookNs](std::uint64_t frameId) -> std::int64_t {
        if (frameId < first || frameId >= first + 120) {
            return 0;
        }
        return static_cast<std::int64_t>(0.4 * (1 - (2 * Scatter(frameId) - 1)) * static_cast<double>(usualTookNs));
    });
    std::uint32_t mostLinkBps = 0;
    for (int quarter = 0; quarter < 24; ++quarter) {
        run.Stream(0.25, manySizes);
        mostLinkBps = std::max(mostLinkBps, control.LinkBps());
    }
    Check(mostLinkBps < 1.15 * 112e6, "two seconds in which larger frames take no longer than smaller ones do not make a 112 Mbps link look faster, most " + Mbps(mostLinkBps));
}

static void AScreenThatShowsFramesSlowlyIsNotALinkThatStands() {
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(1e9, 4 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(2);
    // The screen now shows frames a seventh of a second after it has them, and reports them then.
    link.SetReportDelay(150 * kMs);
    const Outcome slow = run.Stream(10);
    Check(slow.heldBack == 0, "frames that are reported late while pings are answered at once are not held back, " + std::to_string(slow.heldBack));
    Check(slow.lowestBitrateBps == kCeilingBps, "and the rate stays where it was, lowest " + Mbps(slow.lowestBitrateBps));
}

static void TheEncoderIsGivenRatesItKeepsTo() {
    // The encoder keeps to its average rate only while its largest frame has room for more than two frames at its peak rate
    // (encoder_rates.h). On a link of any rate the stream leaves that room, and its largest frame still passes in about one
    // frame period. The last link carries five times the stream: there the largest frame would have room for twice the rate.
    struct Case { double linkBps; Rational refresh; };
    for (const Case& c : {Case{20e6, k60Hz}, Case{70e6, k60Hz}, Case{170e6, k60Hz}, Case{250e6, k60Hz}, Case{300e6, k120Hz}, Case{500e6, k60Hz}}) {
        LinkRateControl control(kCeilingBps, c.refresh);
        ModelLink link(c.linkBps, 2 * kMs);
        Run run(control, link, c.refresh);
        const Outcome outcome = run.Stream(20, {.sceneChangeEveryFrames = 120, .sizeSpread = 0.4});
        const std::string name = "on a " + Mbps(c.linkBps) + " link";
        char room[32];
        std::snprintf(room, sizeof(room), "%.2f", outcome.leastPeakFramesInLargestFrame);
        Check(outcome.leastPeakFramesInLargestFrame > kFewestPeakFramesInLargestFrame - 0.01, name + " the largest frame always has room for the frames at the peak rate that the encoder needs, least " + room);
        std::snprintf(room, sizeof(room), "%.2f", outcome.longestLargestFrameLinkPeriods);
        Check(outcome.longestLargestFrameLinkPeriods < 1.001, name + " that frame never takes more than a frame period of the link as it is believed to be, most " + room);
        // A demanding picture is encoded at the peak rate for as long as it lasts, so on a link that was measured the peak is
        // the rate the link is asked to carry and not twice that.
        std::snprintf(room, sizeof(room), "%.2f", outcome.mostPeakOverAverage);
        Check(outcome.mostPeakOverAverage == 1.0, name + " the encoder may keep up no more than the stream's rate, most " + room + " times it");
        Check(outcome.rates.averageBps <= c.linkBps / 2 && outcome.rates.averageBps > 0.4 * std::min(c.linkBps, 2.1 * kCeilingBps),
              name + " the stream has what leaves that room and no more, " + Mbps(outcome.rates.averageBps));
        Check(outcome.longestLateWaitNs < PeriodNs(c.refresh) * 5 / 4, name + " a change of scene passes in about one frame period, in " + Ms(outcome.longestLateWaitNs));
    }
}

static void ALinkThatCarriesMoreAgainGivesTheStreamItsRateBack() {
    // A stream that has all its link leaves it. Then the link takes 2 ms for any frame at all, so that the stream's frames are
    // neither early nor late, carries a little less for a quarter of a minute, without a queue, and then what it did before.
    // Nothing but what the link is found to carry moves the stream's rate meanwhile.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    Run run(control, link, k60Hz);
    const Picture picture{.sizeSpread = 0.2};
    run.Stream(10, picture);
    link.SetScreenDelay([](std::uint64_t) { return 2 * kMs; });
    const std::uint32_t before = run.Stream(15, picture).rates.averageBps;
    link.SetCapacity(0.93 * 112e6);
    const std::uint32_t meanwhile = run.Stream(15, picture).rates.averageBps;
    link.SetCapacity(112e6);
    const std::uint32_t after = run.Stream(15, picture).rates.averageBps;
    Check(before > 0.45 * 112e6, "a stream whose frames arrive early has all that its link leaves it, " + Mbps(before));
    Check(meanwhile < 0.97 * before && meanwhile > 0.88 * before, "a link that carries a little less leaves the stream that much less, " + Mbps(meanwhile) + " after " + Mbps(before));
    Check(after > 0.985 * before, "and gives it back when it carries what it did, " + Mbps(after) + " after " + Mbps(before));
}

static void ALittleLessIsMeasuredRightWheneverItComes() {
    // The slow moment of Wi-Fi in a car at fifteen points of the quarter second between two judgements. A judgement that
    // lowers the rate while the row of standing frames is open must not leave the row with fewer bytes than its time.
    for (int frames = 0; frames < 15; ++frames) {
        LinkRateControl control(kCeilingBps, k60Hz);
        ModelLink link(170e6, 2 * kMs);
        Run run(control, link, k60Hz);
        run.Stream(5 + frames / 60.0);
        link.SetCapacity(70e6);
        std::uint32_t leastLinkBps = UINT32_MAX;
        for (int tenth = 0; tenth < 6; ++tenth) {
            if (tenth == 3) {
                link.SetCapacity(170e6);
            }
            run.Stream(0.1);
            leastLinkBps = std::min(leastLinkBps, control.LinkBps());
        }
        Check(leastLinkBps > 0.85 * 70e6 && leastLinkBps < 1.15 * 70e6,
              "a slow moment that begins " + std::to_string(frames) + " frames after a judgement shows the 70 Mbps the link carries then, as " + Mbps(leastLinkBps));
    }
}

static void AQueueThatBeginsLateInARowOfLateFramesIsFound() {
    // A screen takes every frame in 40 ms late for half a second: a row of standing frames that no queue made. Then the link
    // carries a seventh less than the picture, which here does not follow its rate, sends. That queue has to show against the
    // row's last quarter second and not against all of it.
    const Picture picture{.stillFrameBytes = 80'000};
    const double sentBps = 80'000 * 8.0 * 60;
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(10, picture);
    const std::uint64_t first = run.NextFrame();
    link.SetScreenDelay([first](std::uint64_t frameId) -> std::int64_t { return frameId >= first ? 40 * kMs : 0; });
    run.Stream(0.5, picture);
    const double carriedBps = sentBps / 1.17;
    link.SetCapacity(carriedBps);
    std::uint32_t leastLinkBps = UINT32_MAX;
    for (int tenth = 0; tenth < 5; ++tenth) {
        run.Stream(0.1, picture);
        leastLinkBps = std::min(leastLinkBps, control.LinkBps());
    }
    Check(leastLinkBps > 0.85 * carriedBps && leastLinkBps < 1.15 * carriedBps,
          "a link that begins to carry a seventh less half a second into a row of late frames is found to carry " + Mbps(carriedBps) + " within half a second, as " + Mbps(leastLinkBps));
}

static void AMomentOfLessThatIsFoundTwiceCameOnce() {
    // A slow moment that gets slower while it lasts is found a second time. It is still one moment: it is remembered for as
    // long as one, and the stream has its rate back as soon as after any other.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(170e6, 2 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(20);
    const std::uint32_t before = control.Rates().averageBps;
    link.SetCapacity(70e6);
    run.Stream(0.25);
    link.SetCapacity(20e6);
    const Outcome slower = run.Stream(0.25);
    link.SetCapacity(170e6);
    const Outcome after = run.Stream(15);
    Check(slower.lowestBitrateBps < 0.7 * 20e6, "a slow moment that gets slower is found again, least " + Mbps(slower.lowestBitrateBps));
    Check(after.rates.averageBps > 0.9 * before, "and a quarter of a minute later the stream has what it had, " + Mbps(after.rates.averageBps) + " after " + Mbps(before));
}

static void AMeasuredLinkIsNotAskedForTwiceAsMuch() {
    // A picture that leaves a fifth of its rate unused arrives early, which asks for more. Where the link is known, more comes
    // in small steps.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(40e6, 4 * kMs);
    Run run(control, link, k60Hz);
    const Outcome outcome = run.Stream(30, {.usedShare = 0.8});
    Check(outcome.highestBitrateBps < 0.85 * 40e6, "a 40 Mbps link is never asked for more than it carries by a picture that arrives early, most " + Mbps(outcome.highestBitrateBps));
    Check(outcome.longestWaitNs < 2 * PeriodNs(k60Hz), "and no frame takes two frame periods, longest " + Ms(outcome.longestWaitNs));
}

static void ACableThatCarriesThreeTimesTheStreamKeepsItsRateAndShortensItsLargestFrame() {
    LinkRateControl control(kCeilingBps, k120Hz);
    ModelLink link(300e6, 1 * kMs);
    Run run(control, link, k120Hz);
    const Outcome outcome = run.Stream(20, {.sceneChangeEveryFrames = 240});
    Check(outcome.rates.averageBps == kCeilingBps, "300 Mbps at 120 Hz carries the full rate, " + Mbps(outcome.rates.averageBps));
    Check(outcome.longestLateWaitNs < PeriodNs(k120Hz) * 5 / 4, "and its largest frame now passes in about one frame period, " + Ms(outcome.longestLateWaitNs) + " with " +
                                                                    std::to_string(outcome.rates.largestFrameBits / 8000) + " kB where it was " +
                                                                    std::to_string(RatesWithoutLinkLimit(kCeilingBps, k120Hz).largestFrameBits / 8000) + " kB");
}

static void TheRateFollowsALinkThatChanges() {
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(112e6, 4 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(15);
    link.SetCapacity(40e6);
    const Outcome slow = run.Stream(5);
    Check(slow.rates.averageBps < 40e6, "five seconds after the link dropped to 40 Mbps the stream is below it, at " + Mbps(slow.rates.averageBps));
    Check(slow.longestWaitNs < 120 * kMs, "and no frame stood for longer than a few frames take to show the drop, longest " + Ms(slow.longestWaitNs));
    Check(slow.heldBack == 0, "so that none had to be held back");
    link.SetCapacity(112e6);
    const Outcome fast = run.Stream(10);
    Check(fast.rates.averageBps > 0.4 * 112e6, "and ten seconds after it came back the stream uses it again, at " + Mbps(fast.rates.averageBps));

    // A link that stumbles for half a second and then carries what it did before.
    const std::uint32_t before = fast.rates.averageBps;
    link.SetCapacity(5e6);
    run.Stream(0.5);
    link.SetCapacity(112e6);
    const Outcome after = run.Stream(6);
    Check(after.rates.averageBps > 0.75 * before, "six seconds after a stumble the stream is back near its rate, at " + Mbps(after.rates.averageBps) + " after " + Mbps(before));
}

static void ALinkThatKeepsGivingLessForAMomentGetsARateItCarriesEvenThen() {
    // Wi-Fi in a car: 170 Mbps, and every seven seconds only 70 for three tenths of a second. A stream that is back at its old
    // rate two seconds after each such moment is caught by the next one, every time.
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(170e6, 2 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(5);
    int caught = 0;
    int moments = 0;
    std::vector<std::uint32_t> allowed;
    for (int second = 0; second < 300; ++second) {
        std::int64_t longestWaitNs = 0;
        if (second % 7 == 3) {
            link.SetCapacity(70e6);
            longestWaitNs = run.Stream(0.3).longestWaitNs;
            link.SetCapacity(170e6);
            longestWaitNs = std::max(longestWaitNs, run.Stream(0.7).longestWaitNs);
            if (second >= 180) {
                ++moments;
                caught += longestWaitNs > 2 * PeriodNs(k60Hz);
            }
        } else {
            run.Stream(1);
        }
        if (second >= 180) {
            allowed.push_back(control.Rates().averageBps);
        }
    }
    std::nth_element(allowed.begin(), allowed.begin() + static_cast<std::ptrdiff_t>(allowed.size() / 2), allowed.end());
    const std::uint32_t usualBps = allowed[allowed.size() / 2];
    Check(caught <= 2, "after three minutes on a link that gives less every seven seconds, few of those moments still make a frame stand for two frame periods: " +
                           std::to_string(caught) + " of " + std::to_string(moments));
    Check(usualBps > 0.4 * 70e6 && usualBps < 0.7 * 70e6, "because the stream keeps to its share of the 70 Mbps the link carries then, at " + Mbps(usualBps));
}

static void ALinkThatGaveLessOnceHasItsRateBackSoon() {
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(170e6, 2 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(20);
    const std::uint32_t before = control.Rates().averageBps;
    link.SetCapacity(70e6);
    run.Stream(0.3);
    link.SetCapacity(170e6);
    const Outcome after = run.Stream(15);
    Check(after.lowestBitrateBps < 0.7 * 70e6, "a link that gives less for a moment is asked for less at once, least " + Mbps(after.lowestBitrateBps));
    Check(after.rates.averageBps > 0.9 * before, "and a quarter of a minute later for what it was asked before, " + Mbps(after.rates.averageBps) + " after " + Mbps(before));
}

static void AStillPictureProvesNothingAboutTheLink() {
    const Picture still{.stillFrameBytes = 2000};
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(30e6, 4 * kMs);
    Run run(control, link, k60Hz);
    const std::uint32_t startBps = control.Rates().averageBps;
    const Outcome idle = run.Stream(20, still);
    Check(idle.rates.averageBps == startBps, "small frames arrive at once and leave the rate where it started, at " + Mbps(idle.rates.averageBps));
    // The picture starts to move: the encoder now spends what it is allowed.
    const Outcome moving = run.Stream(6);
    Check(moving.rates.averageBps < 30e6 && moving.rates.averageBps > 0.4 * 30e6, "six seconds of a moving picture find the link's 30 Mbps, at " + Mbps(moving.rates.averageBps));
    const Outcome idleAgain = run.Stream(20, still);
    Check(idleAgain.rates.averageBps == moving.rates.averageBps, "and a still picture does not change a rate the link has set, " + Mbps(idleAgain.rates.averageBps) + " after " +
                                                                     Mbps(moving.rates.averageBps));

    LinkRateControl fastControl(kCeilingBps, k60Hz);
    ModelLink fast(1e9, 4 * kMs);
    Run fastRun(fastControl, fast, k60Hz);
    fastRun.Stream(5, still);
    const Outcome fastMoving = fastRun.Stream(1);
    Check(fastMoving.rates.averageBps == kCeilingBps, "a fast link that showed a still picture first has the full rate one second after the picture moves, " + Mbps(fastMoving.rates.averageBps));
}

static void ABusyScreenDoesNotMakeALinkWithRoomLookSlow() {
    const EncoderRates unlimited = RatesWithoutLinkLimit(kCeilingBps, k60Hz);
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(1e9, 1 * kMs);
    // Every fifth frame is taken in 6 ms late, as by a page whose one thread also draws.
    link.SetScreenDelay([](std::uint64_t frameId) { return frameId % 5 == 0 ? 6 * kMs : 0; });
    Run run(control, link, k60Hz);
    const Outcome busy = run.Stream(20, {.sceneChangeEveryFrames = 121});
    Check(busy.rates == unlimited, "frames that a busy screen takes in a few milliseconds late leave a fast link its rates, largest frame " +
                                       std::to_string(busy.rates.largestFrameBits / 8000) + " kB of " + std::to_string(unlimited.largestFrameBits / 8000));
    Check(control.LinkBps() == 0 || control.LinkBps() > 5e8, "and are not taken for what the link carries, " + Mbps(control.LinkBps()));

    // Once, the screen is busy for 60 ms just as the largest frame arrives.
    std::uint64_t stalledFrame = UINT64_MAX;
    link.SetScreenDelay([&](std::uint64_t frameId) {
        if (stalledFrame == UINT64_MAX && frameId % 121 == 0) {
            stalledFrame = frameId;
        }
        return frameId == stalledFrame ? 60 * kMs : 0;
    });
    run.Stream(1, {.sceneChangeEveryFrames = 121});
    const Outcome after = run.Stream(8, {.sceneChangeEveryFrames = 121});
    Check(after.rates == unlimited, "a large frame that a busy screen took in late once is forgotten after a few more have passed, largest frame " +
                                        std::to_string(after.rates.largestFrameBits / 8000) + " kB");
}

static void AScreenThatIsSlowToTakeFramesInIsNotTakenForASlowLink() {
    LinkRateControl control(kCeilingBps, k60Hz);
    const std::int64_t periodNs = PeriodNs(k60Hz);
    // A link with room: every frame arrives within a millisecond. Then the screen is busy for 60 ms and reports four frames at once.
    std::int64_t nowNs = 0;
    std::uint64_t frameId = 0;
    const auto send = [&](std::int64_t reportedAfterNs) {
        const std::uint32_t bytes = control.Rates().averageBps / 8 / 60;
        control.OnFrameReady(frameId, nowNs, bytes);
        control.OnFrameArrived(frameId++, nowNs + reportedAfterNs, 0);
        nowNs += periodNs;
    };
    for (int frame = 0; frame < 120; ++frame) {
        send(kMs);
    }
    const std::uint32_t before = control.Rates().averageBps;
    for (int round = 0; round < 10; ++round) {
        for (int frame = 0; frame < 4; ++frame) {
            send(60 * kMs - frame * periodNs);
        }
        for (int frame = 0; frame < 26; ++frame) {
            send(kMs);
        }
    }
    Check(before == kCeilingBps && control.Rates().averageBps == kCeilingBps, "frames that a busy screen reports late and all at once leave the rate where it was, at " + Mbps(control.Rates().averageBps));
}

static void FramesAreHeldBackWhileTheLinkStands() {
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(1e9, 4 * kMs);
    Run run(control, link, k60Hz);
    run.Stream(2);
    link.SetCapacity(1e3);
    const Outcome stalled = run.Stream(2);
    Check(stalled.heldBack > 100, "a link that stops carrying holds most of two seconds of frames back, " + std::to_string(stalled.heldBack));
}

static void AScreenThatReportsNothingGetsTheFullRate() {
    LinkRateControl silent(kCeilingBps, k60Hz);
    const std::int64_t periodNs = PeriodNs(k60Hz);
    for (std::uint64_t frameId = 0; frameId < 600; ++frameId) {
        silent.OnFrameReady(frameId, static_cast<std::int64_t>(frameId) * periodNs, 100'000);
    }
    Check(silent.HasRoom(600 * periodNs) && silent.Rates().averageBps == kCeilingBps, "a screen that reports nothing is not held back, and after two seconds has the full rate");
}

static void TheRateHasAFloor() {
    LinkRateControl control(kCeilingBps, k60Hz);
    ModelLink link(100e3, 4 * kMs);
    Run run(control, link, k60Hz);
    const Outcome outcome = run.Stream(60);
    Check(outcome.rates.averageBps == kCeilingBps / 50, "a link that carries next to nothing stops the stream at a fiftieth of its rate, " + Mbps(outcome.rates.averageBps));
}

int main() {
    ALinkWithRoomGetsThePictureItHadBefore();
    TheStreamTestsItsLink();
    TheLinkIsMeasuredByHowMuchLongerLargerFramesTake();
    ACableIsMeasuredThroughFramesThatAllPassQuickly();
    FramesOfOneSizeThatAreHeldUpDoNotMakeTheLinkLookFaster();
    FramesThatOnlyArriveLateDoNotShowALinkThatCarriesLess();
    ALinkThatStandsForAMomentIsNotAskedForLess();
    WhatEveryFrameTakesBeyondItsBytesIsNotTakenForASlowLink();
    OneWindowThatSeemsTooFastToMeasureIsNotBelieved();
    TheEncoderIsGivenRatesItKeepsTo();
    ALinkThatCarriesMoreAgainGivesTheStreamItsRateBack();
    ALittleLessIsMeasuredRightWheneverItComes();
    AQueueThatBeginsLateInARowOfLateFramesIsFound();
    AMomentOfLessThatIsFoundTwiceCameOnce();
    ALinkWhoseOwnDelayIsLongerThanAFramePeriodIsMeasuredAllTheSame();
    AScreenThatShowsFramesSlowlyIsNotALinkThatStands();
    AMeasuredLinkIsNotAskedForTwiceAsMuch();
    ACableThatCarriesThreeTimesTheStreamKeepsItsRateAndShortensItsLargestFrame();
    TheRateFollowsALinkThatChanges();
    ALinkThatKeepsGivingLessForAMomentGetsARateItCarriesEvenThen();
    ALinkThatGaveLessOnceHasItsRateBackSoon();
    AStillPictureProvesNothingAboutTheLink();
    ABusyScreenDoesNotMakeALinkWithRoomLookSlow();
    AScreenThatIsSlowToTakeFramesInIsNotTakenForASlowLink();
    FramesAreHeldBackWhileTheLinkStands();
    AScreenThatReportsNothingGetsTheFullRate();
    TheRateHasAFloor();
    std::printf(failures == 0 ? "link rate control tests passed\n" : "%d link rate control checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
