#include "preview_cache.hpp"
#include <array>
#include <cassert>
#include <cstdio>

struct Page { unsigned source,tag; unsigned groups[1225]; };
using Cache=mc::PreviewPages<Page,15,144>;
using View=mc::World::SectionView;
int main() {
    Cache base;
    assert(!base.bytes() && base.capacity()==144);
    for (unsigned n:{1u,4u,16u}) {
        Cache cache(n);
        assert(cache.bytes()>0 && cache.bytes()<=size_t(n)*1024*1024);
        assert(cache.capacity()>144);
        std::array<uint16_t,4096> states{};
        View v{states.data(),1,0,0};
        auto& first=cache.lookup(0,0,0,0,v);
        assert(!first.source);
        first={1,123,{}};
        v.generation=2;
        auto& same=cache.lookup(0,0,0,0,v);
        assert(same.source==2 && same.tag==123);
        ++v.generation;
        states.back()=42;
        assert(!cache.lookup(0,0,0,0,v).source);
        for (unsigned palette:{2,16,17,256}) {
            const unsigned words=palette+(palette>16 ? 2048 : 1024);
            v.palette_size=uint16_t(palette);
            ++v.generation;
            auto& p=cache.lookup(0,0,0,0,v);
            assert(!p.source);
            p.source=v.generation++;
            assert(cache.lookup(0,0,0,0,v).source==v.generation);
            states[words-1]^=1;
            ++v.generation;
            assert(!cache.lookup(0,0,0,0,v).source);
        }
        // Same directory index across negative and positive coordinates.
        auto& uniform=cache.lookup(0,-240,0,0,{nullptr,100,1});
        uniform.source=100;
        assert(cache.lookup(0,-240,0,0,{nullptr,101,1}).source==101);
        assert(cache.lookup(0,240,0,0,{nullptr,102,1}).source!=102);
        for (unsigned i=0;i<cache.capacity()*3;++i) {
            auto& page=cache.lookup(i%3375,int(i)*16,0,0,{nullptr,103+i,1});
            assert(page.source!=103+i);
            page.source=103+i;
        }
        std::printf("%u MiB cap: %zu bytes, %u pages\n",n,cache.bytes(),cache.capacity());
    }
}
