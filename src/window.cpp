#include "window.hpp"

#include <algorithm>
#include <stdexcept>

namespace tcli {

Window::Window(std::chrono::milliseconds length, std::uint64_t bytes_per_second)
    : length_(length), left_(length) {
    if (length.count() <= 0 || bytes_per_second == 0) {
        throw std::invalid_argument("server limits must be positive");
    }
    const auto milliseconds = static_cast<std::uint64_t>(length.count());
    if (bytes_per_second > UINT64_MAX / milliseconds) {
        throw std::invalid_argument("the minimum transfer rate is too high");
    }
    minimum_ = std::max<std::uint64_t>(bytes_per_second * milliseconds / 1'000, 1);
}

void Window::restart() {
    moved_ = 0;
    left_ = length_;
    end_ = Clock::time_point::max();
}

void Window::renew() {
    if (moved_ >= minimum_) {
        restart();
    }
}

void Window::resume(Clock::time_point now) {
    renew();
    if (end_ == Clock::time_point::max()) {
        end_ = now + left_;
    }
}

void Window::pause(Clock::time_point now) {
    renew();
    if (end_ != Clock::time_point::max()) {
        left_ = std::max(end_ - now, Clock::duration::zero());
        end_ = Clock::time_point::max();
    }
}

} // namespace tcli
