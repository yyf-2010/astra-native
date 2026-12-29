#pragma once
#include "scene.hpp"
#include <bit>
#include <cinttypes>
#include <cmath>
#include <cstdio>

namespace astra {

struct PrisonMenu {
    int size=0, slot=0, button=0, item=0;
    uint64_t occupied=0, tag=0;
};

// Both capture and playback use the live upper chest, before click prediction.
// A reused window can change its contents without changing its window ID.
inline bool prison_menu(const mc::Inventory& inv, int slot, int button, PrisonMenu& out) {
    out={};
    const int type=inv.menu_type(), size=inv.menu_size();
    if (!inv.menu_open() || type<0 || type>5 || size!=9*(type+1) ||
        inv.slot_count()!=size+36 || slot<0 || slot>=size ||
        (button!=0 && button!=1) || !inv.cursor().empty()) return false;

    const auto& target=inv.slot(slot);
    if (target.empty() || (target.icon_number && !std::isfinite(target.icon_value))) return false;

    // FNV-1a on fixed-width, little-endian numbers only. Include neighbouring
    // IDs in order, but ignore counts, glint, damage and all presentation text.
    uint64_t tag=0xcbf29ce484222325ULL, occupied=0;
    auto mix=[&](uint64_t value) {
        for (unsigned i=0; i<8; ++i, value>>=8)
            tag=(tag^uint8_t(value))*0x100000001b3ULL;
    };
    mix(size);
    mix(slot);
    for (int i=0; i<size; ++i) {
        const auto& s=inv.slot(i);
        if (!s.empty()) {
            if (s.count<0 || s.id<1 || s.id>1504) return false;
            occupied|=uint64_t(1)<<i;
        }
        mix(s.empty() ? 0 : s.id);
    }
    mix(target.icon_model);
    mix(target.icon_option);
    mix(target.icon_number);
    if (target.icon_number)
        mix(target.icon_value==0 ? 0 : std::bit_cast<uint32_t>(target.icon_value));
    out={size,slot,button,target.id,occupied,tag};
    return true;
}

// Owned by one account's simulation thread. Keep only numerical snapshots:
// inventory slots may already have been swapped when after() runs.
class PrisonTrace {
    struct Point {
        uint64_t epoch=0, teleports=0, ms=0;
        int64_t x=0, y=0, z=0;
        unsigned flags=0;
    };
    static constexpr uint64_t lifetime=20*60*1000;
    static constexpr unsigned jump=16, sneak=32, sprint=64, use=256;
    uint32_t token_=0;
    uint64_t started_=0;
    bool timed_=false, pending_=false, sampled_=false, due_=false;
    bool use_held_=false, was_open_=false, unsent_=false;
    unsigned previous_keys_=0;
    int selector_=0, layers_=0;
    Point point_, last_, tail_;
    PrisonMenu menu_;

    static int selector(const mc::Inventory& inv, int index) {
        const auto& s=inv.hotbar(index);
        return s.count>0 && (s.id==1029 || s.id==1034) ? s.id : 0;
    }

public:
    void start(uint32_t token) {
        *this={};
        token_=token;
    }
    void stop() { start(0); }
    uint32_t token() const { return token_; }

