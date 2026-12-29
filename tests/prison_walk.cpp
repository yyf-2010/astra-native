#include "prison_walk.hpp"

#include <bit>
#include <cassert>
#include <cstdio>
#include <limits>
#include <string_view>
#include <vector>

namespace {
static_assert(sizeof(astra::PrisonWalk)<=256);
using Track=std::vector<astra::PrisonPoint>;
using Bytes=std::vector<uint8_t>;
using namespace std::string_view_literals;
constexpr double floor_y=-15.;

void put(Bytes& b,uint64_t value,int bytes) {
    for (int i=bytes-1;i>=0;--i) b.push_back(uint8_t(value>>(8*i)));
}
int cm(double x) { return int(std::lround(x*100)); }
astra::PrisonPoint point(double x,double z,double y=floor_y,unsigned f=1) {
    return {cm(x),cm(y),cm(z),f};
}
void line(Track& t,double x,double z,unsigned f=1,double y=floor_y) {
    const auto a=t.back();
    const double dx=x-.01*a.x, dz=z-.01*a.z;
    const int n=std::max(1,int(std::ceil(std::hypot(dx,dz)*2)));
    for (int i=1;i<=n;++i)
        t.push_back(point(.01*a.x+dx*i/n,.01*a.z+dz*i/n,.01*a.y+(y-.01*a.y)*i/n,f));
}

// All chunks, blocks, spawns and inputs here are synthetic. The normal
// Player::tick handles movement, step climbing, inertia and liquid detection.
struct Arena {
    mc::World world;
    mc::Player player;
    mc::PlayReply sink{nullptr,[](void*,const uint8_t*,size_t){return true;}};
    astra::PrisonWalk walk;
    mc::Controls last;
    unsigned ticks=0, falls=0, wet_ticks=0;
    uint16_t pressed=0;
    double low=1e6, high=-1e6;
    explicit Arena(bool adjacent=true) {
        assert(world.init(-32,32,3));
        world.center(0,0);
        chunk(0,0);
        if (adjacent) {
            chunk(1,0);
            chunk(0,1);
            chunk(1,1);
        }
    }
    void chunk(int x,int z) {
        Bytes b{0x2c};
        put(b,x,4); put(b,z,4);
        b.insert(b.end(),{0,12});
        b.resize(b.size()+19);
        assert(world.ingest(b.data(),b.size()));
    }
    void block(int x,int y,int z,unsigned state=1) {
        Bytes b{8};
        put(b,(uint64_t(x)<<38)|((uint64_t(z)&0x3ffffff)<<12)|(y&4095),8);
        for (unsigned n=state;;n>>=7) {
            b.push_back(uint8_t((n&127)|(n>=128 ? 128 : 0)));
            if (n<128) break;
        }
        assert(world.ingest(b.data(),b.size()) && world.block(x,y,z)==state);
    }
    void floor(int x0,int x1,int z0=7,int z1=9,int y=-16) {
        for (int x=x0;x<=x1;++x)
            for (int z=z0;z<=z1;++z) block(x,y,z);
    }
    void spawn(double x=5.5,double z=8.5,double y=floor_y,float yaw=-90) {
        player.reset(0,1);
        Bytes b{0x46,1};
        for (double value:{x,y,z,0.,0.,0.}) put(b,std::bit_cast<uint64_t>(value),8);
        put(b,std::bit_cast<uint32_t>(yaw),4); put(b,0,8);
        assert(player.ingest(b.data(),b.size(),sink));
        assert(player.tick(world,{},sink));
    }
    mc::live::View view() const {
        mc::live::View v;
        v.x=player.x; v.y=player.y; v.z=player.z;
        v.yaw=player.yaw; v.pitch=player.pitch;
        v.grounded=player.grounded; v.water=player.in_water();
        v.swimming=player.swimming(); v.loaded=true;
        return v;
    }
    std::string_view step() {
        const auto v=view();
        const char* state=walk.tick(last,world,v);
        const auto event=state ? std::string_view(state) : ""sv;
        if (event=="falling") ++falls;
        if (v.water) ++wet_ticks; else wet_ticks=0;
        assert(!(last.keys&~(1|16|32|64)) && last.slot==-1 && !last.only_air);
        assert(std::abs(last.dx)<=367 && std::abs(last.dy)<=80);
        if (event=="blocked" || event=="arrived" || event=="wait_warp")
            assert(!last.keys && !last.dx && !last.dy);
        pressed|=last.keys;
        assert(player.tick(world,last,sink));
        low=std::min(low,player.y);
        high=std::max(high,player.y);
        ++ticks;
        return event;
    }
    void expect(std::string_view expected) {
        std::string_view event;
        for (unsigned i=0;i<1200;++i) {
            event=step();
            if (!event.empty() && event!="falling") break;
        }
        if (event!=expected)
            std::fprintf(stderr,"wanted %.*s, got %.*s at %.3f %.3f %.3f, index %u tick %u\n",
                int(expected.size()),expected.data(),int(event.size()),event.data(),
                player.x,player.y,player.z,walk.index(),ticks);
        assert(event==expected);
        if (event=="arrived") {
            assert(wet_ticks>=6 && !walk.transfer_ready());
            for (int i=0;i<25;++i) assert(player.tick(world,{},sink));
            assert(player.in_water());
        }
    }

