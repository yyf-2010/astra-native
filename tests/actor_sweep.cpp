// Private acceptance probe. Feed protocol IDs, dimensions and numeric metadata
// on stdin. Tests the actual registry, spawn and update decoders and rasterizer.
#include "preview_skins.hpp"
#include "live_wire.hpp"
#include "world.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace {
using namespace mc;
constexpr int w=Renderer::width,h=Renderer::height;
struct Packet : std::vector<uint8_t> {
    using std::vector<uint8_t>::vector;
    Packet& var(int32_t n) {
        uint8_t data[5]; const auto count=encode(n,data);
        insert(end(),data,data+count); return *this;
    }
    Packet& real(double n) {
        const auto raw=std::bit_cast<uint64_t>(n);
        for (int i=7;i>=0;--i) push_back(uint8_t(raw>>(i*8)));
        return *this;
    }
    Packet& text(std::string_view value) {
        var(int(value.size()));
        insert(end(),value.begin(),value.end());
        return *this;
    }
    void send(Entities& e) const { assert(e.ingest(data(),size())); }
};

struct Record {
    int type=0,first=0,second=0,third=0;
    double width=1,height=1;
    bool read() {
        int n=std::scanf("%d %lf %lf %d %d %d",&type,&width,&height,&first,&second,&third);
        if (n==EOF) return false;
        assert(n==6 && type>=0 && type<157 && width>=0 && height>=0 && width<=64 && height<=64);
        return true;
    }
};

