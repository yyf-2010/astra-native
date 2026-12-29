// Offline compatibility sweep. The map contains a single block and full
// sky light. No network, world save, recorded packets or server strings.
#include "blocks.hpp"
#include "preview_blocks.hpp"
#include "renderer.hpp"
#include "world.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
using Image=std::vector<uint16_t>;
using Bytes=std::vector<uint8_t>;
constexpr int w=mc::Renderer::width,h=mc::Renderer::height;
struct TestWorld {
    mc::Renderer renderer;
    mc::World world;
    Image pixels=Image(w*h);
    TestWorld() {
        assert(renderer.init() && world.init(0,16,1));
        Bytes chunk(18);
        chunk[0]=0x2c; chunk[10]=6;
        chunk.insert(chunk.end(),{1,0,0,0,0,0,0,0,2,0,0,0,1,0x80,0x10});
        chunk.resize(chunk.size()+2048,255);
        chunk.push_back(0);
        assert(world.ingest(chunk.data(),chunk.size()));
        assert(world.light(8,8,8)==15);
    }
    void set(int id) {
        Bytes packet{8};
        const uint64_t pos=(uint64_t(8)<<38)|(uint64_t(8)<<12)|8;
        for (int i=7;i>=0;--i) packet.push_back(uint8_t(pos>>(i*8)));
        for (int v=id;;v>>=7) {
            packet.push_back(uint8_t((v&127)|(v>=128 ? 128 : 0)));
            if (v<128) break;
        }
        assert(world.ingest(packet.data(),packet.size()) && world.block(8,8,8)==id);
    }
    void render(bool reverse) {
        constexpr double angle=3.141592653589793/180.;
        const float yaw=reverse ? 212 : 32, pitch=reverse ? -26 : 26;
        const double horizontal=1.84*std::cos(pitch*angle);
        renderer.render(world,8.5+horizontal*std::sin(yaw*angle),8.5+1.84*std::sin(pitch*angle),
                        8.5-horizontal*std::cos(yaw*angle),yaw,pitch,pixels.data());
        assert(renderer.frame_ready());
    }

    void sweep() {
        Image empty[2];
        for (int i=0;i<2;++i) { render(i); empty[i]=pixels; }
        std::puts("id,material,old_color,collision_boxes,waterlogged,liquid,models,faces,tiles,cutout,translucent,kind,pixels,depth_pixels,palette,crc");
        std::array<int,65536> colors{},tiles{};
        for (int id=0;id<29671;++id) {
            set(id);
            const auto old=mc::block_visual(id);
            const auto* state=mc::block_model(id);
            unsigned faces=0,unique=0,cutout=0,glass=0;
            unsigned painted=0,depth=0,palette=0;
            unsigned long crc=0;
            if (state) {
                const auto& atlas=*mc::preview_blocks;
                for (unsigned i=0;i<state->count;++i) {
                    const auto& m=atlas.models[atlas.refs[state->first+i]];
                    faces+=m.count;
                    for (unsigned j=0;j<m.count;++j) {
                        const auto& q=atlas.faces[m.first()+j];
                        if (tiles[q.tile]!=id+1) { ++unique; tiles[q.tile]=id+1; }
                        cutout+=q.cutout();
                        glass+=q.translucent();
                    }
                }
            }
            for (int side=0;side<2;++side) {
                render(side);
                const auto* z=renderer.depth_image();
                assert(z);
                for (int i=0;i<w*h;++i) {
                    assert(z[i]>=mc::Renderer::near_clip);
                    if (std::isfinite(z[i])) ++depth;
                    if (pixels[i]==empty[side][i]) continue;
                    ++painted;
                    if (colors[pixels[i]]!=id+1) { ++palette; colors[pixels[i]]=id+1; }
                }
                crc=crc32(crc,reinterpret_cast<const unsigned char*>(pixels.data()),unsigned(pixels.size()*2));
            }
            const char* kind=!state ? "native" : state->hidden() ? "empty" :
                state->opaque() ? "opaque" : "detail";
            std::printf("%d,%u,%u,%u,%d,%d,%u,%u,%u,%u,%u,%s,%u,%u,%u,%08lx\n",id,
                unsigned(old.material),unsigned(old.color),unsigned(old.count),int(old.waterlogged),
                int(mc::liquid(id)),state ? unsigned(state->count) : 0,faces,unique,cutout,glass,
                kind,painted,depth,palette,crc);
        }
    }
    // Optional contact sheet of explicitly selected states in a private
    // scratch directory. The default sweep exports only numeric statistics.
    void sheet(int count,char** ids) {
        const int columns=std::min(count,4),rows=(count+columns-1)/columns;
        std::printf("P6\n%d %d\n255\n",w*columns,h*rows);
        std::vector<unsigned char> row(w*h*3*columns);
        for (int y=0;y<rows;++y) {
            std::fill(row.begin(),row.end(),0);
            for (int x=0;x<columns && y*columns+x<count;++x) {
                char* end=nullptr;
                const long id=std::strtol(ids[y*columns+x],&end,10);
                assert(end && !*end && id>=0 && id<29671);
                set(int(id)); render(false);
                for (int i=0;i<w*h;++i) {
                    const auto p=pixels[i];
                    auto* dst=row.data()+3*((i/w*columns+x)*w+i%w);
                    dst[0]=uint8_t((p>>11)*255/31);
                    dst[1]=uint8_t(((p>>5)&63)*255/63);
                    dst[2]=uint8_t((p&31)*255/31);
                }
            }
            assert(std::fwrite(row.data(),row.size(),1,stdout)==1);
        }
    }
};
} // namespace

int main(int argc,char** argv) {
    if (argc<2) return 2;
    astra::PreviewBlocks blocks;
    if (std::strcmp(argv[1],"-")) {
        const int root=open(argv[1],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if (root<0 || blocks.load(root)!=29671) return 1;
        close(root);
    }
    TestWorld scene;
    if (argc==2) scene.sweep();
    else scene.sheet(argc-2,argv+2);
}