    // Record before movement, just as the input hook does. Preserve the
    // last supported point, both ends of a jump and the first wet frame.
    Track record(int jump_tick,bool sprint,bool drop,int hold=1) {
        Track path;
        for (int i=0;i<160;++i) {
            const bool down=jump_tick>=0 && jump_tick<=i && i<jump_tick+hold;
            const unsigned f=unsigned(player.grounded)|(player.in_water() ? 2 : 0)|
                             (i==jump_tick ? 4 : 0)|(sprint ? 8 : 0)|(down ? 32 : 0);
            auto p=point(player.x,player.z,player.y,f);
            const bool end=drop ? player.y<floor_y-3 : player.x>=20.45;
            if (path.empty() || end || f!=path.back().flags || i%2==0 ||
                std::abs(p.y-path.back().y)>=25) path.push_back(p);
            if (end) return path;
            mc::Controls input;
            input.keys=1|(down ? 16 : 0)|(sprint ? 64 : 0);
            assert(player.tick(world,input,sink));
        }
        assert(false);
        return {};
    }
};

void flat_water() {
    for (double offset:{0.,-.8,1.1}) {
        Arena a;
        a.floor(2,24,5,11);
        a.block(11,-15,8,86); // passing water is not the destination
        a.block(20,-15,8,86);
        Track t{point(5.5,8.5)};
        line(t,9.5,8.5,9);
        line(t,16.5,8.5);
        line(t,18,8.5,17);
        line(t,20.5,8.5,3);
        a.spawn(5.5+offset,8.5-offset,floor_y,117);
        a.walk.start(t,true);
        a.expect("arrived");
        assert(a.player.x>=20 && a.player.x<21 && a.ticks<180);
        assert((a.pressed&64) && (a.pressed&32) && !(a.pressed&16));
        assert(!a.falls && a.step()=="arrived");
    }
    for (double x:{20.01,20.99}) {
        Arena a;
        a.floor(3,23);
        a.block(20,-15,8,86);
        Track t{point(5.5,8.5)};
        line(t,x,8.5,9);
        t.back().flags=3;
        t.insert(t.end(),2,t.back());
        a.spawn();
        a.walk.start(t,true);
        a.expect("arrived");
        // The body can still overlap water after its center drifts out.
        assert(a.player.x>=20 && a.player.x<21);
    }
}

void corners() {
    Arena a;
    a.floor(4,13,8,8);
    a.floor(13,13,8,16);
    a.floor(4,13,16,16);
    a.block(5,-15,16,86);
    Track t{point(5.5,8.5)};
    line(t,13.5,8.5,9);
    line(t,13.5,16.5,9);
    line(t,5.5,16.5);
    a.spawn();
    a.walk.start(t,true);
    a.expect("arrived");
    assert(a.low>=floor_y-.001 && !a.falls && !(a.pressed&16));
}

void transfer(bool jump,bool sprint) {
    Arena a;
    a.floor(3,13,6,10);
    a.spawn();
    Track t=a.record(jump ? (sprint ? 28 : 36) : -1,sprint,true,jump ? 8 : 1);
    a.spawn(5.2,8.93,floor_y,70);
    a.walk.start(t,false);
    assert(!a.walk.transfer_ready());
    bool early=false,waiting=false;
    unsigned jump_frames=0;
    for (int i=0;i<150;++i) {
        auto s=a.step();
        if (a.last.keys&16) ++jump_frames;
        if (a.player.x<10) assert(!a.walk.transfer_ready());
        if (a.walk.transfer_ready() && a.player.y>=floor_y-.25) early=true;
        if (s=="wait_warp") { waiting=true; break; }
        assert(s.empty() || s=="falling");
    }
    assert(early && waiting && a.walk.transfer_ready() && a.falls==1);
    assert(jump ? jump_frames>1 : !jump_frames);
    assert(a.player.y<floor_y-2 && a.walk.index()==t.size()-1);
    assert(a.step().empty() && !a.last.keys && a.walk.transfer_ready());
    // A real transfer is the caller's signal to replace the segment.
    a.floor(19,25,6,10);
    a.block(23,-15,8,86);
    a.spawn(20.5);
    const Track one{point(20.5,8.5)};
    a.walk.start(one,false);
    assert(a.step()=="wait_warp" && a.walk.transfer_ready() && !a.last.keys);
    Track final=one;
    line(final,23.5,8.5);
    a.walk.start(final,true);
    assert(!a.walk.transfer_ready());
    a.expect("arrived");
}

void crossing() {
    // The first eastbound pass crosses the eventual portal on the way to
    // two mandatory turns. Euclidean nearest-point search would skip them.
    Arena a;
    a.floor(2,24,4,19);
    Track t{point(5.5,8.5)};
    line(t,18.5,8.5,9);
    line(t,18.5,16.5,9);
    line(t,12.5,16.5,9);
    line(t,12.5,8.5,9);
    a.spawn();
    a.walk.start(t,false);
    bool crossed=false;
    while (a.player.z<15.5 && a.ticks<140) {
        assert(a.step().empty());
        if (a.player.x>12 && a.player.x<13) crossed=true;
        assert(!a.walk.transfer_ready());
    }
    assert(crossed && a.player.z>=15.5);
    a.expect("wait_warp");
    assert(a.walk.transfer_ready() && a.walk.index()==t.size()-1);
}

void ordinary_jump() {
    Arena a;
    a.floor(3,11);
    a.floor(13,23);
    a.block(20,-15,8,86);
    a.spawn();
    const Track path=a.record(27,false,false,6);
    a.spawn(5.72,8.26);
    a.walk.start(path,true);
    a.expect("arrived");
    assert(a.high>floor_y+1 && a.low>=floor_y-.01 && a.falls==1);
    for (bool sprint:{false,true}) {
        Arena b;
        b.floor(2,24);
        b.block(20,-15,8,86);
        b.spawn();
        const Track held=b.record(9,sprint,false,29);
        b.spawn(5.1,8.75);
        b.walk.start(held,true);
        b.expect("arrived");
        assert(b.falls>=2);
    }
}
void stairs() {
    Arena a;
    a.floor(3,8);
    for (int i=0;i<6;++i) a.block(9+i,-15+i/2,8,i%2 ? 13225 : 13227);
    a.floor(15,23,7,9,-13);
    a.block(20,-12,8,86);
    a.spawn();
    const Track path=a.record(-1,false,false);
    a.spawn(5.2,8.62);
    a.walk.start(path,true);
    a.expect("arrived");
    assert(!(a.pressed&16) && std::abs(a.player.y+12)<.01);
    for (bool up:{false,true}) {
        Arena b;
        b.floor(2,8);
        for (int k=0;k<4;++k)
            for (int z=7;z<=9;++z) b.block(9+k,up ? -15+k : -16-k,z,up ? 3777 : 3757);
        b.floor(13,24,7,9,up ? -12 : -20);
        b.block(20,up ? -11 : -19,8,86);
        b.spawn();
        const Track t=b.record(-1,false,false);
        b.spawn(5.1,8.8);
        b.walk.start(t,true);
        b.expect("arrived");
        assert(!(b.pressed&16) && std::abs(b.player.y-(up ? -11 : -19))<.01);
    }
}

void blocked_routes() {
    for (int hazard=0;hazard<6;++hazard) {
        Arena a(hazard!=4);
        a.floor(3,hazard==4 ? 15 : 24);
        if (hazard!=4) a.block(20,-15,8,86);
        for (int z=7;z<=9;++z) {
            if (!hazard) a.block(12,-16,z,0);
            if (hazard==1) a.block(12,-15,z,102);
            if (hazard==2) a.block(12,-15,z,1);
            if (hazard==3) a.block(12,-14,z,1);
            if (hazard==5) a.block(12,-15,z,6766); // three boxes in a cross
        }
        Track t{point(5.5,8.5)};
        line(t,20.5,8.5,9);
        a.spawn();
        a.walk.start(t,true);
        a.expect("blocked");
        assert(!a.last.keys && a.low>=floor_y-.001 && !(a.pressed&16));
        assert(a.player.x<(hazard==4 ? 15.71 : 12.31));
        assert(!a.walk.transfer_ready());
    }
}

void changed_terrain() {
    for (int hazard:{0,1,2,3}) {
        Arena a;
        const bool drop=hazard==0;
        a.floor(3,drop ? 13 : 11);
        if (!drop) { a.floor(13,24); a.block(20,-15,8,86); }
        a.spawn();
        const auto t=a.record(drop ? -1 : 27,false,drop);
        if (drop) a.block(14,-23,8,102);         // lava far below the lip
        if (hazard==1) a.block(13,-16,8,0);    // broken landing
        if (hazard==2) a.block(12,-16,8,102);  // lava in jump gap
        if (hazard==3) a.block(11,-13,8);      // insufficient headroom
        a.spawn();
        a.walk.start(t,!drop);
        a.expect("blocked");
        assert(a.low>=floor_y-.001 && !a.falls && !(a.pressed&16));
    }
    // A delayed column can become usable without abandoning this route.
    Arena a(false);
    a.floor(3,15);
    Track t{point(5.5,8.5)};
    line(t,20.5,8.5,9);
    a.spawn();
    a.walk.start(t,true);
    for (int i=0;i<60;++i) assert(a.step().empty());
    assert(a.player.x<15.71);
    a.chunk(1,0);
    a.floor(16,24);
    a.block(20,-15,8,86);
    a.expect("arrived");
}

void corrections() {
    Arena a;
    a.floor(2,24,5,11);
    a.block(20,-15,8,86);
    Track t;
    for (int k=0;k<=10;++k) t.push_back(point(5.5,8.5,-10-.5*k,0));
    t.push_back(point(5.5,8.5));
    line(t,20.5,8.5);
    a.spawn(5.02,7.68,floor_y,137); // already landed when the owner starts
    a.walk.start(t,true);
    for (int n=0;n<22;++n) assert(a.step().empty());
    a.spawn(a.player.x+.45,8.85);
    a.expect("arrived");
    a.spawn();
    t.erase(t.begin(),t.begin()+11);
    a.walk.start(t,false);
    assert(a.step().empty() && !a.walk.transfer_ready());
    a.spawn(20.5);  // unexpected warp to the route end must not skip the leg
    assert(a.step()=="blocked" && !a.walk.transfer_ready());
}
void feedback() {
    Arena a;
    a.floor(3,12);
    a.block(5,-15,8,86);
    a.spawn();
    Track t{point(5.5,8.5,floor_y,3)};
    a.walk.start(t,true);
    for (int i=0;i<5;++i) assert(a.step().empty());
    a.block(5,-15,8,0);
    assert(a.step().empty()); // stale water flag must not suffice
    a.block(5,-15,8,86);
    assert(a.step().empty());
    for (int i=0;i<5;++i) assert(a.step().empty());
    assert(a.step()=="arrived");
    a.walk.start(t,false);
    assert(a.step()=="wait_warp" && a.walk.transfer_ready());
    a.expect("blocked");
    assert(!a.walk.transfer_ready());
    a.walk.start({},true);
    assert(a.step()=="blocked");
    Track long_path(2049,t[0]);
    a.walk.start(long_path,true);
    assert(a.step()=="blocked");
    a.walk.start(t,true);
    auto v=a.view();
    v.x=std::numeric_limits<double>::quiet_NaN();
    assert(a.walk.tick(a.last,a.world,v)=="blocked"sv);
    for (int why:{0,1,2}) {
        a.walk.start(t,true);
        v=a.view();
        if (why==0) v.mode=3;
        if (why==1) v.health=0;
        if (why==2) v.z+=20;
        assert(a.walk.tick(a.last,a.world,v)=="blocked"sv && !a.last.keys);
    }
    a.walk.start(t,true);
    v=a.view();
    v.loaded=false;
    for (int i=0;i<100;++i) assert(!a.walk.tick(a.last,a.world,v) && !a.last.keys);
    assert(a.walk.tick(a.last,a.world,v)=="blocked"sv);
    long_path.pop_back();
    a.walk.start(long_path,true);
    a.expect("arrived");
    assert(a.walk.index()==2047);
}
} // namespace

int main() {
    flat_water();
    corners();
    crossing();
    transfer(false,false);
    transfer(false,true);
    transfer(true,false);
    transfer(true,true);
    ordinary_jump();
    stairs();
    blocked_routes();
    changed_terrain();
    corrections();
    feedback();
    std::puts("PASS prison walk with synthetic terrain and real player physics");
}
