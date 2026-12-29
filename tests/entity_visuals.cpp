// Synthetic protocol 774 packets and in-memory RGB565 atlases only.
#include "block_atlas.hpp"
#include "block_decorations.hpp"
#include "block_motion.hpp"
#include "entities.hpp"
#include "item_preview.hpp"
#include "live_wire.hpp"
#include "player.hpp"
#include "preview_gear.hpp"
#include "wire.hpp"
#include "world.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace mc;
constexpr int w=Renderer::width, h=Renderer::height, center=(h/2)*w+w/2;
constexpr uint16_t red=0xf800, green=0x07e0, blue=0x001f, pink=0xf81f, yellow=0xffe0;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr,"entity_visuals:%d: %s\n",__LINE__,#expr); std::abort(); \
} } while (false)

struct Packet : std::vector<uint8_t> {
    using std::vector<uint8_t>::vector;
    Packet& bytes(std::initializer_list<uint8_t> values) {
        insert(end(),values);
        return *this;
    }
    Packet& var(int n) {
        uint8_t b[5];
        const size_t len=encode(n,b);
        insert(end(),b,b+len);
        return *this;
    }
    Packet& big(uint64_t n,int size=8) {
        while (size) push_back(uint8_t(n>>(8*--size)));
        return *this;
    }
    Packet& f(float n) { return big(std::bit_cast<uint32_t>(n),4); }
    Packet& d(double n) { return big(std::bit_cast<uint64_t>(n)); }
    Packet& text(std::string_view s) {
        var(int(s.size()));
        insert(end(),s.begin(),s.end());
        return *this;
    }
    Packet& stack(int id,std::string_view model={},bool numeric=false,bool option=false) {
        if (!id) return var(0);
        var(1).var(id).var(!model.empty()+int(numeric||option)).var(0);
        if (!model.empty()) var(10).text(model);
        if (numeric || option) {
            var(17).var(numeric);
            if (numeric) f(3.5f);
            var(0).var(option);
            if (option) text("blue");
            var(0);
        }
        return *this;
    }
    Packet& wear(int id,int slot,std::string_view asset,uint32_t dye=0) {
        var(1).var(id).var(1+int(dye!=0)).var(0);
        var(32).var(slot).var(1).var(1).text(asset);
        bytes({0,0,1,1,0,0,0,1});
        if (dye) var(42).big(dye,4);
        return *this;
    }
    bool send(Entities& e,uint16_t* drop=nullptr) const { return e.ingest(data(),size(),drop); }
};

Packet spawn(int type,double x=0,double y=0,double z=3,int data=0,int id=1,uint8_t yaw=0) {
    Packet p{1};
    p.var(id);
    p.resize(p.size()+16);
    p.var(type).d(x).d(y).d(z).bytes({0,0,yaw,yaw}).var(data);
    return p;
}
Packet meta(Packet fields,int id=1) {
    Packet p{0x61};
    p.var(id);
    p.insert(p.end(),fields.begin(),fields.end());
    p.push_back(255);
    return p;
}

struct Icons {
    IconEntry entries[8]{};
    uint16_t indices[8]{};
    uint16_t hd[8*256]{};
    Icons() {
        const uint64_t tag=icon_tag("test:badge",true);
        const uint64_t keys[]={1,2,1016,1224,1225,tag,tag,tag};
        const uint16_t colors[]={red,green,pink,yellow,green,pink,green,blue};
        for (unsigned i=0;i<std::size(entries);++i) {
            entries[i].key=keys[i];
            std::fill_n(entries[i].tile.texels,64,uint16_t(0x1234));
            indices[i]=uint16_t(i);
            std::fill_n(hd+256*i,256,colors[i]);
        }
        // A transparent center known only to the 16x16 variant.
        for (int y=5;y<11;++y) for (int x=5;x<11;++x) hd[256+16*y+x]=0;
        entries[6].kind=1;
        entries[6].threshold=3;
        entries[7].kind=2;
        entries[7].option=icon_tag("blue",false);
        preview_icons=entries;
        preview_icon_count=std::size(entries);
        preview_hd_indices=indices;
        preview_hd_tiles=hd;
    }
    ~Icons() {
        preview_icons=nullptr;
        preview_icon_count=0;
        preview_hd_indices=preview_hd_tiles=nullptr;
    }
};

struct View {
    World world;
    Renderer renderer;
    Entities e;
    std::vector<uint16_t> base, pixels;
    double x=0,y=0,z=0;
    float yaw=0,pitch=0;
    explicit View(const Renderer::Dispatcher* dispatcher=nullptr): base(w*h) {
        CHECK(world.init(0,16,1));
        CHECK(renderer.init(dispatcher));
        terrain();
    }
    void terrain(int rows=h) {
        std::fill(base.begin(),base.end(),0x4321);
        renderer.render(world,x,y,z,yaw,pitch,base.data(),rows);
        CHECK(renderer.frame_ready());
    }
    void draw() {
        pixels=base;
        e.draw(renderer,x,y,z,yaw,pitch,pixels.data());
    }
    void reset(Packet p,const EntityVariantIds& ids={}) {
        e.reset(-1,ids);
        CHECK(p.send(e));
    }
    void update(Packet fields,int id=1) { CHECK(meta(fields,id).send(e)); }
    int count(uint16_t c) const { return int(std::count(pixels.begin(),pixels.end(),c)); }
    int ray(bool inspect=false) const {
        return (inspect ? Entities::inspect_ray : Entities::pick_ray)(&e,x,y,z,0,0,1,10);
    }
    int pick() const { return e.pick(x,y,z,yaw,pitch,10); }
    void expect(uint16_t color) {
        draw();
        CHECK(count(color)>0);
    }
    void clear() {
        draw();
        CHECK(base==pixels);
    }
};

void items(View& v) {
    // Every slot-bearing entity in the 1.21.11 metadata table.
    for (int type:{39,44,48,50,52,53,60,71,72,73,92,105,106,118,120}) {
        const bool frame=type==60 || type==73;
        const uint8_t key=frame ? 9 : type==72 ? 23 : 8;
        v.reset(spawn(type,0,-.1,3,2));
        uint16_t drop=42;
        CHECK(meta(Packet{key,7}.stack(1,"test:badge",true,true)).send(v.e,&drop));
        CHECK(drop==int(type==39 || type==71));
        v.expect(blue);
        uint16_t item=42;
        CHECK(v.e.label(1,item)==type && item==drop);
        if (!frame) CHECK(v.ray()==-1 && v.pick()==-1);
        if (type==71) CHECK(v.ray(true)==1);
        v.update({0,0,32});
        if (frame) {
            v.expect(blue);
            CHECK(!v.count(yellow) && !v.count(green) && v.pick()==-1);
        } else v.clear();
        v.update({0,0,0,key,7,0});
        if (frame) v.expect(type==60 ? green : yellow);
        else v.clear();
    }
    v.reset(spawn(120));
    v.expect(pink); // Default snowball stack may be omitted.
    v.reset(spawn(71,0,-.125));
    v.update(Packet{8,7}.stack(1,"test:badge"));
    v.expect(pink);
    v.update(Packet{8,7}.stack(1,"test:badge",true));
    v.expect(green);
    v.update(Packet{8,7}.stack(1,"test:missing"));
    v.expect(red);
    v.update(Packet{8,7}.stack(2));
    v.expect(green);
    CHECK(v.pixels[center]==v.base[center]);
    const auto* indices=preview_hd_indices;
    preview_hd_indices=nullptr;
    v.expect(0x1234);
    preview_hd_indices=indices;
    v.e.release_preview();
    v.expect(green);

    // Broken metadata, even after a valid first field, must be atomic.
    auto patch=meta(Packet{0,0,32,8,7}.stack(1,"test:badge",true,true));
    for (size_t i=0;i<patch.size();++i) CHECK(!v.e.ingest(patch.data(),i));
    CHECK(!patch.bytes({0}).send(v.e));
    CHECK(!meta({8,7,0,8,7,0}).send(v.e));
    CHECK(!meta({8,1,0}).send(v.e));
    v.expect(green);
    // Visual state survives modulo-64 collisions and dense tail relocation.
    CHECK(spawn(71,.6,-.125,3,0,65).send(v.e));
    v.update(Packet{8,7}.stack(1,"test:badge",false,true),65);
    v.expect(blue);
    CHECK(v.count(green)>0);
    CHECK((Packet{0x4b,1,1}).send(v.e));
    v.expect(blue);
    CHECK(!v.count(green));
    CHECK(spawn(72,0,0,3,0,65).send(v.e));
    v.clear();
    v.update(Packet{23,7}.stack(1),65);
    for (int i=0;i<int(Entities::capacity);++i)
        CHECK(spawn(72,0,0,3,0,1000+i).send(v.e));
    CHECK(v.e.count()==Entities::capacity && v.e.evictions()==1);
    v.clear();
}

void displays(View& v) {
    v.reset(spawn(72,-9,0,3));
    v.update(Packet{23,7}.stack(1));
    v.clear();
    v.update(Packet{11,35}.f(9).f(0).f(0));
    v.expect(red);
    CHECK(v.pixels[center]==red && v.ray(true)==-1 && v.pick()==-1);
    const int normal=v.count(red);
    v.update({24,0,7});
    v.expect(red);
    CHECK(v.count(red)<normal/3 && v.pixels[center-int(Renderer::focal/12)*w]==red);
    v.update({24,0,5});
    v.expect(red);
    CHECK(v.pixels[center]!=red);
    v.update({24,0,0});
    v.update(Packet{12,35}.f(2).f(1).f(1));
    v.expect(red);
    CHECK(v.count(red)>normal*18/10);
    const int side=int(Renderer::focal*.25f);
    CHECK(v.pixels[center+side]==red && v.pixels[center+side*w]!=red);
    v.update(Packet{13,36}.f(0).f(0).f(1).f(1));
    v.expect(red);
    CHECK(v.pixels[center+side]!=red && v.pixels[center+side*w]==red);
    CHECK(!meta(Packet{13,36}.f(0).f(0).f(0).f(0)).send(v.e));
    CHECK(!meta(Packet{12,35}.f(std::numeric_limits<float>::infinity()).f(0).f(1)).send(v.e));
    v.expect(red);
    v.update(Packet{17,3}.f(0));
    v.clear();

    v.reset(spawn(72,0,0,3,0,1,64));
    v.update(Packet{23,7}.stack(1));
    v.clear(); // Edge-on until billboard alignment is enabled.
    v.update({15,0,3});
    v.expect(red);
    v.update(Packet{14,36}.f(0).f(1).f(0).f(1));
    v.clear();
    for (double distance:{.01,-1.,double(Renderer::far_clip)+2}) {
        v.reset(spawn(72,0,0,distance));
        v.update(Packet{23,7}.stack(1));
        v.clear();
    }

    v.reset(spawn(73,0,-.1,3,0,1,128)); // Yaw fallback before direction metadata.
    v.update(Packet{9,7}.stack(1));
    v.expect(red);
    CHECK(v.count(yellow)>0 && v.ray()==1 && v.pick()==1);
    const auto aligned=v.pixels;
    v.update({10,1,1});
    v.draw();
    CHECK(v.pixels!=aligned);
    v.update({8,12,4});
    v.clear();
    CHECK(!meta({8,12,6}).send(v.e));
    v.update({8,12,2,0,0,32});
    v.expect(red);
    CHECK(v.ray()==-1 && v.pick()==-1 && !v.count(yellow));

    // A transparent display does not steal a visible target's crosshair.
    v.reset(spawn(73,0,-.1,4,2));
    CHECK(spawn(72,0,0,3,0,2).send(v.e));
    v.update(Packet{23,7}.stack(2),2);
    v.expect(green);
    CHECK(v.pixels[center]==yellow && v.pick()==1);
    v.update(Packet{23,7}.stack(1),2);
    v.expect(red);
    CHECK(v.pixels[center]==red && v.pick()==-1 && v.ray()==1);
}

