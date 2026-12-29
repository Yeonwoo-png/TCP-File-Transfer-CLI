#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace tcli {

class Identities { // Called from workers.
public:
    virtual ~Identities() = default;

    // Returns the user.
    virtual std::optional<std::string> authenticate(std::string_view token) = 0;
    // Checked at every request.
    virtual bool allowed(std::string_view user) = 0;
};

} // namespace tcli
