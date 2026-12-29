#include <tcli/tls_transport.hpp>

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace tcli {
namespace {

[[noreturn]] void fail(const std::string& what) {
    const char* reason = ERR_reason_error_string(ERR_peek_last_error());
    throw std::runtime_error(reason ? what + ": " + reason : what);
}

void require(bool succeeded, const std::string& what) {
    if (!succeeded) {
        fail(what);
    }
}

// OpenSSL's own socket BIO uses write, which raises SIGPIPE when the peer is gone.

TlsSocket& socket_of(BIO* bio) {
    return *static_cast<TlsSocket*>(BIO_get_data(bio));
}

// One call into OpenSSL works through any number of key updates or handshake fragments, so
// a peer could keep an event loop busy without ever logging in. After this many receives the
// socket claims to be empty. The rest stays in the kernel, where polling still reports it.
// A record takes two, one for its header and one for its content, if it is all there.
constexpr int receives_per_call = 64;

bool would_block() {
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

int send_bytes(BIO* bio, const char* bytes, std::size_t size, std::size_t* sent) {
    BIO_clear_retry_flags(bio);
    ssize_t count;
    do {
        count = ::send(socket_of(bio).fd, bytes, size, MSG_NOSIGNAL);
    } while (count < 0 && errno == EINTR);
    if (count < 0 && would_block()) {
        BIO_set_retry_write(bio);
    }
    *sent = count > 0 ? static_cast<std::size_t>(count) : 0;
    return count > 0;
}

int receive_bytes(BIO* bio, char* buffer, std::size_t size, std::size_t* received) {
    BIO_clear_retry_flags(bio);
    *received = 0;
    auto& socket = socket_of(bio);
    if (socket.receives_left == 0) {
        BIO_set_retry_read(bio);
        return 0;
    }
    --socket.receives_left;
    ssize_t count;
    do {
        count = ::recv(socket.fd, buffer, size, 0);
    } while (count < 0 && errno == EINTR);
    if (count < 0 && would_block()) {
        BIO_set_retry_read(bio);
    }
    *received = count > 0 ? static_cast<std::size_t>(count) : 0;
    return count > 0;
}

long control(BIO*, int command, long, void*) {
    return command == BIO_CTRL_FLUSH; // Nothing is buffered here.
}

const BIO_METHOD* socket_method() {
    static const auto* method = [] {
        auto* made = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "tcli socket");
        require(made && BIO_meth_set_write_ex(made, send_bytes) == 1 &&
                    BIO_meth_set_read_ex(made, receive_bytes) == 1 &&
                    BIO_meth_set_ctrl(made, control) == 1,
                "cannot set up TLS sockets");
        return made;
    }();
    return method;
}

// Settings that both sides share. System-wide OpenSSL configuration can preset any of them.
SSL_CTX* make_context(const SSL_METHOD* method) {
    ERR_clear_error();
    std::unique_ptr<SSL_CTX, TlsContextFree> context(SSL_CTX_new(method));
    // TLS 1.3 has no renegotiation. Without tickets there is no resumption or early data.
    require(context && SSL_CTX_set_min_proto_version(context.get(), TLS1_3_VERSION) == 1 &&
                SSL_CTX_set_max_proto_version(context.get(), TLS1_3_VERSION) == 1 &&
                SSL_CTX_set_num_tickets(context.get(), 0) == 1 &&
                SSL_CTX_set_max_early_data(context.get(), 0) == 1,
            "cannot set up TLS");
    SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_OFF);
    // Reading ahead could hide whole records from both epoll and pending().
    SSL_CTX_set_read_ahead(context.get(), 0);

    // Transport::write promises that the peer cannot have received the last byte offered
    // unless the result was ok. The peer cannot use any of a record until its final byte
    // arrives, and OpenSSL calls a record written only once the socket took all of it.
    //  - want_write: the record that holds the last byte is incomplete. Its remainder stays
    //    in OpenSSL, and only another write sends it.
    //  - failed: the same, and failure is permanent here, so nothing sends the remainder.
    //  - close: the destructor frees the remainder unsent. It skips close_notify after an
    //    unfinished write, so that OpenSSL has no reason to touch that record.
    // Each write offers OpenSSL one record at most, and partial writes cover a peer that
    // negotiated smaller ones. Otherwise a record could leave and the next one stall within
    // one call, whose want_write would hide that progress from the caller's timeout. A
    // moving buffer is safe because callers must offer the same bytes again, and OpenSSL
    // resends its own encrypted copy.
    SSL_CTX_set_mode(context.get(),
                     SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    // Go on after a key update, so that want_read means an empty socket or a flood.
    SSL_CTX_set_mode(context.get(), SSL_MODE_AUTO_RETRY);
    return context.release();
}

} // namespace

void TlsContextFree::operator()(ssl_ctx_st* context) const {
    SSL_CTX_free(context);
}

void TlsTransport::Free::operator()(ssl_st* ssl) const {
    SSL_free(ssl);
}

// Once the delegated constructor returns, the destructor closes the socket if this throws.
TlsTransport::TlsTransport(int socket, ssl_ctx_st* context) : TlsTransport(socket) {
    const int flags = fcntl(socket_.fd, F_GETFL);
    if (flags < 0 || fcntl(socket_.fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        throw std::system_error(errno, std::generic_category(), "nonblocking socket");
    }
    ERR_clear_error();
    ssl_.reset(SSL_new(context));
    BIO* bio = BIO_new(socket_method());
    if (!ssl_ || !bio) {
        BIO_free(bio);
        fail("cannot set up TLS");
    }
    BIO_set_data(bio, &socket_);
    BIO_set_init(bio, 1);
    SSL_set_bio(ssl_.get(), bio, bio);
}

TlsTransport::~TlsTransport() {
    if (ssl_ && failure_.empty() && !write_unfinished_ && SSL_is_init_finished(ssl_.get())) {
        ERR_clear_error();
        (void)SSL_shutdown(ssl_.get()); // One attempt. A full socket must not delay closing.
    }
    ssl_.reset();
    ::close(socket_.fd);
}

// Before every handshake, read and write. Each of them can receive, because each can handshake.
void TlsTransport::prepare_call() {
    ERR_clear_error();
    socket_.receives_left = receives_per_call;
}

IoStatus TlsTransport::handshake() {
    if (!failure_.empty()) {
        return IoStatus::failed;
    }
    prepare_call();
    return status_of(SSL_do_handshake(ssl_.get()));
}

IoResult TlsTransport::read(std::span<std::byte> buffer) {
    if (!failure_.empty()) {
        return {IoStatus::failed, 0};
    }
    if (buffer.empty()) {
        return {IoStatus::ok, 0};
    }
    std::size_t count = 0;
    prepare_call();
    const auto status = status_of(SSL_read_ex(ssl_.get(), buffer.data(), buffer.size(), &count));
    return {status, status == IoStatus::ok ? count : 0};
}

IoResult TlsTransport::write(std::span<const std::byte> bytes) {
    if (!failure_.empty()) {
        return {IoStatus::failed, 0};
    }
    if (bytes.empty()) {
        return {IoStatus::ok, 0};
    }
    std::size_t count = 0;
    prepare_call();
    const auto offered = std::min<std::size_t>(bytes.size(), SSL3_RT_MAX_PLAIN_LENGTH);
    const auto status = status_of(SSL_write_ex(ssl_.get(), bytes.data(), offered, &count));
    write_unfinished_ = status != IoStatus::ok;
    return {status, status == IoStatus::ok ? count : 0};
}

bool TlsTransport::pending() const {
    return SSL_pending(ssl_.get()) > 0;
}

IoStatus TlsTransport::status_of(int result) {
    switch (SSL_get_error(ssl_.get(), result)) {
    case SSL_ERROR_NONE:
        return IoStatus::ok;
    case SSL_ERROR_WANT_READ:
        return IoStatus::want_read;
    case SSL_ERROR_WANT_WRITE:
        return IoStatus::want_write;
    case SSL_ERROR_ZERO_RETURN:
        return IoStatus::closed;
    default:
        break;
    }
    // Both functions return static text.
    const auto verdict = SSL_get_verify_result(ssl_.get());
    const char* reason = verdict != X509_V_OK ? X509_verify_cert_error_string(verdict)
                                              : ERR_reason_error_string(ERR_peek_error());
    failure_ = reason ? reason : "connection lost";
    return IoStatus::failed;
}

TlsClient::TlsClient(const std::optional<std::filesystem::path>& ca_file)
    : context_(make_context(TLS_client_method())) {
    if (ca_file) {
        require(SSL_CTX_load_verify_file(context_.get(), ca_file->c_str()) == 1,
                "cannot use CA file " + ca_file->string());
    } else {
        require(SSL_CTX_set_default_verify_paths(context_.get()) == 1,
                "cannot use the system CA store");
    }
    SSL_CTX_set_verify(context_.get(), SSL_VERIFY_PEER, nullptr);
}

std::unique_ptr<TlsTransport> TlsClient::connect(int socket, const std::string& host) const {
    std::unique_ptr<TlsTransport> transport(new TlsTransport(socket, context_.get()));
    auto* ssl = transport->ssl_.get();
    // OpenSSL takes an empty host for "do not check" and ".example.com" for any subdomain.
    if (host.empty() || host.front() == '.' || host.find('\0') != std::string::npos) {
        throw std::invalid_argument("not a host name or IP address");
    }
    ERR_clear_error();
    auto* rules = SSL_get0_param(ssl);
    if (X509_VERIFY_PARAM_set1_ip_asc(rules, host.c_str()) != 1) {
        X509_VERIFY_PARAM_set_hostflags(rules, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (X509_VERIFY_PARAM_set1_host(rules, host.data(), host.size()) != 1 ||
            SSL_set_tlsext_host_name(ssl, host.c_str()) != 1) {
            throw std::invalid_argument("not a host name or IP address");
        }
    }
    SSL_set_connect_state(ssl);
    return transport;
}

TlsServer::TlsServer(const std::filesystem::path& chain_file, const std::filesystem::path& key_file)
    : context_(make_context(TLS_server_method())) {
    require(SSL_CTX_use_certificate_chain_file(context_.get(), chain_file.c_str()) == 1,
            "cannot use certificate " + chain_file.string());
    // Without this, OpenSSL would ask for an encrypted key's password on the terminal.
    SSL_CTX_set_default_passwd_cb(context_.get(), [](char*, int, int, void*) { return -1; });
    require(SSL_CTX_use_PrivateKey_file(context_.get(), key_file.c_str(), SSL_FILETYPE_PEM) == 1,
            "cannot use private key " + key_file.string());
    // The call above misses a key of another type than the certificate's.
    require(SSL_CTX_check_private_key(context_.get()) == 1,
            "certificate and private key do not match");
}

std::unique_ptr<TlsTransport> TlsServer::accept(int socket) const {
    std::unique_ptr<TlsTransport> transport(new TlsTransport(socket, context_.get()));
    SSL_set_accept_state(transport->ssl_.get());
    return transport;
}

} // namespace tcli
