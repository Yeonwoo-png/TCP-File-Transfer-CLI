#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace tcli {

// Receives one line, without a newline, for each thing an administrator should know: a failure
// of the server's own making, a transfer that was ended for being too slow, transfers that a
// revocation stopped, files that recovery moved. Called from several threads. A line never
// holds a token, file contents or text from a client.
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
