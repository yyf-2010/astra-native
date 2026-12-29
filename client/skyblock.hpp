#pragma once

#include "scene.hpp"
#include "water_route.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <numbers>
#include <string_view>

namespace astra {

// One instance per process. Inputs go through the same simulation tick as
// manual controls. No raw packet replay, rendered pixels or menu text.
class Skyblock {
    enum class Step { idle, selector, aim, entering, category, island, transfer, verified, stopped };
    Step step_ = Step::idle;
    unsigned ticks_ = 0, stable_ = 0;
    int window_ = 0;
    // Only numeric target identity. Counts and inventory state IDs can
    // animate while the same two choices remain on screen.
    struct Target {
        int id=0;
        uint64_t model=0, option=0;
        bool number=false;
        float value=0;
        bool operator==(const Target&) const = default;
    };
    static constexpr auto target_slots=profile::menu_slots;
    std::array<Target,2> attempt_{}, confirmed_{};
    bool clicking_=false;
    WaterRoute walk_;
    static constexpr int book = 1029, slime = 1030, compass = 1034; // protocol 774
    bool island_ = false, swept_ = false;
    int item_ = 0, slot_ = -1;
    unsigned direction_ = 0, attempts_ = 0;
    unsigned moves_ = 0, move_until_ = 0;
    double move_x_ = 0, move_z_ = 0;
    // The sample lobby uses a named book in slot zero. Require its two
    // neighbouring lobby items. Never open arbitrary books.
    static bool lobby_book(const mc::Inventory& inv, int index) {
        const auto& item=inv.hotbar(index);
        return index==0 && item.id==book && item.count==1 &&
               inv.hotbar(1).id==1262 && inv.hotbar(2).id==899 &&
               std::string_view(item.name).find(profile::book_title)!=std::string_view::npos;
    }
    // Require a unique selector. Neither a duplicate nor a different item
    // in the previously selected slot may ever cause a use.
    static int find(const mc::Inventory& inv, int& id) {
        int found=-1;
        id=0;
        for (int i=0;i<9;++i) {
            const auto& v=inv.hotbar(i);
            if (v.empty() || (v.id!=slime && v.id!=compass && !lobby_book(inv,i))) continue;
            if (found>=0) { id=0; return -1; }
            found=i;
            id=v.id;
        }
        return found;
    }
    // A conservative first pass also excludes non-targetable signs,
    // fluids and missing terrain. Player checks the exact ray and entities
    // again after motion on the tick that would actually send the packet.
    static bool empty_ray(const mc::World& w, const mc::live::View& v) {
        constexpr double to_rad=std::numbers::pi/180.;
        const double pitch=v.pitch*to_rad, yaw=v.yaw*to_rad;
        const double x=-std::sin(yaw)*std::cos(pitch), y=-std::sin(pitch), z=std::cos(yaw)*std::cos(pitch);
        for (int i=0;i<=40;++i) {
            const double d=i*.125;
            if (w.block(int(std::floor(v.x+d*x)),int(std::floor(v.eye+d*y)),int(std::floor(v.z+d*z)))!=0)
                return false;
        }
        return true;
    }
    // Check the entire player footprint between the current position and
    // the next tile. No step, liquid, sign, thin floor or unknown column.
    static bool flat(const mc::World& w, const mc::live::View& v, double x, double z) {
        if (!v.loaded || !v.grounded || v.water || std::abs(v.y-std::round(v.y))>.001 ||
            std::hypot(x-v.x,z-v.z)>1.6) return false;
        const int y=int(std::round(v.y));
        for (int i=int(std::floor(std::min(x,v.x)-.31)); i<=int(std::floor(std::max(x,v.x)+.31)); ++i)
            for (int j=int(std::floor(std::min(z,v.z)-.31)); j<=int(std::floor(std::max(z,v.z)+.31)); ++j) {
                if (w.block(i,y,j)!=0 || w.block(i,y+1,j)!=0) return false;
                const auto state=w.block(i,y-1,j);
                if (state==UINT16_MAX || mc::liquid(state)) return false;
                const auto m=mc::block_visual(state).material;
                if (m==mc::Material::Invisible || m==mc::Material::Ice || m==mc::Material::Portal)
                    return false;
                int n=0;
                const auto* box=mc::block_boxes(state,n);
                if (n!=1 || box->x0 || box->z0 || box->x1!=32 || box->z1!=32 || box->y1!=32)
                    return false;
            }
        return true;
    }
    // After a complete blocked sweep, try one neighbouring tile at a time.
    // Release movement before aiming. Player still checks every actual use.
    bool reposition(mc::Controls& out, const mc::World& w, const mc::live::View& v) {
        if (!move_until_ && moves_<2) {
            for (auto [dx,dz] : std::array<std::array<int,2>,4>{{{0,1},{1,0},{0,-1},{-1,0}}}) {
                auto next=v;
                next.x=std::floor(v.x)+.5+dx;
                next.z=std::floor(v.z)+.5+dz;
                next.pitch=-90;
                if (!flat(w,v,next.x,next.z) || !empty_ray(w,next)) continue;
                move_x_=next.x;
                move_z_=next.z;
                move_until_=ticks_+32;
                ++moves_;
                break;
            }
        }
        if (!move_until_) return false;
        const double dx=move_x_-v.x, dz=move_z_-v.z;
        if (ticks_>=move_until_ || std::hypot(dx,dz)<.15 || !flat(w,v,move_x_,move_z_)) {
            move_until_=direction_=stable_=0;
            // A sweep on the previous tile proves nothing about this one.
            // Repositioning is bounded to two moves per world.
            swept_=false;
            ticks_=0;
            return true;
        }
        const double yaw=std::atan2(-dx,dz)*180./std::numbers::pi;
        out.dx=int(std::lround(std::remainder(yaw-v.yaw,360.)/.15));
        out.dy=int(std::lround(-v.pitch/.15));
        out.keys=1|32;  // walk slowly with ledge protection, no interaction
        return true;
    }
    // Only local step names, a numeric selector id and occupied chest slots.
    // Do not export item labels, menu titles, chat or dialog content.
    char progress_[200]{};
    bool sample_due_ = true;
    void sample(const mc::Inventory& inv, bool can_look) {
        const bool selector=step_==Step::selector || step_==Step::aim || step_==Step::entering;
        int id=0;
        if (selector) find(inv,id);
        const bool chest=step_==Step::category || step_==Step::island;
        const char* phase=selector ? "selector" : step_==Step::category ? "category" :
            step_==Step::island ? "island" : step_==Step::transfer ? "transfer" : "walking";
        const int size=chest && inv.menu_open() ? inv.menu_size() : 0;
        unsigned long long mask=0;
        for (int i=0; i<size && i<54; ++i)
            if (!inv.slot(i).empty()) mask|=1ULL<<i;
        std::snprintf(progress_,sizeof(progress_),
            ",\"navigation\":{\"phase\":\"%s\",\"ticks\":%u,\"eligible\":%d,\"selector\":%d,"
            "\"menu_size\":%d,\"occupied\":\"%llx\"}",
            phase,ticks_,int(can_look && inv.cursor().empty()),
            id,size,mask);
    }

