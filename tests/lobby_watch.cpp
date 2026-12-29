#include "lobby_watch.hpp"
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <limits>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
using astra::LobbyWatch;
using astra::Skyblock;
using mc::Inventory;
using mc::live::View;
using Bytes=std::vector<uint8_t>;
static_assert(std::is_trivially_copyable_v<LobbyWatch> && sizeof(LobbyWatch)<=128);

void feed(Inventory& inv,const Bytes& bytes) {
    assert(inv.ingest(bytes.data(),bytes.size()));
    assert(inv.status()==Inventory::Status::applied);
}

// Synthetic hotbar updates, including the same label component as a menu book.
void put(Inventory& inv,uint8_t slot,int id,uint8_t count=1,std::string_view name={},uint8_t model=0) {
    Bytes bytes{0x6a,slot,uint8_t(id ? count : 0)};
    if (id) {
        assert(id<16384 && name.size()<64);
        if (id>=128) bytes.push_back(uint8_t(id|128));
        const uint8_t components=uint8_t(!name.empty())+uint8_t(model!=0);
        bytes.insert(bytes.end(),{uint8_t(id>=128 ? id>>7 : id),components,0});
        if (!name.empty()) {
            bytes.insert(bytes.end(),{6,8,0,uint8_t(name.size())});
            bytes.insert(bytes.end(),name.begin(),name.end());
        }
        if (model) bytes.insert(bytes.end(),{10,1,model});
    }
    feed(inv,bytes);
}

void book(Inventory& inv) {
    put(inv,0,1029,1,"Game Menu");
    put(inv,1,1262);
    put(inv,2,899);
}

void chooser() {
    Inventory inv;
    assert(Skyblock::chooser_slot(inv)==-1);
    put(inv,1,1030);
    assert(Skyblock::chooser_slot(inv)==-1);
    put(inv,8,1034);
    assert(Skyblock::chooser_slot(inv)==-1);
    put(inv,1,0);
    assert(Skyblock::chooser_slot(inv)==8);
    put(inv,8,1034,2);
    assert(Skyblock::chooser_slot(inv)==-1);
    put(inv,8,1034);
    put(inv,4,1034);
    assert(Skyblock::chooser_slot(inv)==-1);

    inv.reset();
    book(inv);
    assert(Skyblock::chooser_slot(inv)==0);
    for (uint8_t slot : {0,1,2}) {
        put(inv,slot,0);
        assert(Skyblock::chooser_slot(inv)==-1);
        book(inv);
    }
    put(inv,0,1029,2,"Game Menu");
    assert(Skyblock::chooser_slot(inv)==-1);
    put(inv,0,1029,1,"book");
    assert(Skyblock::chooser_slot(inv)==-1);
    put(inv,4,1029,1,"Game Menu");
    assert(Skyblock::chooser_slot(inv)==-1);
    book(inv);
    put(inv,4,1034);
    assert(Skyblock::chooser_slot(inv)==-1);
}

struct Watch {
    LobbyWatch watch;
    Inventory inv;
    View v;
    bool look=true;

    Watch() {
        v.loaded=v.grounded=true;
        v.x=64.5;
        v.y=64;
        v.z=64.5;
        assert(watch.state()==0 && !eligible());
    }
    void outside() {
        v.x=18.5;
        v.y=65;
        v.z=5.5;
    }
    bool eligible() const { return watch.eligible(inv,v,look); }
    void expect(int ticks,int state) {
        while (ticks--) {
            watch.observe(inv,v,look);
            assert(watch.state()==state);
            assert(eligible()==(state==2));
        }
    }
    void confirm() {
        expect(19,0);
        expect(1,2);
    }
};

void native_spawn() {
    Watch s;
    s.expect(100,0); // Empty hotbar at spawn is not an away visit.
    s.v.grounded=false;
    s.expect(100,0);
    s.v.grounded=true;
    put(s.inv,0,1029);
    put(s.inv,1,1262);
    put(s.inv,2,899);
    s.expect(60,0);
    book(s.inv);
    s.confirm();
    put(s.inv,2,898);
    assert(!s.eligible());
    s.expect(30,0);
    s.inv.reset();
    put(s.inv,7,1034);
    s.expect(19,0);
    s.watch.reset();
    s.confirm();
    s.expect(70000,2); // Stable observations saturate instead of wrapping.
    put(s.inv,7,0);
    put(s.inv,4,1034);
    assert(!s.eligible()); // A different valid slot needs its own streak.
    s.confirm();
    for (int other : {1030,1034}) {
        put(s.inv,8,other);
        assert(!s.eligible());
        s.expect(60,0);
        put(s.inv,8,0);
        s.confirm();
    }
    book(s.inv); // A real book and a compass are still ambiguous.
    assert(!s.eligible());
    s.expect(60,0);
}

