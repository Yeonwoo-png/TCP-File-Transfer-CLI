#include "check.hpp"
#include "loopback.hpp"

#include <tcli/sha256.hpp>
#include <tcli/workers.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

// Decisions 011 to 017 on the real server, over loopback TCP. The linker routes the calls
// below through this file, see CMakeLists.txt, so that a test can hold a worker inside a
// real disk call and see or delay what passes between the workers and the loop.

// With external linkage, as the linker has to find them.
ssize_t real_read(int, void*, std::size_t) asm("__real_read");
ssize_t real_write(int, const void*, std::size_t) asm("__real_write");
int real_signal(int, eventfd_t) asm("__real_eventfd_write");
bool real_submit(tcli::Workers&, tcli::JobId,
                 tcli::Work&) asm("__real__ZN4tcli7Workers10try_submitENS_5JobIdERNS_4WorkE");
std::vector<tcli::Completion>
real_take(tcli::Workers&) asm("__real__ZN4tcli7Workers16take_completionsEv");
ssize_t wrapped_read(int, void*, std::size_t) asm("__wrap_read");
ssize_t wrapped_write(int, const void*, std::size_t) asm("__wrap_write");
int wrapped_signal(int, eventfd_t) asm("__wrap_eventfd_write");
bool wrapped_submit(tcli::Workers&, tcli::JobId,
                    tcli::Work&) asm("__wrap__ZN4tcli7Workers10try_submitENS_5JobIdERNS_4WorkE");
std::vector<tcli::Completion>
wrapped_take(tcli::Workers&) asm("__wrap__ZN4tcli7Workers16take_completionsEv");

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;
using test::Gate;
using test::Loopback;
using test::LoopbackOptions;

