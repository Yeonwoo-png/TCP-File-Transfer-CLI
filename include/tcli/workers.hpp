#pragma once

#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <tcli/file_descriptor.hpp>

namespace tcli {

// Routes a result back to its operation. Neither number is ever reused.
struct JobId {
    std::uint64_t connection;
    std::uint64_t operation;

    bool operator==(const JobId&) const = default;
};

// A move-only value of any type. std::any would require a copyable one.
class Result {
public:
    Result() = default;

    template <class T>
        requires(!std::same_as<T, Result>)
    explicit Result(T value) : held_(std::make_unique<Holder<T>>(std::move(value))) {}

    // Null when the result is empty or holds another type.
    template <class T>
    [[nodiscard]] T* get_if() {
        auto* holder = dynamic_cast<Holder<T>*>(held_.get());
        return holder ? &holder->value : nullptr;
    }

private:
    struct Base {
        virtual ~Base() = default;
    };
    template <class T>
    struct Holder final : Base {
        explicit Holder(T held) : value(std::move(held)) {}
        T value;
    };

    std::unique_ptr<Base> held_;
};

// A move-only callable, run once on a worker. It must own everything it touches.
// Its return value becomes the Result, which stays empty for a void callable.
class Work {
public:
    template <class F>
        requires(!std::same_as<F, Work> && std::invocable<F&>)
    Work(F function) : held_(std::make_unique<Holder<F>>(std::move(function))) {}

    // False after the work was submitted or moved away.
    [[nodiscard]] explicit operator bool() const { return held_ != nullptr; }

private:
    friend class Workers;

    struct Base {
        virtual ~Base() = default;
        virtual Result run() = 0;
    };
    template <class F>
    struct Holder final : Base {
        explicit Holder(F held) : function(std::move(held)) {}
        Result run() override {
            if constexpr (std::is_void_v<std::invoke_result_t<F&>>) {
                function();
                return {};
            } else {
                return Result(function());
            }
        }
        F function;
    };

    std::unique_ptr<Base> held_;
};

// The one terminal outcome of an accepted job. Destroying it settles the job, so a stale
// result needs no special handling. Destroy it on the loop thread and before its Workers.
class Completion {
public:
    JobId id;

private:
    friend class Workers;

    struct Release {
        void operator()(std::size_t* reserved) const noexcept { --*reserved; }
    };
    using Slot = std::unique_ptr<std::size_t, Release>;

    Completion(JobId job, Slot slot) : id(job), slot_(std::move(slot)) {}

    // Declared before the outcome, so the slot is freed after the resources it accounts for.
    Slot slot_;

public:
    std::exception_ptr error; // Set when the job threw. The result is then empty.
    Result result;
};

// Runs blocking jobs for one event loop thread, which alone may call these functions.
// Register event_fd() for level-triggered input. It becomes readable when results are
// published and when a full job queue gains space, and one wakeup can mean both. On each,
// handle take_completions() and then retry deferred submissions.
class Workers {
public:
    // Every count must be positive. Throws std::invalid_argument or std::system_error.
    Workers(std::size_t threads, std::size_t queue_capacity, std::size_t completion_capacity);

    // Finishes queued and running jobs, then joins. Results nobody took are destroyed.
    ~Workers() = default;

    Workers(const Workers&) = delete;
    Workers& operator=(const Workers&) = delete;

    [[nodiscard]] int event_fd() const { return event_.fd.get(); }

    // Never waits. On false nothing is reserved and the work is still the caller's: retry
    // after the next wakeup or settlement. Settling does not signal event_fd().
    // Throws std::invalid_argument for work that was already submitted.
    [[nodiscard]] bool try_submit(JobId id, Work& work);

    // Clears the wakeup, then returns every published result in completion order.
    [[nodiscard]] std::vector<Completion> take_completions();

    // How many jobs have been running for at least this long and were not counted before.
    // Time in the queue does not count.
    [[nodiscard]] std::size_t count_overdue(std::chrono::steady_clock::duration age);

    // Frees the job's completion slot. Letting the completion go out of scope does the same.
    static void settle(Completion completion) { static_cast<void>(completion); }

private:
    struct Event {
        Event();

        void signal() const noexcept;
        void clear() const noexcept;

        FileDescriptor fd;
    };
    struct Job {
        JobId id;
        Completion::Slot slot;
        Work work;
    };

    // What one thread is doing. Guarded by the mutex.
    struct Activity {
        std::optional<std::chrono::steady_clock::time_point> since; // Empty while idle.
        bool counted = false;
    };

    std::optional<Job> next(const std::stop_token& stop, Activity& activity);
    void run(const std::stop_token& stop, Activity& activity);

    const std::size_t queue_capacity_;
    const std::size_t completion_capacity_;
    std::size_t reserved_ = 0; // Loop thread only. Workers move slots but never release them.
    Event event_;
    std::mutex mutex_;
    std::condition_variable_any work_ready_;
    std::deque<Job> queue_;
    std::vector<Completion> completed_;
    std::vector<Activity> activities_;  // One for each thread. Never resized.
    std::vector<std::jthread> threads_; // Last, so destruction joins before anything else goes.
};

} // namespace tcli
