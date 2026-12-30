#pragma once

#include <tcli/conversation.hpp>
#include <tcli/file_descriptor.hpp>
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
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// Private to the server. server.cpp runs the event loop, server_session.cpp moves the bytes
// of a connection and server_transfer.cpp runs the jobs behind its requests.
//
// Everything here runs on the loop's thread. Blocking work goes to a worker as a job, and its
// result comes back through finish_jobs to an on_..._done handler. One upload, for example:
//
//   drive -> read_frame -> check          job: check the user
//   on_checked -> start                   takes a slot. Job: reserve the name
//   on_upload_admitted -> offer           sends READY
//   drive -> read_body -> store_next      job: write one buffer, repeated by on_write_done
//   store_next, once all has arrived      job: verify and publish
//   on_publish_done -> reply              sends SUCCESS
namespace tcli {

struct Server::Loop {
    using Clock = std::chrono::steady_clock;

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

        [[nodiscard]] std::span<std::byte> space() const {
            return {bytes_.get() + filled_, size_ - filled_};
        }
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
        std::deque<Buffer> full; // Waiting for the disk in an upload, the socket in a download.
        std::string revision_id;
        Digest digest{};
        std::uint64_t unread = 0; // Download bytes the store has not been asked for.
        bool complete = false;    // The whole upload arrived, so it no longer needs a client.
        bool releasing = false;   // Only the release is left.
        // Sent once everything is released: a reply, or the digest that ends a download.
        std::optional<std::variant<Message, Digest>> farewell;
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

    // Workers, and the jobs that wait for them. One user has at most a share of the workers,
    // so that slow work for one leaves the rest to the others.
    struct Pool {
        Pool(std::size_t threads, std::size_t user_share, const Limits& limits)
            : workers(threads, limits.queued_jobs, limits.completions), share(user_share) {}

        Workers workers;
        const std::size_t share;
        std::unordered_map<std::string, std::size_t> submitted; // By user, never zero.
        std::deque<std::uint64_t> deferred;                     // Operations, oldest first.
    };

    // What a client asked for, or the ERROR for a request that was malformed.
    struct Refusal {
        std::string code;
    };
    using Request = std::variant<Refusal, List, Upload, Download>;

    // Everything behind one request. At most one job at a time, deferred or running.
    struct Operation {
        using Handler = void (Loop::*)(Operation&, Completion&);
        enum class Job { none, deferred, running };

        JobId id;
        Pool* pool = nullptr; // For its next job. Identity jobs come first.
        std::string user;     // Whose share its jobs and its slot count against.
        Job job = Job::none;
        std::optional<Work> deferred;
        Handler handler = nullptr;
        Request request;                    // Until its user was checked.
        std::unique_ptr<Transfer> transfer; // Only for a transfer that got a slot.
    };

    enum class Wait { login, idle, client, server };
    // What a client's window is for. Each starts with a fresh one.
    enum class Stage { none, reply, offer, body };

    struct Connection {
        Connection(std::uint64_t number, std::string peer, std::unique_ptr<Transport> stream,
                   const Limits& limits);

        std::uint64_t id;
        std::string address; // From peer_key.
        std::unique_ptr<Transport> transport;
        Conversation conversation;
        Decoder decoder;
        Identity identity; // Empty before login.
        std::uint64_t operation = 0;
        std::string output; // One control frame, or the digest that ends a download.
        std::size_t sent = 0;
        bool handshaken = false;
        bool logged_in = false;
        bool retiring = false; // Close as soon as the client is owed nothing.
        bool broken = false;   // Close now.
        std::uint32_t watched = 0;
        Wait wait = Wait::login;
        Stage stage = Stage::none;
        std::uint64_t moved = 0;       // File data in this window.
        std::uint64_t transferred = 0; // File data in the latest transfer.
        Clock::duration window_left{}; // While the client waits for the server.
        Clock::time_point deadline;
    };

    Loop(int listening_socket, TransportFactory factory, Identities& users, Store& files,
         Limits limit, Log sink);

    // server.cpp
    void run();
    [[nodiscard]] int timeout() const;
    void update_accepting();
    void accept_connections();
    void add_connection(int socket, const std::string& address);
    void begin_stop();
    void expire(Clock::time_point now);
    void report_timeout(const Connection& connection) const;
    void watch(Connection& connection, std::uint32_t events);
    void close(Connection& connection); // The reference dangles afterwards.
    Connection* find_connection(std::uint64_t id);

