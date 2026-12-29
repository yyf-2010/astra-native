#pragma once

#include "scene.hpp"
#include <algorithm>
#include <cmath>
#include <span>

namespace astra {
struct PrisonPoint {
    int x=0,y=0,z=0;
    unsigned flags=0;
};

// A borrowed, single-world recording. Only the owner advances to the next
// segment, and only after observing an actual server transfer.
class PrisonWalk {
    static constexpr unsigned ground=1, wet=2, jump=4, sprint=8, sneak=16, held=32;
    static constexpr unsigned none=2048;
    static constexpr double radius=double(.6f)*.5, eps=1e-7;
    using View=mc::live::View;
    struct XZ {
        double x=0,z=0;
        XZ operator+(XZ b) const { return {x+b.x,z+b.z}; }
        XZ operator-(XZ b) const { return {x-b.x,z-b.z}; }
        XZ operator*(double k) const { return {x*k,z*k}; }
        double dot(XZ b) const { return x*b.x+z*b.z; }
        double length() const { return std::sqrt(dot(*this)); }
        XZ unit() const { return *this*(1/std::max(length(),1e-8)); }
    };
    enum class State { walking, waiting, arrived, blocked };
    State state_=State::blocked;
    std::span<const PrisonPoint> path_;
    unsigned next_=0, last_=0, gate_=0, arm_=0;
    unsigned age_=0, stalled_=0, settling_=0, ready_=0, unloaded_=0;
    bool final_=false, seen_=false, standing_=false, falling_=false;
    double best_=1e9, drag_=0, previous_y_=0;
    XZ previous_{},spawn_{};

    XZ at(unsigned i) const { return {path_[i].x*.01,path_[i].z*.01}; }
    double y(unsigned i) const { return path_[i].y*.01; }
    unsigned flags(unsigned i) const { return path_[i].flags; }
    bool support(unsigned i) const { return flags(i)&(ground|wet); }
    bool corner(unsigned i) const {
        if (!i || i>=last_) return false;
        const XZ a=at(i)-at(i-1), b=at(i+1)-at(i);
        return a.length()>.04 && b.length()>.04 && a.dot(b)<.72*a.length()*b.length();
    }

    // A jump edge may have been sampled immediately before the impulse or
    // on its first airborne frame. A walk-off needs no jump at all.
    struct Flight {
        unsigned from=none, to=none;
        bool jump=false, open=false;
    } flight_;
    bool committed_=false;
    Flight find_flight(unsigned first) const {
        for (unsigned i=first;i<=last_;++i) {
            if (!support(i) && !(flags(i)&jump)) continue;
            bool edge=flags(i)&jump;
            if (!edge && (i==last_ || (support(i+1) && y(i)-y(i+1)<=.65))) continue;
            unsigned j=i;
            while (j<last_ && !support(j+1)) {
                ++j;
                // Holding jump across a landing can start another hop
                // without a new rising edge. Ignore late presses in a fall.
                if (j==i+1 && ((flags(i)&held) || (flags(j)&jump)) && y(j)>y(i)+.25)
                    edge=true;
            }
            if (j<last_) ++j;
            return {i,j,edge,!support(j) || i==j};
        }
        return {};
    }