std::string digest_of(std::string_view bytes) {
    Sha256 hash;
    hash.update(std::as_bytes(std::span(bytes)));
    const auto digest = hash.finish();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

// Holds workers inside the store's disk calls whose bytes start in a given way. The real
// client reads and writes its local files with the same calls.
class HeldDisk {
public:
    void hold(std::string start) {
        const std::lock_guard lock(mutex_);
        start_ = std::move(start);
        gate_.close();
    }
    void await(int count = 1) { gate_.await_arrivals(count); }
    void release() {
        {
            const std::lock_guard lock(mutex_);
            start_.reset();
        }
        gate_.open();
    }
    // Nobody else may touch the buffer while the job that owns it is held.
    void pass(std::string_view bytes) {
        {
            const std::lock_guard lock(mutex_);
            if (!start_ || !bytes.starts_with(*start_)) {
                return;
            }
        }
        const auto before = digest_of(bytes);
        gate_.pass();
        CHECK(digest_of(bytes) == before);
    }

private:
    std::mutex mutex_;
    std::optional<std::string> start_;
    Gate gate_;
};

// These outlive the exit of a failed test, whose threads may still wait on them.
HeldDisk& disk_writes = *new HeldDisk;
HeldDisk& disk_reads = *new HeldDisk;
std::atomic<std::uint64_t> disk_bytes_read = 0;

// Once armed, the next worker to signal the loop stops right after doing so.
Gate& after_signal = *new Gate;
std::atomic<bool> hold_after_signal = false;

// Sits between the loop and both of its pools of workers. It checks every server for two
// rules: one job per operation at a time, and in each pool no more unfinished jobs than
// completion slots.
class Dispatch {
    template <class F>
    auto locked(F action) {
        const std::lock_guard lock(mutex_);
        return action();
    }

public:
    void reset(std::size_t capacity) {
        const std::lock_guard lock(mutex_);
        CHECK(withheld_.empty() && !withholding_ && forged_.empty());
        pools_.clear();
        capacity_ = capacity;
        outstanding_.clear();
        accepted_.clear();
        order_.clear();
        refused_.clear();
        taken_.clear();
        latest_ = {};
    }

    bool submit(Workers& workers, JobId id, Work& work) {
        // Locked throughout, so that the job cannot finish before it is counted.
        const std::lock_guard lock(mutex_);
        const bool accepted = real_submit(workers, id, work);
        latest_ = id;
        ++(accepted ? accepted_ : refused_)[id.operation];
        if (accepted) {
            CHECK(outstanding_.insert(id.operation).second);
            CHECK(++pools_[&workers] <= capacity_);
            order_.push_back(id.operation);
        }
        changed_.notify_all();
        return accepted;
    }

    std::vector<Completion> take(Workers& workers) {
        auto fresh = real_take(workers);
        const std::lock_guard lock(mutex_);
        auto& unfinished = pools_[&workers];
        for (const auto& id : std::exchange(forged_, {})) {
            Work nothing = [] {};
            CHECK(real_submit(workers, id, nothing));
            forged_running_.push_back(id);
        }
        std::vector<Completion> all;
        if (delivering_ && withheld_by_ == &workers) {
            delivering_ = false;
            all = std::exchange(withheld_, {});
        }
        for (auto& done : fresh) {
            if (withholding_ == done.id.operation) {
                withholding_.reset();
                withheld_by_ = &workers;
                withheld_.push_back(std::move(done));
            } else {
                all.push_back(std::move(done));
            }
        }
        for (const auto& done : all) {
            if (const auto forged = std::ranges::find(forged_running_, done.id);
                forged != forged_running_.end()) {
                forged_running_.erase(forged);
                ++forged_taken_;
            } else {
                CHECK(outstanding_.erase(done.id.operation) == 1);
                --unfinished;
                ++taken_[done.id.operation];
            }
        }
        changed_.notify_all();
        return all;
    }

    // The last job the loop tried to submit. Right after the reply to a request that ran
    // alone, this identifies the request's operation.
    JobId latest() {
        return locked([&] { return latest_; });
    }
    int accepted(const JobId& id) {
        return locked([&] { return accepted_[id.operation]; });
    }
    // The operations of all accepted jobs, in order.
    std::vector<std::uint64_t> order() {
        return locked([&] { return order_; });
    }
    int refused(const JobId& id) {
        return locked([&] { return refused_[id.operation]; });
    }
    int taken(const JobId& id) {
        return locked([&] { return taken_[id.operation]; });
    }
    void await_accepted(const JobId& id, int count) {
        await([&] { return accepted_[id.operation] >= count; });
    }
    void await_refused(const JobId& id, int count) {
        await([&] { return refused_[id.operation] >= count; });
    }
    void await_taken(const JobId& id, int count) {
        await([&] { return taken_[id.operation] >= count; });
    }
    void await_no_jobs() {
        await([&] { return outstanding_.empty(); });
    }

    // Keeps the operation's next result from the loop until deliver.
    void withhold(const JobId& id) {
        locked([&] {
            CHECK(!withholding_);
            withholding_ = id.operation;
            return 0;
        });
    }
    void await_withheld() {
        await([&] { return !withheld_.empty() && !delivering_; });
    }
    // Can withhold the operation's following result in turn.
    void deliver(bool withhold_next = false) {
        locked([&] {
            CHECK(withheld_.size() == 1);
            delivering_ = true;
            if (withhold_next) {
                withholding_ = withheld_.front().id.operation;
            }
            return 0;
        });
        wake();
    }

    // Has a real worker return an empty result under this ID, and waits until the loop took it.
    void forge(const JobId& id) {
        const int before = locked([&] {
            forged_.push_back(id);
            return forged_taken_;
        });
        wake();
        await([&] { return forged_taken_ > before; });
    }

private:
    // A wakeup may always be spurious.
    void wake() {
        const std::lock_guard lock(mutex_);
        for (const auto& [workers, unfinished] : pools_) {
            CHECK(real_signal(workers->event_fd(), 1) == 0);
        }
    }
    void await(const std::function<bool()>& condition) {
        std::unique_lock lock(mutex_);
        CHECK(changed_.wait_for(lock, 10s, condition));
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<Workers*, std::size_t> pools_; // With their unfinished jobs.
    std::size_t capacity_ = 0;
    std::set<std::uint64_t> outstanding_;
    std::map<std::uint64_t, int> accepted_, refused_, taken_;
    std::vector<std::uint64_t> order_;
    JobId latest_{};
    std::optional<std::uint64_t> withholding_;
    bool delivering_ = false;
    Workers* withheld_by_ = nullptr;
    std::vector<Completion> withheld_; // Used by the loop thread only, like its Workers.
    std::vector<JobId> forged_, forged_running_;
    int forged_taken_ = 0;
};

Dispatch& dispatch = *new Dispatch;

} // namespace

ssize_t wrapped_read(int fd, void* buffer, std::size_t size) {
    const auto count = real_read(fd, buffer, size);
    if (count > 0) {
        disk_bytes_read += static_cast<std::uint64_t>(count);
        disk_reads.pass({static_cast<const char*>(buffer), static_cast<std::size_t>(count)});
    }
    return count;
}

ssize_t wrapped_write(int fd, const void* buffer, std::size_t size) {
    disk_writes.pass({static_cast<const char*>(buffer), size});
    return real_write(fd, buffer, size);
}

int wrapped_signal(int fd, eventfd_t value) {
    const int result = real_signal(fd, value);
    if (hold_after_signal.exchange(false)) {
        after_signal.pass();
    }
    return result;
}

bool wrapped_submit(tcli::Workers& workers, tcli::JobId id, tcli::Work& work) {
    return dispatch.submit(workers, id, work);
}

std::vector<Completion> wrapped_take(Workers& workers) {
    return dispatch.take(workers);
}

namespace {

std::string frame(const Message& message) {
    return std::get<std::string>(encode(message));
}

Message error(const char* code) {
    return ErrorReply{code};
}

// Bytes without a short period, different for every seed.
std::string pattern(std::size_t size, std::uint32_t seed) {
    std::string bytes(size, '\0');
    std::uint32_t state = seed * 2654435761u + 1;
    for (char& byte : bytes) {
        state = state * 1664525 + 1013904223;
        byte = static_cast<char>(state >> 24);
    }
    return bytes;
}

// What the server moved on each accepted socket, in the order of acceptance.
struct Traffic {
    explicit Traffic(int fd) : socket(fd) {}
    const int socket;
    std::atomic<std::uint64_t> in = 0;
    std::atomic<std::uint64_t> out = 0;
};

class Wire {
public:
    TransportFactory factory() {
        return [this](int socket) {
            // Small enough that a stalled receiver leaves most of a file in the store.
            const int size = 16 * 1024;
            CHECK(setsockopt(socket, SOL_SOCKET, SO_SNDBUF, &size, sizeof size) == 0);
            const std::lock_guard lock(mutex_);
            return std::make_unique<Counted>(socket, all_.emplace_back(socket));
        };
    }
    // The connection accepted last.
    Traffic& last() {
        const std::lock_guard lock(mutex_);
        return all_.back();
    }

private:
    class Counted final : public test::PlainTransport {
    public:
        Counted(int socket, Traffic& traffic) : PlainTransport(socket), traffic_(traffic) {}
        IoResult read(std::span<std::byte> buffer) override {
            const auto result = PlainTransport::read(buffer);
            traffic_.in += result.bytes;
            return result;
        }
        IoResult write(std::span<const std::byte> bytes) override {
            const auto result = PlainTransport::write(bytes);
            traffic_.out += result.bytes;
            return result;
        }

    private:
        Traffic& traffic_;
    };

    std::mutex mutex_;
    std::deque<Traffic> all_;
};

struct Setup {
    Limits limits;
    StoreHooks hooks = {};
    Log log = {};
};

// A loopback server whose sockets are counted. Only what a test starts runs on its workers.
class Rig {
public:
    explicit Rig(Setup setup) : server(prepare(std::move(setup))) {}

    Wire wire; // Outlives the server.
    Loopback server;

    void await_in(const Traffic& traffic, std::uint64_t bytes) const {
        server.await([&](const ServerStats&) { return traffic.in >= bytes; });
    }

private:
    LoopbackOptions prepare(Setup setup) {
        dispatch.reset(setup.limits.completions);
        LoopbackOptions options;
        options.limits = std::move(setup.limits);
        options.hooks = std::move(setup.hooks);
        options.log = std::move(setup.log);
        options.transports = wire.factory();
        return options;
    }
};

Limits small_limits() {
    Limits limits;
    limits.buffer_size = 1000;
    limits.workers = 4;           // Two for each user.
    limits.revocation_sweep = 1h; // A sweep is a job too. Only the stress run wants it.
    return limits;
}

// A raw blocking socket, for what the real client refuses to do. A broken server fails the
// test instead of hanging it.
class Raw {
public:
    explicit Raw(int socket) : socket_(socket) {
        const timeval guard{10, 0};
        CHECK(setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &guard, sizeof guard) == 0);
        CHECK(setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &guard, sizeof guard) == 0);
    }
    Raw(const Loopback& server, const std::string& user) : Raw(server.connect()) { login(user); }
    ~Raw() { close(); }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;

    void login(const std::string& user) { CHECK(ask(Auth{"token-" + user}) == Message{Success{}}); }

    // False when the server has closed the connection.
    bool try_write(std::string_view bytes) {
        while (!bytes.empty()) {
            const auto count = ::send(socket_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (count < 0) {
                CHECK(errno == EPIPE || errno == ECONNRESET);
                return false;
            }
            bytes.remove_prefix(static_cast<std::size_t>(count));
        }
        return true;
    }
    std::optional<std::string> try_take(std::size_t size) {
        std::string bytes(size, '\0');
        const auto count = ::recv(socket_, bytes.data(), size, MSG_WAITALL);
        CHECK(count >= 0 || errno == ECONNRESET);
        return count == static_cast<ssize_t>(size) ? std::optional(std::move(bytes)) : std::nullopt;
    }
    // Reads no further than the end of the frame.
    std::optional<Message> try_expect() {
        while (auto byte = try_take(1)) {
            const auto result = decoder_.feed(*byte);
            if (const auto* message = std::get_if<Message>(&result.outcome)) {
                return *message;
            }
            CHECK(std::holds_alternative<NeedMore>(result.outcome));
        }
        return std::nullopt;
    }
    std::optional<Message> try_ask(const Message& request) {
        return try_write(frame(request)) ? try_expect() : std::nullopt;
    }

    void write(std::string_view bytes) { CHECK(try_write(bytes)); }
    std::string take(std::size_t size) {
        auto bytes = try_take(size);
        CHECK(bytes.has_value());
        return std::move(*bytes);
    }
    Message expect() {
        auto message = try_expect();
        CHECK(message.has_value());
        return std::move(*message);
    }
    Message ask(const Message& request) {
        write(frame(request));
        return expect();
    }
    bool ended() { return !try_take(1); }
    // The server sent nothing for a moment.
    bool silent() {
        pollfd wait{socket_, POLLIN, 0};
        return ::poll(&wait, 1, 50) == 0;
    }

    std::string start_upload(const std::string& name, std::uint64_t size) {
        const auto reply = ask(Upload{name, size});
        const auto* ready = std::get_if<Ready>(&reply);
        CHECK(ready && ready->revision_id);
        return *ready->revision_id;
    }
    std::string upload(const std::string& name, const std::string& bytes) {
        const auto revision = start_upload(name, bytes.size());
        write(bytes + digest_of(bytes));
        CHECK(expect() == Message{Success{revision}});
        return revision;
    }
    void start_download(const std::string& name) {
        CHECK(std::holds_alternative<FileInfo>(ask(Download{name})));
        write(frame(Ready{}));
    }
    void expect_body(const std::string& bytes) {
        // Compared separately, so that neither can hide a shift in the other.
        CHECK(take(bytes.size()) == bytes);
        CHECK(take(32) == digest_of(bytes));
    }
    void expect_file(const std::string& name, const std::string& bytes) {
        start_download(name);
        expect_body(bytes);
    }
    void expect_listed(const std::vector<FileInfo>& entries) {
        const Message page = ListResult{entries, std::nullopt};
        CHECK(ask(List{}) == page);
    }

    void close() {
        if (socket_ >= 0) {
            ::close(std::exchange(socket_, -1));
        }
    }
    void reset() {
        if (socket_ < 0) {
            return;
        }
        const linger abort{1, 0};
        CHECK(setsockopt(socket_, SOL_SOCKET, SO_LINGER, &abort, sizeof abort) == 0);
        close();
    }

private:
    int socket_;
    Decoder decoder_;
};

// The loop has handled every result it took before this returns, because it handles them
// in order and this needs one more.
void flush(Raw& bystander) {
    CHECK(std::holds_alternative<ListResult>(bystander.ask(List{})));
}

void flush_as(const Loopback& server, const std::string& user) {
    Raw bystander(server, user);
    flush(bystander);
}

// A complete upload and download by the real client.
void work_as_client(const Loopback& server, const std::string& user) {
    test::TempDirectory files;
    const auto bytes = pattern(2'500, 77);
    std::ofstream(files.path() / "source", std::ios::binary) << bytes;
    auto client = server.login(user);
    CHECK(client.upload(files.path() / "source", "other").kind == UploadOutcome::published);
    CHECK(client.download("other", files.path() / "copy").kind == DownloadOutcome::saved);
    std::ifstream copy(files.path() / "copy", std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(copy), {}) == bytes);
}

std::size_t staging_files(const Loopback& server) {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(server.root() / "store" / "objects")) {
        count += entry.path().extension() == ".staging" ? 1u : 0u;
    }
    return count;
}

