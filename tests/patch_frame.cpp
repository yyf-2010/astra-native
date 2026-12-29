#include "patch_frame.hpp"
#include "spatial_frame.hpp"
#include <cassert>
#include <vector>

namespace {
using Image=std::vector<uint16_t>;
using astra::PatchFrame;

// Decode against the last full frame, independently of any earlier patch.
size_t roundtrip(PatchFrame& patch,const Image& key,const Image& next) {
    const char* data=nullptr;
    const size_t n=patch.sparse(next.data(),next.size(),data);
    assert(data && n && n%2==0 && n<510+key.size()/8);
    size_t pos=0;
    auto word=[&]() {
        assert(pos+2<=n);
        const auto* p=reinterpret_cast<const uint8_t*>(data+pos);
        pos+=2;
        return unsigned(p[0])+256u*p[1];
    };
    Image decoded=key;
    if (next==key) {
        assert(n==2 && word()==0);
    } else {
        assert(n>=6);
        size_t first=0;
        while (pos<n) {
            const size_t offset=word()*16;
            const unsigned mask=word();
            assert(offset>=first && offset+16<=key.size() && mask);
            first=offset+16;
            for (unsigned j=0;j<16;++j) {
                if (!(mask&(1u<<j))) continue;
                decoded[offset+j]=uint16_t(word());
                assert(decoded[offset+j]!=key[offset+j]);
            }
        }
    }
    assert(pos==n && decoded==next);
    return n;
}

void test_frames(size_t scale) {
    const size_t w=240*scale,h=180*scale,count=w*h;
    Image key(count,0);
    PatchFrame patch;
    astra::SpatialFrame spatial;
    const char* data=nullptr;
    assert(!patch.sparse(key.data(),count,data));
    const size_t packed=spatial.encode(key.data(),w,h,data);
    assert(packed==510+count/8);
    patch.seed(key.data(),count,packed);
    assert(roundtrip(patch,key,key)==2);

    Image pixels=key;
    pixels.front()=0x1234;
    assert(roundtrip(patch,key,pixels)==6);
    pixels[1]=0x00ff;
    pixels[15]=0xff00;
    pixels[16]=0x8080;
    pixels.back()=0xffff;
    assert(roundtrip(patch,key,pixels)==22);
    pixels=key;
    pixels.back()=0xabcd;
    assert(roundtrip(patch,key,pixels)==6);
    assert(roundtrip(patch,key,key)==2);

    for (size_t i=0;i<count;++i) pixels[i]=uint16_t(i+1);
    assert(!patch.sparse(pixels.data(),count,data));
    const size_t raw=spatial.encode(pixels.data(),w,h,data);
    assert(raw==count*2);
    patch.seed(pixels.data(),count,raw);
    key=pixels;
    // Reuse the renderer's buffer. Mix isolated bits with entire blocks.
    for (size_t i=0;i<count;i+=16*53)
        for (unsigned j=0;j<16;++j)
            if (i==0 || ((i/16+j)%3)==1) pixels[i+j]^=uint16_t(0xff00+j);
    roundtrip(patch,key,pixels);
    assert(roundtrip(patch,key,key)==2);
    assert(!patch.sparse(key.data(),count/4,data));
    patch.release();
    patch.release();
    assert(!patch.sparse(key.data(),count,data));
}

void test_limits() {
    constexpr size_t count=240*180,start=510+count/8;
    Image key(count),pixels(count);
    PatchFrame patch;
    const char* data=nullptr;
    patch.seed(key.data(),count,start);
    std::fill_n(pixels.begin(),31*16,1);
    assert(!patch.sparse(pixels.data(),count,data)); // too large for a predictable key
    patch.seed(key.data(),count,count*2);
    assert(roundtrip(patch,key,pixels)==31*36);

    // Exactly two bytes below the palette + bitmap boundary, then at it.
    std::fill_n(pixels.begin(),164*16-1,1);
    pixels[164*16]=1;
    assert(roundtrip(patch,key,pixels)==start-2);
    pixels[164*16+1]=1;
    assert(!patch.sparse(pixels.data(),count,data));
    assert(roundtrip(patch,key,key)==2);
    assert(!patch.sparse(nullptr,count,data));

    auto invalid=[&](const uint16_t* p,size_t length,size_t packed) {
        patch.seed(key.data(),count,start);
        patch.seed(p,length,packed);
        assert(!patch.sparse(key.data(),count,data));
    };
    invalid(nullptr,count,start);
    invalid(key.data(),0,0);
    invalid(key.data(),count-1,start);
    invalid(key.data(),count,start-1);
    invalid(key.data(),count,count*2+1);
    invalid(key.data(),count,SIZE_MAX);
    invalid(key.data(),960*720+16,2*(960*720+16));
    invalid(key.data(),16*65537,2*16*65537);
    invalid(key.data(),SIZE_MAX-15,SIZE_MAX);
}

void test_options() {
    for (unsigned flags=0;flags<256;++flags) {
        const bool bar=flags>=96 && flags<128 && !(flags&4);
        const auto mode=flags&~(bar ? 96u : 32u);
        const bool opt=(mode>=8 && mode<=11) || (mode>=24 && mode<=27);
        const bool menu_repeat=flags>=52 && flags<=55;
        for (char op:{'P','h','f'})
            assert(astra::FrameOptions::valid(op,flags)==(mode<8 || opt || menu_repeat));
        for (char op:{'U','H','F'})
            assert(astra::FrameOptions::valid(op,flags)==(mode<8 || menu_repeat));
        for (char op:{'Z','X','B','V','S','p','u','\0'})
            assert(!astra::FrameOptions::valid(op,flags));
    }
}
} // namespace

int main() {
    test_options();
    test_limits();
    for (size_t scale:{1,2,4}) test_frames(scale);
}
