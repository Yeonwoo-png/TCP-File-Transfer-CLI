#include "check.hpp"
#include "loopback.hpp"

#include "../src/peer_address.hpp"

#include <tcli/sha256.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sqlite3.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

// Fails one allocation of a payload buffer. No other test uses this buffer size.
constexpr std::size_t scarce_buffer_size = 54'321;
std::atomic<int> scarce_allocations = -1; // How many still succeed. Negative for all.

} // namespace

void* operator new[](std::size_t size) {
    if (size == scarce_buffer_size && scarce_allocations >= 0 && scarce_allocations-- == 0) {
        throw std::bad_alloc();
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size)) {
        return memory;
    }
    throw std::bad_alloc();
}
void operator delete[](void* memory) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;
using test::Gate;
using test::IoCaps;
using test::Loopback;
using test::LoopbackOptions;

std::string frame(const Message& message) {
    return std::get<std::string>(encode(message));
}

std::string digest_of(std::string_view bytes) {
    Sha256 hash;
    hash.update(std::as_bytes(std::span(bytes)));
    const auto digest = hash.finish();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

// Bytes without a short period, so that a swapped or repeated buffer shows.
std::string pattern(std::size_t size) {
    std::string bytes(size, '\0');
    std::uint32_t state = 1;
    for (char& byte : bytes) {
        state = state * 1664525 + 1013904223;
        byte = static_cast<char>(state >> 24);
    }
    return bytes;
}

// A raw blocking socket, for what the real client refuses to do. Receiving has a guard, so
// that a broken server fails the test instead of hanging it.
class Raw {
public:
    explicit Raw(const Loopback& server) : socket_(server.connect()) {
        const timeval guard{10, 0};
        CHECK(setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &guard, sizeof guard) == 0);
        CHECK(setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &guard, sizeof guard) == 0);
    }
    Raw(const Loopback& server, const std::string& user) : Raw(server) {
        write(frame(Auth{"token-" + user}));
        CHECK(expect() == Message{Success{}});
    }
    ~Raw() { close(); }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;

    void write(std::string_view bytes) {
        CHECK(send(socket_, bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
              static_cast<ssize_t>(bytes.size()));
    }

    // The next frame, and nothing after it.
    Message expect() {
        while (true) {
            const auto result = decoder_.feed(take(1));
            if (const auto* message = std::get_if<Message>(&result.outcome)) {
                return *message;
            }
            CHECK(std::holds_alternative<NeedMore>(result.outcome));
        }
    }

    Message ask(const Message& request) {
        write(frame(request));
        return expect();
    }

    // Asks for an upload that must be accepted and returns its revision ID.
    std::string start_upload(const std::string& name, std::uint64_t size) {
        const auto reply = ask(Upload{name, size});
        const auto* ready = std::get_if<Ready>(&reply);
        CHECK(ready && ready->revision_id);
        return *ready->revision_id;
    }

    std::string take(std::size_t size) {
        std::string bytes(size, '\0');
        CHECK(recv(socket_, bytes.data(), size, MSG_WAITALL) == static_cast<ssize_t>(size));
        return bytes;
    }

    // The server closed, or reset, without sending another byte.
    bool ended() {
        char byte;
        const auto count = recv(socket_, &byte, 1, 0);
        return count == 0 || (count < 0 && errno == ECONNRESET);
    }

    // The server sent nothing for a moment.
    bool silent() {
        pollfd wait{socket_, POLLIN, 0};
        return poll(&wait, 1, 50) == 0;
    }

    void close() {
        if (socket_ >= 0) {
            ::close(std::exchange(socket_, -1));
        }
    }

    void reset() {
        const linger abort{1, 0};
        CHECK(setsockopt(socket_, SOL_SOCKET, SO_LINGER, &abort, sizeof abort) == 0);
        close();
    }

private:
    int socket_;
    Decoder decoder_;
};

Message error(const char* code) {
    return ErrorReply{code};
}

bool lists_nothing(Client& client) {
    const auto page = client.list_page();
    const auto* result = std::get_if<ListResult>(&page);
    return result && *result == ListResult{};
}

std::vector<FileInfo> entries_of(Client& client) {
    const auto all = client.list_all();
    CHECK(std::holds_alternative<std::vector<FileInfo>>(all));
    return std::get<std::vector<FileInfo>>(all);
}

// What a new session of this user sees.
std::vector<FileInfo> visible(const Loopback& server, std::string_view user = "alice") {
    auto client = server.login(user);
    return entries_of(client);
}

// Local files for the real client.
class Files {
public:
    fs::path write(const std::string& name, std::string_view bytes) const {
        const auto path = directory_.path() / name;
        std::ofstream(path, std::ios::binary) << bytes;
        return path;
    }
    fs::path path(const std::string& name) const { return directory_.path() / name; }
    static std::string read(const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        CHECK(file.is_open());
        return {std::istreambuf_iterator<char>(file), {}};
    }
    bool holds_only(std::size_t count) const {
        return std::distance(fs::directory_iterator(directory_.path()), {}) ==
               static_cast<std::ptrdiff_t>(count);
    }

private:
    test::TempDirectory directory_;
};

// The server used no more than a sliver of the time it was given.
void expect_no_spin(Loopback& server) {
    const auto before = server.cpu_time();
    std::this_thread::sleep_for(200ms);
    CHECK(server.cpu_time() - before < 50ms);
}

bool no_connections(const ServerStats& now) {
    return now.connections == 0;
}

LoopbackOptions with(Limits limits) {
    LoopbackOptions options;
    options.limits = std::move(limits);
    return options;
}

// Holds storage workers of a server until held_storage opens. One user gets half of them.
class HeldWorkers {
public:
    HeldWorkers(Loopback& server, int workers) {
        for (int i = 0; i < workers; ++i) {
            sessions_.push_back(std::make_unique<Raw>(server, "held"));
        }
        test::held_storage.close();
        for (auto& session : sessions_) {
            session->write(frame(List{}));
        }
        test::held_storage.await_arrivals(workers);
    }

private:
    std::vector<std::unique_ptr<Raw>> sessions_;
};

// Sessions

void login_opens_a_session_that_lists_and_leaves() {
    Loopback server;
    auto client = server.login("alice");
    CHECK(lists_nothing(client));
    CHECK(lists_nothing(client));
    client.disconnect();
    server.await(no_connections);
}

void a_disconnect_closes_the_session() {
    Loopback server;
    Raw peer(server, "alice");
    peer.write(frame(Disconnect{}));
    CHECK(peer.ended());
}

void refused_logins_close_the_session() {
    Loopback server;
    auto client = server.client();
    const auto refused = client.login("wrong");
    CHECK(refused && refused->from_server && refused->code == "FORBIDDEN");
    CHECK(!client.ready());

    Raw malformed(server);
    malformed.write("TCLI\x01\x01\x00\x00\x00\x00\x00\x02{]"s);
    CHECK(malformed.expect() == error("INVALID_REQUEST"));
    CHECK(malformed.ended());

    Raw eager(server);
    eager.write(frame(List{}));
    CHECK(eager.ended());
}

