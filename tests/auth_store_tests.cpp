#include "check.hpp"

#include <tcli/auth_store.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <spawn.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <sqlite3.h>

namespace {

bool disk_fails = false;

int synchronize(long call, int fd) {
    if (disk_fails) {
        errno = EIO;
        return -1;
    }
    return static_cast<int>(syscall(call, fd));
}

} // namespace

// These replace the C library's, also for SQLite.
extern "C" int fsync(int fd) {
    return synchronize(SYS_fsync, fd);
}
extern "C" int fdatasync(int fd) {
    return synchronize(SYS_fdatasync, fd);
}

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;

struct Directory {
    fs::path path;
    Directory() {
        auto name = (fs::temp_directory_path() / "tcli-auth-XXXXXX").string();
        CHECK(mkdtemp(name.data()) != nullptr);
        path = name;
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    ~Directory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    [[nodiscard]] fs::path file() const { return path / "auth.db"; }
};

std::string add(AuthStore& store, std::string_view name) {
    const auto added = store.add_user(name);
    CHECK(std::holds_alternative<std::string>(added));
    return std::get<std::string>(added);
}

using Login = std::variant<Identity, LoginError>;

std::string user_of(AuthStore& store, std::string_view token) {
    const auto login = store.authenticate(token);
    const auto* const identity = std::get_if<Identity>(&login);
    return identity ? identity->user : "";
}

Identity log_in(AuthStore& store, std::string_view token) {
    const auto login = store.authenticate(token);
    CHECK(std::holds_alternative<Identity>(login));
    return std::get<Identity>(login);
}

bool refused(AuthStore& store, std::string_view token) {
    return store.authenticate(token) == Login(LoginError::refused);
}

template <class T>
bool fails(const std::variant<T, AuthError>& result, AuthError error) {
    const auto* actual = std::get_if<AuthError>(&result);
    return actual && *actual == error;
}

std::vector<User> users(AuthStore& store) {
    return std::get<std::vector<User>>(store.list_users());
}

// Another process running this binary. SQLite must not be used across a plain fork.
class Process {
public:
    explicit Process(std::vector<std::string> arguments) {
        arguments.insert(arguments.begin(), "auth_store_tests");
        std::vector<char*> raw;
        for (auto& argument : arguments) {
            raw.push_back(argument.data());
        }
        raw.push_back(nullptr);
        CHECK(posix_spawn(&id_, "/proc/self/exe", nullptr, nullptr, raw.data(), environ) == 0);
    }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process() { CHECK(id_ == 0); }

