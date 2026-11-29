#include "clock.h"
#include "commands.h"
#include "dda_source.h"
#include "edid.h"
#include "gpu.h"
#include "gpu_clock_holder.h"
#include "latency_stats.h"
#include "pattern_source.h"
#include "video_pipeline.h"
#include "win_error.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace aum {

// Measures capture to encoded bitstream at the target load, with no phone or driver involved.
int RunEncoderBench(const Options& options) {
    const std::wstring adapterName = options.Text(L"adapter");
    const std::wstring ddaOutput = options.Text(L"dda-output");

    std::uint32_t width = static_cast<std::uint32_t>(options.Number(L"width", 2400));
    std::uint32_t height = static_cast<std::uint32_t>(options.Number(L"height", 1080));
    const Rational refresh = SnapRefreshRate(options.Number(L"fps", 120));
    const double seconds = options.Number(L"seconds", 5);

    LUID adapter{};
    if (!ddaOutput.empty()) {
        const auto location = DdaSource::Locate(ddaOutput);
        if (!location) {
            throw std::runtime_error("no display output named " + Narrow(ddaOutput));
        }
        adapter = location->adapter;
        width = location->width;
        height = location->height;
    } else if (!adapterName.empty()) {
        const auto found = FindAdapter(adapterName);
        if (!found) {
            throw std::runtime_error("no GPU matching " + Narrow(adapterName));
        }
        adapter = *found;
    } else {
        adapter = PreferredEncodingAdapter();
    }

    GpuDevice gpu = CreateGpuDevice(adapter);
    const GpuClockHolder clockHolder(adapter, static_cast<int>(options.Number(L"gpu-hold", DefaultClockHoldCopies(adapter))));
    std::unique_ptr<FrameSource> source;
    if (!ddaOutput.empty()) {
        source = std::make_unique<DdaSource>(gpu, ddaOutput);
    } else {
        source = std::make_unique<PatternSource>(gpu, width, height, refresh, PatternNamed(options.Text(L"pattern", L"bands")));
    }

    EncoderSettings settings;
    settings.codec = options.Text(L"codec", L"hevc") == L"h264" ? VideoCodec::H264 : VideoCodec::Hevc;
    settings.width = width;
    settings.height = height;
    settings.refresh = refresh;
    settings.bitrateBps = static_cast<std::uint32_t>(options.Number(L"bitrate-mbps", 100) * 1'000'000);
    // The peak rate and the largest frame as a link of limited rate sets them, in place of those of a link without limit.
    EncoderRates rates = settings.RatesAtStart();
    rates.peakBps = static_cast<std::uint32_t>(options.Number(L"peak-mbps", rates.peakBps / 1e6) * 1'000'000);
    rates.largestFrameBits = static_cast<std::uint32_t>(options.Number(L"largest-frame-kbit", rates.largestFrameBits / 1e3) * 1'000);
    settings.startRates = rates;

    FILE* dump = nullptr;
    const std::wstring dumpPath = options.Text(L"dump");
    if (!dumpPath.empty() && _wfopen_s(&dump, dumpPath.c_str(), L"wb") != 0) {
        throw std::runtime_error("cannot open the dump file");
    }

    LatencyStats stats(nullptr);
    std::mutex sizesMutex;
    std::vector<std::uint32_t> sizes;
    VideoPipeline pipeline(gpu, *source, settings, stats, [&](const EncodedFrame& frame) {
        {
            const std::lock_guard lock(sizesMutex);
            sizes.push_back(frame.size);
        }
        if (dump) {
            std::fwrite(frame.data, 1, frame.size, dump);
            if (frame.frameId < 3) {
                std::printf("frame %llu: %u bytes, keyframe flag %d, starts %02X %02X %02X %02X %02X %02X\n", frame.frameId, frame.size, frame.isKeyframe ? 1 : 0, frame.data[0],
                            frame.data[1], frame.data[2], frame.data[3], frame.data[4], frame.data[5]);
            }
        }
        return true;
    });

    std::printf("GPU %s, encoder %s, %ux%u at %.3f Hz, %s, %.1f Mbps, at most %.1f Mbps for a while and %u kbit in one frame\n", Narrow(DescribeAdapter(adapter)).c_str(),
                Narrow(pipeline.EncoderName()).c_str(), width, height, refresh.value(), MimeType(settings.codec), rates.averageBps / 1e6, rates.peakBps / 1e6,
                rates.largestFrameBits / 1000);

    const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const int keyframeAtSecond = static_cast<int>(options.Number(L"keyframe-at-second", 0));
    std::thread timer([&] {
        const std::int64_t endNs = NowNs() + static_cast<std::int64_t>(seconds * 1e9);
        int second = 0;
        while (NowNs() < endNs) {
            Sleep(1000);
            stats.PrintSecond(refresh.value());
            if (++second == keyframeAtSecond) {
                pipeline.RequestKeyframe();
            }
        }
        SetEvent(stop);
    });
    pipeline.Run(stop);
    timer.join();

    const RunSummary summary = stats.Summarize();
    std::printf("captured %.1f fps, encoded %.1f fps, %.1f Mbps, dropped before encode %llu\n", summary.capturedFps, summary.encodedFps,
                summary.megabitsPerSecond, summary.droppedBeforeEncode);
    {
        // The first second holds the keyframe and the encoder finding its level.
        const std::lock_guard lock(sizesMutex);
        const auto firstCounted = static_cast<std::size_t>(refresh.value());
        if (sizes.size() > firstCounted) {
            sizes.erase(sizes.begin(), sizes.begin() + static_cast<std::ptrdiff_t>(firstCounted));
            std::sort(sizes.begin(), sizes.end());
            const auto kbitAt = [&](double share) { return sizes[std::min(sizes.size() - 1, static_cast<std::size_t>(share * static_cast<double>(sizes.size())))] / 125.0; };
            std::printf("frames after the first second, kbit: p10 %.0f, p50 %.0f, p90 %.0f, p99 %.0f, largest %.0f\n", kbitAt(0.1), kbitAt(0.5), kbitAt(0.9), kbitAt(0.99),
                        sizes.back() / 125.0);
        }
    }
    CloseHandle(stop);
    if (dump) {
        std::fclose(dump);
    }
    return 0;
}

}  // namespace aum
