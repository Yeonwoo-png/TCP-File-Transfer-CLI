#include <tcli/client.hpp>

#include "hex.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <tcli/file_descriptor.hpp>
#include <tcli/sha256.hpp>

namespace tcli {
namespace {

using Clock = std::chrono::steady_clock;

ClientError local(std::string code) {
    return {false, std::move(code)};
}

} // namespace

// An upload source, opened and measured once.
class Client::SourceFile {
public:
    // Nonblocking, so that opening a FIFO fails the regular-file check instead of hanging.
    explicit SourceFile(const std::filesystem::path& path)
        : file_(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK)) {
        usable_ = file_ && fstat(file_.get(), &opened_) == 0 && S_ISREG(opened_.st_mode);
    }

    [[nodiscard]] bool usable() const { return usable_; }
    [[nodiscard]] std::uint64_t size() const { return static_cast<std::uint64_t>(opened_.st_size); }

    // Up to buffer.size() bytes. Zero at the end of the file, nullopt on error.
    std::optional<std::size_t> read(std::span<std::byte> buffer) {
        ssize_t count;
        do {
            count = ::read(file_.get(), buffer.data(), buffer.size());
        } while (count < 0 && errno == EINTR);
        return count < 0 ? std::nullopt : std::optional(static_cast<std::size_t>(count));
    }

    // Whether the file ends here and still looks as it did when it was opened.
    [[nodiscard]] bool finished_unchanged() {
        std::byte extra;
        struct stat now{};
        return read({&extra, 1}) == 0U && fstat(file_.get(), &now) == 0 &&
               now.st_size == opened_.st_size && now.st_mtim.tv_sec == opened_.st_mtim.tv_sec &&
               now.st_mtim.tv_nsec == opened_.st_mtim.tv_nsec;
    }

private:
    FileDescriptor file_;
    struct stat opened_{};
    bool usable_ = false;
};

// A download in progress: a temporary file beside the destination, removed unless it is
// published. Everything is relative to one open directory, so renaming a parent directory
// midway cannot redirect it.
class Client::StagedFile {
public:
    StagedFile() = default;
    StagedFile(const StagedFile&) = delete;
    StagedFile& operator=(const StagedFile&) = delete;
    ~StagedFile() {
        if (!temporary_.empty()) {
            unlinkat(directory_.get(), temporary_.c_str(), 0);
        }
    }