void an_invalid_limit_is_refused() {
    test::TempDirectory root;
    Store store(root.path() / "store");
    test::FakeIdentities identities;
    Limits limits;
    const auto refused = [&](const Limits& wrong) {
        try {
            Server server(socket(AF_INET, SOCK_STREAM, 0), LoopbackOptions::plain(), identities,
                          store, wrong);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    limits.transfers = 0;
    CHECK(refused(limits));
    limits = {};
    limits.min_transfer_rate = 0;
    CHECK(refused(limits));
    limits.min_transfer_rate = UINT64_MAX / 1'000; // Times 60'000 ms this wraps around.
    CHECK(refused(limits));
}

// Transfers

void files_of_every_size_round_trip(IoCaps server_caps, IoCaps client_caps) {
    LoopbackOptions options;
    options.limits.buffer_size = 1000;
    options.transports = LoopbackOptions::plain(server_caps);
    Loopback server(std::move(options));
    Files files;
    auto client = server.login("alice", {}, client_caps);
    std::vector<FileInfo> expected;
    for (const std::size_t size : {0u, 1u, 999u, 1000u, 1001u, 2000u, 2001u, 3000u, 54'321u}) {
        const auto name = std::to_string(100'000 + size);
        const auto bytes = pattern(size);
        const auto uploaded = client.upload(files.write(name, bytes), name);
        CHECK(uploaded.kind == UploadOutcome::published);
        const auto copy = files.path(name + ".copy");
        CHECK(client.download(name, copy).kind == DownloadOutcome::saved);
        CHECK(Files::read(copy) == bytes);
        expected.push_back({name, size, uploaded.revision_id});
    }
    CHECK(entries_of(client) == expected);
    CHECK(server.server().stats().peak_payload_buffers == 2);
    CHECK(server.server().stats().payload_buffers == 0);
}

void a_large_file_uses_two_buffers() {
    Loopback server;
    Files files;
    auto client = server.login("alice");
    const auto bytes = pattern(20'000'000);
    CHECK(client.upload(files.write("big", bytes), "big").kind == UploadOutcome::published);
    CHECK(client.download("big", files.path("copy")).kind == DownloadOutcome::saved);
    CHECK(Files::read(files.path("copy")) == bytes);
    CHECK(server.server().stats().peak_payload_buffers == 2);
}

void an_existing_name_keeps_its_bytes() {
    Loopback server;
    Files files;
    auto client = server.login("alice");
    const auto first = client.upload(files.write("one", "first"), "a");
    const auto second = client.upload(files.write("two", "second"), "a");
    CHECK(second.kind == UploadOutcome::rejected && second.code == "ALREADY_EXISTS");
    CHECK(client.download("a", files.path("copy")).kind == DownloadOutcome::saved);
    CHECK(Files::read(files.path("copy")) == "first");

    // An existing local file is not replaced either, and the session goes on.
    const auto declined = client.download("a", files.path("two"));
    CHECK(declined.kind == DownloadOutcome::declined && declined.code == "destination_exists");
    CHECK(Files::read(files.path("two")) == "second");
    CHECK((entries_of(client) == std::vector{FileInfo{"a", 5, first.revision_id}}));

    // Another user has a namespace of her own.
    auto other = server.login("bob");
    CHECK(other.download("a", files.path("bob")).code == "NOT_FOUND");
    CHECK(other.upload(files.path("two"), "a").kind == UploadOutcome::published);
}

void listing_returns_every_entry_once() {
    Loopback server;
    Raw peer(server, "alice");
    std::vector<FileInfo> expected;
    for (int i = 0; i < 101; ++i) {
        const auto name = std::to_string(1000 + i);
        const auto revision = peer.start_upload(name, 0);
        peer.write(digest_of(""));
        CHECK(peer.expect() == Message{Success{revision}});
        expected.push_back({name, 0, revision});
    }
    auto client = server.login("alice");
    const auto page = std::get<ListResult>(client.list_page());
    CHECK(page.entries.size() == 100 && page.next_cursor);
    CHECK(entries_of(client) == expected);
    CHECK(peer.ask(List{"zz"}) == error("INVALID_CURSOR"));
}

// Reservations and finalization

void one_name_has_one_uploader() {
    Loopback server;
    Raw first(server, "alice"), second(server, "alice");
    const auto revision = first.start_upload("a", 3);
    CHECK(second.ask(Upload{"a", 3}) == error("NAME_BUSY"));
    CHECK(second.ask(Download{"a"}) == error("NOT_FOUND"));

    // One digest byte short is not a submission.
    first.write("abc" + digest_of("abc").substr(0, 31));
    first.close();
    server.await_idle();
    CHECK(visible(server).empty());

    CHECK(second.start_upload("a", 3) != revision);
    second.write("abc" + digest_of("abc"));
    CHECK(std::holds_alternative<Success>(second.expect()));
    CHECK(second.ask(Upload{"a", 3}) == error("ALREADY_EXISTS"));
}

// The final reply is lost while publication is paused. Only the revision ID tells.
void a_lost_reply_is_settled_by_the_revision() {
    Gate finalizing;
    finalizing.close();
    LoopbackOptions options;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::renamed) {
            finalizing.pass();
        }
    };
    Loopback server(std::move(options));
    Files files;
    ClientOptions impatient;
    impatient.timeout = 300ms;
    auto client = server.login("alice", impatient);
    const auto outcome = client.upload(files.write("a", "abc"), "a");
    CHECK(outcome.kind == UploadOutcome::unknown && outcome.code == "timeout");
    CHECK(!outcome.revision_id.empty());
    finalizing.await_arrivals(1);
    server.await(no_connections);

    CHECK(visible(server).empty());
    Raw rival(server, "alice");
    CHECK(rival.ask(Upload{"a", 1}) == error("NAME_BUSY"));
    CHECK(server.server().stats().transfers == 1); // It outlives its connection.
    finalizing.open();
    server.await_idle();
    CHECK((visible(server) == std::vector{FileInfo{"a", 3, outcome.revision_id}}));
}

void a_wrong_digest_closes_and_discards() {
    for (const auto& payload : {"abc"s, pattern(5000)}) {
        LoopbackOptions options;
        options.limits.buffer_size = 1000;
        Loopback server(std::move(options));
        Raw peer(server, "alice");
        const auto revision = peer.start_upload("a", payload.size());
        peer.write(payload + digest_of("other") + frame(Upload{"command", 0}));
        CHECK(peer.ended());
        server.await_idle();
        CHECK(visible(server).empty());

        Raw again(server, "alice");
        const auto fresh = again.start_upload("a", 3);
        CHECK(fresh != revision);
        again.write("abc" + digest_of("abc"));
        CHECK(again.expect() == Message{Success{fresh}});
        CHECK((visible(server) == std::vector{FileInfo{"a", 3, fresh}}));
    }
    // Without anything after the digest there is no ERROR either.
    Loopback server;
    Raw peer(server, "alice");
    (void)peer.start_upload("a", 0);
    peer.write(digest_of("x"));
    CHECK(peer.ended());
}

// Both buffers are full and the only worker is busy, so the last bytes are still in the
// socket when the client goes. They complete the submission all the same.
void bytes_left_behind_by_a_disconnect_count(bool reset, bool complete) {
    LoopbackOptions options;
    options.limits.buffer_size = 1000;
    options.limits.workers = 1;
    Loopback server(std::move(options));
    const auto payload = pattern(7500);
    std::string revision;
    {
        Raw peer(server, "alice");
        revision = peer.start_upload("a", payload.size());
        const HeldWorkers held(server, 1);
        peer.write(payload + digest_of(payload).substr(0, complete ? 32 : 31));
        // Neither a paused read nor the hangup behind it may keep the loop busy.
        expect_no_spin(server);
        if (reset) {
            peer.reset();
        } else {
            peer.close();
        }
        expect_no_spin(server);
        CHECK(server.server().stats().payload_buffers == 2);
        test::held_storage.open();
        server.await_idle();
    }
    std::vector<FileInfo> expected;
    if (complete) {
        expected.push_back({"a", 7500, revision});
    }
    CHECK(visible(server) == expected);
    if (complete) {
        Files files;
        auto client = server.login("alice");
        CHECK(client.download("a", files.path("a")).kind == DownloadOutcome::saved);
        CHECK(Files::read(files.path("a")) == payload);
    }
}

// Framing

void bad_requests_leave_the_session_usable() {
    Limits limits;
    limits.max_file_size = 1000;
    Loopback server(with(limits));
    Raw peer(server, "alice");
    const auto upload = [](const std::string& json) {
        return "TCLI\x01\x02\x00\x00\x00\x00\x00"s + static_cast<char>(json.size()) + json;
    };
    const std::pair<std::string, const char*> cases[] = {
        {upload("{]"), "INVALID_REQUEST"},
        {upload(R"({"filename":"a"})"), "INVALID_REQUEST"},
        {upload(R"({"filename":"a","file_size":-1})"), "INVALID_REQUEST"},
        {upload(R"({"filename":"a","file_size":1.5})"), "INVALID_REQUEST"},
        {upload(R"({"filename":"..","file_size":1})"), "INVALID_NAME"},
        {upload(R"({"filename":"a","file_size":1001})"), "TOO_LARGE"},
    };
    for (const auto& [bytes, code] : cases) {
        peer.write(bytes);
        CHECK(peer.expect() == error(code));
    }
    const auto long_name = R"({"filename":")" + std::string(256, 'x') + R"("})";
    peer.write("TCLI\x01\x03\x00\x00\x00\x00\x01"s + static_cast<char>(long_name.size() - 256) +
               long_name);
    CHECK(peer.expect() == error("INVALID_NAME"));
    CHECK(peer.ask(List{}) == Message{ListResult{}});
    CHECK(server.server().stats().peak_payload_buffers == 0);
}

void a_full_disk_leaves_the_session_usable() {
    Limits limits;
    limits.max_file_size = INT64_MAX;
    Loopback server(with(limits));
    Raw peer(server, "alice");
    CHECK(peer.ask(Upload{"a", INT64_MAX}) == error("NO_SPACE"));
    CHECK(peer.ask(List{}) == Message{ListResult{}});
    (void)peer.start_upload("a", 1); // The name is free again.
}

void broken_framing_closes_the_session() {
    Loopback server;
    const std::string cases[] = {
        "TCLI\x01\x04\x00\x00\x00\x01\x00\x01"s, // 65,537 bytes of metadata, none of them sent.
        "XCLI\x01\x04\x00\x00\x00\x00\x00\x02"s,
        "TCLI\x02\x04\x00\x00\x00\x00\x00\x02"s,
        "TCLI\x01\x0c\x00\x00\x00\x00\x00\x02"s,
        "TCLI\x01\x04\x00\x01\x00\x00\x00\x02"s,
        frame(Cancel{}),            // Nothing to cancel.
        frame(Success{}),           // Not a client's frame.
        frame(Auth{"token-alice"}), // Already logged in.
    };
    for (const auto& bytes : cases) {
        Raw peer(server, "alice");
        peer.write(bytes);
        CHECK(peer.ended());
    }
    server.await(no_connections);
}

// Bytes that come before the server's reply are neither a body nor the next request.
void early_bytes_close_the_session() {
    Loopback server;
    const auto body = "abc" + digest_of("abc");
    for (const auto& bytes : {frame(Upload{"a", 3}) + body, frame(List{}) + frame(List{}),
                              frame(Download{"a"}) + frame(Ready{}),
                              "TCLI\x01\x04\x00\x00\x00\x00\x00\x02{]"s + frame(List{})}) {
        Raw peer(server, "alice");
        peer.write(bytes);
        CHECK(peer.ended());
    }
    Raw login(server);
    login.write(frame(Auth{"token-alice"}) + frame(List{}));
    CHECK(login.ended());

    // The same in two writes, while the request is with a worker.
    for (auto* const gate : {&server.identities.admission, &test::held_storage}) {
        for (const Message& request :
             {Message{Upload{"a", 3}}, Message{List{}}, Message{Download{"a"}}}) {
            Raw peer(server, "held");
            gate->close();
            peer.write(frame(request));
            gate->await_arrivals(1);
            peer.write(body);
            CHECK(peer.ended());
            gate->open();
            server.await_idle();
        }
    }
    CHECK(visible(server, "held").empty());
    CHECK(visible(server).empty());

    // A client may not speak during a download body either.
    Raw uploader(server, "alice");
    (void)uploader.start_upload("big", 8'000'000);
    const auto big = pattern(8'000'000);
    uploader.write(big + digest_of(big));
    CHECK(std::holds_alternative<Success>(uploader.expect()));
    CHECK(std::holds_alternative<FileInfo>(uploader.ask(Download{"big"})));
    uploader.write(frame(Ready{}));
    uploader.write(frame(List{}));
    server.await(no_connections);
}

// Downloads

void a_download_waits_for_ready() {
    Loopback server;
    Raw peer(server, "alice");
    for (const auto& bytes : {""s, "abc"s}) {
        const auto name = "n" + std::to_string(bytes.size());
        const auto revision = peer.start_upload(name, bytes.size());
        peer.write(bytes + digest_of(bytes));
        CHECK(peer.expect() == Message{Success{revision}});

        const Message info = FileInfo{name, bytes.size(), revision};
        CHECK(peer.ask(Download{name}) == info);
        CHECK(peer.silent());
        CHECK(peer.ask(Cancel{}) == Message{Success{}});
        CHECK(server.server().stats().transfers == 0);
        CHECK(server.server().stats().payload_buffers == 0);
        CHECK(std::holds_alternative<ListResult>(peer.ask(List{})));

        CHECK(peer.ask(Download{name}) == info);
        peer.write(frame(Ready{}));
        CHECK(peer.take(bytes.size() + 32) == bytes + digest_of(bytes));
        // The slot is free by the time the client has the digest.
        CHECK(server.server().stats().transfers == 0);
        CHECK(std::holds_alternative<ListResult>(peer.ask(List{})));
    }
    // Neither a malformed READY nor another request answers FILE_INFO.
    for (const auto& answer : {"TCLI\x01\x06\x00\x00\x00\x00\x00\x02{]"s, frame(List{})}) {
        Raw other(server, "alice");
        CHECK(std::holds_alternative<FileInfo>(other.ask(Download{"n3"})));
        other.write(answer);
        CHECK(other.ended());
    }
    server.await_idle();
}

void an_interrupted_download_leaves_nothing() {
    Loopback server;
    Files files;
    auto client = server.login("alice");
    const auto bytes = pattern(8'000'000);
    CHECK(client.upload(files.write("a", bytes), "a").kind == UploadOutcome::published);

    Raw peer(server, "alice");
    CHECK(std::holds_alternative<FileInfo>(peer.ask(Download{"a"})));
    peer.write(frame(Ready{}));
    CHECK(peer.take(1000) == bytes.substr(0, 1000));
    peer.close();
    server.await_idle();

    // The stored file loses its tail. The client must not get an ERROR as file bytes.
    for (const auto& entry : fs::directory_iterator(server.root() / "store" / "objects")) {
        fs::permissions(entry.path(), fs::perms::owner_all);
        fs::resize_file(entry.path(), 100'000);
    }
    const auto outcome = client.download("a", files.path("copy"));
    CHECK(outcome.kind == DownloadOutcome::failed && outcome.code == "connection_lost");
    CHECK(files.holds_only(1));
    server.await_idle();
}

// Cancellation of a pending upload

void a_cancelled_upload_never_comes_back() {
    Loopback server;
    const auto leave = [&](Gate& gate, std::size_t transfers) {
        Raw early(server, "held");
        gate.close();
        early.write(frame(Upload{"a", 3}));
        gate.await_arrivals(1);
        early.close();
        server.await(no_connections);
        CHECK(server.server().stats().transfers == transfers);
        gate.open();
        server.await_idle();
    };
    const int before = test::storage_requests("held");
    leave(server.identities.admission, 0); // No slot before the user was checked.
    Raw(server, "bob").ask(List{});        // By now the check is handled.
    CHECK(test::storage_requests("held") == before);
    leave(test::held_storage, 1);
    CHECK(test::storage_requests("held") == before + 1);
    {
        Raw late(server, "held");
        late.write(frame(Upload{"a", 3}));
        server.await([](const ServerStats& now) { return now.payload_buffers == 2; });
        late.close(); // READY is on its way and nobody will read it.
        server.await_idle();
    }
    CHECK(server.server().stats().payload_buffers == 0);
    CHECK(visible(server, "held").empty());
    Raw fresh(server, "held");
    const auto revision = fresh.start_upload("a", 3);
    fresh.write("abc" + digest_of("abc"));
    CHECK(fresh.expect() == Message{Success{revision}});
    CHECK((visible(server, "held") == std::vector{FileInfo{"a", 3, revision}}));
}

// Capacity

void a_full_server_answers_busy() {
    LoopbackOptions options;
    options.limits.transfers = 1;
    Loopback server(std::move(options));
    Raw holder(server, "alice"), other(server, "alice");
    CHECK(server.server().stats().payload_buffers == 0); // Idle sessions cost none.
    (void)holder.start_upload("a", 3);
    CHECK(other.ask(Upload{"b", 1}) == error("SERVER_BUSY"));
    CHECK(other.ask(Download{"b"}) == error("SERVER_BUSY"));
    CHECK(other.ask(List{}) == Message{ListResult{}});
    CHECK(server.server().stats().payload_buffers == 2);
    holder.close();
    server.await_idle();
    CHECK(other.silent());
    (void)other.start_upload("b", 1);
}

void one_user_cannot_take_every_slot() {
    LoopbackOptions options;
    options.limits.transfers = 3;
    options.limits.transfers_per_user = 1;
    Loopback server(std::move(options));
    Raw holder(server, "alice"), second(server, "alice"), other(server, "bob");
    (void)holder.start_upload("a", 3);
    CHECK(second.ask(Upload{"b", 1}) == error("SERVER_BUSY"));
    CHECK(second.ask(Download{"b"}) == error("SERVER_BUSY"));
    (void)other.start_upload("a", 3);
    holder.close();
    server.await([](const ServerStats& now) { return now.transfers == 1; });
    (void)second.start_upload("b", 1);
}

// Otherwise one user could hold every slot by disconnecting while uploads are finalized.
void a_transfer_counts_until_its_slot_is_free() {
    Gate finalizing;
    finalizing.close();
    LoopbackOptions options;
    options.limits.transfers_per_user = 1;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced) {
            finalizing.pass();
        }
    };
    Loopback server(std::move(options));
    Raw gone(server, "alice"), next(server, "alice");
    (void)gone.start_upload("a", 3);
    gone.write("abc" + digest_of("abc"));
    finalizing.await_arrivals(1);
    gone.close();
    server.await([](const ServerStats& now) { return now.connections == 1; });
    CHECK(next.ask(Upload{"b", 1}) == error("SERVER_BUSY"));
    finalizing.open();
    server.await([](const ServerStats& now) { return now.transfers == 0; });
    (void)next.start_upload("b", 1);
}

int connect_from(const Loopback& server, const char* source) {
    const int socket = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(socket >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, source, &address.sin_addr) == 1);
    CHECK(::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0);
    server.connect_with(socket);
    return socket;
}

