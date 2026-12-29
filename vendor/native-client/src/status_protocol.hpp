#pragma once
#include "wire.hpp"
#include <vector>

namespace mc {
// Complete framed Handshake + Status Request, localhost, protocol 774, Status intent.
// Transport-independent; caller chooses the local TCP port. No authentication occurs.
inline std::vector<uint8_t> status_request(uint16_t port) {
    std::vector<uint8_t> wire;
    wire.reserve(19);
    auto append = [&](int32_t value) {
        uint8_t bytes[5]; const auto size=encode(value,bytes);
        wire.insert(wire.end(),bytes,bytes+size);
    };
    append(16); // Handshake body length for the fixed 9-byte host name.
    append(0); append(774); append(9);
    constexpr uint8_t host[]={'l','o','c','a','l','h','o','s','t'};
    wire.insert(wire.end(),host,host+sizeof(host));
    wire.push_back(uint8_t(port>>8)); wire.push_back(uint8_t(port));
    append(1); // Next state: Status.
    append(1); append(0); // Framed Status Request.
    return wire;
}

// Validates packet ID and exact byte length, not JSON syntax or UTF-8.
// On failure json_size is zero; no response bytes are retained or displayed.
inline bool validate_status_body(const uint8_t* data,size_t size,size_t& json_size) {
    json_size=0;
    if(size==0) return false;
    size_t offset=0;
    auto read=[&](int32_t& value) {
        VarInt decoder;
        while(offset<size) {
            auto result=decoder.push(data[offset++]);
            if(result==Result::invalid) return false;
            if(result==Result::ready) { value=decoder.value(); return true; }
        }
        return false;
    };
    int32_t id=0, length=0;
    if(!read(id) || id!=0 || !read(length) || length<0 ||
       static_cast<size_t>(length)!=size-offset) return false;
    json_size=static_cast<size_t>(length);
    return true;
}

// Exactly one framed response, fixed 4096-byte body cap; no sockets or heap storage.
// Extra bytes/packets and errors are sticky failures. finish() detects EOF truncation.
class StatusResponse {
    Framer<4096> framer_;
    bool received_=false, failed_=false;
    size_t json_size_=0;
public:
    bool feed(const uint8_t* data,size_t size) {
        if(failed_) return false;
        if(received_ && size) { failed_=true; return false; }
        bool ok=framer_.feed(data,size,[&](const uint8_t* body,size_t length) {
            if(received_ || !validate_status_body(body,length,json_size_)) return false;
            received_=true;
            return true;
        });
        if(!ok || (received_ && !framer_.finish())) failed_=true;
        return !failed_;
    }
    bool complete() const { return !failed_ && received_ && framer_.finish(); }
    bool finish() const { return complete(); }
    size_t json_size() const { return complete()?json_size_:0; }
    size_t peak() const { return framer_.peak; }
    uint64_t bytes() const { return framer_.bytes; }
};
}
