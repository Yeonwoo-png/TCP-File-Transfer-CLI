// The server, and the administration of its users.
#include "failure_log.hpp"
#include "standard_descriptors.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <tcli/auth_store.hpp>
#include <tcli/file_descriptor.hpp>
#include <tcli/server.hpp>
#include <tcli/store.hpp>
#include <tcli/tls_transport.hpp>

namespace {

using namespace tcli;
namespace fs = std::filesystem;

constexpr std::string_view usage =
    "Usage:\n"
    "  tcli-server serve --data DIR --cert FILE --key FILE [options]\n"
    "  tcli-server user add NAME --data DIR       create a user and print the token once\n"
    "  tcli-server user replace-token NAME --data DIR   print a new token, the old one stops "
    "working\n"
    "  tcli-server user revoke NAME --data DIR    deny a user for good, also while serving\n"
    "  tcli-server user list --data DIR\n"
    "\n"
    "Options for serve, with their defaults:\n"
    "  --listen ADDRESS            every address\n"
    "  --port PORT                 7443, or 0 for any free port\n"
    "  --max-file-size BYTES       10737418240\n"
    "  --space-per-user BYTES      unlimited. Counts files and unfinished uploads, and 4096\n"
    "                              more for each\n"
    "  --transfers N               16\n"
    "  --transfers-per-user N      8\n"
    "  --workers N                 8, of which one user can occupy half\n"
    "  --connections N             256\n"
    "  --connections-per-address N 32, in IPv6 for each /64 network\n"
    "  --buffer-size BYTES         65536, two for each transfer\n"
    "  --login-timeout SECONDS     10\n"
    "  --idle-timeout SECONDS      300\n"
    "  --transfer-timeout SECONDS  60, the window in which a transfer must keep up the\n"
    "                              minimum rate\n"
    "  --min-transfer-rate BYTES   65536 per second, approximately. A short window with a\n"
    "                              high rate can end honest transfers\n"
    "\n"
    "--cert holds the certificate chain, the server's own first. Run every command as the\n"
    "same system user, who alone can read DIR.\n";

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Arguments {
    std::vector<std::string> words;
    std::map<std::string, std::string, std::less<>> options;

    // Removes the option, so that whatever is left over is unknown.
    std::optional<std::string> take(std::string_view name) {
        const auto place = options.find(name);
        if (place == options.end()) {
            return std::nullopt;
        }
        auto value = std::move(place->second);
        options.erase(place);
        return value;
    }
    std::string require(std::string_view name) {
        auto value = take(name);
        if (!value || value->empty()) {
            throw UsageError("missing " + std::string(name));
        }
        return *value;
    }
    template <class T>
    void take_number(std::string_view name, T& target, std::uint64_t most) {
        const auto text = take(name);
        if (!text) {
            return;
        }
        std::uint64_t value = 0;
        const auto* const end = text->data() + text->size();
        const auto [stop, error] = std::from_chars(text->data(), end, value);
        if (error != std::errc() || stop != end || value == 0 || value > most) {
            throw UsageError(std::string(name) + " needs a whole number from 1 to " +
                             std::to_string(most));
        }
        target = T(value);
    }
    void finish() const {
        if (!options.empty()) {
            throw UsageError("unknown option " + options.begin()->first);
        }
    }
};

Arguments parse(int argc, char** argv) {
    Arguments arguments;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (!argument.starts_with("--")) {
            arguments.words.push_back(argument);
        } else if (++i == argc) {
            throw UsageError(argument + " needs a value");
        } else if (!arguments.options.emplace(argument, argv[i]).second) {
            throw UsageError(argument + " was given twice");
        }
    }
    return arguments;
}

