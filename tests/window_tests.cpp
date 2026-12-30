#include "check.hpp"

#include "../src/window.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>

// Every time here is made up, so nothing waits and nothing depends on the machine.

namespace {

using namespace tcli;
using namespace std::literals;

constexpr auto start = Window::Clock::time_point{} + 1h;
constexpr auto never = Window::Clock::time_point::max();

// 60 seconds that need 6'000 bytes.
Window fresh() {
    return {60s, 100};
}

void too_little_progress_earns_nothing() {
    auto window = fresh();
    CHECK(window.end() == never); // Nothing runs yet.
    window.resume(start);
    CHECK(window.end() == start + 60s);
    for (int second = 1; second < 60; ++second) {
        window.count(1);
        window.resume(start + second * 1s);
        CHECK(window.end() == start + 60s);
    }
    window.count(5'940); // One byte short.
    window.resume(start + 59s);
    CHECK(window.end() == start + 60s);
    window.count(1);
    window.resume(start + 59s);
    CHECK(window.end() == start + 119s);
}

void a_fast_start_earns_no_credit() {
    auto window = fresh();
    window.resume(start);
    window.count(1'000'000);
    window.resume(start + 1s);
    CHECK(window.end() == start + 61s); // One window, not 166.
    window.count(5'999);
    window.resume(start + 2s);
    CHECK(window.end() == start + 61s);
}

void a_steady_rate_never_ends() {
    auto window = fresh();
    window.resume(start);
    for (int second = 1; second < 100'000; ++second) {
        CHECK(start + second * 1s < window.end());
        window.count(102); // Enough just before each window ends.
        window.resume(start + second * 1s);
    }
}

void a_pause_keeps_time_and_progress() {
    auto window = fresh();
    window.resume(start);
    window.count(4'000);
    window.pause(start + 40s);
    CHECK(window.end() == never);
    window.pause(start + 50s); // Changes nothing.
    window.resume(start + 1h);
    CHECK(window.end() == start + 1h + 20s);
    window.count(1'999);
    window.pause(start + 1h + 5s);
    window.resume(start + 2h);
    CHECK(window.end() == start + 2h + 15s);
    window.count(1);
    window.resume(start + 2h + 1s);
    CHECK(window.end() == start + 2h + 61s);
}

void a_pause_after_enough_progress_keeps_a_whole_window() {
    auto window = fresh();
    window.resume(start);
    window.count(6'000);
    window.pause(start + 59s);
    window.resume(start + 1h);
    CHECK(window.end() == start + 1h + 60s);
}

void an_overdue_window_has_nothing_left() {
    auto window = fresh();
    window.resume(start);
    window.pause(start + 70s);
    window.resume(start + 80s);
    CHECK(window.end() == start + 80s);
}

void a_restart_forgets_everything() {
    auto window = fresh();
    window.resume(start);
    window.count(5'999);
    window.restart();
    CHECK(window.end() == never);
    window.resume(start + 50s);
    window.count(5'999);
    window.resume(start + 51s);
    CHECK(window.end() == start + 110s);
}

void limits_are_checked() {
    const auto refused = [](std::chrono::milliseconds length, std::uint64_t rate) {
        try {
            const Window window(length, rate);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    CHECK(refused(0ms, 1) && refused(-1ms, 1) && refused(1ms, 0));
    CHECK(refused(60s, UINT64_MAX / 60'000 + 1) && !refused(60s, UINT64_MAX / 60'000));
    Window window(1ms, 1); // Rounds down to nothing, but one byte is always needed.
    window.resume(start);
    window.resume(start + 1us);
    CHECK(window.end() == start + 1ms);
}

} // namespace

int main() {
    too_little_progress_earns_nothing();
    a_fast_start_earns_no_credit();
    a_steady_rate_never_ends();
    a_pause_keeps_time_and_progress();
    a_pause_after_enough_progress_keeps_a_whole_window();
    an_overdue_window_has_nothing_left();
    a_restart_forgets_everything();
    limits_are_checked();
    std::cout << "Window passed\n";
}
