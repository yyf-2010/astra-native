#include "entities.hpp"
#include "wire.hpp"
#include "world.hpp"

#include <algorithm>
#include <bit>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <thread>
#include <vector>

namespace {
using namespace mc;
constexpr int w=Renderer::width, h=Renderer::height;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr,"still_swim:%d: %s\n",__LINE__,#expr); std::abort(); \
} } while (false)

// Synthetic players only. No client, resource packs or recorded frames.
using Bytes=std::vector<uint8_t>;
void feed(Entities& e,const Bytes& bytes,uint32_t ms=0) {
    CHECK(e.ingest(bytes.data(),bytes.size(),nullptr,ms));
}
void spawn(Entities& e,int id,double x,double z,uint8_t yaw=64,uint8_t pitch=0,bool swim=true) {
    uint8_t key[5];
    const auto n=encode(id,key);
    Bytes p{1};
    p.insert(p.end(),key,key+n);
    p.resize(p.size()+16);
    p.insert(p.end(),{0x9b,1}); // player
    for (double value:{x,-.3,z}) {
        const auto bits=std::bit_cast<uint64_t>(value);
        for (int i=7;i>=0;--i) p.push_back(uint8_t(bits>>(8*i)));
    }
    p.insert(p.end(),{0,pitch,yaw,yaw,0});
    feed(e,p);
    if (swim) {
        Bytes pose{0x61};
        pose.insert(pose.end(),key,key+n);
        pose.insert(pose.end(),{6,20,3,255});
        feed(e,pose);
    }
}

struct Screen {
    World world;
    Renderer renderer;
    std::vector<uint16_t> base, pixels;
    explicit Screen(const Renderer::Dispatcher* dispatch=nullptr):base(w*h) {
        CHECK(world.init(0,16,1));
        CHECK(renderer.init(dispatch));
        renderer.render(world,0,0,0,0,0,base.data());
        CHECK(renderer.frame_ready());
    }
    uint64_t draw(const Entities& e,uint32_t ms,const Entities::Avatar* self=nullptr) {
        pixels=base;
        e.draw(renderer,0,0,0,0,0,pixels.data(),ms,self);
        CHECK(pixels!=base);
        uint64_t hash=14695981039346656037ull;
        for (const auto pixel:pixels) hash=(hash^pixel)*1099511628211ull;
        return hash;
    }
    // A red head on a green body distinguishes climbing from diving.
    double head_row() const {
        double sum=0;
        int count=0;
        for (int i=0;i<w*h;++i) if (pixels[i]!=base[i] && (pixels[i]&0xf800)) {
            sum+=i/w;
            ++count;
        }
        CHECK(count>0);
        return sum/count;
    }
    void check_length() const {
        int left=w,right=0,top=h,bottom=0;
        for (int i=0;i<w*h;++i) if (pixels[i]!=base[i]) {
            left=std::min(left,i%w); right=std::max(right,i%w);
            top=std::min(top,i/w); bottom=std::max(bottom,i/w);
        }
        CHECK(right-left>Renderer::focal*.40f && bottom-top>Renderer::focal*.10f);
        CHECK(right-left>1.7f*(bottom-top));
    }
};