void equipment(View& v) {
    CHECK(Entities::handles(0x64));
    const auto worn=Packet{}.wear(1,4,"test:cloak",0xff123456);
    Inventory::Slot parsed;
    size_t used=0;
    CHECK(Inventory::read_slot(worn.data(),worn.size(),parsed,used)==Inventory::Status::applied);
    CHECK(used==worn.size() && parsed.equipment_model==icon_tag("test:cloak",true));
    CHECK(parsed.equipment_dye==0xff123456 && !parsed.icon_model);
    v.reset(spawn(5,0,-1,4));
    v.update({0,0,32,15,0,16}); // Invisible, marker armor stand.
    v.clear();
    Packet gear{0x64,1,128};
    gear.stack(1).bytes({129}).stack(1,"test:badge",true).bytes({5}).stack(1,"test:badge",false,true);
    CHECK(gear.send(v.e));
    v.expect(red);
    CHECK(v.count(green)>0 && v.count(blue)>0 && v.pick()==-1 && v.ray()==-1);
    const auto original=v.pixels;
    for (size_t i=0;i<gear.size();++i) CHECK(!v.e.ingest(gear.data(),i));
    CHECK(!(Packet{0x64,1,128,0,0,0}).send(v.e)); // Duplicate slot.
    CHECK(!(Packet{0x64,1,8,0}).send(v.e));
    v.draw();
    CHECK(v.pixels==original);
    v.update(Packet{19,9}.f(-30).f(0).f(45));
    v.expect(red);
    CHECK(v.pixels!=original);
    CHECK((Packet{0x64,1,128,0,129,0,5,0}).send(v.e));
    v.clear();
    CHECK((Packet{0x64,99,0}).stack(1).send(v.e) && v.e.count()==1);

    // Self equipment is a third-person overlay, never a new entity ID.
    v.e.reset(0);
    const Entities::Avatar self{0,-.9,4,0,0,0,0};
    CHECK((Packet{0x64,0,0}).stack(1,"test:badge",false,true).send(v.e));
    CHECK(!v.e.count());
    v.clear();
    v.update({0,0,32},0);
    v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),0,&self);
    CHECK(v.count(blue)>0 && v.ray()==-1 && v.pick()==-1);
    CHECK((Packet{0x64,0,0,0}).send(v.e));
    v.draw();
    v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),0,&self);
    CHECK(v.pixels==v.base);
    v.reset(spawn(155,0,-.9,4));
    v.update({0,0,32});
    CHECK((Packet{0x64,1,0}).stack(1,"test:badge",false,true).send(v.e));
    v.expect(blue);
    CHECK(v.ray()==-1 && v.pick()==-1);
    CHECK((Packet{0x64,1,0,0}).send(v.e));
    v.clear();

    // Mannequins may refer to a skin already attached to the preview.
    const uint8_t uuid[16]={1,2,3,4};
    PlayerSkin skin{};
    skin.key=skin_key(uuid);
    std::fill_n(skin.pixels,std::size(skin.pixels),pink);
    player_skins[skin_bucket(skin.key)].store(&skin);
    v.reset(spawn(83,0,-.9,4));
    for (uint8_t complete:{0,1}) {
        Packet field{17,37,complete};
        if (!complete) field.bytes({0,1});
        field.insert(field.end(),std::begin(uuid),std::end(uuid));
        if (complete) field.text("synthetic");
        v.update(field.bytes({0,0,0,0,0}));
        v.expect(pink);
    }
    v.update({17,37,0,0,0,0,0,0,0,0});
    v.draw();
    CHECK(!v.count(pink));
    player_skins[skin_bucket(skin.key)].store(nullptr);
}

void armor(View& v) {
    using namespace preview_gear;
    constexpr GearPart roles[]={GearPart::left_leg,GearPart::right_leg,GearPart::body,
                                GearPart::head,GearPart::left_wing,GearPart::right_wing};
    constexpr uint16_t colors[]={pink,blue,green,yellow,green,pink};
    constexpr float levels[]={.1f,.3f,.55f,.88f,.55f,.55f};
    LayerPart parts[6]{};
    Meta meta[6]{};
    Entry entries[5]{};
    Dye dyes[32]{};
    for (unsigned i=0;i<6;++i) {
        auto& p=parts[i];
        p.center={i==4 ? .32f : i==5 ? -.32f : 0.f,levels[i],0};
        p.extent={.14f,.075f,.1f};
        p.pivot={0,i==3 ? .75f : i<2 ? .375f : .67f,0};
        p.axes[0].x=p.axes[1].y=p.axes[2].z=1;
        std::fill_n(p.pixels,384,colors[i]);
        meta[i].role=roles[i];
        if (i<4) entries[i]={1,i,1,uint8_t(2+i),0,.5f,.6f};
    }
    entries[4]={icon_tag("test:cloak",true),4,2,4,0,.7f,.8f};
    // One wing has a dyed half, a transparent strip and a fixed overlay.
    for (int i=0;i<32;++i) {
        const auto texel=uint16_t(256+i/4*8+i%4);
        dyes[i]={texel,{0,0,0},{255,255,255}};
        parts[4].pixels[texel+4]=i%4<2 ? 0 : yellow;
    }
    meta[4].count=32;
    const Index index{entries,meta,parts,dyes,5,6};
    active=&index;
    v.reset(spawn(5,0,-.9875,4));
    v.update({0,0,32,15,0,16});
    Packet all{0x64,1};
    for (uint8_t i=2;i<6;++i) all.bytes({uint8_t(i==5 ? i : i|128)}).stack(1);
    CHECK(all.send(v.e));
    v.draw();
    for (int i=0;i<4;++i) CHECK(v.count(colors[i])>0);
    CHECK(!v.count(red) && v.ray()==-1 && v.pick()==-1);
    const auto equipped=v.pixels;
    CHECK(!(Packet{0x64,1,130,0,4,1}).send(v.e));
    v.draw();
    CHECK(v.pixels==equipped);
    CHECK((Packet{0x64,1,130,0,131,0,5,0}).send(v.e));
    v.expect(green);
    CHECK(!v.count(pink) && !v.count(blue) && !v.count(yellow));
    const auto cloak=[&](uint32_t dye) {
        CHECK((Packet{0x64,1,4}).wear(1,4,"test:cloak",dye).send(v.e));
        v.draw();
    };
    cloak(0xffff0000);
    CHECK(v.count(red)>0 && v.count(yellow)>0 && v.count(pink)>0 && !v.count(green));
    const auto dyed=v.pixels;
    cloak(0xff000000);
    CHECK(v.count(1)>0 && !v.count(red));
    for (size_t i=0;i<dyed.size();++i) {
        if (dyed[i]==red) CHECK(v.pixels[i]==1);
        else CHECK(v.pixels[i]==dyed[i]);
    }
    CHECK(parts[4].pixels[256]==green);
    cloak(0xffff0000);
    CHECK(v.pixels==dyed);
    v.update(Packet{17,9}.f(0).f(0).f(45));
    v.expect(red);
    CHECK(v.pixels!=dyed);
    active=nullptr;
    v.clear();
    active=&index;
    v.expect(red);
    CHECK((Packet{0x64,1,4,0}).send(v.e));
    v.clear();
    // Unknown equippable assets retain the item-specific equipment model.
    v.reset(spawn(155,0,-.9,4));
    v.update({0,0,32});
    CHECK((Packet{0x64,1,5}).wear(1,5,"test:missing").send(v.e));
    v.expect(yellow);
    CHECK(!v.count(red) && v.ray()==-1);
    // A front-facing helmet maps local -X to the image's left exactly once.
    for (int i=0;i<64;++i) parts[3].pixels[320+i]=i%8<4 ? pink : green;
    CHECK((Packet{0x51,1,128}).send(v.e));
    v.expect(pink);
    const int face=center-int(Renderer::focal*(.88f*1.8f-.9f)/4)*w;
    CHECK(v.pixels[face-2]==pink && v.pixels[face+2]==green);
    active=nullptr;
}

struct Blocks {
    using B=BlockAtlas;
    B::State states[5]{{},{0,1,1},{1,1,0},{0,0,2},{2,1,0}};
    uint16_t refs[3]{0,1,2};
    B::Model models[3]{{0,0,1,0},{1,0,1,0},{2,0,1,0}};
    B::Quad faces[3]{};
    B::Texture tiles[3]{};
    BlockAtlas atlas{states,refs,models,faces,tiles,5};
    Blocks() {
        for (int i=0;i<3;++i) {
            const int16_t right=i==1 ? 128 : 256;
            faces[i]={{{right,256,0,0,0},{right,0,0,0,256},{0,0,0,256,256},{0,256,0,256,0}},
                      uint16_t(i),5,uint8_t(i==2 ? 2 : 1)};
            std::fill_n(tiles[i].pixels,256,i==0 ? red : green);
            std::fill_n(tiles[i].alpha,256,255);
        }
        for (int y=5;y<11;++y) for (int x=5;x<11;++x)
            tiles[2].alpha[16*y+x]=0;
        preview_blocks=&atlas;
    }
    ~Blocks() { preview_blocks=nullptr; }
};

