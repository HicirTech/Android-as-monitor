#include "../browser_access.h"

#include <cstdio>
#include <map>
#include <set>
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

static constexpr const char* kCar = "00-00-5E-00-53-01";
static constexpr const char* kTablet = "00-00-5E-00-53-02";
static constexpr const char* kStranger = "00-00-5E-00-53-09";
static constexpr const char* kCarIp = "192.0.2.7";
static constexpr const char* kCarIpv6 = "2001:db8::7";
static constexpr const char* kStrangerIp = "192.0.2.9";
static constexpr const char* kProxyIp = "198.51.100.2";
static constexpr const char* kPublicIp = "203.0.113.50";
static constexpr const char* kThisPc = "127.0.0.1";
static constexpr const char* kList = "00-00-5E-00-53-01 the car\nproxy 198.51.100.2\n";
static constexpr const char* kNoHardwareAddress = "this PC cannot see a hardware address for a device that is not on its own network";

// This PC's neighbour table, as far as the tests need one: the devices on its own network, by IP address.
static std::optional<std::string> Neighbour(const std::string& ipAddress) {
    static const std::map<std::string, std::string> neighbours = {{kCarIp, kCar}, {kCarIpv6, kCar}, {kStrangerIp, kStranger}};
    const auto found = neighbours.find(ipAddress);
    return found == neighbours.end() ? std::nullopt : std::optional<std::string>(found->second);
}

static BrowserAccess Decide(const std::string& peer, const std::string* realIp, std::string_view host = "screen.example", const char* list = kList) {
    return DecideBrowserAccess(peer, realIp, host, ParseBrowserAllowList(list), Neighbour);
}

static void AnAddressIsReadInEachOfItsThreeForms() {
    const BrowserAllowList list = ParseBrowserAllowList("00-00-5E-00-53-01\n00:00:5e:00:53:02\n00005E005303\n");
    Check(list.hardwareAddresses == std::set<std::string>{kCar, kTablet, "00-00-5E-00-53-03"}, "with dashes, with colons in lower case and with neither, all kept alike");
    Check(list.proxies.empty() && list.unreadable.empty(), "and nothing else comes of them");
}

static void NotesCommentsAndBlankLinesAreLeftOut() {
    const BrowserAllowList list =
        ParseBrowserAllowList("# the screens of this house\r\n\r\n \t\r\n  00-00-5E-00-53-01 the car's centre screen # since May\r\n00-00-5E-00-53-02\t#\r\n# 00-00-5E-00-53-09\n");
    Check(list.hardwareAddresses == std::set<std::string>{kCar, kTablet}, "an address is read before its note and its comment, and a commented-out one is not");
    Check(list.proxies.empty() && list.unreadable.empty(), "comments, blank lines and Windows line ends are no entries");
}

static void AProxyIsNamedByItsIpAddress() {
    const BrowserAllowList list = ParseBrowserAllowList("proxy 198.51.100.2\nproxy 2001:DB8:0:0::2 # the other one\n");
    Check(list.proxies == std::set<std::string>{kProxyIp, "2001:db8::2"}, "IPv4 and IPv6, kept as the listener writes a peer's address");
    Check(list.hardwareAddresses.empty() && list.unreadable.empty(), "and nothing else comes of them");
}

static void ALineThatIsNeitherIsKeptAsWritten() {
    const std::vector<std::string> lines = {
        "00-00-5E-00-53", "00-00-5E-00-53-0G", "00-00:5E-00-53-01", "00-00-5E-00-53-01-", "0000-5E00-5301", "proxy", "proxy screen.example",
        "proxy 198.51.100.2 198.51.100.3", "  the car  ",
    };
    std::string text;
    for (const std::string& line : lines) {
        text += line + "\n";
    }
    const BrowserAllowList list = ParseBrowserAllowList(text);
    Check(list.unreadable == lines, "addresses written in any other way, proxy lines without exactly one IP address, and words that are neither");
    Check(list.hardwareAddresses.empty() && list.proxies.empty(), "and none of them counts");
}

static void AListedDeviceIsLetIn() {
    const BrowserAccess access = Decide(kCarIp, nullptr);
    Check(access.allowed && access.remote == kCarIp && access.reason.empty(), "a listed device that connects by itself is let in");
}

static void AListedDeviceIsLetInThroughAListedProxy() {
    const std::string realIp = kCarIp;
    const BrowserAccess access = Decide(kProxyIp, &realIp);
    Check(access.allowed, "the proxy is believed about which device the browser is on");
    Check(access.remote == kCarIp, "and the browser is that device, not the proxy: " + access.remote);

    const std::string spelledOtherwise = "2001:DB8:0::7";
    const BrowserAccess ipv6 = Decide(kProxyIp, &spelledOtherwise);
    Check(ipv6.allowed && ipv6.remote == kCarIpv6, "an IPv6 address it names is looked up as the listener would write it: " + ipv6.remote);
}

