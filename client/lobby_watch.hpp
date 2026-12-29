#pragma once

#include "skyblock.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace astra {
// Passive, simulation-thread only. Construct one per connection. Only the
// successful normal join may teach a spawn, never a passive observation.
class LobbyWatch {
    using View=mc::live::View;
    static constexpr unsigned lobby_ticks=20, away_ticks=40;
    struct Position {
        double x=0, y=0, z=0;
        bool near(const View& v,double radius=14,double height=3) const {
            const double dx=v.x-x, dz=v.z-z;
            return std::abs(v.y-y)<=height && dx*dx+dz*dz<=radius*radius;
        }
    };
    enum class Kind { unknown, dry, wet, book, compass };
    struct Evidence {
        Kind kind=Kind::unknown;
        int slot=-1;
        uint64_t model=0, option=0;
        float value=0;
        uint8_t added=0, removed=0;
        bool number=false, enchanted=false;
        bool chooser() const { return kind==Kind::book || kind==Kind::compass; }
        bool operator==(const Evidence&) const = default;
    };
    Evidence accepted_, current_;
    Position entry_, last_;
    unsigned ticks_=0;

    static bool available(const mc::Inventory& inv,const View& v) {
        return v.loaded && v.health>0 && v.mode!=3 && !inv.menu_open() && inv.cursor().empty() &&
               std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
               std::isfinite(v.health) && std::isfinite(v.yaw) && std::isfinite(v.pitch);
    }
    static Evidence chooser(const mc::Inventory& inv) {
        const int slot=Skyblock::chooser_slot(inv);
        if (slot<0) return {};
        const auto& item=inv.hotbar(slot);
        if (item.id==1029) return {Kind::book,slot};
        // Compare non-text components so a plain replacement compass cannot
        // inherit the learned identity of a customised one in the same slot.
        return {Kind::compass,slot,item.icon_model,item.icon_option,item.icon_value,
                item.added,item.removed,item.icon_number,item.enchanted};
    }
    Evidence sample(const mc::Inventory& inv,const View& v,bool can_look) const {
        if (!can_look || !available(inv,v)) return {};
        const Position spawn{profile::lobby_x,profile::lobby_y,
                             std::clamp(v.z,profile::lobby_z-1,profile::lobby_z+1)};
        const bool native=spawn.near(v);
        const bool remembered=accepted_.chooser() && entry_.near(v);
        const bool outside=!native && !remembered;
        // A respawn can preserve the old hotbar. Water away from either
        // spawn is independent evidence, even with a stale menu item.
        if (v.water) return {outside ? Kind::wet : Kind::unknown};
        if (v.swimming) return {};
        const Evidence menu=chooser(inv);
        if (menu.kind==Kind::book) {
            // The complete three-item pattern is enough on a new server.
            // Once its spawn is known, reject a carried-over copy far away.
            if (!outside || accepted_.kind!=Kind::book) return menu;
            return {};
        }
        if (menu.kind==Kind::compass)
            return native || (remembered && menu==accepted_) ? menu : Evidence{};
        // An unsynchronised inventory at spawn, a fall, a partial menu or
        // conflicting selectors must never rearm the route as an away visit.
        if (!outside || !v.grounded) return {};
        for (int i=0;i<9;++i) {
            const int id=inv.hotbar(i).id;
            if (id==1029 || id==1030 || id==1034) return {};
        }
        return {Kind::dry};
    }

public:
    // A world change invalidates both streaks, but not this connection's
    // first accepted chooser. A new connection needs a fresh LobbyWatch.
    void reset() {
        current_={};
        last_={};
        ticks_=0;
    }
    void remember(const mc::Inventory& inv,const View& v) {
        if (accepted_.chooser() || !available(inv,v) || v.water || v.swimming) return;
        const Evidence menu=chooser(inv);
        if (!menu.chooser()) return;
        accepted_=menu;
        entry_={v.x,v.y,v.z};
    }
    void observe(const mc::Inventory& inv,const View& v,bool can_look) {
        const Evidence now=sample(inv,v,can_look);
        if (now.kind==Kind::unknown) {
            reset();
            return;
        }
        // Also break a streak on large same-world position corrections.
        if (now!=current_ || !last_.near(v,3,2)) ticks_=0;
        current_=now;
        last_={v.x,v.y,v.z};
        if (ticks_<away_ticks) ++ticks_;
    }
    // 0 unknown/busy, 1 stably away, 2 lobby. Recheck eligible() immediately
    // before handing control back to the active route.
    int state() const {
        if (current_.chooser()) return ticks_>=lobby_ticks ? 2 : 0;
        return ticks_>=away_ticks ? 1 : 0;
    }
    bool eligible(const mc::Inventory& inv,const View& v,bool can_look) const {
        return state()==2 && last_.near(v,3,2) && sample(inv,v,can_look)==current_;
    }
};
} // namespace astra
