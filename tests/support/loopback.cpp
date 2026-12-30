#include "loopback.hpp"

#include "../check.hpp"

#include <chrono>
#include <cstdlib>
#include <ctime>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

using ListAnswer = std::variant<tcli::ListResult, tcli::RequestError, tcli::StoreError>;
using UploadAnswer = std::variant<tcli::StagedUpload, tcli::StoreError>;
using OpenAnswer = std::variant<tcli::StoredObject, tcli::StoreError>;

// With external linkage, as the linker has to find them.
#define STORE_CALL(result, name, symbol, argument)                                                 \
    result real_##name(tcli::Store&, std::string_view, argument) asm("__real_" symbol);            \
    result wrapped_##name(tcli::Store&, std::string_view, argument) asm("__wrap_" symbol);         \
    result wrapped_##name(tcli::Store& store, std::string_view user, argument request) {           \
        pass_storage(user);                                                                        \
        return real_##name(store, user, request);                                                  \
    }

namespace {

std::mutex requests_mutex;
std::map<std::string, int, std::less<>> requests;

void pass_storage(std::string_view user) {
    {
        const std::lock_guard lock(requests_mutex);
        ++requests[std::string(user)];
    }
    if (user == "held") {
        tcli::test::held_storage.pass();
    }
}

} // namespace

STORE_CALL(ListAnswer, list,
           "_ZN4tcli5Store4listESt17basic_string_viewIcSt11char_traitsIcEERKNS_4ListE",
           const tcli::List&)
STORE_CALL(UploadAnswer, begin_upload,
           "_ZN4tcli5Store12begin_uploadESt17basic_string_viewIcSt11char_traitsIcEERKNS_6UploadE",
           const tcli::Upload&)
STORE_CALL(OpenAnswer, open, "_ZN4tcli5Store4openESt17basic_string_viewIcSt11char_traitsIcEES4_",
           std::string_view)

namespace tcli::test {

// Outlives the exit of a failed test, whose threads may still wait on it.
Gate& held_storage = *new Gate;

int storage_requests(std::string_view user) {
    const std::lock_guard lock(requests_mutex);
    const auto place = requests.find(user);
    return place == requests.end() ? 0 : place->second;
}

using namespace std::literals;

void Gate::close() {
    const std::lock_guard lock(mutex_);
    closed_ = true;
    bypassed_ = false;
}

void Gate::hold_only_waiting() {
    const std::lock_guard lock(mutex_);
    bypassed_ = true;
}

void Gate::open() {
    {
        const std::lock_guard lock(mutex_);
        closed_ = false;
        bypassed_ = false;
    }
    changed_.notify_all();
}

void Gate::pass() {
    std::unique_lock lock(mutex_);
    if (bypassed_) {
        return;
    }
    ++waiting_;
    changed_.notify_all();
    changed_.wait(lock, [&] { return !closed_; });
    --waiting_;
}

void Gate::await_arrivals(int count) {
    std::unique_lock lock(mutex_);
    CHECK(changed_.wait_for(lock, 10s, [&] { return waiting_ >= count; }));
}

std::variant<Identity, LoginError> FakeIdentities::authenticate(std::string_view token) {
    login.pass();
    constexpr auto prefix = "token-"sv;
    if (!token.starts_with(prefix)) {
        return LoginError::refused;
    }
    const std::lock_guard lock(mutex_);
    if (broken_) {
        return LoginError::unknown;
    }
    std::string user(token.substr(prefix.size()));
    if (revoked_.contains(user)) {
        return LoginError::refused;
    }
    return Identity{user, std::to_string(tokens_[user])};
}

Access FakeIdentities::access(const Identity& identity) {
    const auto& user = identity.user;
    admission.pass();
    const std::lock_guard lock(mutex_);
    checked_.emplace(user);
    if (broken_) {
        ++unknown_answers_;
        return Access::unknown;
    }
    const bool replaced = identity.credential != std::to_string(tokens_[user]);
    return replaced || revoked_.contains(user) ? Access::revoked : Access::allowed;
}

void FakeIdentities::revoke(std::string_view user) {
    const std::lock_guard lock(mutex_);
    revoked_.emplace(user);
}

void FakeIdentities::restore(std::string_view user) {
    const std::lock_guard lock(mutex_);
    revoked_.erase(std::string(user));
}

void FakeIdentities::replace_token(std::string_view user) {
    const std::lock_guard lock(mutex_);
    ++tokens_[std::string(user)];
}

void FakeIdentities::break_down(bool broken) {
    const std::lock_guard lock(mutex_);
    broken_ = broken;
}

int FakeIdentities::unknown_answers() {
    const std::lock_guard lock(mutex_);
    return unknown_answers_;
}

int FakeIdentities::checks(std::string_view user) {
    const std::lock_guard lock(mutex_);
    return static_cast<int>(checked_.count(user));
}

TempDirectory::TempDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() / "tcli-server-XXXXXX").string();
    CHECK(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
}

TempDirectory::~TempDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
}

TransportFactory LoopbackOptions::plain(IoCaps caps) {
    return [caps](int socket) { return std::make_unique<PlainTransport>(socket, caps); };
}

Loopback::Loopback(LoopbackOptions options)
    : store_(root_.path() / "store", std::move(options.hooks)) {
    const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof address;
    CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&address), length) == 0);
    CHECK(::listen(listener, 64) == 0);
    CHECK(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    port_ = ntohs(address.sin_port);
    server_ = std::make_unique<Server>(listener, std::move(options.transports), identities, store_,
                                       std::move(options.limits), std::move(options.log));
    thread_ = std::thread([this] { server_->run(); });
}

Loopback::~Loopback() {
    identities.login.open();
    held_storage.open();
    identities.admission.open();
    server_->stop();
    join();
}

int Loopback::connect() const {
    const int end = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(end >= 0);
    connect_with(end);
    return end;
}

void Loopback::connect_with(int socket) const {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port_));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(::connect(socket, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
}

Client Loopback::client(ClientOptions options, IoCaps caps) const {
    return {std::make_unique<PlainTransport>(connect(), caps), options};
}

Client Loopback::login(std::string_view user, ClientOptions options, IoCaps caps) const {
    auto session = client(options, caps);
    CHECK(!session.login("token-" + std::string(user)));
    return session;
}

void Loopback::await(const std::function<bool(const ServerStats&)>& condition) const {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!condition(server_->stats())) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

void Loopback::await_idle() const {
    await([](const ServerStats& now) { return now.transfers == 0; });
}

void Loopback::join() {
    if (thread_.joinable()) {
        thread_.join();
    }
}

std::chrono::nanoseconds Loopback::cpu_time() {
    clockid_t clock;
    timespec used{};
    CHECK(pthread_getcpuclockid(thread_.native_handle(), &clock) == 0);
    CHECK(clock_gettime(clock, &used) == 0);
    return std::chrono::seconds(used.tv_sec) + std::chrono::nanoseconds(used.tv_nsec);
}

} // namespace tcli::test
