#pragma once

#include <map>
#include <string>
#include <string_view>

namespace aum {

// The key=value lines that Hello, Start, Welcome and Goodbye carry. A line without '=' is skipped.
inline std::map<std::string, std::string> ParseKeyValues(std::string_view text) {
    std::map<std::string, std::string> values;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        const std::size_t separator = line.find('=');
        if (separator != std::string_view::npos) {
            values[std::string(line.substr(0, separator))] = std::string(line.substr(separator + 1));
        }
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    }
    return values;
}

// One such line. A value cannot span lines, so a line break in it becomes a space.
inline std::string KeyValueLine(std::string_view key, std::string_view value) {
    std::string line(key);
    line += '=';
    for (const char character : value) {
        line += character == '\n' || character == '\r' ? ' ' : character;
    }
    line += '\n';
    return line;
}

inline std::string ValueOr(const std::map<std::string, std::string>& values, const char* key, std::string fallback = {}) {
    const auto found = values.find(key);
    return found == values.end() ? fallback : found->second;
}

}  // namespace aum
