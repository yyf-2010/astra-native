#include "endpoint_policy.hpp"

#include <cassert>
#include <string>

int main() {
    using namespace mc;
    TcpEndpoint pin{};
    assert(!matches_transfer(pin,":0"));
    for (auto bad : {"",":",":80","user@host:8080","host:","host:+80","host:80/path","host:0",
                     "host:080","host:65536","http://host:80","host.:80","host..example:80",
                     "host\nheader:80","-host:80","host-:80","[::1]:80","host:80:80"}) {
        assert(!parse_pin(bad,Pin::http_pack,pin));
        assert(!parse_pin(bad,Pin::transfer,pin));
    }
    assert(!parse_pin(std::string(64,'a')+".test:80",Pin::http_pack,pin));
    assert(parse_pin("packs.example.invalid:80",Pin::http_pack,pin));
    assert(pin.port==80 && pin.address=="packs.example.invalid");
    assert(!parse_pin("gateway.example.invalid:25565",Pin::transfer,pin));
    assert(!parse_pin("256.0.0.1:65535",Pin::transfer,pin));
    assert(parse_pin("192.0.2.13:25570",Pin::transfer,pin));
    assert(matches_transfer(pin,"192.0.2.13:25570"));
    assert(!matches_transfer(pin,"192.0.2.13:25571"));
    assert(!matches_transfer(pin,"192.0.2.13.example.invalid:25570"));
    assert(!matches_transfer(pin,"192.0.2.14:25570"));
}