bool is_closed(int socket) {
    pollfd watched{socket, POLLIN, 0};
    char byte;
    return poll(&watched, 1, 5'000) == 1 && ::recv(socket, &byte, 1, 0) <= 0;
}

void one_address_cannot_take_every_connection() {
    LoopbackOptions options;
    options.limits.connections_per_address = 2;
    Loopback server(std::move(options));
    const int first = connect_from(server, "127.0.0.2");
    const int second = connect_from(server, "127.0.0.2");
    server.await([](const ServerStats& now) { return now.connections == 2; });
    const int third = connect_from(server, "127.0.0.2");
    CHECK(is_closed(third));
    CHECK(server.server().stats().connections == 2);
    CHECK(Raw(server, "alice").ask(List{}) == Message{ListResult{}}); // From 127.0.0.1.
    ::close(first);
    server.await([](const ServerStats& now) { return now.connections == 1; });
    const int fourth = connect_from(server, "127.0.0.2");
    server.await([](const ServerStats& now) { return now.connections == 2; });
    for (const int socket : {second, third, fourth}) {
        ::close(socket);
    }
}

std::string key_of(const char* text) {
    sockaddr_storage address{};
    auto& four = reinterpret_cast<sockaddr_in&>(address);
    auto& six = reinterpret_cast<sockaddr_in6&>(address);
    if (inet_pton(AF_INET, text, &four.sin_addr) == 1) {
        address.ss_family = AF_INET;
    } else {
        CHECK(inet_pton(AF_INET6, text, &six.sin6_addr) == 1);
        address.ss_family = AF_INET6;
    }
    return peer_key(address);
}

void addresses_are_grouped_by_who_controls_them() {
    CHECK(key_of("192.0.2.1") != key_of("192.0.2.2"));
    CHECK(key_of("::ffff:192.0.2.1") == key_of("192.0.2.1"));
    CHECK(key_of("::ffff:192.0.2.1") != key_of("::ffff:192.0.2.2"));
    CHECK(key_of("2001:db8:0:1::1") == key_of("2001:db8:0:1:ffff::2"));
    CHECK(key_of("2001:db8:0:1::1") != key_of("2001:db8:0:2::1"));
}

// Lines from several threads.
class LogLines {
public:
    Log sink() {
        return [this](std::string_view line) {
            const std::lock_guard lock(mutex_);
            lines_.emplace_back(line);
        };
    }
    std::vector<std::string> take() {
        const std::lock_guard lock(mutex_);
        return std::exchange(lines_, {});
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

void failures_are_logged_and_refusals_are_not() {
    LogLines lines;
    std::atomic<bool> sabotage = false;
    LoopbackOptions options;
    options.log = lines.sink();
    options.hooks.log = lines.sink();
    options.hooks.after_step = [&](PublishStep) {
        if (sabotage) {
            throw std::runtime_error("sabotaged");
        }
    };
    Loopback server(std::move(options));
    Raw peer(server, "alice");
    CHECK(peer.ask(Download{"missing"}) == error("NOT_FOUND"));
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == Message{Success{revision}});
    CHECK(peer.ask(Upload{"a", 1}) == error("ALREADY_EXISTS"));
    CHECK(lines.take().empty());

    for (const auto& entry : fs::directory_iterator(server.root() / "store" / "objects")) {
        fs::remove(entry.path());
    }
    peer.write(frame(Download{"a"}));
    CHECK(peer.ended());
    const auto missing = lines.take();
    CHECK(missing.size() == 1 && missing[0].starts_with("open object ") &&
          missing[0].ends_with(": No such file or directory"));

    sabotage = true;
    Raw second(server, "alice");
    (void)second.start_upload("b", 3);
    second.write("abc" + digest_of("abc"));
    CHECK(second.ended());
    CHECK(lines.take() == std::vector{"run a job: sabotaged"s});
}

void a_failed_allocation_gives_everything_back() {
    LoopbackOptions options;
    options.limits.transfers = 1;
    options.limits.buffer_size = scarce_buffer_size;
    Loopback server(std::move(options));
    Raw peer(server, "alice");
    for (const int succeed : {0, 1}) {
        scarce_allocations = succeed;
        CHECK(peer.ask(Upload{"a", 3}) == error("SERVER_BUSY"));
        CHECK(scarce_allocations == -1);
        const auto now = server.server().stats();
        CHECK(now.transfers == 0 && now.payload_buffers == 0);
    }
    const auto revision = peer.start_upload("a", 3); // Neither the slot nor the name is held.
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == Message{Success{revision}});
    scarce_allocations = 1;
    CHECK(peer.ask(Download{"a"}) == error("SERVER_BUSY"));
    CHECK(std::holds_alternative<FileInfo>(peer.ask(Download{"a"})));
}

// One worker, one queued job and one completion. Most jobs are refused at first.
void deferred_jobs_all_run() {
    LoopbackOptions options;
    options.limits.workers = 1;
    options.limits.queued_jobs = 1;
    options.limits.completions = 1;
    options.limits.buffer_size = 1000;
    Loopback server(std::move(options));
    Files files;
    const auto bytes = pattern(50'500);
    const auto source = files.write("source", bytes);
    std::vector<std::jthread> clients;
    for (int i = 0; i < 8; ++i) {
        clients.emplace_back([&, name = "f" + std::to_string(i)] {
            auto client = server.login("alice");
            CHECK(client.upload(source, name).kind == UploadOutcome::published);
            CHECK(client.download(name, files.path(name)).kind == DownloadOutcome::saved);
            CHECK(Files::read(files.path(name)) == bytes);
        });
    }
    clients.clear();
    CHECK(visible(server).size() == 8);
    const auto now = server.server().stats();
    CHECK(now.transfers == 0 && now.payload_buffers == 0 && now.peak_payload_buffers <= 16);
}

// The transfer's job was refused, then the client left. The job must not run later.
void a_cancelled_deferred_job_never_runs() {
    LoopbackOptions options;
    options.limits.workers = 1;
    options.limits.queued_jobs = 1;
    options.limits.completions = 1;
    Loopback server(std::move(options));
    Raw peer(server, "alice"), uploader(server, "alice");
    (void)uploader.start_upload("b", 3);
    const int before = test::storage_requests("alice");
    {
        const HeldWorkers held(server, 1);
        peer.write(frame(Upload{"a", 3}));
        server.await([](const ServerStats& now) { return now.transfers == 2; });
        peer.close();
        uploader.write("abc"); // Its write is deferred with the staged file inside.
        CHECK(uploader.silent());
        uploader.close();
        server.await([](const ServerStats& now) { return now.connections == 1; });
        test::held_storage.open();
        server.await_idle();
    }
    CHECK(test::storage_requests("alice") == before); // The upload of a never reached the store.
    CHECK(server.server().stats().payload_buffers == 0);
    Raw fresh(server, "alice");
    (void)fresh.start_upload("b", 3);
}

// Both jobs of a complete upload are refused at first. Losing the client does not cancel them.
void a_complete_upload_survives_deferral() {
    LoopbackOptions options;
    options.limits.workers = 1;
    options.limits.queued_jobs = 1;
    options.limits.completions = 1;
    Loopback server(std::move(options));
    Raw peer(server, "alice");
    const auto revision = peer.start_upload("a", 3);
    {
        const HeldWorkers held(server, 1);
        peer.write("abc" + digest_of("abc"));
        CHECK(peer.silent());
        peer.close();
        server.await([](const ServerStats& now) { return now.connections == 1; });
        test::held_storage.open();
        server.await_idle();
    }
    CHECK((visible(server) == std::vector{FileInfo{"a", 3, revision}}));
}

// Authorization

void a_revoked_user_is_refused_first() {
    LoopbackOptions options;
    options.limits.revocation_sweep = 60s; // The refusal itself has to end the session.
    options.limits.transfers = 1;
    Loopback server(std::move(options));
    Raw holder(server, "bob");
    (void)holder.start_upload("a", 3);
    const auto refused = [&](const std::string& request) {
        Raw peer(server, "alice");
        // Only now, so that login still succeeds.
        server.identities.revoke("alice");
        peer.write(request);
        CHECK(peer.expect() == error("FORBIDDEN"));
        CHECK(peer.ended());
        server.identities.restore("alice");
    };
    refused(frame(Upload{"a", 1})); // Not SERVER_BUSY.
    refused(frame(Download{"a"}));  // Not NOT_FOUND.
    refused(frame(List{}));
    refused("TCLI\x01\x02\x00\x00\x00\x00\x00\x02{]"s);
    holder.close();
    server.await_idle();
    refused(frame(Upload{"a", 1}));
    server.await_idle();
}

LoopbackOptions with_fast_checks(Log log = {}) {
    LoopbackOptions options;
    options.limits.revocation_sweep = 20ms;
    options.limits.buffer_size = 1000;
    options.log = std::move(log);
    return options;
}

// Every phase of a transfer ends, and what it held is free. Others go on.
void a_revocation_ends_sessions_and_transfers(bool replace_token) {
    LogLines lines;
    Loopback server(with_fast_checks(lines.sink()));
    const auto stored = pattern(20'000'000);
    Files files;
    {
        auto client = server.login("alice");
        CHECK(client.upload(files.write("a", stored), "stored").kind == UploadOutcome::published);
    }
    Raw idle(server, "alice"), waiting(server, "alice"), uploading(server, "alice"),
        offered(server, "alice"), downloading(server, "alice"), other(server, "bob");
    (void)waiting.start_upload("waiting", 3);
    (void)uploading.start_upload("uploading", 5'000);
    uploading.write(pattern(2'500));
    CHECK(std::holds_alternative<FileInfo>(offered.ask(Download{"stored"})));
    CHECK(std::holds_alternative<FileInfo>(downloading.ask(Download{"stored"})));
    downloading.write(frame(Ready{}));
    (void)downloading.take(1'000);
    const auto revision = other.start_upload("other", 3);

    replace_token ? server.identities.replace_token("alice") : server.identities.revoke("alice");
    CHECK(idle.ended());
    CHECK(waiting.ended());
    CHECK(uploading.ended());
    CHECK(offered.ended());
    server.await([](const ServerStats& now) { return now.connections == 1 && now.transfers == 1; });
    CHECK(lines.take() == std::vector<std::string>{"revocation: stopped transfers: 4"});

    other.write("abc" + digest_of("abc"));
    CHECK(other.expect() == Message{Success{revision}});
    if (!replace_token) {
        server.identities.restore("alice");
    }
    Raw again(server, "alice"); // With the new token.
    (void)again.start_upload("uploading", 3);
    const int seen = server.identities.checks("alice");
    server.await([&](const ServerStats&) { return server.identities.checks("alice") > seen + 2; });
    CHECK(server.server().stats().transfers == 1);
}

// It is published and answered before its session closes.
void a_revocation_spares_an_upload_that_arrived() {
    Gate publishing;
    publishing.close();
    auto options = with_fast_checks();
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced) {
            publishing.pass();
        }
    };
    Loopback server(std::move(options));
    Raw peer(server, "alice"), other(server, "bob");
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    publishing.await_arrivals(1);
    server.identities.revoke("alice");
    const int seen = server.identities.checks("bob");
    server.await([&](const ServerStats&) { return server.identities.checks("bob") > seen + 2; });
    CHECK(peer.silent());
    publishing.open();
    CHECK(peer.expect() == Message{Success{revision}});
    CHECK(peer.ended());
}

// Its session does not wait for the next check.
void a_spared_session_closes_after_its_answer() {
    Gate publishing;
    publishing.close();
    auto options = with_fast_checks();
    options.limits.revocation_sweep = 2s;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced) {
            publishing.pass();
        }
    };
    Loopback server(std::move(options));
    Raw peer(server, "alice"), idle(server, "alice");
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    publishing.await_arrivals(1);
    server.identities.revoke("alice");
    CHECK(idle.ended()); // The check is over, and the next one is two seconds away.
    const auto start = std::chrono::steady_clock::now();
    publishing.open();
    CHECK(peer.expect() == Message{Success{revision}});
    CHECK(peer.ended());
    CHECK(std::chrono::steady_clock::now() - start < 1s);
}

// Lookups that never return hold up requests, but not transfers that were admitted.
void a_stuck_user_database_spares_transfers() {
    Loopback server;
    Raw uploading(server, "alice"), offered(server, "alice"), storing(server, "alice");
    const auto stored = storing.start_upload("stored", 3);
    storing.write("abc" + digest_of("abc"));
    CHECK(storing.expect() == Message{Success{stored}});
    const auto revision = uploading.start_upload("a", 3);
    CHECK(std::holds_alternative<FileInfo>(offered.ask(Download{"stored"})));
    std::vector<std::unique_ptr<Raw>> asking;
    for (const auto* user : {"bob", "carol", "dave"}) {
        for (int i = 0; i < 4; ++i) {
            asking.push_back(std::make_unique<Raw>(server, user));
        }
    }
    server.identities.admission.close();
    for (auto& peer : asking) {
        peer->write(frame(List{}));
    }
    server.identities.admission.await_arrivals(1);
    uploading.write("abc" + digest_of("abc"));
    CHECK(uploading.expect() == Message{Success{revision}});
    offered.write(frame(Ready{}));
    CHECK(offered.take(3 + 32) == "abc" + digest_of("abc"));
    CHECK(asking.front()->silent());
    server.identities.admission.open();
    for (auto& peer : asking) {
        CHECK(peer->expect() == Message{ListResult{}});
    }
}

// A request that waits for storage ends without a reply, whatever ends the session.
enum class Ending { revocation, unanswered, stop };

void a_waiting_request_is_not_answered(Ending ending) {
    Gate publishing;
    publishing.close();
    auto options = with_fast_checks();
    options.limits.workers = 1;
    options.limits.unanswered_limit = 300ms;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced) {
            publishing.pass();
        }
    };
    Loopback server(std::move(options));
    Raw peer(server, "bob");
    const auto revision = peer.start_upload("a", 3);
    std::vector<std::unique_ptr<Raw>> waiting;
    for (int i = 0; i < 3; ++i) {
        waiting.push_back(std::make_unique<Raw>(server, "alice"));
    }
    peer.write("abc" + digest_of("abc"));
    publishing.await_arrivals(1); // The only storage worker.
    waiting[0]->write(frame(List{}));
    waiting[1]->write(frame(Upload{"b", 3}));
    waiting[2]->write(frame(Download{"a"}));
    // All three users were checked, as the last two hold a slot.
    server.await([](const ServerStats& now) { return now.transfers == 3; });
    CHECK(waiting[0]->silent());
    switch (ending) {
    case Ending::revocation:
        server.identities.revoke("alice");
        break;
    case Ending::unanswered:
        server.identities.break_down(true);
        break;
    case Ending::stop:
        server.server().stop();
        break;
    }
    for (auto& session : waiting) {
        CHECK(session->ended());
    }
    publishing.open();
    CHECK(peer.expect() == Message{Success{revision}});
    server.await_idle();
}