struct Actors {
    live::Registry registry;
    World world;
    Renderer renderer;
    Entities entities;
    std::vector<uint16_t> sky=std::vector<uint16_t>(w*h),pixels;
    Actors() {
        assert(world.init(0,16,1) && renderer.init());
        renderer.render(world,0,0,0,0,0,sky.data());
        assert(renderer.frame_ready());
        Packet paintings{7};
        paintings.text("minecraft:painting_variant").var(51);
        for (auto name:mob_variants::paintings)
            paintings.text(name).insert(paintings.end(),{1,10,0});
        assert(registry.accept(paintings.data(),paintings.size()));
    }
    void draw(const Record& row,uint8_t yaw,uint8_t pitch=0,double distance=0) {
        entities.reset(-1,registry.variants());
        int type=row.type;
        double width=row.width,height=row.height;
        double z=std::clamp(std::max(width,height)*1.44,.88,28.);
        if (type==15 || type==72 || type==60 || type==73 || type==71) z=2.0;
        if (type==93) z=5.1;
        if (type==156 || type==49) z=1.4;
        Packet p{1,1};
        p.resize(18);
        const double x=type==15 ? -.5 : 0;
        double y=type==15 ? -.5 : type==72 || type==93 || type==60 || type==73 ? 0 : -.5*height;
        const int data=type==51 ? row.first : type==60 || type==73 || type==93 ? 2 : 0;
        p.var(type).real(x).real(y).real(distance ? distance : z).var(0).push_back(pitch);
        p.push_back(yaw); p.push_back(yaw);
        p.var(data).send(entities);
        Packet fields{0x61,1};
        if (type==139 || type==153)
            fields.var(type==139 ? 18 : 20).var(18).var(row.first).var(row.second).var(row.third);
        if (type==15) fields.var(23).var(14).var(row.first);
        if (type==93) fields.var(8).var(12).var(2).var(9).var(30).var(row.first+1);
        if (type==71 || type==72 || type==60 || type==73 || type==92)
            fields.var(type==72 ? 23 : type==60 || type==73 ? 9 : 8).var(7)
                  .var(1).var(row.first).var(0).var(0);
        if (fields.size()>2) { fields.push_back(255); fields.send(entities); }
        pixels=sky;
        entities.draw(renderer,0,0,0,0,0,pixels.data(),1250);
    }
    void materials() {
        // Verify every real selector before testing the selected record in
        // isolation. No need to reverse or export private resource names.
        const auto* icons=preview_icons;
        const auto* hd=preview_hd_indices;
        const size_t count=preview_icon_count;
        auto* animated=icon_motion;
        const auto bank=preview_objects;
        assert(bank.geometry && bank.geometry->count==count+1 && hd && icons);
        std::puts("record,kind,mesh,icon_pixels,pixels,palette,crc");
        std::array<unsigned,65536> colors{};
        for (unsigned i=0;i<count;++i) {
            const auto& e=icons[i];
            Inventory::Slot probe{};
            probe.id=1; probe.icon_model=e.key; probe.icon_option=e.option;
            probe.icon_number=e.kind==1; probe.icon_value=e.threshold;
            uint16_t slot=0;
            const uint16_t* detail=nullptr;
            const auto* icon=preview_icon(probe,&detail,&slot);
            const auto* frame=animated ? animated->sample(i) : nullptr;
            assert(slot==i+1 && icon==&e.tile &&
                   detail==(frame ? frame->pixels : preview_hd_tiles+hd[i]*256u));
            const auto coverage=std::count_if(detail,detail+256,[](uint16_t v){return v!=0;});
            IconEntry selected{1,0,0,0,e.tile};
            preview_icon_count=1;
            preview_icons=&selected;
            preview_hd_indices=hd+i;
            icon_motion=nullptr;
            BlockAtlas atlas=*bank.geometry;
            BlockAtlas::State states[2]={{},atlas.states[slot]};
            atlas.states=states; atlas.count=2;
            preview_objects={&atlas,bank.poses+i,bank.profiles};
            unsigned changed=0, palette=0;
            unsigned long crc=0;
            for (const auto yaw:{128,93,14}) {
                draw({72,1,0,0,1,1},uint8_t(yaw),yaw==128 ? 0 : 19,yaw==14 ? 3. : 2.);
                crc=crc32(crc,reinterpret_cast<const unsigned char*>(pixels.data()),unsigned(w*h*2));
                for (int k=0;k<w*h;++k) if (pixels[k]!=sky[k]) {
                    ++changed;
                    if (colors[pixels[k]]!=slot) {
                        ++palette;
                        colors[pixels[k]]=slot;
                    }
                }
            }
            std::printf("%u,%u,%d,%d,%u,%u,%08lx\n",slot,e.kind,int(states[1].count),
                        int(coverage),changed,palette,crc);
            preview_objects=bank; preview_icons=icons;
            preview_icon_count=count; preview_hd_indices=hd; icon_motion=animated;
        }
    }
    void check() {
        std::array<unsigned,65536> used{};
        unsigned line=0;
        std::puts("id,first,second,third,changed,palette,crc");
        Record row;
        while (row.read()) {
            unsigned changed=0,palette=0;
            unsigned long crc=0;
            ++line;
            for (const auto yaw:{128,98}) {
                draw(row,uint8_t(yaw));
                crc=crc32(crc,reinterpret_cast<const unsigned char*>(pixels.data()),unsigned(w*h*2));
                for (int i=0;i<w*h;++i) if (pixels[i]!=sky[i]) {
                    ++changed;
                    if (used[pixels[i]]!=line) { ++palette; used[pixels[i]]=line; }
                }
            }
            std::printf("%d,%d,%d,%d,%u,%u,%08lx\n",row.type,row.first,row.second,row.third,
                        changed,palette,crc);
        }
    }
    void drop_views() {
        // The drop rotates with the simulation clock, not the spawn yaw.
        // Two horizontal samples can hide a log end, an anvil top or a piston.
        // Keep the centre fixed while changing the eye and projection together.
        constexpr int items=1504;
        struct Viewport { float pitch; uint32_t time; };
        constexpr Viewport views[]={{0,1250},{47,2130},{-38,3110}};
        struct Sample {
            std::array<unsigned long,3> crc{};
            std::array<unsigned,3> count{};
            unsigned long combined=0;
        };
        std::vector<Sample> data(items);
        for (unsigned v=0;v<3;++v) {
            const auto angle=views[v].pitch;
            const double radians=angle*std::acos(-1.)/180.;
            const double ey=1.25*std::sin(radians),ez=2.-1.25*std::cos(radians);
            renderer.render(world,0,ey,ez,0,angle,sky.data());
            assert(renderer.frame_ready());
            for (int i=0;i<items;++i) {
                entities.reset(-1,registry.variants());
                Packet p{1,1};
                p.resize(18);
                p.var(71).real(0).real(-.125).real(2).var(0);
                p.insert(p.end(),{0,128,128});
                p.var(0).send(entities);
                Packet fields{0x61,1};
                fields.var(8).var(7).var(1).var(i+1).var(0).var(0).push_back(255);
                fields.send(entities);
                pixels=sky;
                entities.draw(renderer,0,ey,ez,0,angle,pixels.data(),views[v].time);
                auto& d=data[i];
                const auto* raw=reinterpret_cast<const unsigned char*>(pixels.data());
                d.crc[v]=crc32(0,raw,unsigned(w*h*2));
                d.combined=crc32(d.combined,raw,unsigned(w*h*2));
                for (int k=0;k<w*h;++k) d.count[v]+=pixels[k]!=sky[k];
            }
        }
        std::puts("item,front,above,below,front_pixels,above_pixels,below_pixels,crc");
        for (int i=0;i<items;++i) {
            const auto& d=data[i];
            std::printf("%d,%08lx,%08lx,%08lx,%u,%u,%u,%08lx\n",i+1,d.crc[0],d.crc[1],d.crc[2],
                        d.count[0],d.count[1],d.count[2],d.combined);
        }
    }
    void sheet() {
        std::vector<Record> rows;
        Record row;
        while (row.read()) { rows.push_back(row); assert(rows.size()<=128); }
        const int columns=std::min(4,int(rows.size()));
        assert(columns>0);
        const int lines=(int(rows.size())+columns-1)/columns;
        std::printf("P6\n%d %d\n255\n",w*columns,h*lines);
        std::vector<unsigned char> band(3*w*h*columns);
        for (int y=0;y<lines;++y) {
            std::fill(band.begin(),band.end(),0);
            for (int x=0;x<columns && y*columns+x<int(rows.size());++x) {
                draw(rows[y*columns+x],112);
                for (int i=0;i<w*h;++i) {
                    auto* dst=band.data()+3*((i/w*columns+x)*w+i%w);
                    const auto c=pixels[i];
                    dst[0]=uint8_t((c>>11)*255/31);
                    dst[1]=uint8_t(((c>>5)&63)*255/63);
                    dst[2]=uint8_t((c&31)*255/31);
                }
            }
            assert(std::fwrite(band.data(),band.size(),1,stdout)==1);
        }
    }
};
} // namespace

