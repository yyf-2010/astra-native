#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace mc {
enum class Result { more, ready, invalid };
struct VarInt {
    uint32_t bits=0; unsigned count=0; bool done=false, bad=false;
    Result push(uint8_t b) {
        if (bad || done) return Result::invalid;
        if (count==4 && (b & 0xf0)) { bad=true; return Result::invalid; }
        bits |= uint32_t(b & 127) << (7*count++);
        if (!(b & 128)) { done=true; return Result::ready; }
        return Result::more;
    }
    int32_t value() const { int32_t v; std::memcpy(&v,&bits,4); return v; }
};
inline size_t encode(int32_t value, uint8_t out[5]) {
    uint32_t v=static_cast<uint32_t>(value); size_t n=0;
    do { auto b=uint8_t(v&127); v >>= 7; out[n++]=uint8_t(b|(v?128:0)); } while(v);
    return n;
}
// Callback span expires on return. No allocation; input may contain any number of frames.
// Length prefix is at most 3 bytes; zero-length packets are invalid.
// An error is sticky. End-of-stream requires finish() to detect truncation.
template<size_t Capacity> class Framer {
    static_assert(Capacity>0 && Capacity<=2097151,"invalid capacity");
    std::array<uint8_t,Capacity> body_{};
    uint32_t length_=0; size_t used_=0; unsigned prefix_=0; bool failed_=false, reading_=false;
public:
    size_t peak=0; uint64_t packets=0, bytes=0;
    template<class Sink> bool feed(const uint8_t* p,size_t n,Sink sink) {
        if(failed_) return false;
        for(size_t i=0;i<n;++i) {
            ++bytes;
            if(!reading_) {
                const auto b=p[i]; length_ |= uint32_t(b&127)<<(7*prefix_++);
                if(prefix_>3 || (prefix_==3 && (b&128))) return fail();
                if(b&128) continue;
                if(length_==0 || length_>Capacity) return fail();
                reading_=true;
            } else {
                body_[used_++]=p[i]; if(used_>peak) peak=used_;
                if(used_==length_) {
                    ++packets;
                    if(!sink(body_.data(),used_)) return fail();
                    length_=0; used_=0; prefix_=0; reading_=false;
                }
            }
        }
        return true;
    }
    bool finish() const { return !failed_ && prefix_==0 && used_==0; }
private:
    bool fail() { failed_=true; return false; }
};
}