    // Probe the entire 0.6-wide body, including neighboring collision
    // boxes which project outside their cell.
    struct Terrain {
        bool known=true, lava=false;
        double floor=-1e9, roof=1e9;
        bool safe() const { return known && !lava; }
    };
    static int cell(double n) { return int(std::floor(n)); }
    static Terrain probe(const mc::World& world,XZ p,double feet,double rise=.6) {
        Terrain t;
        const double x0=p.x-radius+eps, x1=p.x+radius-eps;
        const double z0=p.z-radius+eps, z1=p.z+radius-eps;
        for (int x=cell(x0-.25);x<=cell(x1+.25);++x)
            for (int z=cell(z0-.25);z<=cell(z1+.25);++z) {
                const bool inside=x+1>x0 && x<x1 && z+1>z0 && z<z1;
                for (int h=cell(feet-1.75);h<=cell(feet+3.25);++h) {
                    const auto state=world.block(x,h,z);
                    if (!state) continue;
                    if (state==UINT16_MAX) {
                        if (inside) t.known=false;
                        continue;
                    }
                    const auto b=mc::block_visual(state);
                    if (inside && b.material==mc::Material::Lava && h+1>feet-1+eps && h<feet+2.4)
                        t.lava=true;
                    for (unsigned k=0;k<b.count;++k) {
                        const auto& s=b.boxes[k];
                        if (x+s.x1/32.<=x0 || x+s.x0/32.>=x1 ||
                            z+s.z1/32.<=z0 || z+s.z0/32.>=z1) continue;
                        const double top=h+s.y1/32.;
                        if (top<=feet+rise+eps) t.floor=std::max(t.floor,top);
                        else t.roof=std::min(t.roof,h+s.y0/32.);
                    }
                }
            }
        return t;
    }
    static bool water(const mc::World& w,XZ p,double feet) {
        const int x=cell(p.x), h=cell(feet+eps), z=cell(p.z);
        auto fluid=[](uint16_t s) {
            return s!=UINT16_MAX && (mc::liquid(s) || mc::waterlogged(s)) &&
                   mc::block_visual(s).material!=mc::Material::Lava;
        };
        const auto state=w.block(x,h,z);
        if (!fluid(state)) return false;
        const int level=state>=86 && state<=93 ? state-86 : 0;
        return fluid(w.block(x,h+1,z)) || feet+eps<h+(8-level)/9.;
    }
    XZ stop_point(const mc::World& w) const {
        const XZ p=at(last_);
        if (!final_) return p;
        // A recorded position can be only a centimetre inside the pool.
        // Aim slightly inward, still within the arrival tolerance.
        auto inset=[](double v) { return std::clamp(v,cell(v)+.21,cell(v)+.79); };
        if (water(w,p,y(last_))) return {inset(p.x),inset(p.z)};
        // Player::in_water() also counts contact at the edge of either
        // foot. Only consider water actually touched by the recorded box.
        XZ best=p;
        double distance=.45;
        if (flags(last_)&wet) {
            for (int x=cell(p.x-radius);x<=cell(p.x+radius);++x)
                for (int z=cell(p.z-radius);z<=cell(p.z+radius);++z) {
                    XZ q{std::clamp(p.x,x+.10,x+.90),std::clamp(p.z,z+.10,z+.90)};
                    const double d=(q-p).length();
                    if (d<distance && water(w,q,y(last_))) { distance=d; best=q; }
                }
        }
        return best;
    }
    // Check below an exposed edge, too. Looking only at foot height misses
    // a lava pool below the recorded fall or the middle of a jump.
    static bool clear_below(const mc::World& w,XZ p,double feet) {
        for (int x=cell(p.x-radius+eps);x<=cell(p.x+radius-eps);++x)
            for (int z=cell(p.z-radius+eps);z<=cell(p.z+radius-eps);++z) {
                for (int h=cell(feet);h>=cell(feet)-12;--h) {
                    const auto s=w.block(x,h,z);
                    if (s==UINT16_MAX) return false;
                    if (!s) continue;
                    if (mc::block_visual(s).material==mc::Material::Lava) return false;
                    if (mc::solid(s)) break;
                }
            }
        return true;
    }
    // Validate the recorded corridor before sacrificing support. Long
    // plunges are rechecked as the player descends, never scanned per frame.
    bool launch_safe(const mc::World& w) const {
        const auto f=flight_;
        if (f.open && final_) return false;
        if (!f.open) {
            const Terrain land=probe(w,at(f.to),y(f.to));
            if (!land.safe() || land.roof<y(f.to)+1.5-eps) return false;
            if (std::abs(land.floor-y(f.to))>.35 &&
                !((flags(f.to)&wet) && !(flags(f.to)&ground) && water(w,at(f.to),y(f.to)))) return false;
        }
        for (unsigned i=f.from;i<=std::min(f.to,f.from+32);++i) {
            const auto t=probe(w,at(i),y(i),.01);
            if (!t.safe() || !clear_below(w,at(i),y(i))) return false;
            // Even if the launch itself fits, a low beam over the middle
            // of a jump can shorten the arc enough to miss the far ledge.
            if (f.jump && t.roof<y(i)+((flags(i)&sneak) ? 1.5 : 1.8)-.01) return false;
        }
        return true;
    }
    bool on_flight_path(XZ q) const {
        const unsigned first=std::max(flight_.from,next_>4 ? next_-4 : 0u);
        const unsigned last=std::min(flight_.to,next_+5);
        for (unsigned i=first;i<=last;++i) {
            XZ offset=q-at(i);
            if (i<last) {
                const auto d=at(i+1)-at(i);
                const double u=std::clamp(offset.dot(d)/std::max(d.dot(d),1e-9),0.,1.);
                offset=offset-d*u;
            }
            if (offset.length()<.48) return true;
        }
        return false;
    }
    // A correction may put us a few samples ahead, but cannot authorize
    // crossing a sharp corner or skipping a jump at the start of the leg.
    void join(XZ pos,double feet) {
        double best=1e9, length=0;
        for (unsigned i=0;i<=std::min(last_,12u);++i) {
            if (i) length+=(at(i)-at(i-1)).length();
            if (length>2.5) break;
            const auto delta=at(i)-pos;
            const double h=y(i)-feet;
            const double score=delta.dot(delta)+h*h;
            if (score<best-.01 || (score<=best && support(i) && !support(next_))) {
                best=score;
                next_=i;
            }
            if (corner(i) || i==flight_.from) break;
        }
    }
    // A short forward projection handles cm rounding, small spawn offsets
    // and corrections. Never search the whole track at a self-intersection.
    void advance(XZ p,double feet) {
        for (unsigned count=0;count<8 && next_<last_;++count) {
            if (!committed_ && next_==flight_.from) break;
            if (committed_ && next_==flight_.to) break;
            const XZ delta=p-at(next_), leg=at(next_+1)-at(next_);
            const double d=delta.length(), h=feet-y(next_);
            const bool flying=committed_ && next_<flight_.to;
            const bool turn=corner(next_);
            if (!flying && std::abs(h)>.65) break;
            // Ground contact, key changes and pauses can have identical
            // positions. Do not chase the first copy after passing it.
            const bool duplicate=leg.length()<.02 && std::abs(y(next_+1)-y(next_))<.02;
            bool reached=duplicate || d<=(turn ? .20 : .28);
            if (!reached && leg.length()>.04 && d<=(turn ? .45 : 1.65)) {
                const XZ direction=leg.unit();
                const double along=delta.dot(direction);
                reached=along>0 && (delta-direction*along).length()<(turn ? .26 : .36);
            }
            if (flying && y(next_+1)<y(next_)-.05 && h>.8) reached=false;
            if (flying && h<-.65 && y(next_+1)<y(next_) && d<1.2) reached=true;
            if (!reached) break;
            ++next_;
            best_=1e9;
        }
    }
    unsigned lookahead(XZ p,unsigned i,bool flying) const {
        while (i<last_ && i<next_+5 && (at(i)-p).length()<.85) {
            if (corner(i) || i==(flying ? flight_.to : flight_.from)) break;
            ++i;
        }
        return i;
    }
    bool can_move(const mc::World& w,const View& v,XZ pos,XZ travel,unsigned buttons,
                  bool flying,bool press,bool crouch) const {
        const int steps=std::max(1,int(std::ceil(travel.length()/.15)));
        for (int i=1;i<=steps;++i) {
            const XZ q=pos+travel*(double(i)/steps);
            const Terrain t=probe(w,q,v.y);
            if (!t.safe()) return false;
            const bool edge=t.floor<v.y-.61;
            if (edge && !clear_below(w,q,v.y)) return false;
            if (!v.grounded) continue;
            if (edge && !(flying && on_flight_path(q))) {
                if ((buttons&(wet|ground))!=wet || !water(w,q,v.y) || !water(w,q,v.y-1)) return false;
            }
            if (!press && t.roof<std::max(v.y,t.floor)+(crouch ? 1.5 : 1.8)-eps) return false;
        }
        return true;
    }
    const char* stop(State state=State::blocked) {
        state_=state;
        ready_=0;
        return state==State::arrived ? "arrived" : "blocked";
    }

public:
    // A passive spawn uses the same liquid surface and waterlogged-block
    // checks as the moving route, without invoking steering or jumping.
    static bool wet_feet(const mc::World& w,const View& v) {
        const XZ pos{v.x,v.z};
        return v.loaded && v.water && std::abs(v.x)<=3.2e7 && std::abs(v.z)<=3.2e7 &&
               std::abs(v.y)<=2e7 && probe(w,pos,v.y,0).safe() && water(w,pos,v.y);
    }

