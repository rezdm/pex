#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>

#include <charconv>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>
#include <string_view>

// Pure decoding of the address columns of /proc/<pid>/net/{tcp,tcp6,udp,udp6}.
// Header-only and free of pex dependencies so the platform-neutral test binary
// can check it against fixtures captured from a real kernel.

namespace pex::procfs {

// Kernel "ADDR:PORT" column -> "a.b.c.d:port" or "[v6]:port".
//
// The kernel prints each 32-bit word of the address with %08X straight from
// memory (IPv4: the __be32 address; IPv6: s6_addr32[0..3]), i.e. in HOST byte
// order. A parsed word therefore has to be stored back in host order to
// recover the address bytes. Byte-swapping it (htonl) garbled every IPv6
// address on little-endian hosts: ::1 came out as ::1.0.0.0. The port is a
// plain hex number.
inline std::string format_net_address(const std::string_view hex_addr, const bool is_ipv6) {
    const size_t colon_pos = hex_addr.find(':');
    if (colon_pos == std::string_view::npos) return std::string(hex_addr);

    const std::string_view ip_hex = hex_addr.substr(0, colon_pos);
    const std::string_view port_hex = hex_addr.substr(colon_pos + 1);

    unsigned int port = 0;
    std::from_chars(port_hex.data(), port_hex.data() + port_hex.size(), port, 16);

    if (is_ipv6) {
        in6_addr addr{};
        bool ok = ip_hex.size() == 32;
        for (size_t i = 0; ok && i < 4; i++) {
            const char* const first = ip_hex.data() + i * 8;
            uint32_t word = 0;
            const auto [ptr, ec] = std::from_chars(first, first + 8, word, 16);
            ok = ec == std::errc{} && ptr == first + 8;
            std::memcpy(&addr.s6_addr[i * 4], &word, sizeof(word));  // host order
        }
        char buf[INET6_ADDRSTRLEN];
        if (ok && inet_ntop(AF_INET6, &addr, buf, sizeof(buf))) {
            return std::format("[{}]:{}", buf, port);
        }
        return std::format("[::]:{}", port);
    }

    uint32_t word = 0;
    std::from_chars(ip_hex.data(), ip_hex.data() + ip_hex.size(), word, 16);
    unsigned char bytes[4];
    std::memcpy(bytes, &word, sizeof(bytes));  // host order, as for IPv6
    return std::format("{}.{}.{}.{}:{}", bytes[0], bytes[1], bytes[2], bytes[3], port);
}

} // namespace pex::procfs
