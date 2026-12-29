#include "prison_trace.hpp"
#include <cassert>
#include <limits>
#include <string>
#include <vector>

namespace {
using astra::PrisonMenu;
using astra::prison_menu;
using mc::live::Actions;
using Bytes=std::vector<uint8_t>;

// Synthetic input for the actual Inventory, including its normal pickup prediction.
void feed(mc::Inventory& inv, const Bytes& b) {
    assert(inv.ingest(b.data(),b.size()));
    assert(inv.status()==mc::Inventory::Status::applied);
}
void stack(Bytes& b, int id, uint8_t count=1) {
    b.push_back(id ? count : 0);
    if (!id) return;
    if (id>=128) b.push_back(uint8_t(id | 128));
    b.insert(b.end(),{uint8_t(id>=128 ? id>>7 : id),0,0});
}
void hotbar(mc::Inventory& inv, uint8_t index, int id) {
    Bytes b{0x6a,index};
    stack(b,id);
    feed(inv,b);
}
void open_menu(mc::Inventory& inv, uint8_t type=2, uint8_t window=1) {
    feed(inv,{0x39,window,type,10,0});
}
void put(mc::Inventory& inv, uint8_t slot, int id, uint8_t count=1, uint8_t state=1) {
    Bytes b{0x14,uint8_t(inv.menu_id()),state,0,slot};
    stack(b,id,count);
    feed(inv,b);
}
void icon(mc::Inventory& inv, uint8_t slot, uint8_t model, uint8_t option, float value,
          uint8_t count=1, bool glint=false) {
    Bytes b{0x14,uint8_t(inv.menu_id()),2,0,slot,count,42,3,0,10,1,model,17,1};
    const auto bits=std::bit_cast<uint32_t>(value);
    for (int i=24;i>=0;i-=8) b.push_back(uint8_t(bits>>i));
    b.insert(b.end(),{0,1,1,option,0,21,uint8_t(glint)});
    feed(inv,b);
}
Actions click(int slot, int button=0) {
    Actions a;
    a.mouse_x=15+20*(slot%9);
    a.mouse_y=20+15*(slot/9);
    a.click=button;
    return a;
}
Actions keys(uint16_t held, int slot=-1) {
    Actions a;
    a.controls.keys=held;
    a.controls.slot=slot;
    return a;
}
std::string menu_line(const PrisonMenu& m) {
    return "37 M "+std::to_string(m.size)+" "+std::to_string(m.slot)+" "+
           std::to_string(m.button)+" "+std::to_string(m.item)+" "+
           std::to_string(m.occupied)+" "+std::to_string(m.tag);
}
struct Flow {
    astra::PrisonTrace trace;
    mc::Inventory inv;
    mc::live::View view;
    uint64_t epoch=3, teleports=8;
    std::vector<std::string> lines;

