#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace aum {

using Bytes = std::span<const std::uint8_t>;
using Sha256Digest = std::array<std::uint8_t, 32>;
using Sha1Digest = std::array<std::uint8_t, 20>;

inline Bytes AsBytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

Sha256Digest Sha256(Bytes data);
// The parts are hashed one after another, as if they were joined.
Sha256Digest HmacSha256(std::string_view key, std::initializer_list<Bytes> parts);
// Only because the WebSocket handshake asks for it; nothing secret rests on SHA-1 here.
Sha1Digest Sha1(Bytes data);

void FillRandom(std::span<std::uint8_t> target);

std::string ToHex(Bytes bytes);
// Empty for anything that is not a whole number of bytes in hex digits.
std::optional<std::vector<std::uint8_t>> FromHex(std::string_view text);
std::string ToBase64(Bytes bytes);

// Takes the same time wherever the first difference is, so a guess cannot be timed towards the answer.
bool SameBytes(Bytes left, Bytes right);

}  // namespace aum
