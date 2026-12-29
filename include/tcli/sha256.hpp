#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <span>

struct evp_md_ctx_st;

namespace tcli {

using Digest = std::array<std::byte, 32>;

// Incremental SHA-256. Throws std::runtime_error if OpenSSL fails.
class Sha256 {
public:
    Sha256();

    void update(std::span<const std::byte> bytes);
    [[nodiscard]] Digest finish(); // Call once, after the last update.

private:
    struct Free {
        void operator()(evp_md_ctx_st* context) const;
    };
    std::unique_ptr<evp_md_ctx_st, Free> context_;
};

} // namespace tcli