    // The caller owns the immutable points for the lifetime of this segment.
    void start(std::span<const PrisonPoint> points,bool final) {
        *this=PrisonWalk{};
        if (points.empty() || points.size()>none) return;
        path_=points;
        last_=unsigned(path_.size()-1);
        final_=final;
        for (unsigned i=0;i<=last_;++i) {
            if (flags(i)>63 || std::abs(y(i))>2e7) return;
            if (i && ((at(i)-at(i-1)).length()>4 || std::abs(y(i)-y(i-1))>12)) return;
        }
        gate_=last_;
        flight_=find_flight(0);
        // Only a terminal plunge, never an earlier hop, can authorize a
        // warp several samples before the end of the recording.
        for (auto f=flight_;f.from!=none;f=find_flight(std::max(f.from+1,f.to))) {
            if (f.open || (y(f.from)-y(f.to)>1.2 && last_-f.to<=3)) gate_=f.from;
            if (f.to==last_) break;
        }
        arm_=gate_;
        for (double length=0;arm_ && !corner(arm_);--arm_) {
            length+=(at(arm_)-at(arm_-1)).length();
            if (length>1.65) break;
        }
        state_=State::walking;
    }
    bool transfer_ready() const { return ready_!=0; }
    unsigned index() const { return next_; }

