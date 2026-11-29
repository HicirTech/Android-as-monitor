#include "digest.h"

#include <windows.h>
#include <bcrypt.h>

#include <stdexcept>

namespace aum {

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";
constexpr char kBase64Digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void Hash(BCRYPT_ALG_HANDLE algorithm, std::string_view key, Bytes data, std::span<std::uint8_t> digest) {
    const NTSTATUS status = BCryptHash(algorithm, key.empty() ? nullptr : reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())), static_cast<ULONG>(key.size()),
                                       const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()), digest.data(), static_cast<ULONG>(digest.size()));
    if (!BCRYPT_SUCCESS(status)) {
        throw std::runtime_error("BCryptHash failed");
    }
}

int HexValue(char digit) {
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    if (digit >= 'a' && digit <= 'f') {
        return digit - 'a' + 10;
    }
    if (digit >= 'A' && digit <= 'F') {
        return digit - 'A' + 10;
    }
    return -1;
}

}  // namespace

Sha256Digest Sha256(Bytes data) {
    Sha256Digest digest;
    Hash(BCRYPT_SHA256_ALG_HANDLE, {}, data, digest);
    return digest;
}

Sha256Digest HmacSha256(std::string_view key, std::initializer_list<Bytes> parts) {
    std::vector<std::uint8_t> message;
    for (const Bytes part : parts) {
        message.insert(message.end(), part.begin(), part.end());
    }
    Sha256Digest digest;
    Hash(BCRYPT_HMAC_SHA256_ALG_HANDLE, key, message, digest);
    return digest;
}

Sha1Digest Sha1(Bytes data) {
    Sha1Digest digest;
    Hash(BCRYPT_SHA1_ALG_HANDLE, {}, data, digest);
    return digest;
}

void FillRandom(std::span<std::uint8_t> target) {
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, target.data(), static_cast<ULONG>(target.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        throw std::runtime_error("BCryptGenRandom failed");
    }
}

std::string ToHex(Bytes bytes) {
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const std::uint8_t byte : bytes) {
        text += kHexDigits[byte >> 4];
        text += kHexDigits[byte & 0x0F];
    }
    return text;
}

std::optional<std::vector<std::uint8_t>> FromHex(std::string_view text) {
    if (text.size() % 2 != 0) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t index = 0; index < text.size(); index += 2) {
        const int high = HexValue(text[index]);
        const int low = HexValue(text[index + 1]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        bytes.push_back(static_cast<std::uint8_t>(high << 4 | low));
    }
    return bytes;
}

std::string ToBase64(Bytes bytes) {
    std::string text;
    text.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const bool hasSecond = index + 1 < bytes.size();
        const bool hasThird = index + 2 < bytes.size();
        const std::uint32_t group = static_cast<std::uint32_t>(bytes[index]) << 16 | (hasSecond ? static_cast<std::uint32_t>(bytes[index + 1]) << 8 : 0) |
                                    (hasThird ? bytes[index + 2] : 0);
        text += kBase64Digits[group >> 18];
        text += kBase64Digits[(group >> 12) & 0x3F];
        text += hasSecond ? kBase64Digits[(group >> 6) & 0x3F] : '=';
        text += hasThird ? kBase64Digits[group & 0x3F] : '=';
    }
    return text;
}

bool SameBytes(Bytes left, Bytes right) {
    if (left.size() != right.size()) {
        return false;
    }
    std::uint8_t difference = 0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        difference |= static_cast<std::uint8_t>(left[index] ^ right[index]);
    }
    return difference == 0;
}

}  // namespace aum
