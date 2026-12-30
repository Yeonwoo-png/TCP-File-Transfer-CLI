#include "peer_address.hpp"
#include "server_loop.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tcli {
namespace {

// Epoll keys. Connection IDs are greater.
constexpr std::uint64_t storage_key = 1;
constexpr std::uint64_t stop_key = 2;
constexpr std::uint64_t listener_key = 3;
constexpr std::uint64_t identity_key = 4;
constexpr std::uint64_t first_id = 16;

constexpr int accept_turn = 64;
constexpr auto accept_backoff = std::chrono::milliseconds(100);
constexpr auto accept_report_interval = std::chrono::minutes(1);
constexpr std::size_t scratch_size = 16 * 1024;

int checked_fd(int fd, const char* action) {
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), action);
    }
    return fd;
}

void add(int epoll, int fd, std::uint64_t key) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = key;
    checked_fd(::epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event), "epoll_ctl");
}

// The file data that a client has to move in one window.
std::uint64_t progress_in(const Limits& limits) {
    if (limits.transfer_timeout.count() <= 0 || limits.min_transfer_rate == 0) {
        throw std::invalid_argument("server limits must be positive");
    }
    const auto window = static_cast<std::uint64_t>(limits.transfer_timeout.count());
    if (limits.min_transfer_rate > UINT64_MAX / window) {
        throw std::invalid_argument("the minimum transfer rate is too high");
    }
    return std::max<std::uint64_t>(limits.min_transfer_rate * window / 1'000, 1);
}

} // namespace

Server::Loop::Connection::Connection(std::uint64_t number, std::string peer,
                                     std::unique_ptr<Transport> stream, const Limits& limits)
    : id(number), address(std::move(peer)), transport(std::move(stream)),
      conversation(Role::server), decoder(limits.max_file_size),
      deadline(Clock::now() + limits.login_timeout) {
#ifdef TCLI_LOOPBACK_IDENTITY
    if (limits.fixed_user) {
        conversation = Conversation::authenticated(Role::server);
        identity.user = *limits.fixed_user;
        logged_in = true;
    }
#endif
}

