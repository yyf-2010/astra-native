#pragma once
#include "native_memory.hpp"
#include "world.hpp"
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace mc {
// Set only on the local preview thread, before creating its renderer.
// No global world retention and no allocation while the viewer is closed.
inline thread_local unsigned preview_cache_mib = 0;

template<class Page, unsigned Side, unsigned Base>
class PreviewPages {
    static constexpr unsigned cells=4096, directory_size=Side*Side*Side;
    struct Saved {
        Page page;
        int x,y,z;
        unsigned words;
        uint16_t uniform,palette;
        uint16_t payload[cells];
        static unsigned length(World::SectionView s) {
            if (!s.states) return 0;
            if (!s.palette_size) return cells;
            return s.palette_size+(s.palette_size<=16 ? cells/4 : cells/2);
        }
        // A return is never inferred from coordinates or a hash. Only the
        // newly received, validated block representation can authorize reuse.
        // Biomes and illumination are read live, neighbours checked by page().
        bool bind(int a,int b,int c,World::SectionView s) {
            const unsigned n=length(s);
            if (page.source && x==a && y==b && z==c && n==words &&
                s.palette_size==palette && (n ? !std::memcmp(payload,s.states,2*n) : uniform==s.uniform)) {
                page.source=s.generation;
                return true;
            }
            x=a; y=b; z=c; words=n; uniform=s.uniform; palette=s.palette_size;
            if (n) std::memcpy(payload,s.states,2*n);
            return false;
        }
    };
    struct Directory {
        uint16_t slot[directory_size];
        alignas(Saved) unsigned cursor;
    };
    static_assert(std::is_trivially_destructible_v<Saved> && Base<256);
    uint8_t small_[directory_size]{};
    unsigned cursor_=0;
    Page base_[Base];
    Directory* index_=nullptr;
    Saved* saved_=nullptr;
    unsigned count_=0;
    size_t bytes_=0;
public:
    explicit PreviewPages(unsigned mib=preview_cache_mib) {
        for (auto& page:base_) page.source=0;
        if (!mib || mib>16) return;
        const auto budget=size_t(mib)<<20;
        static_assert((16u<<20)/sizeof(Saved)+Base<65536);
        count_=unsigned((budget-sizeof(Directory))/sizeof(Saved));
        const auto size=sizeof(Directory)+sizeof(Saved)*count_;
        auto* buffer=static_cast<unsigned char*>(preview_alloc(size));
        if (!buffer) { count_=0; return; }
        bytes_=size;
        index_=new(buffer) Directory{};
        saved_=new(buffer+sizeof(Directory)) Saved[count_];
        for (unsigned i=0;i<count_;++i) saved_[i].page.source=0;
    }
    PreviewPages(const PreviewPages&)=delete;
    PreviewPages& operator=(const PreviewPages&)=delete;
    ~PreviewPages() { preview_free(index_,bytes_); }
    size_t bytes() const { return bytes_; }
    unsigned capacity() const { return Base+count_; }
    Page& lookup(unsigned coord,int x,int y,int z,World::SectionView s) {
        if (!index_) {
            auto& slot=small_[coord];
            if (base_[slot].source!=s.generation) {
                slot=uint8_t(cursor_);
                cursor_=(cursor_+1)%Base;
            }
            return base_[slot];
        }
        auto& slot=index_->slot[coord];
        if (slot<count_) {
            auto& old=saved_[slot];
            if (old.page.source==s.generation) return old.page;
            if (old.page.source && old.x==x && old.y==y && old.z==z) {
                if (!old.bind(x,y,z,s)) old.page.source=0;
                return old.page;
            }
        } else if (base_[slot-count_].source==s.generation) return base_[slot-count_];
        slot=uint16_t(index_->cursor);
        index_->cursor=(index_->cursor+1)%capacity();
        if (slot>=count_) return base_[slot-count_];
        auto& entry=saved_[slot];
        if (!entry.bind(x,y,z,s)) entry.page.source=0;
        return entry.page;
    }
};
} // namespace mc
