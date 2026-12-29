#pragma once

#include "entity_layer.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mc {
// +X is the wearer's left, +Y up, +Z forward. All distances, including the
// pivot of each limb, are relative to standing height. Only helmets use head.
// The +Z patch runs U from -X to +X. When using the right-handed actor frame,
// reflect center, pivot and axes in X once. Do not flip the UVs again.
// A helmet pivots at the neck (y=.75), with its center .12 above that joint.
enum class GearPart : uint8_t {
    head, body, left_arm, right_arm, left_leg, right_leg, left_wing, right_wing
};

namespace preview_gear {
struct Entry {
    uint64_t key;
    uint32_t first;
    uint16_t count;
    uint8_t slot, reserved;
    float radius, vertical;
};
struct Meta {
    uint32_t first;
    uint16_t count;
    GearPart role;
    uint8_t reserved;
};
struct Dye {
    uint16_t texel;
    uint8_t fixed[3], gain[3];
};
static_assert(sizeof(Entry)==24 && offsetof(Entry,radius)==16);
static_assert(sizeof(Meta)==8 && offsetof(Meta,role)==6 && sizeof(Dye)==8);

struct Index {
    const Entry* entries = nullptr;
    const Meta* meta = nullptr;
    const LayerPart* parts = nullptr;
    const Dye* dyes = nullptr;
    uint32_t count = 0, part_count = 0;

    const Entry* find(uint64_t key, int slot) const {
        uint32_t lo=0, hi=count;
        while (lo<hi) {
            const auto mid=lo+(hi-lo)/2;
            const auto& row=entries[mid];
            if (row.key<key || (row.key==key && row.slot<slot)) lo=mid+1;
            else hi=mid;
        }
        if (lo<count && entries[lo].key==key && entries[lo].slot==slot) return entries+lo;
        return nullptr;
    }

    const Meta* info(const LayerPart& p) const {
        const auto offset=reinterpret_cast<uintptr_t>(&p)-reinterpret_cast<uintptr_t>(parts);
        if (offset>=sizeof(LayerPart)*part_count || offset%sizeof(LayerPart)) return nullptr;
        return meta+offset/sizeof(LayerPart);
    }
};
// Published only by the preview owner between synchronous draws.
inline const Index* active=nullptr;
} // namespace preview_gear

inline EntityLayer equipment_layer(uint16_t item,int slot,uint64_t custom=0) {
    const auto* index=preview_gear::active;
    if (!index || slot<2 || slot>5) return {};
    const auto* row=(custom>>63) ? index->find(custom,slot) : nullptr;
    if (!row && item) row=index->find(item,slot);
    if (!row) return {};
    return {index->parts+row->first,row->count,row->radius,row->vertical};
}

// Pass layer.parts[i] by reference. A detached copy only retains default RGB.
inline GearPart equipment_part(const LayerPart& part) {
    const auto* index=preview_gear::active;
    const auto* meta=index ? index->info(part) : nullptr;
    return meta ? meta->role : (part.head ? GearPart::head : GearPart::body);
}

// Zero means no dye. The low 24 bits are RGB, so set the high byte to
// distinguish explicit black. Each caller supplies 384 scratch words and
// consumes the returned pointer before reusing them for another part.
inline const uint16_t* equipment_pixels(const LayerPart& part,uint32_t dye,uint16_t* scratch) {
    const auto* index=preview_gear::active;
    if (!index || !dye || !scratch) return part.pixels;
    const auto* meta=index->info(part);
    if (!meta || !meta->count) return part.pixels;
    std::memcpy(scratch,part.pixels,sizeof(part.pixels));
    const unsigned rgb[]={dye>>16 & 255u,dye>>8 & 255u,dye & 255u};
    for (unsigned i=0;i<meta->count;++i) {
        const auto& d=index->dyes[meta->first+i];
        auto channel=[&](unsigned j) {
            return unsigned(d.fixed[j])+(unsigned(d.gain[j])*rgb[j]+127u)/255u;
        };
        const auto color=uint16_t((channel(0)>>3)<<11 | (channel(1)>>2)<<5 | (channel(2)>>3));
        scratch[d.texel]=color ? color : uint16_t(1);
    }
    return scratch;
}
} // namespace mc
