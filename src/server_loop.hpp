#pragma once

#include <tcli/conversation.hpp>
#include <tcli/server.hpp>
#include <tcli/workers.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <unistd.h>

// Private to the server. server.cpp runs the event loop, server_session.cpp moves the bytes
// of a connection and server_transfer.cpp runs the jobs behind its requests.
namespace tcli {

struct Server::Loop {
    using Clock = std::chrono::steady_clock;

    class Descriptor {
    public:
        explicit Descriptor(int fd) : fd_(fd) {}
        ~Descriptor() { close(); }
        Descriptor(const Descriptor&) = delete;
        Descriptor& operator=(const Descriptor&) = delete;

        [[nodiscard]] int get() const { return fd_; }
        void close() {
            if (fd_ >= 0) {
                ::close(std::exchange(fd_, -1));
            }
        }

    private:
        int fd_;
    };

    struct Counters {
        std::atomic<std::size_t> connections = 0;
        std::atomic<std::size_t> transfers = 0;
        std::atomic<std::size_t> buffers = 0;
        std::atomic<std::size_t> peak_buffers = 0;
    };

    // One payload buffer, counted while it is allocated. Throws std::bad_alloc.
    class Buffer {
    public:
        Buffer(Counters& counters, std::size_t size);
        Buffer(Buffer&& other) noexcept
            : counters_(other.counters_), bytes_(std::move(other.bytes_)), size_(other.size_),
              filled_(other.filled_), drained_(other.drained_) {}
        Buffer& operator=(Buffer&&) = delete;
        ~Buffer();

        [[nodiscard]] std::span<std::byte> space() const { return {bytes_.get() + filled_, size_ - filled_}; }
        [[nodiscard]] std::span<const std::byte> content() const {
            return {bytes_.get() + drained_, filled_ - drained_};
        }
        void fill(std::size_t count) { filled_ += count; }
        void drain(std::size_t count) { drained_ += count; }
        void clear() { filled_ = drained_ = 0; }

    private:
        Counters* counters_;
        std::unique_ptr<std::byte[]> bytes_;
        std::size_t size_;
        std::size_t filled_ = 0;
        std::size_t drained_ = 0;
    };

    // An admitted upload or download. It holds a slot until its operation is erased. While a
    // job runs, the job owns one buffer and the staged upload or stored object.
    struct Transfer {
        std::optional<StagedUpload> staged;
        std::optional<StoredObject> object;
        std::vector<Buffer> spare;
        std::optional<Buffer> active; // The one the socket is filling or sending.
        std::deque<Buffer> full;      // Waiting for the disk in an upload, the socket in a download.
        std::string revision_id;
        Digest digest{};
        std::uint64_t unread = 0;       // Download bytes the store has not been asked for.
        bool complete = false;          // The whole upload arrived, so it no longer needs a client.
        bool releasing = false;         // Only the release is left.
        std::optional<Message> farewell; // Reply once everything is released.
    };

    // What a job borrowed from its transfer and hands back.
    struct Written {
        StagedUpload staged;
        Buffer buffer;
        std::optional<StoreError> error;
    };
    struct ReadBack {
        std::optional<StoredObject> object; // Empty after the last read.
        Buffer buffer;
        bool ok;
    };

    // Everything behind one request. At most one job at a time, deferred or running.
    struct Operation {
        using Handler = void (Loop::*)(Operation&, Completion&);
        enum class Job { none, deferred, running };

        JobId id;
        Job job = Job::none;
        std::optional<Work> deferred;
        Handler handler = nullptr;
        std::string refusal;                // For a request that only awaits its ERROR.
        std::unique_ptr<Transfer> transfer; // Only for a transfer that got a slot.
    };

    enum class Wait { login, idle, client, server };

    struct Connection {
        Connection(std::uint64_t number, std::unique_ptr<Transport> stream, const Limits& limits);

        std::uint64_t id;
        std::unique_ptr<Transport> transport;
        Conversation conversation;
        Decoder decoder;
        std::string user; // Empty before login.
        std::uint64_t operation = 0;
        std::string output; // One control frame, or the digest that ends a download.
        std::size_t sent = 0;
        bool handshaken = false;
        bool logged_in = false;
        bool last_reply = false; // Close once the output is written.
        bool broken = false;     // Close now.
        bool progressed = false; // The client moved part of an exchange since the last look.
        std::uint32_t watched = 0;
        Wait wait = Wait::login;
        Clock::time_point deadline;
    };

