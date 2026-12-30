#include <tcli/auth_store.hpp>

#include "hex.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <sqlite3.h>

#include <tcli/file_descriptor.hpp>
#include <tcli/sha256.hpp>

namespace tcli {
namespace {

// One prepared statement. Failures to prepare or bind surface from step.
class Statement {
public:
    Statement(sqlite3* database, const char* sql) {
        status_ = sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr);
    }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement() { sqlite3_finalize(statement_); }

    // The bound data must outlive the statement.
    Statement& bind(int index, std::string_view text) {
        return note(sqlite3_bind_text64(statement_, index, text.data(), text.size(), SQLITE_STATIC,
                                        SQLITE_UTF8));
    }
    Statement& bind(int index, const Digest& digest) {
        return note(
            sqlite3_bind_blob64(statement_, index, digest.data(), digest.size(), SQLITE_STATIC));
    }

    Statement& bind_blob(int index, std::string_view bytes) {
        return note(
            sqlite3_bind_blob64(statement_, index, bytes.data(), bytes.size(), SQLITE_STATIC));
    }

    // SQLITE_ROW, SQLITE_DONE or an error.
    int step() { return status_ == SQLITE_OK ? sqlite3_step(statement_) : status_; }

    std::string text(int column) {
        const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(statement_, column));
        const auto size = static_cast<std::size_t>(sqlite3_column_bytes(statement_, column));
        return bytes ? std::string(bytes, size) : std::string();
    }
    std::string blob(int column) {
        const auto* bytes = static_cast<const char*>(sqlite3_column_blob(statement_, column));
        const auto size = static_cast<std::size_t>(sqlite3_column_bytes(statement_, column));
        return bytes ? std::string(bytes, size) : std::string();
    }
    int integer(int column) { return sqlite3_column_int(statement_, column); }

private:
    Statement& note(int status) {
        status_ = status_ == SQLITE_OK ? status : status_;
        return *this;
    }

    sqlite3_stmt* statement_ = nullptr;
    int status_;
};

[[noreturn]] void fail(const std::string& what, int error) {
    throw std::system_error(error, std::generic_category(), what);
}

void require(sqlite3* database, bool succeeded) {
    if (!succeeded) {
        throw std::runtime_error(std::string("user database: ") + sqlite3_errmsg(database));
    }
}

void execute(sqlite3* database, const char* sql) {
    require(database, sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
}

int query_integer(sqlite3* database, const char* sql) {
    Statement select(database, sql);
    require(database, select.step() == SQLITE_ROW);
    return select.integer(0);
}

constexpr auto patience = std::chrono::seconds(5);

// SQLite creates files with the process umask. Make an empty one, which SQLite accepts as a
// new database, and move it into place complete. Never open and close the real file here:
// closing any descriptor drops the locks that SQLite holds on it elsewhere in this process.
void create_private(const std::filesystem::path& file) {
    struct stat existing;
    if (lstat(file.c_str(), &existing) == 0) {
        return;
    }
    auto temporary = file.string() + ".XXXXXX";
    const int created = mkostemp(temporary.data(), O_CLOEXEC); // Mode 0600.
    if (created < 0) {
        fail("cannot create " + file.string(), errno);
    }
    ::close(created);
    if (renameat2(AT_FDCWD, temporary.c_str(), AT_FDCWD, file.c_str(), RENAME_NOREPLACE) != 0) {
        const int error = errno;
        unlink(temporary.c_str());
        if (error != EEXIST) { // Another process may have been faster.
            fail("cannot create " + file.string(), error);
        }
    }
    const auto parent = file.has_parent_path() ? file.parent_path() : ".";
    const FileDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory || fsync(directory.get()) != 0) {
        const int error = errno;
        fail("cannot synchronize " + parent.string(), error);
    }
}

constexpr int format = 1;

[[noreturn]] void refuse_to_create(const std::filesystem::path& file) {
    throw std::runtime_error("user database: " + file.string() +
                             " is missing or empty, but was in use before. Restore it as "
                             "docs/USAGE.md describes. A new one would let new users inherit the "
                             "files of old ones");
}

