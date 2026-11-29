#pragma once

#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>

namespace aum {

inline constexpr std::size_t kEdidBlockSize = 128;
inline constexpr std::size_t kFirstDetailedTimingOffset = 54;
inline constexpr std::uint64_t kDetailedTimingClockUnitHz = 10'000;
inline constexpr std::size_t kExtensionCountOffset = 126;
inline constexpr std::uint8_t kDisplayIdExtensionTag = 0x70;
inline constexpr std::uint8_t kDisplayIdTypeOneTimingTag = 0x03;
inline constexpr std::size_t kDisplayIdFirstDataBlockOffset = 5;
inline constexpr std::size_t kDisplayIdDataBlockHeaderBytes = 3;
inline constexpr std::size_t kDisplayIdTypeOneTimingBytes = 20;

struct DetailedTiming {
    std::uint32_t hActive;
    std::uint32_t vActive;
    std::uint32_t hBlank;
    std::uint32_t vBlank;
    std::uint64_t pixelClockHz;
    std::uint32_t widthMm;
    std::uint32_t heightMm;

    std::uint64_t hTotal() const { return std::uint64_t{hActive} + hBlank; }
    std::uint64_t vTotal() const { return std::uint64_t{vActive} + vBlank; }
};

struct Rational {
    std::uint64_t numerator;
    std::uint64_t denominator;

    double value() const { return static_cast<double>(numerator) / static_cast<double>(denominator); }
};

inline Rational Reduce(std::uint64_t numerator, std::uint64_t denominator) {
    const std::uint64_t divisor = std::gcd(numerator, denominator);
    return {numerator / divisor, denominator / divisor};
}

inline Rational RefreshRate(const DetailedTiming& timing) {
    return Reduce(timing.pixelClockHz, timing.hTotal() * timing.vTotal());
}

// Windows counts an indirect display's vertical syncs as clock * numerator / (denominator * ticks per second), in 64 bits. A
// numerator the size of a pixel clock takes that past 2^63 within an hour of the PC starting. From then on the count and the sync
// times are wrong, and a desktop shared with another monitor was seen to reach the display once in two seconds.
inline constexpr std::uint64_t kMaxStatedRateNumerator = 25'000;
// That clock has 10 million ticks a second on current Windows versions.
static_assert(kMaxStatedRateNumerator * 10'000'000 * (366ull * 24 * 60 * 60) < (1ull << 63), "a stated rate has to last for a year without a restart");

// The fraction nearest to `rate` whose numerator is at most `maxNumerator`, for a rate of 1 or more.
inline Rational CompactRate(Rational rate, std::uint64_t maxNumerator) {
    // How far a candidate is from the rate, counted in steps of 1 / (its denominator * the rate's denominator).
    const auto distance = [&rate](const Rational& candidate) {
        const std::uint64_t left = candidate.numerator * rate.denominator;
        const std::uint64_t right = rate.numerator * candidate.denominator;
        return left > right ? left - right : right - left;
    };

    // The convergents of the rate's continued fraction: each is nearer than every fraction with smaller terms.
    Rational previous{1, 0};
    Rational current{rate.numerator / rate.denominator, 1};
    if (current.numerator > maxNumerator) {
        return {maxNumerator, 1};
    }
    std::uint64_t dividend = rate.denominator;
    std::uint64_t remainder = rate.numerator % rate.denominator;
    while (remainder != 0) {
        const std::uint64_t term = dividend / remainder;
        const Rational next{term * current.numerator + previous.numerator, term * current.denominator + previous.denominator};
        if (next.numerator > maxNumerator) {
            // Part of the way to the next convergent may still fit, and can be nearer than the current one.
            const std::uint64_t steps = (maxNumerator - previous.numerator) / current.numerator;
            const Rational partial{steps * current.numerator + previous.numerator, steps * current.denominator + previous.denominator};
            return steps > 0 && distance(partial) * current.denominator < distance(current) * partial.denominator ? partial : current;
        }
        previous = current;
        current = next;
        const std::uint64_t rest = dividend % remainder;
        dividend = remainder;
        remainder = rest;
    }
    return current;
}

// The refresh rate a driver states to Windows for this timing.
inline Rational StatedRefreshRate(const DetailedTiming& timing) {
    return CompactRate(RefreshRate(timing), kMaxStatedRateNumerator);
}

inline bool HasValidChecksum(const std::uint8_t* block) {
    std::uint8_t sum = 0;
    for (std::size_t i = 0; i < kEdidBlockSize; ++i) {
        sum = static_cast<std::uint8_t>(sum + block[i]);
    }
    return sum == 0;
}

// The first Type I timing of a DisplayID extension block. Its fields hold each value minus one, its clock has 24 bits and it
// says nothing about the physical size.
inline std::optional<DetailedTiming> ReadDisplayIdTiming(const std::uint8_t* block) {
    const std::size_t sectionEnd = kDisplayIdFirstDataBlockOffset + block[2];
    if (block[0] != kDisplayIdExtensionTag || !HasValidChecksum(block) || sectionEnd >= kEdidBlockSize) {
        return std::nullopt;
    }
    std::size_t offset = kDisplayIdFirstDataBlockOffset;
    while (offset + kDisplayIdDataBlockHeaderBytes <= sectionEnd) {
        const std::size_t payloadBytes = block[offset + 2];
        const std::size_t next = offset + kDisplayIdDataBlockHeaderBytes + payloadBytes;
        if (next > sectionEnd) {
            return std::nullopt;
        }
        if (block[offset] == kDisplayIdTypeOneTimingTag && payloadBytes >= kDisplayIdTypeOneTimingBytes) {
            const std::uint8_t* d = block + offset + kDisplayIdDataBlockHeaderBytes;
            const auto field = [d](std::size_t at) { return (std::uint32_t{d[at]} | (std::uint32_t{d[at + 1]} << 8)) + 1; };
            DetailedTiming timing{};
            timing.pixelClockHz = ((std::uint64_t{d[0]} | (std::uint64_t{d[1]} << 8) | (std::uint64_t{d[2]} << 16)) + 1) * kDetailedTimingClockUnitHz;
            timing.hActive = field(4);
            timing.hBlank = field(6);
            timing.vActive = field(12);
            timing.vBlank = field(14);
            return timing;
        }
        offset = next;
    }
    return std::nullopt;
}

// The panel's native mode: the DisplayID timing when the EDID has one, otherwise its first detailed timing.
inline std::optional<DetailedTiming> ParseNativeTiming(const std::uint8_t* edid, std::size_t size) {
    static constexpr std::uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (size < kEdidBlockSize || !HasValidChecksum(edid)) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < sizeof(header); ++i) {
        if (edid[i] != header[i]) {
            return std::nullopt;
        }
    }

