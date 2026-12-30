#include "certificates.hpp"
#include "check.hpp"

#include <tcli/client.hpp>
#include <tcli/sha256.hpp>
#include <tcli/tls_transport.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

// The linker sends the transport's socket calls here, so that a test can shorten, stall or
// break them, and count how often a socket is closed.
extern "C" {
ssize_t __real_send(int socket, const void* bytes, size_t size, int flags);
ssize_t __real_recv(int socket, void* buffer, size_t size, int flags);
ssize_t __wrap_send(int socket, const void* bytes, size_t size, int flags);
ssize_t __wrap_recv(int socket, void* buffer, size_t size, int flags);
int __real_close(int descriptor);
int __wrap_close(int descriptor);
}

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;
using test::Authority;
using test::CertificateFiles;
using test::CertificateOptions;

constexpr auto unlimited = std::numeric_limits<std::size_t>::max();

// How sockets behave for the current thread.
struct Shape {
    std::size_t most = unlimited; // Bytes one call may move.
    bool stutter = false;         // About half of all calls would block.
    // This socket accepts only budget more bytes, then every send fails with this error.
    int limited = -1;
    std::size_t budget = 0;
    int error = EAGAIN;

    std::uint32_t noise = 1;
};
thread_local Shape shape;

struct Shaped {
    explicit Shaped(Shape next) { shape = next; }
    Shaped(const Shaped&) = delete;
    Shaped& operator=(const Shaped&) = delete;
    ~Shaped() { shape = {}; }
};

// Counts how often the current thread closes one descriptor.
thread_local int watched = -1;
thread_local int closes = 0;

// The next allocation of this many bytes by the current thread fails. Zero for none.
thread_local std::size_t refused_size = 0;

bool stutters() {
    shape.noise = shape.noise * 1'664'525 + 1'013'904'223;
    return shape.stutter && shape.noise >> 31 != 0;
}

} // namespace

ssize_t __wrap_send(int socket, const void* bytes, size_t size, int flags) {
    size = std::min(size, shape.most);
    if (stutters()) {
        errno = EAGAIN;
        return -1;
    }
    if (socket != shape.limited) {
        return __real_send(socket, bytes, size, flags);
    }
    if (shape.budget == 0) {
        errno = shape.error;
        return -1;
    }
    const auto count = __real_send(socket, bytes, std::min(size, shape.budget), flags);
    shape.budget -= count > 0 ? static_cast<std::size_t>(count) : 0;
    return count;
}

ssize_t __wrap_recv(int socket, void* buffer, size_t size, int flags) {
    if (stutters()) {
        errno = EAGAIN;
        return -1;
    }
    return __real_recv(socket, buffer, std::min(size, shape.most), flags);
}

int __wrap_close(int descriptor) {
    closes += descriptor == watched ? 1 : 0;
    return __real_close(descriptor);
}

