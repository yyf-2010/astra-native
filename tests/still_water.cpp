#include "block_motion.hpp"
#include "renderer.hpp"
#include "world.hpp"
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {
using namespace mc;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"still_water.cpp:%d: %s\n",__LINE__,#x); \
    std::abort(); } } while (false)

struct Motion final : BlockMotion {
    Tile still{},flow{},next{};
    Binding tracks[5];
    Binding* index[5]{};
    Motion() {
        base_count=1;
        slots=index;
        for (unsigned i=1;i<5;++i) index[i]=&tracks[i];
        for (int i=0;i<256;++i) {
            still.pixels[i]=i<128 ? 0x07ff : 0x001f;
            flow.pixels[i]=i%16<8 ? 0x07e0 : 0xffe0;
            next.pixels[i]=0xf800;
            still.alpha[i]=flow.alpha[i]=next.alpha[i]=uint8_t(i);
        }
        advance(0);
    }
    void begin_draw() override { for (auto& t:tracks) t.visible=false; }
    bool advance(uint64_t tick) override {
        bool dirty=false;
        for (unsigned i=0;i<5;++i) {
            const auto* tile=tick%2 ? &next : i%2 ? &still : &flow;
            dirty|=tracks[i].current!=tile && tracks[i].visible;
            tracks[i].current=tile;
        }
        return dirty;
    }
};
std::thread worker;
const Renderer::Dispatcher split{
    [](void (*run)(void*),void* p){ worker=std::thread(run,p); return true; },
    []{ worker.join(); }, []{ return 0u; }};
} // namespace

int main() {
    using namespace mc;
    World world;
    Renderer renderer;
    CHECK(world.init(0,16,1) && renderer.init(&split));
    uint8_t air[24]{0x2c};
    air[10]=6;
    CHECK(world.ingest(air,sizeof air));
    const auto place=[&](unsigned id) {
        // Same isolated cell (8,8,8) as block_visuals.
        uint8_t block[]{8,0,0,2,0,0,0,128,8,uint8_t(id<128 ? id : id|128),uint8_t(id>>7)};
        CHECK(world.ingest(block,sizeof block-(id<128)) && world.block(8,8,8)==id);
    };
    Motion motion;
    // A stationary submerged plant, with its water supplied by the renderer.
    BlockAtlas::State states[2055]{};
    states[2054].count=1;
    const uint16_t ref=0;
    const BlockAtlas::Model model{0,0,1,0};
    const BlockAtlas::Quad face{{{192,192,128,0,0},{192,0,128,0,256},
                                 {64,0,128,256,256},{64,192,128,256,0}},0,0,8};
    const BlockAtlas atlas{states,&ref,&model,&face,&motion.flow,2055};
    preview_blocks=&atlas;
    const auto draw=[&] {
        motion.begin_draw();
        std::vector<uint16_t> image(Renderer::width*Renderer::height);
        renderer.render(world,8.5,9.8,6,0,28,image.data());
        CHECK(renderer.frame_ready());
        return image;
    };
    place(86);
    const auto fallback=draw();
    motion.remember_water();
    preview_motion=&motion;
    for (unsigned id:{86,89,94,5518,2054}) { // source, flow, falling, wet ladder, seagrass
        place(id);
        motion.advance(0);
        const auto first=draw();
        CHECK(motion.advance(1));
        const auto later=draw();
        unsigned diff=0;
        for (size_t i=0;i<first.size();++i) diff+=first[i]!=later[i];
        CHECK(diff>0);
        CHECK(set_preview_water_static(true) && !set_preview_water_static(true));
        CHECK(draw()==first && !motion.advance(2) && !motion.advance(3) && draw()==first);
        CHECK(set_preview_water_static(false) && draw()==later);
        std::printf("state %u: %u changed pixels, static 0\n",id,diff);
    }
    set_preview_water_static(true);
    motion.index[0]=&motion.tracks[0]; // Animate the plant inside the static water.
    const auto plant=draw();
    CHECK(motion.advance(4) && draw()!=plant);
    place(102); // Lava and entity samples still use the running clock.
    const auto lava=draw();
    CHECK(motion.advance(5) && draw()!=lava);
    motion.begin_draw();
    CHECK(fluid_tile(false,true)==&motion.next && motion.advance(6));
    CHECK(fluid_tile(false,true)==&motion.flow);
    preview_motion=nullptr;
    place(86);
    CHECK(draw()==fallback);
    preview_blocks=nullptr;
    set_preview_water_static(false);
}
