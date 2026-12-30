#include "check.hpp"
#include "plain_transport.hpp"

#include <tcli/client.hpp>
#include <tcli/sha256.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

mode_t unsyncable_type = 0; // S_IFREG or S_IFDIR.

int synchronize(long call, int fd) {
    struct stat file{};
    if (unsyncable_type != 0 && fstat(fd, &file) == 0 &&
        (file.st_mode & S_IFMT) == unsyncable_type) {
        errno = EIO;
        return -1;
    }
    return static_cast<int>(syscall(call, fd));
}

// The error each call fails with, or zero while it works.
int rename_error = 0;
int link_error = 0;
int unlink_error = 0;

int fail_with(int error) {
    errno = error;
    return -1;
}

} // namespace

// These replace the C library's, for a disk that cannot keep a file or a directory.
extern "C" int fsync(int fd) {
    return synchronize(SYS_fsync, fd);
}
extern "C" int fdatasync(int fd) {
    return synchronize(SYS_fdatasync, fd);
}

// And these for a filesystem that lacks an operation.
extern "C" int renameat2(int from, const char* name, int to, const char* new_name,
                         unsigned int flags) noexcept {
    return rename_error != 0
               ? fail_with(rename_error)
               : static_cast<int>(syscall(SYS_renameat2, from, name, to, new_name, flags));
}
extern "C" int linkat(int from, const char* name, int to, const char* new_name,
                      int flags) noexcept {
    return link_error != 0 ? fail_with(link_error)
                           : static_cast<int>(syscall(SYS_linkat, from, name, to, new_name, flags));
}
extern "C" int unlinkat(int directory, const char* name, int flags) noexcept {
    return unlink_error != 0 ? fail_with(unlink_error)
                             : static_cast<int>(syscall(SYS_unlinkat, directory, name, flags));
}

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;
using test::IoCaps;
using test::PlainTransport;

// SHA-256 of nothing and of "abc", from FIPS 180-4 examples.
constexpr auto empty_digest = "\xe3\xb0\xc4\x42\x98\xfc\x1c\x14\x9a\xfb\xf4\xc8\x99\x6f\xb9\x24"
                              "\x27\xae\x41\xe4\x64\x9b\x93\x4c\xa4\x95\x99\x1b\x78\x52\xb8\x55"sv;
constexpr auto abc_digest = "\xba\x78\x16\xbf\x8f\x01\xcf\xea\x41\x41\x40\xde\x5d\xae\x22\x23"
                            "\xb0\x03\x61\xa3\x96\x17\x7a\x9c\xb4\x10\xff\x61\xf2\x00\x15\xad"sv;

