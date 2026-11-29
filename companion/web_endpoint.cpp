#include "web_endpoint.h"

#include "clock.h"
#include "websocket.h"
#include "win_error.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <vector>

namespace aum {

static constexpr std::string_view kLineEnd = "\r\n";
static constexpr std::string_view kHeadEnd = "\r\n\r\n";
static constexpr std::string_view kHttp10 = "HTTP/1.0";
static constexpr std::string_view kHttp11 = "HTTP/1.1";
static constexpr std::string_view kTokenSymbols = "!#$%&'*+-.^_`|~";
static constexpr std::string_view kSpaceAndTab = " \t";
static constexpr unsigned char kDelete = 0x7F;
// Two copies of one of these are how a proxy and a server come to disagree about a request, so neither copy is taken.
static constexpr std::array<std::string_view, 6> kSingleHeaders = {"host", "upgrade", "sec-websocket-key", "sec-websocket-version", "x-real-ip", "origin"};

static constexpr std::string_view kIndexPath = "/";
static constexpr std::string_view kIndexFile = "index.html";
static constexpr std::string_view kTestModuleSuffix = ".test.js";
static constexpr std::string_view kHtmlContentType = "text/html; charset=utf-8";
static constexpr std::string_view kJavaScriptContentType = "text/javascript; charset=utf-8";
static constexpr std::string_view kTextContentType = "text/plain; charset=utf-8";

static constexpr std::string_view kWebSocketPath = "/ws";
static constexpr std::string_view kWebSocketVersion = "13";
// Where a page whose WebSocket was refused asks why, since its browser tells it nothing.
static constexpr std::string_view kAccessPath = "/access";
static constexpr std::string_view kAllowedBody = "ok";
static constexpr std::string_view kForeignPageBody = "this page was not served by this PC";
static constexpr std::string_view kSchemeEnd = "://";
static constexpr std::string_view kNoOriginSaid = "nowhere it said";
static constexpr std::size_t kMaxLoggedOriginLength = 128;

static constexpr std::int64_t kNsPerMs = 1'000'000;
static constexpr std::int64_t kNsPerUs = 1'000;
static constexpr std::int64_t kNsPerSecond = 1'000'000'000;

// Closes the connection unless it was handed over, so that every early return answers and closes.
class ConnectionSocket {
public:
    explicit ConnectionSocket(SOCKET socket) : socket_(socket) {}
    ~ConnectionSocket() {
        if (socket_ != INVALID_SOCKET) {
            shutdown(socket_, SD_SEND);
            closesocket(socket_);
        }
    }

    ConnectionSocket(const ConnectionSocket&) = delete;
    ConnectionSocket& operator=(const ConnectionSocket&) = delete;

    SOCKET Get() const {
        return socket_;
    }

    SOCKET Release() {
        const SOCKET socket = socket_;
        socket_ = INVALID_SOCKET;
        return socket;
    }

private:
    SOCKET socket_;
};

enum class HeadResult { Complete, TooLarge, TimedOut, Ended };

static char LowerAscii(char character) {
    return character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
}

static bool EqualsIgnoringCase(std::string_view left, std::string_view right) {
    return std::ranges::equal(left, right, [](char a, char b) { return LowerAscii(a) == LowerAscii(b); });
}

static bool IsTokenCharacter(char character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9') ||
           (character != '\0' && kTokenSymbols.find(character) != std::string_view::npos);
}

static bool IsToken(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, IsTokenCharacter);
}

static bool IsVisibleAscii(char character) {
    const auto byte = static_cast<unsigned char>(character);
    return byte > ' ' && byte < kDelete;
}

static bool IsValueCharacter(char character) {
    const auto byte = static_cast<unsigned char>(character);
    return character == '\t' || (byte >= ' ' && byte != kDelete);
}

static std::string_view TrimSpaceAndTab(std::string_view text) {
    const std::size_t first = text.find_first_not_of(kSpaceAndTab);
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(kSpaceAndTab) - first + 1);
}

static std::vector<std::string_view> ListEntries(std::string_view list) {
    std::vector<std::string_view> entries;
    std::size_t start = 0;
    for (;;) {
        const std::size_t comma = list.find(',', start);
        entries.push_back(TrimSpaceAndTab(list.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start)));
        if (comma == std::string_view::npos) {
            return entries;
        }
        start = comma + 1;
    }
}