void local(Screen& s) {
    PlayerSkin skin{};
    skin.key=123;
    std::fill_n(skin.pixels,384,0xf800);
    std::fill(skin.pixels+384,std::end(skin.pixels),0x07e0);
    player_skins[skin_bucket(skin.key)]=&skin;
    Entities e;
    e.reset(7);
    Entities::Avatar a{0,-.3,4,90,0,skin.key,3};
    const auto draw=[&](uint32_t ms) { return s.draw(e,ms,&a); };
    const auto first=draw(0), next=draw(279);
    CHECK(first!=next && e.visible_motion());
    set_preview_swim_static(true);
    const auto level=draw(0);
    s.check_length();
    const auto row=s.head_row();
    for (uint32_t ms:{81u,279u,1701u,UINT32_MAX,17u})
        CHECK(draw(ms)==level && !e.visible_motion());
    a.pitch=-67.5f;
    const auto up=draw(32);
    CHECK(e.visible_motion() && s.head_row()<row-h*.06);
    CHECK(draw(112)==up && !e.visible_motion());
    a.pitch=67.5f;
    const auto down=draw(128);
    CHECK(e.visible_motion() && s.head_row()>row+h*.06);
    CHECK(up!=down && up!=level && down!=level);
    a.pitch=0;
    CHECK(draw(140)==level);
    a.yaw=-90;
    CHECK(draw(150)!=level && e.visible_motion());
    a.yaw=90;
    CHECK(draw(155)==level);
    a.x=.5;
    CHECK(draw(160)!=level && e.visible_motion());
    a.x=0;
    CHECK(draw(200)==level);
    a.pose=0;
    const auto leaving=draw(275);
    CHECK(e.visible_motion());
    const auto standing=draw(350);
    CHECK(standing!=level && leaving!=level && leaving!=standing);
    a.pose=3;
    CHECK(draw(425)==leaving && e.visible_motion());
    CHECK(draw(500)==level);
    CHECK(draw(520)==level && !e.visible_motion());

    // Equipment follows the same arm, even on a slim skin.
    ItemCache tiles[texture_count]{};
    ItemTile tile{};
    std::fill_n(tile.texels,64,0x001f);
    tiles[1]=&tile;
    item_tiles=tiles;
    skin.slim=true;
    a.yaw=135;
    const auto empty=draw(550);
    feed(e,{0x64,7,0,1,1,0,0});
    const auto held=draw(565);
    CHECK(held!=empty && draw(949)==held && !e.visible_motion());
    feed(e,{0x64,7,0,0});
    item_tiles=nullptr;
    skin.slim=false;
    a.yaw=90;
    set_preview_swim_static(false);
    CHECK(draw(1024)==first && draw(1303)==next && e.visible_motion());
    std::printf("self level/up/down %016" PRIx64 " %016" PRIx64 " %016" PRIx64 "\n",level,up,down);
    player_skins[skin_bucket(skin.key)]=nullptr;
}

void remote(Screen& s) {
    Entities source,frame;
    source.reset(-1);
    spawn(source,1,0,4);
    const auto draw=[&](uint32_t ms) {
        CHECK(source.capture(frame,ms));
        return s.draw(frame,ms);
    };
    const auto animated=draw(215);
    CHECK(draw(268)!=animated && frame.visible_motion());
    set_preview_swim_static(true);
    const auto level=draw(300);
    s.check_length();
    CHECK(draw(712)==level && !frame.visible_motion());
    CHECK(frame.pick(0,0,0,0,0,6)==1);
    CHECK(Entities::pick_ray(&source,0,0,0,0,0,1,6)==1);
    CHECK(Entities::pick_ray(&source,.6,0,0,0,0,1,6)==-1);
    CHECK(Entities::pick_ray(&source,0,.4,0,0,0,1,6)==-1);
    source.hurt(1,800);
    CHECK(draw(810)!=level && frame.visible_motion());
    CHECK(draw(1240)==level && !frame.visible_motion());

    // Horizontal and vertical motion still interpolate, including the
    // existing short wake-up window for a viewer polling at low rate.
    feed(source,{0x33,1,8,0,4,0,0,0,0},1300);
    const auto mid=draw(1330);
    CHECK(mid!=level && frame.visible_motion());
    const auto moved=draw(1400);
    CHECK(moved!=mid && moved!=level && frame.visible_motion());
    CHECK(draw(2600)==moved && !frame.visible_motion());
    feed(source,{0x36,1,64,208,0},2700);
    const auto up=draw(2800);
    CHECK(up!=moved && frame.visible_motion());
    feed(source,{0x36,1,64,48,0},4100);
    const auto down=draw(4200);
    CHECK(down!=up && down!=moved && frame.visible_motion());
    CHECK(draw(5400)==down && !frame.visible_motion());
    feed(source,{0x51,1,0},5500);
    CHECK(draw(5600)!=down && frame.visible_motion());

    source.reset(-1);
    spawn(source,1,0,4,64,0,false);
    const auto upright=draw(6000);
    feed(source,{0x61,1,0,0,16,255},6100); // swim flag without explicit pose
    const auto entering=draw(6175);
    CHECK(entering!=level && entering!=upright && frame.visible_motion());
    CHECK(draw(6250)==level && frame.visible_motion());
    CHECK(draw(7500)==level && !frame.visible_motion());
    set_preview_swim_static(false);
    CHECK(draw(8192+215)==animated && frame.visible_motion());

    // The same standing, walking and jumping frames must survive toggling.
    feed(source,{0x61,1,0,0,0,255},8500);
    CHECK(draw(9900)==upright);
    feed(source,{0x33,1,8,0,0,0,0,0,1},10000);
    const auto walk=draw(10040);
    set_preview_swim_static(true);
    CHECK(draw(10040)==walk && walk!=upright && frame.visible_motion());
    const auto grounded=draw(10099);
    feed(source,{0x33,1,0,0,8,0,0,0,0},10100);
    const auto jump=draw(10160);
    set_preview_swim_static(false);
    CHECK(draw(10160)==jump && jump!=grounded && frame.visible_motion());
}