    void before(const mc::live::Actions& a, const mc::Inventory& inv, const mc::live::View& view,
                uint64_t epoch, uint64_t teleports, uint64_t now_ms, bool can_look) {
        pending_=false;
        if (!token_) return;
        if (!timed_) {
            timed_=true;
            started_=now_ms;
        }
        if (now_ms<point_.ms || now_ms-started_>=lifetime) {
            stop();
            return;
        }
        point_.ms=now_ms;
        if (epoch<last_.epoch || (epoch==last_.epoch && teleports<last_.teleports)) return;
        const bool use_down=(a.controls.keys & use)!=0;
        const bool pressed=use_down && !use_held_;
        use_held_=use_down;
        // Match the recorder's coordinate limits before rounding to centimetres.
        if (!view.loaded || !(std::abs(view.x)<=2e7 && std::abs(view.z)<=2e7 &&
                              std::abs(view.y)<=1e4)) {
            sampled_=was_open_=unsent_=false;
            selector_=0;
            previous_keys_=a.controls.keys & 127;
            return;
        }

        const bool open=inv.menu_open();
        const bool playing=can_look && !open && !a.menu && !a.map;
        const unsigned keys=playing ? a.controls.keys & 127 : 0;
        const unsigned flags=(view.grounded ? 1u : 0u) | (view.water ? 2u : 0u) |
            ((keys & ~previous_keys_ & jump) ? 4u : 0u) | ((keys & sprint) ? 8u : 0u) |
            ((keys & sneak) ? 16u : 0u) | ((keys & jump) ? 32u : 0u);
        point_={epoch,teleports,now_ms,std::llround(view.x*100),std::llround(view.y*100),
                std::llround(view.z*100),flags};

        if (!layers_) {
            if (!sampled_ || epoch!=last_.epoch || (was_open_ && !open) || a.menu || a.map)
                selector_=0;
            if (playing && pressed && inv.cursor().empty()) {
                const int slot=a.controls.slot;
                const int id=selector(inv,slot==-1 ? inv.selected() : slot);
                // Do not attribute a known non-selector use to a later hotbar change.
                selector_=id ? id : -1;
            }
            if (open && !was_open_ && !selector_ && inv.cursor().empty())
                selector_=selector(inv,inv.selected());
        }
        was_open_=open;
        menu_={};
        if (open && !a.menu && !a.map && layers_<10 && selector_>=0 &&
            (a.click==0 || a.click==1)) {
            const int slot=inv.slot_at(a.mouse_x,a.mouse_y,false);
            prison_menu(inv,slot,a.click,menu_);
        }

        // Keep the actual counters even for tiny corrections. The recorder
        // decides which transfers form route segments from consecutive P's.
        const auto dx=std::abs(point_.x-last_.x), dy=std::abs(point_.y-last_.y);
        const auto dz=std::abs(point_.z-last_.z);
        due_=!sampled_ || epoch!=last_.epoch || teleports!=last_.teleports ||
             keys!=previous_keys_ || ((flags^last_.flags)&~4u) || dx>=50 || dz>=50 || dy>=25 ||
             now_ms-last_.ms>=((dx || dy || dz) ? 100u : 300u);
        previous_keys_=keys;
        pending_=true;
    }

    template<class Emit> void after(const mc::live::Actions& a, Emit emit) {
        if (!pending_ || !token_) return;
        pending_=false;
        const bool clicked=menu_.size && a.click_sent && a.clicked_slot==menu_.slot &&
                           a.clicked_item==menu_.item && a.click==menu_.button;
        if (!due_ && !clicked) {
            unsent_=point_.x!=last_.x || point_.y!=last_.y || point_.z!=last_.z;
            if (unsent_) tail_=point_;
            return;
        }
        const uint32_t id=token_;
        char message[128];
        auto position=[&](const Point& p) {
            std::snprintf(message,sizeof(message),"%" PRIu32 " P %" PRIu64 " %" PRIu64
                          " %" PRId64 " %" PRId64 " %" PRId64 " %u",
                          id,p.epoch,p.teleports,p.x,p.y,p.z,p.flags);
            emit(message);
        };
        // Separate the final step from a subsequent correction. Also preserve
        // the last grounded sample when walking off an edge between samples.
        if (unsent_ && (point_.epoch!=last_.epoch || point_.teleports!=last_.teleports ||
                        ((point_.flags^last_.flags)&3u))) {
            position(tail_);
            if (token_!=id) return;
        }
        unsent_=false;
        // The pre-action P anchors even a menu followed immediately by a transfer.
        last_=point_;
        sampled_=true;
        position(last_);
        if (!clicked || token_!=id) return;
        if (!layers_ && selector_>0) {
            std::snprintf(message,sizeof(message),"%" PRIu32 " U %d",id,selector_);
            emit(message);
            if (token_!=id) return;
        }
        ++layers_;
        std::snprintf(message,sizeof(message),"%" PRIu32 " M %d %d %d %d %" PRIu64 " %" PRIu64,
                      id,menu_.size,menu_.slot,menu_.button,menu_.item,menu_.occupied,menu_.tag);
        emit(message);
    }
};

} // namespace astra