void blocks(View& v) {
    Blocks fixture;
    CHECK(block_sprite(1,5)==fixture.tiles[0].pixels);
    v.reset(spawn(15,-.5,-.5,3));
    v.update({23,14,1});
    v.expect(red);
    CHECK(v.pixels[center]==red && v.ray(true)==-1 && v.pick()==-1);
    const int full=v.count(red);
    struct Motion final : BlockMotion {
        bool advance(uint64_t) override { return false; }
        void begin_draw() override {}
    } motion;
    BlockMotion::Binding track{&fixture.tiles[1]};
    BlockMotion::Binding* tracks[7]{&track};
    motion.slots=tracks;
    motion.base_count=3;
    preview_motion=&motion;
    v.expect(green);
    CHECK(track.visible.load() && v.pixels[center]==green);
    preview_motion=nullptr;
    v.update({23,14,2});
    v.expect(green);
    CHECK(std::abs(2*v.count(green)-full)<w && v.pixels[center-2]!=green);
    v.update({23,14,3});
    v.clear();
    v.update({23,14,4});
    v.expect(green);
    CHECK(v.pixels[center]==v.base[center]);
    CHECK(spawn(72,0,0,4,0,2).send(v.e));
    v.update(Packet{23,7}.stack(1),2);
    v.expect(green);
    CHECK(v.pixels[center]==red);
    // Partial alpha in front of a later bucket must blend with the item,
    // even when the sky has already been drawn.
    fixture.faces[2].flags=6;
    std::fill_n(fixture.tiles[2].alpha,256,128);
    v.draw();
    CHECK(v.pixels[center]==uint16_t((15<<11)|(32<<5)));
    v.update({0,0,32});
    v.expect(red);
    CHECK(!v.count(green));
    v.reset(spawn(51,0,-.49,3,1));
    v.expect(red);
    CHECK(v.pick()==-1 && v.ray()==-1);
    CHECK(!spawn(51,0,0,3,29671).send(v.e));
    v.expect(red);
    v.reset(spawn(132,0,-.49,3));
    v.update({9,14,2});
    v.expect(green);
    for (int kind:{25,29,41,56,65,85,122,133}) {
        v.reset(spawn(kind,0,-.5,4));
        if (kind==41) v.update({16,15,1});
        else v.update({11,15,1,12,1,15});
        v.expect(red);
    }
    // UVs spanning two tiles must repeat, not smear the last column.
    fixture.faces[0].p[2].u=fixture.faces[0].p[3].u=512;
    for (int i=0;i<256;++i) fixture.tiles[0].pixels[i]=(i%16)<8 ? blue : red;
    v.reset(spawn(15,-.5,-.5,3));
    v.update({23,14,1});
    v.expect(blue);
    const int step=int(Renderer::focal/24);
    CHECK(v.pixels[center-3*step]==blue && v.pixels[center-step]==red);
    CHECK(v.pixels[center+step]==blue && v.pixels[center+3*step]==red);
    for (auto& vertex:fixture.faces[0].p) vertex={};
    fixture.states[1].flags=0;
    v.expect(blue);
    CHECK(v.pixels[center-step]==blue && v.pixels[center+step]==red);
}

void item_meshes(View& v) {
    Blocks fixture;
    BlockAtlas::State entries[9]{};
    entries[7]=fixture.states[1];  // test:badge + numeric selector
    auto atlas=fixture.atlas;
    atlas.states=entries;
    atlas.count=9;
    uint32_t indices[8]{};
    ObjectAtlas::Profile profile{};
    for (auto& pose:profile.context) pose.v[0]=pose.v[4]=pose.v[8]=1;
    profile.context[7].v[9]=1.f;
    fixture.faces[0].flags=8;
    preview_objects={&atlas,indices,&profile};
    v.reset(spawn(72,0,0,3));
    v.update(Packet{23,7}.stack(1,"test:badge",true));
    v.draw(); CHECK(v.count(red)>0);
    CHECK(v.pixels[center]==red && v.ray(true)==-1 && v.pick()==-1 && !v.count(green));
    v.update({24,0,7});
    v.draw(); CHECK(v.count(red)>0);
    CHECK(v.pixels[center]==v.base[center]);
    CHECK(!meta({24,0,9}).send(v.e));
    v.update(Packet{23,7}.stack(1,"test:badge",true,true));
    v.draw(); CHECK(v.count(blue)>0); // an unrelated string variant must not inherit the mesh
    CHECK(!v.count(red));
    v.reset(spawn(71,0,-.15,3));
    v.update(Packet{8,7}.stack(1,"test:badge",true));
    v.draw(); CHECK(v.count(red)>0);
    CHECK(v.pick()==-1 && v.ray()==-1);
    v.reset(spawn(73,0,0,3,2));
    v.update(Packet{9,7}.stack(1,"test:badge",true));
    v.draw(); CHECK(v.count(red)>0);
    preview_objects={};
    v.draw(); CHECK(v.count(green)>0);
    CHECK(!v.count(red));
}

// Numeric selector 3.5 resolves to a red, crossed pair of small quads.
// The inventory sprite is green so a flattened fallback cannot pass.
struct Attachment {
    Blocks fixture;
    BlockAtlas::State entries[9]{};
    BlockAtlas atlas=fixture.atlas;
    uint32_t indices[8]{};
    ObjectAtlas::Profile profile{};
    Attachment() {
        entries[7]={0,1,0};
        atlas.states=entries;
        atlas.count=9;
        fixture.models[0].count=2;
        for (auto& pose:profile.context) pose.v[0]=pose.v[4]=pose.v[8]=1;
        fixture.faces[0]={{{160,160,128,0,0},{160,96,128,0,256},
                           {96,96,128,256,256},{96,160,128,256,0}},0,5,8};
        fixture.faces[1]=fixture.faces[0];
        for (auto& p:fixture.faces[1].p) std::swap(p.x,p.z);
        preview_objects={&atlas,indices,&profile};
    }
    ~Attachment() { preview_objects={}; }
    static void wear(Entities& e,int actor=1) {
        CHECK(Packet{0x64}.var(actor).var(5).stack(1,"test:badge",true).send(e));
    }
    static void at(const View& v,double x,double y,double z) {
        float u,b,d;
        CHECK(v.renderer.project(x,y,z,u,b,d));
        CHECK(u>=0 && b>=0 && u<w && b<h);
        CHECK(v.pixels[int(b)*w+int(u)]==red && !v.count(green));
    }
};

void attachments(View& v) {
    Attachment model;
    auto& pose=model.profile.context[5];
    // +8 model units along local Z is a back attachment, not a face plate.
    pose.v[10]=-.75f;
    pose.v[11]=.5f;
    for (int kind:{5,83,155}) {
        for (int turn=0;turn<4;++turn) {
            v.reset(spawn(kind,0,-1,4,0,1,uint8_t(turn*64)));
            v.update({0,0,32});
            if (kind==5) v.update({15,0,16}); // invisible marker, still full scale
            Attachment::wear(v.e);
            v.expect(red);
            const auto counts=v.e.attachment_counts();
            CHECK(counts.stands==(kind==5) && counts.wearers==(kind!=5) &&
                  !counts.displays && !counts.mounted);
            CHECK(v.pick()==-1 && v.ray()==-1);
            const int dx[]={0,1,0,-1},dz[]={-1,0,1,0};
            const double scale=kind==5 ? 1. : .9375;
            const double neck=kind==5 ? 1.4385 : 1.501*scale;
            Attachment::at(v,dx[turn]*.3125*scale,neck+(.25-.75*.625)*scale-1,4+dz[turn]*.3125*scale);
        }
    }
    // The small stand's head does not shrink as far as its body. A marker
    // still renders the same gear, even though it has no selectable volume.
    v.reset(spawn(5,0,-.6,4));
    v.update({0,0,32,15,0,17});
    Attachment::wear(v.e);
    v.draw();
    Attachment::at(v,0,.704125+(.25-.75*.625)*.75-.6,4-.3125*.75);
    const auto marker=v.pixels;
    v.update({15,0,1});
    v.draw();
    CHECK(v.pixels==marker);
    v.update(Packet{17,9}.f(20).f(40).f(60));
    v.draw();
    CHECK(v.pixels==marker); // a head mount does not inherit the torso pose
    v.update(Packet{16,9}.f(90).f(0).f(0));
    v.draw();
    Attachment::at(v,0,.704125+.3125*.75-.6,4+(.25-.75*.625)*.75);
    v.reset(spawn(83,0,-1,4));
    v.update({0,0,32});
    Attachment::wear(v.e);
    CHECK((Packet{0x51,1,64}).send(v.e));
    v.draw();
    Attachment::at(v,.3125*.9375,(1.751-.75*.625)*.9375-1,4);
    v.update({6,20,5});
    v.draw();
    Attachment::at(v,.3125*.9375,(1.751-4.2/16-.75*.625)*.9375-1.125,4);
    v.reset(spawn(139,0,-1,4));
    v.update({0,0,32});
    Attachment::wear(v.e);
    v.draw();
    Attachment::at(v,0,(1.751+1.875/16-.75*.625)*.9375-1,4-.3125*.9375);
    // An off-screen marker can move its entire mesh into the viewport.
    // With an empty collision form it must remain impossible to pick.
    pose.v[9]=5;
    pose.v[10]=-5;
    pose.v[11]=0;
    v.reset(spawn(5,3.125,1.4365,1));
    v.update({0,0,32,15,0,16});
    Attachment::wear(v.e);
    v.draw();
    CHECK(v.pixels[center]==red && v.pick()==-1 && v.ray()==-1);
    // No stale overlays after replacing a marker by a new avatar.
    CHECK(spawn(155,0,-1,4,0,1,64).send(v.e));
    v.update({0,0,32});
    v.clear();
    Attachment::wear(v.e);
    // A selected zero-scale pose must not turn back into a visible icon.
    pose={};
    v.clear();
    pose.v[0]=pose.v[4]=pose.v[8]=1;
    CHECK((Packet{0x51,1,0}).send(v.e)); // Turn the flat sprite face-on.
    CHECK((Packet{0x64,1,5}).stack(1,"test:badge",true,true).send(v.e));
    v.expect(blue);
    CHECK(!v.count(red));
    CHECK((Packet{0x64,1,5,0}).send(v.e));
    v.clear();
}

