#pragma once
#include "tcp_transport.hpp"
#include <charconv>
#include <string_view>

namespace mc {
// Operator-provided pins are independent of server-provided URLs and transfers.
// Only ASCII DNS labels are accepted. Transfers require a literal IPv4 address.
inline bool valid_pack_host(std::string_view host) {
    if (host.empty() || host.size()>253 || host.back()=='.') return false;
    while (!host.empty()) {
        const auto stop=host.find('.');
        const auto label=host.substr(0,stop);
        if (label.empty() || label.size()>63 || label.front()=='-' || label.back()=='-' ||
            label.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-")!=label.npos)
            return false;
        if (stop==host.npos) break;
        host.remove_prefix(stop+1);
    }
    return true;
}

enum class Pin { transfer, http_pack };
inline bool parse_pin(std::string_view value, Pin kind, TcpEndpoint& out) {
    const auto colon=value.find(':');
    if (colon==value.npos || !valid_pack_host(value.substr(0,colon))) return false;
    const auto digits=value.substr(colon+1);
    if (digits.empty() || digits.size()>5 || digits[0]=='0') return false;
    uint16_t port=0;
    const auto end=digits.data()+digits.size();
    const auto parsed=std::from_chars(digits.data(),end,port);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || !port) return false;
    const TcpEndpoint pin{std::string(value.substr(0,colon)),port};
    if (kind==Pin::transfer && !valid_numeric_endpoint(pin)) return false;
    out=pin;
    return true;
}

inline bool matches_transfer(const TcpEndpoint& pin,std::string_view target) {
    return pin.port && !pin.address.empty() && target==pin.address+":"+std::to_string(pin.port);
}
} // namespace mc