// Nobody is told FORBIDDEN, and what runs goes on until an answer comes.
void a_short_database_failure_ends_nothing() {
    Loopback server(with_fast_checks());
    Raw peer(server, "alice"), idle(server, "alice");
    const auto revision = peer.start_upload("a", 3);
    Raw stranger(server);
    std::vector<std::unique_ptr<Raw>> asking;
    const std::vector<std::string> requests{frame(List{}), frame(Upload{"b", 1}),
                                            frame(Download{"b"}),
                                            "TCLI\x01\x02\x00\x00\x00\x00\x00\x02{]"s};
    for (std::size_t i = 0; i < requests.size(); ++i) {
        asking.push_back(std::make_unique<Raw>(server, "bob"));
    }
    server.identities.break_down(true);
    stranger.write(frame(Auth{"token-alice"}));
    CHECK(stranger.ended());
    for (std::size_t i = 0; i < requests.size(); ++i) {
        asking[i]->write(requests[i]);
        CHECK(asking[i]->ended());
    }
    std::this_thread::sleep_for(100ms); // Several checks.
    server.identities.break_down(false);
    CHECK(idle.ask(List{}) == Message{ListResult{}});
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == Message{Success{revision}});
}

// Whether the checks fail or never return makes no difference.
void a_lasting_database_failure_ends_everything(bool hangs) {
    LogLines lines;
    auto options = with_fast_checks(lines.sink());
    options.limits.unanswered_limit = 400ms;
    Loopback server(std::move(options));
    Raw peer(server, "alice"), idle(server, "alice");
    (void)peer.start_upload("a", 3);
    const auto start = std::chrono::steady_clock::now();
    if (hangs) {
        server.identities.admission.close();
    } else {
        server.identities.break_down(true);
    }
    CHECK(peer.ended());
    CHECK(idle.ended());
    const auto took = std::chrono::steady_clock::now() - start;
    CHECK(took > 300ms && took < 900ms);
    server.await_idle();
    CHECK(lines.take() == std::vector<std::string>{"revocation: users could not be checked, "
                                                   "closed sessions: 2, stopped transfers: 1"});
    server.identities.admission.open();
    server.identities.break_down(false);
    Raw again(server, "alice");
    CHECK(again.ask(List{}) == Message{ListResult{}});
    std::this_thread::sleep_for(500ms); // The old failure does not count against it.
    CHECK(again.ask(List{}) == Message{ListResult{}});
    expect_no_spin(server);
}

