#include "connect.hpp"

#include <algorithm>
#include <cerrno>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <thread>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

using tcli::FileDescriptor;
using Clock = std::chrono::steady_clock;

namespace {

struct Lookup {
    Lookup() : done(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
        if (!done) {
            throw std::system_error(errno, std::generic_category(), "eventfd");
        }
    }
    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;
    ~Lookup() {
        if (found) {
            freeaddrinfo(found);
        }
    }

    FileDescriptor done; // Readable once the fields below are set.
    int error = 0;
    addrinfo* found = nullptr;
};

// getaddrinfo can neither time out nor be interrupted, so a thread runs it. If nobody waits
// any longer, the thread keeps the lookup alive until it ends.
std::shared_ptr<Lookup> look_up(const std::string& host, const std::string& port,
                                Clock::time_point deadline, int cancel_fd) {
    auto lookup = std::make_shared<Lookup>();
    std::thread([lookup, host, port] {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        lookup->error = getaddrinfo(host.c_str(), port.c_str(), &hints, &lookup->found);
        (void)eventfd_write(lookup->done.get(), 1);
    }).detach();
    eventfd_t count = 0;
    // Reading the event also makes the thread's results visible here.
    if (!wait_until_ready(lookup->done.get(), POLLIN, deadline, cancel_fd) ||
        eventfd_read(lookup->done.get(), &count) != 0) {
        throw std::runtime_error("timed out looking up " + host);
    }
    if (lookup->error != 0) {
        throw std::runtime_error(gai_strerror(lookup->error));
    }
    return lookup;
}

// Zero, or the errno value that says why not.
int finish_connecting(int socket, Clock::time_point deadline, int cancel_fd) {
    if (!wait_until_ready(socket, POLLOUT, deadline, cancel_fd)) {
        return ETIMEDOUT;
    }
    int error = 0;
    socklen_t size = sizeof error;
    return getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &size) == 0 ? error : errno;
}

} // namespace

bool wait_until_ready(int fd, short events, Clock::time_point deadline, int cancel_fd) {
    while (true) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) {
            return false;
        }
        pollfd watched[] = {{fd, events, 0}, {cancel_fd, POLLIN, 0}};
        const int count = poll(watched, 2, static_cast<int>(left.count()));
        if (count < 0 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "poll");
        }
        if (count > 0) {
            if (watched[1].revents != 0) {
                throw std::runtime_error("cancelled");
            }
            return true;
        }
    }
}

FileDescriptor connect_to(const std::string& host, const std::string& port,
                          Clock::time_point deadline, int cancel_fd) {
    const auto lookup = look_up(host, port, deadline, cancel_fd);
    int untried = 0;
    for (const auto* address = lookup->found; address != nullptr; address = address->ai_next) {
        ++untried;
    }
    int error = 0;
    for (const auto* address = lookup->found; address != nullptr; address = address->ai_next) {
        // Share the time that is left, so that one dead address cannot use all of it.
        const auto now = Clock::now();
        const auto limit = now + (deadline - now) / untried--;
        FileDescriptor socket(::socket(address->ai_family,
                                       address->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK,
                                       address->ai_protocol));
        if (!socket) {
            error = errno;
            continue;
        }
        error = ::connect(socket.get(), address->ai_addr, address->ai_addrlen) == 0 ? 0 : errno;
        if (error == EINPROGRESS) {
            error = finish_connecting(socket.get(), limit, cancel_fd);
        }
        if (error == 0) {
            // Without this, a small upload waits for a delayed acknowledgement.
            const int on = 1;
            ::setsockopt(socket.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
            return socket;
        }
    }
    throw std::system_error(error, std::generic_category(), "connect");
}