    Loop(int listening_socket, TransportFactory factory, Identities& users, Store& files, Limits limit);

    // server.cpp
    void run();
    [[nodiscard]] int timeout() const;
    void update_accepting();
    void accept_connections();
    void begin_stop();
    void expire(Clock::time_point now);
    void watch(Connection& connection, std::uint32_t events);
    void close(Connection& connection); // The reference dangles afterwards.
    Connection* find_connection(std::uint64_t id);

    // server_session.cpp. drive may close the connection, so do not use it afterwards.
    void drive(Connection& connection);
    std::optional<std::uint32_t> step(Connection& connection);
    std::uint32_t blocked(Connection& connection, IoStatus status);
    std::uint32_t expect_silence(Connection& connection);
    std::optional<std::uint32_t> write_output(Connection& connection);
    std::optional<std::uint32_t> read_frame(Connection& connection);
    std::optional<std::uint32_t> read_body(Connection& connection);
    std::optional<std::uint32_t> write_body(Connection& connection);
    void handle(Connection& connection, Message& message);
    void reply(Connection& connection, const Message& message);
    void forbid(Connection& connection);
    void set_deadline(Connection& connection);
    [[nodiscard]] Wait waits_for(const Connection& connection) const;

    // server_transfer.cpp. A handler may close the connection and erase the operation.
    void finish_jobs();
    void retry_deferred();
    void submit(Operation& operation, Work work, Operation::Handler handler);
    Operation& begin_operation(Connection& connection);
    void end_operation(Operation& operation);
    void abandon_operation(Operation& operation); // Its connection is gone.
    [[nodiscard]] Operation* operation_of(const Connection& connection) const;
    Connection* owner_of(const Operation& operation);

    void log_in(Connection& connection, std::string token);
    void refuse(Connection& connection, std::string_view code);
    void list(Connection& connection, List request);
    void admit(Connection& connection, Upload request);
    void admit(Connection& connection, Download request);
    void sweep();

    void logged_in(Operation& operation, Completion& done);
    void checked(Operation& operation, Completion& done);
    void listed(Operation& operation, Completion& done);
    void upload_admitted(Operation& operation, Completion& done);
    void download_admitted(Operation& operation, Completion& done);
    void swept(Operation& operation, Completion& done);
    void wrote(Operation& operation, Completion& done);
    void published(Operation& operation, Completion& done);
    void read(Operation& operation, Completion& done);
    void released(Operation& operation, Completion& done);

    template <class T, class Request>
    void admit_transfer(Connection& connection, Request request, Operation::Handler handler);
    template <class T>
    Connection* settle_admission(Operation& operation, Completion& done, std::optional<T>& resource);
    void offer(Operation& operation, Connection& connection, const Message& message);
    void store_next(Operation& operation);
    void read_ahead(Operation& operation);
    void release(Operation& operation);
    void finish_release(Operation& operation);
    void fail_transfer(Operation& operation);

    Counters counters; // First, because buffers count themselves out when they are destroyed.
    Descriptor listener;
    Descriptor stop_event;
    Descriptor epoll;
    TransportFactory transports;
    Identities& identities;
    Store& store;
    const Limits limits;
    Workers workers;

    std::uint64_t next_id; // Shared by connections and operations, and never reused.
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
    std::unordered_map<std::uint64_t, std::unique_ptr<Operation>> operations;
    std::deque<std::uint64_t> deferred; // Operations whose job was refused, oldest first.
    std::vector<std::uint64_t> runnable; // Connections that used up their turn.
    std::vector<std::byte> scratch;      // Control input. V1 never leaves any of it over.

    bool stopping = false;
    bool listening = false;
    bool sweeping = false;
    Clock::time_point accept_after{};
    Clock::time_point next_sweep;
    Clock::time_point next_expiry = Clock::time_point::max(); // No deadline is earlier.
};

} // namespace tcli
