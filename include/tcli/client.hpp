#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <tcli/conversation.hpp>
#include <tcli/protocol.hpp>
#include <tcli/transport.hpp>

namespace tcli {

struct ClientOptions {
    // How long any one wait on the peer may go without a byte moving.
    std::chrono::milliseconds timeout{60'000};
    std::size_t buffer_size = 64 * 1024;
    // Any event on this descriptor cancels the running operation, so a signal handler can
    // write to an eventfd or a pipe. The caller owns it, and drains it before going on.
    int cancel_fd = -1;
    // For tests against a scripted server that expects no AUTH exchange.
    bool authenticated = false;
};

// Codes are the server's ERROR code verbatim when it sent one. That is untrusted text, so
// escape it before showing it. Otherwise they are one of these local codes, or the wire
// code of a request that V1 cannot express, such as INVALID_NAME.
//
//   not_ready              The session is closed or has the wrong login state.
//   cancelled, timeout, connection_lost, handshake_failed
//   protocol_error         The peer broke V1.
//   source_unreadable      The upload source is missing, not a regular file or fails to read.
//   source_changed         The upload source changed while it was sent.
//   revision_mismatch      SUCCESS named another revision than READY.
//   destination_exists, destination_unwritable, no_space
//   destination_unsupported  The filesystem has no way to publish without a risk to replace,
//                          or does not accept the name.
//   digest_mismatch        The downloaded bytes are not the ones the server recorded.
//   destination_unsynced   The verified file is in place but may not survive power loss.
struct ClientError {
    bool from_server = false;
    std::string code;
};

struct UploadOutcome {
    enum Kind {
        published,
        rejected,                 // The server answered ERROR. Nothing was published.
        failed_before_submission, // The server cannot have received the whole submission.
        unknown                   // Compare revision_id with a later listing. Never retry blindly.
    } kind;
    std::string revision_id; // From READY. Empty if the upload ended before it.
    std::string code;        // Empty when published.
};

struct DownloadOutcome {
    enum Kind {
        saved,
        rejected, // The server answered ERROR.
        declined, // The destination could not take the file, so no payload was requested.
        failed
    } kind;
    std::optional<FileInfo> info; // What the server offered. Its filename is only informative.
    std::string code;             // Empty when saved.
    // The temporary file, if it could not be removed after the destination was in place.
    std::filesystem::path leftover = {};
};

// One synchronous session. Every operation blocks until it finishes, stalls for the
// timeout or is cancelled. Not thread-safe. After a framing, digest, timeout or
// connection failure, or a cancelled exchange, the session stays closed.
class Client {
public:
    Client(std::unique_ptr<Transport> transport, ClientOptions options);

    // Whether the session can take another request.
    [[nodiscard]] bool ready() const { return conversation_.phase() == Phase::idle; }

    // Empty on success.
    [[nodiscard]] std::optional<ClientError> login(std::string_view token);

    [[nodiscard]] UploadOutcome upload(const std::filesystem::path& source,
                                       std::string_view filename);

    // Never replaces an existing destination and never leaves a partial file.
    [[nodiscard]] DownloadOutcome download(std::string_view filename,
                                           const std::filesystem::path& destination);

    [[nodiscard]] std::variant<ListResult, ClientError>
    list_page(std::optional<std::string> cursor = std::nullopt);

    [[nodiscard]] std::variant<std::vector<FileInfo>, ClientError> list_all();

    // Tell an idle server goodbye, then close. Safe in any state.
    void disconnect();

private:
    class SourceFile;
    class StagedFile;
    using Failure = std::optional<std::string>; // A local code, or nothing on success.
    using Deadline = std::chrono::steady_clock::time_point;

    // Send one request and return the reply, with ERROR as a ClientError.
    std::variant<Message, ClientError> request(Phase required, const Message& message);

    // A failure below closes the session, except when begin or send refuses a request
    // before any of it was sent.
    Failure begin(Phase required);
    Failure send(const Message& message);
    std::variant<Message, std::string> receive();
    Failure expect_silence();

    // Send the body that READY asked for, up to and including the digest.
    Failure send_body(SourceFile& source);
    // Write the offered body to the staged file and verify its digest.
    Failure receive_body(StagedFile& staged);

    std::variant<std::size_t, std::string> write_some(std::span<const std::byte> bytes);
    Failure fill_input();
    Failure wait(IoStatus wanted, Deadline deadline);
    [[nodiscard]] bool cancelled() const;

    std::string close_with(std::string_view code); // Closes the session and returns the code.
    void close_session();

    std::unique_ptr<Transport> transport_;
    ClientOptions options_;
    Conversation conversation_;
    Decoder decoder_;
    bool handshaken_ = false;

    // Bytes received but not consumed. They belong to the next frame or the body.
    std::vector<std::byte> input_;
    std::span<const std::byte> unread_;
};

} // namespace tcli
