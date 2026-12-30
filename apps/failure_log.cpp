#include "failure_log.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <poll.h>
#include <unistd.h>

namespace {

using Clock = std::chrono::steady_clock;

std::string stamped(std::string_view line) {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    std::array<char, 32> time{};
    ::gmtime_r(&now, &utc);
    std::strftime(time.data(), time.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(time.data()) + " tcli-server: " + std::string(line);
}

void write_all(int fd, std::string_view text) {
    while (!text.empty()) {
        const auto count = ::write(fd, text.data(), text.size());
        if (count > 0) {
            text.remove_prefix(static_cast<std::size_t>(count));
        } else if (count < 0 && errno == EAGAIN) { // Another process can choose this mode.
            pollfd output{fd, POLLOUT, 0};
            poll(&output, 1, -1);
        } else if (count == 0 || errno != EINTR) {
            return; // Nobody is left to tell.
        }
    }
}

} // namespace

struct FailureLog::State {
    explicit State(int output) : fd(output) {}

    void write_lines();

    const int fd;
    std::mutex mutex; // Guards the rest. Never held while writing.
    std::condition_variable changed;
    std::deque<std::string> waiting; // At most lines_per_minute.
    Clock::time_point minute_start{};
    std::size_t accepted = 0; // In this minute.
    std::size_t left_out = 0;
    bool closing = false;
    bool finished = false;
};

void FailureLog::State::write_lines() {
    std::unique_lock lock(mutex);
    while (true) {
        changed.wait(lock, [this] { return closing || !waiting.empty(); });
        if (waiting.empty()) {
            break;
        }
        const auto line = std::move(waiting.front());
        waiting.pop_front();
        lock.unlock();
        write_all(fd, line);
        lock.lock();
    }
    finished = true;
    changed.notify_all();
}

FailureLog::FailureLog(int fd) : state_(std::make_shared<State>(fd)) {
    std::thread([state = state_] { state->write_lines(); }).detach();
}

FailureLog::~FailureLog() {
    std::unique_lock lock(state_->mutex);
    if (state_->left_out > 0) {
        state_->waiting.push_back(
            stamped(std::to_string(state_->left_out) + " earlier failures were not logged") + "\n");
    }
    state_->closing = true;
    state_->changed.notify_all();
    state_->changed.wait_for(lock, std::chrono::seconds(1), [this] { return state_->finished; });
}

void FailureLog::write(std::string_view line) {
    const std::lock_guard lock(state_->mutex);
    const auto now = Clock::now();
    if (now - state_->minute_start >= std::chrono::minutes(1)) {
        state_->minute_start = now;
        state_->accepted = 0;
    }
    if (state_->accepted == lines_per_minute || state_->waiting.size() == lines_per_minute) {
        ++state_->left_out;
        return;
    }
    auto text = stamped(line);
    if (state_->left_out > 0) {
        text += " (" + std::to_string(state_->left_out) + " earlier failures were not logged)";
    }
    state_->waiting.push_back(std::move(text) + "\n");
    state_->left_out = 0;
    ++state_->accepted;
    state_->changed.notify_all();
}
