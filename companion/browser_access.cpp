#include "browser_access.h"

#include "digest.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mstcpip.h>

#include <algorithm>
#include <array>

namespace aum {

namespace {

constexpr std::size_t kHardwareAddressBytes = 6;
constexpr std::size_t kHexDigitsPerByte = 2;
// A byte of 00-00-5E-00-53-01 with the separator after it.
constexpr std::size_t kSeparatedByte = kHexDigitsPerByte + 1;
constexpr char kCommentStart = '#';
constexpr std::string_view kSpaceAndTab = " \t";
constexpr std::string_view kDigits = "0123456789";
constexpr std::string_view kProxyWord = "proxy";
// What a page opened on this PC itself calls it. A page that points another name at this PC must not pass for one.
constexpr std::array<std::string_view, 3> kThisPcNames = {"localhost", "127.0.0.1", "[::1]"};

constexpr std::string_view kProxySaidNothing = "the proxy in front of this PC did not say which device the browser is on";
constexpr std::string_view kNotOpenedAsLocalhost = "a browser on this PC itself is let in only on a page opened as localhost";
constexpr std::string_view kNoHardwareAddress = "this PC cannot see a hardware address for a device that is not on its own network";

std::optional<SOCKADDR_INET> ParseIpAddress(const std::string& text) {
    SOCKADDR_INET address{};
    if (inet_pton(AF_INET, text.c_str(), &address.Ipv4.sin_addr) == 1) {
        address.si_family = AF_INET;
        return address;
    }
    if (inet_pton(AF_INET6, text.c_str(), &address.Ipv6.sin6_addr) == 1) {
        address.si_family = AF_INET6;
        return address;
    }
    return std::nullopt;
}

// As inet_ntop writes it, which is how the listener writes a peer's address, so that one address has one spelling.
std::string AddressText(const SOCKADDR_INET& address) {
    char text[INET6_ADDRSTRLEN] = "";
    if (address.si_family == AF_INET) {
        inet_ntop(AF_INET, &address.Ipv4.sin_addr, text, sizeof(text));
    } else {
        inet_ntop(AF_INET6, &address.Ipv6.sin6_addr, text, sizeof(text));
    }
    return text;
}

std::optional<std::string> NormalizedIpAddress(std::string_view text) {
    const std::optional<SOCKADDR_INET> address = ParseIpAddress(std::string(text));
    return address ? std::optional<std::string>(AddressText(*address)) : std::nullopt;
}

bool IsLoopback(const SOCKADDR_INET& address) {
    return INETADDR_ISLOOPBACK(reinterpret_cast<const SOCKADDR*>(&address)) != FALSE;
}

bool IsUnspecified(const SOCKADDR_INET& address) {
    return INETADDR_ISANY(reinterpret_cast<const SOCKADDR*>(&address)) != FALSE;
}

// 00-00-5E-00-53-01, as Windows shows one and as the list keeps one.
std::string HardwareAddressText(Bytes bytes) {
    const std::string digits = ToHex(bytes);
    std::string text;
    for (std::size_t index = 0; index < digits.size(); ++index) {
        if (index > 0 && index % kHexDigitsPerByte == 0) {
            text += '-';
        }
        text += digits[index] >= 'a' ? static_cast<char>(digits[index] - 'a' + 'A') : digits[index];
    }
    return text;
}

// Twelve hex digits in either case, with the same - or : between every two of them, or with nothing between them.
std::optional<std::string> ParseHardwareAddress(std::string_view text) {
    std::string digits(text);
    if (text.size() == kHardwareAddressBytes * kSeparatedByte - 1) {
        const char separator = text[kHexDigitsPerByte];
        if (separator != '-' && separator != ':') {
            return std::nullopt;
        }
        digits.clear();
        for (std::size_t byte = 0; byte < kHardwareAddressBytes; ++byte) {
            if (byte > 0 && text[byte * kSeparatedByte - 1] != separator) {
                return std::nullopt;
            }
            digits += text.substr(byte * kSeparatedByte, kHexDigitsPerByte);
        }
    }
    const std::optional<std::vector<std::uint8_t>> bytes = FromHex(digits);
    if (!bytes || bytes->size() != kHardwareAddressBytes) {
        return std::nullopt;
    }
    return HardwareAddressText(*bytes);
}

std::vector<std::string_view> Words(std::string_view line) {
    std::vector<std::string_view> words;
    for (std::size_t start = line.find_first_not_of(kSpaceAndTab); start != std::string_view::npos; start = line.find_first_not_of(kSpaceAndTab, start)) {
        const std::size_t end = std::min(line.find_first_of(kSpaceAndTab, start), line.size());
        words.push_back(line.substr(start, end - start));
        start = end;
    }
    return words;
}

// Adds the entry on the line to the list. False when the line holds something that is no entry and no comment.
bool TakeLine(std::string_view line, BrowserAllowList& list) {
    const std::vector<std::string_view> words = Words(line.substr(0, line.find(kCommentStart)));
    if (words.empty()) {
        return true;
    }
    if (words[0] == kProxyWord) {
        const std::optional<std::string> proxy = words.size() == 2 ? NormalizedIpAddress(words[1]) : std::nullopt;
        if (proxy) {
            list.proxies.insert(*proxy);
        }
        return proxy.has_value();
    }
    // Whatever follows the address is the owner's note.
    const std::optional<std::string> address = ParseHardwareAddress(words[0]);
    if (address) {
        list.hardwareAddresses.insert(*address);
    }
    return address.has_value();
}

// The Host header of a page opened on this PC itself, with or without a port.
bool NamesThisPc(std::string_view host) {
    return std::ranges::any_of(kThisPcNames, [host](std::string_view name) {
        if (!host.starts_with(name)) {
            return false;
        }
        const std::string_view port = host.substr(name.size());
        return port.empty() || (port.size() > 1 && port.front() == ':' && port.find_first_not_of(kDigits, 1) == std::string_view::npos);
    });
}

}  // namespace

BrowserAllowList ParseBrowserAllowList(std::string_view text) {
    BrowserAllowList list;
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        std::string_view line = text.substr(start, end - start);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        if (!TakeLine(line, list)) {
            list.unreadable.emplace_back(line);
        }
        start = end + 1;
    }
    return list;
}