void prepare_tables(sqlite3* database, const std::filesystem::path& file, IfMissing if_missing) {
    if (query_integer(database, "PRAGMA user_version") == 0) {
        if (if_missing == IfMissing::must_exist) {
            refuse_to_create(file);
        }
        execute(database, "BEGIN IMMEDIATE");
        // Another process may have finished this while we waited for the lock.
        if (query_integer(database, "PRAGMA user_version") == 0) {
            if (query_integer(database, "SELECT count(*) FROM sqlite_master") != 0) {
                throw std::runtime_error("user database: the file belongs to something else");
            }
            execute(database, "CREATE TABLE users (name TEXT PRIMARY KEY NOT NULL, "
                              "token_hash BLOB NOT NULL UNIQUE, "
                              "revoked INTEGER NOT NULL DEFAULT 0) STRICT;"
                              "PRAGMA user_version = 1");
        }
        execute(database, "COMMIT");
    }
    if (query_integer(database, "PRAGMA user_version") != format) {
        throw std::runtime_error("user database: unknown format");
    }
    (void)query_integer(database, "SELECT count(revoked) FROM users WHERE token_hash = x''");
}

// With a write-ahead log, a change never makes a lookup wait or fail.
void use_write_ahead_log(sqlite3* database) {
    const auto deadline = std::chrono::steady_clock::now() + patience;
    // Switching modes reports a busy database at once instead of using the busy timeout.
    while (sqlite3_exec(database, "PRAGMA journal_mode = WAL", nullptr, nullptr, nullptr) ==
               SQLITE_BUSY &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Statement mode(database, "PRAGMA journal_mode");
    require(database, mode.step() == SQLITE_ROW);
    if (mode.text(0) != "wal") {
        throw std::runtime_error("user database: cannot use a write-ahead log");
    }
}

bool valid_name(std::string_view name) {
    return !name.empty() && name.size() <= 64 && std::ranges::all_of(name, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == '-';
    });
}

Digest hash_of(std::string_view token) {
    Sha256 hash;
    hash.update(std::as_bytes(std::span(token)));
    return hash.finish();
}

std::string make_token() {
    std::array<std::byte, 32> random;
    if (getrandom(random.data(), random.size(), 0) != static_cast<ssize_t>(random.size())) {
        fail("random token", errno);
    }
    return to_hex(random);
}

} // namespace

void AuthStore::Close::operator()(sqlite3* database) const {
    sqlite3_close(database);
}

AuthStore::AuthStore(const std::filesystem::path& file, Log log, IfMissing if_missing)
    : log_(std::move(log)) {
    if (if_missing == IfMissing::create) {
        create_private(file);
    } else if (!std::filesystem::exists(file) || std::filesystem::file_size(file) == 0) {
        refuse_to_create(file); // Opening an empty file would delete the log of the lost one.
    }
    sqlite3* database = nullptr;
    // The mutex already keeps threads apart.
    const int status = sqlite3_open_v2(file.c_str(), &database,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr);
    database_.reset(database);
    if (status != SQLITE_OK) {
        throw std::runtime_error("cannot open user database " + file.string());
    }
    require(database, sqlite3_busy_timeout(database, std::chrono::milliseconds(patience).count()) ==
                          SQLITE_OK);
    // Sync the log at every commit. In this mode some builds of SQLite do not by default.
    execute(database, "PRAGMA synchronous = FULL");
    prepare_tables(database, file, if_missing);
    use_write_ahead_log(database);

    // Only now is this known to be our file.
    struct stat info;
    if (stat(file.c_str(), &info) != 0 ||
        ((info.st_mode & 07777) != 0600 && chmod(file.c_str(), 0600) != 0)) {
        fail("cannot protect " + file.string(), errno);
    }
}