    void enter(Step next) {
        if (step_==Step::verified) walk_=WaterRoute{};
        clicking_=false;
        if (next!=Step::island && next!=Step::transfer) attempt_={};
        swept_=false;
        move_until_=0;
        step_ = next;
        sample_due_=true;
        ticks_ = stable_ = 0;
        window_ = 0;
    }
    static bool matches(const mc::Inventory& inv, bool second) {
        // The sample uses two different chest layouts. Check only
        // the server's upper slots, never the account's own inventory.
        const int size = second ? 45 : 36;
        if (!inv.menu_open() || inv.menu_type() != size/9-1 ||
            inv.menu_size() != size || !inv.cursor().empty()) return false;
        for (int i=0; i<size; ++i) {
            const bool filled = !second || i<9 || i>=36 ||
                std::find(profile::menu_icons.begin(),profile::menu_icons.end(),i)!=profile::menu_icons.end();
            if (inv.slot(i).empty() == filled) return false;
        }
        return true;
    }

public:
    // Only the lobby chooser, never the pre-lobby slime. Keep the active
    // join's uniqueness and label checks in one place.
    static int chooser_slot(const mc::Inventory& inv) {
        int id=0;
        const int slot=find(inv,id);
        if (slot<0 || id==slime || inv.hotbar(slot).count!=1) return -1;
        return slot;
    }
    const char* progress() const { return progress_; }
    void world_changed() {
        progress_[0]=0;
        moves_=0;
        if (step_!=Step::transfer && step_!=Step::stopped) enter(Step::idle);
    }
    void start(bool island) {
        if (step_==Step::idle) {
            island_=island;
            item_=0;
            slot_=-1;
            enter(Step::selector);
        } else if (!island) {
            island_=false;
            if (step_==Step::category || step_==Step::island ||
                step_==Step::transfer || step_==Step::verified) cancel();
        }
    }
    // A newly validated lobby attempt must not inherit a previous menu,
    // transfer, movement sweep, timeout or partially completed water walk.
    void restart(bool island) {
        const auto trusted=confirmed_;
        *this=Skyblock{};
        confirmed_=trusted;
        start(island);
    }
    void confirm() {
        if (step_==Step::transfer && island_) {
            // Only the server's backpack confirmation validates both clicks.
            confirmed_=attempt_;
            enter(Step::verified);
        }
    }
    const char* used(int id, bool sent) {
        if (step_!=Step::aim || item_!=id) return nullptr;
        if (!sent) {
            ++direction_;
            stable_=0;
            return nullptr;
        }
        if (id==slime) {
            ++attempts_;
            enter(Step::entering);
            return "entering";
        }
        enter(Step::category);
        return "compass";
    }
    void cancel() { enter(Step::stopped); }