void hand_attachments(View& v) {
    Attachment model;
    ObjectAtlas::Bounds cached;
    for (unsigned face=0;face<2;++face)
        for (const auto& p:model.fixture.faces[face].p) cached.include(p);
    // Mirrored third-person transforms. Both hands put the mesh in the
    // middle of the back. A raw arm-space translation puts it at the feet.
    constexpr float c=.309016994f,s=.951056516f;
    for (int slot:{0,1}) {
        auto& a=model.profile.context[slot ? 1 : 2];
        a.v[4]=c; a.v[5]=s; a.v[7]=-s; a.v[8]=c;
        a.v[9]=slot ? .375f : -.375f;
        a.v[10]=-.71f; a.v[11]=.75f;
    }
    for (int kind:{83,155}) for (int slot:{0,1}) for (int turn=0;turn<4;++turn) {
        v.reset(spawn(kind,0,-1,4,0,1,uint8_t(turn*64)));
        v.update({0,0,32});
        CHECK((Packet{0x64,1,uint8_t(slot)}).stack(1,"test:badge",true).send(v.e));
        for (float size:{.75f,1.f,1.5f}) {
            v.e.scale(1,size);
            v.draw();
            const double scale=.9375*size;
            const double height=scale*(1.376-c*.585+s*.125);
            const double back=scale*(s*.585+c*.125);
            const int dx[]={0,1,0,-1},dz[]={-1,0,1,0};
            Attachment::at(v,back*dx[turn],height-1,4+back*dz[turn]);
            CHECK(v.pick()==-1 && v.ray()==-1);
            const auto reference=v.pixels;
            preview_objects.bounds=&cached;
            v.draw();
            CHECK(v.pixels==reference);
            preview_objects.bounds=nullptr;
        }
    }
    // Neither hand should use the other hand's display context.
    model.profile.context[1]={};
    v.reset(spawn(155,0,-1,4));
    v.update({0,0,32});
    CHECK((Packet{0x64,1,1}).stack(1,"test:badge",true).send(v.e));
    v.clear();
    CHECK((Packet{0x64,1,0x81,0,0}).stack(1,"test:badge",true).send(v.e));
    v.expect(red);
    const auto right=v.pixels;
    v.update({15,38,0}); // Left-handed player, same stack now uses the hidden context.
    v.clear();
    CHECK((Packet{0x64,1,0x80,0,1}).stack(1,"test:badge",true).send(v.e));
    v.draw();
    CHECK(v.pixels==right);
    v.update({6,20,5});
    v.draw();
    const float crouch=.4f-18*.01745329252f;
    Attachment::at(v,0,.9375*(1.301-.585*std::sin(crouch)+.125*std::cos(crouch))-1.125,
                   4-.9375*(.585*std::cos(crouch)+.125*std::sin(crouch)));
    v.reset(spawn(5,0,-1,4));
    v.update({0,0,32,15,0,16}); // A marker stand has no collision but still holds its item.
    CHECK((Packet{0x64,1,0}).stack(1,"test:badge",true).send(v.e));
    v.draw();
    Attachment::at(v,0,.501,4-.585);
    CHECK(v.pick()==-1 && v.ray()==-1);
    // A grip crossing the torso should not disable interaction. Neither
    // that grip nor an extended wing enlarges the owner's ray volume.
    auto& grip=model.profile.context[2];
    const auto shoulder=.9375*(1.376-c*.585+s*.125);
    v.reset(spawn(155,0,-shoulder,4));
    CHECK((Packet{0x64,1,0}).stack(1,"test:badge",true).send(v.e));
    v.draw();
    CHECK(v.pixels[center]==red);
    CHECK(v.ray()==1);
    CHECK(v.pick()==1);
    v.reset(spawn(155,.625,-shoulder,4));
    grip.v[9]=-.375f+.625f/.9375f;
    CHECK((Packet{0x64,1,0}).stack(1,"test:badge",true).send(v.e));
    v.draw();
    CHECK(v.pixels[center]==red && v.ray()==-1 && v.pick()==-1);
    // An offset 3D rod moves the line endpoint along with the mesh.
    v.reset(spawn(155,-.8,-1,4));
    CHECK(spawn(156,1,-.3,3,1,2).send(v.e));
    CHECK((Packet{0x64,1,0}).stack(1053,"test:badge",true).send(v.e));
    constexpr uint16_t line=0x1082;
    v.expect(line);
    const int length=v.count(line);
    grip.v[9]-=.8f;
    v.expect(line);
    CHECK(std::abs(v.count(line)-length)>w/40);
}

void display_attachments(View& v) {
    Attachment model;
    // Place the rim at a pixel centre. Rounding the model root before
    // scaling used to move the edge by one row on one of these two paths.
    struct Anchor { int type; float center, scale; };
    for (const auto& point:std::initializer_list<Anchor>{
            {5,.891625f,.46875f},{83,1.6415625f,.5859375f},{139,1.75142578125f,.5859375f}}) {
        const float s=point.scale;
        const double z=Renderer::focal*s*.125/9.5;
        v.reset(spawn(point.type,0,-point.center,z));
        v.update({0,0,32});
        if (point.type==5) v.update({15,0,17});
        Attachment::wear(v.e);
        v.expect(red);
        const auto worn=v.pixels;
        v.reset(spawn(72,0,0,z));
        v.update(Packet{23,7}.stack(1,"test:badge",true).bytes({24,0,5,12,35}).f(s).f(s).f(s));
        v.draw();
        CHECK(v.pixels==worn);
    }
    auto& fixed=model.profile.context[8];
    fixed.v[9]=.375f;
    fixed.v[10]=.25f;
    fixed.v[11]=.5f;
    const Packet item=Packet{23,7}.stack(1,"test:badge",true).bytes({24,0,8});
    v.reset(spawn(72,0,0,4));
    v.update(item);
    v.draw();
    Attachment::at(v,-.375,.25,3.5);
    // A quarter turn moves the pack's back offset onto +X. The display
    // translation is outside the item's half turn and must not flip.
    CHECK((Packet{0x36,1,64,0,0}).send(v.e));
    v.update(Packet{11,35}.f(.25f).f(.5f).f(.75f));
    v.draw();
    Attachment::at(v,-.25,.75,3.875);
    // Nonuniform display scale and a 90-degree right rotation do not
    // commute with the model-space half turn. Keep the two stages distinct.
    v.reset(spawn(72,0,0,4));
    v.update(item);
    v.update(Packet{12,35}.f(2).f(1).f(.5f).bytes({14,36}).f(0).f(0).f(1).f(1));
    v.draw();
    Attachment::at(v,-.5,-.375,3.75);
    v.update({24,0,5});
    v.draw();
    Attachment::at(v,0,0,4); // HEAD on a display does not add a neck
    // Generated items have no quads, but still use the pack's fixed pose.
    v.reset(spawn(72,0,0,4));
    fixed.v[9]=1;
    v.update(Packet{23,7}.stack(1,"test:badge",true,true).bytes({24,0,8}));
    v.expect(blue);
    CHECK(v.pixels[center]==v.base[center] && v.pixels[center+int(Renderer::focal/3.5f)]==blue);
    fixed={};
    v.clear();
}

void scaled_attachments(View& v) {
    Player player;
    player.reset(0,12);
    Player::ScaleUpdate change;
    Packet attribute=Packet{}.var(0x81).var(1).var(1).var(25).d(1).var(3);
    // (1 + .25) * (1 + .2) * (1 - .5) = .75 after all modifiers.
    attribute.text("test:add").d(.25).var(0).text("test:base").d(.2).var(1)
             .text("test:total").d(-.5).var(2);
    auto read=[&](const Packet& p) { return player.ingest(p.data(),p.size(),{},&change); };
    CHECK(read(attribute) && change.id==1 && change.value==.75f);
    for (size_t n=0;n<attribute.size();++n)
        CHECK(!player.ingest(attribute.data(),n,{},&change) && change.id==-1);
    CHECK(!read(Packet(attribute).var(0)) && change.id==-1);
    CHECK(read(Packet{}.var(0x81).var(12).var(1).var(25).d(.5).var(0)) && change.id==-1);
    CHECK(read(Packet{}.var(0x81).var(1).var(1).var(22).d(.1).var(0)) && change.id==-1);
    CHECK(read(Packet{}.var(0x81).var(1).var(1).var(25).d(0).var(0)) && change.value==.0625f);
    CHECK(read(Packet{}.var(0x81).var(1).var(1).var(25).d(32).var(0)) && change.value==16.f);
    Attachment model;
    auto& head=model.profile.context[5];
    head.v[10]=-.625f;
    head.v[11]=.75f;
    CHECK(read(attribute));
    for (const int type:{5,83,155}) {
        v.reset(spawn(type,0,-1,4,0,1,64));
        v.update({0,0,32});
        if (type==5) v.update({15,0,16});
        Attachment::wear(v.e);
        const double factor=type==5 ? 1 : .9375;
        const double y=(type==5 ? 1.6885 : 1.6415625)-.625*.625*factor;
        for (const float scale:{change.value,1.f,1.5f}) {
            v.e.scale(change.id,scale);
            v.draw();
            Attachment::at(v,.75*.625*scale*factor,y*scale-1,4);
        }
        const auto grown=v.pixels;
        v.e.scale(1,std::numeric_limits<float>::infinity());
        v.draw();
        CHECK(v.pixels==grown);
    }
}

