#include <tcli/workers.hpp>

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

// The count combines signals of both kinds, so it says nothing about how many results wait.
void Workers::Event::clear() const noexcept {
    eventfd_t count = 0;
    static_cast<void>(::eventfd_read(fd.get(), &count));
}

Workers::Workers(std::size_t threads, std::size_t queue_capacity, std::size_t completion_capacity)
    : queue_capacity_(queue_capacity), completion_capacity_(completion_capacity),
      activities_(threads) {
    if (threads == 0 || queue_capacity == 0 || completion_capacity == 0) {
        throw std::invalid_argument("worker counts must be positive");
    }
    completed_.reserve(completion_capacity); // Publishing a result must not allocate.
    threads_.reserve(threads);
    for (auto& activity : activities_) {
        threads_.emplace_back(
            [this, &activity](const std::stop_token& stop) { run(stop, activity); });
    }
}

bool Workers::try_submit(JobId id, Work& work) {
    if (!work) {
        throw std::invalid_argument("work was already submitted");
    }
    if (reserved_ == completion_capacity_) {
        return false;
    }
    ++reserved_;
    Completion::Slot slot(&reserved_); // Returns the reservation if the job is not enqueued.
    {
        const std::lock_guard lock(mutex_);
        if (queue_.size() == queue_capacity_) {
            return false;
        }
        // Built in place, so a failed allocation leaves the work with the caller.
        queue_.emplace_back(id, std::move(slot), std::move(work));
    }
    work_ready_.notify_one();
    return true;
}

std::vector<Completion> Workers::take_completions() {
    // Allocate before clearing the wakeup, so a failure here cannot strand results.
    std::vector<Completion> taken;
    taken.reserve(completion_capacity_);
    // Clear before looking: a result published after the swap then signals again.
    event_.clear();
    const std::lock_guard lock(mutex_);
    taken.swap(completed_);
    return taken;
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

std::optional<Workers::Job> Workers::next(const std::stop_token& stop, Activity& activity) {
    std::unique_lock lock(mutex_);
    if (!work_ready_.wait(lock, stop, [this] { return !queue_.empty(); })) {
        return std::nullopt;
    }
    const bool was_full = queue_.size() == queue_capacity_;
    std::optional<Job> job(std::move(queue_.front()));
    queue_.pop_front();
    activity = {std::chrono::steady_clock::now(), false};
    lock.unlock();
    if (was_full) {
        event_.signal();
    }
    return job;
}

void Workers::run(const std::stop_token& stop, Activity& activity) {
    while (auto job = next(stop, activity)) {
        Completion done(job->id, std::move(job->slot));
        try {
            done.result = job->work.held_->run();
        } catch (...) {
            done.error = std::current_exception();
        }
        // Free what the job owned first: once published, the loop may reuse those resources.
        job.reset();
        {
            const std::lock_guard lock(mutex_);
            completed_.push_back(std::move(done));
            activity.since.reset();
        }
        event_.signal();
    }
}

} // namespace tcli
