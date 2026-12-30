#pragma once

#include <chrono>
#include <cstdint>

namespace tcli {

// How long a client may take for one step of an exchange. It runs only while the client could
// go on, and enough file data earns a fresh one. It never looks at the clock itself.
class Window {
public:
    using Clock = std::chrono::steady_clock;

    // The minimum progress is what this rate moves in one window. Starts fresh and paused.
    // Throws std::invalid_argument unless both are positive and the progress can be counted.
    Window(std::chrono::milliseconds length, std::uint64_t bytes_per_second);

    // For the next step: the full time and no progress. Paused until resume.
    void restart();

    // File data that moved. Once it reaches the minimum, the next call of pause or resume
    // starts a fresh window. What exceeds the minimum is not credited to that one.
    void count(std::uint64_t bytes) { moved_ += bytes; }

    // Both change nothing when repeated.
    void resume(Clock::time_point now);
    void pause(Clock::time_point now); // Keeps the time left and the progress.

    // When the client is out of time. Clock::time_point::max() while paused.
    [[nodiscard]] Clock::time_point end() const { return end_; }

private:
    void renew();

    Clock::duration length_;
    std::uint64_t minimum_;
    std::uint64_t moved_ = 0;
    Clock::duration left_; // While paused.
    Clock::time_point end_ = Clock::time_point::max();
};

} // namespace tcli
