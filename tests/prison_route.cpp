#include "prison_route.hpp"
#include <cassert>
#include <cstdio>
#include <string_view>
#include <vector>

// Synthetic cells and positions. Never read a running account's route.
namespace {
using Bytes=std::vector<uint8_t>;
using namespace std::string_view_literals;
using mc::live::Actions;
using astra::PrisonMenu;
using astra::PrisonPoint;

void word(Bytes& b,uint64_t value,unsigned bytes=4) {
    for (unsigned i=0;i<bytes;++i) b.push_back(uint8_t(value>>(8*i)));
}
void checksum(Bytes& b) { word(b,::crc32(0,b.data(),uInt(b.size()))); }
bool read_plan(astra::PrisonRoute& r,const Bytes& b) {
    FILE* file=std::tmpfile();
    assert(file);
    assert(std::fwrite(b.data(),1,b.size(),file)==b.size());
    assert(!std::fflush(file));
    const bool accepted=r.load(fileno(file));
    std::fclose(file);
    return accepted;
}
void ingest(mc::Inventory& inv,const Bytes& b) {
    assert(inv.ingest(b.data(),b.size()) && inv.status()==mc::Inventory::Status::applied);
}
void point(Bytes& b,int x,unsigned flags=1,int y=-1500) {
    word(b,x); word(b,y); word(b,850); word(b,flags);
}
void open(mc::Inventory& inv,int window,int slot=4,int item=40) {
    inv.reset();
    ingest(inv,{0x39,uint8_t(window),0,10,0});
    ingest(inv,{0x14,uint8_t(window),1,0,uint8_t(slot),1,uint8_t(item),0,0});
}
PrisonMenu selection(const mc::Inventory& inv,int slot) {
    PrisonMenu m;
    assert(astra::prison_menu(inv,slot,1,m));
    return m;
}
Bytes header(const std::vector<PrisonMenu>& menus,unsigned legs,int selector=1034) {
    Bytes b{'A','P','W','1'};
    word(b,selector); word(b,menus.size()); word(b,legs);
    for (const auto& m:menus) {
        word(b,m.size); word(b,m.slot); word(b,m.button);
        word(b,m.item); word(b,m.occupied,8); word(b,m.tag,8);
    }
    return b;
}
Bytes plan(const std::vector<PrisonMenu>& menus,bool transit=false) {
    auto b=header(menus,transit ? 4 : 2);
    if (transit) { word(b,1); point(b,3250); }
    word(b,6);
    for (int x:{350,400,450,500,550}) point(b,x);
    point(b,605,0,-1580);
    if (transit) { word(b,1); point(b,1650); }
    word(b,5);
    point(b,1050); point(b,1100);
    for (int i=0;i<3;++i) point(b,1150,3);
    checksum(b);
    return b;
}

Bytes direct(const std::vector<PrisonPoint>& points,bool book=false) {
    mc::Inventory inv;
    open(inv,1);
    auto b=header(std::vector<PrisonMenu>(book ? 2 : 1,selection(inv,4)),1,book ? 1029 : 1034);
    word(b,points.size());
    for (const auto& p:points) {
        word(b,p.x); word(b,p.y); word(b,p.z); word(b,p.flags);
    }
    checksum(b);
    return b;
}
Bytes route(bool twice=false,bool transit=false) {
    mc::Inventory inv;
    open(inv,1);
    return plan(std::vector<PrisonMenu>(twice ? 2 : 1,selection(inv,4)),transit);
}

struct Simulation {
    astra::PrisonRoute r;
    mc::Inventory inv;
    mc::World world;
    mc::live::View v;
    uint64_t epoch=1,warp=1;
    bool clicked=false, moved=false;

