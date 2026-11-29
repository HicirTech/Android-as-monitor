#pragma once

#include "encoder_rates.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <vector>

namespace aum {

// Finds what a stream's link carries and keeps the stream inside it: its bitrate, and the size of its largest frame.
// The stream itself is the test. Every screen reports when each frame arrived, and of two frames that found the link free the
// larger took longer by the difference of their sizes over what the link carries. A link that is asked for more does not
// refuse: the proxies and radios on the way queue megabytes, and picture and sound then arrive late by a third of a second.
// Sound shares the link, so a frame that takes several frame periods to pass also holds up the sound behind it for that long.
class LinkRateControl {
public:
    // `ceilingBps` is what the picture gets on a link that carries any amount.
    LinkRateControl(std::uint32_t ceilingBps, Rational refresh)
        : ceilingBps_(ceilingBps),
          floorBps_(std::max<std::uint32_t>(ceilingBps / kFloorDivisor, 1)),
          refresh_(refresh),
          periodNs_(static_cast<std::int64_t>(refresh.denominator * 1'000'000'000 / refresh.numerator)),
          bitrateBps_(std::max(ceilingBps / kStartDivisor, floorBps_)) {}

    // A frame is ready to go onto the link.
    void OnFrameReady(std::uint64_t frameId, std::int64_t readyNs, std::uint32_t bytes) {
        const std::lock_guard lock(mutex_);
        if (onTheWay_.size() >= kMostFramesFollowed) {
            onTheWay_.pop_front();
        }
        onTheWay_.push_back({frameId, readyNs, bytes, change_});
        if (!anySent_) {
            anySent_ = true;
            firstReadyNs_ = readyNs;
        }
        if (starting_ && !anyArrived_ && readyNs - firstReadyNs_ > kSilentScreenNs) {
            // A screen that reports nothing cannot be the test of its link, and gets what a link with room gets.
            ChangeTo(ceilingBps_);
            starting_ = false;
        }
    }

    // The screen has the frame. `arrivedNs` is on this PC's clock, and `linkDelayNs` is what the link takes for a packet that
    // has to wait for nothing, so that `arrivedNs - linkDelayNs` is when such a packet would have left to arrive then.
    void OnFrameArrived(std::uint64_t frameId, std::int64_t arrivedNs, std::int64_t linkDelayNs) {
        const std::lock_guard lock(mutex_);
        // Frames arrive in the order they were sent, so every older one has arrived as well, reported or not.
        while (!onTheWay_.empty() && onTheWay_.front().frameId < frameId) {
            onTheWay_.pop_front();
        }
        if (onTheWay_.empty() || onTheWay_.front().frameId != frameId) {
            return;
        }
        const Frame frame = onTheWay_.front();
        onTheWay_.pop_front();
        const bool first = !anyArrived_;
        anyArrived_ = true;
        linkDelayNs_ = linkDelayNs;
        // What is left is the time the frame's own bytes took to pass and the time it stood behind others.
        const std::int64_t waitNs = arrivedNs - frame.readyNs - linkDelayNs;
        // The frame before it had passed by the time this one was ready. Counted from when a frame left and not from when it
        // arrived: on a link whose own delay is longer than a frame period, no frame arrives before the next one is ready.
        const bool foundTheLinkFree = frame.readyNs >= linkFreeAtNs_;
        linkFreeAtNs_ = std::max(linkFreeAtNs_, arrivedNs - linkDelayNs);
        if (foundTheLinkFree) {
            if (passed_.size() >= kMostPassedKept) {
                passed_.pop_front();
            }
            passed_.push_back({arrivedNs, waitNs, frame.bytes});
        }
        if (first) {
            StartFrom(frame.bytes, std::max<std::int64_t>(waitNs, 0), arrivedNs);
        }
        // A frame from before the last change says nothing about the rate since. It still belongs to a row of standing frames
        // that was open when the rate changed: the time such a row spans has to be the time of all its bytes.
        const bool sinceTheLastChange = frame.change == change_;
        if (!sinceTheLastChange && standing_ == 0) {
            return;
        }
        // A link that let nothing through for a while hands over what had waited in one go, or in the trickle of a connection
        // that starts anew. Those frames are late by the link's standing and say nothing of what it carries: only what was
        // sent after it came back does.
        if (waitNs > std::max(kMostWaitNs, kMostWaitFramePeriods * periodNs_)) {
            cameBackAtNs_ = std::max(cameBackAtNs_, arrivedNs - linkDelayNs);
        }
        if (frame.readyNs < cameBackAtNs_) {
            standing_ = 0;
            return;
        }
        if (TheLinkCarriesLessThanIsSent(frame, arrivedNs, waitNs) || !sinceTheLastChange) {
            return;
        }
        if (waits_.empty()) {
            spanStartNs_ = arrivedNs;
            spanBytes_ = 0;
        }
        waits_.push_back(waitNs);
        readies_.push_back(frame.readyNs);
        spanBytes_ += frame.bytes;
        if (arrivedNs - spanStartNs_ >= kJudgeEveryNs && waits_.size() >= kFewestFramesToJudge) {
            Judge(arrivedNs);
        }
    }

    // The screen has answered a ping. The link keeps what it carries in order, so everything that went onto it before that ping
    // has arrived as well, whether or not the screen has got round to reporting it: a screen that is slow to show frames reports
    // them late, and that is not a link that stands still.
    void OnLinkAnswered(std::int64_t pingSentNs) {
        const std::lock_guard lock(mutex_);
        answeredNs_ = std::max(answeredNs_, pingSentNs - kPingAheadNs);
    }

    // What the encoder should keep to now.
    EncoderRates Rates() const {
        const std::lock_guard lock(mutex_);
        EncoderRates rates = RatesWithoutLinkLimit(static_cast<std::uint32_t>(GivenBps()), refresh_);
        if (linkBps_ > 0) {
            // Its largest frame takes one frame period of the link to pass at most: the next frame, and the sound behind it,
            // wait for that long. The stream's rate leaves that frame room for the average ones the encoder needs (MostBps),
            // and the frame is never smaller than that, not even at the lowest rate there is on a link that carries next to
            // nothing.
            const double periodSeconds = static_cast<double>(periodNs_) / 1e9;
            const double fewFramesBits = kFewestPeakFramesInLargestFrame * rates.averageBps * periodSeconds;
            const double withoutLimitBits = rates.largestFrameBits;
            rates.largestFrameBits = static_cast<std::uint32_t>(std::clamp(linkBps_ * periodSeconds, std::min(fewFramesBits, withoutLimitBits), withoutLimitBits));
            // What the link is asked to carry is also the most the encoder may keep up. Given twice as much for a while, as on a
            // link without limit, it keeps that up for as long as the picture is demanding: half a minute at 139 Mbps where its
            // rate was 72, in a car. A step down in the rate could then even make the stream larger.
            rates.peakBps = rates.averageBps;
        }
        return rates;
    }

    // What the link is believed to carry: the middle of what the frames of the last seconds showed. 0 while they pass too quickly
    // to tell: it carries more than the stream can show.
    std::uint32_t LinkBps() const {
        const std::lock_guard lock(mutex_);
        return static_cast<std::uint32_t>(std::min(linkBps_, 4e9));
    }

    // False while so much is on its way that another frame would only add to the wait; a link that stands still for half a
    // second is also asked for less. A screen that reports nothing is never held back.
    bool HasRoom(std::int64_t nowNs) {
        const std::lock_guard lock(mutex_);
        if (!anyArrived_) {
            return true;
        }
        // The oldest frame that neither its own report nor a ping after it has shown to have arrived.
        const auto oldest = std::find_if(onTheWay_.begin(), onTheWay_.end(), [this](const Frame& frame) { return frame.readyNs > answeredNs_; });
        // The word of an arrival takes about as long to come back as the frame took to get there.
        if (oldest == onTheWay_.end() || nowNs - oldest->readyNs < 2 * linkDelayNs_ + std::max(kMostWaitNs, kMostWaitFramePeriods * periodNs_)) {
            heldBackSinceNs_.reset();
            return true;
        }
        // A link that lets nothing through for a moment and then delivers what waited is not asked for less: nothing was sent
        // meanwhile, and what it carries has not changed. One that still stands after this long is.
        if (!heldBackSinceNs_) {
            heldBackSinceNs_ = nowNs;
        }
        if (nowNs - *heldBackSinceNs_ >= kStandingStillStepNs && nowNs - lastLessNs_ >= kStandingStillStepNs) {
            Lower(GivenBps() * kVeryLateStep, nowNs);
        }
        return false;
    }

private:
    struct Frame {
        std::uint64_t frameId;
        std::int64_t readyNs;
        std::uint32_t bytes;
        std::uint32_t change;
    };
    // A frame that found the link free: when it arrived, how long it took beyond the link's own delay, and its size.
    struct Passed {
        std::int64_t atNs;
        std::int64_t tookNs;
        std::uint32_t bytes;
    };
    // What frames show of the link: what it carries or, when they passed too quickly to measure, only what it carries at least.
    // Frames that differ in size also show what every frame takes beyond its bytes.
    struct Shown {
        std::optional<double> carriedBps;
        double atLeastBps = 0;
        std::optional<std::int64_t> beyondNs;
    };
    // What the frames showed at one judgement.
    struct Measured {
        std::int64_t atNs;
        Shown shown;
    };

    static constexpr std::uint32_t kFloorDivisor = 50;
    // A stream starts small, so that its first frame passes a slow link quickly and shows what the link carries.
    static constexpr std::uint32_t kStartDivisor = 8;
    static constexpr std::size_t kMostFramesFollowed = 1024;
    static constexpr std::int64_t kSilentScreenNs = 2'000'000'000;
    static constexpr std::int64_t kJudgeEveryNs = 250'000'000;
    static constexpr std::size_t kFewestFramesToJudge = 4;
    // A frame that needs most of a frame period to pass leaves no room for a larger one; one that needs several stands in a queue.
    static constexpr double kLateFramePeriods = 0.7;
    static constexpr double kVeryLateFramePeriods = 3.0;
    static constexpr double kEarlyFramePeriods = 0.5;
    static constexpr double kLateStep = 0.85;
    static constexpr double kVeryLateStep = 0.7;
    static constexpr double kEarlyStep = 1.05;
    // While nothing is known about the link, every step doubles: until it was asked for too much once, or was measured.
    static constexpr double kStartStep = 2.0;
    // The share an average frame may take of a link that is known only by what it carries at least, and of what a link carried
    // in a slow moment. The rest is room for a frame larger than most, and for the sound. Of a link that was measured the
    // stream has less: what the encoder's largest frame leaves it (MostBps).
    static constexpr double kShareOfLink = 0.6;
    // Back toward a rate that worked before, the steps are large: a link that only stumbled is not paid for with seconds of a
    // poorer picture.
    static constexpr double kReturnStep = 1.25;
    static constexpr double kReturnUntilShare = 0.8;
    // A link is asked for more only by a stream that used most of what it had: a still desktop proves nothing about the link.
    static constexpr double kUsedShare = 0.7;
    static constexpr std::int64_t kSteadyBeforeMoreNs = 1'000'000'000;
    static constexpr std::int64_t kStandingStillStepNs = 500'000'000;
    static constexpr std::int64_t kMostWaitNs = 100'000'000;
    static constexpr std::int64_t kMostWaitFramePeriods = 6;
    static constexpr double kStandingFramePeriods = 1.5;
    static constexpr int kStandingFramesToAct = 3;
    // Frames that stand in a queue arrive further apart than they were sent: in less than this share of the time, they were sent.
    static constexpr double kSentInShareOfArrival = 0.8;
    // Over a row of standing frames this long, the few milliseconds by which arrivals are unsteady are a small share of the
    // time, and a link that carries less than nine tenths of what is sent shows. A row is compared with its own start, so one
    // that goes on starts over: a queue that only begins to grow late in it would be measured against all of it.
    static constexpr std::int64_t kLongStandingNs = 100'000'000;
    static constexpr double kSentInShareOfLongArrival = 0.9;
    static constexpr std::int64_t kMostStandingNs = 250'000'000;
    // A ping and a frame that became ready at the same moment may go onto the link in either order.
    static constexpr std::int64_t kPingAheadNs = 1'000'000;
    // Below this, the time a frame took is mostly the screen's own unsteadiness in saying when it had the frame.
    static constexpr std::int64_t kShortestMeasuredNs = 2'000'000;
    static constexpr std::int64_t kCarriedLifetimeNs = 2'000'000'000;
    static constexpr std::size_t kMostPassedKept = 96;
    // Frames have to differ in size for the difference of their times to show what the link carries: the larger tenth from
    // the smaller tenth by a quarter of the larger, and by more than a few packets. No single frame then decides anything.
    static constexpr std::size_t kFewestPassedToCompare = 12;
    static constexpr std::uint32_t kSmallestSpreadBytes = 8'000;
    static constexpr std::size_t kFewestPairsToCompare = 12;
    // The large frames have to take this much longer than the small ones for the difference to be more than unsteadiness. Less,
    // and the link is faster than these frames can show.
    static constexpr std::int64_t kShortestDifferenceNs = 1'000'000;
    // Frames of one size show the link once there are this many, through the one this share of the way up from the quickest.
    static constexpr std::size_t kFewestPassedOfOneSize = 8;
    static constexpr double kQuickShare = 0.25;
    // What every frame takes beyond its bytes is read off the quickest of them, this share of the way up. Too much taken off a
    // frame's time would make the link look faster than it is, which lets frames through that hold up the sound; too little
    // only makes it look a little slower.
    static constexpr double kBeyondShare = 0.1;
    // What is believed of the link is the middle of what the frames showed over this long. The frames of two seconds are off by
    // a quarter either way on a link whose frames arrive a few milliseconds unsteadily, as over Wi-Fi. A link that carries less
    // than is sent is not found this way but by its queue, at once.
    static constexpr std::int64_t kBelievedOverNs = 10'000'000'000;
    // A link that carried less than was sent for a moment will do so again, at a time nothing announces: over Wi-Fi it is every
    // few seconds. For as long as such a moment is remembered the stream stays within its share of what the link carried
    // then, so that the next one passes without a queue. Asking for more again is the only way to learn whether the link still
    // does it, so how long a moment is remembered doubles when the next one comes soon after, up to the longest, and halves
    // when none has come for a long time: a link that keeps doing it is asked for more every few minutes, and one that did it
    // once has its rate back within seconds.
    static constexpr std::int64_t kShortestDipMemoryNs = 10'000'000'000;
    static constexpr std::int64_t kLongestDipMemoryNs = 160'000'000'000;
    // What soon after and a long time are, in lengths of that memory.
    static constexpr int kDipsRecurWithinMemories = 4;
    static constexpr int kQuietMemoriesToForget = 8;
    // What the link carried in such a moment is read off a few frames, and one with a pause in it reads far too low. So the
    // last few are kept, and the middle one of them counts.
    static constexpr std::size_t kDipsKept = 3;
    // A moment that is found again within this long is still the same one: it has not come again, and it counts once, by
    // the least the link carried in it.
    static constexpr std::int64_t kOneMomentNs = 1'000'000'000;

    static double BitsPerSecond(std::uint64_t bytes, std::int64_t ns) { return static_cast<double>(bytes) * 8e9 / static_cast<double>(ns); }

    template <typename Value>
    static Value Quantile(std::vector<Value>& values, double fraction) {
        const auto at = values.begin() + static_cast<std::ptrdiff_t>(std::min(values.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(values.size()))));
        std::nth_element(values.begin(), at, values.end());
        return *at;
    }

    // The middle one, and of an even number the lower of the two in the middle.
    template <typename Value>
    static Value Middle(std::vector<Value>& values) {
        const auto at = values.begin() + static_cast<std::ptrdiff_t>((values.size() - 1) / 2);
        std::nth_element(values.begin(), at, values.end());
        return *at;
    }

    // What the link was just seen to carry, by its first frame or by a queue, is where what is believed of it starts over. It
    // counts as the first of what the frames show from here on, so that the one window that follows does not decide alone.
    void BelieveAfresh(double carriedBps, std::int64_t nowNs) {
        measured_.assign(1, Measured{nowNs, Shown{.carriedBps = carriedBps}});
        linkBps_ = carriedBps;
        atLeastBps_ = 0;
    }

    // The link has just carried less than was sent.
    void RememberDip(double carriedBps, std::int64_t nowNs) {
        const bool stillTheSame = nowNs - lastDipNs_ < kOneMomentNs && !dips_.empty();
        if (!stillTheSame && nowNs - lastDipNs_ < kDipsRecurWithinMemories * dipMemoryNs_) {
            dipMemoryNs_ = std::min(2 * dipMemoryNs_, kLongestDipMemoryNs);
        }
        lastDipNs_ = nowNs;
        dipMemorySinceNs_ = nowNs;
        if (stillTheSame) {
            dips_.back() = std::min(dips_.back(), carriedBps);
            return;
        }
        if (dips_.size() >= kDipsKept) {
            dips_.pop_front();
        }
        dips_.push_back(carriedBps);
    }

    // What the link carried in its last slow moments, while the latest of them is still remembered. 0 when it is not.
    double CarriedInSlowMoments(std::int64_t nowNs) {
        if (dipMemoryNs_ > kShortestDipMemoryNs && nowNs - dipMemorySinceNs_ > kQuietMemoriesToForget * dipMemoryNs_) {
            dipMemoryNs_ /= 2;
            dipMemorySinceNs_ = nowNs;
        }
        if (dips_.empty() || nowNs - lastDipNs_ > dipMemoryNs_) {
            return 0;
        }
        std::vector<double> carried(dips_.begin(), dips_.end());
        return Middle(carried);
    }

    // Frames that only arrive late were not held up by their own number: a link that stood for a moment, or a screen that was
    // slow to take frames in, hands them on as fast as they were sent or faster. Frames that stand in a queue because the link
    // carries less than is sent arrive further apart than they were sent.
    static bool ArrivedFurtherApartThanSent(std::int64_t sentOverNs, std::int64_t arrivedOverNs, double sentInShare = kSentInShareOfArrival) {
        return static_cast<double>(sentOverNs) < sentInShare * static_cast<double>(arrivedOverNs);
    }

    // A link that suddenly carries much less cannot wait for the next judgement: every frame sent meanwhile is one more that
    // picture and sound stand behind. A few frames in a row that each took well over a frame period and arrived further apart
    // than they were sent arrive one behind the other, as fast as the link carries them, and that rate is what it now carries.
    bool TheLinkCarriesLessThanIsSent(const Frame& frame, std::int64_t arrivedNs, std::int64_t waitNs) {
        if (static_cast<double>(waitNs) <= kStandingFramePeriods * static_cast<double>(periodNs_)) {
            standing_ = 0;
            return false;
        }
        if (standing_++ == 0) {
            standingSinceNs_ = arrivedNs;
            standingReadySinceNs_ = frame.readyNs;
            standingBytes_ = 0;
            return false;
        }
        standingBytes_ += frame.bytes;
        if (standing_ < kStandingFramesToAct) {
            return false;
        }
        const std::int64_t arrivedOverNs = arrivedNs - standingSinceNs_;
        if (!ArrivedFurtherApartThanSent(frame.readyNs - standingReadySinceNs_, arrivedOverNs, arrivedOverNs < kLongStandingNs ? kSentInShareOfArrival : kSentInShareOfLongArrival)) {
            if (arrivedOverNs >= kMostStandingNs) {
                standing_ = 0;
            }
            return false;
        }
        standing_ = 0;
        passed_.clear();
        BelieveAfresh(BitsPerSecond(standingBytes_, arrivedNs - standingSinceNs_), arrivedNs);
        RememberDip(linkBps_, arrivedNs);
        // Never to more than before: frames larger than most can stand on a link that carries the stream.
        Lower(std::min(static_cast<double>(bitrateBps_), kShareOfLink * linkBps_), arrivedNs);
        return true;
    }

    // The first frame is the first test of the link. One that took too little time to measure still says what the link carries
    // at least.
    void StartFrom(std::uint32_t bytes, std::int64_t waitNs, std::int64_t nowNs) {
        const double carriedBps = BitsPerSecond(bytes, std::max(waitNs, kShortestMeasuredNs));
        if (waitNs >= kShortestMeasuredNs) {
            BelieveAfresh(carriedBps, nowNs);
        }
        ChangeTo(std::max(static_cast<double>(bitrateBps_), kShareOfLink * carriedBps));
    }

    void Judge(std::int64_t nowNs) {
        // A queue is still growing at the end of what is judged. The moment a link begins to be late, for whatever reason, its
        // frames arrive further apart than they were sent as well, once: so only the later half of the frames is asked.
        const std::size_t middle = waits_.size() / 2;
        const std::int64_t sentOverNs = readies_.back() - readies_[middle];
        const bool queueGrows = ArrivedFurtherApartThanSent(sentOverNs, sentOverNs + waits_.back() - waits_[middle]);
        const double waitFramePeriods = static_cast<double>(Quantile(waits_, 0.5)) / static_cast<double>(periodNs_);
        const double usedBps = BitsPerSecond(spanBytes_, nowNs - spanStartNs_);
        // What these frames were encoded at, which is less than was found for the stream where the link leaves it less.
        const double givenBps = GivenBps();
        const bool usedItsRate = usedBps >= kUsedShare * givenBps;
        waits_.clear();
        readies_.clear();

        if (waitFramePeriods > kVeryLateFramePeriods && queueGrows) {
            // Frames that stand in a queue arrive as fast as the link carries them.
            passed_.clear();
            BelieveAfresh(usedBps, nowNs);
            RememberDip(usedBps, nowNs);
            Lower(std::min(givenBps * kVeryLateStep, kShareOfLink * usedBps), nowNs);
            return;
        }
        BelieveWhatWasCarried(nowNs);
        if (waitFramePeriods > kLateFramePeriods) {
            Lower(givenBps * kLateStep, nowNs);
        } else if (usedItsRate) {
            const bool early = waitFramePeriods < kEarlyFramePeriods;
            // On the way back up, the rate that worked before the fall is the one to remember.
            if (!early || givenBps > workedBps_) {
                workedBps_ = static_cast<std::uint32_t>(givenBps);
            }
            if (early && nowNs - lastLessNs_ >= kSteadyBeforeMoreNs) {
                if (linkBps_ > 0) {
                    starting_ = false;
                }
                double wantedBps = givenBps * (starting_ ? kStartStep : givenBps < kReturnUntilShare * workedBps_ ? kReturnStep : kEarlyStep);
                // Up to its share of what the link is known to carry, measured or at least, the step may be as large as a start's.
                const double knownBps = std::max(linkBps_, atLeastBps_);
                wantedBps = std::max(wantedBps, std::min(kShareOfLink * knownBps, givenBps * kStartStep));
                // And not beyond its share of what the link carried in its slow moments, while they are remembered.
                if (const double slowBps = CarriedInSlowMoments(nowNs); slowBps > 0) {
                    wantedBps = std::min(wantedBps, std::max(kShareOfLink * slowBps, givenBps));
                }
                ChangeTo(wantedBps);
            }
        }
    }

    // What the frames of the last seconds show the link to carry, once any of them is new.
    void BelieveWhatWasCarried(std::int64_t nowNs) {
        while (!passed_.empty() && nowNs - passed_.front().atNs > kCarriedLifetimeNs) {
            passed_.pop_front();
        }
        if (passed_.empty() || passed_.back().atNs <= believedUntilNs_) {
            return;
        }
        std::optional<Shown> shown = ShownByDifference();
        if (!shown) {
            shown = ShownByOneSize();
        }
        if (!shown->carriedBps && shown->atLeastBps == 0) {
            return;
        }
        believedUntilNs_ = passed_.back().atNs;
        measured_.push_back({believedUntilNs_, *shown});
        while (believedUntilNs_ - measured_.front().atNs > kBelievedOverNs) {
            measured_.pop_front();
        }
        std::vector<double> carried;
        std::vector<double> atLeast;
        std::vector<std::int64_t> beyond;
        for (const Measured& measured : measured_) {
            if (measured.shown.carriedBps) {
                carried.push_back(*measured.shown.carriedBps);
            } else {
                atLeast.push_back(measured.shown.atLeastBps);
            }
            if (measured.shown.beyondNs) {
                beyond.push_back(*measured.shown.beyondNs);
            }
        }
        // Whether the link can be measured at all is what most of these say. On a link that can, the larger frames of one
        // window now and then happen to take no longer than the smaller ones; on one too fast for these frames, a window now
        // and then seems to measure it. A window that proves less than was measured says nothing either way: small frames
        // pass any link too quickly to show it.
        const double measuredBps = carried.empty() ? 0 : Middle(carried);
        std::erase_if(atLeast, [measuredBps](double provedBps) { return provedBps <= measuredBps; });
        if (!carried.empty() && carried.size() >= atLeast.size()) {
            linkBps_ = measuredBps;
            atLeastBps_ = 0;
        } else {
            linkBps_ = 0;
            atLeastBps_ = atLeast.empty() ? 0 : Middle(atLeast);
        }
        // Kept when the frames stop differing in size: it is the link's, and frames of one size cannot show it.
        if (!beyond.empty()) {
            beyondNs_ = Quantile(beyond, 0.5);
        }
    }

    // By how much longer the larger of two frames took. Whatever every frame takes beyond its own bytes, on the way or in the
    // screen, is in the time of each and not in the difference of the two. The middle one of all pairs that differ enough in
    // size, so that frames that were held up change nothing. Nothing when the frames do not differ enough to compare.
    std::optional<Shown> ShownByDifference() const {
        std::vector<std::uint32_t> sizes;
        sizes.reserve(passed_.size());
        for (const Passed& passed : passed_) {
            sizes.push_back(passed.bytes);
        }
        const std::uint32_t smallBytes = Quantile(sizes, 0.1);
        const std::uint32_t largeBytes = Quantile(sizes, 0.9);
        if (passed_.size() < kFewestPassedToCompare || largeBytes - smallBytes < std::max(kSmallestSpreadBytes, largeBytes / 4)) {
            return std::nullopt;
        }
        const std::int64_t apartBytes = (largeBytes - smallBytes) / 2;
        std::vector<double> nsPerByte;
        for (auto first = passed_.begin(); first != passed_.end(); ++first) {
            for (auto second = first + 1; second != passed_.end(); ++second) {
                const std::int64_t bytes = std::int64_t{second->bytes} - first->bytes;
                if (std::abs(bytes) >= apartBytes) {
                    nsPerByte.push_back(static_cast<double>(second->tookNs - first->tookNs) / static_cast<double>(bytes));
                }
            }
        }
        if (nsPerByte.size() < kFewestPairsToCompare) {
            return std::nullopt;
        }
        const double typical = Quantile(nsPerByte, 0.5);
        if (typical * (largeBytes - smallBytes) < static_cast<double>(kShortestDifferenceNs)) {
            return Shown{.atLeastBps = BitsPerSecond(largeBytes - smallBytes, kShortestDifferenceNs)};
        }
        // What a frame took beyond its bytes is the same for the small and the large: the time a link needs to get going for
        // any frame at all, and what the screen needs to take one in. A frame that was held up took longer than that.
        std::vector<std::int64_t> beyond;
        beyond.reserve(passed_.size());
        for (const Passed& passed : passed_) {
            beyond.push_back(passed.tookNs - static_cast<std::int64_t>(typical * passed.bytes));
        }
        return Shown{.carriedBps = 8e9 / typical, .beyondNs = std::max<std::int64_t>(Quantile(beyond, kBeyondShare), 0)};
    }

    // Frames of about one size: each one's time, less what every frame takes beyond its bytes as far as that is known, over its
    // size. A frame can be held up on its way or be taken in late, and cannot arrive sooner than the link carries it, so it is
    // the quicker ones that show the link.
    Shown ShownByOneSize() const {
        if (passed_.size() < kFewestPassedOfOneSize) {
            return {};
        }
        std::vector<std::uint32_t> sizes;
        std::vector<double> nsPerByte;
        for (const Passed& passed : passed_) {
            sizes.push_back(passed.bytes);
            nsPerByte.push_back(static_cast<double>(passed.tookNs - beyondNs_) / passed.bytes);
        }
        const std::uint32_t usualBytes = Quantile(sizes, 0.5);
        const double quick = Quantile(nsPerByte, kQuickShare);
        if (quick * usualBytes < static_cast<double>(kShortestMeasuredNs)) {
            return {.atLeastBps = BitsPerSecond(usualBytes, kShortestMeasuredNs)};
        }
        return {.carriedBps = 8e9 / quick};
    }

    void Lower(double wantedBps, std::int64_t nowNs) {
        ChangeTo(wantedBps);
        lastLessNs_ = nowNs;
        starting_ = false;
    }

    // The most the stream may have on the link as it is believed to be. Its largest frame takes one frame period of that link
    // to pass, and the encoder keeps to its rate only while that frame has room for a few average ones (encoder_rates.h).
    double MostBps() const {
        if (linkBps_ <= 0) {
            return ceilingBps_;
        }
        return std::clamp(linkBps_ / kFewestPeakFramesInLargestFrame, static_cast<double>(floorBps_), static_cast<double>(ceilingBps_));
    }

    // What the encoder has as its average: the rate that was found for the stream, or what the link leaves it where that is
    // less. Nothing is kept of the latter, so a link that is believed to carry more again gives the stream its rate back.
    double GivenBps() const { return std::min(static_cast<double>(bitrateBps_), MostBps()); }

    void ChangeTo(double wantedBps) {
        const auto wanted = static_cast<std::uint32_t>(std::clamp(wantedBps, static_cast<double>(floorBps_), MostBps()));
        if (wanted != bitrateBps_) {
            bitrateBps_ = wanted;
            ++change_;
            waits_.clear();
            readies_.clear();
        }
    }

    const std::uint32_t ceilingBps_;
    const std::uint32_t floorBps_;
    const Rational refresh_;
    const std::int64_t periodNs_;

    mutable std::mutex mutex_;
    std::uint32_t bitrateBps_;
    std::uint32_t workedBps_ = 0;
    double linkBps_ = 0;
    bool starting_ = true;
    std::uint32_t change_ = 0;
    std::deque<Frame> onTheWay_;
    std::deque<Passed> passed_;
    std::deque<Measured> measured_;
    std::int64_t beyondNs_ = 0;
    // What the link carried in each of its last moments of carrying less than was sent.
    std::deque<double> dips_;
    std::int64_t dipMemoryNs_ = kShortestDipMemoryNs;
    // Long ago, so that the first moment of less does not count as one that came soon after another.
    std::int64_t lastDipNs_ = INT64_MIN / 2;
    // When a moment of less last came or how long they are remembered last changed.
    std::int64_t dipMemorySinceNs_ = 0;
    double atLeastBps_ = 0;
    std::int64_t answeredNs_ = 0;
    bool anySent_ = false;
    std::int64_t firstReadyNs_ = 0;
    bool anyArrived_ = false;
    std::int64_t linkDelayNs_ = 0;
    std::int64_t linkFreeAtNs_ = INT64_MIN;
    // When the link last came back after it had let nothing through, as far as a frame's arrival showed it.
    std::int64_t cameBackAtNs_ = INT64_MIN;
    // Since when frames have been held back because nothing comes through.
    std::optional<std::int64_t> heldBackSinceNs_;
    int standing_ = 0;
    std::int64_t standingSinceNs_ = 0;
    std::int64_t standingReadySinceNs_ = 0;
    std::uint64_t standingBytes_ = 0;
    // Of the frames since the last judgement, in the order they arrived: how long each took, and when it was ready.
    std::vector<std::int64_t> waits_;
    std::vector<std::int64_t> readies_;
    std::int64_t believedUntilNs_ = 0;
    std::int64_t spanStartNs_ = 0;
    std::uint64_t spanBytes_ = 0;
    // Long ago, so that the first step up does not wait for a step down that never was.
    std::int64_t lastLessNs_ = INT64_MIN / 2;
};

}  // namespace aum