int main(int argc,char** argv) {
    if (argc<2 || setenv("ASTRA_PACK_DIR",argv[1],1)) return 2;
    astra::PreviewSkins assets;
    const auto count=assets.load();
    if (!count || !preview_blocks || !preview_hd_tiles || !mob_variants::active ||
        !mob_variants::layers.count || !preview_layers[2].parts) return 1;
    unsigned layers=0;
    for (auto& layer:preview_layers) layers+=layer.count>0;
    std::fprintf(stderr,"actors: %u layers, %u variants, %zu icons, %u states\n",
                 layers,unsigned(mob_variants::layers.count),preview_icon_count,preview_blocks->count);
    auto probe=std::make_unique<Actors>();
    if (argc>2 && !std::strcmp(argv[2],"--materials")) probe->materials();
    else if (argc>2 && !std::strcmp(argv[2],"--drop-views")) probe->drop_views();
    else if (argc>2 && !std::strcmp(argv[2],"--sheet")) probe->sheet();
    else probe->check();
    assets.release();
    assert(!preview_blocks && !preview_motion && !preview_icons && !mob_variants::active &&
           !mob_variants::layers.count && !preview_layers[2].parts && !preview_objects.geometry &&
           !preview_gear::active && !preview_actor_index.data && !icon_motion && !object_motion);
}
