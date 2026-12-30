#pragma once

#include "plain_transport.hpp"

#include <tcli/client.hpp>
#include <tcli/server.hpp>

#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>

namespace tcli::test {

// Holds whoever passes while it is closed.
class Gate {
public:
    void close();
    void open();
    void hold_only_waiting(); // Whoever waits stays, and later callers walk past.
    void pass();
    void await_arrivals(int count); // Waits until this many callers stand at the closed gate.

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool closed_ = false;
    bool bypassed_ = false;
    int waiting_ = 0;
};

// The token "token-alice" belongs to alice, unless she was revoked.
class FakeIdentities final : public Identities {
public:
    std::variant<Identity, LoginError> authenticate(std::string_view token) override;
    Access access(const Identity& identity) override;

    void revoke(std::string_view user);
    void restore(std::string_view user);
    void replace_token(std::string_view user); // Sessions from before are revoked.
    void break_down(bool broken);              // Every answer is unknown meanwhile.
    int unknown_answers();                     // Calls of access while broken down.
    int checks(std::string_view user);         // Finished calls of access for this user.

    Gate login;     // Passed by every authenticate call.
    Gate admission; // Passed by every access call.

private:
    std::mutex mutex_;
    std::set<std::string, std::less<>> revoked_;
    std::multiset<std::string, std::less<>> checked_;
    std::map<std::string, int, std::less<>> tokens_; // How often each was replaced.
    bool broken_ = false;
    int unknown_answers_ = 0;
};

// Passed by every LIST, begin_upload and open of the store for the user "held", to occupy
// storage workers. The linker routes these calls through here, see CMakeLists.txt.
extern Gate& held_storage;
// How many such calls the server made for this user, in the whole program.
int storage_requests(std::string_view user);

class TempDirectory {
public:
    TempDirectory();
    ~TempDirectory();
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

struct LoopbackOptions {
    Limits limits = {};
    StoreHooks hooks = {};
    Log log = {}; // For the server. The store has its own in hooks.
    TransportFactory transports = plain();

    static TransportFactory plain(IoCaps caps = {});
};

// A server on its own thread, listening on a free loopback port, with a store of its own.
class Loopback {
public:
    explicit Loopback(LoopbackOptions options = {});
    ~Loopback(); // Opens every gate, then stops the server and waits for it.

    [[nodiscard]] int connect() const; // A connected blocking socket.
    void connect_with(int socket) const;
    [[nodiscard]] Client client(ClientOptions options = {}, IoCaps caps = {}) const;
    [[nodiscard]] Client login(std::string_view user, ClientOptions options = {},
                               IoCaps caps = {}) const;

    // Waits until the statistics satisfy the condition, and fails the test after 10 s.
    void await(const std::function<bool(const ServerStats&)>& condition) const;
    void await_idle() const; // No transfer holds a slot.

    void join();                                       // Waits for run() to return after a stop.
    [[nodiscard]] std::chrono::nanoseconds cpu_time(); // Used by the loop thread.

    Server& server() { return *server_; }
    Store& store() { return store_; }
    [[nodiscard]] const std::filesystem::path& root() const { return root_.path(); }

    FakeIdentities identities;

private:
    TempDirectory root_;
    Store store_;
    int port_ = 0;
    std::unique_ptr<Server> server_;
    std::thread thread_;
};

} // namespace tcli::test
