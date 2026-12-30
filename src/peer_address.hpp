#pragma once

#include <cstddef>
#include <string>

#include <netinet/in.h>
#include <sys/socket.h>

namespace tcli {

// The part of an address that one peer cannot vary at will, as an opaque key. That is the
// whole IPv4 address, but only the first 64 bits in IPv6, where one host usually has all of
// the rest to itself.
inline std::string peer_key(const sockaddr_storage& address) {
    const auto bytes = [](const auto& field, std::size_t offset, std::size_t size) {
        return std::string(reinterpret_cast<const char*>(&field) + offset, size);
    };
    if (address.ss_family == AF_INET) {
        return bytes(reinterpret_cast<const sockaddr_in&>(address).sin_addr, 0, 4);
    }
    if (address.ss_family != AF_INET6) {
        return {};
    }
    const auto& ip = reinterpret_cast<const sockaddr_in6&>(address).sin6_addr;
    // An IPv6 listener reports IPv4 peers in this form.
    return IN6_IS_ADDR_V4MAPPED(&ip) ? bytes(ip, 12, 4) : bytes(ip, 0, 8);
}

} // namespace tcli
