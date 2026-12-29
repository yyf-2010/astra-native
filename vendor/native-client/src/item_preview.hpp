#pragma once
#include "entities.hpp"
#include "inventory.hpp"
#include "block_motion.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <string_view>

namespace mc {
// Opaque visual tags only. No server strings retained or used for routing.
inline uint64_t icon_tag(std::string_view value, bool model) {
    uint64_t tag=0xcbf29ce484222325ULL;
    auto mix=[&](std::string_view s) { for (unsigned char c:s) tag=(tag^c)*0x100000001b3ULL; };
    if (model && value.find(':')==value.npos) mix("minecraft:");
    mix(value);
    return tag | (uint64_t(1)<<63);
}
template<class Reader>
bool read_icon_tag(Reader& r,uint64_t* out,bool model) {
    int32_t n;
    if (!r.num(n) || n<0 || n>32767*3 || size_t(n)>r.left) return false;
    if (out && n>0 && n<=240)
        *out=icon_tag({reinterpret_cast<const char*>(r.p),size_t(n)},model);
    return r.skip(size_t(n));
}
template<class Reader,class Slot>
bool read_equipment_dye(Reader& r,Slot* out) {
    if (r.left<4) return false;
    if (out) out->equipment_dye=0xff000000u | (uint32_t(r.p[1])<<16) | (uint32_t(r.p[2])<<8) | r.p[3];
    return r.skip(4);
}
template<class Reader,class Slot>
bool read_equipment_asset(Reader& r,Slot* out) {
    bool present;
    return r.flag(present) && (!present || read_icon_tag(r,out ? &out->equipment_model : nullptr,true));
}
template<class Reader,class Slot>
bool read_icon_variant(Reader& r,Slot* out) {
    int32_t n;
    if (!r.array(n) || size_t(n)*4>r.left) return false;
    if (n && out) {
        const uint32_t word=(uint32_t(r.p[0])<<24)|(uint32_t(r.p[1])<<16)|
                            (uint32_t(r.p[2])<<8)|r.p[3];
        const float value=std::bit_cast<float>(word);
        if (std::isfinite(value)) { out->icon_value=value; out->icon_number=true; }
    }
    if (!r.skip(size_t(n)*4) || !r.array(n) || !r.flags(n) || !r.array(n)) return false;
    for (int32_t i=0;i<n;++i)
        if (!read_icon_tag(r,out && i==0 ? &out->icon_option : nullptr,false)) return false;
    return r.array(n) && r.skip(size_t(n)*4);
}

struct IconEntry {
    uint64_t key, option;
    float threshold;
    uint32_t kind;
    ItemTile tile;
};
static_assert(sizeof(IconEntry)==152);
inline const IconEntry* preview_icons=nullptr;
inline size_t preview_icon_count=0;
inline const uint16_t* preview_hd_indices=nullptr;
inline const uint16_t* preview_hd_tiles=nullptr;

template<class Slot>
const ItemTile* preview_icon(const Slot& item,const uint16_t** detail=nullptr,uint16_t* record=nullptr,
                             bool still=false) {
    if (detail) *detail=nullptr;
    if (record) *record=0;
    if (!preview_icons || (!detail && !record && !(item.icon_model || item.icon_option || item.icon_number)))
        return item_tile(unsigned(item.id));
    const IconEntry* selected=nullptr;
    const uint64_t key=item.icon_model ? item.icon_model : uint64_t(item.id);
    const auto* end=preview_icons+preview_icon_count;
    const auto* entry=std::lower_bound(preview_icons,end,key,
        [](const IconEntry& e,uint64_t id){return e.key<id;});
    for (;entry!=end && entry->key==key;++entry) {
        if (entry->kind==0) selected=entry;
        else if (entry->kind==1 && item.icon_number && entry->threshold<=item.icon_value)
            selected=entry;
        else if (entry->kind==2 && entry->option==item.icon_option) {
            selected=entry;
            break;
        }
    }
    if (!selected && key!=uint64_t(item.id)) {
        auto* fallback=std::lower_bound(preview_icons,end,uint64_t(item.id),
            [](const IconEntry& e,uint64_t id){return e.key<id;});
        if (fallback!=end && fallback->key==uint64_t(item.id) && !fallback->kind) selected=fallback;
    }
    if (!selected) return item_tile(unsigned(item.id));
    if (record) *record=uint16_t(1+(selected-preview_icons));
    if (detail) {
        const auto index=unsigned(selected-preview_icons);
        if (icon_motion && index<icon_motion->base_count) {
            if (const auto* frame=icon_motion->sample(index,still)) *detail=frame->pixels;
        }
        if (!*detail && preview_hd_indices)
            *detail=preview_hd_tiles+256u*preview_hd_indices[index];
    }
    return &selected->tile;
}

// Borrow the immutable slot only for this render, under Scene's HUD lock.
// 90 chest/player slots plus the cursor and the enlarged side preview.
struct PreviewSlots {
    struct Bounds { int x,y,w,h; };
    // Expanded inventory coordinates in the P4's logical input space.
    static Bounds bounds(const Inventory& inv,int index);
    // Borrow the same resolved texture for either renderer. The seven-pixel
    // fallback, when needed, lives in the caller's buffer.
    static const uint16_t* texture(const Inventory::Slot&,uint16_t (&fallback)[49],int& width);
    struct Entry { const Inventory::Slot* item; int x,y,w,h; };
    Entry slots[92];
    size_t count=0;
    void add(const Inventory::Slot& item,int x,int y,int w,int h) {
        if (count<92) slots[count++]={&item,x,y,w,h};
    }
    void paint(uint16_t* pixels,int scale) const;
};
} // namespace mc
