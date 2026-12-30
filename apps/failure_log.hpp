#pragma once

#include <cstddef>
#include <memory>
#include <string_view>

// Writes failures to a descriptor, one line each. Peers can cause failures, and whoever reads
// the lines can stop reading, so a thread of its own does the writing and the number of lines
// is limited. A later line says how many were left out. Safe to use from several threads.
class FailureLog {
public:
    static constexpr std::size_t lines_per_minute = 60;

    explicit FailureLog(int fd);
    FailureLog(const FailureLog&) = delete;
    FailureLog& operator=(const FailureLog&) = delete;
    // Gives the last lines a second to get out.
    ~FailureLog();

    // Never waits for the descriptor.
    void write(std::string_view line);

private:
    struct State;
    // Shared with the thread, which outlives this object if its last write never returns.
    std::shared_ptr<State> state_;
};
