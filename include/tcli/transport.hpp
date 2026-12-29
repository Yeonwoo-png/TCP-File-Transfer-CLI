#pragma once

#include <cstddef>
#include <span>

namespace tcli {

enum class IoStatus {
    ok,
    want_read,  // Retry once the descriptor is readable.
    want_write, // Retry once the descriptor is writable.
    closed,     // The peer ended the stream.
    failed
};

struct IoResult {
    IoStatus status;
    std::size_t bytes; // Nonzero only with ok.
};

// A nonblocking byte stream that owns its descriptor. Either direction may ask for
// either readiness, because TLS can need to write in order to read and the reverse.
class Transport {
public:
    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    virtual ~Transport() = default;

    [[nodiscard]] virtual int fd() const = 0;

    // ok when the stream is ready for data. May be called repeatedly.
    [[nodiscard]] virtual IoStatus handshake() = 0;

    // ok delivers at least one byte into a nonempty buffer.
    [[nodiscard]] virtual IoResult read(std::span<std::byte> buffer) = 0;

    // ok accepts at least one byte of a nonempty span. With any other status the peer
    // cannot have received the last byte offered. After want_read or want_write,
    // callers offer the same bytes again.
    [[nodiscard]] virtual IoResult write(std::span<const std::byte> bytes) = 0;

    // Decrypted input is buffered that epoll cannot see.
    [[nodiscard]] virtual bool pending() const = 0;
};

} // namespace tcli