    explicit Simulation(bool twice=false,bool transit=false) : Simulation(route(twice,transit)) {}
    void terrain(int min_y) {
        assert(world.init(min_y,32,3));
        world.center(0,0);
        Bytes chunk{0x2c};
        chunk.resize(10); chunk.push_back(12); chunk.resize(30);
        assert(world.ingest(chunk.data(),chunk.size()));
    }
    explicit Simulation(const Bytes& raw) {
        terrain(-32);
        for (int x=2;x<14;++x) {
            for (int z=7;z<10;++z) block(x,-16,z,1);
        }
        block(11,-15,8,86);
        assert(read_plan(r,raw));
        assert(r.start() && r.selecting());
        const bool book=raw[4]==uint8_t(1029);
        assert(r.accepts(1034)!=book && r.accepts(1030) && r.accepts(1029)==book);
        r.opened();
        assert(r.active() && !r.start());
        open(inv,1);
        v.loaded=v.grounded=true;
        v.x=v.z=8.5;
        v.y=-15;
    }
    void block(int x,int y,int z,int state) {
        Bytes b{8};
        const uint64_t pos=(uint64_t(x)<<38)|(uint64_t(z)<<12)|(y&4095);
        for (int i=7;i>=0;--i) b.push_back(uint8_t(pos>>(8*i)));
        for (int n=state;;n>>=7) {
            b.push_back(uint8_t((n&127)|(n>=128 ? 128 : 0)));
            if (n<128) break;
        }
        assert(world.ingest(b.data(),b.size()) && world.block(x,y,z)==state);
    }
    std::string_view step(bool accept=true,int expected_slot=4) {
        Actions a;
        const char* status=r.tick(a,inv,world,v,!inv.menu_open(),epoch,warp);
        clicked=a.click>=0;
        moved=a.controls.keys || a.controls.dx || a.controls.dy || a.controls.slot!=-1 ||
              a.controls.only_air || a.menu || a.map || a.camera;
        if (clicked) {
            a.clicked_slot=inv.slot_at(a.mouse_x,a.mouse_y,false);
            assert(a.click==1 && a.clicked_slot==expected_slot);
            a.clicked_item=inv.slot(a.clicked_slot).id;
            a.click_sent=accept;
        }
        const char* after=r.result(a);
        assert(!status || !after);
        return status ? status : after ? after : "";
    }
    void idle(int n) {
        while (n--) assert(step().empty() && !clicked);
    }
    void passive(int ticks,std::string_view event={}) {
        for (int i=1;i<=ticks;++i) assert(step()==(i==ticks ? event : ""sv) && !moved && !clicked);
    }
    void pick(int slot=4) {
        idle(7);
        assert(step(true,slot)=="prison_transfer" && clicked);
        inv.reset();
    }
};
void validity() {
    astra::PrisonRoute r;
    assert(!r.start() && !r.load(-1));
    const auto raw=route();
    assert(read_plan(r,raw));
    for (unsigned i:{0,4,8,12,16,20,24,28,32,48,52,56,64,72}) {
        auto data=raw;
        data[i]^=0xff;
        assert(!read_plan(r,data) && !r.start());
        data.resize(data.size()-4);
        if (i==28 || i==52 || i==56 || i==72) data[i+3]=0x7f;
        checksum(data);
        assert(!read_plan(r,data));
    }
    auto data=raw;
    data.resize(data.size()-4);
    word(data,1);
    checksum(data);
    assert(!read_plan(r,data));
    for (size_t i=0;i<raw.size();++i) assert(!read_plan(r,Bytes(raw.begin(),raw.begin()+i)));
}
void menus() {
    Simulation wrong;
    open(wrong.inv,1,4,41);
    wrong.idle(400);
    assert(wrong.step()=="blocked" && !wrong.clicked && !wrong.r.active());
    Simulation wrong_neighbour;
    ingest(wrong_neighbour.inv,{0x14,1,2,0,3,1,55,0,0});
    wrong_neighbour.idle(24);
    wrong_neighbour.r.cancel();
    assert(!wrong_neighbour.r.active());
    wrong_neighbour.idle(10);
    Simulation failed;
    failed.idle(7);
    assert(failed.step(false)=="blocked");
    Simulation nested(true);
    nested.idle(7);
    assert(nested.step().empty() && nested.clicked);
    nested.idle(15);
    ingest(nested.inv,{0x14,1,2,0,4,7,40,0,0});
    nested.idle(10); // A state and count change cannot authorize a repeated click.
    open(nested.inv,2);
    nested.pick();
    nested.idle(900);
    assert(nested.step()=="blocked");
    Simulation counting;
    for (unsigned char n=1; n<=8; ++n) {
        ingest(counting.inv,{0x14,1,n,0,4,n,40,0,0});
        if (n<8) counting.idle(1);
        else assert(counting.step()=="prison_transfer" && counting.clicked);
    }
}
void menu_progression() {
    // Two intended slots already match on the first page. Only the model
    // in the previous slot changes when the proxy advances in place.
    auto icon=[](mc::Inventory& inv,uint8_t slot,uint8_t model,uint8_t count=1,uint8_t state=1) {
        ingest(inv,{0x14,uint8_t(inv.menu_id()),state,0,slot,count,40,1,0,10,1,model});
    };
    auto page=[&](mc::Inventory& inv,int window) {
        open(inv,window);
        icon(inv,4,'a');
        icon(inv,5,'a');
    };
    mc::Inventory inv;
    page(inv,1);
    const auto first=selection(inv,4), second=selection(inv,5);
    const auto raw=plan({first,second});
    Simulation s(plan({first,second,second}));
    page(s.inv,1);
    s.idle(7);
    assert(s.step().empty() && s.clicked);
    s.idle(16);
    for (uint8_t n=2;n<=17;++n) {
        icon(s.inv,5,'a',n,n);
        s.idle(1);
    }
    // A partial update that reverts cannot unlock the old page.
    icon(s.inv,4,'b');
    s.idle(7);
    icon(s.inv,4,'a');
    s.idle(10);
    icon(s.inv,4,'b');
    s.idle(7);
    assert(s.step(true,5).empty() && s.clicked);
    // Compare against the most recent click, even when revisiting page one.
    s.idle(12);
    icon(s.inv,4,'a');
    s.pick(5);

    Simulation reopened(raw);
    page(reopened.inv,1);
    reopened.idle(7);
    assert(reopened.step().empty() && reopened.clicked);
    page(reopened.inv,2);
    reopened.pick(5);

    Simulation unchanged(raw);
    page(unchanged.inv,1);
    unchanged.idle(7);
    assert(unchanged.step().empty() && unchanged.clicked);
    unchanged.idle(400);
    assert(unchanged.step()=="blocked" && !unchanged.clicked && !unchanged.r.active());
}
void direct_spawn() {
    const PrisonPoint wet{1150,9450,850,3}, dry{1150,9450,850,0};
    astra::PrisonRoute r;
    assert(read_plan(r,direct({{1171,9400,878,0},wet,wet,wet}))); // 35 cm, 50 cm inclusive
    assert(!read_plan(r,direct({{1172,9400,878,0},wet,wet,wet})));
    assert(!read_plan(r,direct({{1150,9501,850,2},wet,wet,wet})));
    assert(!read_plan(r,direct({dry,wet,wet})));
    assert(!read_plan(r,direct({wet,dry,wet,wet,wet})));
    assert(!read_plan(r,direct({{1050,9450,850,1},dry,wet,wet,wet})));
    assert(!read_plan(r,direct({wet,wet,dry})));

    // Book, two confirmed pages, a dry loading sample and three wet ones.
    Simulation s(direct({dry,wet,wet,wet},true));
    s.idle(7);
    assert(s.step().empty() && s.clicked);
    open(s.inv,2);
    ++s.epoch;
    s.pick();
    s.terrain(80);
    constexpr int slab=13226;
    assert(mc::waterlogged(slab) && mc::block_height(slab)==.5f);
    s.block(11,94,8,slab);
    s.v.x=11.5; s.v.y=94.50; s.v.grounded=false; s.v.water=true;
    s.passive(12); // No transfer since the final click.
    ++s.epoch;
    s.v.loaded=false;
    s.passive(8);
    s.v.loaded=true;
    open(s.inv,3);
    s.passive(8);
    s.inv.reset();
    s.passive(1,"prison_water");
    s.passive(4);
    s.block(11,94,8,slab+1); // A stale wet flag on a dry slab cannot complete the route.
    s.passive(8);
    s.block(11,94,8,slab);
    for (int i=0;i<5;++i) {
        s.v.y=94.50+.02*i;
        s.passive(1);
    }
    s.passive(1,"arrived");
    assert(!s.r.active());
}
void direct_transfer() {
    const PrisonPoint p{1150,-1500,850,2};
    const auto raw=direct({p,p,p});
    Simulation warp(raw);
    warp.pick();
    ++warp.warp;
    warp.v.x=11.5;
    warp.v.water=true;
    warp.v.grounded=false;
    warp.passive(1,"prison_water");
    warp.passive(4);
    warp.v.water=false;
    warp.passive(2);
    warp.v.water=true;
    warp.passive(6,"arrived");

    Simulation correction(raw);
    correction.pick();
    ++correction.warp;
    correction.v.x+=.04;
    correction.passive(1);
    correction.v.x=11.5;
    correction.v.water=true;
    correction.passive(900,"blocked");

    Simulation far(raw);
    far.pick();
    ++far.epoch;
    far.block(8,-15,8,86);
    far.v.water=true;
    far.passive(1,"prison_water");
    far.passive(5,"prison_spawn_water");
    assert(!far.r.active());
    far.passive(10);

    // Only two cm apart, both in the same water block, but opposite sides
    // of the recorded radius. Never pool the two arrival classifications.
    Simulation edge(raw);
    edge.pick();
    ++edge.epoch;
    edge.v.water=true;
    edge.v.x=11.84;
    edge.passive(1,"prison_water");
    for (int i=0;i<12;++i) {
        edge.v.x=i%2 ? 11.84 : 11.86;
        edge.passive(1);
    }
    edge.v.x=11.86;
    edge.passive(6,"prison_spawn_water");

    Simulation other(raw);
    other.pick();
    ++other.epoch;
    other.passive(901,"blocked"); // A dry logout elsewhere cannot start a walk.

    Simulation dry(raw);
    dry.pick();
    ++dry.epoch;
    dry.v.x=11.5;
    dry.block(11,-15,8,0);
    dry.passive(901,"blocked");

    Simulation dead(raw);
    dead.pick();
    ++dead.epoch;
    dead.v.x=11.5;
    dead.v.water=true;
    dead.v.health=0;
    dead.passive(1,"blocked");
}
void rapid_chain() {
    Simulation s(false,true);
    s.pick();
    s.v.x=32.5;
    s.idle(4);
    ++s.epoch;
    assert(s.step()=="prison_warp" && !s.moved && !s.clicked);
    ++s.warp; s.v.x=3.5;
    assert(s.step()=="prison_transfer" && !s.moved);
    s.idle(4);
    assert(s.step()=="prison_walk");
    for (double x:{3.5,4.,4.5,5.,5.5}) {
        s.v.x=x;
        assert(s.step()!="blocked");
    }
    ++s.warp; s.v.x=16.5;
    assert(s.step()=="prison_warp" && !s.moved && !s.clicked);
    ++s.epoch; s.v.x=10.5;
    assert(s.step()=="prison_transfer" && !s.moved);
    s.idle(4);
    assert(s.step()=="prison_water");
    Simulation wrong(false,true);
    wrong.pick();
    ++wrong.epoch; wrong.v.x=10.5;
    wrong.idle(900);
    assert(wrong.step()=="blocked" && !wrong.moved && !wrong.clicked);
}
void transfers() {
    Simulation s;
    s.pick();
    s.v.x=3.5;
    s.idle(6); // Position alone is not permission to advance.
    ++s.epoch;
    s.idle(4);
    assert(s.step()=="prison_walk");
    assert(s.step().empty());
    ++s.warp; s.v.x+=.04;
    assert(s.step().empty()); // A small correction is not the portal.
    for (double x:{4.,4.5,5.,5.5}) {
        s.v.x=x;
        assert(s.step()!="blocked");
    }
    ++s.warp;
    s.v.x=10.5;
    assert(s.step()=="prison_transfer");
    s.idle(4);
    assert(s.step()=="prison_water");
    assert(s.step().empty());
    s.v.x=11;
    assert(s.step().empty());
    s.v.x=11.5;
    s.idle(7);
    s.v.water=true;
    s.idle(5);
    assert(s.step()=="arrived" && !s.r.active());
    Simulation early;
    early.pick();
    ++early.epoch;
    early.v.x=3.5;
    early.idle(4);
    assert(early.step()=="prison_walk");
    ++early.epoch;
    early.v.x=10.5;
    assert(early.step()=="blocked");
}
} // namespace

int main() {
    validity();
    menus();
    menu_progression();
    direct_spawn();
    direct_transfer();
    rapid_chain();
    transfers();
}
