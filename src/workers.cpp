#include <tcli/workers.hpp>

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>

#include <sys/eventfd.h>

namespace tcli {

Workers::Event::Event() : fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (!fd) {
        throw std::system_error(errno, std::generic_category(), "eventfd");
    }
}

// The only expected failure is a saturated counter, which is already readable.
void Workers::Event::signal() const noexcept {
    static_cast<void>(::eventfd_write(fd.get(), 1));
}

void Workers::Event::clear() const noexcept {
    eventfd_t count = 0;
    static_cast<void>(::eventfd_read(fd.get(), &count));
}

Workers::Workers(std::size_t threads, std::size_t share) : share_(share), activities_(threads) {
    if (threads == 0 || share == 0) {
        throw std::invalid_argument("worker counts must be positive");
    }
    threads_.reserve(threads);
    for (auto& activity : activities_) {
        threads_.emplace_back(
            [this, &activity](const std::stop_token& stop) { run(stop, activity); });
    }
}

void Workers::submit(JobId id, std::string user, Work work) {
    std::list<Job> job;
    job.emplace_back(id, std::move(user), std::move(work)).outcome.emplace_back(id);
    {
        const std::lock_guard lock(mutex_);
        waiting_.splice(waiting_.end(), job);
    }
    work_ready_.notify_one();
}

std::optional<Work> Workers::cancel(JobId id) {
    const std::lock_guard lock(mutex_);
    const auto place = std::ranges::find(waiting_, id, &Job::id);
    if (place == waiting_.end()) {
        return std::nullopt;
    }
    std::optional<Work> work(std::move(place->work));
    waiting_.erase(place);
    return work;
}

std::list<Completion> Workers::take_completions() {
    // Clear before looking: a result published after the swap then signals again.
    event_.clear();
    const std::lock_guard lock(mutex_);
    return std::exchange(completed_, {});
}

std::size_t Workers::count_overdue(std::chrono::steady_clock::duration age) {
    const auto now = std::chrono::steady_clock::now();
    std::size_t count = 0;
    const std::lock_guard lock(mutex_);
    for (auto& activity : activities_) {
        if (activity.since && !activity.counted && now - *activity.since >= age) {
            activity.counted = true;
            ++count;
        }
    }
    return count;
}

std::list<Workers::Job>::iterator Workers::next_allowed() {
    return std::ranges::find_if(waiting_, [&](const Job& job) {
        const auto running = std::ranges::count_if(activities_, [&](const Activity& activity) {
            return activity.since && activity.user == job.user;
        });
        return static_cast<std::size_t>(running) < share_;
    });
}

// The next job, or nothing once the thread should end. Jobs still held back by the share then
// belong to users with a running job, and its thread goes on with them.
std::list<Workers::Job> Workers::next(const std::stop_token& stop, Activity& activity) {
    std::list<Job> taken;
    std::unique_lock lock(mutex_);
    auto place = waiting_.end();
    if (work_ready_.wait(lock, stop, [&] { return (place = next_allowed()) != waiting_.end(); })) {
        taken.splice(taken.end(), waiting_, place);
        activity = {std::chrono::steady_clock::now(), false, std::move(place->user)};
    }
    return taken;
}

void Workers::run(const std::stop_token& stop, Activity& activity) {
    for (auto taken = next(stop, activity); !taken.empty(); taken = next(stop, activity)) {
        auto& job = taken.front();
        auto outcome = std::move(job.outcome);
        try {
            outcome.front().result = job.work.held_->run();
        } catch (...) {
            outcome.front().error = std::current_exception();
        }
        // Free what the job owned first: once published, the loop may reuse those resources.
        taken.clear();
        {
            // This thread then takes the job that the freed share allows, so no other has to
            // be woken for it.
            const std::lock_guard lock(mutex_);
            completed_.splice(completed_.end(), outcome);
            activity.since.reset();
        }
        event_.signal();
    }
}

} // namespace tcli
