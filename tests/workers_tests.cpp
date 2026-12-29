#include "check.hpp"

#include <tcli/workers.hpp>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <iostream>
#include <latch>
#include <memory>
#include <stdexcept>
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

bool submit(Workers& workers, std::uint64_t operation, Work work) {
    return workers.try_submit({1, operation}, work);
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
    Workers workers(1, 1, 1);
    Loop loop(workers);
    CHECK((::fcntl(workers.event_fd(), F_GETFL) & O_NONBLOCK) != 0);
    CHECK((::fcntl(workers.event_fd(), F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(workers.take_completions().empty());

    Work work = [value = std::make_unique<int>(7)]() mutable { return std::move(value); };
    CHECK(workers.try_submit({3, 9}, work));
    CHECK(!work);
    auto done = take(workers, loop, 1);
    CHECK((done[0].id == JobId{3, 9}));
    CHECK(!done[0].error);
    CHECK(done[0].result.get_if<int>() == nullptr);
    CHECK(**done[0].result.get_if<std::unique_ptr<int>>() == 7);
}

// Completion capacity is ample and the only job never finishes, so nothing but the queue
// gaining space can wake the loop.
void full_queue_wakes_the_loop_while_the_job_runs() {
    Gate gate;
    Workers workers(1, 1, 3);
    Loop loop(workers);
    CHECK(submit(workers, 1, gate.job()));
    gate.started.wait();
    loop.sleep();
    CHECK(workers.take_completions().empty());

    Work second = [] { return 2; };
    CHECK(workers.try_submit({1, 2}, second));
    Work deferred = [] { return 3; };
    CHECK(!workers.try_submit({1, 3}, deferred));
    CHECK(static_cast<bool>(deferred));
    CHECK(!loop.awake());

    gate.release.count_down();
    std::vector<Completion> all;
    while (all.size() < 3) {
        loop.sleep();
        for (auto& done : workers.take_completions()) {
            all.push_back(std::move(done));
        }
        if (deferred) {
            static_cast<void>(workers.try_submit({1, 3}, deferred));
        }
    }
    for (std::uint64_t i = 0; i < 3; ++i) {
        CHECK((all[i].id == JobId{1, i + 1}));
    }
    CHECK(*all[2].result.get_if<int>() == 3);
}

void refused_enqueue_returns_its_reservation() {
    Gate gate;
    Workers workers(1, 1, 3);
    Loop loop(workers);
    CHECK(submit(workers, 1, gate.job()));
    gate.started.wait();
    CHECK(submit(workers, 2, [] {}));
    for (int i = 0; i < 10; ++i) {
        CHECK(!submit(workers, 3, [] {}));
    }
    gate.release.count_down();
    const auto unsettled = take(workers, loop, 2);

    // One of the three slots must still be free, and only one.
    CHECK(submit(workers, 3, [] {}));
    const auto last = take(workers, loop, 1);
    CHECK(!submit(workers, 4, [] {}));
}

void unsettled_result_defers_the_next_job() {
    Workers workers(1, 4, 1);
    Loop loop(workers);
    CHECK(submit(workers, 1, [] {}));
    Work deferred = [] {};
    CHECK(!workers.try_submit({1, 2}, deferred));
    auto done = take(workers, loop, 1);
    CHECK(!workers.try_submit({1, 2}, deferred));
    CHECK(static_cast<bool>(deferred));

    // Moving a completion around settles nothing. Its last owner does, once.
    Completion moved = std::move(done[0]);
    done.clear();
    CHECK(!workers.try_submit({1, 2}, deferred));
    Workers::settle(std::move(moved));
    CHECK(workers.try_submit({1, 2}, deferred));
    CHECK(!submit(workers, 3, [] {}));

    // Dropping a stale result unread is enough.
    done = take(workers, loop, 1);
    done.clear();
    CHECK(submit(workers, 3, [] {}));
    CHECK(!submit(workers, 4, [] {}));
}

void one_wakeup_can_carry_everything() {
    Gate first;
    Gate last;
    Workers workers(1, 2, 8);
    Loop loop(workers);
    CHECK(submit(workers, 1, first.job()));
    first.started.wait();
    CHECK(submit(workers, 2, [] {}));
    CHECK(submit(workers, 3, last.job()));
    first.release.count_down();
    // The single worker publishes and signals a job before starting the next.
    last.started.wait();

    loop.sleep();
    const auto done = workers.take_completions();
    CHECK(done.size() == 2);
    CHECK(done[0].id.operation == 1 && done[1].id.operation == 2);
    CHECK(!loop.awake());
    CHECK(submit(workers, 4, [] {}));

    // Published while the previous batch is still held.
    last.release.count_down();
    const auto rest = take(workers, loop, 2);
    CHECK(rest[0].id.operation == 3 && rest[1].id.operation == 4);
}

void jobs_finish_out_of_order() {
    Gate gate;
    Workers workers(2, 2, 2);
    Loop loop(workers);
    CHECK(submit(workers, 1, gate.job()));
    gate.started.wait();
    CHECK(submit(workers, 2, [] {}));
    CHECK(take(workers, loop, 1)[0].id.operation == 2);
    gate.release.count_down();
    CHECK(take(workers, loop, 1)[0].id.operation == 1);
}

void throwing_job_still_completes() {
    Workers workers(1, 2, 2);
    Loop loop(workers);
    CHECK(submit(workers, 1, []() -> int { throw std::runtime_error("synthetic failure"); }));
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
    // The worker survives and the slot came back.
    CHECK(submit(workers, 2, [] {}));
    CHECK(submit(workers, 3, [] {}));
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
    Workers workers(1, 2, 1);
    Loop loop(workers);
    std::unique_ptr<int, SlowRelease> resource(new int(0), SlowRelease{&gate});
    CHECK(submit(workers, 1, [held = std::move(resource)] {}));
    gate.started.wait();
    CHECK(!loop.awake());
    CHECK(workers.take_completions().empty());
    gate.release.count_down();
    CHECK(take(workers, loop, 1).size() == 1);
}

// Every dequeue also signals here, so results keep arriving while the loop is handling an
// empty wakeup. A result missed at that moment has no later event to rescue it.
void result_during_a_wakeup_is_not_lost() {
    Workers workers(1, 1, 1);
    Loop loop(workers);
    for (std::uint64_t i = 0; i < 20'000; ++i) {
        CHECK(submit(workers, i, [] {}));
        CHECK(take(workers, loop, 1)[0].id.operation == i);
    }
}

void misuse_is_refused() {
    const std::size_t counts[][3] = {{0, 1, 1}, {1, 0, 1}, {1, 1, 0}};
    for (const auto& [threads, queue, completions] : counts) {
        bool refused = false;
        try {
            const Workers workers(threads, queue, completions);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        CHECK(refused);
    }

    Workers workers(1, 1, 1);
    Loop loop(workers);
    Work work = [] {};
    CHECK(workers.try_submit({1, 1}, work));
    CHECK(take(workers, loop, 1).size() == 1);
    bool refused = false;
    try {
        static_cast<void>(workers.try_submit({1, 1}, work));
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    CHECK(refused);
    CHECK(submit(workers, 2, [] {}));
}

// One worker and a long queue, so destruction starts while most jobs still wait.
void shutdown_finishes_queued_work() {
    constexpr std::uint64_t queued = 2'000;
    Gate gate;
    std::atomic<std::uint64_t> ran = 0;
    auto resource = std::make_shared<int>(0);
    const std::weak_ptr<int> watch = resource;
    {
        Workers workers(1, queued, queued + 1);
        CHECK(submit(workers, 0, gate.job()));
        gate.started.wait();
        for (std::uint64_t i = 1; i <= queued; ++i) {
            CHECK(submit(workers, i, [&ran, held = resource] {
                ++ran;
                return held;
            }));
        }
        resource.reset();
        gate.release.count_down();
    }
    CHECK(ran == queued);
    CHECK(watch.expired()); // Results nobody took were destroyed too.
}

// Many operations share little capacity. Each has one job outstanding and retries only on
// a wakeup, so a lost signal stalls the loop and a duplicate or lost job breaks its count.
void deferred_operations_all_progress() {
    constexpr std::size_t operations = 24;
    constexpr int jobs_each = 200;
    struct Operation {
        std::unique_ptr<int> value = std::make_unique<int>(0);
        Work work = [] {};
        int finished = 0;
    };

    Workers workers(4, 2, 5);
    Loop loop(workers);
    std::vector<Operation> all(operations);
    std::deque<std::size_t> deferred;
    const auto prepare = [&](std::size_t index) {
        all[index].work = [value = std::move(all[index].value)]() mutable {
            ++*value;
            return std::move(value);
        };
        deferred.push_back(index);
    };
    const auto submit_deferred = [&] {
        while (!deferred.empty() &&
               workers.try_submit({deferred.front(), 1}, all[deferred.front()].work)) {
            deferred.pop_front();
        }
    };

    for (std::size_t i = 0; i < operations; ++i) {
        prepare(i);
    }
    submit_deferred();
    for (std::size_t done = 0; done < operations * jobs_each;) {
        loop.sleep();
        for (auto& completion : workers.take_completions()) {
            const auto index = static_cast<std::size_t>(completion.id.connection);
            auto& operation = all[index];
            operation.value = std::move(*completion.result.get_if<std::unique_ptr<int>>());
            CHECK(*operation.value == ++operation.finished);
            ++done;
            if (operation.finished < jobs_each) {
                prepare(index);
            }
        }
        // The batch is settled by now, so its slots are free again.
        submit_deferred();
    }
    CHECK(deferred.empty());
    for (const auto& operation : all) {
        CHECK(operation.finished == jobs_each);
    }
}

} // namespace

int main() {
    result_returns_with_its_ids();
    full_queue_wakes_the_loop_while_the_job_runs();
    refused_enqueue_returns_its_reservation();
    unsettled_result_defers_the_next_job();
    one_wakeup_can_carry_everything();
    jobs_finish_out_of_order();
    throwing_job_still_completes();
    job_resources_are_freed_before_the_result_shows();
    result_during_a_wakeup_is_not_lost();
    misuse_is_refused();
    shutdown_finishes_queued_work();
    deferred_operations_all_progress();
    std::cout << "Workers passed\n";
}