void boundaries() {
    Watch s;
    put(s.inv,8,1034);
    for (double sign : {-1.,1.}) {
        s.v.x=64.5;
        s.v.z=64.5+sign*15;
        s.v.y=64+sign*3;
        s.confirm();
        s.v.z+=sign*.01;
        assert(!s.eligible());
        s.expect(60,0);
        s.v.z=64.5;
        s.v.x=64.5+sign*14;
        s.confirm();
        s.v.y+=sign*.01;
        assert(!s.eligible());
        s.expect(60,0);
        s.v.y=64;
        s.v.z=64.5+sign*10; // Inside the square, outside the radius.
        s.expect(60,0);
    }
    s.outside();
    s.expect(200,0); // Observing a lone compass can never train the watch.
    s.v.x=64.5; s.v.y=64; s.v.z=64.5;
    s.confirm();
    s.v.x+=9; // Same-world relocation, even within the spawn area.
    assert(!s.eligible());
    s.confirm();
}

void remembered_spawn() {
    Watch s;
    s.outside();
    put(s.inv,5,1034,1,{},'a');
    put(s.inv,6,1034);
    s.watch.remember(s.inv,s.v);
    put(s.inv,6,0);
    s.v.water=true;
    s.watch.remember(s.inv,s.v);
    s.v.water=false;
    s.expect(60,0);
    s.watch.remember(s.inv,s.v);
    s.confirm();
    s.watch.reset();
    assert(!s.eligible() && s.watch.state()==0);
    s.v.x+=2;
    for (int i=0;i<19;++i) {
        s.watch.remember(s.inv,s.v);
        s.expect(1,0);
    }
    s.expect(1,2);
    put(s.inv,5,1034,1,{},'b');
    assert(!s.eligible());
    s.expect(60,0);
    put(s.inv,5,0);
    put(s.inv,1,1034,1,{},'a');
    s.expect(60,0);
    put(s.inv,1,0);
    put(s.inv,5,1034,1,{},'a');
    s.v.x+=13; // Repeated calls must not walk the trusted origin forward.
    s.watch.remember(s.inv,s.v);
    s.expect(60,0);
    s.outside();
    s.confirm();
    LobbyWatch fresh;
    for (int i=0;i<60;++i) fresh.observe(s.inv,s.v,true);
    assert(!fresh.state() && !fresh.eligible(s.inv,s.v,true));
}

void compass_return() {
    Watch s;
    s.outside();
    const View lobby=s.v;
    put(s.inv,0,1034,1,"selector");
    s.watch.remember(s.inv,s.v);
    s.confirm();
    s.watch.reset();
    s.v.z+=80;
    s.expect(60,0);
    s.v.water=true;
    s.expect(39,0);
    s.expect(1,1);
    s.watch.reset();
    s.v=lobby;
    put(s.inv,0,1034); // Same slot, missing the trusted component.
    s.expect(60,0);
    put(s.inv,0,1034,1,"selector");
    s.confirm();
    book(s.inv); // A valid book cannot reuse the compass observation count.
    assert(!s.eligible());
    s.confirm();
}

void away_and_return() {
    Watch s;
    s.outside();
    book(s.inv); // A complete menu book also works at a synthetic spawn.
    s.confirm();
    s.watch.remember(s.inv,s.v);
    const View entry=s.v;
    s.watch.reset();
    s.v.x+=80;
    s.expect(60,0); // Gear still present immediately after transfer.
    s.v.water=true;
    s.expect(39,0);
    s.expect(5,1);
    s.watch.reset();
    assert(!s.watch.state());
    s.v.water=false;
    put(s.inv,3,1034);
    s.expect(60,0);
    s.inv.reset();
    s.v.grounded=false;
    s.expect(60,0);
    s.v.grounded=true;
    s.expect(39,0);
    s.v.water=true;
    s.expect(39,0); // A wet visit needs independent consecutive evidence.
    s.expect(1,1);
    s.v.water=false;
    s.expect(39,0);
    s.expect(1,1);
    s.v=entry;
    s.expect(80,0); // No inventory yet at the remembered lobby.
    book(s.inv);
    s.confirm(); // A return can happen without a world-change callback.
    s.watch.reset();
    s.confirm();
}

