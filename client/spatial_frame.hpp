#pragma once
#include "native_memory.hpp"
#include <bit>
#include <cstdint>
#include <cstring>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace astra {
// Lossless RGB565 prefilter. Each frame is independently decodable, even
// after a dropped or deduplicated frame. The first 510 bytes are a palette,
// next comes one exception bit per pixel, then literals in scan order.
// A literal 255 is followed by a full RGB565 word. Use raw mode on overflow.
class SpatialFrame {
    mc::Buffer scratch_;
#if defined(__SSE2__)
    // One flag per pixel in scan order. Equality to the pixel above,
    // shifted one pixel right, selects which predictor to use.
    static unsigned exceptions(const uint16_t* row,const uint16_t* above,size_t x,
                               unsigned& carry) {
        const auto load=[](const uint16_t* p) {
            return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        };
        const auto a=load(row+x), b=load(row+x+8);
        const auto left=x ? load(row+x-1) : _mm_slli_si128(a,2);
        const auto up0=above ? load(above+x) : _mm_setzero_si128();
        const auto up1=above ? load(above+x+8) : _mm_setzero_si128();
        const auto flags=[](__m128i lo,__m128i hi) {
            return unsigned(_mm_movemask_epi8(_mm_packs_epi16(lo,hi)));
        };
        const unsigned same_left=flags(_mm_cmpeq_epi16(a,left),_mm_cmpeq_epi16(b,load(row+x+7)));
        const unsigned same_up=flags(_mm_cmpeq_epi16(a,up0),_mm_cmpeq_epi16(b,up1));
        const unsigned use_up=(same_up<<1)|carry;
        carry=same_up>>15;
        return 0xffffu ^ ((same_up&use_up) | (same_left&~use_up));
    }
#endif
public:
    void release() { scratch_.reset(); }
    size_t encode(const uint16_t* pixels,size_t w,size_t h,const char*& data) {
        static_assert(std::endian::native==std::endian::little);
        constexpr size_t palette=255*2, codes=65536;
        const size_t count=w*h, bytes=count*2, start=palette+count/8;
        data=reinterpret_cast<const char*>(pixels);
        if (!pixels || !w || w%8 || start>=bytes) return bytes;
        if (scratch_.size<bytes+codes && !scratch_.alloc_preview(bytes+codes)) return bytes;
        uint8_t *out=scratch_.data, *index=out+bytes;
        std::memset(out,0,start);
        std::memset(index,255,codes);
        unsigned used=0;
        size_t n=start;
        const auto literal=[&](uint16_t value) {
            if (n+3>=bytes) return false;
            auto& code=index[value];
            if (code==255 && used<255) {
                code=uint8_t(used++);
                std::memcpy(out+2*code,&value,2);
            }
            out[n++]=code;
            if (code==255) {
                std::memcpy(out+n,&value,2);
                n+=2;
            }
            return true;
        };
        for (size_t y=0;y<h;++y) {
            const auto* row=pixels+w*y;
            const auto* above=y ? row-w : nullptr;
            auto* mask=out+palette+w*y/8;
            size_t x=0;
#if defined(__SSE2__)
            unsigned carry=1;
            for (;x+16<=w;x+=16) {
                unsigned bits=exceptions(row,above,x,carry);
                mask[x/8]=uint8_t(bits);
                mask[x/8+1]=uint8_t(bits>>8);
                while (bits) {
                    if (!literal(row[x+std::countr_zero(bits)])) return bytes;
                    bits&=bits-1;
                }
            }
#endif
            uint16_t left=x ? row[x-1] : 0, diagonal=above && x ? above[x-1] : 0;
            for (;x<w;++x) {
                const uint16_t up=above ? above[x] : 0;
                const uint16_t guess=left==diagonal ? up : left;
                left=row[x];
                diagonal=up;
                if (guess==left) continue;
                mask[x/8]|=uint8_t(1u<<(x&7));
                if (!literal(left)) return bytes;
            }
        }
        data=reinterpret_cast<const char*>(out);
        return n;
    }
};
} // namespace astra