    int wait() {
        int status = 0;
        CHECK(waitpid(std::exchange(id_, 0), &status, 0) > 0);
        return status;
    }

private:
    pid_t id_ = 0;
};

constexpr int batch = 20;

// What a spawned process does.
int run_child(const std::string& command, const std::string& file, const std::string& name) {
    AuthStore store(file);
    if (command == "revoke-and-die") {
        CHECK(!store.revoke_user(name));
        // The change must already be safe, without any cleanup.
        (void)raise(SIGKILL);
    } else if (command == "add-batch") {
        for (int i = 0; i < batch; ++i) {
            (void)add(store, name + std::to_string(i));
        }
    }
    return EXIT_SUCCESS;
}

void a_token_identifies_its_user() {
    const Directory directory;
    std::string alice;
    std::string bob;
    {
        AuthStore store(directory.file());
        alice = add(store, "alice");
        bob = add(store, "bob");
        CHECK(alice.size() == 64 && bob.size() == 64 && alice != bob);
        CHECK(alice.find_first_not_of("0123456789abcdef") == std::string::npos);
        CHECK(user_of(store, alice) == "alice");
        CHECK(store.access(log_in(store, alice)) == Access::allowed);
    }
    AuthStore reopened(directory.file());
    CHECK(user_of(reopened, alice) == "alice");
    CHECK(user_of(reopened, bob) == "bob");
    CHECK((users(reopened) == std::vector<User>{{"alice", false}, {"bob", false}}));
}

void anything_else_is_denied() {
    const Directory directory;
    AuthStore store(directory.file());
    CHECK(refused(store, ""));
    const auto token = add(store, "alice");
    CHECK(refused(store, ""));
    CHECK(refused(store, "alice"));
    CHECK(refused(store, token.substr(1)));
    CHECK(refused(store, token + "0"));
    CHECK(refused(store, token + "\0"s));
    CHECK(refused(store, std::string(64, '0')));
    const auto alice = log_in(store, token);
    for (const auto& name : {"bob"s, "Alice"s, "alice\0"s, ""s, "alice' OR '1'='1"s}) {
        CHECK(store.access({name, alice.credential}) == Access::revoked);
    }
    CHECK(store.access({"alice", ""}) == Access::revoked);
    CHECK(store.access({"alice", token}) == Access::revoked);
    CHECK(alice.credential.find(token) == std::string::npos);
}

void names_are_checked() {
    const Directory directory;
    AuthStore store(directory.file());
    for (const auto& name :
         {""s, std::string(65, 'a'), "a b"s, "a/b"s, "a\0"s, "\xc3\xa9"s, "a\n"s}) {
        CHECK(fails(store.add_user(name), AuthError::invalid_name));
        CHECK(fails(store.replace_token(name), AuthError::invalid_name));
        CHECK(store.revoke_user(name) == AuthError::invalid_name);
    }
    CHECK(users(store).empty());
    (void)add(store, std::string(64, 'a'));
    (void)add(store, "Az09._-");
}

void a_name_is_used_once() {
    const Directory directory;
    AuthStore store(directory.file());
    const auto token = add(store, "alice");
    CHECK(fails(store.add_user("alice"), AuthError::already_exists));
    CHECK(user_of(store, token) == "alice");

    const auto alice = log_in(store, token);
    CHECK(store.revoke_user("bob") == AuthError::not_found);
    CHECK(!store.revoke_user("alice"));
    CHECK(refused(store, token));
    CHECK(store.access(alice) == Access::revoked);
    CHECK(!store.revoke_user("alice"));
    CHECK(fails(store.add_user("alice"), AuthError::revoked));
    CHECK(store.access(alice) == Access::revoked);
    CHECK((users(store) == std::vector<User>{{"alice", true}}));
}

void a_replaced_token_ends_its_sessions() {
    const Directory directory;
    AuthStore store(directory.file());
    const auto bob = log_in(store, add(store, "bob"));
    const auto old_token = add(store, "alice");
    const auto old_session = log_in(store, old_token);

    const auto replaced = store.replace_token("alice");
    CHECK(std::holds_alternative<std::string>(replaced));
    const auto& token = std::get<std::string>(replaced);
    CHECK(token.size() == 64 && token != old_token);
    CHECK(refused(store, old_token));
    CHECK(store.access(old_session) == Access::revoked);
    const auto session = log_in(store, token);
    CHECK(session.user == "alice" && store.access(session) == Access::allowed);
    CHECK(store.access(bob) == Access::allowed);

    CHECK(fails(store.replace_token("carol"), AuthError::not_found));
    CHECK(!store.revoke_user("alice"));
    CHECK(fails(store.replace_token("alice"), AuthError::revoked));
    CHECK(refused(store, token) && store.access(session) == Access::revoked);
    CHECK((users(store) == std::vector<User>{{"alice", true}, {"bob", false}}));
}

void other_processes_change_it() {
    const Directory directory;
    AuthStore store(directory.file());
    const auto token = add(store, "alice");
    const auto alice = log_in(store, token);
    CHECK(store.access(alice) == Access::allowed);

    Process revoke({"revoke-and-die", directory.file(), "alice"});
    const int status = revoke.wait();
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(store.access(alice) == Access::revoked);
    CHECK(refused(store, token));

    Process adds({"add-batch", directory.file(), "user"});
    CHECK(adds.wait() == 0);
    CHECK(users(store).size() == batch + 1);
}

mode_t mode_of(const fs::path& path) {
    struct stat info{};
    CHECK(stat(path.c_str(), &info) == 0);
    return info.st_mode & 0777;
}

void files_are_private_and_hold_no_token() {
    const Directory directory;
    const auto mask = umask(0);
    std::vector<std::string> tokens;
    const auto scan = [&] {
        std::size_t files = 0;
        for (const auto& entry : fs::directory_iterator(directory.path)) {
            ++files;
            CHECK(mode_of(entry.path()) == 0600);
            std::ifstream file(entry.path(), std::ios::binary);
            const std::string bytes{std::istreambuf_iterator<char>(file), {}};
            for (const auto& token : tokens) {
                CHECK(bytes.find(token) == std::string::npos);
                std::string raw;
                for (std::size_t i = 0; i < token.size(); i += 2) {
                    raw += static_cast<char>(std::stoi(token.substr(i, 2), nullptr, 16));
                }
                CHECK(bytes.find(raw) == std::string::npos);
            }
        }
        return files;
    };
    {
        AuthStore store(directory.file());
        tokens = {add(store, "alice"), add(store, "bob")};
        CHECK(!store.revoke_user("bob"));
        CHECK(scan() > 0);
    }
    CHECK(scan() == 1);

    // An existing file loses access that it should never have had.
    CHECK(chmod(directory.file().c_str(), 0644) == 0);
    AuthStore store(directory.file());
    CHECK(mode_of(directory.file()) == 0600);
    CHECK(user_of(store, tokens[0]) == "alice");
    umask(mask);
}

bool unusable(const fs::path& file) {
    try {
        const AuthStore store(file);
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

void unusable_files_are_refused() {
    const Directory directory;
    CHECK(unusable(directory.path));
    CHECK(unusable(directory.path / "missing" / "auth.db"));
    std::ofstream(directory.path / "garbage") << std::string(5000, 'x');
    CHECK(unusable(directory.path / "garbage"));
}

void execute(const fs::path& file, const char* sql) {
    sqlite3* database = nullptr;
    CHECK(sqlite3_open(file.c_str(), &database) == SQLITE_OK);
    CHECK(sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(database) == SQLITE_OK);
}

void other_databases_are_left_alone() {
    const Directory directory;
    execute(directory.file(), "CREATE TABLE revisions (id TEXT)");
    CHECK(chmod(directory.file().c_str(), 0644) == 0);
    CHECK(unusable(directory.file()));
    execute(directory.file(), "PRAGMA user_version = 1");
    CHECK(unusable(directory.file()));
    CHECK(mode_of(directory.file()) == 0644);
}

void newer_formats_are_refused() {
    const Directory directory;
    { const AuthStore store(directory.file()); }
    execute(directory.file(), "PRAGMA user_version = 2");
    CHECK(unusable(directory.file()));
}

// Otherwise a power loss could bring a revoked user back.
void changes_that_cannot_reach_the_disk_are_not_confirmed() {
    const Directory directory;
    AuthStore store(directory.file());
    (void)add(store, "alice");
    disk_fails = true;
    CHECK(store.revoke_user("alice") == AuthError::failed);
    CHECK(fails(store.replace_token("alice"), AuthError::failed));
    CHECK(fails(store.add_user("bob"), AuthError::failed));
    disk_fails = false;
    CHECK(!store.revoke_user("alice"));
    CHECK((users(store) == std::vector<User>{{"alice", true}}));
}

void database_errors_leave_access_unknown() {
    const Directory directory;
    std::vector<std::string> lines;
    AuthStore store(directory.file(), [&](std::string_view line) { lines.emplace_back(line); });
    const auto token = add(store, "alice");
    const auto alice = log_in(store, token);
    CHECK(refused(store, "unknown"));
    CHECK(lines.empty()); // An ordinary refusal.
    execute(directory.file(), "ALTER TABLE users RENAME TO hidden");
    CHECK(store.access(alice) == Access::unknown);
    CHECK(store.authenticate(token) == Login(LoginError::unknown));
    CHECK(lines == std::vector<std::string>(2, "read the user database: no such table: users"));
    CHECK(fails(store.list_users(), AuthError::failed));
    CHECK(fails(store.add_user("bob"), AuthError::failed));
    CHECK(fails(store.replace_token("alice"), AuthError::failed));
    CHECK(store.revoke_user("alice") == AuthError::failed);
    execute(directory.file(), "ALTER TABLE hidden RENAME TO users");
    CHECK(store.access(alice) == Access::allowed);
}

// No lookup may be denied, and no change lost, because someone else is busy.
void threads_and_processes_share_it() {
    const Directory directory;
    std::vector<std::unique_ptr<Process>> processes;
    // The first ones also race to create the file.
    for (const auto* name : {"p", "q", "r", "s"}) {
        processes.push_back(std::make_unique<Process>(
            std::vector<std::string>{"add-batch", directory.file(), name}));
    }
    AuthStore store(directory.file());
    const auto token = add(store, "alice");
    const auto alice = log_in(store, token);
    std::atomic<bool> done = false;
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&, i] {
                (void)add(store, "thread" + std::to_string(i));
                do {
                    CHECK(store.access(alice) == Access::allowed);
                    CHECK(user_of(store, token) == "alice");
                } while (!done);
            });
        }
        for (const auto& process : processes) {
            CHECK(process->wait() == 0);
        }
        done = true;
    }
    CHECK(users(store).size() == 4 * batch + 4 + 1);
}

