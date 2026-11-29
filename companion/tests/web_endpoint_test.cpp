#include "../web_endpoint.h"
#include "../websocket.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace aum;
using namespace std::string_literals;

static int failures = 0;

static void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

static constexpr DWORD kPatientMs = 20000;
static constexpr int kShortTimeoutMs = 300;
static constexpr DWORD kTrickleIntervalMs = 50;
static constexpr ULONGLONG kCutOffWithinMs = 2000;
static constexpr std::size_t kSmallHeadBytes = 64;
static constexpr std::size_t kRoomyMessageBytes = 1 << 20;
static constexpr const char* kPeer = "127.0.0.1";
// Who the access check says the browser is, which is not the peer when a proxy speaks for it.
static constexpr const char* kBrowserDevice = "192.0.2.7";
static constexpr std::string_view kSameOrigin = "Origin: https://screen.example\r\n";
static constexpr std::string_view kClientKey = "dGhlIHNhbXBsZSBub25jZQ==";
static constexpr std::string_view kClientAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
static constexpr std::string_view kIndexBody = "<!doctype html><title>screen</title>\n";
static constexpr std::string_view kClientBody = "export const ready = true;\n";

static std::filesystem::path ScratchRoot() {
    return std::filesystem::temp_directory_path() / ("aum-web-endpoint-test-" + std::to_string(GetCurrentProcessId()));
}