void passenger_attachments(View& v) {
    CHECK(Entities::handles(0x69));
    Attachment model;
    auto& pose=model.profile.context[5];
    pose.v[11]=.5f;
    // The passenger's network position is deliberately far from the host.
    // It may arrive first, and an invisible host still has an anchor.
    v.reset(spawn(72,35,11,-7,0,2));
    v.update(Packet{23,7}.stack(1,"test:badge",true).bytes({24,0,5}),2);
    CHECK(spawn(83,0,-1.8,4,0,1).send(v.e));
    v.update({0,0,32},1);
    v.clear();
    const Packet bind{0x69,1,1,2};
    CHECK(bind.send(v.e));
    v.draw();
    Attachment::at(v,0,0,3.5);
    CHECK(v.e.attachment_counts().displays==1 && v.e.attachment_counts().mounted==1);
    CHECK(v.pick()==-1 && v.ray()==-1);
    const auto original=v.pixels;
    const auto location=[](Entities& e,int id,double x,double y,double z) {
        uint16_t item=0;
        double xyz[3]{};
        CHECK(e.label(id,item,xyz)>=0);
        CHECK(std::abs(xyz[0]-x)<1.e-5 && std::abs(xyz[1]-y)<1.e-5 && std::abs(xyz[2]-z)<1.e-5);
    };
    location(v.e,2,0,0,4);
    v.e.scale(1,.5f);
    location(v.e,2,0,-.9,4);
    v.e.scale(2,2.f); // display size comes from metadata, not living attributes
    location(v.e,2,0,-.9,4);
    v.e.scale(1,1.f);
    for (size_t n=0;n<bind.size();++n) CHECK(!v.e.ingest(bind.data(),n));
    for (const auto& bad:std::initializer_list<Packet>{
             {0x69,1,1,1},{0x69,1,2,2,2},{0x69,1,0,1},{0x69,1,1,128},{0x69,2,1,2}})
        CHECK(!bad.send(v.e));
    v.draw();
    CHECK(v.pixels==original);
    // Only the host supplies position. The display has its own rotation.
    CHECK((Packet{0x36,1,128,0,0}).send(v.e));
    v.draw();
    CHECK(v.pixels==original);
    CHECK((Packet{0x36,2,64,0,0}).send(v.e));
    v.draw();
    Attachment::at(v,.5,0,4);
    v.update({6,20,5});
    location(v.e,2,0,-.3,4);
    v.update({6,20,3});
    location(v.e,2,0,-1.2,4);
    v.update({6,20,0});

    // Snapshot interpolation is applied to the host once, regardless of
    // insertion order. The child must not lag an extra frame.
    Entities snapshot;
    CHECK(v.e.capture(snapshot,1000));
    const Packet walk{0x33,1,16,0,0,0,0,0,1};
    CHECK(v.e.ingest(walk.data(),walk.size(),nullptr,1000));
    for (unsigned t:{1000,1035,1080,1170}) {
        CHECK(v.e.capture(snapshot,t));
        uint16_t item=0;
        double xyz[3]{};
        CHECK(snapshot.label(1,item,xyz)==83);
        if (t==1035) CHECK(xyz[0]>0 && xyz[0]<1);
        location(snapshot,2,xyz[0],0,4);
        v.pixels=v.base;
        snapshot.draw(v.renderer,0,0,0,0,0,v.pixels.data(),t);
        Attachment::at(v,xyz[0]+.5,0,4);
        CHECK(snapshot.visible_motion());
    }
    // Multiple parts can share a mount, or stack on a marker. Re-parenting
    // must not let a later clear from the old host remove the new link.
    CHECK(spawn(5,0,0,20,0,3).send(v.e));
    v.update({0,0,32,15,0,16},3);
    CHECK((Packet{0x69,1,3,2,3,99}).send(v.e)); // unknown ID is harmless
    location(v.e,2,1,0,4);
    location(v.e,3,1,0,4);
    CHECK((Packet{0x69,3,1,2}).send(v.e));
    CHECK(!(Packet{0x69,2,1,3}).send(v.e)); // would close a cycle
    v.update({15,0,1},3);
    location(v.e,2,1,.9875,4);
    v.update({15,0,0},3);
    location(v.e,2,1,1.975,4);
    CHECK((Packet{0x69,1,0}).send(v.e));
    CHECK(walk.send(v.e));
    location(v.e,2,1,1.975,4);
    // Removing a host freezes the last anchor. ID reuse does not bind it
    // again. The next relative packet still uses the display's wire base.
    CHECK((Packet{0x4b,1,3}).send(v.e));
    CHECK(spawn(139,-2,-1.95,4,0,3).send(v.e));
    location(v.e,2,1,1.975,4);
    CHECK((Packet{0x33,2,16,0,0,0,0,0,1}).send(v.e));
    location(v.e,2,36,11,-7);
    CHECK((Packet{0x69,3,1,2}).send(v.e));
    location(v.e,2,-2,0,4);
    CHECK(spawn(155,7,0,4,0,3).send(v.e)); // replacement without Remove
    location(v.e,2,-2,0,4);
    CHECK(spawn(72,5,6,7,0,2).send(v.e));
    location(v.e,2,5,6,7);
    location(snapshot,2,1,0,4);
    // A stand riding a living entity uses the host's body angle within
    // the head-turn limit. Metadata head pose is applied on top of it.
    v.reset(spawn(155,0,-3.4885,4));
    v.update({0,0,32});
    CHECK(spawn(5,15,0,1,0,2).send(v.e));
    v.update({0,0,32,15,0,16},2);
    Attachment::wear(v.e,2);
    CHECK(bind.send(v.e));
    pose.v[11]=2;
    CHECK((Packet{0x51,2,64}).send(v.e)); // 90 - 85 + .2*85 = 22
    v.draw();
    Attachment::at(v,.46826,0,2.84102);
    CHECK((Packet{0x36,1,64,0,0}).send(v.e));
    v.draw();
    Attachment::at(v,1.25,0,4);
    // Reusing a mounted passenger ID must not revive its previous parent.
    CHECK(spawn(5,6,7,8,0,2).send(v.e));
    location(v.e,2,6,7,8);
    // A stand mounted at the actor height must have exactly the same
    // anchor as an independently positioned stand, even at subpixel edges.
    for (int kind:{83,155}) {
        v.reset(spawn(kind,0,0,4));
        CHECK(spawn(5,10,0,1,0,2).send(v.e));
        CHECK(bind.send(v.e));
        for (float scale:{.5f,.75f,1.f,1.5f,2.f}) {
            v.e.scale(1,scale);
            uint16_t item=0;
            double at[3]{};
            CHECK(v.e.label(2,item,at)==5 && at[1]==1.8f*scale);
        }
    }
    // Local accessories render only along with the local avatar, and ID
    // zero is a legal host. No extra target in front of the camera.
    v.e.reset(0);
    CHECK(spawn(72).send(v.e));
    v.update(Packet{23,7}.stack(1,"test:badge",true));
    CHECK((Packet{0x69,0,1,1}).send(v.e));
    v.clear();
    v.update({0,0,32},0);
    const Entities::Avatar self{0,-1.8,4,0,0,0,0};
    v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),0,&self);
    Attachment::at(v,0,0,4);
    CHECK(v.pick()==-1 && v.ray()==-1);
    v.e.reset(-1);
    CHECK((Packet{0x69,1,1,2}).send(v.e));
    CHECK(!v.e.count());
    CHECK(!v.e.attachment_counts().displays && !v.e.attachment_counts().mounted);
}

void decorations(View& v) {
    Blocks fixture;
    using Kind=BlockDecorations::Kind;
    BlockDecorations extras;
    extras.count=1;
    auto& item=extras.items[0];
    const auto draw=[&] {
        v.pixels=v.base;
        v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),0,nullptr,&extras);
        CHECK(v.pick()==-1 && v.ray()==-1);
    };
    v.e.reset(-1);
    item={0,0,3.5f,12.25f,1,Kind::piston};
    draw();
    CHECK(v.pixels[center]==red);
    for (auto kind:{Kind::spawner,Kind::trial_spawner}) {
        item={0,0,3,9,30,kind};
        draw();
        CHECK(v.pixels!=v.base && !v.e.count());
    }
    item={0,0,3.5f,12.25f,4,Kind::piston};
    fixture.faces[2].flags=6;
    std::fill_n(fixture.tiles[2].alpha,256,128);
    CHECK(spawn(72,0,0,4).send(v.e));
    v.update(Packet{23,7}.stack(1));
    draw();
    CHECK(v.pixels[center]==uint16_t((15<<11)|(32<<5)));
    extras.count=0;
    draw();
    CHECK(v.pixels[center]==red);
}

struct Skins {
    static constexpr uint16_t color=0x9b5e;
    mob_variants::Entry record{};
    mob_variants::Index index{};
    std::array<uint16_t,mob_variants::bank_words> pixels;
    LayerPart standard{},variant{};
    mob_variants::Layer layer{};
    Skins() {
        pixels.fill(color);
        standard.center={0,.5f,0};
        standard.extent={.25f,.5f,.25f};
        standard.axes[0].x=standard.axes[1].y=standard.axes[2].z=1;
        variant=standard;
        std::fill_n(standard.pixels,384,blue);
        std::fill_n(variant.pixels,384,color);
    }
    void skin(int type,MobVariant meta) {
        record={uint16_t(type),uint16_t(species(type)),meta,0};
        CHECK(mob_variants::valid(record));
        index={reinterpret_cast<const unsigned char*>(&record),pixels.data(),1,{}};
        std::fill(index.first+type+1,std::end(index.first),1);
        mob_variants::active=&index;
    }
    void imported(int type,uint16_t v) {
        CHECK(mob_variants::valid_layer(type,v));
        layer={(uint32_t(type)<<16)|v,{&variant,1,.6f,.6f}};
        mob_variants::layers={&layer,1};
    }
    static void verify(View& view,int type,bool expected=true) {
        view.draw();
        const uint16_t dim=((color&0xf7de)>>1)+((color&0xe79c)>>2);
        if (bool(view.count(color)+view.count(dim))!=expected) {
            std::fprintf(stderr,"entity %d variant expected %d\n",type,expected);
            std::abort();
        }
    }
    ~Skins() {
        mob_variants::active=nullptr;
        mob_variants::layers={};
    }
};

