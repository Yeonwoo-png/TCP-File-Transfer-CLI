#pragma once

#include <compare>
#include <optional>
#include <string>
#include <string_view>

namespace tcli {

// Who a session belongs to, and which of the user's tokens it logged in with.
struct Identity {
    std::string user;
    std::string credential; // Tells tokens apart without being one. Never log it.
    auto operator<=>(const Identity&) const = default;
};

class Identities { // Called from workers.
public:
    virtual ~Identities() = default;

    virtual std::optional<Identity> authenticate(std::string_view token) = 0;
    // Checked at every request. False once the user is revoked or the token is replaced.
    virtual bool allowed(const Identity& identity) = 0;
};

} // namespace tcli