void crowd(Screen& serial) {
    static std::thread worker;
    static unsigned jobs=0;
    const Renderer::Dispatcher dispatch{
        [](void (*fn)(void*),void* data) {
            ++jobs;
            worker=std::thread([=] {
                set_preview_swim_static(false); // the caller's snapshot must win
                fn(data);
            });
            return true;
        },
        [] { worker.join(); }, []() -> uint32_t { return 0; }
    };
    Screen split(&dispatch);
    Entities e;
    e.reset(7);
    set_preview_swim_static(true);
    spawn(e,1,-4,14);
    const auto far=serial.draw(e,1);
    CHECK(serial.draw(e,273)==far && !e.visible_motion());
    const Entities::Avatar self{0,-.3,4,90,0,0,3};
    serial.draw(e,300,&self);
    const auto alone=serial.pixels;
    for (int i=0;i<720;++i)
        spawn(e,i+10,1.6+(i%24)*.24,3+(i/24)*.45,uint8_t(i*31),uint8_t(i%65-32));
    CHECK(e.count()==721 && !e.evictions());
    const auto still=serial.draw(e,320,&self);
    CHECK(serial.pixels!=alone && !e.visible_motion());
    const auto check_right=[&](const Screen& s) {
        for (int y=0;y<h;++y)
            CHECK(std::equal(alone.begin()+y*w+w/2,alone.begin()+(y+1)*w,s.pixels.begin()+y*w+w/2));
    };
    check_right(serial);
    for (uint32_t ms:{367u,1011u,2047u,3017u}) {
        const auto before=jobs;
        CHECK(split.draw(e,ms,&self)==still && jobs==before+1);
        CHECK(split.pixels==serial.pixels && !e.visible_motion());
    }
    set_preview_swim_static(false);
    CHECK(split.draw(e,3184,&self)!=still && e.visible_motion());
    CHECK(serial.draw(e,3184,&self)!=still && serial.pixels==split.pixels);

    // Only the left worker sees this movement. The distant swimmer on
    // the right must remain pixel-identical while the motion hint wakes.
    set_preview_swim_static(true);
    Entities frame;
    CHECK(e.capture(frame,3200));
    CHECK(split.draw(frame,3200,&self)==still && !frame.visible_motion());
    feed(e,{0x33,10,2,0,0,0,0,0,0},3210);
    CHECK(e.capture(frame,3250));
    CHECK(split.draw(frame,3250,&self)!=still && frame.visible_motion());
    check_right(split);
    set_preview_swim_static(false);
    std::printf("far/crowd %016" PRIx64 " %016" PRIx64 "\n",far,still);
}
} // namespace

int main() {
    Screen serial;
    local(serial);
    remote(serial);
    crowd(serial);
}