static bool ParseRequestLine(std::string_view line, HttpRequest& request) {
    const std::size_t methodEnd = line.find(' ');
    if (methodEnd == std::string_view::npos) {
        return false;
    }
    const std::size_t targetEnd = line.find(' ', methodEnd + 1);
    if (targetEnd == std::string_view::npos || line.find(' ', targetEnd + 1) != std::string_view::npos) {
        return false;
    }
    const std::string_view method = line.substr(0, methodEnd);
    const std::string_view target = line.substr(methodEnd + 1, targetEnd - methodEnd - 1);
    const std::string_view version = line.substr(targetEnd + 1);
    if (!IsToken(method) || target.empty() || target.front() != '/' || !std::ranges::all_of(target, IsVisibleAscii) || (version != kHttp10 && version != kHttp11)) {
        return false;
    }
    request.method = method;
    request.path = target.substr(0, target.find('?'));
    return true;
}

static bool ParseHeaderLine(std::string_view line, HttpRequest& request) {
    // A name must be a token, which also refuses a line folded onto the previous one, since it starts with a space or tab.
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || !IsToken(line.substr(0, colon))) {
        return false;
    }
    const std::string_view value = TrimSpaceAndTab(line.substr(colon + 1));
    if (!std::ranges::all_of(value, IsValueCharacter)) {
        return false;
    }
    std::string name(line.substr(0, colon));
    std::ranges::transform(name, name.begin(), LowerAscii);
    const auto [entry, added] = request.headers.try_emplace(name, value);
    if (!added) {
        if (std::ranges::find(kSingleHeaders, name) != kSingleHeaders.end()) {
            return false;
        }
        // RFC 9110 section 5.3: repeating a list header means the same as one header with the values joined by commas.
        entry->second += ", ";
        entry->second += value;
    }
    return true;
}

std::optional<HttpRequest> ParseHttpRequest(std::string_view head) {
    if (!head.ends_with(kHeadEnd)) {
        return std::nullopt;
    }
    // Without the blank line, every line, the last one included, ends with CRLF; a lone CR or LF fails the character checks.
    const std::string_view lines = head.substr(0, head.size() - kLineEnd.size());
    HttpRequest request;
    for (std::size_t start = 0; start < lines.size();) {
        const std::size_t end = lines.find(kLineEnd, start);
        const std::string_view line = lines.substr(start, end - start);
        if (start == 0 ? !ParseRequestLine(line, request) : !ParseHeaderLine(line, request)) {
            return std::nullopt;
        }
        start = end + kLineEnd.size();
    }
    return request;
}

static std::string ReadWholeFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("cannot read " + Narrow(path.wstring()));
    }
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

WebFiles::WebFiles(const std::filesystem::path& folder) {
    if (!std::filesystem::is_directory(folder)) {
        throw std::runtime_error(Narrow(folder.wstring()) + " is not a folder, so there is no browser client to serve");
    }
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder)) {
        const std::filesystem::path extension = entry.path().extension();
        const std::string name = Narrow(entry.path().filename().wstring());
        if (!entry.is_regular_file() || name.ends_with(kTestModuleSuffix) || (extension != L".html" && extension != L".js")) {
            continue;
        }
        files_.emplace("/" + name, File{std::string(extension == L".html" ? kHtmlContentType : kJavaScriptContentType), ReadWholeFile(entry.path())});
    }
    if (Find(kIndexPath) == nullptr) {
        throw std::runtime_error(Narrow(folder.wstring()) + " has no " + std::string(kIndexFile));
    }
}

const WebFiles::File* WebFiles::Find(std::string_view path) const {
    const auto found = path == kIndexPath ? files_.find("/" + std::string(kIndexFile)) : files_.find(path);
    return found == files_.end() ? nullptr : &found->second;
}

std::size_t WebFiles::Count() const {
    return files_.size();
}

static const std::string* FindHeader(const HttpRequest& request, const std::string& name) {
    const auto found = request.headers.find(name);
    return found == request.headers.end() ? nullptr : &found->second;
}

static bool ListHasToken(const std::string* list, std::string_view token) {
    return list != nullptr && std::ranges::any_of(ListEntries(*list), [token](std::string_view entry) { return EqualsIgnoringCase(entry, token); });
}

// Without this, a page from any other site, open in a browser that is let in, could take the screen: Origin, without its
// scheme, must name the host and port the request went to.
static bool CameFromThisPc(const HttpRequest& request) {
    const std::string* origin = FindHeader(request, "origin");
    const std::string* host = FindHeader(request, "host");
    if (origin == nullptr || host == nullptr || host->empty()) {
        return false;
    }
    const std::size_t schemeEnd = origin->find(kSchemeEnd);
    return schemeEnd != std::string::npos && EqualsIgnoringCase(std::string_view(*origin).substr(schemeEnd + kSchemeEnd.size()), *host);
}