    const char* tick(mc::Controls& out,const mc::World& w,const View& v) {
        out={};
        if (state_==State::arrived || state_==State::blocked) return stop(state_);
        if (++age_>300+20*path_.size() || (ready_ && ++ready_>240) ||
            !(v.health>0) || v.mode==3) return stop();
        if (state_==State::waiting) return nullptr;
        if (!v.loaded) {
            settling_=0;
            return ++unloaded_>100 ? stop() : nullptr;
        }
        unloaded_=0;
        if (!(std::abs(v.x)<=3.2e7 && std::abs(v.z)<=3.2e7 && std::abs(v.y)<=2e7 &&
              std::isfinite(v.yaw) && std::abs(v.pitch)<=90)) return stop();
        const XZ pos{v.x,v.z};
        const XZ motion=seen_ ? pos-previous_ : XZ{};
        // A small position correction is not a velocity impulse.
        const XZ inertia=motion.length()>.7 ? XZ{} : motion*drag_;
        const double dy=seen_ ? v.y-previous_y_ : 0;
        const bool on=v.grounded || v.water;
        const bool left_ground=seen_ && standing_ && !on;
        if (!seen_) {
            if ((pos-at(0)).length()>4 || std::abs(v.y-y(0))>6) return stop();
            spawn_=pos;
            join(pos,v.y);
        }
        if (motion.length()>2.5 || std::abs(dy)>9) return stop();
        previous_=pos;
        previous_y_=v.y;
        drag_=v.swimming ? .9 : v.water ? .8 : v.grounded ? .546 : .91;
        seen_=true;
        standing_=on;
        if (on) falling_=false;
        if (committed_ && !flight_.open && on && next_>=flight_.to &&
            std::abs(v.y-y(flight_.to))<.6) {
            flight_=find_flight(flight_.to);
            committed_=false;
        }
        advance(pos,v.y);
        const double gap=(at(next_)-pos).length();
        const double level=std::abs(v.y-y(next_));
        if (gap>4 || (level>3.5 && !(committed_ && !on) && (on || level>6))) return stop();
        const double score=gap+.45*level;
        if (score<best_-.025) { best_=score; stalled_=0; }
        else if (++stalled_>100) return stop();

        const double remaining=(at(last_)-pos).length();
        const double gate_distance=(at(gate_)-pos).length();
        if (!final_ && !ready_ && next_>=arm_ && gate_distance<=1.65 &&
            std::abs(y(gate_)-v.y)<1.6 &&
            (!committed_ || flight_.from==gate_ || flight_.to==gate_) &&
            (!last_ || gate_distance<.55 || (next_ && (pos-spawn_).length()>.3)))
            ready_=1;
        if (!final_ && !last_) {
            if (!ready_) return nullptr;
            state_=State::waiting;
            return "wait_warp";
        }
        const Terrain here=probe(w,pos,v.y,0);
        if (!here.known) { settling_=0; return nullptr; }
        if (here.lava) return stop();
        bool event=left_ground && committed_ && !falling_ &&
                   (flight_.open || flight_.jump || y(flight_.from)-y(flight_.to)>.65);
        if (event) falling_=true;

        // Player::move decays horizontal velocity by .8 in water after input
        // is released. Six wet ticks on the way out of a pool are not a stop.
        const XZ rest=pos+inertia*5.;
        if (next_==last_ && final_ && remaining<.46 && level<.55 && v.water &&
            water(w,pos,v.y) && (rest-at(last_)).length()<.46 && water(w,rest,v.y)) {
            if (++settling_>=6) return stop(State::arrived);
            return nullptr;
        }
        settling_=0;
        if (!final_ && ready_ && next_==last_ && remaining<.43 &&
            (level<.55 || (flight_.open && v.y<y(last_))) &&
            (!flight_.open || !on || v.water) && !event) {
            state_=State::waiting;
            return "wait_warp";
        }

        const bool launch=!committed_ && next_==flight_.from &&
                          gap<(flight_.jump ? .15 : .33) && level<.62;
        const bool can_run=v.food>6 || v.mode==1;
        if (launch) {
            if (!on && !left_ground) return nullptr;
            if (flight_.jump && (flags(next_)&sprint) && !can_run) return stop();
            if (!launch_safe(w) || (flight_.jump && v.grounded && here.roof<v.y+2.25)) {
                if (v.grounded && !v.water && inertia.length()>.005) out.keys=32;
                return nullptr;
            }
        }
        const bool flying=committed_ || launch;
        if (!flying && !on && here.floor<v.y-.65) return nullptr;
        const bool press=launch && flight_.jump && on;
        const unsigned target=next_+unsigned(launch && next_<flight_.to);
        const unsigned aim=lookahead(pos,target,flying);
        const unsigned buttons=flags(press ? flight_.from : target);
        const bool finish=aim==last_ && !press;
        XZ delta=(finish ? stop_point(w) : at(aim))-pos;
        if (flying && !flight_.jump && v.grounded && !v.water && delta.length()<.3 &&
            (flight_.open || v.y>y(flight_.to)+.6) && (pos-at(flight_.from)).length()<.6) {
            // A mostly vertical descent can round several samples to the
            // same XZ. Continue along the last recorded approach off the lip.
            auto direction=at(aim)-at(flight_.from);
            if (direction.length()<.05 && flight_.from)
                direction=at(flight_.from)-at(flight_.from-1);
            if (direction.length()>.04) delta=direction.unit()*.5;
        }
        const bool tight=corner(aim) && delta.length()<.72;
        const bool crouch=(buttons&sneak) || (v.grounded && here.roof<v.y+1.8-eps) ||
                          (finish && on && !v.water && remaining<.76 && !flying && level<.45);
        const bool run=can_run && (buttons&sprint) && !crouch && !tight && (!finish || remaining>1.45);
        const bool jumping=press || ((buttons&held) && (!v.grounded || v.water));
        const double coast=v.water ? 5. : v.grounded ? 1.25 : 1.5;
        XZ desired=delta-inertia*coast;
        const bool brake=finish && on && (delta.length()<.055 ||
                                         (desired.dot(delta)<=0 && inertia.length()>.015));
        if (brake && !jumping) return event ? "falling" : nullptr;
        if (desired.length()<.03 || (desired.dot(delta)<0 && !finish)) desired=delta;
        const bool forward=desired.length()>.03;
        const double yaw=forward ? std::atan2(-desired.x,desired.z)*57.29577951308232 : v.yaw;
        const double turn=std::remainder(yaw-v.yaw,360.);
        out.dx=int(std::lround(std::clamp(turn,-55.,55.)/.15));
        out.dy=int(std::lround(std::clamp(-double(v.pitch),-12.,12.)/.15));
        if (std::abs(turn)>60 && on) return nullptr;
        // Check the intended step plus the distance traveled after releasing
        // forward. A blocked approach can still brake by sneaking on land.
        const double accel=(v.water || !v.grounded ? .0196 : .098)*(run ? 1.3 : 1.)*
                           (crouch ? .3 : 1.);
        const double angle=(v.yaw+out.dx*.15)/57.29577951308232;
        const XZ impulse=XZ{-std::sin(angle),std::cos(angle)}*
                         (forward ? accel+(press && run ? .2 : 0.) : 0.);
        const XZ travel=(inertia+impulse)*(v.water ? 5. : on && !press ? 2.21 : 1.4);
        if (!can_move(w,v,pos,travel,buttons,flying,press,crouch)) {
            if (v.grounded && !v.water && inertia.length()>.005) out.keys=32;
            return event ? "falling" : nullptr;
        }
        if (launch) {
            committed_=true;
            next_=target;
            best_=1e9;
            if (left_ground) event=falling_=true;
        }
        out.keys=(forward ? 1 : 0)|(jumping ? 16 : 0)|(crouch ? 32 : 0)|(run && forward ? 64 : 0);
        if (press && !falling_) event=falling_=true;
        return event ? "falling" : nullptr;
    }
};
} // namespace astra
