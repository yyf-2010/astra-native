#pragma once
#include "tcp_transport.hpp"

namespace mc {
struct Discovery {
    TcpEndpoint endpoint{}; // Numeric address and selected port, ready for TcpClientTransport.
    std::string target;     // Lowercase SRV target or input host, no trailing dot.
    bool via_srv=false;
};

// Host only, no port. ASCII DNS names (including IDNA A-labels) or numeric IPs.
// Bounded to 10 s of network I/O. Failure clears out. Optional errors are
// static strings, null on success. Resolve only after DHCP has configured DNS.
bool discover(const char* host, Discovery& out);
bool discover(const char* host, Discovery& out, const char** error);

// Protocol 774 Status only, 8 s total I/O deadline. Pass the original virtual
// host even after SRV. The wire string is limited to 32767 UTF-16 code units.
// Capacity includes a trailing NUL. Place large buffers on the heap or in PSRAM.
// On success json_size excludes the NUL. On failure json_size=0 and any writable
// buffer starts with NUL. This checks the wire string, not JSON syntax.
inline constexpr size_t status_json_capacity=3*32767+1;
bool query_status(const char* virtual_host, const Discovery& resolved, char* json,
                  size_t capacity, size_t& json_size, const char** error=nullptr);

namespace discovery_detail {
// In-memory test seam. The same socket operations handle connected UDP and TCP.
// Production uses a fresh nonblocking datagram socket for each DNS attempt.
struct DnsPlatform {
    virtual ~DnsPlatform()=default;
    virtual size_t nameservers(TcpEndpoint* out, size_t capacity)=0;
    virtual SystemResult open_udp(bool ipv6)=0;
    virtual uint32_t random32()=0;
};
bool discover_with(const char* host, Discovery& out, const char** error,
                   DnsPlatform& platform, TcpSystem& sockets, const IoClock& clock);
bool status_with(const char* virtual_host, const Discovery& resolved, char* json,
                 size_t capacity, size_t& json_size, const char** error,
                 TcpSystem& sockets, const IoClock& clock);
}
}
