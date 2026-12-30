#pragma once

#include <compare>
#include <string>
#include <string_view>
#include <variant>

namespace tcli {

// Who a session belongs to, and which of the user's tokens it logged in with.
struct Identity {
    std::string user;
    std::string credential; // Tells tokens apart without being one. Never log it.
    auto operator<=>(const Identity&) const = default;
};

// Revoked is definite: the user was revoked or the token replaced. Unknown means that nobody
// could tell, because the users could not be read.
enum class Access { allowed, revoked, unknown };
enum class LoginError { refused, unknown };

class Identities { // The server calls it from one thread, which is not its event loop.
public:
    virtual ~Identities() = default;

    virtual std::variant<Identity, LoginError> authenticate(std::string_view token) = 0;
    // Checked at every request, and regularly for every session.
    virtual Access access(const Identity& identity) = 0;
};

} // namespace tcli
