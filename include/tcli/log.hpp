#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace tcli {

// Receives one line for each failure of the server's own making and for each transfer that was
// ended for being too slow, without a newline. Called from several threads. A line never holds a
// token, file contents or text from a client.
using Log = std::function<void(std::string_view line)>;

// A failure to report a failure must not cause another one.
inline void report(const Log& log, std::string_view action, std::string_view reason) noexcept {
    try {
        if (log) {
            log(std::string(action) + ": " + std::string(reason));
        }
    } catch (...) {}
}

} // namespace tcli