// Users are created before the first serve, so either command may create the directory.
void create_data_directory(const fs::path& data) {
    const bool created = ::mkdir(data.c_str(), 0700) == 0;
    if (!created && errno != EEXIST) {
        throw std::system_error(errno, std::generic_category(), "cannot create " + data.string());
    }
    // The new entry has to survive power loss as well. Repeat this for an existing directory,
    // because an earlier run may have ended before it.
    const FileDescriptor parent(::open((data / "..").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    const int error = !parent || ::fsync(parent.get()) != 0 ? errno : 0;
    // An existing directory may have a parent that we cannot open or that cannot be synchronized.
    if (error == 0 || (!created && (!parent || error == EINVAL))) {
        return;
    }
    if (created) {
        ::rmdir(data.c_str()); // Otherwise the next run would take it for a durable one.
    }
    throw std::system_error(error, std::generic_category(),
                            "cannot synchronize the parent of " + data.string());
}

// Creates the user database only for a new installation.
AuthStore open_users(const fs::path& data, Log log = {}) {
    // The user database is on disk before anything else here is created, so any of these proves
    // that there was one. Look before opening it: another process may be creating it all right
    // now.
    const bool used = fs::exists(data / "auth.db-wal") || fs::exists(data / "store/store.db") ||
                      fs::exists(data / "store/objects");
    return AuthStore(data / "auth.db", std::move(log),
                     used ? IfMissing::must_exist : IfMissing::create);
}

FileDescriptor listen_on(const std::string& address, const std::string& port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* found = nullptr;
    if (const int error = getaddrinfo(address.empty() ? nullptr : address.c_str(), port.c_str(),
                                      &hints, &found)) {
        throw std::runtime_error("cannot listen: " + std::string(gai_strerror(error)));
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(found, freeaddrinfo);
    int error = 0;
    // Without an address, an IPv6 socket serves IPv4 too. Fall back where IPv6 is off.
    for (const int family : {AF_INET6, AF_INET}) {
        for (const auto* place = found; place != nullptr; place = place->ai_next) {
            if (place->ai_family != family) {
                continue;
            }
            FileDescriptor listener(
                ::socket(family, place->ai_socktype | SOCK_CLOEXEC, place->ai_protocol));
            if (!listener) {
                error = errno;
                continue;
            }
            const int on = 1;
            const int off = 0;
            ::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
            if (family == AF_INET6) {
                ::setsockopt(listener.get(), IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
            }
            if (::bind(listener.get(), place->ai_addr, place->ai_addrlen) == 0 &&
                ::listen(listener.get(), SOMAXCONN) == 0) {
                return listener;
            }
            error = errno;
        }
    }
    throw std::system_error(error, std::generic_category(), "cannot listen");
}

int port_of(const FileDescriptor& listener) {
    sockaddr_storage address{};
    socklen_t size = sizeof address;
    if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &size) != 0) {
        throw std::system_error(errno, std::generic_category(), "getsockname");
    }
    return ntohs(address.ss_family == AF_INET6
                     ? reinterpret_cast<const sockaddr_in6&>(address).sin6_port
                     : reinterpret_cast<const sockaddr_in&>(address).sin_port);
}

Server* running = nullptr;
// Two signals can run this handler on two threads at the same time.
std::atomic<bool> stopping = false;
static_assert(std::atomic<bool>::is_always_lock_free);

void on_stop(int number) {
    if (stopping.exchange(true)) {
        ::_exit(128 + number); // The second signal ends the process at once.
    }
    running->stop();
}

int serve(Arguments& arguments) {
    if (arguments.words.size() != 1) {
        throw UsageError("serve takes only options");
    }
    constexpr std::uint64_t many = 1'000'000;
    Limits limits;
    arguments.take_number("--max-file-size", limits.max_file_size,
                          std::numeric_limits<std::int64_t>::max());
    std::uint64_t space_per_user = 0; // Not given.
    arguments.take_number("--space-per-user", space_per_user,
                          std::numeric_limits<std::int64_t>::max());
    arguments.take_number("--transfers", limits.transfers, many);
    arguments.take_number("--transfers-per-user", limits.transfers_per_user, many);
    arguments.take_number("--connections-per-address", limits.connections_per_address, many);
    arguments.take_number("--workers", limits.workers, 1'024);
    arguments.take_number("--connections", limits.connections, many);
    arguments.take_number("--buffer-size", limits.buffer_size, std::uint64_t{1} << 30);
    const auto seconds = [&](std::string_view name, std::chrono::milliseconds& target) {
        std::chrono::seconds value = std::chrono::duration_cast<std::chrono::seconds>(target);
        arguments.take_number(name, value, many);
        target = value;
    };
    seconds("--login-timeout", limits.login_timeout);
    seconds("--idle-timeout", limits.idle_timeout);
    seconds("--transfer-timeout", limits.transfer_timeout);
    // With the longest timeout this is far from overflowing.
    arguments.take_number("--min-transfer-rate", limits.min_transfer_rate, std::uint64_t{1} << 30);
    const auto address = arguments.take("--listen").value_or("");
    const auto port = arguments.take("--port").value_or("7443");
    // getaddrinfo would accept 65537 and use port 1.
    if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != port.npos ||
        std::stoi(port) > 65'535) {
        throw UsageError("--port needs a number from 0 to 65535");
    }
    const auto certificate = arguments.require("--cert");
    const auto key = arguments.require("--key");
    const fs::path data = arguments.require("--data");
    arguments.finish();

    const TlsServer tls(certificate, key);
    create_data_directory(data);
    FailureLog failures(STDERR_FILENO);
    const Log log = [&failures](std::string_view line) { failures.write(line); };
    AuthStore users = open_users(data, log);
    Store store(data / "store", {.after_step = {}, .log = log},
                space_per_user > 0 ? std::optional(space_per_user) : std::nullopt);
    auto listener = listen_on(address, port);
    const int bound = port_of(listener);
    Server server(
        listener.release(), [&tls](int socket) { return tls.accept(socket); }, users, store, limits,
        log);

    running = &server;
    struct sigaction action{};
    action.sa_handler = on_stop;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);

    std::cout << "Listening on port " << bound << std::endl;
    server.run();
    signal(SIGINT, SIG_IGN); // The handler's server is about to go.
    signal(SIGTERM, SIG_IGN);
    std::cout << "Stopped" << std::endl;
    return 0;
}

const char* explain(AuthError error) {
    switch (error) {
    case AuthError::invalid_name:
        return "a name is 1 to 64 letters, digits, dots, dashes and underscores";
    case AuthError::already_exists:
        return "that user already exists";
    case AuthError::revoked:
        return "that name was revoked and cannot be used again";
    case AuthError::not_found:
        return "there is no such user";
    case AuthError::failed:
        break;
    }
    return "the user database failed. Run user list to see whether the change was made";
}

void print_token(const std::string& token, const std::string& name) {
    if (!(std::cout << token << std::endl)) {
        throw std::runtime_error("cannot write the token to standard output. It is lost. Get "
                                 "another with user replace-token " +
                                 name);
    }
    std::cerr << "Keep this token. It cannot be shown again.\n";
}

void add_user(AuthStore& users, const std::string& name) {
    const auto token = users.add_user(name);
    if (const auto* error = std::get_if<AuthError>(&token)) {
        throw std::runtime_error(explain(*error));
    }
    print_token(std::get<std::string>(token), name);
}

void replace_token(AuthStore& users, const std::string& name) {
    const auto token = users.replace_token(name);
    if (const auto* error = std::get_if<AuthError>(&token)) {
        throw std::runtime_error(*error == AuthError::failed
                                     ? "the user database failed. The old token may not work any "
                                       "more. Run user replace-token again"
                                     : explain(*error));
    }
    print_token(std::get<std::string>(token), name);
}

void revoke_user(AuthStore& users, const std::string& name) {
    if (const auto error = users.revoke_user(name)) {
        throw std::runtime_error(explain(*error));
    }
    std::cout << "Revoked " << name << '\n';
}

void list_users(AuthStore& users) {
    const auto listed = users.list_users();
    if (const auto* error = std::get_if<AuthError>(&listed)) {
        throw std::runtime_error(explain(*error));
    }
    for (const auto& user : std::get<std::vector<User>>(listed)) {
        std::cout << user.name << (user.revoked ? "\trevoked" : "\tactive") << '\n';
    }
}

int manage_users(Arguments& arguments) {
    using Command = void (*)(AuthStore&, const std::string& name);
    static const std::map<std::string, Command, std::less<>> commands = {
        {"add", add_user}, {"replace-token", replace_token}, {"revoke", revoke_user}};

    const auto& words = arguments.words;
    const std::string action = words.size() > 1 ? words[1] : "";
    const auto command = commands.find(action);
    const bool listing = action == "list" && words.size() == 2;
    if (!listing && (command == commands.end() || words.size() != 3)) {
        throw UsageError("user takes add NAME, replace-token NAME, revoke NAME or list");
    }
    const fs::path data = arguments.require("--data");
    arguments.finish();
    if (action == "add") {
        create_data_directory(data);
    } else if (!fs::exists(data / "auth.db")) {
        throw std::runtime_error("there is no user database in " + data.string());
    }

    AuthStore users = open_users(data);
    if (listing) {
        list_users(users);
    } else {
        command->second(users, words[2]);
    }
    if (!std::cout.flush()) {
        throw std::runtime_error("cannot write to standard output");
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (!occupy_standard_descriptors()) {
        return 1;
    }
    if (std::any_of(argv + 1, argv + argc,
                    [](std::string_view word) { return word == "--help"; })) {
        std::cout << usage;
        return 0;
    }
    ::umask(077);             // Everything the server creates is private to its user.
    signal(SIGPIPE, SIG_IGN); // A closed output must not end a running server.
    try {
        auto arguments = parse(argc, argv);
        const auto command = arguments.words.empty() ? "" : arguments.words.front();
        if (command == "serve") {
            return serve(arguments);
        }
        if (command == "user") {
            return manage_users(arguments);
        }
        throw UsageError("give a command");
    } catch (const UsageError& error) {
        std::cerr << "tcli-server: " << error.what() << "\n\n" << usage;
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "tcli-server: " << error.what() << '\n';
        return 1;
    }
}