void expect_nothing_left(Loopback& server) {
    server.await_idle();
    CHECK(server.server().stats().payload_buffers == 0);
    CHECK(staging_files(server) == 0);
}

// 011

void a_stalled_write_stops_at_two_buffers() {
    Rig rig(Setup{small_limits()});
    auto& server = rig.server;
    Raw peer(server, "alice");
    const auto& traffic = rig.wire.last();
    const auto bytes = pattern(8'300, 1);
    const auto revision = peer.start_upload("a", bytes.size());
    const std::uint64_t before = traffic.in;

    disk_writes.hold(bytes.substr(0, 1000));
    peer.write(bytes + digest_of(bytes));
    disk_writes.await();
    rig.await_in(traffic, before + 2000);
    work_as_client(server, "bob");
    // The rest of the file has been waiting in the socket all this time.
    CHECK(traffic.in == before + 2000);
    CHECK(server.server().stats().payload_buffers == 2);
    CHECK(server.server().stats().peak_payload_buffers == 4);

    disk_writes.release();
    CHECK(peer.expect() == Message{Success{revision}});
    peer.expect_file("a", bytes);
    expect_nothing_left(server);
}

void a_stalled_receiver_stops_at_two_buffers(std::size_t size) {
    constexpr std::size_t buffer = 10'000;
    auto limits = small_limits();
    limits.buffer_size = buffer;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    const auto bytes = pattern(size, 2);
    Raw(server, "alice").upload("a", bytes);

    const int socket = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int window = 16 * 1024;
    CHECK(setsockopt(socket, SOL_SOCKET, SO_RCVBUF, &window, sizeof window) == 0);
    server.connect_with(socket);
    Raw peer(socket);
    peer.login("alice");
    const auto& traffic = rig.wire.last();
    const auto info = peer.ask(Download{"a"});
    CHECK(std::holds_alternative<FileInfo>(info));
    const auto operation = dispatch.latest();
    const std::uint64_t sent_before = frame(Success{}).size() + frame(info).size();
    const std::uint64_t read_before = disk_bytes_read;

    // Bytes that left the store and not yet the server, by a pair of reads that agree.
    std::uint64_t others = 0;
    const auto held = [&] {
        while (true) {
            const std::uint64_t read = disk_bytes_read;
            const std::uint64_t sent = traffic.out;
            if (read == disk_bytes_read) {
                return read - read_before - others - (sent - sent_before);
            }
        }
    };
    // The kernel can take more long after it seemed full, for example when it delayed an
    // acknowledgement. The server then refills its buffers, and must still have only two.
    const auto refilled = [&](const ServerStats&) {
        const auto bytes_held = held();
        CHECK(bytes_held <= 2 * buffer);
        return bytes_held > buffer && dispatch.taken(operation) == dispatch.accepted(operation);
    };
    peer.write(frame(Ready{}));
    server.await(refilled);
    work_as_client(server, "bob");
    others = 2 * 2'500; // Read once by the client and once by the store.
    server.await(refilled);
    CHECK(disk_bytes_read - read_before - others < size / 2);
    CHECK(server.server().stats().payload_buffers == 2);

    // Stop in the middle of a refill. Everything else leaves, and nothing more is read.
    dispatch.withhold(operation);
    const auto start = peer.take(traffic.out - sent_before);
    dispatch.await_withheld();
    server.await([&](const ServerStats&) { return held() == buffer; });
    CHECK(server.server().stats().payload_buffers == 2);
    dispatch.deliver();
    server.await(refilled);

    CHECK(start + peer.take(size - start.size()) == bytes);
    CHECK(peer.take(32) == digest_of(bytes));
    flush(peer);
    CHECK(server.server().stats().peak_payload_buffers == 4);
    expect_nothing_left(server);
}

// 012, and the disconnect cases of 011 and 016

// Every slot is taken and every transfer has a job inside a disk call when its client goes.
void disconnects_never_exceed_the_buffer_limit() {
    constexpr std::size_t slots = 4;
    auto limits = small_limits();
    limits.transfers = slots;
    limits.workers = 2 * (slots + 1); // One of the user's own stays free for the requests.
    Rig rig(Setup{limits});
    auto& server = rig.server;
    Raw other(server, "alice");
    const auto stored = pattern(5'000, 3);
    other.upload("stored", stored);

    const auto fill = [&] {
        std::vector<std::unique_ptr<Raw>> peers;
        for (std::size_t i = 0; i < slots; ++i) {
            peers.push_back(std::make_unique<Raw>(server, "alice"));
            if (i % 2 == 0) {
                (void)peers.back()->start_upload("new" + std::to_string(i), 5'000);
            } else {
                CHECK(std::holds_alternative<FileInfo>(peers.back()->ask(Download{"stored"})));
            }
        }
        CHECK(other.ask(Upload{"extra", 1}) == error("SERVER_BUSY"));
        CHECK(other.ask(Download{"stored"}) == error("SERVER_BUSY"));
        return peers;
    };
    for (int round = 0; round < 10; ++round) {
        auto peers = fill();
        disk_writes.hold("");
        disk_reads.hold("");
        for (std::size_t i = 0; i < slots; ++i) {
            // Not enough to fill the second buffer, which would hide the disconnect until later.
            peers[i]->write(i % 2 == 0 ? pattern(1'500, 4) : frame(Ready{}));
        }
        disk_writes.await(2);
        disk_reads.await(2);
        for (auto& peer : peers) {
            round % 2 == 0 ? peer->close() : peer->reset();
        }
        server.await([](const ServerStats& now) { return now.connections == 1; });
        // The jobs still own their buffers, so nobody else gets a slot.
        CHECK(server.server().stats().transfers == slots);
        CHECK(server.server().stats().payload_buffers == 2 * slots);
        CHECK(other.ask(Upload{"extra", 1}) == error("SERVER_BUSY"));
        CHECK(other.ask(Download{"stored"}) == error("SERVER_BUSY"));
        disk_writes.release();
        disk_reads.release();
        expect_nothing_left(server);
        // Each slot came back once: filling them works again, and one more is refused.
    }
    fill().clear();
    expect_nothing_left(server);
    CHECK(server.server().stats().peak_payload_buffers == 2 * slots);
    other.expect_file("stored", stored);
}

// 014 and 015

// One worker is held, a second job fills the queue and a third transfer is deferred. The
// only thing that happens afterwards is that the worker takes the second job.
void a_deferred_transfer_resumes_without_traffic() {
    auto limits = small_limits();
    limits.workers = 1;
    limits.queued_jobs = 1;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    Raw holder(server, "held");
    Raw second(server, "alice");
    const auto& second_traffic = rig.wire.last();
    Raw third(server, "bob"); // Another user, so that only the full queue can hold it back.
    const auto& third_traffic = rig.wire.last();
    const auto second_bytes = pattern(2'500, 5);
    const auto third_bytes = pattern(700, 6);
    const auto second_revision = second.start_upload("second", second_bytes.size());
    const auto second_job = dispatch.latest();
    const auto third_revision = third.start_upload("third", third_bytes.size());
    const auto third_job = dispatch.latest();

    test::held_storage.close();
    holder.write(frame(List{}));
    test::held_storage.await_arrivals(1);
    const auto held_job = dispatch.latest();
    const std::uint64_t second_before = second_traffic.in;
    const std::uint64_t third_before = third_traffic.in;
    second.write(second_bytes + digest_of(second_bytes));
    dispatch.await_accepted(second_job, 3);
    third.write(third_bytes + digest_of(third_bytes));
    dispatch.await_refused(third_job, 1);
    rig.await_in(second_traffic, second_before + 2'000);
    rig.await_in(third_traffic, third_before + third_bytes.size() + 32);

    // The worker publishes the held job and stops before it takes the next one, until the
    // loop has handled that result and found the queue still full.
    after_signal.close();
    hold_after_signal = true;
    disk_writes.hold(second_bytes.substr(0, 1000));
    const int refused = dispatch.refused(third_job);
    test::held_storage.open();
    after_signal.await_arrivals(1);
    CHECK(std::holds_alternative<ListResult>(holder.expect()));
    CHECK(dispatch.taken(held_job) == 2);
    dispatch.await_refused(third_job, refused + 2);
    CHECK(dispatch.accepted(third_job) == 2);
    const std::uint64_t traffic = second_traffic.in + third_traffic.in;
    after_signal.open();
    disk_writes.await();
    dispatch.await_accepted(third_job, 3);
    CHECK(dispatch.taken(second_job) == 2); // Its write is still held.
    CHECK(second_traffic.in + third_traffic.in == traffic);

    disk_writes.release();
    CHECK(third.expect() == Message{Success{third_revision}});
    CHECK(second.expect() == Message{Success{second_revision}});
    second.expect_file("second", second_bytes);
    third.expect_file("third", third_bytes);
    expect_nothing_left(server);
}

// 016

// The queue is empty and the other workers are idle, but the only completion slot belongs to a
// result the loop has not handled. Its client leaving changes nothing.
void an_unhandled_result_defers_the_next_job(bool disconnect) {
    auto limits = small_limits();
    limits.completions = 1;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    Raw first(server, "alice"), second(server, "alice");
    const auto bytes = pattern(900, 7);
    const auto first_revision = first.start_upload("first", bytes.size());
    const auto first_job = dispatch.latest();
    const auto second_revision = second.start_upload("second", bytes.size());
    const auto second_job = dispatch.latest();

    dispatch.withhold(first_job);
    first.write(bytes);
    dispatch.await_withheld();
    second.write(bytes + digest_of(bytes));
    dispatch.await_refused(second_job, 1);
    if (disconnect) {
        first.close();
        server.await([](const ServerStats& now) { return now.connections == 1; });
    }
    // Any event makes the loop try again.
    const int refused = dispatch.refused(second_job);
    Raw visitor(server.connect());
    dispatch.await_refused(second_job, refused + 1);
    CHECK(dispatch.accepted(second_job) == 2);
    CHECK(server.server().stats().payload_buffers == 4);

    dispatch.deliver();
    CHECK(second.expect() == Message{Success{second_revision}});
    if (!disconnect) {
        first.write(digest_of(bytes));
        CHECK(first.expect() == Message{Success{first_revision}});
    }
    second.expect_file("second", bytes);
    expect_nothing_left(server);
}

// 024

// One user's transfers stand in the disk on every worker that user can have.
void one_users_slow_disk_leaves_the_others_alone() {
    auto limits = small_limits();
    limits.revocation_sweep = 20ms;
    limits.login_timeout = 2s;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    Raw idle(server, "carol");
    std::vector<std::unique_ptr<Raw>> peers;
    for (int i = 0; i < 6; ++i) {
        peers.push_back(std::make_unique<Raw>(server, "alice"));
        (void)peers.back()->start_upload("a" + std::to_string(i), 2'000);
    }
    disk_writes.hold("alice");
    for (auto& peer : peers) {
        peer->write("alice" + std::string(1'995, 'x'));
    }
    disk_writes.await(2);
    work_as_client(server, "bob"); // Logs in, uploads and downloads.
    flush_as(server, "bob");
    server.identities.revoke("carol");
    CHECK(idle.ended());
    CHECK(server.server().stats().transfers == 6); // Nothing of alice's moved meanwhile.

    // Without any more traffic from the clients, the rest follows as jobs finish.
    disk_writes.release();
    for (auto& peer : peers) {
        peer->write(digest_of("alice" + std::string(1'995, 'x')));
        CHECK(std::holds_alternative<Success>(peer->expect()));
    }
    expect_nothing_left(server);
}

// Two users keep every storage worker in the disk. That is beyond the protection between
// users, but logins and revocations have a thread of their own.
void a_stuck_disk_spares_logins_and_revocations() {
    auto limits = small_limits();
    limits.revocation_sweep = 20ms;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    Raw idle(server, "carol");
    std::vector<std::unique_ptr<Raw>> peers;
    for (const auto* user : {"alice", "alice", "bob", "bob"}) {
        peers.push_back(std::make_unique<Raw>(server, user));
        (void)peers.back()->start_upload("a" + std::to_string(peers.size()), 2'000);
    }
    disk_writes.hold("stuck");
    for (auto& peer : peers) {
        peer->write("stuck" + std::string(1'000, 'x'));
    }
    disk_writes.await(4);
    Raw visitor(server, "dave");
    visitor.write(frame(List{}));
    CHECK(visitor.silent()); // Every storage worker is taken.
    server.identities.revoke("carol");
    CHECK(idle.ended());
    disk_writes.release();
    CHECK(visitor.expect() == Message{ListResult{}});
}

// Jobs that wait for their user's share run in order, and never once they were cancelled.
void held_back_jobs_keep_their_order() {
    auto limits = small_limits();
    limits.workers = 2; // One for each user.
    Rig rig(Setup{limits});
    auto& server = rig.server;
    const auto bytes = pattern(900, 21);
    std::vector<std::unique_ptr<Raw>> peers;
    std::vector<JobId> jobs;
    for (int i = 0; i < 4; ++i) {
        peers.push_back(std::make_unique<Raw>(server, "alice"));
        (void)peers.back()->start_upload("a" + std::to_string(i), bytes.size());
        jobs.push_back(dispatch.latest());
    }
    disk_writes.hold(bytes);
    peers[0]->write(bytes + digest_of(bytes));
    disk_writes.await();
    for (std::size_t i = 1; i < 4; ++i) {
        peers[i]->write(i == 2 ? bytes : bytes + digest_of(bytes));
        flush_as(server, "bob"); // The loop has seen it.
        CHECK(dispatch.accepted(jobs[i]) == 2 && dispatch.refused(jobs[i]) == 0);
    }
    peers[2]->close(); // Its write never runs, only its cleanup.
    flush_as(server, "bob");
    const auto before = dispatch.order().size();
    disk_writes.release();
    for (const std::size_t i : {0u, 1u, 3u}) {
        CHECK(std::holds_alternative<Success>(peers[i]->expect()));
    }
    expect_nothing_left(server);
    const auto order = dispatch.order();
    std::vector<std::uint64_t> alice(order.begin() + static_cast<std::ptrdiff_t>(before),
                                     order.end());
    std::erase_if(alice, [&](std::uint64_t operation) {
        return std::ranges::none_of(jobs,
                                    [&](const JobId& id) { return id.operation == operation; });
    });
    const auto op = [&](std::size_t i) { return jobs[i].operation; };
    // The writes, then the cleanup and what followed each write.
    CHECK((alice == std::vector{op(1), op(3), op(2), op(0), op(1), op(3)}));
}

// A client that left still occupies its user's share until the disk lets go.
void a_disconnect_does_not_free_the_share() {
    auto limits = small_limits();
    limits.workers = 2;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    const auto bytes = pattern(900, 22);
    auto gone = std::make_unique<Raw>(server, "alice");
    (void)gone->start_upload("a", 5'000);
    disk_writes.hold(bytes);
    gone->write(bytes + bytes);
    disk_writes.await();
    gone.reset();
    server.await([](const ServerStats& now) { return now.connections == 0; });
    Raw again(server, "alice");
    again.write(frame(List{}));
    flush_as(server, "bob");
    CHECK(again.silent());
    CHECK(server.server().stats().transfers == 1);
    disk_writes.release();
    CHECK(again.expect() == Message{ListResult{}});
    expect_nothing_left(server);
    again.upload("a", bytes); // The share came back, exactly once.
    again.expect_file("a", bytes);
}

void a_slow_job_is_reported_once() {
    std::mutex mutex;
    std::vector<std::string> lines;
    auto limits = small_limits();
    limits.slow_job = 100ms;
    Setup setup{limits};
    setup.log = [&](std::string_view line) {
        const std::lock_guard lock(mutex);
        lines.emplace_back(line);
    };
    Rig rig(std::move(setup));
    auto& server = rig.server;
    Raw peer(server, "alice");
    const auto bytes = pattern(900, 23);
    const auto revision = peer.start_upload("a", bytes.size());
    disk_writes.hold(bytes);
    peer.write(bytes + digest_of(bytes));
    disk_writes.await();
    std::this_thread::sleep_for(400ms);
    {
        const std::lock_guard lock(mutex);
        CHECK(lines == std::vector<std::string>{"storage job: still running after 1 s"});
    }
    disk_writes.release();
    CHECK(peer.expect() == Message{Success{revision}});
}

// 017

enum class Late { login, check, list, upload_admission, download_admission, write, publish, read };

// A leaves while a worker is busy for it. B gets A's descriptor number and is in the middle
// of an upload of its own when A's result arrives.
void a_late_result_misses_the_next_owner_of_the_descriptor(Late kind) {
    Gate publishing;
    std::atomic<bool> hold_publish = false;
    Setup setup{small_limits()};
    setup.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced && hold_publish) {
            publishing.pass();
        }
    };
    Rig rig(std::move(setup));
    auto& server = rig.server;
    const auto bytes = pattern(3'500, 8);
    Raw bystander(server, "held");
    std::vector<FileInfo> expected{{"stored", bytes.size(), bystander.upload("stored", bytes)}};

    const int next =
        ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); // Before A's, to stay out of the way.
    CHECK(next >= 0);
    auto a = std::make_unique<Raw>(server.connect());
    if (kind != Late::login) {
        a->login("held");
    }
    std::function<void()> release = [&] { test::held_storage.open(); };
    switch (kind) {
    case Late::login:
        server.identities.login.close();
        a->write(frame(Auth{"token-held"}));
        server.identities.login.await_arrivals(1);
        release = [&] { server.identities.login.open(); };
        break;
    case Late::check:
        server.identities.admission.close();
        a->write(frame(List{}));
        server.identities.admission.await_arrivals(1);
        release = [&] { server.identities.admission.open(); };
        break;
    case Late::list:
    case Late::upload_admission:
    case Late::download_admission:
        test::held_storage.close();
        a->write(frame(kind == Late::list               ? Message{List{}}
                       : kind == Late::upload_admission ? Message{Upload{"new", 3}}
                                                        : Message{Download{"stored"}}));
        test::held_storage.await_arrivals(1);
        break;
    case Late::write:
        (void)a->start_upload("new", bytes.size());
        disk_writes.hold(bytes.substr(0, 1000));
        a->write(bytes.substr(0, 1500));
        disk_writes.await();
        release = [] { disk_writes.release(); };
        break;
    case Late::publish:
        expected.insert(expected.begin(),
                        {"new", bytes.size(), a->start_upload("new", bytes.size())});
        publishing.close();
        hold_publish = true;
        a->write(bytes + digest_of(bytes));
        publishing.await_arrivals(1);
        hold_publish = false;
        release = [&] { publishing.open(); };
        break;
    case Late::read:
        disk_reads.hold(bytes.substr(0, 1000));
        a->start_download("stored");
        disk_reads.await();
        release = [] { disk_reads.release(); };
        break;
    }
    const auto late = dispatch.latest();
    const int taken = dispatch.taken(late);
    const int descriptor = rig.wire.last().socket;

    a.reset();
    server.await([](const ServerStats& now) { return now.connections == 1; });
    // Occupy every lower number, so that accept has to choose A's.
    std::vector<int> fillers;
    while (true) {
        const int filler = ::fcntl(next, F_DUPFD_CLOEXEC, 0);
        CHECK(filler >= 0 && filler <= descriptor);
        if (filler == descriptor) {
            ::close(filler);
            break;
        }
        fillers.push_back(filler);
    }
    server.connect_with(next);
    Raw b(next);
    server.await([](const ServerStats& now) { return now.connections == 2; });
    CHECK(rig.wire.last().socket == descriptor);
    CHECK(dispatch.taken(late) == taken); // A's job is still running.

    if (kind == Late::login || kind == Late::check) { // Another login would have to wait.
        release();
        dispatch.await_taken(late, taken + 1);
        flush(bystander);
        b.write(frame(List{})); // Nothing of A's opened B's session.
        CHECK(b.ended());
    } else {
        b.login("bob");
        const auto own = pattern(2'700, 9);
        const auto revision = b.start_upload("new", own.size());
        b.write(own.substr(0, 1'200));
        release();
        dispatch.await_taken(late, taken + 1);
        server.await([](const ServerStats& now) { return now.transfers == 1; });
        flush(bystander);
        b.write(own.substr(1'200) + digest_of(own));
        CHECK(b.expect() == Message{Success{revision}}); // The first thing B hears.
        b.expect_listed({{"new", own.size(), revision}});
        b.expect_file("new", own);
    }
    bystander.expect_listed(expected);
    for (const auto& entry : expected) {
        bystander.expect_file(entry.filename, bytes);
    }
    expect_nothing_left(server);
    for (const int filler : fillers) {
        ::close(filler);
    }
}

// The server never produces such a result, because a connection has one operation at a time
// and it lives until its result is handled. So the tests forge them, between the workers and
// the loop.
void mismatched_results_leave_the_operation_alone() {
    Rig rig(Setup{small_limits()});
    auto& server = rig.server;
    Raw other(server, "alice");
    const auto other_job = dispatch.latest();
    Raw peer(server, "alice");
    const auto ended_job = dispatch.latest();
    const auto bytes = pattern(3'500, 10);
    const auto revision = peer.start_upload("a", bytes.size());
    const auto current = dispatch.latest();
    CHECK(current.connection == ended_job.connection && current.operation != ended_job.operation);

    const auto forge_all = [&] {
        dispatch.forge(ended_job);
        dispatch.forge({current.connection, current.operation + 1'000'000});
        dispatch.forge({other_job.connection, current.operation});
        flush(other);
        const auto now = server.server().stats();
        CHECK(now.connections == 2 && now.transfers == 1 && now.payload_buffers == 2);
    };
    forge_all(); // Without a job,
    disk_writes.hold(bytes.substr(0, 1000));
    peer.write(bytes.substr(0, 1'500));
    disk_writes.await();
    forge_all(); // and while one is running.
    disk_writes.release();
    peer.write(bytes.substr(1'500) + digest_of(bytes));
    CHECK(peer.expect() == Message{Success{revision}});
    peer.expect_file("a", bytes);
    expect_nothing_left(server);
}

// Cancelled uploads and their successors under the same name

void a_late_admission_spares_the_new_upload() {
    Rig rig(Setup{small_limits()});
    auto& server = rig.server;
    Raw cancelled(server, "held"), fresh(server, "held");
    test::held_storage.close();
    cancelled.write(frame(Upload{"a", 5}));
    test::held_storage.await_arrivals(1);
    const auto late = dispatch.latest();
    cancelled.close();
    server.await([](const ServerStats& now) { return now.connections == 1; });

    test::held_storage.hold_only_waiting();
    const auto bytes = pattern(2'500, 11);
    const auto revision = fresh.start_upload("a", bytes.size());
    fresh.write(bytes.substr(0, 1'500));
    test::held_storage.open();
    dispatch.await_taken(late, 2);
    server.await([](const ServerStats& now) { return now.transfers == 1; });
    fresh.write(bytes.substr(1'500) + digest_of(bytes));
    CHECK(fresh.expect() == Message{Success{revision}});
    fresh.expect_listed({{"a", bytes.size(), revision}});
    fresh.expect_file("a", bytes);
    expect_nothing_left(server);
}

void a_late_cleanup_spares_the_new_upload() {
    Rig rig(Setup{small_limits()});
    auto& server = rig.server;
    Raw cancelled(server, "alice"), fresh(server, "alice");
    const auto old_bytes = pattern(2'500, 12);
    (void)cancelled.start_upload("a", old_bytes.size());
    const auto late = dispatch.latest();
    disk_writes.hold(old_bytes.substr(0, 1000));
    cancelled.write(old_bytes.substr(0, 1'500));
    disk_writes.await();
    cancelled.close();
    server.await([](const ServerStats& now) { return now.connections == 1; });
    CHECK(fresh.ask(Upload{"a", 1}) == error("NAME_BUSY"));

    // The write has finished, but the loop does not know yet.
    dispatch.withhold(late);
    disk_writes.release();
    dispatch.await_withheld();
    CHECK(fresh.ask(Upload{"a", 1}) == error("NAME_BUSY"));

    // Now the cleanup has freed the name, and again the loop does not know yet.
    dispatch.deliver(true);
    dispatch.await_withheld();
    const auto bytes = pattern(1'700, 13);
    const auto revision = fresh.start_upload("a", bytes.size());
    fresh.write(bytes + digest_of(bytes));
    CHECK(fresh.expect() == Message{Success{revision}});
    CHECK(server.server().stats().transfers == 1);
    dispatch.deliver();
    expect_nothing_left(server);
    fresh.expect_listed({{"a", bytes.size(), revision}});
    fresh.expect_file("a", bytes);
}

// Everything at once

// Many clients mix every operation, leave at random and lose their access at random. The
// size of a file is unique and decides its bytes, so anyone can check what they receive.
class Stress {
public:
    explicit Stress(Rig& rig) : rig_(rig) {}

    // Without revocations the fate of every submission is known.
    void run(int clients, int rounds, bool revoking) {
        ++seed_;
        revoking_ = revoking;
        std::vector<std::jthread> threads;
        for (int i = 0; i < clients; ++i) {
            threads.emplace_back([this, i, rounds] { work(static_cast<unsigned>(i), rounds); });
        }
    }

    // Whether every operation came up often enough. That depends on the timing too.
    bool thorough() {
        std::size_t published = 0;
        for (const auto& [user, revisions] : must_exist_) {
            published += revisions.size();
        }
        return published > 50 && finished_downloads_ > 50 && broken_downloads_ > 10 && refused_ > 0;
    }

    // Every submission that reached the server whole was published, and no other was. Only
    // where a revocation may have come first, either is fine.
    void verify() {
        auto& server = rig_.server;
        std::size_t published = 0;
        for (const auto& user : users) {
            server.identities.restore(user);
            std::set<std::string> seen;
            Raw peer(server, user);
            auto client = server.login(user);
            const auto all = client.list_all();
            for (const auto& entry : std::get<std::vector<FileInfo>>(all)) {
                CHECK(fates_.at(entry.revision_id) != Fate::discarded);
                CHECK(seen.insert(entry.revision_id).second);
                peer.expect_file(entry.filename, content(entry.file_size));
            }
            for (const auto& revision : must_exist_[user]) {
                CHECK(seen.contains(revision));
            }
            published += seen.size();
        }
        CHECK(thorough());
        const auto objects = server.root() / "store" / "objects";
        CHECK(static_cast<std::size_t>(std::distance(fs::directory_iterator(objects), {})) ==
              published + 1); // And "up".
    }

    static std::string content(std::uint64_t size) {
        return pattern(static_cast<std::size_t>(size), static_cast<std::uint32_t>(size));
    }

private:
    // Unknown when a revocation may have ended the upload before all of it arrived.
    enum class Fate { published, discarded, unknown };
    static inline const std::array<std::string, 3> users{"alice", "bob", "carol"};

    std::uint64_t unique_size() { return ++files_ * 7'919 % 40'009; } // Prime, so no size repeats.

    void record(const std::string& user, const std::string& revision, Fate fate) {
        const std::lock_guard lock(mutex_);
        CHECK(fates_.emplace(revision, fate).second);
        if (fate == Fate::published) {
            must_exist_[user].insert(revision);
        }
    }

    // A refusal that the state of the server can explain.
    void expect_refusal(const Message& reply) {
        const auto* refusal = std::get_if<ErrorReply>(&reply);
        CHECK(refusal);
        expect_code(refusal->code);
    }
    void expect_code(const std::string& code) {
        const std::set<std::string> codes{"SERVER_BUSY", "NAME_BUSY", "ALREADY_EXISTS", "NOT_FOUND",
                                          "FORBIDDEN"};
        CHECK(codes.contains(code));
        refused_ += code == "FORBIDDEN" ? 1 : 0;
    }

    void work(unsigned number, int rounds) {
        std::mt19937 random(seed_ * 1'000 + number);
        const auto pick = [&](unsigned count) { return static_cast<unsigned>(random() % count); };
        test::TempDirectory files;
        for (int round = 0; round < rounds;) {
            const auto& user = users[pick(users.size())];
            const bool revoke = pick(12) == 0 && revoking_;
            if (pick(2) == 0) {
                auto client = rig_.server.client();
                if (const auto refusal = client.login("token-" + user)) {
                    CHECK(refusal->from_server);
                    expect_code(refusal->code);
                    continue;
                }
                ++round; // Refused logins do not count. Whoever revoked the user restores it.
                if (revoke) {
                    rig_.server.identities.revoke(user);
                }
                for (int i = 0; i < 3 && client.ready(); ++i) {
                    use_client(client, user, files.path(), "f" + std::to_string(pick(200)),
                               pick(5));
                }
            } else {
                Raw peer(rig_.server.connect());
                const auto reply = peer.try_ask(Auth{"token-" + user});
                CHECK(reply.has_value());
                if (*reply != Message{Success{}}) {
                    expect_refusal(*reply);
                    continue;
                }
                ++round;
                if (revoke) {
                    rig_.server.identities.revoke(user);
                }
                misbehave(peer, user, "f" + std::to_string(pick(200)), pick(8), pick);
                if (pick(2) == 0) {
                    peer.reset();
                }
            }
            if (revoke) {
                rig_.server.identities.restore(user);
            }
        }
    }

    void use_client(Client& client, const std::string& user, const fs::path& files,
                    const std::string& name, unsigned action) {
        if (action == 0) {
            const auto page = client.list_page();
            if (const auto* failure = std::get_if<ClientError>(&page)) {
                failure->from_server ? expect_code(failure->code)
                                     : CHECK(failure->code == "connection_lost");
            }
        } else if (action <= 2) {
            const auto size = unique_size();
            std::ofstream(files / "source", std::ios::binary | std::ios::trunc) << content(size);
            const auto outcome = client.upload(files / "source", name);
            if (outcome.kind == UploadOutcome::published) {
                record(user, outcome.revision_id, Fate::published);
            } else if (outcome.kind == UploadOutcome::rejected) {
                expect_code(outcome.code);
            } else if (CHECK(revoking_); !outcome.revision_id.empty()) { // A revocation ended it.
                record(user, outcome.revision_id,
                       outcome.kind == UploadOutcome::unknown ? Fate::unknown : Fate::discarded);
            }
        } else {
            fs::remove(files / "copy");
            const auto outcome = client.download(name, files / "copy");
            if (outcome.kind == DownloadOutcome::saved) {
                std::ifstream copy(files / "copy", std::ios::binary);
                CHECK(std::string(std::istreambuf_iterator<char>(copy), {}) ==
                      content(outcome.info->file_size));
                ++finished_downloads_;
            } else if (outcome.kind == DownloadOutcome::rejected) {
                expect_code(outcome.code);
            } else {
                CHECK(outcome.kind == DownloadOutcome::failed);
            }
        }
    }

    // One exchange that ends early in one way or another.
    template <class Pick>
    void misbehave(Raw& peer, const std::string& user, const std::string& name, unsigned action,
                   const Pick& pick) {
        if (action == 0) { // Leave before the reply.
            const Message requests[] = {Upload{name, 10}, Download{name}, List{}};
            (void)peer.try_write(frame(requests[pick(3)]));
            return;
        }
        if (action <= 4) {
            const auto size = unique_size();
            const auto reply = peer.try_ask(Upload{name, size});
            if (!reply) {
                return;
            }
            const auto* ready = std::get_if<Ready>(&*reply);
            if (!ready) {
                expect_refusal(*reply);
                return;
            }
            const auto body = content(size) + digest_of(content(size));
            if (action <= 2) { // Stop anywhere before the end.
                record(user, *ready->revision_id, Fate::discarded);
                (void)peer.try_write(
                    std::string_view(body).substr(0, pick(static_cast<unsigned>(body.size()))));
            } else if (action == 3) { // Leave without the reply.
                record(user, *ready->revision_id, revoking_ ? Fate::unknown : Fate::published);
                (void)peer.try_write(body);
                peer.close();
            } else {
                record(user, *ready->revision_id, Fate::discarded);
                (void)peer.try_write(content(size) + digest_of("other"));
                CHECK(peer.ended());
            }
            return;
        }
        const auto reply = peer.try_ask(Download{name});
        if (!reply) {
            return;
        }
        const auto* info = std::get_if<FileInfo>(&*reply);
        if (!info) {
            expect_refusal(*reply);
            return;
        }
        if (action == 5) {
            const auto cancelled = peer.try_ask(Cancel{});
            CHECK(!cancelled || *cancelled == Message{Success{}});
        } else {
            const auto bytes = content(info->file_size);
            (void)peer.try_write(frame(Ready{}));
            const auto part = pick(static_cast<unsigned>(bytes.size()) + 1);
            if (const auto taken = peer.try_take(part)) {
                CHECK(*taken == bytes.substr(0, part));
                ++broken_downloads_;
            }
        }
    }

    Rig& rig_;
    unsigned seed_ = 0; // Of the current run.
    bool revoking_ = false;
    std::atomic<std::uint64_t> files_ = 0;
    std::atomic<int> finished_downloads_ = 0, broken_downloads_ = 0, refused_ = 0;
    std::mutex mutex_;
    std::map<std::string, Fate> fates_; // By revision ID.
    std::map<std::string, std::set<std::string>> must_exist_;
};

std::ptrdiff_t open_descriptors() {
    return std::distance(fs::directory_iterator("/proc/self/fd"), {});
}

void everything_at_once() {
    Limits limits;
    limits.buffer_size = 4'096;
    limits.transfers = 8;
    limits.workers = 4;
    limits.queued_jobs = 2;
    limits.completions = 5;
    limits.revocation_sweep = 5ms;
    Rig rig(Setup{limits});
    auto& server = rig.server;
    const auto no_connections = [](const ServerStats& now) { return now.connections == 0; };
    Raw(server, "warm").upload("up", "x"); // Whatever is opened only once is open now.
    server.await(no_connections);
    server.await_idle();
    dispatch.await_no_jobs();
    const auto descriptors = open_descriptors();

    Stress stress(rig);
    stress.run(16, 100, false);
    for (int run = 0; run < 3 && !stress.thorough(); ++run) {
        stress.run(16, 200, true);
    }
    server.await(no_connections);
    expect_nothing_left(server);
    dispatch.await_no_jobs();
    CHECK(open_descriptors() == descriptors);
    CHECK(server.server().stats().peak_payload_buffers == 2 * limits.transfers);
    stress.verify();
}

} // namespace

int main() {
    a_stalled_write_stops_at_two_buffers();
    for (const std::size_t size : {3'000'000u, 3'000'017u, 2'999'999u}) {
        a_stalled_receiver_stops_at_two_buffers(size);
    }
    disconnects_never_exceed_the_buffer_limit();

    a_deferred_transfer_resumes_without_traffic();
    for (const bool disconnect : {false, true}) {
        an_unhandled_result_defers_the_next_job(disconnect);
    }

    for (const auto kind : {Late::login, Late::check, Late::list, Late::upload_admission,
                            Late::download_admission, Late::write, Late::publish, Late::read}) {
        a_late_result_misses_the_next_owner_of_the_descriptor(kind);
    }
    one_users_slow_disk_leaves_the_others_alone();
    a_stuck_disk_spares_logins_and_revocations();
    held_back_jobs_keep_their_order();
    a_disconnect_does_not_free_the_share();
    a_slow_job_is_reported_once();
    mismatched_results_leave_the_operation_alone();

    a_late_admission_spares_the_new_upload();
    a_late_cleanup_spares_the_new_upload();

    everything_at_once();
}
