#include "tone_source.h"

#include "clock.h"

#include <cmath>
#include <vector>

namespace aum {

static constexpr double kToneHz = 440.0;
static constexpr float kAmplitude = 0.1f;
static constexpr std::uint32_t kPacketFrames = 480;
static constexpr double kTwoPi = 6.283185307179586;
static constexpr std::int64_t kNsPerTimerUnit = 100;

ToneSource::ToneSource(Sink sink) : sink_(std::move(sink)) {}

ToneSource::~ToneSource() {
    stopping_ = true;
    if (thread_.joinable()) {
        thread_.join();
    }
}

void ToneSource::Start() {
    thread_ = std::thread([this] {
        // A plain sleep ends on Windows' timer tick, about every 16 ms, which would send the tone in pairs of packets. A playback
        // endpoint hands its sound over every 10 ms, and the tone stands in for one.
        const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const std::int64_t packetNs = std::int64_t{kPacketFrames} * 1'000'000'000 / kSampleRate;
        std::vector<float> samples(std::size_t{kPacketFrames} * 2);
        double phase = 0;
        std::int64_t nextNs = NowNs();
        while (!stopping_) {
            for (std::uint32_t frame = 0; frame < kPacketFrames; ++frame) {
                const float value = kAmplitude * static_cast<float>(std::sin(phase));
                samples[frame * 2] = value;
                samples[frame * 2 + 1] = value;
                phase = std::fmod(phase + kTwoPi * kToneHz / kSampleRate, kTwoPi);
            }
            sink_(samples.data(), kPacketFrames);
            nextNs += packetNs;
            const std::int64_t waitNs = nextNs - NowNs();
            if (waitNs <= 0) {
                continue;
            }
            LARGE_INTEGER due;
            due.QuadPart = -(waitNs / kNsPerTimerUnit);
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, INFINITE);
            } else {
                Sleep(static_cast<DWORD>(waitNs / 1'000'000));
            }
        }
        if (timer) {
            CloseHandle(timer);
        }
    });
}

}  // namespace aum