    Flow() {
        inv.reset();
        view.loaded=view.grounded=true;
        view.y=64;
        trace.start(37);
    }
    void before(uint64_t now, const Actions& a, bool can_look=true) {
        trace.before(a,inv,view,epoch,teleports,now,can_look && !inv.menu_open());
    }
    void after(const Actions& a) {
        trace.after(a,[&](const char* message){lines.emplace_back(message);});
    }
    void tick(uint64_t now, Actions a={}, bool can_look=true) {
        before(now,a,can_look);
        after(a);
    }
    void select(uint64_t now, int slot, int button=0, bool sent=true) {
        auto a=click(slot,button);
        before(now,a);
        a.clicked_slot=inv.slot_at(a.mouse_x,a.mouse_y,false);
        assert(a.clicked_slot==slot);
        a.clicked_item=inv.slot(slot).id;
        a.click_sent=inv.click(slot,button,{&sent,[](void* p,const uint8_t*,size_t){
            return *static_cast<bool*>(p);
        }});
        assert(a.click_sent==sent);
        after(a);
    }
    size_t count(char kind) const {
        size_t n=0;
        for (const auto& line:lines) n+=line.at(line.find(' ')+1)==kind;
        return n;
    }
};

void menu_layout() {
    Flow f;
    auto& inv=f.inv;
    PrisonMenu m;
    put(inv,2,1);
    assert(!prison_menu(inv,2,0,m));
    for (int type=0;type<6;++type) {
        open_menu(inv,uint8_t(type));
        const int n=(type+1)*9;
        assert(!prison_menu(inv,0,0,m));
        for (int i=0;i<n;++i) put(inv,i,i==n-1 ? 1504 : 1);
        for (int i=0;i<n;++i) {
            auto a=click(i);
            assert(inv.slot_at(a.mouse_x,a.mouse_y,false)==i);
            assert(prison_menu(inv,i,i%2,m));
            assert(m.size==n && m.slot==i && m.item==inv.slot(i).id && m.button==i%2);
            assert(m.occupied==(uint64_t(1)<<n)-1);
        }
        put(inv,n,8);
        assert(!prison_menu(inv,n,0,m) && !m.size && !m.tag);
        assert(!prison_menu(inv,-1,0,m) && !prison_menu(inv,0,-1,m) && !prison_menu(inv,0,2,m));
        feed(inv,{0x5e,1,1,0,0});
        assert(!prison_menu(inv,0,0,m));
    }
    for (int type:{6,7,20}) {
        open_menu(inv,uint8_t(type));
        put(inv,0,1);
        assert(!prison_menu(inv,0,0,m));
    }
}

void fingerprint() {
    Flow f;
    open_menu(f.inv,5);
    auto tag=[&] {
        PrisonMenu m;
        assert(prison_menu(f.inv,53,1,m));
        assert(m.occupied==((uint64_t(1)<<53)|1));
        return m.tag;
    };
    put(f.inv,0,8);
    icon(f.inv,53,'a','b',1.25f);
    const auto original=tag();
    icon(f.inv,53,'a','b',1.25f,7,true);
    put(f.inv,0,8,23,5);
    put(f.inv,54,4);
    assert(tag()==original);
    icon(f.inv,53,'c','b',1.25f);
    assert(tag()!=original);
    icon(f.inv,53,'a','c',1.25f);
    assert(tag()!=original);
    icon(f.inv,53,'a','b',1.5f);
    assert(tag()!=original);
    icon(f.inv,53,'a','b',1.25f);
    put(f.inv,0,9);
    assert(tag()!=original);
    open_menu(f.inv,5,12);
    put(f.inv,0,8);
    icon(f.inv,53,'a','b',1.25f);
    assert(tag()==original);
    icon(f.inv,53,'a','b',-0.f);
    const auto zero=tag();
    icon(f.inv,53,'a','b',0.f);
    assert(tag()==zero);
}

void selector_and_click_feedback() {
    Flow f;
    hotbar(f.inv,0,1034);
    hotbar(f.inv,3,1029);
    f.tick(0,keys(256,3));
    f.tick(50,keys(256,0)); // still held, cannot replace the previous use
    assert(f.count('U')==0);
    open_menu(f.inv,5);
    put(f.inv,53,1504);
    put(f.inv,1,1);
    PrisonMenu first;
    assert(prison_menu(f.inv,53,0,first));
    f.select(100,53,0,false);
    assert(f.count('M')==0 && f.count('U')==0 && f.inv.cursor().empty());
    f.select(150,53);
    assert(f.inv.cursor().id==1504 && f.inv.slot(53).empty());
    assert(f.lines[f.lines.size()-3]=="37 P 3 8 0 6400 0 1");
    assert(f.lines[f.lines.size()-2]=="37 U 1029" && f.lines.back()==menu_line(first));
    f.select(200,1); // occupied cursor
    assert(f.count('M')==1);
    open_menu(f.inv);
    for (int page=1;page<=10;++page) {
        icon(f.inv,11,'a','b',float(page));
        PrisonMenu current;
        assert(prison_menu(f.inv,11,1,current));
        f.select(200+50*page,11,1);
        if (page<10) assert(f.lines.back()==menu_line(current));
    }
    assert(f.count('U')==1 && f.count('M')==10);
    f.inv.clear_menu();
    ++f.epoch;
    f.tick(750);
    assert(f.lines.back()=="37 P 4 8 0 6400 0 1");
}

void rejected_clicks_and_late_start() {
    Flow f;
    hotbar(f.inv,2,1034);
    assert(f.inv.select(2));
    f.view.slot=2;
    open_menu(f.inv);
    put(f.inv,4,18);
    put(f.inv,27,7);
    f.tick(0);
    for (int i=0;i<7;++i) {
        auto a=click(4);
        if (i==0) a.mouse_x=-1;
        if (i==1) a.mouse_y=111; // player tail
        if (i==2) a.click=2;
        f.before(50+i*50,a);
        a.clicked_slot=i==3 ? 3 : 4;
        a.clicked_item=i==4 ? 19 : 18;
        a.click_sent=i!=5;
        if (i==6) a.click=1;
        f.after(a);
        f.after(a);
    }
    assert(!f.count('M') && !f.count('U'));
    f.select(450,4,1);
    assert(f.count('M')==1 && f.count('U')==1 && f.lines[f.lines.size()-2]=="37 U 1034");
    f.inv.clear_menu();
    f.trace.start(37);
    f.lines.clear();
    hotbar(f.inv,2,1);
    f.tick(500,keys(256));
    open_menu(f.inv);
    put(f.inv,0,1);
    f.select(550,0);
    assert(!f.count('U') && !f.count('M'));
    f.inv.clear_menu();
    f.tick(600);
    open_menu(f.inv);
    put(f.inv,0,1);
    f.select(650,0);
    assert(!f.count('U') && f.count('M')==1); // optional selector absent
}

void sampling_and_transfers() {
    Flow f;
    f.tick(0);
    f.tick(299);
    assert(f.lines.size()==1);
    f.tick(300);
    f.view.x=-.126;
    f.view.z=.367;
    f.tick(350);
    assert(f.lines.size()==2);
    f.tick(400);
    assert(f.lines.back()=="37 P 3 8 -13 6400 37 1");
    f.tick(410,keys(1));
    assert(f.lines.size()==4);
    f.view.grounded=false; // walk off the edge with no jump
    f.view.y=63.92;
    f.tick(420,keys(1));
    assert(f.lines.back()=="37 P 3 8 -13 6392 37 0");
    f.view.y=61.5;
    f.tick(430,keys(1));
    assert(f.lines.back()=="37 P 3 8 -13 6150 37 0");
    ++f.teleports; // small correction is passed through without inventing an epoch
    f.view.y=61.51;
    f.tick(440,keys(1));
    assert(f.lines.back()=="37 P 3 9 -13 6151 37 0");
    ++f.teleports; // same-world transfer
    f.view.y=80;
    f.view.x=50;
    f.view.grounded=true;
    f.tick(450,keys(16|64));
    assert(f.lines.back()=="37 P 3 10 5000 8000 37 45");
    f.view.grounded=false;
    f.tick(460,keys(16|64));
    assert(f.lines.back()=="37 P 3 10 5000 8000 37 40");
    f.tick(470,keys(32));
    assert(f.lines.back()=="37 P 3 10 5000 8000 37 16");
    ++f.epoch;
    f.view.loaded=false;
    const auto before=f.lines.size();
    f.tick(500);
    f.tick(900);
    assert(f.lines.size()==before && f.trace.token()==37);
    ++f.epoch;
    ++f.teleports;
    f.view.loaded=true;
    f.view.water=true;
    f.view.grounded=true;
    f.tick(950,keys(16|32|64));
    assert(f.lines.back()=="37 P 5 11 5000 8000 37 63");
    f.tick(960,keys(16|32|64),false);
    assert(f.lines.back()=="37 P 5 11 5000 8000 37 3");
}

// The same synthetic streams can be fed directly into PrisonRecorder after
// removing their token. Both contain a single transient loading position.
std::vector<std::string> route(bool jump) {
    Flow f;
    hotbar(f.inv,0,1034);
    f.tick(0,keys(256));
    open_menu(f.inv,5);
    put(f.inv,0,1);
    icon(f.inv,53,'a','b',1.25f);
    f.select(50,53);
    open_menu(f.inv,1);
    put(f.inv,15,1504);
    f.select(100,15,1);
    assert(f.count('U')==1 && f.count('M')==2);
    f.inv.clear_menu();
    f.view.loaded=false;
    f.tick(150);
    f.view.loaded=true;
    ++f.epoch;
    ++f.teleports;
    f.view.x=5;
    f.tick(200);
    ++f.epoch;
    ++f.teleports;
    f.view.x=50;
    f.view.y=80;
    f.tick(250);
    f.view.x=50.25;
    f.tick(300,keys(1));
    f.view.x=50.55;
    f.tick(350,keys(1));
    ++f.teleports;
    f.view.x=52.35;
    f.tick(400,keys(1));
    // Actual correction 1.80 m. Skipping the last tick would imply 2.10 m.
    assert(f.lines[f.lines.size()-2]=="37 P 5 10 5055 8000 0 1");
    assert(f.lines.back()=="37 P 5 11 5235 8000 0 1");
    f.view.x=52.55;
    f.tick(450,keys(1));
    f.view.x=52.85;
    f.view.grounded=jump;
    f.view.y=jump ? 80 : 79.92;
    f.tick(500,keys(jump ? 17 : 1));
    if (jump) assert(f.lines.back()=="37 P 5 11 5285 8000 0 37");
    else {
        assert(f.lines[f.lines.size()-2]=="37 P 5 11 5255 8000 0 1");
        assert(f.lines.back()=="37 P 5 11 5285 7992 0 0");
    }
    f.view.grounded=false;
    f.view.x=53.1;
    f.view.y=jump ? 80.42 : 79.46;
    f.tick(550,keys(jump ? 17 : 1));
    f.view.y=78.75;
    f.tick(650);
    ++f.teleports;
    f.view.grounded=true;
    f.view.x=100;
    f.view.y=65;
    f.tick(700);
    f.view.x=100.5;
    f.tick(800,keys(1));
    f.view.x=101;
    f.view.water=true;
    f.tick(900);
    f.tick(1200);
    f.tick(1500);
    for (size_t i=f.lines.size()-3;i<f.lines.size();++i)
        assert(f.lines[i]=="37 P 5 12 10100 6500 0 3");
    return f.lines;
}

void lifetime_and_isolation() {
    Flow a,b;
    a.trace.stop();
    a.tick(0);
    a.trace.start(0);
    a.tick(50);
    assert(a.lines.empty());
    a.trace.start(UINT32_MAX);
    a.view.x=std::numeric_limits<double>::quiet_NaN();
    a.tick(100);
    a.view.x=std::numeric_limits<double>::infinity();
    a.tick(150);
    a.view.x=20000001;
    a.tick(200);
    a.view.x=20000000;
    a.view.y=-10001;
    a.tick(220);
    assert(a.lines.empty());
    a.view.y=-10000;
    a.view.z=-20000000;
    a.epoch=a.teleports=UINT64_MAX;
    a.tick(250);
    assert(a.lines.back()=="4294967295 P 18446744073709551615 18446744073709551615 "
                           "2000000000 -1000000 -2000000000 1");
    b.before(0,keys(16));
    b.trace.stop();
    b.after(keys(16));
    assert(b.lines.empty());
    a.tick(100+1200000-1);
    a.tick(100+1200000);
    assert(!a.trace.token() && a.lines.size()==2);
    b.trace.start(11);
    b.tick(10,keys(16));
    b.tick(9);
    assert(!b.trace.token() && b.lines.size()==1 && b.lines.back()=="11 P 3 8 0 6400 0 37");
}
} // namespace

int main() {
    menu_layout();
    fingerprint();
    selector_and_click_feedback();
    rejected_clicks_and_late_start();
    sampling_and_transfers();
    route(false);
    route(true);
    lifetime_and_isolation();
    return 0;
}
