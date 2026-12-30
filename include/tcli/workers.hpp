#pragma once

#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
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

// The one outcome of a job that ran.
struct Completion {
    JobId id;
    std::exception_ptr error; // Set when the job threw. The result is then empty.
    Result result;
};

// Runs blocking jobs for one event loop thread, which alone may call these functions. Jobs
// that cannot run yet wait here, without a limit: the caller bounds them, by having at most
// one job for each thing it works on.
//
// Register event_fd() for level-triggered input. It becomes readable when results are
// published. Then handle take_completions().
class Workers {
public:
    // At most `share` jobs of one user run at once, so that slow work for one leaves the other
    // threads to the rest. Both must be positive.
    // Throws std::invalid_argument or std::system_error.
    Workers(std::size_t threads, std::size_t share);

    // Finishes waiting and running jobs, then joins. Results nobody took are destroyed.
    ~Workers() = default;

    Workers(const Workers&) = delete;
    Workers& operator=(const Workers&) = delete;

    [[nodiscard]] int event_fd() const { return event_.fd.get(); }

    // Never waits. The oldest job runs first, but jobs of a user at the share let others pass.
    void submit(JobId id, std::string user, Work work);

    // Takes back a job that has not started, with everything it owns. Empty when it is too
    // late: then the job finishes and its completion follows, or was already taken.
    [[nodiscard]] std::optional<Work> cancel(JobId id);

    // Clears the wakeup, then returns every published result in completion order.
    [[nodiscard]] std::list<Completion> take_completions();

    // How many jobs have been running for at least this long and were not counted before.
    // Time spent waiting does not count.
    [[nodiscard]] std::size_t count_overdue(std::chrono::steady_clock::duration age);

private:
    struct Event {
        Event();

        void signal() const noexcept;
        void clear() const noexcept;

        FileDescriptor fd;
    };
    // Jobs and completions move between lists as nodes, so nothing after submit can run out
    // of memory and lose a result.
    struct Job {
        JobId id;
        std::string user;
        Work work;
        std::list<Completion> outcome; // One, allocated in advance.
    };

    // What one thread is doing. Guarded by the mutex.
    struct Activity {
        std::optional<std::chrono::steady_clock::time_point> since; // Empty while idle.
        bool counted = false;
        std::string user;
    };

    [[nodiscard]] std::list<Job>::iterator next_allowed();
    [[nodiscard]] std::list<Job> next(const std::stop_token& stop, Activity& activity);
    void run(const std::stop_token& stop, Activity& activity);

    const std::size_t share_;
    Event event_;
    std::mutex mutex_;
    std::condition_variable_any work_ready_;
    std::list<Job> waiting_; // Oldest first.
    std::list<Completion> completed_;
    std::vector<Activity> activities_;  // One for each thread. Never resized.
    std::vector<std::jthread> threads_; // Last, so destruction joins before anything else goes.
};

} // namespace tcli