static void WriteFile(const std::filesystem::path& path, std::string_view content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

static std::filesystem::path ClientFolder() {
    const std::filesystem::path folder = ScratchRoot() / "browser";
    WriteFile(folder / "index.html", kIndexBody);
    WriteFile(folder / "client.js", kClientBody);
    WriteFile(folder / "client.test.js", "test();\n");
    WriteFile(folder / "notes.txt", "notes\n");
    return folder;
}

// Both ends of one loopback connection: the browser's and the one a server accepted.
struct LoopbackPair {
    SOCKET browser;
    SOCKET server;
};

static LoopbackPair ConnectLoopback() {
    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    listen(listener, 1);
    int length = sizeof(address);
    getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
    const SOCKET browser = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    connect(browser, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    const SOCKET server = accept(listener, nullptr, nullptr);
    closesocket(listener);
    setsockopt(browser, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&kPatientMs), sizeof(kPatientMs));
    return {browser, server};
}

static void SendText(SOCKET socket, std::string_view text) {
    send(socket, text.data(), static_cast<int>(text.size()), 0);
}

static bool ReceiveExactly(SOCKET socket, void* target, std::size_t size) {
    auto* cursor = static_cast<char*>(target);
    while (size > 0) {
        const int received = recv(socket, cursor, static_cast<int>(size), 0);
        if (received <= 0) {
            return false;
        }
        cursor += received;
        size -= static_cast<std::size_t>(received);
    }
    return true;
}

static std::string ResponseHeader(const std::string& response, const std::string& name) {
    const std::string marker = "\r\n" + name + ": ";
    const std::size_t start = response.find(marker);
    if (start == std::string::npos) {
        return {};
    }
    const std::size_t valueStart = start + marker.size();
    return response.substr(valueStart, response.find("\r\n", valueStart) - valueStart);
}

// The head, and as much body as Content-Length announces; never a byte beyond, which after a 101 belongs to the WebSocket.
static std::string ReadResponse(SOCKET browser) {
    std::string response;
    char character;
    while (!response.ends_with("\r\n\r\n") && ReceiveExactly(browser, &character, 1)) {
        response += character;
    }
    const std::string length = ResponseHeader(response, "Content-Length");
    if (!length.empty()) {
        std::string body(std::stoul(length), '\0');
        if (!body.empty() && ReceiveExactly(browser, body.data(), body.size())) {
            response += body;
        }
    }
    return response;
}

static std::string BodyOf(const std::string& response) {
    const std::size_t end = response.find("\r\n\r\n");
    return end == std::string::npos ? std::string() : response.substr(end + 4);
}

// A short text frame as a browser sends it.
static std::string MaskedTextFrame(std::string_view text) {
    static constexpr char kMask[] = {0x11, 0x22, 0x33, 0x44};
    std::string frame = {static_cast<char>(0x81), static_cast<char>(0x80 | text.size())};
    frame.append(kMask, sizeof(kMask));
    for (std::size_t index = 0; index < text.size(); ++index) {
        frame += static_cast<char>(text[index] ^ kMask[index % sizeof(kMask)]);
    }
    return frame;
}

static std::string UpgradeRequest(std::string_view extraHeaders) {
    return "GET /ws HTTP/1.1\r\nHost: screen.example\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\nSec-WebSocket-Key: " + std::string(kClientKey) +
           "\r\nSec-WebSocket-Version: 13\r\n" + std::string(extraHeaders) + "\r\n";
}

static const BrowserAccess kLetIn = {true, kBrowserDevice, {}};

static BrowserAccess LetIn(const std::string&, const std::string*, std::string_view) {
    return kLetIn;
}

// What the access check was asked the last time it was asked.
struct AccessQuestion {
    std::string peerAddress;
    std::optional<std::string> realIp;
    std::string host;
};

// One connection served on its own thread while this thread plays the browser.
class Exchange {
public:
    Exchange(const WebFiles& files, std::string_view request, const WebLimits& limits = {}, const BrowserAccess& answer = kLetIn) {
        const LoopbackPair pair = ConnectLoopback();
        browser_ = pair.browser;
        const ULONGLONG started = GetTickCount64();
        std::thread server([&] {
            const auto access = [&](const std::string& peerAddress, const std::string* realIp, std::string_view host) {
                ++timesAsked_;
                question_ = {peerAddress, realIp == nullptr ? std::nullopt : std::optional<std::string>(*realIp), std::string(host)};
                return answer;
            };
            screen_ = ServeWebConnection(pair.server, kPeer, files, access, [this](const std::string& line) { log_ += line + "\n"; }, limits);
            serveMs_ = GetTickCount64() - started;
        });
        SendText(browser_, request);
        response_ = ReadResponse(browser_);
        server.join();
    }

    ~Exchange() {
        closesocket(browser_);
        if (screen_) {
            closesocket(screen_->socket);
        }
    }

    Exchange(const Exchange&) = delete;
    Exchange& operator=(const Exchange&) = delete;

    SOCKET Browser() const {
        return browser_;
    }
    const std::optional<WebScreen>& Screen() const {
        return screen_;
    }
    const std::string& Response() const {
        return response_;
    }
    const std::string& Log() const {
        return log_;
    }
    int TimesAsked() const {
        return timesAsked_;
    }
    const AccessQuestion& Question() const {
        return question_;
    }
    ULONGLONG ServeMs() const {
        return serveMs_;
    }

private:
    SOCKET browser_ = INVALID_SOCKET;
    std::optional<WebScreen> screen_;
    std::string response_;
    std::string log_;
    int timesAsked_ = 0;
    AccessQuestion question_;
    ULONGLONG serveMs_ = 0;
};

static void ParsesANormalRequest() {
    const std::optional<HttpRequest> request = ParseHttpRequest(
        "GET /client.js?v=2&x=/ws HTTP/1.1\r\nHost: screen.example\r\nSec-WebSocket-Protocol: \t chat, aum-key-x \t\r\nX-Real-IP:203.0.113.7\r\nAccept-Encoding:\r\n\r\n");
    Check(request.has_value(), "a normal GET is parsed");
    if (!request) {
        return;
    }
    Check(request->method == "GET" && request->path == "/client.js", "its path is the target without the query: " + request->path);
    Check(request->headers.size() == 4 && request->headers.at("host") == "screen.example", "header names are stored in lower case");
    Check(request->headers.at("sec-websocket-protocol") == "chat, aum-key-x", "values lose the spaces and tabs around them");
    Check(request->headers.at("x-real-ip") == "203.0.113.7" && request->headers.at("accept-encoding").empty(), "with or without a space after the colon");

    const std::optional<HttpRequest> old = ParseHttpRequest("GET / HTTP/1.0\r\n\r\n");
    Check(old && old->path == "/" && old->headers.empty(), "HTTP/1.0, which nginx speaks to its upstream, is accepted");
    const std::optional<HttpRequest> joined = ParseHttpRequest("GET / HTTP/1.1\r\nSec-WebSocket-Protocol: a\r\nsec-websocket-protocol: b\r\n\r\n");
    Check(joined && joined->headers.at("sec-websocket-protocol") == "a, b", "a repeated list header is joined as the RFC says");
}

static void RefusesMalformedRequests() {
    const std::pair<const char*, std::string> cases[] = {
        {"a missing part of the request line", "GET /\r\n\r\n"},
        {"an extra part of the request line", "GET / HTTP/1.1 extra\r\n\r\n"},
        {"two spaces in the request line", "GET  / HTTP/1.1\r\n\r\n"},
        {"an empty method", " / HTTP/1.1\r\n\r\n"},
        {"another HTTP version", "GET / HTTP/2.0\r\n\r\n"},
        {"a target that does not start with /", "GET index.html HTTP/1.1\r\n\r\n"},
        {"an absolute target", "GET http://screen.example/ HTTP/1.1\r\n\r\n"},
        {"a control character in the target", "GET /a\x01 HTTP/1.1\r\n\r\n"},
        {"a byte above ASCII in the target", "GET /\xC3\xA9 HTTP/1.1\r\n\r\n"},
        {"a control character in a value", "GET / HTTP/1.1\r\nHost: a\x01" "b\r\n\r\n"},
        {"DEL in a value", "GET / HTTP/1.1\r\nHost: a\x7f\r\n\r\n"},
        {"a NUL in a value", "GET / HTTP/1.1\r\nHost: a\0b\r\n\r\n"s},
        {"a lone LF", "GET / HTTP/1.1\nHost: a\r\n\r\n"},
        {"a lone CR in a value", "GET / HTTP/1.1\r\nHost: a\rb\r\n\r\n"},
        {"a header line without a colon", "GET / HTTP/1.1\r\nHost\r\n\r\n"},
        {"an empty header name", "GET / HTTP/1.1\r\n: a\r\n\r\n"},
        {"a space before the colon", "GET / HTTP/1.1\r\nHost : a\r\n\r\n"},
        {"a folded header line", "GET / HTTP/1.1\r\nX-Note: a\r\n b\r\n\r\n"},
        {"a folded header line with a tab", "GET / HTTP/1.1\r\nX-Note: a\r\n\tb\r\n\r\n"},
        {"a repeated Sec-WebSocket-Key", "GET / HTTP/1.1\r\nSec-WebSocket-Key: a\r\nsec-websocket-key: b\r\n\r\n"},
        {"a repeated Sec-WebSocket-Version", "GET / HTTP/1.1\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Version: 13\r\n\r\n"},
        {"a repeated Upgrade", "GET / HTTP/1.1\r\nUpgrade: websocket\r\nUPGRADE: websocket\r\n\r\n"},
        {"a repeated Host", "GET / HTTP/1.1\r\nHost: a\r\nHost: a\r\n\r\n"},
        {"a repeated X-Real-IP", "GET / HTTP/1.1\r\nX-Real-IP: 192.0.2.7\r\nX-Real-IP: 192.0.2.8\r\n\r\n"},
        {"a repeated Origin", "GET / HTTP/1.1\r\nOrigin: https://screen.example\r\norigin: https://screen.example\r\n\r\n"},
        {"a head without its blank line", "GET / HTTP/1.1\r\nHost: a\r\n"},
        {"a blank line inside the head", "GET / HTTP/1.1\r\n\r\nHost: a\r\n\r\n"},
        {"an empty head", "\r\n\r\n"},
    };
    for (const auto& [what, head] : cases) {
        Check(!ParseHttpRequest(head).has_value(), std::string("refuses ") + what);
    }
}

static void WebFilesServeThePagesAndModulesOnly() {
    const WebFiles files(ClientFolder());
    Check(files.Count() == 2, "index.html and client.js, without the test module and the text file");
    const WebFiles::File* index = files.Find("/");
    Check(index != nullptr && index->body == kIndexBody && index->contentType == "text/html; charset=utf-8", "/ is index.html");
    Check(files.Find("/index.html") == index, "which is also served by its name");
    const WebFiles::File* client = files.Find("/client.js");
    Check(client != nullptr && client->body == kClientBody && client->contentType == "text/javascript; charset=utf-8", "a module is JavaScript");
    Check(files.Find("/client.test.js") == nullptr && files.Find("/notes.txt") == nullptr, "tests and other files are left out");
    Check(files.Find("/CLIENT.JS") == nullptr && files.Find("/client.js/") == nullptr && files.Find("client.js") == nullptr, "only the exact path matches");
}

static void WebFilesNeedTheirFolderAndIndex() {
    const std::filesystem::path folder = ScratchRoot() / "no-index";
    WriteFile(folder / "client.js", kClientBody);
    bool refused = false;
    try {
        WebFiles files(folder);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    Check(refused, "a folder without index.html throws");
    refused = false;
    try {
        WebFiles files(ScratchRoot() / "missing");
    } catch (const std::runtime_error&) {
        refused = true;
    }
    Check(refused, "so does a folder that is not there");
}

static void ServesAFileWithTheAgreedHeaders() {
    const WebFiles files(ClientFolder());
    const Exchange exchange(files, "GET /client.js?v=2 HTTP/1.1\r\nHost: screen.example\r\n\r\n");
    const std::string& response = exchange.Response();
    Check(response.starts_with("HTTP/1.1 200 OK\r\n"), "a file comes back with 200");
    Check(ResponseHeader(response, "Content-Type") == "text/javascript; charset=utf-8", "with its content type");
    Check(ResponseHeader(response, "Content-Length") == std::to_string(kClientBody.size()), "and its length");
    Check(ResponseHeader(response, "Cache-Control") == "no-store" && ResponseHeader(response, "X-Content-Type-Options") == "nosniff", "never cached or sniffed");
    Check(ResponseHeader(response, "Connection") == "close", "and the connection closes");
    Check(BodyOf(response) == kClientBody, "the body is the file");
    Check(!exchange.Screen().has_value(), "no screen comes of it");
    char extra;
    Check(recv(exchange.Browser(), &extra, 1, 0) == 0, "and the server has closed its end");

    const Exchange index(files, "GET / HTTP/1.0\r\n\r\n");
    Check(index.Response().starts_with("HTTP/1.1 200 OK\r\n") && BodyOf(index.Response()) == kIndexBody, "/ over HTTP/1.0 is the page");
}

static void AnswersWhatIsNotThereWith404() {
    const WebFiles files(ClientFolder());
    for (const char* path : {"/missing.js", "/../README.md", "/..%2Findex.html", "/client.js/", "/CLIENT.JS", "/client.test.js", "/notes.txt"}) {
        const Exchange exchange(files, std::string("GET ") + path + " HTTP/1.1\r\nHost: screen.example\r\n\r\n");
        Check(exchange.Response().starts_with("HTTP/1.1 404 Not Found\r\n") && ResponseHeader(exchange.Response(), "Connection") == "close",
              std::string("404 for ") + path);
    }
}

static void AnswersOtherMethodsWith405() {
    const WebFiles files(ClientFolder());
    const Exchange exchange(files, "POST /client.js HTTP/1.1\r\nHost: screen.example\r\nContent-Length: 0\r\n\r\n");
    Check(exchange.Response().starts_with("HTTP/1.1 405 Method Not Allowed\r\n") && ResponseHeader(exchange.Response(), "Allow") == "GET", "POST gets 405 with Allow: GET");
}

static void RefusesARequestWithABody() {
    const WebFiles files(ClientFolder());
    const Exchange exchange(files, "GET / HTTP/1.1\r\nHost: screen.example\r\nTransfer-Encoding: chunked\r\n\r\n");
    Check(exchange.Response().starts_with("HTTP/1.1 400 Bad Request\r\n"), "a GET that announces a body gets 400");
}

static void EndsAHeadOverTheLimit() {
    const WebFiles files(ClientFolder());
    const Exchange exchange(files, UpgradeRequest(kSameOrigin), {kShortTimeoutMs, kSmallHeadBytes});
    Check(!exchange.Screen().has_value() && !exchange.Response().starts_with("HTTP/1.1 101"), "a head over the limit ends without an upgrade");
}

static void EndsAHeadThatNeverFinishes() {
    const WebFiles files(ClientFolder());
    const Exchange exchange(files, "GET / HTTP/1.1\r\nHost: screen.example\r\n", {kShortTimeoutMs, WebLimits{}.maxHeadBytes});
    Check(!exchange.Screen().has_value() && exchange.Response().starts_with("HTTP/1.1 408 Request Timeout\r\n"), "a head that never finishes gets 408");
    Check(exchange.ServeMs() < kCutOffWithinMs, "once the time is up: " + std::to_string(exchange.ServeMs()) + " ms");
}

static void CutsOffAClientThatTrickles() {
    const WebFiles files(ClientFolder());
    const LoopbackPair pair = ConnectLoopback();
    std::atomic<bool> served = false;
    std::optional<WebScreen> screen;
    const ULONGLONG started = GetTickCount64();
    std::thread server([&] {
        screen = ServeWebConnection(pair.server, kPeer, files, LetIn, [](const std::string&) {}, {kShortTimeoutMs, WebLimits{}.maxHeadBytes});
        served = true;
    });
    const std::string head = "GET / HTTP/1.1\r\nX-Slow: " + std::string(1000, 'a');
    for (std::size_t index = 0; index < head.size() && !served; ++index) {
        SendText(pair.browser, head.substr(index, 1));
        Sleep(kTrickleIntervalMs);
    }
    server.join();
    const ULONGLONG elapsed = GetTickCount64() - started;
    Check(!screen.has_value() && elapsed < kCutOffWithinMs, "a byte every 50 ms does not hold the connection past its time: " + std::to_string(elapsed) + " ms");
    closesocket(pair.browser);
}

static void RefusesAPageFromElsewhereBeforeAskingWhoItIs() {
    const WebFiles files(ClientFolder());
    const Exchange missing(files, UpgradeRequest(""));
    Check(missing.Response().starts_with("HTTP/1.1 403 Forbidden\r\n") && BodyOf(missing.Response()) == "this page was not served by this PC", "a handshake without Origin gets 403");
    Check(missing.Log() == "refused a browser at 127.0.0.1: its page came from nowhere it said\n", "and is logged: " + missing.Log());
    Check(missing.TimesAsked() == 0 && !missing.Screen().has_value(), "before anyone is asked whether its browser may come in");

    const Exchange foreign(files, UpgradeRequest("Origin: https://elsewhere.example\r\n"));
    Check(foreign.Response().starts_with("HTTP/1.1 403 Forbidden\r\n") && foreign.TimesAsked() == 0, "a page from another site gets 403 just as early");
    Check(foreign.Log() == "refused a browser at 127.0.0.1: its page came from https://elsewhere.example\n", "and is logged with where it came from: " + foreign.Log());
    for (const char* origin : {"https://screen.example:8443", "https://screen.example.elsewhere.example", "https://", "screen.example", "null"}) {
        const Exchange other(files, UpgradeRequest(std::string("Origin: ") + origin + "\r\n"));
        Check(other.Response().starts_with("HTTP/1.1 403 Forbidden\r\n") && other.TimesAsked() == 0, std::string("so does one from ") + origin);
    }

    const Exchange spaced(files, UpgradeRequest("Origin: https://elsewhere.example forged\r\n"));
    Check(spaced.Log() == "refused a browser at 127.0.0.1: its page came from nowhere it said\n", "an Origin that is not one plain word is not repeated in the log: " + spaced.Log());
    const Exchange longOrigin(files, UpgradeRequest("Origin: https://" + std::string(200, 'a') + ".example\r\n"));
    Check(longOrigin.Log() == "refused a browser at 127.0.0.1: its page came from nowhere it said\n", "nor is a very long one");
}

static void TakesAPageFromThisPcHoweverItsNameIsWritten() {
    const WebFiles files(ClientFolder());
    const Exchange capitals(files, UpgradeRequest("Origin: HTTPS://Screen.EXAMPLE\r\n"));
    Check(capitals.Response().starts_with("HTTP/1.1 101 Switching Protocols\r\n") && capitals.TimesAsked() == 1, "an Origin that names the host in other letters is this PC's");
    const Exchange withPort(files, "GET /ws HTTP/1.1\r\nHost: localhost:27190\r\nOrigin: http://localhost:27190\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " +
                                       std::string(kClientKey) + "\r\nSec-WebSocket-Version: 13\r\n\r\n");
    Check(withPort.Response().starts_with("HTTP/1.1 101 Switching Protocols\r\n"), "and so is one with the host and port the request went to");
}

static void RefusesABrowserTheAccessCheckRefuses() {
    const WebFiles files(ClientFolder());
    const BrowserAccess refusal = {false, kBrowserDevice, "the hardware address of this browser's device is 00-00-5E-00-53-07"};
    const Exchange exchange(files, UpgradeRequest(std::string(kSameOrigin) + "X-Real-IP: 192.0.2.7\r\n"), {}, refusal);
    Check(exchange.Response().starts_with("HTTP/1.1 403 Forbidden\r\n") && BodyOf(exchange.Response()) == refusal.reason, "a refused browser gets 403 with the reason as the body");
    Check(exchange.Log() == "refused a browser at 192.0.2.7: " + refusal.reason + "\n", "and is logged with the device the access check named: " + exchange.Log());
    Check(!exchange.Screen().has_value(), "and no screen comes of it");
}

static void AsksAboutThePeerWhatTheProxySaysAndTheHost() {
    const WebFiles files(ClientFolder());
    const Exchange told(files, UpgradeRequest(std::string(kSameOrigin) + "X-Real-IP: 203.0.113.7\r\n"));
    Check(told.TimesAsked() == 1, "the access check is asked once");
    Check(told.Question().peerAddress == kPeer && told.Question().realIp == "203.0.113.7" && told.Question().host == "screen.example",
          "about the peer's address, the X-Real-IP header and the Host header");
    const Exchange untold(files, UpgradeRequest(kSameOrigin));
    Check(untold.TimesAsked() == 1 && !untold.Question().realIp.has_value(), "with no X-Real-IP when the request has none");
}

static void AnswersWhetherTheBrowserIsLetInWithoutLogging() {
    const WebFiles files(ClientFolder());
    const Exchange allowed(files, "GET /access HTTP/1.1\r\nHost: screen.example\r\nX-Real-IP: 203.0.113.7\r\n\r\n");
    Check(allowed.Response().starts_with("HTTP/1.1 200 OK\r\n") && BodyOf(allowed.Response()) == "ok", "a browser that is let in is told ok");
    Check(allowed.TimesAsked() == 1 && allowed.Question().peerAddress == kPeer && allowed.Question().realIp == "203.0.113.7" && allowed.Question().host == "screen.example",
          "once the access check was asked about the peer, X-Real-IP and the host");
    const BrowserAccess refusal = {false, kBrowserDevice, "this PC cannot see a hardware address for a device that is not on its own network"};
    const Exchange refused(files, "GET /access HTTP/1.1\r\nHost: screen.example\r\n\r\n", {}, refusal);
    Check(refused.Response().starts_with("HTTP/1.1 403 Forbidden\r\n") && BodyOf(refused.Response()) == refusal.reason, "one that is not is told why");
    Check(allowed.Log().empty() && refused.Log().empty(), "and neither is logged: the refused handshake before it was");
}

static void RefusesABrokenHandshake() {
    const WebFiles files(ClientFolder());
    const std::string origin(kSameOrigin);
    const Exchange noUpgrade(files, "GET /ws HTTP/1.1\r\nHost: screen.example\r\n" + origin + "\r\n");
    Check(noUpgrade.Response().starts_with("HTTP/1.1 400 Bad Request\r\n"), "a plain GET of /ws gets 400");
    const Exchange noConnection(files, "GET /ws HTTP/1.1\r\nUpgrade: websocket\r\nConnection: keep-alive\r\nSec-WebSocket-Key: " + std::string(kClientKey) +
                                           "\r\nSec-WebSocket-Version: 13\r\n" + origin + "\r\n");
    Check(noConnection.Response().starts_with("HTTP/1.1 400 Bad Request\r\n"), "so does one whose Connection header lacks upgrade");
    const Exchange oldVersion(files, "GET /ws HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + std::string(kClientKey) +
                                         "\r\nSec-WebSocket-Version: 8\r\n" + origin + "\r\n");
    Check(oldVersion.Response().starts_with("HTTP/1.1 426 Upgrade Required\r\n") && ResponseHeader(oldVersion.Response(), "Sec-WebSocket-Version") == "13",
          "another WebSocket version gets 426 naming 13");
    const Exchange badKey(files, "GET /ws HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: short==\r\nSec-WebSocket-Version: 13\r\n" +
                                     origin + "\r\n");
    Check(badKey.Response().starts_with("HTTP/1.1 400 Bad Request\r\n") && !badKey.Screen().has_value(), "a malformed Sec-WebSocket-Key gets 400");
}

static void SwitchesForABrowserLetInAndHandsOverAWorkingSocket() {
    const WebFiles files(ClientFolder());
    // A frame right behind the head, in the same packet: the server must leave it on the socket for whoever takes it.
    const std::string request = UpgradeRequest(std::string(kSameOrigin) + "Sec-WebSocket-Protocol: chat, superchat\r\n");
    const Exchange exchange(files, request + MaskedTextFrame("first"));
    const std::string& response = exchange.Response();
    Check(response.starts_with("HTTP/1.1 101 Switching Protocols\r\n"), "a browser let in switches protocols: " + response.substr(0, response.find("\r\n")));
    Check(ResponseHeader(response, "Upgrade") == "websocket" && ResponseHeader(response, "Connection") == "Upgrade", "to WebSocket");
    Check(ResponseHeader(response, "Sec-WebSocket-Accept") == kClientAccept, "with the accept value for the client's key");
    Check(response.find("Sec-WebSocket-Protocol") == std::string::npos, "and no subprotocol, whatever the client offered");
    Check(exchange.Log().empty(), "nothing is logged");
    if (!exchange.Screen()) {
        Check(false, "the socket is handed over");
        return;
    }
    Check(exchange.Screen()->remote == kBrowserDevice, "the screen is the device the access check named: " + exchange.Screen()->remote);

    SendText(exchange.Browser(), MaskedTextFrame("second"));
    const SOCKET screen = exchange.Screen()->socket;
    setsockopt(screen, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&kPatientMs), sizeof(kPatientMs));
    WebSocketReader reader([screen](void* target, std::size_t size) { return ReceiveExactly(screen, target, size); }, kRoomyMessageBytes);
    WebSocketMessage message;
    Check(reader.Next(message) && message.opcode == WebSocketOpcode::Text && std::string(message.payload.begin(), message.payload.end()) == "first",
          "the frame sent along with the head is still on the socket");
    Check(reader.Next(message) && std::string(message.payload.begin(), message.payload.end()) == "second", "and the one sent after the 101 follows");
}

int main() {
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        std::puts("WSAStartup failed");
        return 1;
    }
    ParsesANormalRequest();
    RefusesMalformedRequests();
    WebFilesServeThePagesAndModulesOnly();
    WebFilesNeedTheirFolderAndIndex();
    ServesAFileWithTheAgreedHeaders();
    AnswersWhatIsNotThereWith404();
    AnswersOtherMethodsWith405();
    RefusesARequestWithABody();
    EndsAHeadOverTheLimit();
    EndsAHeadThatNeverFinishes();
    CutsOffAClientThatTrickles();
    RefusesAPageFromElsewhereBeforeAskingWhoItIs();
    TakesAPageFromThisPcHoweverItsNameIsWritten();
    RefusesABrowserTheAccessCheckRefuses();
    AsksAboutThePeerWhatTheProxySaysAndTheHost();
    AnswersWhetherTheBrowserIsLetInWithoutLogging();
    RefusesABrokenHandshake();
    SwitchesForABrowserLetInAndHandsOverAWorkingSocket();
    std::filesystem::remove_all(ScratchRoot());
    std::printf(failures == 0 ? "web endpoint tests passed\n" : "%d web endpoint checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