// The limit passes while an upload is published. It is answered, and then its session ends too.
void a_spared_session_gets_no_second_period() {
    Gate publishing;
    publishing.close();
    auto options = with_fast_checks();
    options.limits.unanswered_limit = 1s;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced) {
            publishing.pass();
        }
    };
    Loopback server(std::move(options));
    Raw peer(server, "alice"), idle(server, "alice");
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    publishing.await_arrivals(1);
    server.identities.break_down(true);
    CHECK(idle.ended());
    const auto start = std::chrono::steady_clock::now();
    publishing.open();
    CHECK(peer.expect() == Message{Success{revision}});
    CHECK(peer.ended());
    CHECK(std::chrono::steady_clock::now() - start < 500ms);
}

// A broken or locked database answers nobody, so the first failure ends a check.
void a_check_stops_at_the_first_failure() {
    auto options = with_fast_checks();
    options.limits.revocation_sweep = 200ms;
    Loopback server(std::move(options));
    std::vector<std::unique_ptr<Raw>> sessions;
    for (int i = 0; i < 10; ++i) {
        sessions.push_back(std::make_unique<Raw>(server, "user" + std::to_string(i)));
    }
    server.identities.break_down(true);
    std::this_thread::sleep_for(700ms);
    const int answers = server.identities.unknown_answers();
    CHECK(answers >= 1 && answers <= 5); // One for each check.
}

