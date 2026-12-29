#pragma once
#include "scene.hpp"
#include "route_profile.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <map>
#include <queue>
#include <vector>

namespace astra {
// Follow known walkable surfaces. Never infer a floor from empty or unloaded space.
class WaterRoute {
    struct Cell {
        int x, y, z;
        auto operator<=>(const Cell&) const = default;
    };
    static constexpr int floor_y=profile::floor_y;
    static int distance(Cell c) {
        return std::abs(c.x-std::clamp(c.x,profile::min_x,profile::max_x)) + std::abs(c.z-std::clamp(c.z,profile::min_z,profile::max_z));
    }
    static bool water(uint16_t state) {
        return state!=UINT16_MAX && mc::block_visual(state).material==mc::Material::Water;
    }
    static bool clear(const mc::World& w, Cell p, int h) {
        const auto state=w.block(p.x,p.y+h,p.z);
        if (state==UINT16_MAX || mc::solid(state)) return false;
        const auto mat=mc::block_visual(state).material;
        return !state || mat==mc::Material::Water || mat==mc::Material::Sprig ||
               mat==mc::Material::Flower || mat==mc::Material::Torch;
    }
    // Cell.y is the first free block above the support. The feet can
    // actually rest half a block below it on a bottom slab.
    enum class Surface { missing, half, full };
    static Surface surface(const mc::World& w, Cell p) {
        if (!clear(w,p,0) || !clear(w,p,1)) return Surface::missing;
        const auto base=w.block(p.x,p.y-1,p.z);
        if (base==UINT16_MAX || mc::liquid(base) ||
            mc::block_visual(base).material==mc::Material::Invisible) return Surface::missing;
        int count=0;
        const auto* boxes=mc::block_boxes(base,count);
        if (!count) return Surface::missing;
        const auto& b=boxes[0];
        if (b.x0 || b.z0 || b.x1!=32 || b.z1!=32) return Surface::missing;
        if (count==1 && b.y1==32 && (b.y0==0 || b.y0==16)) return Surface::full;
        if (b.y0 || b.y1!=16) return Surface::missing;
        if (count==1) return Surface::half;
        // A standing player at the center overlaps the upper tread of
        // straight and corner stairs. Reject posts, fences and thin plates.
        for (int i=1;i<count;++i) {
            const auto& t=boxes[i];
            if (t.y0!=16 || t.y1!=32 || t.x0%16 || t.z0%16 || t.x1%16 || t.z1%16 ||
                t.x0<0 || t.z0<0 || t.x1>32 || t.z1>32) return Surface::missing;
        }
        return Surface::full;
    }
    static bool target(const mc::World& w, Cell p) {
        return p.y==floor_y && !distance(p) && water(w.block(p.x,p.y,p.z)) &&
               surface(w,p)==Surface::full;
    }
    static double height(Cell p, Surface s) {
        return p.y-(s==Surface::half ? .5 : 0.);
    }
    static bool edge(const mc::World& w, Cell from, Cell to) {
        const Surface dest=surface(w,to);
        if (dest==Surface::missing) return false;
        const Surface start=surface(w,from);
        if (start==Surface::missing) return false;
        const double rise=height(to,dest)-height(from,start);
        if (std::abs(rise)>1) return false;
        if (rise>.5) return clear(w,from,2) && clear(w,from,3) && clear(w,to,2);
        return to.y>=from.y || clear(w,to,2);
    }
    // Bounded A*. No partial path toward a cliff when the goal is unknown.
    std::vector<Cell> path_;
    size_t next_ = 0;
    unsigned age_ = 0, wait_ = 0, stalled_ = 0, settled_ = 0, replans_ = 0;
    double best_ = 1e9;
    bool plan(const mc::World& w, Cell origin) {
        if (distance(origin)>112 || std::abs(origin.y-floor_y)>32 || surface(w,origin)==Surface::missing) return false;
        // Chunks can arrive well after the inventory sync. Don't search the
        // whole loaded world when no destination has arrived yet.
        bool available=false;
        for (int x=profile::min_x; x<=profile::max_x && !available; ++x)
            for (int z=profile::min_z; z<=profile::max_z; ++z) {
                const Cell goal{x,floor_y,z};
                if (target(w,goal)) { available=true; break; }
            }
        if (!available) return false;
        struct Visit { Cell parent; int cost; };
        struct Node {
            Cell p;
            int cost, score;
            bool operator<(const Node& b) const {
                return score==b.score ? cost<b.cost : score>b.score;
            }
        };
        std::map<Cell,Visit> seen;
        std::priority_queue<Node> todo;
        seen.emplace(origin,Visit{origin,0});
        todo.push({origin,0,0});
        while (!todo.empty() && seen.size()<3072) {
            const Node node=todo.top();
            todo.pop();
            const Cell p=node.p;
            if (node.cost!=seen.at(p).cost) continue;
            if (target(w,p)) {
                for (Cell q=p; q!=origin; q=seen.at(q).parent) path_.push_back(q);
                if (path_.empty()) return false;
                path_.push_back(origin);
                std::reverse(path_.begin(),path_.end());
                next_=1;
                best_=1e9;
                stalled_=0;
                return true;
            }
            for (const Cell d : std::array<Cell,4>{{{1,0,0},{-1,0,0},{0,0,1},{0,0,-1}}}) {
                for (int rise : {0,1,-1}) {
                    const Cell q{p.x+d.x,p.y+rise,p.z+d.z};
                    if (!edge(w,p,q)) continue;
                    const int cost=node.cost+10+(rise==0 ? 0 : 6)+(water(w.block(q.x,q.y,q.z)) ? 5 : 0);
                    auto it=seen.find(q);
                    if (it==seen.end() || cost<it->second.cost) {
                        seen.insert_or_assign(q,Visit{p,cost});
                        todo.push({q,cost,cost+10*distance(q)+6*std::abs(q.y-floor_y)});
                    }
                    break;
                }
            }
        }
        return false;
    }
    void replan() {
        path_.clear();
        next_=0;
        wait_=10;
        ++replans_;
    }

public:
    // Null means keep waiting or following the path. The caller discards
    // this state on completion, manual takeover, disconnect or world change.
    const char* tick(mc::Controls& out, const mc::World& w, const mc::live::View& v) {
        if (++age_>2400 || v.health<=0 || v.mode==3 || replans_>6) return "blocked";
        if (!v.loaded) return nullptr;
        const Cell here{int(std::floor(v.x)),int(std::ceil(v.y-.001)),int(std::floor(v.z))};
        if (v.grounded && v.water && std::abs(v.y-floor_y)<.1 && target(w,here)) {
            if (++settled_>=6) return "arrived";
            return nullptr;
        }
        settled_=0;
        if (age_<12 || wait_) {
            if (wait_) --wait_;
            return nullptr;
        }
        if (next_>=path_.size()) {
            path_.clear();
            if (!v.grounded && !v.water) return nullptr;
            if (!plan(w,here)) {
                // Give delayed chunks time to arrive without searching each tick.
                wait_=30;
                if (age_>600) return "blocked";
                return nullptr;
            }
        }
        const Cell to=path_[next_];
        const double aim_y=height(to,surface(w,to));
        const double dx=to.x+.5-v.x, dz=to.z+.5-v.z;
        const double remaining=std::hypot(dx,dz);
        // During a step the feet may still be resting on the previous
        // slab. Recheck the planned edge, not a cell inferred mid-step.
        if (remaining>1.85 || std::abs(aim_y-v.y)>1.45 ||
            !target(w,path_.back()) || !edge(w,path_[next_-1],to)) {
            replan();
            return nullptr;
        }
        if (remaining<.24 && std::abs(v.y-aim_y)<.36) {
            ++next_;
            best_=1e9;
            stalled_=0;
            return nullptr;
        }
        if (remaining<best_-.04) { best_=remaining; stalled_=0; }
        else if (++stalled_>35) { replan(); return nullptr; }
        const double yaw=std::atan2(-dx,dz)*180.0/3.141592653589793;
        out.dx=int(std::lround(std::remainder(yaw-v.yaw,360.0)/.15));
        out.dy=int(std::lround(-v.pitch/.15));
        out.keys=1;
        if (aim_y>v.y+.55 && (v.grounded || v.water)) out.keys|=16;
        return nullptr;
    }
};
} // namespace astra
