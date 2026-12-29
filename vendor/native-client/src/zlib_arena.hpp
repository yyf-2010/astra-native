#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <zlib.h>
namespace mc {
// zlib allocations are bounded by this aligned bump arena; no malloc fallback.
// Reset used/exhausted only after inflateEnd/deflateEnd; free is intentionally a no-op.
template<size_t Capacity> struct ZlibArena {
    alignas(std::max_align_t) std::array<uint8_t,Capacity> storage{};
    size_t used=0, peak=0; bool exhausted=false;
    static voidpf allocate(voidpf opaque,uInt count,uInt size) {
        auto& arena=*static_cast<ZlibArena*>(opaque);
        constexpr size_t alignment=alignof(std::max_align_t);
        const size_t offset=(arena.used+alignment-1)&~(alignment-1);
        if(offset>Capacity || (size && count>(Capacity-offset)/size)) { arena.exhausted=true; return nullptr; }
        const size_t bytes=static_cast<size_t>(count)*size;
        auto* result=arena.storage.data()+offset; std::memset(result,0,bytes);
        arena.used=offset+bytes; arena.peak=std::max(arena.peak,arena.used); return result;
    }
    static void release(voidpf,voidpf) {}
};
}