    Failure prepare(const std::filesystem::path& destination, std::uint64_t size) {
        name_ = destination.filename();
        if (name_.empty()) {
            return "destination_unwritable";
        }
        const auto parent = destination.has_parent_path() ? destination.parent_path() : ".";
        directory_ = FileDescriptor(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!directory_) {
            return "destination_unwritable";
        }
        struct stat existing;
        if (fstatat(directory_.get(), name_.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
            return "destination_exists";
        }
        if (errno != ENOENT) {
            return "destination_unwritable";
        }
        struct statvfs space;
        if (fstatvfs(directory_.get(), &space) == 0 && space.f_frsize > 0 &&
            size / space.f_frsize > space.f_bavail) {
            return "no_space";
        }
        std::array<std::byte, 16> random;
        if (getrandom(random.data(), random.size(), 0) != static_cast<ssize_t>(random.size())) {
            return "destination_unwritable";
        }
        auto temporary = ".tcli-" + to_hex(random) + ".part";
        file_ = FileDescriptor(openat(directory_.get(), temporary.c_str(),
                                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
        if (!file_) {
            return errno == ENOSPC ? "no_space" : "destination_unwritable";
        }
        temporary_ = std::move(temporary);
        return std::nullopt;
    }

    Failure write(std::span<const std::byte> bytes) {
        while (!bytes.empty()) {
            const auto count = ::write(file_.get(), bytes.data(), bytes.size());
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                return write_failure();
            }
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
        return std::nullopt;
    }

    // Move the verified file to its destination without replacing anything there.
    Failure publish() {
        if (fsync(file_.get()) != 0 || !file_.close()) {
            return write_failure();
        }
        if (renameat2(directory_.get(), temporary_.c_str(), directory_.get(), name_.c_str(),
                      RENAME_NOREPLACE) == 0) {
            temporary_.clear();
        } else if (errno != EINVAL) {
            return errno == EEXIST ? "destination_exists" : "destination_unwritable";
        } else if (auto failure = publish_by_link()) { // NFS and others lack the flag.
            return failure;
        }
        if (fsync(directory_.get()) != 0) {
            return "destination_unsynced";
        }
        return std::nullopt;
    }

    // The name of a temporary file that stayed although the destination is in place.
    [[nodiscard]] const std::string& leftover() const { return leftover_; }

private:
    // A link never replaces anything either.
    Failure publish_by_link() {
        if (linkat(directory_.get(), temporary_.c_str(), directory_.get(), name_.c_str(), 0) != 0) {
            if (errno == EEXIST) {
                return "destination_exists";
            }
            if (errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS) {
                return "destination_unsupported";
            }
            return write_failure();
        }
        // The destination stays even if this fails. By now its name may be somebody else's file.
        auto temporary = std::exchange(temporary_, {});
        if (unlinkat(directory_.get(), temporary.c_str(), 0) != 0 && errno != ENOENT) {
            leftover_ = std::move(temporary);
        }
        return std::nullopt;
    }

    static std::string write_failure() {
        return errno == ENOSPC || errno == EDQUOT ? "no_space" : "destination_unwritable";
    }

    FileDescriptor directory_;
    FileDescriptor file_;
    std::string name_;
    std::string temporary_; // Empty when there is nothing to remove.
    std::string leftover_;
};

Client::Client(std::unique_ptr<Transport> transport, ClientOptions options)
    : transport_(std::move(transport)), options_(options),
      conversation_(options.authenticated ? Conversation::authenticated(Role::client)
                                          : Conversation(Role::client)),
      input_(std::max<std::size_t>(options.buffer_size, 1)) {}

std::optional<ClientError> Client::login(std::string_view token) {
    auto reply = request(Phase::unauthenticated, Auth{std::string(token)});
    if (auto* error = std::get_if<ClientError>(&reply)) {
        if (error->from_server) {
            close_session();
        }
        return std::move(*error);
    }
    return std::nullopt;
}

UploadOutcome Client::upload(const std::filesystem::path& path, std::string_view filename) {
    SourceFile source(path);
    if (!source.usable()) {
        return {UploadOutcome::failed_before_submission, "", "source_unreadable"};
    }
    auto reply = request(Phase::idle, Upload{std::string(filename), source.size()});
    if (auto* error = std::get_if<ClientError>(&reply)) {
        const auto kind =
            error->from_server ? UploadOutcome::rejected : UploadOutcome::failed_before_submission;
        return {kind, "", std::move(error->code)};
    }
    // The conversation accepts READY here only with a revision ID.
    const auto revision = std::get<Ready>(std::get<Message>(reply)).revision_id.value();

    if (auto failure = send_body(source)) {
        return {UploadOutcome::failed_before_submission, revision, std::move(*failure)};
    }
    // The server may publish from here on, whatever happens to the connection.
    auto result = receive();
    if (auto* failure = std::get_if<std::string>(&result)) {
        return {UploadOutcome::unknown, revision, std::move(*failure)};
    }
    auto& answer = std::get<Message>(result);
    if (auto* error = std::get_if<ErrorReply>(&answer)) {
        return {UploadOutcome::rejected, revision, std::move(error->code)};
    }
    if (std::get<Success>(answer).revision_id != revision) {
        return {UploadOutcome::unknown, revision, close_with("revision_mismatch")};
    }
    return {UploadOutcome::published, revision, ""};
}

DownloadOutcome Client::download(std::string_view filename,
                                 const std::filesystem::path& destination) {
    auto reply = request(Phase::idle, Download{std::string(filename)});
    if (auto* error = std::get_if<ClientError>(&reply)) {
        const auto kind = error->from_server ? DownloadOutcome::rejected : DownloadOutcome::failed;
        return {kind, std::nullopt, std::move(error->code)};
    }
    const auto info = std::get<FileInfo>(std::get<Message>(std::move(reply)));
    if (info.filename != filename) {
        return {DownloadOutcome::failed, std::nullopt, close_with("protocol_error")};
    }

    StagedFile staged;
    if (auto refusal = staged.prepare(destination, info.file_size)) {
        // The acknowledgement decides only whether the session survives.
        if (!send(Cancel{})) {
            (void)receive();
        }
        return {DownloadOutcome::declined, info, std::move(*refusal)};
    }
    auto failure = send(Ready{});
    if (!failure) {
        failure = receive_body(staged);
    }
    if (!failure) {
        failure = staged.publish();
    }
    DownloadOutcome outcome{DownloadOutcome::saved, info, ""};
    if (failure) {
        outcome.kind = DownloadOutcome::failed;
        outcome.code = std::move(*failure);
    }
    if (!staged.leftover().empty()) {
        outcome.leftover = destination.parent_path() / staged.leftover();
    }
    return outcome;
}

std::variant<ListResult, ClientError> Client::list_page(std::optional<std::string> cursor) {
    auto reply = request(Phase::idle, List{std::move(cursor)});
    if (auto* error = std::get_if<ClientError>(&reply)) {
        return std::move(*error);
    }
    return std::get<ListResult>(std::get<Message>(std::move(reply)));
}

std::variant<std::vector<FileInfo>, ClientError> Client::list_all() {
    std::vector<FileInfo> all;
    std::optional<std::string> cursor;
    do {
        auto reply = list_page(std::move(cursor));
        if (auto* error = std::get_if<ClientError>(&reply)) {
            return std::move(*error);
        }
        auto& page = std::get<ListResult>(reply);
        // The decoder checks the order within a page. Names must also advance between
        // pages, or a broken server could keep this loop running forever.
        const bool stuck = page.entries.empty() ? page.next_cursor.has_value()
                                                : !all.empty() && page.entries.front().filename <=
                                                                      all.back().filename;
        if (stuck) {
            return local(close_with("protocol_error"));
        }
        std::ranges::move(page.entries, std::back_inserter(all));
        cursor = std::move(page.next_cursor);
    } while (cursor);
    return all;
}

void Client::disconnect() {
    if (!begin(Phase::idle)) {
        (void)send(Disconnect{});
    }
    close_session();
}

std::variant<Message, ClientError> Client::request(Phase required, const Message& message) {
    if (auto failure = begin(required)) {
        return local(std::move(*failure));
    }
    if (auto failure = send(message)) {
        return local(std::move(*failure));
    }
    auto reply = receive();
    if (auto* failure = std::get_if<std::string>(&reply)) {
        return local(std::move(*failure));
    }
    auto& answer = std::get<Message>(reply);
    if (auto* error = std::get_if<ErrorReply>(&answer)) {
        return ClientError{true, std::move(error->code)};
    }
    return std::move(answer);
}

// Check that a request may start. Nothing has been sent if this fails.
Client::Failure Client::begin(Phase required) {
    if (conversation_.phase() != required) {
        return "not_ready";
    }
    if (cancelled()) {
        return "cancelled";
    }
    const auto deadline = Clock::now() + options_.timeout;
    while (!handshaken_) {
        const auto status = transport_->handshake();
        if (status == IoStatus::ok) {
            handshaken_ = true;
        } else if (status == IoStatus::closed || status == IoStatus::failed) {
            return close_with("handshake_failed");
        } else if (auto failure = wait(status, deadline)) {
            return failure;
        }
    }
    return expect_silence();
}

Client::Failure Client::send(const Message& message) {
    const auto encoded = encode(message);
    const auto* frame = std::get_if<std::string>(&encoded);
    if (!frame) {
        // V1 cannot express this request. Nothing was sent, so the session is unaffected.
        const auto* error = std::get_if<RequestError>(&encoded);
        return std::string(wire_code(error ? *error : RequestError::invalid_request));
    }
    if (!conversation_.send(message)) {
        return close_with("protocol_error");
    }
    auto bytes = std::as_bytes(std::span(*frame));
    while (!bytes.empty()) {
        const auto written = write_some(bytes);
        if (const auto* failure = std::get_if<std::string>(&written)) {
            return *failure;
        }
        bytes = bytes.subspan(std::get<std::size_t>(written));
    }
    return std::nullopt;
}

std::variant<Message, std::string> Client::receive() {
    while (true) {
        if (unread_.empty()) {
            if (auto failure = fill_input()) {
                return *failure;
            }
        }
        auto result =
            decoder_.feed({reinterpret_cast<const char*>(unread_.data()), unread_.size()});
        unread_ = unread_.subspan(result.consumed);
        if (std::holds_alternative<NeedMore>(result.outcome)) {
            continue;
        }
        auto* message = std::get_if<Message>(&result.outcome);
        if (!message || !conversation_.receive(*message)) {
            return close_with("protocol_error");
        }
        return std::move(*message);
    }
}

// The server only speaks when spoken to. Input that arrived early would otherwise be
// taken for the next reply.
Client::Failure Client::expect_silence() {
    if (unread_.empty()) {
        const auto result = transport_->read(input_);
        if (result.status == IoStatus::want_read || result.status == IoStatus::want_write) {
            return std::nullopt;
        }
        if (result.status != IoStatus::ok) {
            return close_with("connection_lost");
        }
    }
    return close_with("protocol_error");
}

Client::Failure Client::send_body(SourceFile& source) {
    Sha256 hash;
    std::vector<std::byte> buffer(input_.size());
    // Write one stretch of the body, counting only what the socket accepted.
    const auto send_counted = [&](std::span<const std::byte> bytes) -> Failure {
        while (!bytes.empty()) {
            // A socket that never blocks would never reach the check in wait.
            if (cancelled()) {
                return close_with("cancelled");
            }
            const auto written = write_some(bytes);
            if (const auto* failure = std::get_if<std::string>(&written)) {
                return *failure;
            }
            const auto count = std::get<std::size_t>(written);
            if (!conversation_.advance_body(count)) {
                return close_with("protocol_error");
            }
            bytes = bytes.subspan(count);
        }
        return std::nullopt;
    };

    while (conversation_.body_part() == BodyPart::payload) {
        const auto wanted = std::min<std::uint64_t>(buffer.size(), conversation_.body_left());
        const auto chunk = std::span(buffer).first(static_cast<std::size_t>(wanted));
        const auto count = source.read(chunk);
        if (!count) {
            return close_with("source_unreadable");
        }
        if (*count == 0) {
            return close_with("source_changed");
        }
        hash.update(chunk.first(*count));
        if (auto failure = send_counted(chunk.first(*count))) {
            return failure;
        }
    }
    // Without its digest the server discards the upload, so check everything first.
    if (!source.finished_unchanged()) {
        return close_with("source_changed");
    }
    if (auto failure = expect_silence()) {
        return failure;
    }
    return send_counted(hash.finish());
}

Client::Failure Client::receive_body(StagedFile& staged) {
    Sha256 hash;
    Digest received;
    while (conversation_.phase() == Phase::download_body) {
        // A peer that never lets the socket run dry would never reach the check in wait.
        if (cancelled()) {
            return close_with("cancelled");
        }
        if (unread_.empty()) {
            if (auto failure = fill_input()) {
                return failure;
            }
        }
        const auto left = conversation_.body_left();
        const auto bytes =
            unread_.first(static_cast<std::size_t>(std::min<std::uint64_t>(unread_.size(), left)));
        if (conversation_.body_part() == BodyPart::payload) {
            hash.update(bytes);
            if (auto failure = staged.write(bytes)) {
                return close_with(*failure);
            }
        } else {
            std::ranges::copy(bytes, received.end() - static_cast<std::ptrdiff_t>(left));
        }
        unread_ = unread_.subspan(bytes.size());
        if (!conversation_.advance_body(bytes.size())) {
            return close_with("protocol_error");
        }
    }
    if (hash.finish() != received) {
        return close_with("digest_mismatch");
    }
    return std::nullopt;
}

// Write at least one byte. A retry offers the same bytes, as TLS requires.
std::variant<std::size_t, std::string> Client::write_some(std::span<const std::byte> bytes) {
    const auto deadline = Clock::now() + options_.timeout;
    while (true) {
        const auto result = transport_->write(bytes);
        if (result.status == IoStatus::ok) {
            return result.bytes;
        }
        if (result.status == IoStatus::closed || result.status == IoStatus::failed) {
            return close_with("connection_lost");
        }
        if (auto failure = wait(result.status, deadline)) {
            return *failure;
        }
    }
}

// Read at least one byte into the empty input buffer.
Client::Failure Client::fill_input() {
    const auto deadline = Clock::now() + options_.timeout;
    while (true) {
        const auto result = transport_->read(input_);
        if (result.status == IoStatus::ok) {
            unread_ = std::span<const std::byte>(input_).first(result.bytes);
            return std::nullopt;
        }
        if (result.status == IoStatus::closed || result.status == IoStatus::failed) {
            return close_with("connection_lost");
        }
        if (auto failure = wait(result.status, deadline)) {
            return failure;
        }
    }
}

Client::Failure Client::wait(IoStatus wanted, Deadline deadline) {
    const auto events = static_cast<short>(wanted == IoStatus::want_write ? POLLOUT : POLLIN);
    while (true) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) {
            return close_with("timeout");
        }
        pollfd watched[] = {{transport_->fd(), events, 0}, {options_.cancel_fd, POLLIN, 0}};
        const auto limit = std::min<std::chrono::milliseconds::rep>(left.count(), 1'000'000'000);
        const int count = poll(watched, 2, static_cast<int>(limit));
        if (count < 0 && errno != EINTR) {
            return close_with("connection_lost");
        }
        if (count > 0) {
            if (watched[1].revents != 0) {
                return close_with("cancelled");
            }
            return std::nullopt;
        }
    }
}

bool Client::cancelled() const {
    pollfd watched{options_.cancel_fd, POLLIN, 0}; // poll ignores a negative descriptor.
    return poll(&watched, 1, 0) > 0;
}

std::string Client::close_with(std::string_view code) {
    close_session();
    return std::string(code);
}

void Client::close_session() {
    conversation_.close();
    unread_ = {};
    transport_.reset();
}

} // namespace tcli
