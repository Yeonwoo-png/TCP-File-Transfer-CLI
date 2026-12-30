#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <tcli/file_descriptor.hpp>
#include <tcli/transport.hpp>

struct ssl_ctx_st;
struct ssl_st;

namespace tcli {

// What OpenSSL's socket callbacks work with.
struct TlsSocket {
    FileDescriptor fd;
    int receives_left = 0; // In the current call.
};

// TLS 1.3 over an owned socket. TlsClient and TlsServer create it.
class TlsTransport final : public Transport {
public:
    // Says goodbye to the peer unless a write is unfinished or the stream has failed.
    ~TlsTransport() override;

    [[nodiscard]] int fd() const override { return socket_.fd.get(); }
    [[nodiscard]] IoStatus handshake() override;
    [[nodiscard]] IoResult read(std::span<std::byte> buffer) override;
    [[nodiscard]] IoResult write(std::span<const std::byte> bytes) override;

    // Why the stream failed, such as "certificate has expired". Empty until then. Never
    // contains text from the peer.
    [[nodiscard]] std::string_view failure() const { return failure_; }

private:
    friend class TlsClient;
    friend class TlsServer;

    TlsTransport(FileDescriptor socket, ssl_ctx_st* context);

    void prepare_call();
    IoStatus status_of(int result);

    struct Free {
        void operator()(ssl_st* ssl) const;
    };
    TlsSocket socket_; // Before ssl_, which uses it until it is destroyed.
    std::unique_ptr<ssl_st, Free> ssl_;
    bool write_unfinished_ = false;
    std::string_view failure_;
};

struct TlsContextFree {
    void operator()(ssl_ctx_st* context) const;
};

// Decides which servers to trust. Verification cannot be turned off. Thread-safe once built.
class TlsClient {
public:
    // Trust the system's certificate authorities, or only those in the given PEM file.
    // Throws std::runtime_error if the file cannot be used.
    explicit TlsClient(const std::optional<std::filesystem::path>& ca_file = std::nullopt);

    // Take ownership of a connected socket, even when this throws. The handshake succeeds
    // only if the server proves that it is host, a DNS name or an IP address. Throws
    // std::invalid_argument if host cannot be either.
    [[nodiscard]] std::unique_ptr<TlsTransport> connect(int socket, const std::string& host) const;

private:
    std::unique_ptr<ssl_ctx_st, TlsContextFree> context_;
};

// Holds the server's certificate. Thread-safe once built.
class TlsServer {
public:
    // Both files are PEM, the server's own certificate first and the key unencrypted.
    // Throws std::runtime_error if they cannot be used or do not belong together.
    TlsServer(const std::filesystem::path& chain_file, const std::filesystem::path& key_file);

    // Take ownership of a connected socket, even when this throws.
    [[nodiscard]] std::unique_ptr<TlsTransport> accept(int socket) const;

private:
    std::unique_ptr<ssl_ctx_st, TlsContextFree> context_;
};

} // namespace tcli