std::variant<std::string, AuthError> AuthStore::add_user(std::string_view name) {
    if (!valid_name(name)) {
        return AuthError::invalid_name;
    }
    auto token = make_token();
    const auto hash = hash_of(token);
    const std::lock_guard lock(mutex_);
    Statement insert(database_.get(), "INSERT INTO users (name, token_hash) VALUES (?1, ?2)");
    // The statement commits by itself, so SQLITE_DONE means that the change is on disk.
    const int status = insert.bind(1, name).bind(2, hash).step();
    if (status == SQLITE_DONE) {
        return token;
    }
    if (status == SQLITE_CONSTRAINT) {
        Statement select(database_.get(), "SELECT revoked FROM users WHERE name = ?1");
        if (select.bind(1, name).step() == SQLITE_ROW) {
            return select.integer(0) != 0 ? AuthError::revoked : AuthError::already_exists;
        }
    }
    return AuthError::failed;
}

std::variant<std::string, AuthError> AuthStore::replace_token(std::string_view name) {
    if (!valid_name(name)) {
        return AuthError::invalid_name;
    }
    auto token = make_token();
    const auto hash = hash_of(token);
    const std::lock_guard lock(mutex_);
    // One statement, so that it cannot undo a revocation made by another process meanwhile.
    Statement update(database_.get(),
                     "UPDATE users SET token_hash = ?2 WHERE name = ?1 AND revoked = 0");
    if (update.bind(1, name).bind(2, hash).step() != SQLITE_DONE) {
        return AuthError::failed;
    }
    if (sqlite3_changes(database_.get()) == 1) {
        return token;
    }
    Statement select(database_.get(), "SELECT 1 FROM users WHERE name = ?1");
    switch (select.bind(1, name).step()) {
    case SQLITE_ROW:
        return AuthError::revoked;
    case SQLITE_DONE:
        return AuthError::not_found;
    default:
        return AuthError::failed;
    }
}

std::optional<AuthError> AuthStore::revoke_user(std::string_view name) {
    if (!valid_name(name)) {
        return AuthError::invalid_name;
    }
    const std::lock_guard lock(mutex_);
    Statement update(database_.get(), "UPDATE users SET revoked = 1 WHERE name = ?1");
    if (update.bind(1, name).step() != SQLITE_DONE) {
        return AuthError::failed;
    }
    if (sqlite3_changes(database_.get()) == 0) {
        return AuthError::not_found;
    }
    return std::nullopt;
}

std::variant<std::vector<User>, AuthError> AuthStore::list_users() {
    const std::lock_guard lock(mutex_);
    Statement select(database_.get(), "SELECT name, revoked FROM users ORDER BY name");
    std::vector<User> users;
    int status;
    while ((status = select.step()) == SQLITE_ROW) {
        users.push_back({select.text(0), select.integer(1) != 0});
    }
    if (status != SQLITE_DONE) {
        return AuthError::failed;
    }
    return users;
}

std::variant<Identity, LoginError> AuthStore::authenticate(std::string_view token) {
    const auto hash = hash_of(token);
    const std::lock_guard lock(mutex_);
    Statement select(database_.get(),
                     "SELECT name, token_hash FROM users WHERE token_hash = ?1 AND revoked = 0");
    if (const auto found = find(lock, select.bind(1, hash).step()); found != Access::allowed) {
        return found == Access::revoked ? LoginError::refused : LoginError::unknown;
    }
    return Identity{select.text(0), select.blob(1)};
}

Access AuthStore::access(const Identity& identity) {
    const std::lock_guard lock(mutex_);
    Statement select(database_.get(),
                     "SELECT 1 FROM users WHERE name = ?1 AND token_hash = ?2 AND revoked = 0");
    return find(lock, select.bind(1, identity.user).bind_blob(2, identity.credential).step());
}

// What the first step of a lookup says. Rows and their absence are answers, everything else is
// a failure. The lock keeps the error message that of this lookup.
Access AuthStore::find(const std::lock_guard<std::mutex>& /*lock*/, int status) {
    if (status == SQLITE_ROW) {
        return Access::allowed;
    }
    if (status == SQLITE_DONE) {
        return Access::revoked;
    }
    report(log_, "read the user database", sqlite3_errmsg(database_.get()));
    return Access::unknown;
}

} // namespace tcli
