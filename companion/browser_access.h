#pragma once

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace aum {

// The file in the state folder that holds the list.
inline constexpr std::string_view kBrowserAllowFile = "browser-allow.txt";

// The browsers that may show this PC's screen: the hardware addresses of their devices, and the reverse proxies whose word
// about a browser's address is taken.
struct BrowserAllowList {
    std::set<std::string> hardwareAddresses;   // "00-00-5E-00-53-01"
    std::set<std::string> proxies;             // IP addresses as text, in the form the peer address has
    std::vector<std::string> unreadable;       // lines that are neither, as written
};

// One entry per line, and # starts a comment: a hardware address with an optional note after it, or `proxy` and an IP address.
BrowserAllowList ParseBrowserAllowList(std::string_view text);

// The hardware address of a device on one of this PC's own networks, by its IP address. Nothing for an address behind a
// router, for one that does not answer, and for text that is no IP address.
std::optional<std::string> HardwareAddressOf(const std::string& ipAddress);

struct BrowserAccess {
    bool allowed = false;
    std::string remote;   // the address of the browser's device, for logs
    std::string reason;   // why not, as one sentence the page shows; empty when allowed
};

using HardwareAddressLookup = std::function<std::optional<std::string>(const std::string& ipAddress)>;

// A listed proxy is believed about which device the browser is on, and a browser on this PC itself is let in on a page that
// names this PC as localhost; any other browser is let in by the hardware address of its device.
BrowserAccess DecideBrowserAccess(const std::string& peerAddress, const std::string* realIp, std::string_view host, const BrowserAllowList& list,
                                  const HardwareAddressLookup& hardwareAddressOf);

}  // namespace aum