// Not inline, or GCC would take the parts of a matching pair for a mismatch.
[[gnu::noinline]] void* operator new(std::size_t size) {
    if (refused_size != 0 && size == refused_size) {
        refused_size = 0;
        throw std::bad_alloc();
    }
    if (void* memory = std::malloc(size > 0 ? size : 1)) {
        return memory;
    }
    throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* memory) noexcept {
    std::free(memory);
}
[[gnu::noinline]] void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {

struct Directory {
    fs::path path;
    Directory() {
        auto name = (fs::temp_directory_path() / "tcli-tls-XXXXXX").string();
        CHECK(mkdtemp(name.data()) != nullptr);
        path = name;
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    ~Directory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

struct World {
    Directory directory;
    Authority authority{directory.path};
    CertificateFiles files = authority.issue();
    TlsServer server{files.chain, files.key};
    TlsClient client{authority.file()};
};

World& world() {
    static World shared;
    return shared;
}

std::pair<int, int> connected_sockets() {
    int ends[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0);
    return {ends[0], ends[1]};
}

// The same over loopback TCP, where bytes arrive later and a close can reset the stream.
std::pair<int, int> connected_tcp_sockets() {
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof address;
    CHECK(bind(listener, reinterpret_cast<sockaddr*>(&address), length) == 0);
    CHECK(listen(listener, 1) == 0);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    const int near = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(connect(near, reinterpret_cast<sockaddr*>(&address), length) == 0);
    const int far = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(far >= 0);
    ::close(listener);
    return {near, far};
}

struct Ends {
    std::unique_ptr<TlsTransport> client;
    std::unique_ptr<TlsTransport> server;
};

Ends make_ends(const TlsClient& client, const TlsServer& server,
               const std::string& host = "server.test") {
    const auto [near, far] = connected_sockets();
    return {client.connect(near, host), server.accept(far)};
}

bool blocked(IoStatus status) {
    return status == IoStatus::want_read || status == IoStatus::want_write;
}

// Run both handshakes on this thread until each has ended one way or the other.
std::pair<IoStatus, IoStatus> shake(Transport& client, Transport& server) {
    auto near = IoStatus::want_read;
    auto far = IoStatus::want_read;
    for (int step = 0; blocked(near) || blocked(far); ++step) {
        CHECK(step < 100'000);
        if (blocked(near)) {
            near = client.handshake();
        }
        if (blocked(far)) {
            far = server.handshake();
        }
    }
    return {near, far};
}

const auto both_ok = std::pair(IoStatus::ok, IoStatus::ok);

Ends established() {
    auto ends = make_ends(world().client, world().server);
    CHECK(shake(*ends.client, *ends.server) == both_ok);
    return ends;
}

std::span<const std::byte> bytes_of(std::string_view text) {
    return std::as_bytes(std::span(text));
}

std::string pattern(std::size_t size) {
    std::string bytes(size, '\0');
    std::uint32_t state = 1;
    for (auto& byte : bytes) {
        state = state * 1'664'525 + 1'013'904'223;
        byte = static_cast<char>(state >> 24);
    }
    return bytes;
}

IoStatus read_into(Transport& from, std::string& into, std::size_t size = 65536) {
    std::vector<std::byte> buffer(size);
    const auto result = from.read(buffer);
    CHECK((result.status == IoStatus::ok) == (result.bytes > 0));
    into.append(reinterpret_cast<const char*>(buffer.data()), result.bytes);
    return result.status;
}

// Everything the transport delivers before it blocks or ends, and how it stopped.
std::pair<std::string, IoStatus> drain(Transport& from) {
    std::string bytes;
    while (true) {
        const auto status = read_into(from, bytes);
        if (status != IoStatus::ok) {
            return {bytes, status};
        }
    }
}

void transfers_both_ways(std::size_t size, Shape sockets) {
    const Shaped shaped(sockets);
    auto ends = established();
    struct Direction {
        Transport& from;
        Transport& to;
        std::string sent;
        std::string received = {};
        std::size_t accepted = 0;
    };
    const auto payload = pattern(size);
    Direction directions[] = {
        {*ends.client, *ends.server, payload},
        {*ends.server, *ends.client, {payload.rbegin(), payload.rend()}},
    };
    while (std::ranges::any_of(directions,
                               [](auto& d) { return d.received.size() < d.sent.size(); })) {
        for (auto& way : directions) {
            const auto rest = std::string_view(way.sent).substr(way.accepted);
            if (!rest.empty()) {
                const auto result = way.from.write(bytes_of(rest.substr(0, 65536)));
                CHECK(blocked(result.status) || result.status == IoStatus::ok);
                CHECK((result.status == IoStatus::ok) == (result.bytes > 0));
                way.accepted += result.bytes;
            }
            const auto status = read_into(way.to, way.received);
            CHECK(blocked(status) || status == IoStatus::ok);
        }
    }
    CHECK(directions[0].received == directions[0].sent);
    CHECK(directions[1].received == directions[1].sent);
}

void data_crosses_awkward_sockets() {
    transfers_both_ways(1'000'000, {});
    transfers_both_ways(40'000, {.most = 1});
    transfers_both_ways(40'000, {.most = 1, .stutter = true});
}

// The server never finishes its handshake with a client that rejects it, so no application
// byte can have reached it.
void refused(const TlsClient& client, const TlsServer& server, const std::string& host,
             std::string_view reason) {
    auto ends = make_ends(client, server, host);
    CHECK(shake(*ends.client, *ends.server) == std::pair(IoStatus::failed, IoStatus::failed));
    CHECK(ends.client->failure().starts_with(reason)); // Later versions say more.
    CHECK(ends.client->write(bytes_of("synthetic")).status == IoStatus::failed);
    CHECK(drain(*ends.server) == std::pair(""s, IoStatus::failed));

    // Writing without an explicit handshake is no way around it.
    auto eager = make_ends(client, server, host);
    auto status = IoStatus::want_read;
    auto far = IoStatus::want_read;
    while (blocked(status) || blocked(far)) {
        if (blocked(status)) {
            status = eager.client->write(bytes_of("synthetic")).status;
        }
        if (blocked(far)) {
            far = eager.server->handshake();
        }
    }
    CHECK(status == IoStatus::failed && far == IoStatus::failed);
    CHECK(drain(*eager.server) == std::pair(""s, IoStatus::failed));
}

void only_the_named_and_trusted_server_is_accepted() {
    const auto& [directory, authority, files, server, client] = world();
    const auto serve = [](const CertificateFiles& made) { return TlsServer(made.chain, made.key); };

    refused(client, server, "other.test", "hostname mismatch");
    refused(client, server, "server.test.evil", "hostname mismatch");
    refused(client, server, "127.0.0.1", "IP address mismatch");
    refused(client, serve(authority.issue({.starts_in = -7200, .ends_in = -3600})), "server.test",
            "certificate has expired");
    refused(client, serve(authority.issue({.starts_in = 3600, .ends_in = 7200})), "server.test",
            "certificate is not yet valid");
    refused(client, serve(authority.self_signed()), "server.test", "self-signed certificate");
    refused(client, serve(authority.issue({.usage = "clientAuth"})), "server.test",
            "unsuitable certificate purpose");
    const Authority stranger(directory.path);
    refused(client, serve(stranger.issue()), "server.test",
            "unable to get local issuer certificate");
    refused(TlsClient(stranger.file()), server, "server.test",
            "unable to get local issuer certificate");
}

void names_and_addresses_are_verified() {
    const auto files = world().authority.issue({.names = "DNS:*.wild.test,IP:127.0.0.1,IP:::1"});
    const TlsServer server(files.chain, files.key);
    for (const auto* host : {"a.wild.test", "127.0.0.1", "::1"}) {
        auto ends = make_ends(world().client, server, host);
        CHECK(shake(*ends.client, *ends.server) == both_ok);
        CHECK(ends.client->failure().empty());
    }
    refused(world().client, server, "wild.test", "hostname mismatch");
    refused(world().client, server, "a.b.wild.test", "hostname mismatch");
    refused(world().client, server, "127.0.0.2", "IP address mismatch");
    refused(world().client, server, "::2", "IP address mismatch");
}

bool is_open(int descriptor) {
    return fcntl(descriptor, F_GETFD) >= 0;
}

// OpenSSL would read an empty host as "any" and a leading dot as "any subdomain".
void unverifiable_hosts_are_refused() {
    for (const auto& host : {""s, ".server.test"s, "server.test\0.evil"s, "server.test\0"s}) {
        const auto [near, far] = connected_sockets();
        bool threw = false;
        try {
            (void)world().client.connect(near, host);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        CHECK(threw);
        CHECK(!is_open(near));
        ::close(far);
    }
}

// Both take the socket even when they throw. A second close could hit somebody else's file.
void every_socket_is_closed_once() {
    const auto closes_of = [](int socket, const auto& use) {
        watched = socket;
        closes = 0;
        use(socket);
        watched = -1;
        CHECK(!is_open(socket));
        return closes;
    };
    const auto accept = [](int socket) { return world().server.accept(socket); };
    const auto connect = [](int socket) { return world().client.connect(socket, "server.test"); };
    const auto exercise = [&](const auto& create) {
        const auto [used, first_peer] = connected_sockets();
        CHECK(closes_of(used, [&](int socket) { CHECK(create(socket)->fd() == socket); }) == 1);

        const auto [unallocated, second_peer] = connected_sockets();
        CHECK(closes_of(unallocated, [&](int socket) {
                  refused_size = sizeof(TlsTransport);
                  bool refused = false;
                  try {
                      (void)create(socket);
                  } catch (const std::bad_alloc&) {
                      refused = true;
                  }
                  CHECK(refused && refused_size == 0);
              }) == 1);

        // Its flags cannot be changed, so the constructor fails when it already owns it.
        const int fixed = open("/", O_PATH | O_CLOEXEC);
        CHECK(fixed >= 0);
        CHECK(closes_of(fixed, [&](int socket) {
                  bool refused = false;
                  try {
                      (void)create(socket);
                  } catch (const std::system_error&) {
                      refused = true;
                  }
                  CHECK(refused);
              }) == 1);
        close(first_peer);
        close(second_peer);
    };
    exercise(accept);
    exercise(connect);
}

void the_system_store_is_the_default() {
    const Authority other(world().directory.path);
    CHECK(setenv("SSL_CERT_FILE", world().authority.file().c_str(), 1) == 0);
    CHECK(setenv("SSL_CERT_DIR", "/nonexistent", 1) == 0);
    auto ends = make_ends(TlsClient(), world().server);
    CHECK(shake(*ends.client, *ends.server) == both_ok);
    // A CA file replaces the system store instead of adding to it.
    refused(TlsClient(other.file()), world().server, "server.test",
            "unable to get local issuer certificate");
    CHECK(setenv("SSL_CERT_FILE", other.file().c_str(), 1) == 0);
    refused(TlsClient(), world().server, "server.test", "unable to get local issuer certificate");
    CHECK(unsetenv("SSL_CERT_FILE") == 0 && unsetenv("SSL_CERT_DIR") == 0);
}

template <class Make>
bool throws(Make make) {
    try {
        (void)make();
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

void unusable_files_are_refused() {
    const auto& [directory, authority, files, server, client] = world();
    const auto serve = [](const fs::path& chain, const fs::path& key) {
        return [=] { return TlsServer(chain, key); };
    };
    const auto garbage = directory.path / "garbage";
    std::ofstream(garbage) << "synthetic";
    const auto same_type = authority.issue();
    const auto other_type = authority.issue({.rsa = true});

    CHECK(!throws(serve(files.chain, files.key)));
    CHECK(!throws(serve(other_type.chain, other_type.key)));
    CHECK(throws(serve(files.chain, same_type.key)));
    CHECK(throws(serve(files.chain, other_type.key)));
    CHECK(throws(serve(other_type.chain, files.key)));
    CHECK(throws(serve(directory.path / "missing", files.key)));
    CHECK(throws(serve(files.chain, directory.path / "missing")));
    CHECK(throws(serve(files.chain, garbage)));
    CHECK(throws(serve(garbage, files.key)));
    CHECK(throws([&] { return TlsClient(garbage); }));
    CHECK(throws([&] { return TlsClient(directory.path / "missing"); }));
}

struct Free {
    void operator()(SSL_CTX* context) const { SSL_CTX_free(context); }
    void operator()(SSL* ssl) const { SSL_free(ssl); }
};

// An OpenSSL peer that can do what the transport never does.
class RawPeer {
public:
    RawPeer(int socket, bool server, int version = TLS1_3_VERSION)
        : socket_(socket),
          context_(SSL_CTX_new(server ? TLS_server_method() : TLS_client_method())) {
        CHECK(fcntl(socket, F_SETFL, O_NONBLOCK) == 0);
        CHECK(SSL_CTX_set_max_proto_version(context_.get(), version) == 1);
        if (server) {
            const auto& files = world().files;
            CHECK(SSL_CTX_use_certificate_chain_file(context_.get(), files.chain.c_str()) == 1);
            CHECK(SSL_CTX_use_PrivateKey_file(context_.get(), files.key.c_str(),
                                              SSL_FILETYPE_PEM) == 1);
        }
        ssl_.reset(SSL_new(context_.get()));
        CHECK(ssl_ && SSL_set_fd(ssl_.get(), socket) == 1);
        server ? SSL_set_accept_state(ssl_.get()) : SSL_set_connect_state(ssl_.get());
    }
    RawPeer(const RawPeer&) = delete;
    RawPeer& operator=(const RawPeer&) = delete;
    ~RawPeer() { ::close(socket_); }

    SSL* ssl() { return ssl_.get(); }

    IoStatus shake_with(Transport& transport) {
        int mine = 0;
        auto theirs = IoStatus::want_read;
        for (int step = 0; step < 1000 && (mine != 1 || blocked(theirs)); ++step) {
            ERR_clear_error();
            mine = mine == 1 ? 1 : SSL_do_handshake(ssl_.get());
            theirs = blocked(theirs) ? transport.handshake() : theirs;
            if (theirs == IoStatus::failed) {
                break;
            }
        }
        return theirs;
    }

    std::string drain() {
        std::string bytes;
        std::array<char, 16384> chunk;
        std::size_t count = 0;
        ERR_clear_error();
        while (SSL_read_ex(ssl_.get(), chunk.data(), chunk.size(), &count) == 1) {
            bytes.append(chunk.data(), count);
        }
        return bytes;
    }

private:
    int socket_;
    std::unique_ptr<SSL_CTX, Free> context_;
    std::unique_ptr<SSL, Free> ssl_;
};

void names_but_not_addresses_are_announced() {
    const auto files = world().authority.issue({.names = "DNS:server.test,IP:127.0.0.1"});
    for (const auto* host : {"server.test", "127.0.0.1"}) {
        const auto [near, far] = connected_sockets();
        const auto client = world().client.connect(near, host);
        RawPeer server(far, true);
        CHECK(SSL_use_certificate_chain_file(server.ssl(), files.chain.c_str()) == 1);
        CHECK(SSL_use_PrivateKey_file(server.ssl(), files.key.c_str(), SSL_FILETYPE_PEM) == 1);
        CHECK(server.shake_with(*client) == IoStatus::ok);
        const char* name = SSL_get_servername(server.ssl(), TLSEXT_NAMETYPE_host_name);
        CHECK((name ? name : ""sv) == (host == "server.test"sv ? host : ""sv));
    }
}

void older_protocols_are_refused() {
    const auto [near, far] = connected_sockets();
    const auto client = world().client.connect(near, "server.test");
    RawPeer old_server(far, true, TLS1_2_VERSION);
    CHECK(old_server.shake_with(*client) == IoStatus::failed);

    const auto [left, right] = connected_sockets();
    const auto server = world().server.accept(left);
    RawPeer old_client(right, false, TLS1_2_VERSION);
    CHECK(old_client.shake_with(*server) == IoStatus::failed);
}

void peers_without_tls_are_refused() {
    const std::string openings[] = {
        std::get<std::string>(encode(Auth{"synthetic"})),
        "HTTP/1.1 400 Bad Request\r\n\r\n",
        pattern(100'000),
        std::string(1000, '\0'),
    };
    for (const auto& opening : openings) {
        for (const bool serving : {false, true}) {
            const auto [near, far] = connected_sockets();
            const auto transport =
                serving ? world().server.accept(near) : world().client.connect(near, "server.test");
            CHECK(::send(far, opening.data(), opening.size(), MSG_NOSIGNAL) ==
                  static_cast<ssize_t>(opening.size()));
            auto status = IoStatus::want_read;
            for (int step = 0; step < 1000 && blocked(status); ++step) {
                status = transport->handshake();
            }
            CHECK(status == IoStatus::failed);
            CHECK(!transport->failure().empty());
            CHECK(transport->write(bytes_of("synthetic")).status == IoStatus::failed);
            ::close(far);
        }
    }
    // A peer that says nothing never becomes ready, and one that leaves is a failure.
    const auto [near, far] = connected_sockets();
    const auto client = world().client.connect(near, "server.test");
    CHECK(client->handshake() == IoStatus::want_read);
    CHECK(client->handshake() == IoStatus::want_read);
    ::close(far);
    CHECK(client->handshake() == IoStatus::failed);
}

void only_a_farewell_ends_the_stream_cleanly() {
    auto polite = established();
    CHECK(polite.server->write(bytes_of("last")).status == IoStatus::ok);
    polite.server.reset();
    CHECK(drain(*polite.client) == std::pair("last"s, IoStatus::closed));

    auto cut = established();
    CHECK(cut.server->write(bytes_of("last")).status == IoStatus::ok);
    CHECK(shutdown(cut.server->fd(), SHUT_WR) == 0);
    CHECK(drain(*cut.client) == std::pair("last"s, IoStatus::failed));
    CHECK(drain(*cut.client) == std::pair(""s, IoStatus::failed));
}

// The test process keeps the default SIGPIPE action, which would kill it.
void a_vanished_peer_raises_no_signal() {
    auto ends = established();
    ends.server.reset();
    auto status = IoStatus::ok;
    for (int step = 0; step < 10 && status == IoStatus::ok; ++step) {
        status = ends.client->write(bytes_of("synthetic")).status;
    }
    CHECK(status == IoStatus::failed);

    const auto [near, far] = connected_sockets();
    const auto client = world().client.connect(near, "server.test");
    ::close(far);
    CHECK(client->handshake() == IoStatus::failed);

    auto abandoned = established();
    abandoned.server.reset();
    abandoned.client.reset();
}

bool readable(int descriptor) {
    pollfd wait{descriptor, POLLIN, 0};
    return poll(&wait, 1, 0) == 1;
}

void decrypted_input_is_read_without_polling() {
    auto ends = established();
    CHECK(ends.server->write(bytes_of("0123456789")).bytes == 10);
    std::string received;
    CHECK(read_into(*ends.client, received, 4) == IoStatus::ok);
    CHECK(!readable(ends.client->fd()));
    CHECK(read_into(*ends.client, received, 6) == IoStatus::ok);
    CHECK(received == "0123456789");

    // Part of a record is not input yet.
    const Shaped shaped({.limited = ends.server->fd(), .budget = 20});
    CHECK(ends.server->write(bytes_of("0123456789")).status == IoStatus::want_write);
    CHECK(read_into(*ends.client, received) == IoStatus::want_read);
}

void stale_errors_do_not_leak_in() {
    auto ends = established();
    std::string received;
    ERR_raise(ERR_LIB_USER, ERR_R_INTERNAL_ERROR);
    CHECK(read_into(*ends.client, received) == IoStatus::want_read);
    ERR_raise(ERR_LIB_USER, ERR_R_INTERNAL_ERROR);
    CHECK(ends.client->write(bytes_of("x")).status == IoStatus::ok);
    CHECK(ends.client->write({}).status == IoStatus::ok);
    CHECK(ends.server->read({}).status == IoStatus::ok);
    CHECK(drain(*ends.server) == std::pair("x"s, IoStatus::want_read));
}

constexpr std::size_t record_overhead = 5 + 1 + 16; // Header, inner type and tag.
constexpr std::size_t full_record = 16384;

// Cut one record at every possible byte. Only the complete record may count or arrive.
void an_unfinished_write_never_arrives() {
    const std::string message = pattern(100);
    const auto whole = message.size() + record_overhead;
    for (const int error : {EAGAIN, ECONNRESET}) {
        for (std::size_t budget = 0; budget <= whole; ++budget) {
            auto ends = established();
            {
                const Shaped shaped(
                    {.limited = ends.client->fd(), .budget = budget, .error = error});
                const auto result = ends.client->write(bytes_of(message));
                if (budget == whole) {
                    CHECK(result.status == IoStatus::ok && result.bytes == message.size());
                } else {
                    CHECK(result.status ==
                          (error == EAGAIN ? IoStatus::want_write : IoStatus::failed));
                }
            }
            // The socket works again, but nothing except another write may use it.
            if (budget < whole) {
                std::string ignored;
                CHECK(read_into(*ends.client, ignored) ==
                      (error == EAGAIN ? IoStatus::want_read : IoStatus::failed));
                if (error != EAGAIN) {
                    CHECK(ends.client->write(bytes_of(message)).status == IoStatus::failed);
                }
            }
            ends.client.reset();
            CHECK(drain(*ends.server) == (budget == whole ? std::pair(message, IoStatus::closed)
                                                          : std::pair(""s, IoStatus::failed)));
        }
    }
}

void a_stalled_write_resumes_from_any_buffer() {
    auto ends = established();
    const auto message = pattern(40'000);
    const auto wire = full_record + record_overhead;
    {
        // The first record stalls, then completes just before the second one stalls.
        const Shaped shaped({.limited = ends.client->fd(), .budget = 100});
        CHECK(ends.client->write(bytes_of(message)).status == IoStatus::want_write);
        CHECK(ends.client->write(bytes_of(message)).status == IoStatus::want_write);
        shape.budget = wire - 100 + 10;
        const auto moved = std::make_unique<std::string>(message);
        const auto result = ends.client->write(bytes_of(*moved));
        CHECK(result.status == IoStatus::ok && result.bytes == full_record);
        const auto rest = bytes_of(message).subspan(full_record);
        CHECK(ends.client->write(rest).status == IoStatus::want_write);
        CHECK(drain(*ends.server) ==
              std::pair(message.substr(0, full_record), IoStatus::want_read));
    }
    std::string received = message.substr(0, full_record);
    while (received.size() < message.size()) {
        const auto rest = std::string(message.substr(received.size()));
        CHECK(ends.client->write(bytes_of(rest)).status == IoStatus::ok);
        received += drain(*ends.server).first;
    }
    CHECK(received == message);
}

// A real full socket instead of a simulated one.
void only_accepted_bytes_survive_a_close() {
    auto ends = established();
    const auto message = pattern(4'000'000);
    std::size_t accepted = 0;
    while (true) {
        const auto result = ends.client->write(bytes_of(message).subspan(accepted, 65536));
        if (result.status != IoStatus::ok) {
            CHECK(result.status == IoStatus::want_write);
            break;
        }
        accepted += result.bytes;
    }
    ends.client.reset();
    CHECK(drain(*ends.server) == std::pair(message.substr(0, accepted), IoStatus::failed));
}

// A key update makes the client answer from inside read, whatever its own writes are doing.
void key_updates_mix_with_stalled_writes() {
    for (const std::size_t budget : {std::size_t{0}, std::size_t{50}, unlimited}) {
        const auto [near, far] = connected_sockets();
        const auto client = world().client.connect(near, "server.test");
        RawPeer server(far, true);
        CHECK(server.shake_with(*client) == IoStatus::ok);
        const auto message = pattern(100);
        std::string received;
        {
            const Shaped shaped({.limited = near, .budget = budget});
            const auto first = client->write(bytes_of(message));
            CHECK((first.status == IoStatus::ok) == (budget == unlimited));
            CHECK(SSL_key_update(server.ssl(), SSL_KEY_UPDATE_REQUESTED) == 1);
            CHECK(SSL_do_handshake(server.ssl()) == 1);
            std::size_t count = 0;
            CHECK(SSL_write_ex(server.ssl(), "fresh key", 9, &count) == 1);
            CHECK(read_into(*client, received) == IoStatus::ok && received == "fresh key");
            CHECK(server.drain() == (budget == unlimited ? message : ""));
        }
        if (budget != unlimited) {
            CHECK(client->write(bytes_of(message)).status == IoStatus::ok);
            CHECK(server.drain() == message);
        }
        // The answer itself can stall, too.
        {
            const Shaped shaped({.limited = near, .budget = 3});
            CHECK(client->write(bytes_of("after")).status == IoStatus::want_write);
        }
        CHECK(client->write(bytes_of("after")).status == IoStatus::ok);
        CHECK(server.drain() == "after");
    }
}

// One read may not work through everything a peer sends, or that peer could keep an event
// loop busy for as long as it likes without ever logging in.
void a_flood_of_key_updates_is_read_piecemeal() {
    const auto [near, far] = connected_sockets();
    const auto client = world().client.connect(near, "server.test");
    RawPeer server(far, true);
    CHECK(server.shake_with(*client) == IoStatus::ok);
    constexpr int updates = 200;
    for (int i = 0; i < updates; ++i) {
        CHECK(SSL_key_update(server.ssl(), SSL_KEY_UPDATE_NOT_REQUESTED) == 1);
        CHECK(SSL_do_handshake(server.ssl()) == 1);
    }
    std::size_t count = 0;
    CHECK(SSL_write_ex(server.ssl(), "after", 5, &count) == 1);
    std::string received;
    int calls = 1;
    while (read_into(*client, received) == IoStatus::want_read) {
        ++calls;
    }
    CHECK(received == "after");
    CHECK(calls > 3 && calls < updates);
}

// The same for a handshake that arrives in the smallest possible records.
void a_shredded_handshake_is_read_piecemeal() {
    const auto [near, far] = connected_sockets();
    const auto server = world().server.accept(near);
    // A ClientHello of 1,000 bytes, which is nonsense, but only at its end.
    const std::string hello = "\x01\x00\x03\xe4"s + std::string(996, 'x');
    std::string shredded;
    for (const char byte : hello) {
        shredded += "\x16\x03\x01\x00\x01"s + byte;
    }
    CHECK(::send(far, shredded.data(), shredded.size(), 0) ==
          static_cast<ssize_t>(shredded.size()));
    int calls = 1;
    IoStatus status;
    while ((status = server->handshake()) == IoStatus::want_read && calls < 10'000) {
        ++calls;
    }
    CHECK(status == IoStatus::failed);
    CHECK(calls > 10);
    ::close(far);
}

// The scripted server end of a real client session, on its own thread.
class ScriptedServer {
public:
    explicit ScriptedServer(std::unique_ptr<TlsTransport> transport)
        : transport_(std::move(transport)) {}

    IoStatus handshake() {
        while (true) {
            const auto status = transport_->handshake();
            if (!blocked(status)) {
                return status;
            }
            wait(status);
        }
    }

    std::string take(std::size_t size) {
        std::string bytes;
        while (bytes.size() < size) {
            const auto status = read_into(*transport_, bytes, size - bytes.size());
            if (status != IoStatus::ok) {
                CHECK(blocked(status));
                wait(status);
            }
        }
        return bytes;
    }

    Message expect() {
        while (true) {
            const auto result = decoder_.feed(take(1));
            if (const auto* message = std::get_if<Message>(&result.outcome)) {
                return *message;
            }
            CHECK(std::holds_alternative<NeedMore>(result.outcome));
        }
    }

    void write(std::string_view bytes) {
        while (!bytes.empty()) {
            const auto result = transport_->write(bytes_of(bytes));
            if (result.status != IoStatus::ok) {
                CHECK(blocked(result.status));
                wait(result.status);
            }
            bytes.remove_prefix(result.bytes);
        }
    }

    void reply(const Message& message) { write(std::get<std::string>(encode(message))); }

    std::pair<std::string, IoStatus> rest() {
        std::string bytes;
        while (true) {
            const auto status = read_into(*transport_, bytes);
            if (blocked(status)) {
                wait(status);
            } else if (status != IoStatus::ok) {
                return {bytes, status};
            }
        }
    }

private:
    void wait(IoStatus status) {
        const auto events = static_cast<short>(status == IoStatus::want_write ? POLLOUT : POLLIN);
        pollfd ready{transport_->fd(), events, 0};
        CHECK(poll(&ready, 1, 10'000) == 1);
    }

    std::unique_ptr<TlsTransport> transport_;
    Decoder decoder_;
};

std::string digest_of(std::string_view bytes) {
    Sha256 hash;
    hash.update(bytes_of(bytes));
    const auto digest = hash.finish();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

std::string contents(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void a_real_client_works_over_tls() {
    const auto payload = pattern(1'000'000);
    const auto source = world().directory.path / "source";
    const auto destination = world().directory.path / "destination";
    std::ofstream(source, std::ios::binary) << payload;

    const auto [near, far] = connected_tcp_sockets();
    for (const int end : {near, far}) {
        const int small = 8192;
        CHECK(setsockopt(end, SOL_SOCKET, SO_SNDBUF, &small, sizeof small) == 0);
    }
    const std::jthread peer([&payload, far] {
        ScriptedServer server(world().server.accept(far));
        CHECK(server.handshake() == IoStatus::ok);
        CHECK(server.expect() == Message{Auth{"synthetic"}});
        server.reply(Success{});
        CHECK((server.expect() == Message{Upload{"report", payload.size()}}));
        server.reply(Ready{"r1"});
        CHECK(server.take(payload.size()) == payload);
        CHECK(server.take(32) == digest_of(payload));
        server.reply(Success{"r1"});
        CHECK(server.expect() == Message{Download{"report"}});
        server.reply(FileInfo{"report", payload.size(), "r1"});
        CHECK(server.expect() == Message{Ready{}});
        server.write(payload);
        server.write(digest_of(payload));
        CHECK(server.rest() ==
              std::pair(std::get<std::string>(encode(Disconnect{})), IoStatus::closed));
    });
    ClientOptions options;
    options.timeout = 10s;
    Client client(world().client.connect(near, "server.test"), options);
    CHECK(!client.login("synthetic"));
    const auto upload = client.upload(source, "report");
    CHECK(upload.kind == UploadOutcome::published && upload.revision_id == "r1");
    CHECK(client.download("report", destination).kind == DownloadOutcome::saved);
    CHECK(contents(destination) == payload);
    client.disconnect();
}

void a_login_never_reaches_the_wrong_server() {
    const Authority stranger(world().directory.path);
    const auto impostor = stranger.issue();
    const auto old = world().authority.issue({.starts_in = -7200, .ends_in = -3600});
    const auto self = world().authority.self_signed();
    const auto elsewhere = world().authority.issue({.names = "DNS:other.test"});
    for (const auto& files : {impostor, old, self, elsewhere}) {
        const TlsServer wrong(files.chain, files.key);
        const auto [near, far] = connected_tcp_sockets();
        const std::jthread peer([&wrong, far] {
            ScriptedServer server(wrong.accept(far));
            CHECK(server.handshake() == IoStatus::failed);
            CHECK(server.rest() == std::pair(""s, IoStatus::failed));
        });
        ClientOptions options;
        options.timeout = 10s;
        Client client(world().client.connect(near, "server.test"), options);
        const auto error = client.login("synthetic");
        CHECK(error && !error->from_server && error->code == "handshake_failed");
        CHECK(!client.ready());
    }
}

} // namespace

int main(int argc, char** argv) {
    const std::pair<std::string_view, void (*)()> tests[] = {
#define TEST(name) {#name, name}
        TEST(data_crosses_awkward_sockets),
        TEST(only_the_named_and_trusted_server_is_accepted),
        TEST(names_and_addresses_are_verified),
        TEST(unverifiable_hosts_are_refused),
        TEST(every_socket_is_closed_once),
        TEST(the_system_store_is_the_default),
        TEST(unusable_files_are_refused),
        TEST(names_but_not_addresses_are_announced),
        TEST(older_protocols_are_refused),
        TEST(peers_without_tls_are_refused),
        TEST(only_a_farewell_ends_the_stream_cleanly),
        TEST(a_vanished_peer_raises_no_signal),
        TEST(decrypted_input_is_read_without_polling),
        TEST(stale_errors_do_not_leak_in),
        TEST(an_unfinished_write_never_arrives),
        TEST(a_stalled_write_resumes_from_any_buffer),
        TEST(only_accepted_bytes_survive_a_close),
        TEST(key_updates_mix_with_stalled_writes),
        TEST(a_flood_of_key_updates_is_read_piecemeal),
        TEST(a_shredded_handshake_is_read_piecemeal),
        TEST(a_real_client_works_over_tls),
        TEST(a_login_never_reaches_the_wrong_server),
#undef TEST
    };
    for (const auto& [name, run] : tests) {
        if (argc < 2 || name == argv[1]) {
            run();
        }
    }
}