void a_lost_database_is_not_replaced() {
    const auto refuses = [](const fs::path& file) {
        try {
            const AuthStore store(file, {}, IfMissing::must_exist);
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };
    const Directory directory;
    CHECK(refuses(directory.file()));
    CHECK(!fs::exists(directory.file()));
    for (const auto* content : {"", "\n"}) { // SQLite takes both for a new database.
        std::ofstream(directory.file()) << content;
        CHECK(refuses(directory.file()));
        CHECK(fs::file_size(directory.file()) == std::string_view(content).size());
    }
    fs::remove(directory.file());
    sqlite3* database = nullptr;
    CHECK(sqlite3_open(directory.file().c_str(), &database) == SQLITE_OK);
    CHECK(sqlite3_exec(database, "VACUUM", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(database);
    CHECK(refuses(directory.file()));

    fs::remove(directory.file());
    std::string token;
    {
        AuthStore created(directory.file());
        token = add(created, "alice");
    }
    AuthStore existing(directory.file(), {}, IfMissing::must_exist);
    CHECK(user_of(existing, token) == "alice");
}

// Many processes creating the same file at once must all succeed.
void creation_can_race() {
    for (int round = 0; round < 10; ++round) {
        const Directory directory;
        std::vector<std::unique_ptr<Process>> processes;
        for (int i = 0; i < 8; ++i) {
            processes.push_back(
                std::make_unique<Process>(std::vector<std::string>{"open", directory.file(), ""}));
        }
        for (const auto& process : processes) {
            CHECK(process->wait() == 0);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 4) {
        return run_child(argv[1], argv[2], argv[3]);
    }
    const std::pair<std::string_view, void (*)()> tests[] = {
#define TEST(name) {#name, name}
        TEST(a_token_identifies_its_user),
        TEST(anything_else_is_denied),
        TEST(names_are_checked),
        TEST(a_name_is_used_once),
        TEST(a_replaced_token_ends_its_sessions),
        TEST(other_processes_change_it),
        TEST(files_are_private_and_hold_no_token),
        TEST(unusable_files_are_refused),
        TEST(other_databases_are_left_alone),
        TEST(newer_formats_are_refused),
        TEST(a_lost_database_is_not_replaced),
        TEST(changes_that_cannot_reach_the_disk_are_not_confirmed),
        TEST(database_errors_leave_access_unknown),
        TEST(threads_and_processes_share_it),
        TEST(creation_can_race),
#undef TEST
    };
    // An argument selects one test.
    for (const auto& [name, run] : tests) {
        if (argc < 2 || name == argv[1]) {
            run();
        }
    }
}