void variants(View& v) {
    Skins skins;
    EntityVariantIds ids;
    ids.add("minecraft:cat_variant",37,"minecraft:tabby");
    ids.add("wolf_variant",37,"rusty");
    ids.add("cow_variant",0,"minecraft:warm");
    ids.add("pig_variant",1,"cold");
    ids.add("chicken_variant",3,"temperate");
    ids.add("frog_variant",9,"warm");
    ids.add("zombie_nautilus_variant",17,"minecraft:warm");
    ids.add("other:cat_variant",37,"black");
    ids.add("cat_variant",38,"other:tabby");
    CHECK(ids.lookup(21,37)==10 && ids.lookup(148,37)==5 && !ids.lookup(21,38));
    CHECK(!ids.lookup(100,0) && !ids.lookup(21,-1));
    const auto base=[&](int type) {
        v.reset(spawn(type,0,-.2,5),ids);
    };
    const auto native=[&](int type,uint16_t variant,Packet fields) {
        base(type);
        if (!fields.empty()) v.update(fields);
        const int pick=v.ray();
        skins.skin(type,{0,0,0,variant});
        skins.verify(v,type);
        CHECK(v.ray()==pick);
        if (mob_variants::valid_layer(type,variant)) {
            LayerPart full=skins.variant;
            std::fill_n(full.pixels,384,green);
            skins.layer={(uint32_t(type)<<16)|variant,{&full,1,.6f,.6f}};
            mob_variants::layers={&skins.layer,1};
            v.expect(green);
            CHECK(v.ray()==pick);
            mob_variants::layers={};
        }
    };
    native(11,0x108,{17,0,8,18,2,1});
    v.update({18,2,0});
    skins.skin(11,{0,0,0,8});
    skins.verify(v,11);
    native(21,0x410a,{19,21,37,17,0,4,22,1,0});
    native(148,0x205,{21,2,50,22,23,37});
    native(26,2,{17,27,3});
    native(30,3,{17,22,0});
    v.reset(spawn(30));
    v.update({17,22,0});
    skins.verify(v,30,false); // No cross-world leakage or invented index 0.
    native(100,1,{18,26,1});
    native(32,1,{17,8,1});
    native(54,0x101,{18,0,32,17,1,1});
    native(57,1,{16,8,1});
    native(66,0x403,Packet{18,1}.var(0x403));
    native(70,3,Packet{9,3}.f(24.5f));
    native(70,2,Packet{9,3}.f(25));
    native(70,1,Packet{9,3}.f(50));
    native(70,0,Packet{9,3}.f(75));
    native(108,99,{17,1,99});
    native(111,0x1b,{17,0,0xfb});
    for (int type:{22,38,41,61,67,91,110,124,128,146}) native(type,0,{});

    for (int type:{28,58,139,153}) {
        preview_layers[type]={&skins.standard,1,.6f,.6f};
        if (type==28) native(28,3,{16,34,3,17,33,0});
        else if (type==58) native(58,1,{16,8,1});
        else {
            base(type);
            const uint8_t key=type==139 ? 18 : 20;
            v.update({key,18,6,9,4});
            skins.skin(type,{6,9,4,0});
            skins.verify(v,type);
            CHECK(!meta({key,18,6,7}).send(v.e));
            skins.verify(v,type);
            v.update({16,8,1});
            skins.skin(type,{6,0,0,0});
            skins.verify(v,type);
            v.update({16,8,0});
            skins.skin(type,{6,9,4,0});
            skins.verify(v,type);
        }
        mob_variants::active=nullptr;
        skins.verify(v,type,false);
        preview_layers[type]={};
    }
    for (int type:{78,134}) {
        const int slot=type==78 ? 27 : trader_llama_skin+2;
        animal_skin[slot]=skins.pixels.data();
        preview_layers[type]={&skins.standard,1,.6f,.6f};
        base(type);
        v.update({20,1,2});
        skins.verify(v,type);
        skins.imported(type,2);
        std::fill_n(skins.variant.pixels,384,green);
        v.expect(green);
        std::fill_n(skins.variant.pixels,384,Skins::color);
        mob_variants::layers={};
        animal_skin[slot]=nullptr;
        preview_layers[type]={};
    }

    const auto mesh=[&](int type,uint16_t variant,Packet fields) {
        preview_layers[type]={&skins.standard,1,.6f,.6f};
        base(type);
        v.update(fields);
        skins.imported(type,variant);
        skins.verify(v,type);
        preview_layers[type]={};
    };
    mesh(7,4,{17,1,4});
    mesh(55,3,{17,25,9});
    mesh(86,1,Packet{17,4}.text("brown"));
    v.update(Packet{17,4}.text("red"));
    skins.verify(v,86,false);
    mesh(88,1,{16,8,1});
    mesh(96,4,{20,0,4,21,0,4});
    v.update({21,0,1});
    skins.verify(v,96,false);
    mesh(98,3,{19,1,3});
    mesh(107,2,{17,1,2});
    mesh(112,16,{18,0,15});
    v.update({18,0,16});
    skins.verify(v,112,false);
    mesh(121,1,{16,0,0});
    mesh(129,1,{18,8,1});
    mesh(136,0xda7,Packet{17,1}.var(0x0d0a0301));
    mesh(138,1,{16,0,1});
    mesh(145,1,{19,1,40});
    mesh(152,2,{20,28,17});

    for (int type:{10,22,27,38,41,61,67,80,91,110,115,117,121,124,127,128,141,146,150}) {
        preview_layers[type]={&skins.variant,1,.6f,.6f};
        base(type);
        skins.verify(v,type);
        preview_layers[type]={};
    }
}

void full_models(View& v) {
    Skins skins;
    // Before the mesh mapping is loaded the legacy UV may be blank across
    // an entire face of the horse's neck and body.
    v.reset(spawn(66,0,-.7,4));
    skins.skin(66,{});
    std::fill_n(skins.pixels.data()+256,64,0);
    v.draw();
    CHECK(!v.count(0));
    skins.pixels.fill(Skins::color);
    mob_variants::active=nullptr;
    std::fill_n(skins.variant.pixels,384,green);
    for (int type:{11,28,57,58,66,70,139,153}) {
        const uint8_t key=type==139 ? 18 : 20;
        const bool villager=type==139 || type==153;
        const MobVariant m=villager ? MobVariant{2,9,4,0} :
            MobVariant{0,0,0,uint16_t(type==11 ? 0x108 : type==28 ? 3 : type==66 ? 0x302 : 1)};
        const uint16_t layer_id=villager ? (2*15+9)*6+4 : m.variant;
        preview_layers[type]={&skins.standard,1,.6f,.6f};
        v.reset(spawn(type,0,-.4,5));
        if (villager) v.update({key,18,2,9,4});
        else if (type==11) v.update({17,0,8,18,2,1});
        else if (type==28) v.update({16,34,3});
        else if (type==66) v.update(Packet{18,1}.var(m.variant));
        else if (type==70) v.update(Packet{9,3}.f(65));
        else v.update({16,8,1});
        const int ray=v.ray();
        v.expect(blue); // Static fallback.
        skins.skin(type,m);
        skins.verify(v,type); // AMV1 is more specific than that fallback.
        skins.imported(type,layer_id);
        v.expect(green); // The exact AVL1 wins over both.
        CHECK(v.ray()==ray && !v.count(blue));
        const auto adult=v.pixels;
        const int area=v.count(green);
        if (villager || type==66) {
            v.update({16,8,1});
            if (villager) {
                v.draw();
                CHECK(!v.count(green));
                skins.imported(type,2*15*6);
            }
            v.expect(green);
            CHECK(v.count(green)<area/2 && v.count(green)>area/8);
            v.update({16,8,0});
            skins.imported(type,layer_id);
            v.draw();
            CHECK(v.pixels==adult);
        }
        mob_variants::layers={};
        skins.verify(v,type);
        mob_variants::active=nullptr;
        preview_layers[type]={};
    }
}

void thin_layers(View& v) {
    Skins skins;
    auto& p=skins.variant;
    p.extent={.25f,.35f,.0005f};
    std::fill_n(p.pixels,384,0);
    for (int i=0;i<64;++i) {
        p.pixels[256+i]=i%8<4 ? blue : 0;
        p.pixels[320+i]=i%8<4 ? red : green;
    }
    preview_layers[5]={&p,1,.6f,.6f};
    v.reset(spawn(5,0,-.9875));
    v.expect(blue);
    CHECK(v.pixels[center-2]==blue && v.pixels[center+2]==v.base[center+2]);
    CHECK((Packet{0x36,1,128,0,0}).send(v.e));
    v.expect(red);
    CHECK(v.pixels[center-2]==green && v.pixels[center+2]==red);
    preview_layers[5]={};
    LayerPart stand[3]{skins.standard,skins.standard,skins.standard};
    stand[0].center={0,.03f,0};
    stand[0].extent={.2f,.03f,.2f};
    stand[1].center={.2f,.6f,0};
    stand[1].extent={.04f,.2f,.04f};
    stand[2].center={.067f,.217f,0};
    stand[2].extent={.04f,.175f,.04f};
    std::fill_n(stand[1].pixels,384,green);
    std::fill_n(stand[2].pixels,384,red);
    preview_layers[5]={stand,3,.6f,.6f};
    v.reset(spawn(5,0,-.95,4));
    v.expect(blue);
    CHECK(!v.count(green) && v.count(red)>0);
    v.update({15,0,12}); // show arms, hide base
    v.expect(green);
    CHECK(!v.count(blue));
    const auto before=v.pixels;
    v.update(Packet{19,9}.f(0).f(0).f(70).bytes({21,9}).f(0).f(0).f(40));
    v.expect(green);
    CHECK(v.pixels!=before);
    v.update({15,0,16});
    v.clear();
    preview_layers[5]={};
    p.center={0,.5f,-.6f};
    p.extent={.08f,.08f,.9f};
    std::fill_n(p.pixels,384,red);
    for (int type:{6,123,135}) {
        preview_layers[type]={&p,1,1.55f,.1f};
        v.reset(spawn(type,0,0,3,0,1,64));
        const int delta=int(Renderer::focal*.16f);
        v.expect(red);
        CHECK(v.pixels[center+delta]==red && v.pixels[center-delta]!=red);
        CHECK((Packet{0x36,1,0,64,0}).send(v.e));
        v.expect(red);
        CHECK(v.pixels[center+delta*w]==red && v.pixels[center-delta*w]!=red);
        preview_layers[type]={};
    }
}

void paintings(View& v) {
    EntityVariantIds ids;
    int index=200;
    for (auto name:mob_variants::paintings)
        ids.add("minecraft:painting_variant",index++,name);
    constexpr auto pool=mob_variant_id(93,"minecraft:pool");
    static_assert(pool!=0);
    CHECK(ids.lookup(93,199+pool)==pool);
    LayerPart parts[2]{};
    for (int i=0;i<2;++i) {
        auto& part=parts[i];
        part.center.x=i ? 1 : -1;
        part.extent={1,1,.0625f};
        part.axes[0].x=part.axes[1].y=part.axes[2].z=1;
        std::fill_n(part.pixels,384,yellow);
        for (int j=0;j<64;++j) part.pixels[320+j]=i ? blue : (j%8<4 ? red : green);
    }
    const mob_variants::Layer layer{(93u<<16)|pool,{parts,2,2.5f,2.f}};
    mob_variants::layers={&layer,1};
    v.reset(spawn(93),ids);
    v.update(Packet{8,12,2,9,30}.var(200+pool)); // Holder uses wire ID + 1.
    v.expect(red);
    const int quarter=int(Renderer::focal/12);
    CHECK(v.pixels[center-3*quarter]==red && v.pixels[center-quarter]==green);
    CHECK(v.pixels[center+quarter]==blue);
    const auto image=v.pixels;
    v.update({8,12,3});
    v.draw();
    CHECK(!v.count(red) && !v.count(blue));
    v.reset(spawn(93,0,0,3,2));
    const auto direct=Packet{9,30,0}.big(2,4).big(1,4).text("minecraft:pool").bytes({0,0});
    v.update(direct);
    v.draw();
    CHECK(v.pixels==image);
    CHECK(!meta({9,30,0,0,0,0,1}).send(v.e));
    v.draw();
    CHECK(v.pixels==image);
    v.update({9,30,1});
    v.draw();
    CHECK(v.pixels!=image);
    mob_variants::layers={};
}