static void OnlyAListedProxyIsBelieved() {
    const std::string realIp = kCarIp;
    const BrowserAccess access = Decide(kStrangerIp, &realIp);
    Check(!access.allowed && access.remote == kStrangerIp, "a peer that is no proxy is the browser's device, whatever its X-Real-IP says");
    Check(access.reason.find(kStranger) != std::string::npos, "and is judged by its own hardware address: " + access.reason);
}

static void AProxyThatDoesNotSayIsRefused() {
    const BrowserAccess silent = Decide(kProxyIp, nullptr);
    Check(!silent.allowed && silent.reason == "the proxy in front of this PC did not say which device the browser is on", "a listed proxy without X-Real-IP is refused: " + silent.reason);
    Check(silent.remote == kProxyIp, "with the proxy as the only address there is to log");
    const std::string twoAddresses = "192.0.2.7, 192.0.2.8";
    Check(Decide(kProxyIp, &twoAddresses).reason == silent.reason, "and so is one whose X-Real-IP is not one IP address");
}

static void ADeviceBehindARouterIsRefused() {
    const std::string realIp = kPublicIp;
    const BrowserAccess access = Decide(kProxyIp, &realIp);
    Check(!access.allowed && access.reason == kNoHardwareAddress, "a browser the proxy places at a public address is refused: " + access.reason);
    Check(access.remote == kPublicIp, "and named by that address");
}

static void AnUnlistedDeviceIsToldItsHardwareAddress() {
    const BrowserAccess access = Decide(kStrangerIp, nullptr);
    Check(!access.allowed && access.remote == kStrangerIp, "a device whose hardware address is not listed is refused");
    Check(access.reason.find(kStranger) != std::string::npos && access.reason.find("browser-allow.txt") != std::string::npos,
          "and told its hardware address and the file to add it to: " + access.reason);
}

static void ABrowserOnThisPcIsLetInOnlyOnAPageOpenedAsLocalhost() {
    for (const char* host : {"localhost", "localhost:27190", "127.0.0.1", "127.0.0.1:27190", "[::1]:27190"}) {
        const BrowserAccess access = Decide(kThisPc, nullptr, host, "");
        Check(access.allowed && access.remote == kThisPc, std::string("a page on this PC opened as ") + host + " is let in, with no list at all");
    }
    Check(Decide("127.0.0.5", nullptr, "localhost", "").allowed && Decide("::1", nullptr, "[::1]", "").allowed, "from any of this PC's own addresses");
    for (const char* host : {"screen.example", "screen.example:27190", "localhost.screen.example", "127.0.0.10", "localhost:", "localhost:x27190", ""}) {
        const BrowserAccess access = Decide(kThisPc, nullptr, host);
        Check(!access.allowed && access.remote == kThisPc && !access.reason.empty(), std::string("but not on a page that calls this PC \"") + host + "\"");
    }
}

static void AProxyOnThisPcIsBelievedLikeAnyOther() {
    const std::string realIp = kCarIp;
    const BrowserAccess access = Decide(kThisPc, &realIp, "localhost", "proxy 127.0.0.1\n00-00-5E-00-53-01\n");
    Check(access.allowed && access.remote == kCarIp, "a listed proxy on this PC speaks for the browser, which is then judged by its own device");
    const std::string itself = kThisPc;
    Check(Decide(kProxyIp, &itself, "localhost").reason == kNoHardwareAddress, "and a proxy that says the browser is on this PC does not make it one");
}

static void AProxysAddressMatchesHoweverItIsWritten() {
    const std::string realIp = kCarIp;
    Check(Decide("2001:DB8:0::2", &realIp, "screen.example", "proxy 2001:db8::2\n00-00-5E-00-53-01\n").allowed, "both are taken to one spelling before they are compared");
}

static void NoNetworkIsAskedAboutWhatCannotHaveAHardwareAddress() {
    for (const char* text : {"", "screen.example", "192.0.2", "192.0.2.7.1", "00-00-5E-00-53-01"}) {
        Check(!HardwareAddressOf(text).has_value(), std::string("nothing for text that is no IP address: \"") + text + "\"");
    }
    for (const char* text : {"127.0.0.1", "127.1.2.3", "::1", "0.0.0.0", "::"}) {
        Check(!HardwareAddressOf(text).has_value(), std::string("nor for this PC itself or for no address at all: ") + text);
    }
}

int main() {
    AnAddressIsReadInEachOfItsThreeForms();
    NotesCommentsAndBlankLinesAreLeftOut();
    AProxyIsNamedByItsIpAddress();
    ALineThatIsNeitherIsKeptAsWritten();
    AListedDeviceIsLetIn();
    AListedDeviceIsLetInThroughAListedProxy();
    OnlyAListedProxyIsBelieved();
    AProxyThatDoesNotSayIsRefused();
    ADeviceBehindARouterIsRefused();
    AnUnlistedDeviceIsToldItsHardwareAddress();
    ABrowserOnThisPcIsLetInOnlyOnAPageOpenedAsLocalhost();
    AProxyOnThisPcIsBelievedLikeAnyOther();
    AProxysAddressMatchesHoweverItIsWritten();
    NoNetworkIsAskedAboutWhatCannotHaveAHardwareAddress();
    std::printf(failures == 0 ? "browser access tests passed\n" : "%d browser access checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
