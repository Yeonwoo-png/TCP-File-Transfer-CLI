#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <tcli/identities.hpp>
#include <tcli/log.hpp>
#include <tcli/store.hpp>
#include <tcli/transport.hpp>

namespace tcli {

struct Limits {
    std::size_t buffer_size = 64 * 1024; // Each transfer has two.
    std::size_t transfers = 16;
    std::size_t transfers_per_user = 8;
    std::size_t workers = 8; // For the disk. One user can occupy half of them.
    std::size_t connections = 256;
    std::size_t connections_per_address = 32; // In IPv6, per network of 64 bits.
    std::uint64_t max_file_size = std::uint64_t{10} << 30;
    std::size_t queued_jobs = 64;
    std::size_t completions = 128;
    std::chrono::milliseconds login_timeout{10'000}; // From accept to the end of login.
    std::chrono::milliseconds idle_timeout{300'000};
    // One window. A client gets one for each step of an exchange, and another each time it has
    // moved this much file data at the minimum rate. Waiting for the server does not count.
    std::chrono::milliseconds transfer_timeout{60'000};
    std::uint64_t min_transfer_rate = 64 * 1024; // Bytes per second.
    // How often the sessions and transfers of revoked users and replaced tokens are looked for.
    std::chrono::milliseconds revocation_sweep{5'000};
    // How long they go on while no such check gets a complete answer.
    std::chrono::milliseconds unanswered_limit{60'000};
    // A job that runs this long is reported, once.
    std::chrono::milliseconds slow_job{60'000};
#ifdef TCLI_LOOPBACK_IDENTITY
    // Every connection starts as this user, without AUTH. Compiled only into test support.
    std::optional<std::string> fixed_user = std::nullopt;
#endif
};

struct ServerStats {
    std::size_t connections;
    // Slots in use. A transfer can outlive its connection.
    std::size_t transfers;
    std::size_t payload_buffers;
    std::size_t peak_payload_buffers;
};

// Wraps an accepted nonblocking socket. Runs on the loop thread, so it must not block. It
// owns the socket even when it throws, which refuses the connection as null does.
using TransportFactory = std::function<std::unique_ptr<Transport>(int socket)>;

// One thread runs every connection. Store calls run on workers. Identities calls run on them
// too as part of a request, but logins and checks alone have a thread of their own.
class Server {
public:
    // Owns the listening socket. The identities and the store must outlive the server.
    // Throws std::invalid_argument for a limit that is not positive or a minimum rate that is
    // too high to count, or std::system_error.
    Server(int listener, TransportFactory transports, Identities& identities, Store& store,
           Limits limits = {}, Log log = {});
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Serves until stop. Call it once.
    void run();

    // Stop accepting, drop unfinished exchanges and finish the uploads that arrived
    // completely. run() then returns. Safe from any thread and from a signal handler.
    void stop() noexcept;

    // Safe from any thread. Each number is current, but they are not read together.
    [[nodiscard]] ServerStats stats() const;

private:
    struct Loop;
    std::unique_ptr<Loop> loop_;
};

} // namespace tcli