// Whatever a check had to log about sessions that already ended is logged after this.
void flush_log(Loopback& server) {
    const Raw session(server, "carol"); // Only an open session is checked.
    const int seen = server.identities.checks("carol");
    server.await([&](const ServerStats&) { return server.identities.checks("carol") > seen + 1; });
}

// The end of an upload arrives after the loop last looked, and before it handles the check
// that found the user revoked.
void an_upload_that_arrived_unnoticed_is_spared(bool leaves) {
    static Gate loop; // Closed only while the loop is meant to stop in a read.
    class Stopping final : public test::PlainTransport {
    public:
        using PlainTransport::PlainTransport;
        IoResult read(std::span<std::byte> buffer) override {
            const auto result = PlainTransport::read(buffer);
            if (result.bytes == frame(Disconnect{}).size()) {
                loop.pass();
            }
            return result;
        }
    };
    LogLines lines;
    auto options = with_fast_checks(lines.sink());
    options.transports = [](int socket) { return std::make_unique<Stopping>(socket); };
    Loopback server(std::move(options));
    Raw peer(server, "alice"), other(server, "bob");
    const auto revision = peer.start_upload("a", 3);
    peer.write("a");
    server.identities.admission.close();
    server.identities.admission.await_arrivals(1); // The check is running.
    server.identities.revoke("alice");
    loop.close();
    other.write(frame(Disconnect{}));
    loop.await_arrivals(1);
    const int seen = server.identities.checks("bob");
    server.identities.admission.open();
    server.await([&](const ServerStats&) { return server.identities.checks("bob") > seen; });
    std::this_thread::sleep_for(50ms); // Its result is published before the bytes arrive.
    peer.write("bc" + digest_of("abc"));
    if (leaves) {
        peer.close();
    }
    std::this_thread::sleep_for(50ms);
    loop.open();
    if (!leaves) {
        CHECK(peer.expect() == Message{Success{revision}});
        CHECK(peer.ended());
    }
    server.await([](const ServerStats& now) { return now.connections == 0 && now.transfers == 0; });
    const auto page = server.store().list("alice", List{});
    CHECK((std::get<ListResult>(page).entries == std::vector{FileInfo{"a", 3, revision}}));
    flush_log(server);
    CHECK(lines.take().empty()); // No transfer was stopped.
}

// Only the digest is unsent when the user is found revoked, and now the socket takes it.
void a_download_that_completes_is_not_reported() {
    class Holding final : public test::PlainTransport {
    public:
        using PlainTransport::PlainTransport;
        IoResult write(std::span<const std::byte> bytes) override {
            if (bytes.size() == Digest{}.size() && !std::exchange(held_, true)) {
                return {IoStatus::want_read, 0}; // Nothing arrives, so only the check goes on.
            }
            return PlainTransport::write(bytes);
        }

    private:
        bool held_ = false;
    };
    LogLines lines;
    auto options = with_fast_checks(lines.sink());
    options.transports = [](int socket) { return std::make_unique<Holding>(socket); };
    Loopback server(std::move(options));
    Raw peer(server, "alice"), other(server, "bob");
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == Message{Success{revision}});
    CHECK(std::holds_alternative<FileInfo>(peer.ask(Download{"a"})));
    peer.write(frame(Ready{}));
    CHECK(peer.take(3) == "abc");
    CHECK(peer.silent());
    server.identities.revoke("alice");
    CHECK(peer.take(32) == digest_of("abc"));
    CHECK(peer.ended());
    flush_log(server);
    CHECK(lines.take().empty());
}

// Storage failures

void a_definitive_publication_failure_is_answered() {
    fs::path root;
    std::atomic<bool> sabotage = true;
    LoopbackOptions options;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced && sabotage) {
            for (const auto& entry : fs::directory_iterator(root / "store" / "objects")) {
                fs::remove(entry.path());
            }
        }
    };
    Loopback server(std::move(options));
    root = server.root();
    Raw peer(server, "alice");
    (void)peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == error("STORE_FAILED"));
    sabotage = false;
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == Message{Success{revision}});
}

// A fault beneath SQLite: once set, the WAL cannot be synchronized, so neither a commit nor
// the attempt to settle it succeeds.
std::atomic<bool> wal_dead = false;
sqlite3_io_methods real_wal;
sqlite3_vfs* real_vfs = nullptr;

int faulty_sync(sqlite3_file* file, int flags) {
    return wal_dead ? SQLITE_IOERR_FSYNC : real_wal.xSync(file, flags);
}

int faulty_open(sqlite3_vfs* vfs, const char* name, sqlite3_file* file, int flags, int* out_flags) {
    const int result = real_vfs->xOpen(vfs, name, file, flags, out_flags);
    if (result == SQLITE_OK && (flags & SQLITE_OPEN_WAL) != 0) {
        static const sqlite3_io_methods faulty = [&] {
            real_wal = *file->pMethods;
            auto methods = real_wal;
            methods.xSync = faulty_sync;
            return methods;
        }();
        file->pMethods = &faulty;
    }
    return result;
}

void install_faulty_vfs() {
    real_vfs = sqlite3_vfs_find(nullptr);
    static sqlite3_vfs faulty = *real_vfs;
    faulty.zName = "faulty";
    faulty.xOpen = faulty_open;
    CHECK(sqlite3_vfs_register(&faulty, 1) == SQLITE_OK);
}

void an_uncertain_commit_closes() {
    Loopback server;
    Raw peer(server, "alice"), rival(server, "alice");
    (void)peer.start_upload("a", 3);
    wal_dead = true;
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.ended());
    server.await_idle();
    CHECK(rival.ask(Upload{"a", 3}) == error("NAME_BUSY")); // Still unsettled.
    wal_dead = false;
}

// Timeouts

void slow_clients_time_out() {
    LoopbackOptions options;
    options.limits.login_timeout = 200ms;
    options.limits.idle_timeout = 400ms;
    options.limits.transfer_timeout = 200ms;
    Loopback server(std::move(options));
    const auto now = [] { return std::chrono::steady_clock::now(); };

    // A dribbled frame extends neither the login nor the idle deadline.
    const auto dribble = [&](Raw& peer, std::chrono::milliseconds limit) {
        const auto start = now();
        for (const char byte : frame(List{}).substr(0, 13)) {
            CHECK(now() - start < 5s);
            if (now() - start > limit / 2) {
                break;
            }
            peer.write({&byte, 1});
            std::this_thread::sleep_for(limit / 10);
        }
        CHECK(peer.ended());
        CHECK(now() - start > limit * 8 / 10 && now() - start < limit * 14 / 10 + 100ms);
    };
    Raw stranger(server);
    CHECK(stranger.ended());
    Raw idle(server, "alice");
    dribble(idle, 400ms);

    Raw peer(server, "alice");
    (void)peer.start_upload("a", 3);
    peer.write("ab");
    CHECK(peer.ended());
    server.await_idle();

    // A login with a slow worker counts against the login deadline.
    server.identities.login.close();
    Raw unlucky(server);
    unlucky.write(frame(Auth{"token-alice"}));
    CHECK(unlucky.ended());
    server.identities.login.open();

    Raw offered(server, "alice");
    const auto revision = offered.start_upload("a", 3);
    offered.write("abc" + digest_of("abc"));
    CHECK(offered.expect() == Message{Success{revision}});
    CHECK(std::holds_alternative<FileInfo>(offered.ask(Download{"a"})));
    CHECK(offered.ended());
    server.await_idle();
}

// 300 ms windows that need 300 bytes each.
LoopbackOptions with_minimum_rate(Log log = {}) {
    LoopbackOptions options;
    options.limits.transfer_timeout = 300ms;
    options.limits.min_transfer_rate = 1'000;
    options.limits.buffer_size = 100;
    options.log = std::move(log);
    return options;
}

// Writes until the server closes and returns how long that took.
std::chrono::milliseconds dribble_until_ended(Raw& peer) {
    const auto start = std::chrono::steady_clock::now();
    while (peer.silent()) { // Waits for 50 ms.
        peer.write("x");
        CHECK(std::chrono::steady_clock::now() - start < 5s);
    }
    CHECK(peer.ended());
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start);
}