std::string digest_of(std::string_view bytes) {
    Sha256 hash;
    hash.update(std::as_bytes(std::span(bytes)));
    const auto digest = hash.finish();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

std::string frame(const Message& message) {
    return std::get<std::string>(encode(message));
}

struct Socket {
    int fd = -1;
    explicit Socket(int descriptor) : fd(descriptor) { CHECK(fd >= 0); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { ::close(fd); }
};

// The scripted server end. Blocking, with a guard so that a broken client fails the test
// instead of hanging it.
class Peer {
public:
    explicit Peer(int socket) : socket_(socket) {
        const timeval guard{10, 0};
        CHECK(setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &guard, sizeof guard) == 0);
        CHECK(setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &guard, sizeof guard) == 0);
    }

    // The next frame. Consumes only its own bytes, so a body can follow.
    Message expect() {
        while (true) {
            const auto result = decoder_.feed(take(1));
            if (const auto* message = std::get_if<Message>(&result.outcome)) {
                return *message;
            }
            CHECK(std::holds_alternative<NeedMore>(result.outcome));
        }
    }

    std::string take(std::size_t size) {
        std::string bytes(size, '\0');
        CHECK(recv(socket_.fd, bytes.data(), size, MSG_WAITALL) == static_cast<ssize_t>(size));
        return bytes;
    }

    void write(std::string_view bytes) { CHECK(write_until_closed(bytes)); }

    // False if the client closed before taking everything.
    bool write_until_closed(std::string_view bytes) {
        while (!bytes.empty()) {
            const auto count = send(socket_.fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (count < 0) {
                CHECK(errno == EPIPE || errno == ECONNRESET);
                return false;
            }
            bytes.remove_prefix(static_cast<std::size_t>(count));
        }
        return true;
    }

    void reply(const Message& message) { write(frame(message)); }

    // Everything up to the client's close. A reset also ends the stream.
    std::string rest() {
        std::string bytes;
        std::array<char, 65536> chunk;
        while (true) {
            const auto count = recv(socket_.fd, chunk.data(), chunk.size(), 0);
            if (count == 0 || (count < 0 && errno == ECONNRESET)) {
                return bytes;
            }
            CHECK(count > 0);
            bytes.append(chunk.data(), static_cast<std::size_t>(count));
        }
    }

    // True if the client sent nothing for a moment.
    bool silent() {
        pollfd wait{socket_.fd, POLLIN, 0};
        return poll(&wait, 1, 50) == 0;
    }

private:
    Socket socket_;
    Decoder decoder_;
};

using Script = std::function<void(Peer&)>;

// A real loopback connection between a client and a scripted peer on its own thread.
// The peer closes when its script returns.
class Session {
public:
    explicit Session(Script script, ClientOptions options = idle(), IoCaps caps = {}) {
        const Socket listener(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        // Keep the connection from swallowing a whole large file.
        const int window = 32 * 1024;
        CHECK(setsockopt(listener.fd, SOL_SOCKET, SO_RCVBUF, &window, sizeof window) == 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof address;
        CHECK(bind(listener.fd, reinterpret_cast<sockaddr*>(&address), length) == 0);
        CHECK(listen(listener.fd, 1) == 0);
        CHECK(getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        const int end = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(end >= 0);
        CHECK(connect(end, reinterpret_cast<sockaddr*>(&address), length) == 0);
        client_ = std::make_unique<Client>(std::make_unique<PlainTransport>(end, caps), options);
        const int accepted = accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC);
        peer_ = std::jthread([accepted, script = std::move(script)] {
            Peer peer(accepted);
            script(peer);
        });
    }

    ~Session() { client_.reset(); } // Lets a peer that waits for the close finish.

    static ClientOptions idle() {
        ClientOptions options;
        options.timeout = 10s;
        options.authenticated = true;
        return options;
    }

    Client& operator*() { return *client_; }
    Client* operator->() { return client_.get(); }

private:
    std::jthread peer_;
    std::unique_ptr<Client> client_;
};

ClientOptions with_timeout(std::chrono::milliseconds timeout) {
    auto options = Session::idle();
    options.timeout = timeout;
    return options;
}

void expect_empty_list(Peer& peer) {
    CHECK(peer.expect() == Message{List{}});
    peer.reply(ListResult{});
}

bool lists_nothing(Client& client) {
    const auto page = client.list_page();
    const auto* result = std::get_if<ListResult>(&page);
    return result && *result == ListResult{};
}

template <class T>
bool fails_locally(const T& result, std::string_view code) {
    const auto* error = std::get_if<ClientError>(&result);
    return error && !error->from_server && error->code == code;
}

void sha256_matches_published_vectors() {
    CHECK(digest_of("") == empty_digest);
    CHECK(digest_of("abc") == abc_digest);
}

void login_opens_the_session() {
    auto options = Session::idle();
    options.authenticated = false;
    Session session(
        [](Peer& peer) {
            CHECK(peer.expect() == Message{Auth{"synthetic"}});
            peer.reply(Success{});
            expect_empty_list(peer);
        },
        options);
    CHECK(!session->ready());
    CHECK(fails_locally(session->list_page(), "not_ready"));
    CHECK(!session->login("synthetic"));
    CHECK(session->ready());
    CHECK(session->login("synthetic")->code == "not_ready");
    CHECK(lists_nothing(*session));
}

void refused_login_closes_the_session() {
    auto options = Session::idle();
    options.authenticated = false;
    Session session(
        [](Peer& peer) {
            (void)peer.expect();
            peer.reply(ErrorReply{"FORBIDDEN"});
            CHECK(peer.rest().empty());
        },
        options);
    const auto error = session->login("synthetic");
    CHECK(error && error->from_server && error->code == "FORBIDDEN");
    CHECK(!session->ready());
    CHECK(session->login("synthetic")->code == "not_ready");
}

void listing_follows_every_page() {
    const FileInfo a{"a", 1, "r1"}, b{"b", 2, "r2"}, c{"c", 3, "r3"};
    Session session(
        [&](Peer& peer) {
            CHECK(peer.expect() == Message{List{}});
            peer.reply(ListResult{{a, b}, "after b"});
            CHECK(peer.expect() == Message{List{"after b"}});
            peer.reply(ListResult{{c}});
            CHECK(peer.expect() == Message{List{"stale"}});
            peer.reply(ErrorReply{"INVALID_CURSOR"});
            expect_empty_list(peer);
        },
        Session::idle(), {1, 1});
    const auto all = session->list_all();
    CHECK((std::get<std::vector<FileInfo>>(all) == std::vector{a, b, c}));
    const auto refused = session->list_page("stale");
    CHECK(std::get<ClientError>(refused).from_server);
    CHECK(std::get<ClientError>(refused).code == "INVALID_CURSOR");
    CHECK(lists_nothing(*session));
}

// Without this a hostile server could keep list_all running forever.
void listing_must_advance() {
    for (const auto& second : {ListResult{{{"a", 1, "r"}}, "next"}, ListResult{{}, "next"}}) {
        Session session([&](Peer& peer) {
            (void)peer.expect();
            peer.reply(ListResult{{{"a", 1, "r"}}, "next"});
            (void)peer.expect();
            peer.reply(second);
            CHECK(peer.rest().empty());
        });
        CHECK(fails_locally(session->list_all(), "protocol_error"));
        CHECK(!session->ready());
    }
}

void broken_replies_close_the_session() {
    const std::string cases[] = {
        "XCLI\x01\x09\x00\x00\x00\x00\x00\x02{}"s, // Bad magic.
        "TCLI\x01\x08\x00\x00\x00\x01\x00\x01"s,   // Oversized metadata.
        "TCLI\x01\x08\x00\x00\x00\x00\x00\x02{]"s, // Malformed JSON.
        frame(Success{}),                          // The wrong reply.
        frame(ListResult{}).substr(0, 13),         // Cut short.
    };
    for (const auto& bytes : cases) {
        const bool cut = &bytes == std::end(cases) - 1;
        Session session([&](Peer& peer) {
            (void)peer.expect();
            peer.write(bytes);
            if (!cut) {
                CHECK(peer.rest().empty());
            }
        });
        CHECK(fails_locally(session->list_page(), cut ? "connection_lost" : "protocol_error"));
        CHECK(!session->ready());
        CHECK(fails_locally(session->list_page(), "not_ready"));
    }
}

// A frame nobody asked for must not become the answer to the next request.
void unsolicited_frames_close_the_session() {
    Session session([](Peer& peer) {
        (void)peer.expect();
        peer.write(frame(ListResult{}) + frame(ListResult{{{"stale", 1, "r"}}}));
        CHECK(peer.rest().empty());
    });
    CHECK(lists_nothing(*session));
    CHECK(fails_locally(session->list_page(), "protocol_error"));
    CHECK(!session->ready());
}

void silence_times_out_but_progress_does_not() {
    Session silent([](Peer& peer) { CHECK(peer.rest() == frame(List{})); }, with_timeout(50ms));
    CHECK(fails_locally(silent->list_page(), "timeout"));
    CHECK(!silent->ready());

    // The whole reply takes longer than the timeout. No single gap does.
    Session slow(
        [](Peer& peer) {
            (void)peer.expect();
            for (const char byte : frame(ListResult{})) {
                std::this_thread::sleep_for(40ms);
                peer.write({&byte, 1});
            }
        },
        with_timeout(500ms));
    CHECK(lists_nothing(*slow));
}

void disconnect_says_goodbye() {
    Session session([](Peer& peer) { CHECK(peer.rest() == frame(Disconnect{})); });
    session->disconnect();
    CHECK(!session->ready());
    session->disconnect();
    CHECK(fails_locally(session->list_page(), "not_ready"));
}

// A directory of its own, removed with everything in it.
struct TempDir {
    fs::path path;
    TempDir() {
        auto pattern = (fs::temp_directory_path() / "tcli-client-XXXXXX").string();
        CHECK(mkdtemp(pattern.data()) != nullptr);
        path = pattern;
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() { fs::remove_all(path); }

    fs::path file(std::string_view name, std::string_view bytes) const {
        std::ofstream(path / name, std::ios::binary) << bytes;
        return path / name;
    }
    std::size_t entries() const {
        return static_cast<std::size_t>(std::distance(fs::directory_iterator(path), {}));
    }
};

std::string contents(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// Every byte value, with a period that does not divide the buffer size.
std::string pattern(std::size_t size) {
    std::string bytes(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<char>((i * 7 + i / 251) & 0xff);
    }
    return bytes;
}

// Something a signal handler could do.
struct CancelEvent {
    Socket event{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    void raise() const { CHECK(eventfd_write(event.fd, 1) == 0); }
    void drain() const {
        eventfd_t value;
        CHECK(eventfd_read(event.fd, &value) == 0);
    }
    ClientOptions options() const {
        auto options = Session::idle();
        options.cancel_fd = event.fd;
        return options;
    }
};

bool is(const UploadOutcome& outcome, UploadOutcome::Kind kind, std::string_view revision,
        std::string_view code) {
    return outcome.kind == kind && outcome.revision_id == revision && outcome.code == code;
}

void upload_round_trip(const std::string& payload, std::string_view digest, IoCaps caps) {
    TempDir dir;
    const auto source = dir.file("local name", payload);
    Session session(
        [&](Peer& peer) {
            CHECK((peer.expect() == Message{Upload{"a", payload.size()}}));
            CHECK(peer.silent()); // Not even an empty file's digest may precede READY.
            peer.reply(Ready{"r1"});
            CHECK(peer.take(payload.size()) == payload);
            CHECK(peer.take(digest.size()) == digest);
            peer.reply(Success{"r1"});
            expect_empty_list(peer);
        },
        Session::idle(), caps);
    CHECK(is(session->upload(source, "a"), UploadOutcome::published, "r1", ""));
    CHECK(lists_nothing(*session));
}

void uploads_send_exact_bytes() {
    upload_round_trip("", empty_digest, {});
    upload_round_trip("abc", abc_digest, {});
    upload_round_trip("abc", abc_digest, {1, 1});
    const auto large = pattern(3 * 64 * 1024 + 17);
    upload_round_trip(large, digest_of(large), {});
    upload_round_trip(large, digest_of(large), {1, 1000});
}

void refused_upload_keeps_the_session() {
    TempDir dir;
    const auto source = dir.file("a", "abc");
    Session session([](Peer& peer) {
        (void)peer.expect();
        peer.reply(ErrorReply{"NAME_BUSY"});
        (void)peer.expect();
        peer.reply(Ready{"r1"});
        (void)peer.take(3 + 32);
        peer.reply(ErrorReply{"STORE_FAILED"});
        expect_empty_list(peer);
    });
    CHECK(is(session->upload(source, "a"), UploadOutcome::rejected, "", "NAME_BUSY"));
    CHECK(is(session->upload(source, "a"), UploadOutcome::rejected, "r1", "STORE_FAILED"));
    CHECK(lists_nothing(*session));
}

void local_upload_problems_send_nothing() {
    TempDir dir;
    const auto source = dir.file("a", "abc");
    CHECK(mkfifo((dir.path / "fifo").c_str(), 0600) == 0);
    Session session(expect_empty_list);
    const auto failed = UploadOutcome::failed_before_submission;
    CHECK(is(session->upload(dir.path / "missing", "a"), failed, "", "source_unreadable"));
    CHECK(is(session->upload(dir.path, "a"), failed, "", "source_unreadable"));
    CHECK(is(session->upload(dir.path / "fifo", "a"), failed, "", "source_unreadable"));
    CHECK(is(session->upload(source, "../a"), failed, "", "INVALID_NAME"));
    CHECK(lists_nothing(*session));
}

// Publication became possible, so only the revision ID from READY can settle these.
void lost_upload_results_are_unknown() {
    TempDir dir;
    const auto source = dir.file("a", "abc");
    const auto run = [&](std::string_view code, ClientOptions options, Script after_digest) {
        Session session(
            [&](Peer& peer) {
                (void)peer.expect();
                peer.reply(Ready{"r1"});
                (void)peer.take(3 + 32);
                after_digest(peer);
            },
            options);
        CHECK(is(session->upload(source, "a"), UploadOutcome::unknown, "r1", code));
        CHECK(!session->ready());
        CHECK(is(session->upload(source, "a"), UploadOutcome::failed_before_submission, "",
                 "not_ready"));
    };
    const auto wait_for_close = [](Peer& peer) { CHECK(peer.rest().empty()); };
    const auto reply_with = [&](std::string bytes) {
        return [=](Peer& peer) {
            peer.write(bytes);
            wait_for_close(peer);
        };
    };
    run("connection_lost", Session::idle(), [](Peer&) {});
    run("timeout", with_timeout(100ms), wait_for_close);
    run("revision_mismatch", Session::idle(), reply_with(frame(Success{"r2"})));
    run("protocol_error", Session::idle(), reply_with(frame(Success{})));
    run("protocol_error", Session::idle(), reply_with("garbage, not a frame"));
    CancelEvent cancel;
    run("cancelled", cancel.options(), [&](Peer& peer) {
        cancel.raise();
        wait_for_close(peer);
    });
}

void uploads_cut_short_were_not_submitted() {
    TempDir dir;
    const auto source = dir.file("a", pattern(16 * 1024 * 1024)); // More than sockets buffer.
    const auto failed = UploadOutcome::failed_before_submission;
    {
        Session session([](Peer& peer) { (void)peer.expect(); });
        CHECK(is(session->upload(source, "a"), failed, "", "connection_lost"));
        CHECK(!session->ready());
    }
    {
        Session session([](Peer& peer) {
            (void)peer.expect();
            peer.reply(Ready{"r1"});
            (void)peer.take(1000);
        });
        CHECK(is(session->upload(source, "a"), failed, "r1", "connection_lost"));
    }
    {
        std::promise<void> finished;
        Session session(
            [&](Peer& peer) {
                (void)peer.expect();
                peer.reply(Ready{"r1"});
                finished.get_future().wait(); // Read nothing, so the client stalls.
            },
            with_timeout(100ms));
        CHECK(is(session->upload(source, "a"), failed, "r1", "timeout"));
        finished.set_value();
    }
    {
        Session session([](Peer& peer) {
            (void)peer.expect();
            peer.reply(Ready{});
            CHECK(peer.rest().empty());
        });
        CHECK(is(session->upload(source, "a"), failed, "", "protocol_error"));
    }
    {
        // SUCCESS cannot arrive before the digest was sent.
        Session session([](Peer& peer) {
            (void)peer.expect();
            peer.write(frame(Ready{"r1"}) + frame(Success{"r1"}));
            (void)peer.rest();
        });
        CHECK(is(session->upload(source, "a"), failed, "r1", "protocol_error"));
    }
}

void uploads_can_be_cancelled() {
    TempDir dir;
    const auto source = dir.file("a", pattern(16 * 1024 * 1024));
    const auto size = fs::file_size(source);
    const auto failed = UploadOutcome::failed_before_submission;
    CancelEvent cancel;
    {
        // While READY is pending the only way out is to close, never CANCEL.
        Session session(
            [&](Peer& peer) {
                (void)peer.expect();
                cancel.raise();
                CHECK(peer.rest().empty());
            },
            cancel.options());
        CHECK(is(session->upload(source, "a"), failed, "", "cancelled"));
        CHECK(!session->ready());
        cancel.drain();
    }
    {
        // The peer keeps reading, so the client never has to wait for the socket.
        Session session(
            [&](Peer& peer) {
                (void)peer.expect();
                peer.reply(Ready{"r1"});
                (void)peer.take(1000);
                cancel.raise();
                CHECK(1000 + peer.rest().size() < size);
            },
            cancel.options());
        CHECK(is(session->upload(source, "a"), failed, "r1", "cancelled"));
    }
    {
        // Cancelled before it starts, an operation leaves the session alone.
        Session session(expect_empty_list, cancel.options());
        CHECK(is(session->upload(source, "a"), failed, "", "cancelled"));
        cancel.drain();
        CHECK(lists_nothing(*session));
    }
}

// The size is fixed by UPLOAD. A file that no longer matches must never get a digest.
void changing_sources_are_never_submitted() {
    const auto original = pattern(100'000);
    const std::function<void(const fs::path&)> changes[] = {
        [](const fs::path& path) { fs::resize_file(path, 70'000); },
        [](const fs::path& path) { fs::resize_file(path, 0); },
        [](const fs::path& path) { std::ofstream(path, std::ios::app) << "more"; },
        [](const fs::path& path) { std::fstream(path) << "same size, other bytes"; },
    };
    for (const auto& change : changes) {
        TempDir dir;
        const auto source = dir.file("a", original);
        fs::last_write_time(source, fs::file_time_type::clock::now() - 1h);
        Session session([&](Peer& peer) {
            CHECK((peer.expect() == Message{Upload{"a", original.size()}}));
            change(source);
            peer.reply(Ready{"r1"});
            CHECK(peer.rest().size() <= original.size());
        });
        CHECK(is(session->upload(source, "a"), UploadOutcome::failed_before_submission, "r1",
                 "source_changed"));
        CHECK(!session->ready());
    }
}

// Files under /proc report size zero but have content.
void misreported_size_is_never_submitted() {
    Session session([](Peer& peer) {
        CHECK((peer.expect() == Message{Upload{"a", 0}}));
        peer.reply(Ready{"r1"});
        CHECK(peer.rest().empty());
    });
    CHECK(is(session->upload("/proc/self/status", "a"), UploadOutcome::failed_before_submission,
             "r1", "source_changed"));
}

// Replacing the path does not matter, because the source is opened once.
void replaced_source_sends_the_opened_file() {
    TempDir dir;
    const auto source = dir.file("a", "abc");
    const auto other = dir.file("b", "other bytes");
    Session session([&](Peer& peer) {
        (void)peer.expect();
        fs::rename(other, source);
        peer.reply(Ready{"r1"});
        CHECK(peer.take(3) == "abc");
        CHECK(peer.take(32) == abc_digest);
        peer.reply(Success{"r1"});
    });
    CHECK(is(session->upload(source, "a"), UploadOutcome::published, "r1", ""));
}

bool is(const DownloadOutcome& outcome, DownloadOutcome::Kind kind, std::string_view code) {
    return outcome.kind == kind && outcome.code == code;
}

// Offer a file and wait for the client's READY.
void offer(Peer& peer, const FileInfo& info) {
    CHECK(peer.expect() == Message{Download{info.filename}});
    peer.reply(info);
    CHECK(peer.expect() == Message{Ready{}});
}

void download_round_trip(const std::string& payload, std::string_view digest, IoCaps caps) {
    TempDir dir;
    const auto destination = dir.path / "local name";
    const FileInfo info{"a", payload.size(), "r1"};
    Session session(
        [&](Peer& peer) {
            CHECK(peer.expect() == Message{Download{"a"}});
            peer.reply(info);
            CHECK(peer.expect() == Message{Ready{}});
            CHECK(!fs::exists(destination));
            peer.write(payload + std::string(digest));
            expect_empty_list(peer);
        },
        Session::idle(), caps);
    const auto outcome = session->download("a", destination);
    CHECK(is(outcome, DownloadOutcome::saved, ""));
    CHECK(outcome.info == info);
    CHECK(contents(destination) == payload);
    CHECK(dir.entries() == 1);
    CHECK(lists_nothing(*session));
}

void downloads_save_exact_bytes() {
    download_round_trip("", empty_digest, {});
    download_round_trip("abc", abc_digest, {});
    download_round_trip("abc", abc_digest, {1, 1});
    const auto large = pattern(3 * 64 * 1024 + 17);
    download_round_trip(large, digest_of(large), {});
    download_round_trip(large, digest_of(large), {1000, 1});
}

void refused_download_keeps_the_session() {
    TempDir dir;
    Session session([](Peer& peer) {
        (void)peer.expect();
        peer.reply(ErrorReply{"NOT_FOUND"});
        expect_empty_list(peer);
    });
    CHECK(is(session->download("a", dir.path / "a"), DownloadOutcome::rejected, "NOT_FOUND"));
    CHECK(is(session->download("a/b", dir.path / "a"), DownloadOutcome::failed, "INVALID_NAME"));
    CHECK(dir.entries() == 0);
    CHECK(lists_nothing(*session));
}

// Decline with CANCEL before any payload, and keep the session.
void declines(const fs::path& destination, std::string_view code, std::uint64_t size = 3) {
    Session session([&](Peer& peer) {
        (void)peer.expect();
        peer.reply(FileInfo{"a", size, "r1"});
        CHECK(peer.expect() == Message{Cancel{}});
        peer.reply(Success{});
        expect_empty_list(peer);
    });
    CHECK(is(session->download("a", destination), DownloadOutcome::declined, code));
    CHECK(lists_nothing(*session));
}

void unusable_destinations_are_declined() {
    TempDir dir;
    const auto existing = dir.file("existing", "precious");
    const auto dangling = dir.path / "dangling";
    fs::create_symlink(dir.path / "nowhere", dangling);
    declines(existing, "destination_exists");
    declines(dangling, "destination_exists");
    declines(dir.path, "destination_exists");
    declines(dir.path / "missing" / "a", "destination_unwritable");
    declines(existing / "a", "destination_unwritable");
    declines(dir.path / "", "destination_unwritable");
    declines("", "destination_unwritable");
    declines(dir.path / "a", "no_space", INT64_MAX);
    CHECK(contents(existing) == "precious");
    CHECK(!fs::exists(dir.path / "nowhere"));
    CHECK(dir.entries() == 2);

    if (geteuid() != 0) { // Permissions do not bind root.
        const auto sealed = dir.path / "sealed";
        fs::create_directory(sealed);
        fs::permissions(sealed, fs::perms::owner_read | fs::perms::owner_exec);
        declines(sealed / "a", "destination_unwritable");
        CHECK(fs::is_empty(sealed));
        fs::permissions(sealed, fs::perms::owner_all);
    }
}

// The destination appears after the check. The rename itself must refuse to replace it.
void late_destination_is_preserved() {
    TempDir dir;
    const auto destination = dir.path / "a";
    Session session([&](Peer& peer) {
        offer(peer, {"a", 3, "r1"});
        dir.file("a", "precious");
        peer.write("abc" + std::string(abc_digest));
        expect_empty_list(peer);
    });
    CHECK(is(session->download("a", destination), DownloadOutcome::failed, "destination_exists"));
    CHECK(contents(destination) == "precious");
    CHECK(dir.entries() == 1);
    CHECK(lists_nothing(*session)); // The whole body was consumed, so the boundary is known.
}

void broken_downloads_leave_nothing() {
    const auto run = [](std::string_view code, ClientOptions options, Script body) {
        TempDir dir;
        Session session(
            [&](Peer& peer) {
                offer(peer, {"a", 3, "r1"});
                body(peer);
            },
            options);
        CHECK(is(session->download("a", dir.path / "a"), DownloadOutcome::failed, code));
        CHECK(dir.entries() == 0);
        CHECK(!session->ready());
    };
    const auto wait_for_close = [](Peer& peer) { CHECK(peer.rest().empty()); };
    // A plausible frame after a bad digest must not be read as one.
    run("digest_mismatch", Session::idle(), [&](Peer& peer) {
        peer.write("abd" + std::string(abc_digest) + frame(ListResult{}));
        (void)peer.rest();
    });
    run("connection_lost", Session::idle(), [](Peer& peer) { peer.write("ab"); });
    run("connection_lost", Session::idle(),
        [](Peer& peer) { peer.write("abc" + std::string(abc_digest.substr(0, 31))); });
    run("timeout", with_timeout(100ms), [&](Peer& peer) {
        peer.write("ab");
        wait_for_close(peer);
    });
    CancelEvent cancel;
    run("cancelled", cancel.options(), [&](Peer& peer) {
        peer.write("ab");
        cancel.raise();
        wait_for_close(peer);
    });
}

// Offers a file, then delivers its body without ever asking the client to wait. A real
// socket sometimes runs dry, which would hide a missing check between reads.
class EndlessBody : public Transport {
public:
    explicit EndlessBody(const CancelEvent& cancel) : cancel_(cancel) {}
    [[nodiscard]] int fd() const override { return cancel_.event.fd; }
    [[nodiscard]] IoStatus handshake() override { return IoStatus::ok; }
    [[nodiscard]] IoResult write(std::span<const std::byte> bytes) override {
        ++requests_;
        return {IoStatus::ok, bytes.size()};
    }
    [[nodiscard]] IoResult read(std::span<std::byte> buffer) override {
        if (requests_ == 0) {
            return {IoStatus::want_read, 0};
        }
        if (requests_ == 1) {
            const auto info = frame(FileInfo{"a", 1'000'000, "r1"});
            std::ranges::copy(std::as_bytes(std::span(info)), buffer.begin());
            return {IoStatus::ok, info.size()};
        }
        CHECK(!raised_); // The client read on after the cancellation.
        cancel_.raise();
        raised_ = true;
        std::ranges::fill(buffer.first(1000), std::byte{});
        return {IoStatus::ok, 1000};
    }

private:
    const CancelEvent& cancel_;
    int requests_ = 0;
    bool raised_ = false;
};

void busy_download_can_be_cancelled() {
    TempDir dir;
    CancelEvent cancel;
    Client client(std::make_unique<EndlessBody>(cancel), cancel.options());
    CHECK(is(client.download("a", dir.path / "a"), DownloadOutcome::failed, "cancelled"));
    CHECK(dir.entries() == 0);
}

void local_write_failure_leaves_nothing() {
    TempDir dir;
    std::promise<void> closed;
    const auto payload = pattern(300'000);
    // A file size limit makes the kernel refuse the write partway, like a full disk.
    rlimit original;
    CHECK(getrlimit(RLIMIT_FSIZE, &original) == 0);
    std::signal(SIGXFSZ, SIG_IGN);
    const rlimit limited{100'000, original.rlim_max};
    CHECK(setrlimit(RLIMIT_FSIZE, &limited) == 0);
    {
        Session session([&](Peer& peer) {
            offer(peer, {"a", payload.size(), "r1"});
            peer.write_until_closed(payload + digest_of(payload));
            (void)peer.rest();
            closed.set_value();
        });
        CHECK(is(session->download("a", dir.path / "a"), DownloadOutcome::failed,
                 "destination_unwritable"));
        CHECK(closed.get_future().wait_for(5s) == std::future_status::ready);
        CHECK(!session->ready());
    }
    CHECK(setrlimit(RLIMIT_FSIZE, &original) == 0);
    CHECK(dir.entries() == 0);
}

// A download that a power loss could undo is not reported as saved.
void unsynchronized_downloads_are_not_saved() {
    const auto kind_when = [](mode_t type, const fs::path& destination) {
        Session session([](Peer& peer) {
            offer(peer, {"a", 3, "r1"});
            peer.write("abc" + std::string(abc_digest));
            (void)peer.rest();
        });
        unsyncable_type = type;
        const auto outcome = session->download("a", destination);
        unsyncable_type = 0;
        return outcome.kind;
    };
    TempDir dir;
    CHECK(kind_when(S_IFREG, dir.path / "a") == DownloadOutcome::failed);
    CHECK(dir.entries() == 0);
    CHECK(kind_when(S_IFDIR, dir.path / "b") == DownloadOutcome::failed);
    CHECK(fs::exists(dir.path / "b")); // Synchronizing helps only once the name is there.
    CHECK(kind_when(0, dir.path / "c") == DownloadOutcome::saved);
}

DownloadOutcome
download_abc(const fs::path& destination, const std::function<void()>& before_body = [] {}) {
    Session session([&](Peer& peer) {
        offer(peer, {"a", 3, "r1"});
        before_body();
        peer.write("abc" + std::string(abc_digest));
        (void)peer.rest();
    });
    return session->download("a", destination);
}

// NFS and many FUSE filesystems cannot rename without replacing.
void downloads_need_no_exclusive_rename() {
    rename_error = EINVAL;
    {
        TempDir dir;
        CHECK(is(download_abc(dir.path / "a"), DownloadOutcome::saved, ""));
        CHECK(contents(dir.path / "a") == "abc");
        CHECK(dir.entries() == 1);
    }
    {
        TempDir dir;
        const auto outcome = download_abc(dir.path / "a", [&] { dir.file("a", "precious"); });
        CHECK(is(outcome, DownloadOutcome::failed, "destination_exists"));
        CHECK(contents(dir.path / "a") == "precious");
        CHECK(dir.entries() == 1);
    }
    {
        TempDir dir;
        const auto target = dir.path / "nowhere";
        const auto outcome =
            download_abc(dir.path / "a", [&] { fs::create_symlink(target, dir.path / "a"); });
        CHECK(is(outcome, DownloadOutcome::failed, "destination_exists"));
        CHECK(!fs::exists(target));
        CHECK(dir.entries() == 1);
    }
    {
        TempDir dir;
        unsyncable_type = S_IFREG;
        CHECK(download_abc(dir.path / "a").kind == DownloadOutcome::failed);
        CHECK(dir.entries() == 0);
        unsyncable_type = S_IFDIR;
        CHECK(is(download_abc(dir.path / "b"), DownloadOutcome::failed, "destination_unsynced"));
        CHECK(contents(dir.path / "b") == "abc");
        CHECK(dir.entries() == 1);
        unsyncable_type = 0;
    }
    rename_error = 0;
}

void failed_links_leave_nothing() {
    const auto fails = [](int error, std::string_view code) {
        TempDir dir;
        link_error = error;
        CHECK(is(download_abc(dir.path / "a"), DownloadOutcome::failed, code));
        link_error = 0;
        CHECK(dir.entries() == 0);
    };
    rename_error = EINVAL;
    fails(EPERM, "destination_unsupported");
    fails(EOPNOTSUPP, "destination_unsupported");
    fails(ENOSPC, "no_space");
    fails(EIO, "destination_unwritable");
    rename_error = EACCES;
    TempDir dir;
    CHECK(is(download_abc(dir.path / "a"), DownloadOutcome::failed, "destination_unwritable"));
    CHECK(dir.entries() == 0);
    rename_error = 0;
}

// The file is in place then, so the download counts and the caller learns what is left.
void leftover_temporary_files_are_reported() {
    rename_error = EINVAL;
    TempDir dir;
    CHECK(download_abc(dir.path / "a").leftover.empty());

    unlink_error = EIO;
    const auto saved = download_abc(dir.path / "b");
    CHECK(is(saved, DownloadOutcome::saved, ""));
    CHECK(contents(dir.path / "b") == "abc");
    CHECK(saved.leftover.parent_path() == dir.path && fs::exists(saved.leftover));
    CHECK(dir.entries() == 3);

    unsyncable_type = S_IFDIR;
    const auto unsynced = download_abc(dir.path / "c");
    unsyncable_type = 0;
    CHECK(is(unsynced, DownloadOutcome::failed, "destination_unsynced"));
    CHECK(fs::exists(unsynced.leftover));

    unlink_error = ENOENT; // Somebody else removed it.
    CHECK(download_abc(dir.path / "d").leftover.empty());
    unlink_error = 0;
    rename_error = 0;
}

// The server's name is never part of a local path. A usable but different name means the
// server offered another file.
void server_filename_never_reaches_the_disk() {
    const std::string offers[] = {
        frame(FileInfo{"evil", 3, "r1"}),
        "TCLI\x01\x07\x00\x00\x00\x00\x00\x37"
        "{\"filename\":\"../evil\",\"file_size\":3,\"revision_id\":\"r1\"}"s,
    };
    for (const auto& bytes : offers) {
        TempDir dir;
        fs::create_directory(dir.path / "inner");
        Session session([&](Peer& peer) {
            (void)peer.expect();
            peer.write(bytes);
            CHECK(peer.rest().empty()); // Neither READY nor CANCEL.
        });
        CHECK(is(session->download("a", dir.path / "inner" / "a"), DownloadOutcome::failed,
                 "protocol_error"));
        CHECK(!session->ready());
        CHECK(fs::is_empty(dir.path / "inner"));
        CHECK(dir.entries() == 1);
    }
}

} // namespace

int main() {
    sha256_matches_published_vectors();
    login_opens_the_session();
    refused_login_closes_the_session();
    listing_follows_every_page();
    listing_must_advance();
    broken_replies_close_the_session();
    unsolicited_frames_close_the_session();
    silence_times_out_but_progress_does_not();
    disconnect_says_goodbye();
    uploads_send_exact_bytes();
    refused_upload_keeps_the_session();
    local_upload_problems_send_nothing();
    lost_upload_results_are_unknown();
    uploads_cut_short_were_not_submitted();
    uploads_can_be_cancelled();
    changing_sources_are_never_submitted();
    misreported_size_is_never_submitted();
    replaced_source_sends_the_opened_file();
    downloads_save_exact_bytes();
    refused_download_keeps_the_session();
    unusable_destinations_are_declined();
    late_destination_is_preserved();
    broken_downloads_leave_nothing();
    busy_download_can_be_cancelled();
    local_write_failure_leaves_nothing();
    unsynchronized_downloads_are_not_saved();
    downloads_need_no_exclusive_rename();
    failed_links_leave_nothing();
    leftover_temporary_files_are_reported();
    server_filename_never_reaches_the_disk();
}
