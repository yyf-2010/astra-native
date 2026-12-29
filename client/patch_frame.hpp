#pragma once
#include "native_memory.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>

namespace astra {
// Z flags apply to one frame. The opcode's high (hitbox) bit is separate.
struct FrameOptions {
    static constexpr uint8_t water=1, swim=2, menu=4, patches=8, continuation=16, local=32, hotbar=64;
    static constexpr bool packed(char op) { return op=='P' || op=='h' || op=='f'; }
    static constexpr bool frame(char op) { return packed(op) || op=='U' || op=='H' || op=='F'; }
    static constexpr bool valid(char op,uint8_t flags) {
        if ((flags&hotbar) && (!(flags&local) || (flags&menu))) return false;
        const int mode=flags&~(water|swim|local|hotbar);
        if (!mode || mode==menu) return frame(op);
        if ((flags&local) && mode==(menu|continuation)) return frame(op);
        return packed(op) && (mode==patches || mode==(patches|continuation));
    }
};

// Store a copy of the last full RGB565 frame and space for a patch smaller
// than the spatial palette + bitmap. A patch never changes the reference.
class PatchFrame {
    static constexpr size_t max_pixels=960*720;
    static_assert(max_pixels/16<=65536 && 2*max_pixels+510+max_pixels/8<=1536*1024);
    mc::Buffer storage_;
    size_t count_=0, limit_words_=0;

public:
    void release() {
        storage_.reset();
        count_=limit_words_=0;
    }
    void seed(const uint16_t* pixels,size_t count,size_t packed) {
        const size_t start=510+count/8;
        if (!pixels || !count || count>max_pixels || count%16 || packed<start || packed>count*2) {
            release();
            return;
        }
        const size_t bytes=count*2+start-2;
        if (storage_.size!=bytes && !storage_.alloc_preview(bytes)) {
            release();
            return;
        }
        std::memcpy(storage_.data,pixels,count*2);
        count_=count;
        // A highly predictable key compresses well. Budget fewer patch bytes
        // for it, even when the wire format would allow a larger patch.
        limit_words_=std::min(start-2,(packed-start)/2+count/40)/2;
    }

    // Returns zero to request a full key. A two-byte zero restores this key.
    size_t sparse(const uint16_t* pixels,size_t count,const char*& data) {
        static_assert(std::endian::native==std::endian::little);
        if (!pixels || count!=count_ || !storage_.data) return 0;
        const auto* key=reinterpret_cast<const uint16_t*>(storage_.data);
        auto* out=reinterpret_cast<uint16_t*>(storage_.data+count*2);

        // Probe across the image before scanning an unchanged sky on a turn.
        const size_t step=(count/31)|1;
        unsigned hits=0;
        for (size_t i=step/2;i<count;i+=step)
            if (pixels[i]!=key[i] && ++hits==8) return 0;

        size_t n=0;
        for (size_t i=0;i<count;i+=16) {
            if (!std::memcmp(pixels+i,key+i,32)) continue;
            if (n+2>limit_words_) return 0;
            out[n++]=uint16_t(i/16);
            const size_t at=n++;
            unsigned mask=0;
            for (unsigned j=0;j<16;++j) {
                if (pixels[i+j]==key[i+j]) continue;
                if (n==limit_words_) return 0;
                mask|=1u<<j;
                out[n++]=pixels[i+j];
            }
            out[at]=uint16_t(mask);
        }
        if (!n) out[n++]=0;
        data=reinterpret_cast<const char*>(out);
        return n*2;
    }
};
} // namespace astra