    // server_session.cpp. drive may close the connection, so do not use it afterwards.
    void drive(Connection& connection);
    void retire(Connection& connection); // May close it, too.
    [[nodiscard]] static bool is_owed_an_answer(const Connection& connection);
    // Epoll events to wait for, possibly none, or empty after progress.
    using WaitEvents = std::optional<std::uint32_t>;
    WaitEvents step(Connection& connection);
    std::uint32_t blocked(Connection& connection, IoStatus status);
    std::uint32_t expect_silence(Connection& connection);
    WaitEvents write_output(Connection& connection);
    WaitEvents read_frame(Connection& connection);
    WaitEvents read_body(Connection& connection);
    WaitEvents write_body(Connection& connection);
    void handle(Connection& connection, Message& message);
    void reply(Connection& connection, const Message& message);
    void forbid(Connection& connection);
    void set_deadline(Connection& connection);
    [[nodiscard]] Wait waits_for(const Connection& connection) const;
    [[nodiscard]] static Stage stage_of(const Connection& connection);
    static void count_payload(Connection& connection, std::size_t bytes);

    // server_transfer.cpp. A handler may close the connection and erase the operation.
    void finish_jobs(Pool& pool);
    [[nodiscard]] std::size_t transfers_of(const std::string& user) const;
    void submit_deferred(Pool& pool);
    void report_slow_jobs();
    void submit(Operation& operation, Work work, Operation::Handler handler);
    Operation& create_operation(std::uint64_t connection_id);
    Operation& begin_operation(Connection& connection);
    void end_operation(Operation& operation);
    void abandon_operation(Operation& operation); // Its connection is gone.
    [[nodiscard]] Operation* operation_of(const Connection& connection) const;
    Connection* owner_of(const Operation& operation);

    void log_in(Connection& connection, std::string token);
    void check(Connection& connection, Request request);
    void start(Operation& operation, Connection& connection, Refusal& refusal);
    void start(Operation& operation, Connection& connection, List& request);
    void start(Operation& operation, Connection& connection, Upload& request);
    void start(Operation& operation, Connection& connection, Download& request);
    bool take_slot(Operation& operation, Connection& connection);
    void sweep();
    struct Ended {
        std::size_t sessions = 0;
        std::size_t transfers = 0; // Of those sessions.
    };
    Ended end_sessions(const std::vector<Identity>* revoked);
    void end_unanswered_sessions();

    // What happens on the loop once a job has finished.
    void on_login_done(Operation& operation, Completion& done);
    void on_checked(Operation& operation, Completion& done);
    void on_list_done(Operation& operation, Completion& done);
    void on_upload_admitted(Operation& operation, Completion& done);
    void on_download_admitted(Operation& operation, Completion& done);
    void on_sweep_done(Operation& operation, Completion& done);
    void on_write_done(Operation& operation, Completion& done);
    void on_publish_done(Operation& operation, Completion& done);
    void on_read_done(Operation& operation, Completion& done);
    void on_release_done(Operation& operation, Completion& done);

    template <class T>
    Connection* settle_admission(Operation& operation, Completion& done,
                                 std::optional<T>& resource);
    void offer(Operation& operation, Connection& connection, const Message& message);
    void store_next(Operation& operation);
    void read_ahead(Operation& operation);
    void release(Operation& operation);
    void finish_release(Operation& operation);
    void fail_transfer(Operation& operation);

    Counters counters; // First, because buffers count themselves out when they are destroyed.
    FileDescriptor listener;
    FileDescriptor stop_event;
    FileDescriptor epoll;
    TransportFactory transports;
    Identities& identities;
    Store& store;
    const Limits limits;
    const Log log;
    const std::uint64_t min_progress; // File data that earns the next window.
    // The only one that asks who a user is, so that neither slow storage nor a slow user
    // database holds up the other.
    Pool identity_jobs;
    Pool storage_jobs;

    std::uint64_t next_id; // Shared by connections and operations, and never reused.
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
    std::unordered_map<std::string, std::size_t> connections_from; // By address, never zero.
    std::unordered_map<std::uint64_t, std::unique_ptr<Operation>> operations;
    // Connections that used up their turn. A set, because epoll can also report one of them and
    // so end another turn before this one is taken.
    std::set<std::uint64_t> runnable;
    std::vector<std::byte> scratch; // Control input. V1 never leaves any of it over.

    bool stopping = false;
    bool listening = false;
    bool sweeping = false;
    Clock::time_point accept_after{};
    Clock::time_point next_accept_report{};
    Clock::time_point next_sweep;
    // When the first check began that had no complete answer yet, or never returned.
    std::optional<Clock::time_point> unanswered_since;
    std::size_t cut_transfers = 0; // Connections closed in the middle of a transfer, ever.
    Clock::time_point next_job_check{};
    Clock::time_point next_expiry = Clock::time_point::max(); // No deadline is earlier.
};

} // namespace tcli
