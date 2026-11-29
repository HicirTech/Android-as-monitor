#pragma once

#include "browser_access.h"

#include <winsock2.h>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace aum {

struct HttpRequest {
    std::string method;
    std::string path;                               // without the query string
    std::map<std::string, std::string> headers;     // names in lower case, values trimmed
};

// The request head, from the request line through the blank line. Empty for anything malformed.
std::optional<HttpRequest> ParseHttpRequest(std::string_view head);

// The browser client's pages and modules, read once from a folder: every .html and .js file in it except *.test.js. "/" is index.html.
class WebFiles {
public:
    struct File {
        std::string contentType;
        std::string body;
    };

    explicit WebFiles(const std::filesystem::path& folder);   // throws when the folder or its index.html is missing

    const File* Find(std::string_view path) const;
    std::size_t Count() const;

private:
    std::map<std::string, File, std::less<>> files_;
};

struct WebScreen {
    SOCKET socket;        // switched to WebSocket; the caller owns it from here on
    std::string remote;   // who it is, for logs only
};

struct WebLimits {
    int headTimeoutMs = 5000;       // from accept to the end of the request head
    std::size_t maxHeadBytes = 8192;
};

// Whether the browser behind a request may show this PC's screen, from the address that connected, the X-Real-IP header (null
// when there is none) and the Host header.
using BrowserAccessCheck = std::function<BrowserAccess(const std::string& peerAddress, const std::string* realIp, std::string_view host)>;

// Serves one connection: a file, whether this browser is let in, a refusal, or the switch to WebSocket. Returns the socket only
// when this PC served the page, `access` let its browser in and the switch was made; in every other case it has answered and
// closed the socket itself.
std::optional<WebScreen> ServeWebConnection(SOCKET socket, const std::string& peerAddress, const WebFiles& files, const BrowserAccessCheck& access,
                                            const std::function<void(const std::string&)>& log, const WebLimits& limits = {});

}  // namespace aum