    // Scene reports the actual hit and item before local inventory prediction.
    const char* result(const mc::live::Actions& a) {
        if (!clicking_) return nullptr;
        const bool second=step_==Step::island;
        if (!a.click_sent || a.clicked_slot!=target_slots[second] ||
            a.clicked_item!=attempt_[second].id || a.click!=0) {
            cancel();
            return "blocked";
        }
        enter(second ? Step::transfer : Step::island);
        return second ? "transfer" : "category";
    }

    const char* tick(mc::live::Actions& a, const mc::Inventory& inv, const mc::World& world,
                     const mc::live::View& view, bool can_look) {
        if (step_==Step::idle || step_==Step::stopped) return nullptr;
        // A missing same-tick receipt must never cause a second click.
        if (clicking_) { cancel(); return "blocked"; }
        if (sample_due_ || (ticks_%20==0 && step_!=Step::verified)) {
            sample(inv,can_look);
            sample_due_=false;
        }
        if (step_==Step::verified) {
            if (!can_look || inv.menu_open()) {
                if (++ticks_<100) return nullptr;
                cancel();
                return "blocked";
            }
            const char* result=walk_.tick(a.controls,world,view);
            if (result) cancel();
            return result;
        }
        if (++ticks_ > (step_==Step::transfer || step_==Step::selector || step_==Step::entering ? 900u : 400u)) {
            // Distinguish a crowded spawn from an unknown menu or a slow
            // transfer. Once use has been sent we leave aim permanently.
            int candidate=0;
            const bool retry=step_==Step::aim && swept_ && !move_until_ && island_ && can_look &&
                item_==book && slot_==0 && inv.selected()==0 && view.slot==0 &&
                view.loaded && view.health>0 && view.mode!=3 && !inv.menu_open() &&
                inv.cursor().empty() && find(inv,candidate)==0 && candidate==book;
            cancel();
            return retry ? "book_obstructed" : "blocked";
        }
        if (step_==Step::transfer) return nullptr;
        if (step_==Step::selector || step_==Step::aim || step_==Step::entering) {
            int id=0;
            const int slot=find(inv,id);
            if (slot<0 || inv.menu_open() || !inv.cursor().empty() || view.health<=0 || view.mode==3) {
                swept_=false;
                stable_=direction_=move_until_=0;
                return nullptr;
            }
            if (!can_look) {
                // Only dismiss an active local sign editor after authentication.
                // Never submit any text. Menus and private dialogs are separate.
                if (id==slime && ticks_>=10) a.edit=mc::live::Actions::Edit::cancel;
                swept_=false;
                stable_=direction_=move_until_=0;
                return nullptr;
            }
            if (step_==Step::entering) {
                // Some proxies replace the selector without a world switch.
                if (id==slime && (ticks_<160 || attempts_>=3)) return nullptr;
                enter(Step::selector);
            }
            if (id!=item_ || slot!=slot_) {
                item_=id;
                slot_=slot;
                stable_=direction_=0;
                step_=Step::selector;
            }
            if (id!=slime && !island_) {
                if (++stable_<10) return nullptr;
                cancel();
                return "lobby";
            }
            if (id==slime && attempts_>=3) return nullptr;
            if (step_==Step::selector) {
                if (++stable_<16) return nullptr;
                if (inv.selected()!=slot) a.controls.slot=slot;
                enter(Step::aim);
                direction_=0;
                return id==slime ? "slime" : "compass";
            }
            if (inv.selected()!=slot || view.slot!=slot) {
                if (ticks_%10==0) a.controls.slot=slot;
                swept_=false;
                stable_=direction_=move_until_=0;
                return nullptr;
            }
            if (direction_>16) {
                swept_=true;
                if (island_ && reposition(a.controls,world,view)) return nullptr;
                // No safe direction. Avoid spinning every tick in a closed room.
                if (ticks_%60==0) direction_=0;
                return nullptr;
            }
            const double pitch=direction_==0 ? -90. : direction_<=8 ? -45. : -6.;
            const double yaw=direction_==0 ? view.yaw : double((direction_-1)%8)*45;
            a.controls.dx=int(std::lround(std::remainder(yaw-view.yaw,360.)/.15));
            a.controls.dy=int(std::lround((pitch-view.pitch)/.15));
            if (a.controls.dx || a.controls.dy) {
                stable_=0;
                return nullptr;
            }
            if (++stable_<3) return nullptr;
            if (!empty_ray(world,view)) {
                ++direction_;
                stable_=0;
                return nullptr;
            }
            a.controls.keys=256;
            a.controls.only_air=id;
            return nullptr;
        }
        const bool second=step_==Step::island;
        if (inv.menu_id()!=window_ || !matches(inv,second)) {
            window_=inv.menu_id();
            stable_=0;
            return nullptr;
        }
        const int slot=target_slots[second];
        const auto& item=inv.slot(slot);
        const Target target{item.id,item.icon_model,item.icon_option,item.icon_number,item.icon_value};
        const auto& expected=confirmed_[second];
        if (target.id<=0 || !std::isfinite(target.value) || (expected.id && target!=expected)) {
            stable_=0;
            return nullptr;
        }
        if (target!=attempt_[second]) {
            attempt_[second]=target;
            stable_=0;
        }
        if (++stable_<8) return nullptr;
        const int x = 6+20*(slot%9)+9, y = 13+15*(slot/9)+7;
        if (inv.slot_at(x,y,false)!=slot) { cancel(); return "blocked"; }
        a.mouse_x=x;
        a.mouse_y=y;
        a.click=0;
        clicking_=true;
        return nullptr;
    }
};
} // namespace astra