Server::Loop::Loop(int listening_socket, TransportFactory factory, Identities& users, Store& files,
                   Limits limit, Log sink)
    : listener(listening_socket),
      stop_event(checked_fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd")),
      epoll(checked_fd(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
      transports(std::move(factory)), identities(users), store(files), limits(std::move(limit)),
      log(std::move(sink)), min_progress(progress_in(limits)),
      // The user database answers one lookup at a time, so a second thread would only wait.
      identity_jobs(1, SIZE_MAX, limits),
      storage_jobs(limits.workers, std::max<std::size_t>(limits.workers / 2, 1), limits),
      next_id(first_id), scratch(scratch_size), next_sweep(Clock::now() + limits.revocation_sweep) {
    const auto zero = std::chrono::milliseconds(0);
    if (!transports || limits.buffer_size == 0 || limits.transfers == 0 ||
        limits.transfers_per_user == 0 || limits.connections_per_address == 0 ||
        limits.connections == 0 || limits.login_timeout <= zero || limits.idle_timeout <= zero ||
        limits.transfer_timeout <= zero || limits.revocation_sweep <= zero ||
        limits.slow_job <= zero || limits.unanswered_limit <= zero) {
        throw std::invalid_argument("server limits must be positive");
    }
    const int flags = checked_fd(::fcntl(listener.get(), F_GETFL), "listening socket");
    checked_fd(::fcntl(listener.get(), F_SETFL, flags | O_NONBLOCK), "listening socket");
    add(epoll.get(), stop_event.get(), stop_key);
    add(epoll.get(), storage_jobs.workers.event_fd(), storage_key);
    add(epoll.get(), identity_jobs.workers.event_fd(), identity_key);
}

void Server::Loop::run() {
    std::array<epoll_event, 64> events;
    update_accepting();
    while (!stopping || !connections.empty() || !operations.empty()) {
        const int count =
            ::epoll_wait(epoll.get(), events.data(), static_cast<int>(events.size()), timeout());
        if (count < 0 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "epoll_wait");
        }
        for (int i = 0; i < count; ++i) {
            const auto key = events[static_cast<std::size_t>(i)].data.u64;
            if (key == stop_key) {
                begin_stop();
            } else if (key == storage_key) {
                finish_jobs(storage_jobs);
            } else if (key == identity_key) {
                finish_jobs(identity_jobs);
            } else if (key == listener_key) {
                accept_connections();
            } else if (auto* connection = find_connection(key)) {
                drive(*connection);
            }
        }
        for (const auto id : std::exchange(runnable, {})) {
            if (auto* connection = find_connection(id)) {
                drive(*connection);
            }
        }
        const auto now = Clock::now();
        if (now >= next_expiry) {
            expire(now);
        }
        if (now >= next_sweep && !sweeping && !stopping) {
            sweep();
        }
        if (unanswered_since && now >= *unanswered_since + limits.unanswered_limit && !stopping) {
            end_unanswered_sessions();
        }
        if (now >= next_job_check) {
            report_slow_jobs();
        }
        submit_deferred(identity_jobs);
        submit_deferred(storage_jobs);
        update_accepting();
    }
}

int Server::Loop::timeout() const {
    if (!runnable.empty()) {
        return 0;
    }
    auto wake = operations.empty() ? next_expiry : std::min(next_expiry, next_job_check);
    if (!stopping) {
        if (!sweeping) {
            wake = std::min(wake, next_sweep);
        }
        if (unanswered_since) {
            wake = std::min(wake, *unanswered_since + limits.unanswered_limit);
        }
        if (!listening && connections.size() < limits.connections) {
            wake = std::min(wake, accept_after);
        }
    }
    if (wake == Clock::time_point::max()) {
        return -1;
    }
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(wake - Clock::now()).count();
    return static_cast<int>(std::clamp<decltype(left)>(left, 0, 60'000));
}

// A listener that nobody accepts from stays readable, so stop watching it meanwhile.
void Server::Loop::update_accepting() {
    const bool wanted =
        !stopping && connections.size() < limits.connections && Clock::now() >= accept_after;
    if (wanted && !listening) {
        add(epoll.get(), listener.get(), listener_key);
    } else if (!wanted && listening) {
        ::epoll_ctl(epoll.get(), EPOLL_CTL_DEL, listener.get(), nullptr);
    }
    listening = wanted;
}

void Server::Loop::accept_connections() {
    for (int turn = 0; turn < accept_turn && !stopping && connections.size() < limits.connections;
         ++turn) {
        sockaddr_storage peer{};
        socklen_t size = sizeof peer;
        const int socket = ::accept4(listener.get(), reinterpret_cast<sockaddr*>(&peer), &size,
                                     SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (socket >= 0) {
            add_connection(socket, peer_key(peer));
            continue;
        }
        if (errno == EINTR || errno == ECONNABORTED) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) { // Most likely out of descriptors.
            const auto now = Clock::now();
            if (now >= next_accept_report) {
                report(log, "accept a connection", std::generic_category().message(errno));
                next_accept_report = now + accept_report_interval;
            }
            accept_after = now + accept_backoff;
        }
        return;
    }
}

void Server::Loop::add_connection(int socket, const std::string& address) {
    const auto others = connections_from.find(address);
    if (others != connections_from.end() && others->second >= limits.connections_per_address) {
        ::close(socket);
        return;
    }
    // Without this, the digest after a payload could wait for a delayed acknowledgement.
    const int on = 1;
    ::setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    Connection* accepted = nullptr;
    try {
        auto transport = transports(socket);
        if (!transport) {
            return;
        }
        const auto id = next_id++;
        auto connection = std::make_unique<Connection>(id, address, std::move(transport), limits);
        accepted = connections.emplace(id, std::move(connection)).first->second.get();
    } catch (const std::exception& cause) {
        report(log, "set up a connection", cause.what());
        return; // Refuse this one and keep the others.
    }
    ++connections_from[address];
    ++counters.connections;
    next_expiry = std::min(next_expiry, accepted->deadline);
    drive(*accepted);
}

void Server::Loop::begin_stop() {
    stopping = true;
    ::epoll_ctl(epoll.get(), EPOLL_CTL_DEL, stop_event.get(), nullptr);
    update_accepting();
    listener.close();
    std::vector<std::uint64_t> ids;
    for (const auto& [id, connection] : connections) {
        ids.push_back(id);
    }
    for (const auto id : ids) {
        if (auto* connection = find_connection(id)) {
            drive(*connection); // Takes what already arrived, then closes unless a result is due.
        }
    }
}

void Server::Loop::expire(Clock::time_point now) {
    std::vector<std::uint64_t> due;
    for (const auto& [id, connection] : connections) {
        if (connection->deadline <= now) {
            due.push_back(id);
        }
    }
    for (const auto id : due) {
        // The loop may have been too busy to notice bytes that arrived in time.
        drive(*find_connection(id));
        if (auto* connection = find_connection(id); connection && connection->deadline <= now) {
            report_timeout(*connection);
            close(*connection);
        }
    }
    next_expiry = Clock::time_point::max();
    for (const auto& [id, connection] : connections) {
        next_expiry = std::min(next_expiry, connection->deadline);
    }
}

// The client only sees a lost connection, because V1 has no ERROR for this.
void Server::Loop::report_timeout(const Connection& connection) const {
    if (connection.wait != Wait::client) {
        return;
    }
    const auto phase = connection.conversation.phase();
    const bool upload = phase == Phase::upload_body;
    if (!upload && phase != Phase::download_offered && phase != Phase::download_body) {
        return; // Not a transfer.
    }
    const char* const reason = connection.stage == Stage::body    ? "below the minimum rate"
                               : connection.stage == Stage::offer ? "the offer was not answered"
                                                                  : "the reply was not read";
    report(log, upload ? "upload timed out" : "download timed out",
           std::to_string(connection.transferred) + " bytes moved, " + reason);
}

// Epoll reports a hangup even for a descriptor with no events, so remove it instead.
void Server::Loop::watch(Connection& connection, std::uint32_t events) {
    if (events == connection.watched) {
        return;
    }
    const int action = events == 0               ? EPOLL_CTL_DEL
                       : connection.watched == 0 ? EPOLL_CTL_ADD
                                                 : EPOLL_CTL_MOD;
    epoll_event event{};
    event.events = events;
    event.data.u64 = connection.id;
    if (::epoll_ctl(epoll.get(), action, connection.transport->fd(), &event) != 0) {
        connection.broken = true;
        return;
    }
    connection.watched = events;
}

void Server::Loop::close(Connection& connection) {
    if (connection.watched != 0) {
        ::epoll_ctl(epoll.get(), EPOLL_CTL_DEL, connection.transport->fd(), nullptr);
    }
    auto* const operation = operation_of(connection);
    if (const auto place = connections_from.find(connection.address); --place->second == 0) {
        connections_from.erase(place);
    }
    connections.erase(connection.id);
    --counters.connections;
    if (operation) {
        abandon_operation(*operation);
    }
}

Server::Loop::Connection* Server::Loop::find_connection(std::uint64_t id) {
    const auto place = connections.find(id);
    return place == connections.end() ? nullptr : place->second.get();
}

Server::Server(int listener, TransportFactory transports, Identities& identities, Store& store,
               Limits limits, Log log)
    : loop_(std::make_unique<Loop>(listener, std::move(transports), identities, store,
                                   std::move(limits), std::move(log))) {}

Server::~Server() = default;

void Server::run() {
    loop_->run();
}

void Server::stop() noexcept {
    const int saved = errno;
    const std::uint64_t one = 1;
    // This fails only when the counter is full, and then it is readable already.
    [[maybe_unused]] const auto ignored = ::write(loop_->stop_event.get(), &one, sizeof one);
    errno = saved;
}

ServerStats Server::stats() const {
    const auto& now = loop_->counters;
    return {now.connections, now.transfers, now.buffers, now.peak_buffers};
}

} // namespace tcli