void safety() {
    Watch s;
    const View initial=s.v;
    book(s.inv);
    s.confirm();
    for (int reason=0;reason<12;++reason) {
        switch (reason) {
        case 0: s.look=false; break; // Local inventory, map or editor.
        case 1: s.v.loaded=false; break;
        case 2: s.v.health=0; break;
        case 3: s.v.mode=3; break;
        case 4: feed(s.inv,{0x39,1,0,10,0}); break;
        case 5: feed(s.inv,{0x5e,1,1,0,0}); break;
        case 6: s.v.water=true; break;
        case 7: s.v.swimming=true; break;
        case 8: s.v.x=std::numeric_limits<double>::quiet_NaN(); break;
        case 9: s.v.z=std::numeric_limits<double>::infinity(); break;
        case 10: s.v.yaw=std::numeric_limits<float>::quiet_NaN(); break;
        case 11: s.v.health=std::numeric_limits<float>::quiet_NaN(); break;
        }
        assert(s.watch.state()==2 && !s.eligible()); // Before the next observe.
        s.expect(60,0);
        s.v=initial;
        s.look=true;
        s.inv.clear_menu();
        s.confirm();
    }
}

struct Icon {
    uint8_t id, model, option;
    bool number=true;
    float value=0;
};
constexpr std::array<Icon,2> targets{{{43,'a','x'},{75,'b','y'}}};

std::array<Icon,5> changes(Icon original) {
    std::array<Icon,5> icons;
    icons.fill(original);
    ++icons[0].id;
    ++icons[1].model;
    ++icons[2].option;
    icons[3].number=false; // Distinguish a missing number from an explicit zero.
    icons[4].value=1.25f;
    return icons;
}

struct Route {
    Skyblock route;
    Inventory inv;
    mc::World world;
    View v;

    std::string_view step() {
        mc::live::Actions a;
        const char* result=route.tick(a,inv,world,v,!inv.menu_open());
        assert(a.click==-1 && !route.result(a));
        return result ? result : "";
    }
    void idle(int ticks) {
        while (ticks--) assert(step().empty());
    }
    void restart(bool island) {
        route.restart(island);
        assert(!*route.progress());
        assert(!route.used(1034,true));
        inv.reset();
        put(inv,3,1034);
        assert(inv.select(3));
        v.loaded=v.grounded=true;
        v.water=false;
        v.slot=3;
        idle(island ? 15 : 9);
        assert(step()==(island ? "compass" : "lobby"));
    }
    void begin() {
        restart(true);
        const char* status=route.used(1034,true);
        assert(status && std::string_view(status)=="compass");
    }
    void open(bool second,uint8_t window=1) {
        feed(inv,{0x39,window,uint8_t(second ? 4 : 3),10,0});
        for (uint8_t i=0;i<inv.menu_size();++i) {
            if (!second || i<9 || i>=36 || i==20 || i==22 || i==24)
                feed(inv,{0x14,window,1,0,i,1,1,0,0});
        }
    }
    uint8_t slot() const { return inv.menu_size()==36 ? 13 : 22; }
    void icon(Icon item,uint8_t count=1) {
        Bytes b{0x14,uint8_t(inv.menu_id()),count,0,slot(),count,item.id,2,0,
                10,1,item.model,17,uint8_t(item.number)};
        if (item.number) {
            const auto bits=std::bit_cast<uint32_t>(item.value);
            for (int i=24;i>=0;i-=8) b.push_back(uint8_t(bits>>i));
        }
        b.insert(b.end(),{0,1,1,item.option,0});
        feed(inv,b);
    }
    mc::live::Actions propose() {
        mc::live::Actions a;
        assert(!route.tick(a,inv,world,v,false));
        assert(a.click==0);
        a.clicked_slot=inv.slot_at(a.mouse_x,a.mouse_y,false);
        assert(a.clicked_slot==slot());
        a.clicked_item=inv.slot(a.clicked_slot).id;
        a.click_sent=true; // Synthetic receipt only. No input is transmitted.
        return a;
    }
    void accept() {
        const auto a=propose();
        const char* status=route.result(a);
        assert(status && std::string_view(status)==(slot()==13 ? "category" : "transfer"));
        assert(!route.result(a)); // Duplicate receipt.
    }
    void choose(bool second) {
        open(second);
        icon(targets[second]);
        idle(8); // One window change followed by the first seven samples.
        accept();
    }
    void transfer() {
        begin();
        for (bool second : {false,true}) {
            open(second,uint8_t(second ? 2 : 1));
            idle(8);
            accept();
        }
        inv.clear_menu();
    }
};

