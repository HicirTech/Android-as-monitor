#pragma once

#include "../shared/edid_timing.h"

#include <cstdint>

namespace aum {

// What an encoder may spend: on average, for a while, and on one frame.
struct EncoderRates {
    std::uint32_t averageBps = 0;
    std::uint32_t peakBps = 0;
    std::uint32_t largestFrameBits = 0;

    bool operator==(const EncoderRates&) const = default;
};

inline constexpr std::uint32_t kPeakToAverageRatio = 2;
// How many frames at the peak rate one frame may use. A single frame is what ultra low latency tuning defaults to, which
// starves a full-screen change.
inline constexpr std::uint32_t kLargestFrameInPeakFrames = 3;
// The largest frame is the buffer of the encoder's rate control, and NVENC keeps to its average rate only while that buffer has
// room for more than two frames at the peak rate. With room for two or fewer it sends what the buffer lets it: on a moving
// picture up to half as much again as its average while the buffer holds over two average frames, less than its average and
// frames as large as the buffer itself once it holds fewer. `encoder-bench --peak-mbps --largest-frame-kbit` shows it.
inline constexpr double kFewestPeakFramesInLargestFrame = 2.1;

// The rates for a link that carries far more than the stream, where a frame of any size costs a millisecond or two.
inline EncoderRates RatesWithoutLinkLimit(std::uint32_t averageBps, Rational refresh) {
    EncoderRates rates;
    rates.averageBps = averageBps;
    rates.peakBps = averageBps * kPeakToAverageRatio;
    rates.largestFrameBits = static_cast<std::uint32_t>(std::uint64_t{rates.peakBps} * kLargestFrameInPeakFrames * refresh.denominator / refresh.numerator);
    return rates;
}

}  // namespace aum