std::optional<std::string> HardwareAddressOf(const std::string& ipAddress) {
    const std::optional<SOCKADDR_INET> address = ParseIpAddress(ipAddress);
    if (!address || IsLoopback(*address) || IsUnspecified(*address)) {
        return std::nullopt;
    }
    MIB_IPFORWARD_ROW2 route{};
    SOCKADDR_INET source{};
    // Behind a router, the neighbour this PC could see is the router.
    if (GetBestRoute2(nullptr, 0, nullptr, &*address, 0, &route, &source) != NO_ERROR || !IsUnspecified(route.NextHop)) {
        return std::nullopt;
    }
    MIB_IPNET_ROW2 neighbour{};
    neighbour.Address = *address;
    neighbour.InterfaceIndex = route.InterfaceIndex;
    if (ResolveIpNetEntry2(&neighbour, &source) != NO_ERROR || neighbour.PhysicalAddressLength != kHardwareAddressBytes) {
        return std::nullopt;
    }
    return HardwareAddressText({neighbour.PhysicalAddress, kHardwareAddressBytes});
}

BrowserAccess DecideBrowserAccess(const std::string& peerAddress, const std::string* realIp, std::string_view host, const BrowserAllowList& list,
                                  const HardwareAddressLookup& hardwareAddressOf) {
    const std::optional<SOCKADDR_INET> peer = ParseIpAddress(peerAddress);
    std::string device = peer ? AddressText(*peer) : peerAddress;
    if (list.proxies.contains(device)) {
        const std::optional<std::string> told = realIp == nullptr ? std::nullopt : NormalizedIpAddress(*realIp);
        if (!told) {
            return {false, device, std::string(kProxySaidNothing)};
        }
        device = *told;
    } else if (peer && IsLoopback(*peer)) {
        return NamesThisPc(host) ? BrowserAccess{true, device, {}} : BrowserAccess{false, device, std::string(kNotOpenedAsLocalhost)};
    }
    const std::optional<std::string> hardwareAddress = hardwareAddressOf(device);
    if (!hardwareAddress) {
        return {false, device, std::string(kNoHardwareAddress)};
    }
    if (!list.hardwareAddresses.contains(*hardwareAddress)) {
        return {false, device,
                "the hardware address of this browser's device is " + *hardwareAddress + ": to let it in, add that address to " + std::string(kBrowserAllowFile) +
                    " in the PC's state folder"};
    }
    return {true, device, {}};
}

}  // namespace aum
