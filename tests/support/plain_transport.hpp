#pragma once

#include <cstddef>
#include <limits>

#include <tcli/transport.hpp>

namespace tcli::test {

// The most bytes one call may move, to force short reads and writes.
struct IoCaps {
    std::size_t read = std::numeric_limits<std::size_t>::max();
    std::size_t write = std::numeric_limits<std::size_t>::max();
};

// Unencrypted sockets for loopback tests. Never link this into a deployable binary.
class PlainTransport : public Transport {
public:
    // Takes ownership of a connected socket and makes it nonblocking.
    explicit PlainTransport(int socket, IoCaps caps = {});
    ~PlainTransport() override;

    [[nodiscard]] int fd() const override { return socket_; }
    [[nodiscard]] IoStatus handshake() override { return IoStatus::ok; }
    [[nodiscard]] IoResult read(std::span<std::byte> buffer) override;
    [[nodiscard]] IoResult write(std::span<const std::byte> bytes) override;
    [[nodiscard]] bool pending() const override { return false; }

private:
    int socket_;
    IoCaps caps_;
};

} // namespace tcli::test
