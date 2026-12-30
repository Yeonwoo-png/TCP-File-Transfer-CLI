#include "check.hpp"

#include <tcli/workers.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace {

using namespace tcli;

static_assert(!std::is_copy_constructible_v<Work> && std::is_nothrow_move_constructible_v<Work>);
static_assert(!std::is_copy_constructible_v<Completion>);
static_assert(std::is_nothrow_move_constructible_v<Completion>);

// Stands in for the event loop: level-triggered epoll on the eventfd alone.
class Loop {
public:
    explicit Loop(const Workers& workers) : epoll_(::epoll_create1(EPOLL_CLOEXEC)) {
        CHECK(epoll_ >= 0);
        epoll_event event{};
        event.events = EPOLLIN;
        CHECK(::epoll_ctl(epoll_, EPOLL_CTL_ADD, workers.event_fd(), &event) == 0);
    }
    ~Loop() { ::close(epoll_); }
    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;

    bool awake() { return wait(0); }

    // A lost wakeup fails here instead of hanging.
    void sleep() { CHECK(wait(10'000)); }

private:
    bool wait(int timeout) {
        epoll_event event{};
        int count = 0;
        do {
            count = ::epoll_wait(epoll_, &event, 1, timeout);
        } while (count < 0 && errno == EINTR);
        CHECK(count >= 0);
        return count == 1;
    }

    int epoll_;
};

// A job that reports when it starts and then holds its worker until released.
struct Gate {
    std::latch started{1};
    std::latch release{1};

    Work job() {
        return [this] {
            started.count_down();
            release.wait();
        };
    }
};

void submit(Workers& workers, std::uint64_t operation, Work work, const char* user = "") {
    workers.submit({1, operation}, user, std::move(work));
}

std::vector<Completion> take(Workers& workers, Loop& loop, std::size_t count) {
    std::vector<Completion> all;
    while (all.size() < count) {
        loop.sleep();
        for (auto& done : workers.take_completions()) {
            all.push_back(std::move(done));
        }
    }
    CHECK(all.size() == count);
    return all;
}

void result_returns_with_its_ids() {
    Workers workers(1, 1);
    Loop loop(workers);
    CHECK((::fcntl(workers.event_fd(), F_GETFL) & O_NONBLOCK) != 0);
    CHECK((::fcntl(workers.event_fd(), F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(workers.take_completions().empty());

    workers.submit({3, 9}, "",
                   [value = std::make_unique<int>(7)]() mutable { return std::move(value); });
    auto done = take(workers, loop, 1);
    CHECK((done[0].id == JobId{3, 9}));
    CHECK(!done[0].error);
    CHECK(done[0].result.get_if<int>() == nullptr);
    CHECK(**done[0].result.get_if<std::unique_ptr<int>>() == 7);
}

// Far more jobs than threads. Each runs once, and those of one user start in order.
void every_job_runs_once_and_in_order() {
    constexpr std::uint64_t jobs = 3'000;
    const char* const users[] = {"alice", "bob", "carol"};
    Workers workers(4, 1);
    Loop loop(workers);
    std::mutex mutex;
    std::vector<std::uint64_t> started[3];
    for (std::uint64_t i = 0; i < jobs; ++i) {
        submit(
            workers, i,
            [&, i] {
                const std::lock_guard lock(mutex);
                started[i % 3].push_back(i);
            },
            users[i % 3]);
    }
    std::vector<int> seen(jobs);
    for (const auto& done : take(workers, loop, jobs)) {
        ++seen[done.id.operation];
    }
    CHECK(seen == std::vector<int>(jobs, 1));
    for (std::uint64_t user = 0; user < 3; ++user) {
        CHECK(started[user].size() == jobs / 3 && std::ranges::is_sorted(started[user]));
    }
}

// Alice's share is two of four threads. Bob passes her waiting jobs, and the end of one of her
// running jobs starts her oldest one, although nobody takes the result.
void a_share_holds_back_only_its_user() {
    Gate first, second, third, fourth;
    Workers workers(4, 2);
    Loop loop(workers);
    submit(workers, 1, first.job(), "alice");
    submit(workers, 2, second.job(), "alice");
    first.started.wait();
    second.started.wait();
    submit(workers, 3, third.job(), "alice");
    submit(workers, 4, fourth.job(), "alice");
    submit(workers, 5, [] {}, "bob");
    CHECK(take(workers, loop, 1)[0].id.operation == 5);
    CHECK(!third.started.try_wait());

    first.release.count_down();
    third.started.wait();
    CHECK(!fourth.started.try_wait());
    second.release.count_down();
    fourth.started.wait();
    third.release.count_down();
    fourth.release.count_down();
    CHECK(take(workers, loop, 4).size() == 4);
}

void a_cancelled_job_comes_back() {
    Gate gate;
    std::atomic<int> ran = 0;
    const auto resource = std::make_shared<int>(0);
    Workers workers(1, 1);
    Loop loop(workers);
    submit(workers, 1, gate.job());
    gate.started.wait();
    submit(workers, 2, [&ran, held = resource] { ++ran; });
    submit(workers, 3, [&ran] { ++ran; });
    CHECK(!workers.cancel({1, 1})); // Already running,
    CHECK(!workers.cancel({2, 2})); // and unknown.
    {
        const auto work = workers.cancel({1, 2});
        CHECK(work && resource.use_count() == 2);
    }
    CHECK(resource.use_count() == 1);
    CHECK(!workers.cancel({1, 2}));
    gate.release.count_down();
    const auto done = take(workers, loop, 2);
    CHECK(done[0].id.operation == 1 && done[1].id.operation == 3 && ran == 1);
    CHECK(!workers.cancel({1, 3})); // Finished.
}

// The start of a job and its cancellation race. Exactly one of them wins.
void a_job_is_cancelled_or_runs() {
    std::atomic<int> ran = 0;
    int cancelled = 0, completed = 0;
    Workers workers(2, 2);
    constexpr int jobs = 20'000;
    for (int i = 0; i < jobs; ++i) {
        const auto id = static_cast<std::uint64_t>(i);
        submit(workers, id, [&ran] { ++ran; });
        for (int spin = i % 64 * 8; spin > 0; --spin) {
            static_cast<void>(ran.load());
        }
        cancelled += workers.cancel({1, id}) ? 1 : 0;
        completed += static_cast<int>(workers.take_completions().size());
    }
    Loop loop(workers);
    while (completed < jobs - cancelled) {
        loop.sleep();
        completed += static_cast<int>(workers.take_completions().size());
    }
    CHECK(completed == jobs - cancelled && ran == completed);
    CHECK(cancelled > 0 && completed > 0); // Otherwise nothing raced.
}

void one_wakeup_can_carry_everything() {
    Gate first;
    Gate last;
    Workers workers(1, 1);
    Loop loop(workers);
    submit(workers, 1, first.job());
    first.started.wait();
    submit(workers, 2, [] {});
    submit(workers, 3, last.job());
    first.release.count_down();
    // The single worker publishes and signals a job before starting the next.
    last.started.wait();

    loop.sleep();
    const auto done = workers.take_completions();
    CHECK(done.size() == 2);
    CHECK(done.front().id.operation == 1 && done.back().id.operation == 2);
    CHECK(!loop.awake());
    submit(workers, 4, [] {});

    // Published while the previous batch is still held.
    last.release.count_down();
    const auto rest = take(workers, loop, 2);
    CHECK(rest[0].id.operation == 3 && rest[1].id.operation == 4);
}

void jobs_finish_out_of_order() {
    Gate gate;
    Workers workers(2, 2);
    Loop loop(workers);
    submit(workers, 1, gate.job());
    gate.started.wait();
    submit(workers, 2, [] {});
    CHECK(take(workers, loop, 1)[0].id.operation == 2);
    gate.release.count_down();
    CHECK(take(workers, loop, 1)[0].id.operation == 1);
}

void throwing_job_still_completes() {
    Workers workers(1, 1);
    Loop loop(workers);
    submit(workers, 1, []() -> int { throw std::runtime_error("synthetic failure"); });
    {
        auto done = take(workers, loop, 1);
        CHECK(done[0].id.operation == 1);
        CHECK(done[0].result.get_if<int>() == nullptr);
        CHECK(done[0].error != nullptr);
        bool rethrown = false;
        try {
            std::rethrow_exception(done[0].error);
        } catch (const std::runtime_error&) {
            rethrown = true;
        }
        CHECK(rethrown);
    }
    // The worker survives.
    submit(workers, 2, [] {});
    submit(workers, 3, [] {});
    CHECK(!take(workers, loop, 2)[1].error);
}

// Holds the worker inside the destructor of something the job owned. No outcome may be
// visible yet, or the loop could reuse a resource the worker still holds.
void job_resources_are_freed_before_the_result_shows() {
    struct SlowRelease {
        Gate* gate;
        void operator()(int* value) const {
            gate->started.count_down();
            gate->release.wait();
            delete value;
        }
    };
    Gate gate;
    Workers workers(1, 1);
    Loop loop(workers);
    std::unique_ptr<int, SlowRelease> resource(new int(0), SlowRelease{&gate});
    submit(workers, 1, [held = std::move(resource)] {});
    gate.started.wait();
    CHECK(!loop.awake());
    CHECK(workers.take_completions().empty());
    gate.release.count_down();
    CHECK(take(workers, loop, 1).size() == 1);
}

// A result missed while the loop clears a wakeup has no later event to rescue it. The second
// job of each round is published at about that moment.
void result_during_a_wakeup_is_not_lost() {
    Workers workers(1, 1);
    Loop loop(workers);
    for (std::uint64_t i = 0; i < 20'000; ++i) {
        submit(workers, 2 * i, [] {});
        submit(workers, 2 * i + 1, [] {});
        const auto done = take(workers, loop, 2);
        CHECK(done[0].id.operation == 2 * i && done[1].id.operation == 2 * i + 1);
    }
}

void misuse_is_refused() {
    const std::size_t counts[][2] = {{0, 1}, {1, 0}};
    for (const auto& [threads, share] : counts) {
        bool refused = false;
        try {
            const Workers workers(threads, share);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        CHECK(refused);
    }
}

// One worker and a long queue, so destruction starts while most jobs still wait.
void shutdown_finishes_queued_work() {
    constexpr std::uint64_t queued = 2'000;
    Gate gate;
    std::atomic<std::uint64_t> ran = 0;
    auto resource = std::make_shared<int>(0);
    const std::weak_ptr<int> watch = resource;
    {
        Workers workers(1, 1);
        submit(workers, 0, gate.job());
        gate.started.wait();
        for (std::uint64_t i = 1; i <= queued; ++i) {
            submit(workers, i, [&ran, held = resource] {
                ++ran;
                return held;
            });
        }
        resource.reset();
        gate.release.count_down();
    }
    CHECK(ran == queued);
    CHECK(watch.expired()); // Results nobody took were destroyed too.
}

// The same with jobs that the share holds back while the threads are told to stop.
void shutdown_finishes_held_back_work() {
    Gate gate;
    std::atomic<int> ran = 0;
    {
        Workers workers(4, 1);
        submit(workers, 0, gate.job(), "alice");
        gate.started.wait();
        for (std::uint64_t i = 1; i <= 100; ++i) {
            submit(workers, i, [&ran] { ++ran; }, "alice");
        }
        std::jthread release([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            gate.release.count_down();
        });
    }
    CHECK(ran == 100);
}

// Every operation hands one value to its job and gets it back, over and over.
void many_operations_all_progress() {
    constexpr std::size_t operations = 24;
    constexpr int jobs_each = 200;
    struct Operation {
        std::unique_ptr<int> value = std::make_unique<int>(0);
        int finished = 0;
    };
    Workers workers(4, 2);
    Loop loop(workers);
    std::vector<Operation> all(operations);
    const auto start = [&](std::size_t index) {
        workers.submit({index, 1}, std::to_string(index % 3),
                       [value = std::move(all[index].value)]() mutable {
                           ++*value;
                           return std::move(value);
                       });
    };
    for (std::size_t i = 0; i < operations; ++i) {
        start(i);
    }
    for (std::size_t done = 0; done < operations * jobs_each;) {
        loop.sleep();
        for (auto& completion : workers.take_completions()) {
            const auto index = static_cast<std::size_t>(completion.id.connection);
            auto& operation = all[index];
            operation.value = std::move(*completion.result.get_if<std::unique_ptr<int>>());
            CHECK(*operation.value == ++operation.finished);
            ++done;
            if (operation.finished < jobs_each) {
                start(index);
            }
        }
    }
}

} // namespace

int main() {
    result_returns_with_its_ids();
    every_job_runs_once_and_in_order();
    a_share_holds_back_only_its_user();
    a_cancelled_job_comes_back();
    a_job_is_cancelled_or_runs();
    one_wakeup_can_carry_everything();
    jobs_finish_out_of_order();
    throwing_job_still_completes();
    job_resources_are_freed_before_the_result_shows();
    result_during_a_wakeup_is_not_lost();
    misuse_is_refused();
    shutdown_finishes_queued_work();
    shutdown_finishes_held_back_work();
    many_operations_all_progress();
    std::cout << "Workers passed\n";
}