void menu_stability() {
    for (bool second : {false,true}) {
        Route s;
        s.begin();
        if (second) s.choose(false);
        s.open(second);
        const auto target=targets[second];
        s.idle(1);
        for (const auto& changed : changes(target)) {
            s.icon(target);
            s.idle(7);
            s.icon(changed);
            s.idle(1); // A change on the last sample invalidates all seven.
        }
        s.icon(target);
        s.idle(7);
        feed(s.inv,{0x5e,1,1,0,0});
        s.idle(1);
        feed(s.inv,{0x5e,0});
        s.idle(7);
        feed(s.inv,{0x14,1,2,0,0,0}); // Missing required neighbour.
        s.idle(1);
        feed(s.inv,{0x14,1,3,0,0,1,1,0,0});
        s.idle(7);
        if (second) {
            feed(s.inv,{0x14,1,4,0,11,1,1,0,0}); // Unexpected occupied cell.
            s.idle(1);
            feed(s.inv,{0x14,1,5,0,11,0});
            s.idle(7);
        }
        s.open(second,4);
        s.icon(target);
        s.idle(1); // Identical item in a replacement window starts from zero.
        for (uint8_t count=1;count<=8;++count) {
            s.icon(target,count);
            if (count<8) s.idle(1);
        }
        s.accept();
    }
}

void menu_learning() {
    Route s;
    s.transfer(); // Two valid clicks without server confirmation teach nothing.
    s.route.world_changed();
    s.begin();
    s.choose(false);
    s.choose(true);
    s.route.world_changed();
    s.route.confirm();
    s.route.world_changed();
    s.restart(false);
    s.begin();
    for (bool second : {false,true}) {
        s.open(second);
        s.idle(1);
        const auto target=targets[second];
        for (const auto& changed : changes(target)) {
            s.icon(target);
            s.idle(7);
            s.icon(changed);
            s.idle(12); // Stable but not the confirmed server item.
        }
        s.icon(target);
        s.idle(7);
        s.icon(target,9);
        s.accept();
    }
    s.route.confirm();
    for (bool second : {false,true}) {
        s.begin();
        if (second) s.choose(false);
        s.open(second);
        s.icon(changes(targets[second])[1]);
        s.idle(400);
        assert(s.step()=="blocked");
        s.route.confirm(); // Cannot promote a timed-out candidate.
    }
    s.begin();
    s.choose(false);
    s.choose(true);
    Route independent;
    independent.transfer(); // No learned IDs shared across connections.
}

void menu_receipts() {
    for (bool second : {false,true}) {
        for (int reason=0;reason<8;++reason) {
            Route s;
            s.begin();
            if (second) s.choose(false);
            s.open(second);
            s.icon(targets[second]);
            s.idle(8);
            auto a=s.propose();
            s.route.confirm(); // Premature confirmation cannot advance a pending click.
            switch (reason) {
            case 0: a.click_sent=false; break;
            case 1: ++a.clicked_slot; break;
            case 2: ++a.clicked_item; break;
            case 3: a.click=1; break;
            case 4: assert(s.step()=="blocked"); break; // Lost receipt.
            case 5: s.route.cancel(); break;
            case 6: s.route.world_changed(); break;
            case 7: s.restart(false); break;
            }
            if (reason<4) {
                const char* status=s.route.result(a);
                assert(status && std::string_view(status)=="blocked");
            }
            assert(!s.route.result(a));
            s.idle(10);
            s.transfer();
        }
    }
}

void restart() {
    Route s;
    s.route.start(true);
    s.idle(900);
    assert(s.step()=="blocked");
    s.route.world_changed();
    put(s.inv,0,1034);
    s.route.start(true); // Ordinary start must still respect a stopped route.
    s.idle(20);
    s.restart(false);
    s.transfer();
    s.route.world_changed();
    s.restart(false); // Discard the previous in-flight transfer.

    // Stop one observation before arrival. The next attempt must accumulate
    // six new wet observations, even if both attempts end at the same tile.
    assert(s.world.init(48,32,3));
    s.world.center(1,0);
    Bytes chunk{0x2c,0,0,0,1,0,0,0,0,0,12};
    chunk.resize(30);
    assert(s.world.ingest(chunk.data(),chunk.size()));
    for (int y : {64,65}) {
        const uint64_t pos=(uint64_t(18)<<38)|(uint64_t(5)<<12)|(y&4095);
        Bytes b{8};
        for (int i=7;i>=0;--i) b.push_back(uint8_t(pos>>(8*i)));
        b.push_back(y==64 ? 1 : 86);
        assert(s.world.ingest(b.data(),b.size()));
    }
    for (int i=0;i<2;++i) {
        s.transfer();
        s.route.confirm();
        s.v.x=18.5;
        s.v.y=65;
        s.v.z=5.5;
        s.v.water=true;
        s.idle(5);
    }
    assert(s.step()=="arrived");
    s.restart(true);
    s.route.cancel();
    s.restart(false);
}
} // namespace

int main() {
    chooser();
    native_spawn();
    boundaries();
    remembered_spawn();
    compass_return();
    away_and_return();
    safety();
    menu_stability();
    menu_learning();
    menu_receipts();
    restart();
}