// Where the page says it came from; anything that would not read as one plain word in a log is not repeated there.
static std::string_view LoggedOrigin(const HttpRequest& request) {
    const std::string* origin = FindHeader(request, "origin");
    if (origin == nullptr || origin->empty() || origin->size() > kMaxLoggedOriginLength || !std::ranges::all_of(*origin, IsVisibleAscii)) {
        return kNoOriginSaid;
    }
    return *origin;
}

static BrowserAccess AskAccess(const HttpRequest& request, const std::string& peerAddress, const BrowserAccessCheck& access) {
    const std::string* host = FindHeader(request, "host");
    return access(peerAddress, FindHeader(request, "x-real-ip"), host == nullptr ? std::string_view() : std::string_view(*host));
}

// Nobody would read a body, and after an upgrade it would be taken for WebSocket frames.
static bool HasBody(const HttpRequest& request) {
    const std::string* length = FindHeader(request, "content-length");
    return FindHeader(request, "transfer-encoding") != nullptr || (length != nullptr && *length != "0");
}

// Bounds how long a client that stops reading can hold this thread on an answer.
static void SetSendTimeout(SOCKET socket, int timeoutMs) {
    const DWORD value = static_cast<DWORD>(timeoutMs);
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
}

static bool SendAll(SOCKET socket, std::string_view data) {
    while (!data.empty()) {
        const int sent = send(socket, data.data(), static_cast<int>(std::min<std::size_t>(data.size(), std::numeric_limits<int>::max())), 0);
        if (sent <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(sent));
    }
    return true;
}

static void Answer(SOCKET socket, std::string_view status, std::string_view contentType, std::string_view body, std::string_view extraHeaders = {}) {
    std::string response = "HTTP/1.1 ";
    response.append(status).append(kLineEnd);
    response.append("Content-Type: ").append(contentType).append(kLineEnd);
    response.append("Content-Length: ").append(std::to_string(body.size())).append(kLineEnd);
    response.append("Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n");
    response.append(extraHeaders).append(kLineEnd).append(body);
    SendAll(socket, response);
}

static void Refuse(SOCKET socket, std::string_view status, std::string_view body, std::string_view extraHeaders = {}) {
    Answer(socket, status, kTextContentType, body, extraHeaders);
}

// Takes bytes a peek has already shown, so they are there and recv does not wait.
static bool Consume(SOCKET socket, char* target, std::size_t size) {
    while (size > 0) {
        const int received = recv(socket, target, static_cast<int>(size), 0);
        if (received <= 0) {
            return false;
        }
        target += received;
        size -= static_cast<std::size_t>(received);
    }
    return true;
}

// Peeks before it takes, so not one byte after the blank line leaves the socket: after an upgrade those are the WebSocket frames
// of whoever takes the socket over.
static HeadResult ReadHead(SOCKET socket, const WebLimits& limits, std::string& head) {
    const std::int64_t deadlineNs = NowNs() + std::int64_t{limits.headTimeoutMs} * kNsPerMs;
    std::string chunk(limits.maxHeadBytes, '\0');
    while (head.size() < limits.maxHeadBytes) {
        const std::int64_t remainingNs = deadlineNs - NowNs();
        if (remainingNs <= 0) {
            return HeadResult::TimedOut;
        }
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket, &readable);
        const timeval timeout{static_cast<long>(remainingNs / kNsPerSecond), static_cast<long>(remainingNs % kNsPerSecond / kNsPerUs)};
        const int ready = select(0, &readable, nullptr, nullptr, &timeout);
        if (ready == 0) {
            return HeadResult::TimedOut;
        }
        if (ready < 0) {
            return HeadResult::Ended;
        }
        const int peeked = recv(socket, chunk.data(), static_cast<int>(limits.maxHeadBytes - head.size()), MSG_PEEK);
        if (peeked <= 0) {
            return HeadResult::Ended;
        }
        const std::size_t before = head.size();
        const std::size_t searchFrom = before < kHeadEnd.size() ? 0 : before - (kHeadEnd.size() - 1);
        head.append(chunk.data(), static_cast<std::size_t>(peeked));
        const std::size_t end = head.find(kHeadEnd, searchFrom);
        const std::size_t taken = end == std::string::npos ? static_cast<std::size_t>(peeked) : end + kHeadEnd.size() - before;
        head.resize(before + taken);
        if (!Consume(socket, chunk.data(), taken)) {
            return HeadResult::Ended;
        }
        if (end != std::string::npos) {
            return HeadResult::Complete;
        }
    }
    return HeadResult::TooLarge;
}