void sprites(View& v) {
    LayerPart panel{};
    std::fill_n(panel.pixels,320,yellow); // No side or rear face can leak.
    for (int i=0;i<64;++i) panel.pixels[320+i]=i%8<4 ? red : green;
    panel.pixels[320]=0;
    for (int type:{37,49,156,44}) {
        preview_layers[type]={&panel,1,.8f,.8f};
        const float size=type==37 ? 2.f : type==49 ? .3f : type==156 ? .5f : .25f;
        const float lift=type==156 ? 0 : type==44 ? .125f : size*.25f;
        v.reset(spawn(type,0,-lift,3,77));
        v.expect(red);
        CHECK(v.pixels[center-1]==red && v.pixels[center]==green && !v.count(yellow));
        const int expected=int(Renderer::focal*size/3+.5f);
        int length=0;
        for (int i=center-w/2;i<center+w/2;++i)
            length+=v.pixels[i]==red || v.pixels[i]==green;
        CHECK(std::abs(length-expected)<=1);
        const auto image=v.pixels;
        CHECK((Packet{0x36,1,64,32,0}).send(v.e));
        v.draw();
        CHECK(v.pixels==image && v.ray()==-1 && v.pick()==-1);
        preview_layers[type]={};
    }
    preview_layers[156]={&panel,1,.8f,.8f};
    constexpr uint16_t line=0x1082;
    v.reset(spawn(156,1,-.3,3,77));
    v.update({8,1,2}); // An attached entity is not the owner.
    v.draw();
    CHECK(!v.count(line));
    CHECK(spawn(155,-1,-.5,3,0,77).send(v.e));
    v.expect(line);
    CHECK((Packet{0x64,77,1}).stack(1053).send(v.e));
    v.expect(line);
    const auto right=v.pixels;
    v.update({15,38,0},77);
    v.expect(line);
    CHECK(v.pixels!=right);
    v.update({0,0,32});
    v.draw();
    CHECK(!v.count(line));
    v.update({0,0,0});
    CHECK((Packet{0x4b,1,77}).send(v.e));
    v.draw();
    CHECK(!v.count(line));
    v.e.reset(0);
    CHECK(spawn(156,1,0,3,0).send(v.e));
    v.expect(line);
    CHECK(v.pick()==-1 && v.ray()==-1);
    preview_layers[156]={};
}

void registry(View& v) {
    // Registry publication and entity decoding use the same map. Failed
    // packets cannot publish a partially changed order.
    live::Registry registry;
    Packet update{7};
    update.text("minecraft:cat_variant").var(2);
    for (auto id:{"minecraft:white","minecraft:black"}) update.text(id).bytes({1,10,0});
    CHECK(!registry.accept(update.data(),update.size()-1));
    CHECK(!registry.variants().lookup(21,0));
    CHECK(registry.accept(update.data(),update.size()));
    CHECK(registry.variants().lookup(21,0)==11 && registry.variants().lookup(21,1)==2);
    {
        Skins skins;
        skins.skin(21,{0,0,0,11});
        v.reset(spawn(21),registry.variants());
        v.update({19,21,0});
        skins.verify(v,21);
    }
    for (int type=0;type<157;++type) {
        v.reset(spawn(type,0,-.1,4,1));
        v.draw();
        v.update({0,0,32});
        v.clear();
        CHECK(v.pick()==-1 && v.ray(true)==-1);
    }
    CHECK(!spawn(157).send(v.e));
}

void split_overlay(View& v) {
    static std::thread worker;
    static unsigned jobs=0;
    const Renderer::Dispatcher dispatch{
        [](void (*fn)(void*),void* p) { ++jobs; worker=std::thread(fn,p); return true; },
        [] { worker.join(); }, []() -> uint32_t { return 0; }
    };
    View split(&dispatch);
    constexpr int rows=h-16;
    const auto paint=[&](View& t) {
        t.terrain(rows);
        t.reset(spawn(72,0,0,.65));
        t.update(Packet{23,7}.stack(2));
        CHECK(spawn(72,0,0,.85,0,2).send(t.e));
        t.update(Packet{23,7}.stack(1),2);
        const unsigned before=jobs;
        t.draw();
        CHECK(t.pixels[center]==red && t.count(green)>0);
        CHECK(std::equal(t.pixels.begin()+w*rows,t.pixels.end(),t.base.begin()+w*rows));
        if (&t==&split) CHECK(jobs==before+1);
    };
    paint(v);
    paint(split);
    CHECK(v.pixels==split.pixels);

    // Turning changes the projected area of the crowd on the left. The
    // isolated player across the gap must never blink out as a result.
    const auto far=spawn(155,-2.05,-.9,6,0,10000);
    Entities alone;
    alone.reset(-1);
    CHECK(far.send(alone));
    for (auto* t:{&v,&split}) {
        t->reset(far);
        for (int i=0;i<842;++i)
            CHECK(spawn(155,.65+(i%25)*.25,-.9,1.6+(i/25)*.5,0,i+1,uint8_t(i*31)).send(t->e));
        CHECK(t->e.count()==843 && !t->e.evictions());
    }
    for (int turn:{-22,-13,0,17,14,-13,-22}) {
        for (auto* t:{&v,&split}) {
            t->yaw=float(turn);
            t->terrain(rows);
            t->draw();
        }
        CHECK(v.pixels==split.pixels);
        CHECK(v.pick()==split.pick());
        auto ref=v.base;
        alone.draw(v.renderer,0,0,0,v.yaw,0,ref.data());
        int seen=0;
        for (size_t i=0;i<ref.size();++i) {
            if (ref[i]==v.base[i]) continue;
            CHECK(v.pixels[i]==ref[i]);
            ++seen;
        }
        CHECK(seen>0);
    }
    v.yaw=0;
    v.terrain();
    v.reset(spawn(155,0,-.9,1.24,0,9999,37));
    v.draw();
    const auto same=v.pixels;
    CHECK(v.pick()==9999);
    for (int i=0;i<850;++i)
        CHECK(spawn(155,0,-.9,1.24,0,i+1,37).send(v.e));
    v.draw();
    CHECK(v.pick()==9999 && same==v.pixels);
    v.e.reset(-1);
    v.clear();
}

void display_samples(Icons& icons) {
    // One unit covers exactly side pixels. Each texel spans an integral
    // number of pixel centres, independent of the renderer's UV arithmetic.
    View v;
    constexpr int side=w/3, cell=side/16;
    static_assert(cell*16==side);
    uint16_t saved[256];
    std::copy_n(icons.hd,256,saved);
    for (int i=0;i<256;++i) {
        const int x=i%16,y=i/16;
        const bool hole=(x==7 || x==8) && (y==7 || y==8);
        icons.hd[i]=hole || y==2 ? 0 : uint16_t(0xa100+i);
    }
    v.reset(spawn(155,0,-.9,4));
    v.draw();
    CHECK(v.pick()==1);
    const auto behind=v.pixels;
    for (int offset:{0,1,2,3,2*cell+1,w/2-1,-w/2+1}) {
        CHECK(spawn(72,-double(offset)/side,0,Renderer::focal/side,0,2).send(v.e));
        v.update(Packet{23,7}.stack(1),2);
        v.draw();
        const int left=w/2-side/2+offset,top=h/2-side/2;
        auto expected=behind;
        for (int y=0;y<side;++y) for (int x=0;x<side;++x) {
            if (unsigned(left+x)>=w) continue;
            const auto color=icons.hd[(y/cell)*16+15-x/cell];
            if (color) expected[(top+y)*w+left+x]=color;
        }
        CHECK(v.pixels==expected);
        CHECK(v.ray()==1 && v.pick()==(offset==2*cell+1 ? -1 : 1));
    }
    std::copy_n(saved,256,icons.hd);
}

void crowd_behind_wall() {
    View v;
    v.x=8.5; v.y=5.5; v.z=2.5;
    Packet air(24,0);
    air[0]=0x2c;
    air[10]=6;
    CHECK(v.world.ingest(air.data(),air.size()));
    const auto block=[&](int x,int y,int state) {
        Packet p{8};
        p.big((uint64_t(x)<<38)|(uint64_t(5)<<12)|y).var(state);
        CHECK(v.world.ingest(p.data(),p.size()));
    };
    for (int y=3;y<=7;++y) for (int x=5;x<=12;++x) block(x,y,1);
    Entities alone;
    alone.reset(-1);
    const auto target=spawn(155,8.5,4.6,6.7,0,1,23);
    CHECK(target.send(alone));
    v.reset(target);
    for (int i=0;i<180;++i)
        CHECK(spawn(155,11.35+(i%6)*.08,4.6,6.1+(i%9)*.12,0,i+2,uint8_t(i*29)).send(v.e));
    // Both a newly opened hole and a change of view invalidate the old
    // tile contents. Keep the target straddling the two centre samples.
    for (int state:{1,0,1,0}) {
        block(8,5,state);
        for (int turn:{0,-9,11,0}) {
            v.yaw=float(turn);
            v.pitch=turn*.32f;
            v.terrain(h-12);
            auto ref=v.base;
            alone.draw(v.renderer,v.x,v.y,v.z,v.yaw,v.pitch,ref.data());
            v.draw();
            CHECK(v.pixels==ref);
            CHECK((ref==v.base)==bool(state));
            CHECK(v.pick()==alone.pick(v.x,v.y,v.z,v.yaw,v.pitch,10));
            if (!turn) CHECK(v.pick()==(state ? -1 : 1));
        }
    }
}

void dense_visibility(View& v) {
    // A row of coincident, opaque front players forces the tiled path.
    // Its exact visible silhouette equals a single copy. Sweep grazing
    // camera angles across the gap to the moving and prone actors beyond.
    Entities sparse;
    sparse.reset(-1);
    v.e.reset(-1);
    for (auto* scene:{&sparse,&v.e}) {
        CHECK(spawn(155,.03,-.92,1.65,0,1,12).send(*scene));
        CHECK(spawn(155,-.44,-.76,3.83,0,2,51).send(*scene));
        CHECK(spawn(155,.4,-.17,4.52,0,3,72).send(*scene));
        CHECK(meta({6,20,3},3).send(*scene));
        CHECK(spawn(155,.17,-1.42,6.34,0,4,195).send(*scene));
    }
    for (int id=5;id<77;++id) CHECK(spawn(155,.03,-.92,1.65,0,id,12).send(v.e));
    for (int turn=-4;turn<=4;++turn) {
        v.pitch=turn*3.71f;
        v.yaw=turn*6.13f;
        v.terrain(h-12);
        auto ref=v.base;
        v.pixels=ref;
        const auto time=uint32_t(1000+turn*120);
        const unsigned boxes=unsigned(turn&1);
        sparse.draw(v.renderer,0,0,0,v.yaw,v.pitch,ref.data(),time,nullptr,nullptr,boxes);
        v.e.draw(v.renderer,0,0,0,v.yaw,v.pitch,v.pixels.data(),time,nullptr,nullptr,boxes);
        CHECK(ref==v.pixels);
        CHECK(v.pick()==sparse.pick(0,0,0,v.yaw,v.pitch,10));
    }
    v.pitch=v.yaw=0;
    v.terrain();
}

