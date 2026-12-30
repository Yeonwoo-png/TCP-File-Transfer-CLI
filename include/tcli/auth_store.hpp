#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <tcli/identities.hpp>
#include <tcli/log.hpp>

struct sqlite3;

namespace tcli {

enum class AuthError {
    invalid_name,   // Not 1 to 64 characters of [A-Za-z0-9._-].
    already_exists, // This user has a token.
    revoked,        // A new user with this name would inherit the old files.
    not_found,
    failed // The database failed. list_users tells whether the change was made.
};

struct User {
    std::string name;
    bool revoked;
    bool operator==(const User&) const = default;
};

// must_exist is for a caller who knows that there were users. A new database would forget who
// was revoked, and a new user would inherit the files of an old one with the same name.
enum class IfMissing { create, must_exist };

// Users and the hashes of their tokens, in one SQLite file. Safe to use from several threads
// and while other processes change the same file. A change is on disk before it returns.
class AuthStore final : public Identities {
public:
    // A new file is readable only by its owner. One without tables counts as missing. Throws
    // std::runtime_error if the file cannot be used.
    // The log is told when a database error leaves access unknown.
    explicit AuthStore(const std::filesystem::path& file, Log log = {},
                       IfMissing if_missing = IfMissing::create);

    // Returns the user's token. This is the only time it can be seen.
    [[nodiscard]] std::variant<std::string, AuthError> add_user(std::string_view name);

    // Returns a new token and keeps the user's files. The old one, and every session that
    // logged in with it, is denied from now on. A revoked user stays revoked.
    [[nodiscard]] std::variant<std::string, AuthError> replace_token(std::string_view name);

    // Empty on success, and also if the user was already revoked.
    [[nodiscard]] std::optional<AuthError> revoke_user(std::string_view name);

    // In byte order of their names.
    [[nodiscard]] std::variant<std::vector<User>, AuthError> list_users();

    // Unknown after a database error.
    [[nodiscard]] std::variant<Identity, LoginError> authenticate(std::string_view token) override;
    [[nodiscard]] Access access(const Identity& identity) override;

private:
    struct Close {
        void operator()(sqlite3* database) const;
    };
    Access find(const std::lock_guard<std::mutex>& lock, int status);

    Log log_;
    std::mutex mutex_; // Guards the connection.
    std::unique_ptr<sqlite3, Close> database_;
};

} // namespace tcli