    const std::uint8_t* d = edid + kFirstDetailedTimingOffset;
    const std::uint32_t clockUnits = d[0] | (std::uint32_t{d[1]} << 8);
    if (clockUnits == 0) {
        return std::nullopt;
    }

    DetailedTiming timing{};
    timing.pixelClockHz = clockUnits * kDetailedTimingClockUnitHz;
    timing.hActive = d[2] | (std::uint32_t{d[4] & 0xF0u} << 4);
    timing.hBlank = d[3] | (std::uint32_t{d[4] & 0x0Fu} << 8);
    timing.vActive = d[5] | (std::uint32_t{d[7] & 0xF0u} << 4);
    timing.vBlank = d[6] | (std::uint32_t{d[7] & 0x0Fu} << 8);
    timing.widthMm = d[12] | (std::uint32_t{d[14] & 0xF0u} << 4);
    timing.heightMm = d[13] | (std::uint32_t{d[14] & 0x0Fu} << 8);

    for (std::size_t index = 1; index <= edid[kExtensionCountOffset] && (index + 1) * kEdidBlockSize <= size; ++index) {
        auto displayIdTiming = ReadDisplayIdTiming(edid + index * kEdidBlockSize);
        if (displayIdTiming) {
            displayIdTiming->widthMm = timing.widthMm;
            displayIdTiming->heightMm = timing.heightMm;
            return displayIdTiming;
        }
    }
    return timing;
}

}  // namespace aum
