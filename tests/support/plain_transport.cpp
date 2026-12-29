#include "plain_transport.hpp"

#include <algorithm>
#include <cerrno>
#include <system_error>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tcli::test {

PlainTransport::PlainTransport(int socket, IoCaps caps) : socket_(socket), caps_(caps) {
    const int flags = fcntl(socket_, F_GETFL);
    if (flags < 0 || fcntl(socket_, F_SETFL, flags | O_NONBLOCK) < 0) {
        const int error = errno;
        close(socket_);
        throw std::system_error(error, std::generic_category(), "nonblocking socket");
    }
}

PlainTransport::~PlainTransport() {
    close(socket_);
}

IoResult PlainTransport::read(std::span<std::byte> buffer) {
    ssize_t count;
    do {
        count = recv(socket_, buffer.data(), std::min(buffer.size(), caps_.read), 0);
    } while (count < 0 && errno == EINTR);
    if (count > 0) {
        return {IoStatus::ok, static_cast<std::size_t>(count)};
    }
    if (count == 0) {
        return {IoStatus::closed, 0};
    }
    const bool blocked = errno == EAGAIN || errno == EWOULDBLOCK;
    return {blocked ? IoStatus::want_read : IoStatus::failed, 0};
}

IoResult PlainTransport::write(std::span<const std::byte> bytes) {
    ssize_t count;
    do {
        count = send(socket_, bytes.data(), std::min(bytes.size(), caps_.write), MSG_NOSIGNAL);
    } while (count < 0 && errno == EINTR);
    if (count >= 0) {
        return {IoStatus::ok, static_cast<std::size_t>(count)};
    }
    const bool blocked = errno == EAGAIN || errno == EWOULDBLOCK;
    return {blocked ? IoStatus::want_write : IoStatus::failed, 0};
}

} // namespace tcli::test
