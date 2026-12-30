#pragma once

#include <optional>
#include <string>
#include <string_view>

// The number, or nothing unless it is from 0 to 65535. getaddrinfo would accept 65537 and use
// port 1.
inline std::optional<int> parse_port(std::string_view text) {
    if (text.empty() || text.size() > 5 || text.find_first_not_of("0123456789") != text.npos) {
        return std::nullopt;
    }
    const int port = std::stoi(std::string(text));
    return port <= 65'535 ? std::optional(port) : std::nullopt;
}
