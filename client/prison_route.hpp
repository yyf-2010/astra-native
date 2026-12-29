#pragma once

#include "prison_trace.hpp"
#include "prison_walk.hpp"
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace astra {

// An immutable snapshot of the account's validated route, passed by descriptor
// only on an automatic attempt. Never parse commands or paths from the plan.
class PrisonRoute {
    using Leg=std::vector<PrisonPoint>;
    struct Plan {
        int selector=0;
        std::vector<PrisonMenu> menus;
        std::vector<Leg> legs;
    };
    struct Reader {
        const uint8_t* p;
        size_t n;
        bool good=true;
        uint32_t word() {
            if (n<4) { good=false; return 0; }
            const auto* b=p;
            p+=4;
            n-=4;
            return uint32_t(b[0])|(uint32_t(b[1])<<8)|(uint32_t(b[2])<<16)|(uint32_t(b[3])<<24);
        }
        int number() { return std::bit_cast<int32_t>(word()); }
        uint64_t wide() {
            const uint64_t lo=word();
            return lo|(uint64_t(word())<<32);
        }
    };

    static constexpr int direct_radius=35, direct_height=50; // centimetres
    static bool read_plan(int fd, Plan& out) {
        struct stat st{};
        if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_size<92 || st.st_size>49000)
            return false;
        std::vector<uint8_t> bytes(size_t(st.st_size));
        for (size_t offset=0; offset<bytes.size();) {
            const ssize_t n=pread(fd,bytes.data()+offset,bytes.size()-offset,off_t(offset));
            if (n<0 && errno==EINTR) continue;
            if (n<=0) return false;
            offset+=size_t(n);
        }
        Reader r{bytes.data(),bytes.size()-4}, trailer{bytes.data()+bytes.size()-4,4};
        if (trailer.word()!=::crc32(0,bytes.data(),uInt(r.n)) || r.word()!=0x31575041u) return false;
        out.selector=r.number();
        const auto menus=r.word(), legs=r.word();
        if ((out.selector!=1029 && out.selector!=1034) || !menus || menus>10 || !legs || legs>8)
            return false;
        for (unsigned i=0;i<menus;++i) {
            PrisonMenu m{r.number(),r.number(),r.number(),r.number(),r.wide(),r.wide()};
            if (m.size<9 || m.size>54 || m.size%9 || m.slot<0 || m.slot>=m.size ||
                m.button<0 || m.button>1 || m.item<1 || m.item>1504 ||
                (m.occupied>>m.size) || !((m.occupied>>m.slot)&1)) return false;
            out.menus.push_back(m);
        }
        size_t total=0;
        for (unsigned i=0;i<legs;++i) {
            const auto count=r.word();
            if (!count || count>2048 || (total+=count)>3000 || r.n<16*count) return false;
            auto& leg=out.legs.emplace_back();
            leg.reserve(count);
            for (unsigned j=0;j<count;++j) {
                PrisonPoint p{r.number(),r.number(),r.number(),r.word()};
                if (p.x < -2000000000 || p.x>2000000000 || p.z < -2000000000 || p.z>2000000000 ||
                    p.y < -1000000 || p.y>1000000 || p.flags>63) return false;
                if (j) {
                    const auto& a=leg.back();
                    const double dx=double(p.x)-a.x, dz=double(p.z)-a.z;
                    if (dx*dx+dz*dz>40000 || p.y-a.y>200 || p.y-a.y < -1200) return false;
                }
                leg.push_back(p);
            }
        }
        const auto& last=out.legs.back();
        if (!r.good || r.n || last.size()<3 || !(last.back().flags&2) ||
            !(last[last.size()-2].flags&2) || !(last[last.size()-3].flags&2)) return false;
        if (legs>1) return true;
        // Match the recorder: only the first loading sample may be dry.
        // Every sample, including that one, must be at the logout position.
        for (size_t i=0;i<last.size();++i) {
            const auto& p=last[i];
            const double dx=double(p.x)-last.back().x, dz=double(p.z)-last.back().z;
            if ((i && !(p.flags&2)) || dx*dx+dz*dz>direct_radius*direct_radius ||
                std::abs(p.y-last.back().y)>direct_height) return false;
        }
        return true;
    }

    // The plan's tag includes the chosen slot, so two valid choices on one
    // page can have different tags. Compare the upper grid independently of
    // the intended click, ignoring counts, glint and the container state ID.
    struct Page {
        struct Cell {
            uint64_t model, option;
            float value;
            uint16_t item;
            bool number;
            bool operator==(const Cell&) const = default;
        };
        int window=-1, size=0;
        std::array<Cell,54> cells{};
        bool operator==(const Page&) const = default;
    };
    enum class Stage { off, selector, menu, transfer, transit, walk };
    Plan plan_;
    PrisonWalk walk_;
    Stage stage_=Stage::off;
    unsigned menu_=0, leg_=0, ticks_=0, stable_=0, paused_=0;
    Page candidate_, clicked_page_;
    uint64_t epoch_=0, warp_=0;
    double x_=0, y_=0, z_=0;
    bool clicking_=false, changed_=false, waiting_=false;

    void enter(Stage stage) {
        stage_=stage;
        ticks_=stable_=paused_=0;
        clicking_=changed_=waiting_=false;
    }
    const char* stop(const char* reason="blocked") { cancel(); return reason; }
    static bool same(const PrisonMenu& m, const PrisonMenu& p) {
        return m.size==p.size && m.slot==p.slot && m.button==p.button && m.item==p.item &&
               m.occupied==p.occupied && m.tag==p.tag;
    }
    void remember(const mc::live::View& v,uint64_t epoch,uint64_t warp) {
        epoch_=epoch; warp_=warp;
        x_=v.x; y_=v.y; z_=v.z;
    }
    bool distant(const mc::live::View& v) const {
        const double dx=v.x-x_, dz=v.z-z_;
        return dx*dx+dz*dz>=4 || std::abs(v.y-y_)>=2;
    }
    const char* single_transfer(const mc::World& world,const mc::live::View& v,bool ready,
                                uint64_t epoch,uint64_t warp) {
        if (++ticks_>900 || epoch<epoch_ || (epoch==epoch_ && warp<warp_)) return stop();
        if (!v.loaded) { stable_=0; return nullptr; }
        // Compare each warp to its preceding pose, starting at the confirmed
        // click. A small correction cannot be redeemed by walking later.
        if (epoch!=epoch_ || (warp!=warp_ && distant(v))) { changed_=true; stable_=0; }
        if (!changed_ || !ready || !PrisonWalk::wet_feet(world,v)) {
            remember(v,epoch,warp);
            stable_=0;
            return nullptr;
        }

        // Never start PrisonWalk on a single leg. Another account may have
        // a different logout position even when it uses the same menu plan.
        const auto& goal=plan_.legs.front().back();
        const auto near_goal=[&](double x,double y,double z) {
            const double dx=x-.01*goal.x, dz=z-.01*goal.z;
            constexpr double radius=.01*direct_radius+1e-7;
            return dx*dx+dz*dz<=radius*radius && std::abs(y-.01*goal.y)<=.01*direct_height+1e-7;
        };
        const bool recorded=near_goal(v.x,v.y,v.z);
        // Anchor all six wet samples to the first one. Allow vertical bobbing
        // but never combine two different pools or alternate across the limit.
        const double mx=v.x-x_, mz=v.z-z_;
        if (!stable_ || recorded!=near_goal(x_,y_,z_) || mx*mx+mz*mz>.12*.12 ||
            std::abs(v.y-y_)>.5+1e-7) {
            remember(v,epoch,warp);
            stable_=0;
        }
        if (++stable_>=6) return stop(recorded ? "arrived" : "prison_spawn_water");
        if (waiting_) return nullptr;
        waiting_=true;
        return "prison_water";
    }
    const char* menu_tick(mc::live::Actions& a,const mc::Inventory& inv,const mc::live::View& v,
                          uint64_t epoch,uint64_t warp) {
        if (++ticks_>400 || clicking_ || (ticks_>1 && epoch!=epoch_)) return stop();
        remember(v,epoch,warp);
        const auto& m=plan_.menus[menu_];
        PrisonMenu now;
        if (!prison_menu(inv,m.slot,m.button,now) || !same(m,now)) {
            stable_=0;
            return nullptr;
        }
        Page page{inv.menu_id(),now.size};
        for (int i=0;i<now.size;++i) {
            const auto& s=inv.slot(i);
            if (s.empty()) continue;
            if (s.icon_number && !std::isfinite(s.icon_value)) {
                stable_=0;
                return nullptr;
            }
            page.cells[i]={s.icon_model,s.icon_option,s.icon_number ? s.icon_value : 0.f,
                           uint16_t(s.id),s.icon_number};
        }
        // Reused windows must show a new, stable page. A transient update
        // that reverts to the clicked grid must never unlock another click.
        if (menu_ && page==clicked_page_) {
            stable_=0;
            return nullptr;
        }
        if (!stable_ || page!=candidate_) {
            candidate_=page;
            stable_=0;
        }
        if (++stable_<8) return nullptr;
        const int x=15+20*(m.slot%9), y=20+15*(m.slot/9);
        if (inv.slot_at(x,y,false)!=m.slot) return stop();
        a.mouse_x=x;
        a.mouse_y=y;
        a.click=m.button;
        clicking_=true;
        return nullptr;
    }

public:
    bool load(int fd) {
        cancel();
        plan_={};
        Plan tmp;
        if (!read_plan(fd,tmp)) return false;
        plan_=std::move(tmp);
        return true;
    }
    bool start() {
        if (active() || !plan_.selector) return false;
        menu_=leg_=0;
        enter(Stage::selector);
        return true;
    }
    bool selecting() const { return stage_==Stage::selector; }
    bool active() const { return stage_!=Stage::off && !selecting(); }
    bool accepts(int id) const { return id==1030 || id==plan_.selector; }
    void cancel() { enter(Stage::off); walk_={}; }
    void opened() { if (selecting()) enter(Stage::menu); }
    const char* result(const mc::live::Actions& a) {
        if (!clicking_) return nullptr;
        const auto& m=plan_.menus[menu_];
        if (!a.click_sent || a.clicked_slot!=m.slot || a.clicked_item!=m.item || a.click!=m.button)
            return stop();
        clicked_page_=candidate_;
        if (++menu_<plan_.menus.size()) {
            enter(Stage::menu);
            return nullptr;
        }
        enter(Stage::transfer);
        return "prison_transfer";
    }

    const char* tick(mc::live::Actions& a,const mc::Inventory& inv,const mc::World& world,
                     const mc::live::View& v,bool can_look,uint64_t epoch,uint64_t warp) {
        if (!active()) return nullptr;
        if (v.health<=0 || !std::isfinite(v.health) || v.mode==3 ||
            !std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return stop();
        if (stage_==Stage::menu) return menu_tick(a,inv,v,epoch,warp);
        const bool ready=can_look && v.loaded && !inv.menu_open() && inv.cursor().empty();
        if (stage_==Stage::transfer && plan_.legs.size()==1)
            return single_transfer(world,v,ready,epoch,warp);
        const bool changed=epoch!=epoch_ || (warp!=warp_ && distant(v));
        if (stage_==Stage::transit && !changed) {
            if (++ticks_>240) return stop();
            return nullptr;
        }
        if ((stage_==Stage::walk || stage_==Stage::transit) && changed) {
            // A portal can fire during the fall, before its last measured point.
            if (leg_+1>=plan_.legs.size() || (stage_==Stage::walk && !walk_.transfer_ready()))
                return stop();
            ++leg_;
            enter(Stage::transfer);
            changed_=true;
            remember(v,epoch,warp);
            if (plan_.legs[leg_].size()>1) return "prison_transfer";
        }
        if (stage_==Stage::transfer) {
            if (++ticks_>900) return stop();
            if (changed) { changed_=true; stable_=0; remember(v,epoch,warp); }
            const auto& target=plan_.legs[leg_].front();
            const double dx=v.x-.01*target.x, dz=v.z-.01*target.z;
            // A one-point intermediate leg contains no movement. Some proxies
            // forward again before terrain can load. Arm on the first matching
            // pose and require a second real transfer; never walk or click here.
            if (plan_.legs[leg_].size()==1 && leg_+1<plan_.legs.size()) {
                if (changed_ && v.loaded && dx*dx+dz*dz<=1 && std::abs(v.y-.01*target.y)<1.6) {
                    enter(Stage::transit);
                    remember(v,epoch,warp);
                    return "prison_warp";
                }
                return nullptr;
            }
            if (!changed_ || !ready || dx*dx+dz*dz>16 || std::abs(v.y-.01*target.y)>6 ||
                world.block(int(std::floor(v.x)),int(std::floor(v.y)),int(std::floor(v.z)))==UINT16_MAX) {
                stable_=0;
                return nullptr;
            }
            if (++stable_<5) return nullptr;
            const bool final=leg_+1==plan_.legs.size();
            walk_.start(plan_.legs[leg_],final);
            enter(Stage::walk);
            remember(v,epoch,warp);
            return final ? "prison_water" : "prison_walk";
        }
        if (!ready) {
            if (++paused_>100) return stop();
            return nullptr;
        }
        paused_=0;
        remember(v,epoch,warp);
        const char* event=walk_.tick(a.controls,world,v);
        if (!event) return nullptr;
        const std::string_view status(event);
        if (status=="falling") return "prison_fall";
        if (status=="wait_warp") {
            if (waiting_) return nullptr;
            waiting_=true;
            return "prison_warp";
        }
        return stop(status=="arrived" ? "arrived" : "blocked");
    }
};

} // namespace astra