static std::optional<WebScreen> SwitchToWebSocket(ConnectionSocket& connection, const HttpRequest& request, const std::string& peerAddress,
                                                  const BrowserAccessCheck& access, const std::function<void(const std::string&)>& log) {
    const SOCKET socket = connection.Get();
    const std::string* upgrade = FindHeader(request, "upgrade");
    const std::string* version = FindHeader(request, "sec-websocket-version");
    if (upgrade == nullptr || !EqualsIgnoringCase(*upgrade, "websocket") || !ListHasToken(FindHeader(request, "connection"), "upgrade") || version == nullptr) {
        Refuse(socket, "400 Bad Request", "not a WebSocket handshake");
        return std::nullopt;
    }
    if (*version != kWebSocketVersion) {
        Refuse(socket, "426 Upgrade Required", "only WebSocket version 13 is spoken here", "Sec-WebSocket-Version: 13\r\n");
        return std::nullopt;
    }
    const std::string* clientKey = FindHeader(request, "sec-websocket-key");
    if (clientKey == nullptr || !IsWebSocketKey(*clientKey)) {
        Refuse(socket, "400 Bad Request", "not a WebSocket handshake");
        return std::nullopt;
    }

    if (!CameFromThisPc(request)) {
        log("refused a browser at " + peerAddress + ": its page came from " + std::string(LoggedOrigin(request)));
        Refuse(socket, "403 Forbidden", kForeignPageBody);
        return std::nullopt;
    }
    const BrowserAccess decision = AskAccess(request, peerAddress, access);
    if (!decision.allowed) {
        log("refused a browser at " + decision.remote + ": " + decision.reason);
        Refuse(socket, "403 Forbidden", decision.reason);
        return std::nullopt;
    }

    std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n";
    response.append("Sec-WebSocket-Accept: ").append(WebSocketAcceptKey(*clientKey)).append(kLineEnd).append(kLineEnd);
    if (!SendAll(socket, response)) {
        return std::nullopt;
    }
    // The stream's own writes block for as long as the link needs.
    SetSendTimeout(socket, 0);
    return WebScreen{connection.Release(), decision.remote};
}

std::optional<WebScreen> ServeWebConnection(SOCKET socket, const std::string& peerAddress, const WebFiles& files, const BrowserAccessCheck& access,
                                            const std::function<void(const std::string&)>& log, const WebLimits& limits) {
    ConnectionSocket connection(socket);
    SetSendTimeout(socket, limits.headTimeoutMs);
    std::string head;
    const HeadResult result = ReadHead(socket, limits, head);
    if (result == HeadResult::Ended) {
        return std::nullopt;
    }
    if (result == HeadResult::TooLarge) {
        Refuse(socket, "431 Request Header Fields Too Large", "the request head is too long");
        return std::nullopt;
    }
    if (result == HeadResult::TimedOut) {
        Refuse(socket, "408 Request Timeout", "the request head took too long");
        return std::nullopt;
    }

    const std::optional<HttpRequest> request = ParseHttpRequest(head);
    if (!request) {
        Refuse(socket, "400 Bad Request", "malformed request");
        return std::nullopt;
    }
    if (request->method != "GET") {
        Refuse(socket, "405 Method Not Allowed", "only GET is served", "Allow: GET\r\n");
        return std::nullopt;
    }
    if (HasBody(*request)) {
        Refuse(socket, "400 Bad Request", "a GET has no body");
        return std::nullopt;
    }
    if (request->path == kWebSocketPath) {
        return SwitchToWebSocket(connection, *request, peerAddress, access, log);
    }
    if (request->path == kAccessPath) {
        const BrowserAccess decision = AskAccess(*request, peerAddress, access);
        if (decision.allowed) {
            Answer(socket, "200 OK", kTextContentType, kAllowedBody);
        } else {
            Refuse(socket, "403 Forbidden", decision.reason);
        }
        return std::nullopt;
    }
    const WebFiles::File* file = files.Find(request->path);
    if (file == nullptr) {
        Refuse(socket, "404 Not Found", "not found");
        return std::nullopt;
    }
    Answer(socket, "200 OK", file->contentType, file->body);
    return std::nullopt;
}

}  // namespace aum