void snapshot_motion(View& view) {
    view.yaw=0;
    view.terrain();
    Entities source;
    source.reset(-1);
    auto capture=[&](uint32_t now) { CHECK(source.capture(view.e,now)); };
    auto send=[&](const Packet& p,uint32_t now) { CHECK(source.ingest(p.data(),p.size(),nullptr,now)); };
    const auto x=[](Entities& e,int id) {
        uint16_t item;
        double pos[3]{};
        CHECK(e.label(id,item,pos)==155);
        return pos[0];
    };
    const auto step=[](int id,int blocks=1) {
        return Packet{0x33}.var(id).big(blocks*4096,2).big(0,5);
    };
    for (int i=1;i<=1100;++i) send(spawn(155,0,-.9,3,0,i),0);
    CHECK(!source.presenting());
    capture(90);
    CHECK(source.presenting());
    for (int i=1;i<=1100;++i) send(step(i),100);
    // Position packets do not wait for the previous frame or alter its contents.
    CHECK(x(source,1)==1 && x(view.e,1)==0);
    CHECK(Entities::pick_ray(&source,0,0,0,0,0,1,6)==-1);
    for (uint32_t ms=100;ms<=145;ms+=5) {
        capture(ms);
        CHECK(std::abs(x(view.e,1)-(ms-100)/75.)<1e-5);
        CHECK(x(view.e,1)==x(view.e,1100));
    }
    send(Packet{0x51,1,64},145);
    send(step(1100),150);
    send(Packet{0x4b,1,1},150); // Last moving slot becomes first.
    capture(150);
    CHECK(std::abs(x(view.e,1100)-2./3)<1e-5);
    capture(175);
    CHECK(std::abs(x(view.e,1100)-4./3)<1e-5);
    capture(200);
    CHECK(x(view.e,1100)==2);
    send(step(1100,4),210);
    capture(211);
    CHECK(x(view.e,1100)==6);
    send(Packet{0x7b}.var(1100).d(6.5).d(0).d(3).d(0).d(0).d(0).f(0).f(0).big(0,5),225);
    capture(226);
    CHECK(x(view.e,1100)==6.5);
    source.release_preview();
    CHECK(!source.presenting());
    send(step(1100),230);
    capture(231);
    CHECK(x(view.e,1100)==7.5);
    source.reset(-1);
    send(spawn(155,0,-.9,3,0,1,126),0);
    capture(2);
    // Both angles cross the +/-180 seam and the frame clock wraps.
    send(Packet{0x36,1,129,0,0},UINT32_MAX-24);
    send(Packet{0x51,1,129},UINT32_MAX-24);
    capture(25);
    view.draw();
    const auto halfway=view.pixels;
    view.reset(spawn(155,0,-.9,3,0,1,128));
    view.draw();
    CHECK(halfway==view.pixels);

    send(step(1),100);
    send(spawn(155,-2,-.9,3),110); // ID reuse must never inherit a path.
    capture(111);
    CHECK(x(view.e,1)==-2);
    source.reset(-1);
    send(spawn(72,0,0,1.2),125);
    send(meta(Packet{23,7}.stack(1)),130);
    capture(130);
    std::thread network([&] {
        for (int i=0;i<300;++i) send(meta(Packet{23,7}.stack(i%2+1)),140+i);
        source.reset(-1);
    });
    view.expect(red);
    network.join();
    view.expect(red);
    capture(450);
    view.clear();
}

void swimming(View& v) {
    v.yaw=v.pitch=0;
    v.terrain();
    Entities::Avatar self{0,-.3,4,90,0,0,3};
    const auto draw=[&](uint32_t ms,bool local=false) {
        v.pixels=v.base;
        v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),ms,local ? &self : nullptr);
        int x0=w,x1=0,y0=h,y1=0;
        for (int i=0;i<w*h;++i) if (v.pixels[i]!=v.base[i]) {
            x0=std::min(x0,i%w); x1=std::max(x1,i%w);
            y0=std::min(y0,i/w); y1=std::max(y1,i/w);
        }
        CHECK(x1>x0 && y1>y0);
        return std::pair{x1-x0,y1-y0};
    };
    v.reset(spawn(155,0,-.3,4,0,1,64));
    v.update({6,20,3});
    const auto [length,depth]=draw(0);
    CHECK(length>Renderer::focal*.40f && length>depth*1.7f);
    const auto horizontal=v.pixels;
    CHECK(v.ray()==1);
    CHECK(Entities::pick_ray(&v.e,.60,0,0,0,0,1,6)==-1);
    const auto draw_boxes=[&](bool local) {
        v.pixels=v.base;
        v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),0,local ? &self : nullptr,nullptr,4);
        const int color=local ? 0x57db : 0xffff;
        int x0=w,x1=0,seen=0;
        for (int i=0;i<w*h;++i) if (v.pixels[i]==color && horizontal[i]!=color) {
            x0=std::min(x0,i%w); x1=std::max(x1,i%w);
            if (!(i%4) && !((i/w)%4)) ++seen;
        }
        CHECK(seen>0 && x1-x0<length*.65f);
    };
    const int hit=v.pick();
    draw_boxes(false);
    CHECK(v.pick()==hit);
    draw(0);
    CHECK(v.pixels==horizontal);
    draw(280);
    CHECK(v.pixels!=horizontal);
    draw(1024);
    CHECK(v.pixels==horizontal);
    v.e.reset(1);
    draw(0,true);
    CHECK(v.pixels==horizontal && v.ray()==-1);
    draw_boxes(true);
    CHECK((Packet{0x64,1,0}).stack(1).send(v.e));
    draw(0,true);
    const auto held=v.pixels;
    CHECK(v.count(red)>0);
    draw(300,true);
    CHECK(v.pixels!=held && v.count(red)>0);
    CHECK((Packet{0x64,1,0,0}).send(v.e));
    self.pitch=68;
    const auto [width,height]=draw(1024,true);
    CHECK(height>width && height>depth);
    self.pose=0;
    self.pitch=0;
    draw(1100,true);
    const auto midway=v.pixels;
    const auto upright=draw(1280,true);
    CHECK(upright.second>upright.first && v.pixels!=midway && midway!=horizontal);

    Entities source;
    source.reset(-1);
    CHECK(spawn(155,0,-.3,4,0,1,64).send(source));
    CHECK(source.capture(v.e,10));
    const auto low=meta({0,0,16});
    CHECK(source.ingest(low.data(),low.size(),nullptr,100));
    CHECK(source.capture(v.e,170));
    draw(0);
    CHECK(v.pixels!=horizontal);
    CHECK(source.capture(v.e,250));
    draw(0);
    CHECK(v.pixels==horizontal);
    v.update({0,0,32});
    v.clear();
    v.e.draw(v.renderer,0,0,0,0,0,v.pixels.data(),0,nullptr,nullptr,1);
    CHECK(v.pixels==v.base);
}

void dense_motion() {
    View v;
    v.x=8.5;
    v.y=1.5;
    v.z=1.5;
    Packet air(24,0);
    air[0]=0x2c;
    air[10]=6;
    CHECK(v.world.ingest(air.data(),air.size()));
    v.terrain();
    v.e.reset(-1);
    auto drop=[&](int id) {
        CHECK(spawn(71,8.5,1.4,3,0,id).send(v.e));
        v.update(Packet{8,7}.stack(1),id);
        CHECK(Packet({0x63}).var(id).bytes({0xf9,0xff,0xbf,0xfe,0xff,0xfd}).send(v.e));
    };
    drop(1);
    v.draw();
    const auto before=v.pixels;
    for (int i=0;i<3;++i) v.e.advance_items(v.world);
    v.expect(red);
    const auto after=v.pixels;
    CHECK(after!=before);

    // IDs 1 and 65 used to overwrite the same physics record. Exercise
    // allocation growth, swap-erase and recycling an ID as a different type.
    v.e.reset(-1);
    for (int i=0;i<1500;++i) CHECK(spawn(155,8,1,-5,0,100+i).send(v.e));
    drop(1);
    drop(65);
    CHECK(v.e.count()==1502 && !v.e.evictions());
    for (int i=0;i<3;++i) v.e.advance_items(v.world);
    CHECK(Packet({0x4b,2,65,100}).send(v.e));
    v.draw();
    CHECK(v.pixels==after);
    CHECK(spawn(155,8,1,-5,0,1).send(v.e));
    v.e.advance_items(v.world);
    v.clear();
    drop(1);
    v.draw();
    CHECK(v.pixels==before);
}

void occlusion(View& v) {
    v.x=8.5;
    v.y=1.5;
    v.z=1.5;
    Packet air(24,0);
    air[0]=0x2c;
    air[10]=6;
    CHECK(v.world.ingest(air.data(),air.size()));
    Packet block{8};
    block.big((uint64_t(8)<<38)|(uint64_t(3)<<12)|1).var(1);
    CHECK(v.world.ingest(block.data(),block.size()));
    v.terrain();
    CHECK(v.renderer.depth(w/2,h/2)<2);
    v.reset(spawn(71,8.5,1.375,5));
    v.update(Packet{8,7}.stack(1));
    v.clear();
    v.e.draw(v.renderer,v.x,v.y,v.z,0,0,v.pixels.data(),0,nullptr,nullptr,1);
    CHECK(v.pixels==v.base);
    v.reset(spawn(72,8.5,1.5,5));
    v.update(Packet{23,7}.stack(1));
    v.clear();
    v.reset(spawn(72,8.5,1.5,2.8));
    v.update(Packet{23,7}.stack(1));
    v.expect(red);
    CHECK(v.pixels[center]==red);
}
} // namespace

int main() {
    Icons icons;
    View v;
    items(v);
    displays(v);
    equipment(v);
    armor(v);
    blocks(v);
    item_meshes(v);
    attachments(v);
    hand_attachments(v);
    display_attachments(v);
    scaled_attachments(v);
    passenger_attachments(v);
    decorations(v);
    variants(v);
    full_models(v);
    thin_layers(v);
    paintings(v);
    sprites(v);
    registry(v);
    split_overlay(v);
    dense_visibility(v);
    display_samples(icons);
    crowd_behind_wall();
    dense_motion();
    snapshot_motion(v);
    swimming(v);
    occlusion(v);
    std::printf("entity_visuals %dx%d: ok\n",w,h);
}