void a_dribbled_upload_times_out() {
    LogLines lines;
    Loopback server(with_minimum_rate(lines.sink()));
    {
        Raw peer(server, "alice");
        (void)peer.start_upload("secret-name", 10'000);
        const auto took = dribble_until_ended(peer);
        CHECK(took > 200ms && took < 600ms);
    }
    server.await_idle(); // Its slot and its name are free again.
    const auto logged = lines.take();
    CHECK(logged.size() == 1);
    CHECK(logged[0].starts_with("upload timed out: "));
    CHECK(logged[0].ends_with(" bytes moved, below the minimum rate"));
    CHECK(logged[0].find("secret-name") == std::string::npos);
    CHECK(logged[0].find("alice") == std::string::npos);
    Raw again(server, "alice");
    (void)again.start_upload("secret-name", 1);
}

void a_fast_start_earns_no_credit() {
    Loopback server(with_minimum_rate());
    Raw peer(server, "alice");
    (void)peer.start_upload("a", 100'000);
    peer.write(pattern(50'000)); // Enough for 166 windows at the minimum rate.
    CHECK(dribble_until_ended(peer) < 700ms);
}

void enough_progress_renews_the_window() {
    Loopback server(with_minimum_rate());
    Raw peer(server, "alice");
    const auto bytes = pattern(4'000);
    const auto revision = peer.start_upload("a", bytes.size());
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t sent = 0; sent < bytes.size(); sent += 200) { // Twice the minimum rate.
        peer.write(std::string_view(bytes).substr(sent, 200));
        std::this_thread::sleep_for(100ms);
    }
    CHECK(std::chrono::steady_clock::now() - start > 3 * 300ms);
    peer.write(digest_of(bytes));
    CHECK(peer.expect() == Message{Success{revision}});
}

void a_dribbled_download_times_out() {
    LogLines lines;
    auto options = with_minimum_rate(lines.sink());
    options.limits.buffer_size = 64 * 1024; // Fills the kernel's buffers quickly.
    // The kernel would buffer more than this file otherwise.
    options.transports = [](int socket) {
        const int small = 1;
        CHECK(::setsockopt(socket, SOL_SOCKET, SO_SNDBUF, &small, sizeof small) == 0);
        return LoopbackOptions::plain()(socket);
    };
    Loopback server(std::move(options));
    const auto bytes = pattern(20'000'000);
    Files files;
    {
        auto client = server.login("alice");
        CHECK(client.upload(files.write("a", bytes), "a").kind == UploadOutcome::published);
    }
    Raw peer(server, "alice");
    CHECK(std::holds_alternative<FileInfo>(peer.ask(Download{"a"})));
    peer.write(frame(Ready{}));
    const auto start = std::chrono::steady_clock::now();
    while (server.server().stats().transfers == 1) {
        (void)peer.take(1);
        std::this_thread::sleep_for(20ms);
        CHECK(std::chrono::steady_clock::now() - start < 5s);
    }
    const auto logged = lines.take();
    CHECK(logged.size() == 1);
    CHECK(logged[0].starts_with("download timed out: "));
    CHECK(logged[0].ends_with(" bytes moved, below the minimum rate"));
}

// Takes one byte every 50 ms, once a session is logged in.
class TricklingTransport final : public test::PlainTransport {
public:
    using PlainTransport::PlainTransport;
    IoResult write(std::span<const std::byte> bytes) override {
        const auto now = std::chrono::steady_clock::now();
        const bool slow = written_ >= frame(Success{}).size();
        if (slow && now < next_) {
            return {IoStatus::want_write, 0};
        }
        next_ = now + 50ms;
        const auto result = PlainTransport::write(slow ? bytes.first(1) : bytes);
        written_ += result.bytes;
        return result;
    }

private:
    std::size_t written_ = 0;
    std::chrono::steady_clock::time_point next_;
};

// Control bytes earn nothing, so a reply that is read slowly has one window.
void a_reply_has_one_window() {
    LogLines lines;
    auto options = with_minimum_rate(lines.sink());
    options.limits.min_transfer_rate = 1;
    options.transports = [](int socket) { return std::make_unique<TricklingTransport>(socket); };
    Loopback server(std::move(options));
    Raw peer(server, "alice");
    const auto start = std::chrono::steady_clock::now();
    peer.write(frame(List{}));
    std::size_t received = 0;
    while (!peer.ended()) {
        ++received;
        CHECK(std::chrono::steady_clock::now() - start < 5s);
    }
    const auto took = std::chrono::steady_clock::now() - start;
    CHECK(received > 2 && received < frame(ListResult{}).size());
    CHECK(took > 250ms && took < 600ms);
    CHECK(lines.take().empty()); // Not a transfer.
}

// A reply that is on its way arrives whole. Then the session ends.
void an_ending_session_finishes_its_reply(bool stop) {
    auto options = with_fast_checks();
    options.transports = [](int socket) { return std::make_unique<TricklingTransport>(socket); };
    Loopback server(std::move(options));
    Raw peer(server, "alice");
    peer.write(frame(List{}));
    const auto reply = frame(ListResult{});
    CHECK(peer.take(1) == reply.substr(0, 1));
    if (stop) {
        server.server().stop();
    } else {
        server.identities.revoke("alice");
    }
    CHECK(peer.take(reply.size() - 1) == reply.substr(1));
    CHECK(peer.ended());
}

void an_unanswered_offer_is_reported() {
    LogLines lines;
    Loopback server(with_minimum_rate(lines.sink()));
    Raw peer(server, "alice");
    const auto revision = peer.start_upload("a", 3);
    peer.write("abc" + digest_of("abc"));
    CHECK(peer.expect() == Message{Success{revision}});
    CHECK(std::holds_alternative<FileInfo>(peer.ask(Download{"a"})));
    CHECK(peer.ended());
    server.await_idle();
    CHECK((lines.take() == std::vector<std::string>{
                               "download timed out: 0 bytes moved, the offer was not answered"}));
}

// Both buffers are full while the only worker is held. The window neither runs nor renews.
void a_server_wait_pauses_the_window() {
    auto options = with_minimum_rate();
    options.limits.workers = 1;
    Loopback server(std::move(options));
    {
        Raw peer(server, "alice");
        const auto revision = peer.start_upload("a", 201);
        {
            const HeldWorkers held(server, 1);
            peer.write(std::string(200, 'x'));
            std::this_thread::sleep_for(700ms);
            CHECK(server.server().stats().transfers == 1);
            test::held_storage.open();
        }
        peer.write("x" + digest_of(std::string(201, 'x')));
        CHECK(peer.expect() == Message{Success{revision}});
    }
    Raw peer(server, "alice");
    (void)peer.start_upload("b", 10'000);
    std::this_thread::sleep_for(200ms); // Two thirds of the window.
    {
        const HeldWorkers held(server, 1);
        peer.write(std::string(200, 'x')); // Less than a window needs.
        std::this_thread::sleep_for(400ms);
        test::held_storage.open();
    }
    CHECK(dribble_until_ended(peer) < 250ms); // Only the last third was left.
}

// Accepting

void the_connection_limit_is_not_a_spin() {
    LoopbackOptions options;
    options.limits.connections = 1;
    Loopback server(std::move(options));
    auto first = std::make_unique<Raw>(server, "alice");
    Raw second(server);
    second.write(frame(Auth{"token-alice"}));
    CHECK(second.silent());
    expect_no_spin(server);
    CHECK(server.server().stats().connections == 1);
    first.reset();
    CHECK(second.expect() == Message{Success{}});
}

void running_out_of_descriptors_is_not_a_spin() {
    LogLines lines;
    LoopbackOptions options;
    options.log = lines.sink();
    Loopback server(std::move(options));
    Raw early(server, "alice");
    const int waiting = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int highest = ::dup(waiting);
    CHECK(highest >= 0);
    ::close(highest);
    rlimit before{};
    CHECK(getrlimit(RLIMIT_NOFILE, &before) == 0);
    const rlimit none{static_cast<rlim_t>(highest), before.rlim_max};
    CHECK(setrlimit(RLIMIT_NOFILE, &none) == 0);
    server.connect_with(waiting);
    expect_no_spin(server);
    CHECK(early.ask(List{}) == Message{ListResult{}});
    CHECK(server.server().stats().connections == 1);
    CHECK(setrlimit(RLIMIT_NOFILE, &before) == 0);
    server.await([](const ServerStats& now) { return now.connections == 2; });
    ::close(waiting);
    CHECK(lines.take() == std::vector{"accept a connection: Too many open files"s}); // Once.
}

// Stopping

Server* interrupted = nullptr;

void stop_finishes_complete_submissions() {
    Gate finalizing;
    finalizing.close();
    LoopbackOptions options;
    options.hooks.after_step = [&](PublishStep step) {
        if (step == PublishStep::file_synced) {
            finalizing.pass();
        }
    };
    Loopback server(std::move(options));
    Raw idle(server, "alice"), partial(server, "alice"), whole(server, "alice"),
        orphan(server, "alice");
    (void)partial.start_upload("partial", 3);
    partial.write("abc");
    const auto revision = whole.start_upload("whole", 3);
    whole.write("abc" + digest_of("abc"));
    (void)orphan.start_upload("orphan", 3);
    orphan.write("abc" + digest_of("abc"));
    finalizing.await_arrivals(2);
    orphan.close();

    interrupted = &server.server();
    struct sigaction action{}, previous{};
    action.sa_handler = [](int) { interrupted->stop(); };
    CHECK(sigaction(SIGUSR1, &action, &previous) == 0);
    CHECK(raise(SIGUSR1) == 0);
    CHECK(sigaction(SIGUSR1, &previous, nullptr) == 0);

    CHECK(idle.ended());
    CHECK(partial.ended());
    CHECK(whole.silent());
    finalizing.open();
    CHECK(whole.expect() == Message{Success{revision}});
    CHECK(whole.ended());
    server.join();
    const auto now = server.server().stats();
    CHECK(now.connections == 0 && now.transfers == 0 && now.payload_buffers == 0);
    const auto page = server.store().list("alice", List{});
    const auto& entries = std::get<ListResult>(page).entries;
    CHECK(entries.size() == 2 && entries[0].filename == "orphan" && entries[1].filename == "whole");
}

// Transports

// Takes input off the socket in large pieces and hands it out in small ones, as TLS does
// with its records. Epoll cannot see what it still holds. Reads want to write first once.
class HoardingTransport final : public Transport {
public:
    explicit HoardingTransport(int socket) : inner_(socket) {}

    int fd() const override { return inner_.fd(); }
    IoStatus handshake() override {
        return ++handshakes_ < 3 ? IoStatus::want_write : IoStatus::ok;
    }
    IoResult read(std::span<std::byte> buffer) override {
        if (held_.empty()) {
            held_.resize(65536);
            const auto result = inner_.read(held_);
            held_.resize(result.bytes);
            if (result.status != IoStatus::ok) {
                return result;
            }
            crossed_ = true;
        }
        if (std::exchange(crossed_, false)) {
            return {IoStatus::want_write, 0};
        }
        const auto count = std::min({buffer.size(), held_.size(), std::size_t{100}});
        std::copy_n(held_.begin(), count, buffer.begin());
        held_.erase(held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(count));
        return {IoStatus::ok, count};
    }
    IoResult write(std::span<const std::byte> bytes) override { return inner_.write(bytes); }

private:
    test::PlainTransport inner_;
    std::vector<std::byte> held_;
    int handshakes_ = 0;
    bool crossed_ = false;
};

void input_that_epoll_cannot_see_is_read() {
    LoopbackOptions options;
    options.limits.buffer_size = 1000;
    options.transports = [](int socket) { return std::make_unique<HoardingTransport>(socket); };
    Loopback server(std::move(options));
    Raw peer(server, "alice");
    const auto bytes = pattern(50'000);
    const auto revision = peer.start_upload("a", bytes.size());
    peer.write(bytes + digest_of(bytes));
    CHECK(peer.expect() == Message{Success{revision}});
    // The same when the client is gone before the server has read it all.
    (void)peer.start_upload("b", bytes.size());
    peer.write(bytes + digest_of(bytes));
    peer.close();
    server.await(no_connections);
    server.await_idle();
    CHECK(visible(server).size() == 2);
}

void a_busy_client_leaves_time_for_others() {
    constexpr std::uint64_t many_reads = 1'000'000;
    constexpr std::uint64_t few_reads = 2'000; // A turn has 64, and the threads need some time.

    // The first connection gets one byte per read and never runs out of input, because it
    // leaves the last byte in the socket. The second one notes how far the first has come.
    struct Reads {
        std::atomic<bool> endless = false;
        std::atomic<std::uint64_t> busy = 0;
        std::atomic<std::uint64_t> seen_by_other = 0;
        int connections = 0;
    } reads;
    class Counting final : public Transport {
    public:
        Counting(int socket, Reads& reads)
            : inner_(socket), reads_(reads), busy_(reads.connections++ == 0) {}
        int fd() const override { return inner_.fd(); }
        IoStatus handshake() override { return inner_.handshake(); }
        IoResult read(std::span<std::byte> buffer) override {
            if (busy_ && reads_.endless) {
                if (recv(fd(), buffer.data(), 1, MSG_PEEK) != 1) {
                    return {IoStatus::want_read, 0}; // The byte is still on its way.
                }
                ++reads_.busy;
                return {IoStatus::ok, 1};
            }
            const auto result = inner_.read(buffer);
            if (!busy_ && result.bytes > 0) {
                reads_.seen_by_other = reads_.busy.load();
            }
            return result;
        }
        IoResult write(std::span<const std::byte> bytes) override { return inner_.write(bytes); }

    private:
        test::PlainTransport inner_;
        Reads& reads_;
        bool busy_;
    };
    LoopbackOptions options;
    options.transports = [&](int socket) { return std::make_unique<Counting>(socket, reads); };
    Loopback server(std::move(options));
    Raw busy(server, "alice");
    Raw other(server, "bob");
    (void)busy.start_upload("a", 1 << 30);
    reads.endless = true;
    busy.write("x");
    while (reads.busy < many_reads) {
        std::this_thread::sleep_for(1ms);
    }

    std::vector<std::uint64_t> waits;
    for (const char byte : frame(List{})) {
        const auto before = reads.busy.load();
        reads.seen_by_other = 0;
        other.write({&byte, 1});
        while (reads.seen_by_other == 0) {
            std::this_thread::yield();
        }
        waits.push_back(reads.seen_by_other - before);
    }
    CHECK(other.expect() == Message{ListResult{}});
    std::ranges::sort(waits);
    CHECK(waits[waits.size() / 2] < few_reads);
}

void an_unfinished_handshake_times_out() {
    class Silent final : public Transport {
    public:
        explicit Silent(int socket) : inner_(socket) {}
        int fd() const override { return inner_.fd(); }
        IoStatus handshake() override { return IoStatus::want_read; }
        IoResult read(std::span<std::byte>) override { return {IoStatus::failed, 0}; }
        IoResult write(std::span<const std::byte>) override { return {IoStatus::failed, 0}; }

    private:
        test::PlainTransport inner_;
    };
    LoopbackOptions options;
    options.limits.login_timeout = 100ms;
    std::atomic<int> refused = 0;
    options.transports = [&](int socket) -> std::unique_ptr<Transport> {
        if (refused++ == 0) {
            ::close(socket);
            throw std::runtime_error("refused");
        }
        return std::make_unique<Silent>(socket);
    };
    Loopback server(std::move(options));
    Raw first(server);
    CHECK(first.ended());
    Raw second(server);
    CHECK(second.ended());
}

} // namespace

int main() {
    install_faulty_vfs();

    login_opens_a_session_that_lists_and_leaves();
    a_disconnect_closes_the_session();
    refused_logins_close_the_session();
    an_invalid_limit_is_refused();

    files_of_every_size_round_trip({}, {});
    files_of_every_size_round_trip({7, 11}, {});
    files_of_every_size_round_trip({}, {13, 5});
    a_large_file_uses_two_buffers();
    an_existing_name_keeps_its_bytes();
    listing_returns_every_entry_once();

    one_name_has_one_uploader();
    a_lost_reply_is_settled_by_the_revision();
    a_wrong_digest_closes_and_discards();
    for (const bool reset : {false, true}) {
        for (const bool complete : {false, true}) {
            bytes_left_behind_by_a_disconnect_count(reset, complete);
        }
    }

    bad_requests_leave_the_session_usable();
    a_full_disk_leaves_the_session_usable();
    broken_framing_closes_the_session();
    early_bytes_close_the_session();

    a_download_waits_for_ready();
    an_interrupted_download_leaves_nothing();
    a_cancelled_upload_never_comes_back();

    a_full_server_answers_busy();
    one_user_cannot_take_every_slot();
    a_transfer_counts_until_its_slot_is_free();
    one_address_cannot_take_every_connection();
    addresses_are_grouped_by_who_controls_them();
    failures_are_logged_and_refusals_are_not();
    a_failed_allocation_gives_everything_back();
    deferred_jobs_all_run();
    a_cancelled_deferred_job_never_runs();
    a_complete_upload_survives_deferral();

    a_revoked_user_is_refused_first();
    a_revocation_ends_sessions_and_transfers(false);
    a_revocation_ends_sessions_and_transfers(true);
    a_revocation_spares_an_upload_that_arrived();
    a_spared_session_closes_after_its_answer();
    a_stuck_user_database_spares_transfers();
    a_waiting_request_is_not_answered(Ending::revocation);
    a_waiting_request_is_not_answered(Ending::unanswered);
    a_waiting_request_is_not_answered(Ending::stop);
    a_short_database_failure_ends_nothing();
    a_lasting_database_failure_ends_everything(false);
    a_lasting_database_failure_ends_everything(true);
    a_spared_session_gets_no_second_period();
    a_check_stops_at_the_first_failure();
    an_upload_that_arrived_unnoticed_is_spared(false);
    an_upload_that_arrived_unnoticed_is_spared(true);
    a_download_that_completes_is_not_reported();

    a_definitive_publication_failure_is_answered();
    an_uncertain_commit_closes();

    slow_clients_time_out();
    a_dribbled_upload_times_out();
    a_fast_start_earns_no_credit();
    enough_progress_renews_the_window();
    a_dribbled_download_times_out();
    a_reply_has_one_window();
    an_ending_session_finishes_its_reply(false);
    an_ending_session_finishes_its_reply(true);
    an_unanswered_offer_is_reported();
    a_server_wait_pauses_the_window();

    the_connection_limit_is_not_a_spin();
    running_out_of_descriptors_is_not_a_spin();
    stop_finishes_complete_submissions();

    input_that_epoll_cannot_see_is_read();
    a_busy_client_leaves_time_for_others();
    an_unfinished_handshake_times_out();
}
