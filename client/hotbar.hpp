#pragma once
#include "item_preview.hpp"
#include "scene.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace astra {

// A hotbar belongs to one world frame. Little-endian, four-byte aligned:
// header (16), offhand then nine descriptors (8 each), tightly packed
// non-empty RGB565 tiles. No strings, URLs, server components or file paths.
class Hotbar {
    static constexpr size_t base=16+10*8;
    static_assert(std::endian::native==std::endian::little);
    static constexpr uint8_t hidden[4]={1,0,0,0};
    std::array<uint8_t,base+10*512> bytes_{};
    uint64_t revision_=0;
    size_t used_=0;
    bool enabled_=false, visible_=false, same_=false;

    void word(size_t offset,uint16_t n) {
        std::memcpy(bytes_.data()+offset,&n,2);
    }
    void slots(const mc::Inventory& inv) {
        if (mc::icon_motion) mc::icon_motion->begin_draw();
        revision_=inv.visual_revision();
        used_=base;
        for (int i=0;i<10;++i) {
            const auto& item=i ? inv.hotbar(i-1) : inv.player(45);
            const size_t offset=16+8*i;
            std::memset(bytes_.data()+offset,0,8);
            if (item.empty()) continue;
            word(offset,uint16_t(std::clamp(item.id,0,65535)));
            word(offset+2,uint16_t(std::clamp(item.count,1,65535)));
            const int wear=item.max_damage>0 && item.damage>0
                ? int(1000LL*std::max(0,item.max_damage-item.damage)/item.max_damage) : 65535;
            word(offset+4,uint16_t(wear));
            bytes_[offset+6]=item.enchanted;
            uint16_t fallback[49];
            int side;
            const auto* tile=mc::PreviewSlots::texture(item,fallback,side);
            bytes_[offset+7]=uint8_t(side);
            const size_t size=2*side*side;
            std::memcpy(bytes_.data()+used_,tile,size);
            used_+=size;
            if (size%4) { word(used_,0); used_+=2; }
        }
    }
public:
    void invalidate() { used_=0; }
    void begin(bool enabled) {
        if (!enabled || !visible_) invalidate();
        enabled_=enabled;
        visible_=same_=false;
    }
    bool capture(const mc::Inventory& inv,const mc::live::View& v,bool survival) {
        if (!enabled_) return false;
        const bool cached=used_ && revision_==inv.visual_revision();
        if (!cached) slots(inv);
        uint8_t previous[16];
        std::memcpy(previous,bytes_.data(),sizeof previous);
        visible_=true;
        bytes_[0]=1;
        bytes_[1]=survival ? 2 : 1;
        bytes_[2]=uint8_t(inv.selected());
        bytes_[3]=(v.experience_known ? 1 : 0)|(v.show_air() ? 2 : 0);
        const auto health=std::isfinite(v.health) ? std::clamp(v.health,0.f,20.f) : 0.f;
        word(4,uint16_t(std::ceil(health)));
        word(6,uint16_t(std::clamp(v.food,0,20)));
        const uint32_t level=uint32_t(std::max(0,v.level));
        std::memcpy(bytes_.data()+8,&level,4);
        const auto xp=std::isfinite(v.experience) ? std::clamp(v.experience,0.f,1.f) : 0.f;
        word(12,uint16_t(std::round(xp*1000)));
        word(14,uint16_t(std::clamp(v.air,0,300)));
        same_=cached && !std::memcmp(previous,bytes_.data(),sizeof previous);
        return true;
    }
    const uint8_t* data() const { return visible_ ? bytes_.data() : hidden; }
    // The native socket is ordered. A zero length reuses the last validated
    // value on this lease. After a menu, map or new view always seed again.
    uint16_t size() const { return uint16_t(visible_ ? (same_ ? 0 : used_) : sizeof hidden); }
};
} // namespace astra
