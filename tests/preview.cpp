#include "preview_skins.hpp"
#include "spatial_frame.hpp"
#include "entities.hpp"
#include "renderer.hpp"
#include "scene.hpp"
#include "preview_hud.hpp"
#include "menu_labels.hpp"
#include "world.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

namespace {
namespace fs=std::filesystem;
using Bytes=std::vector<uint8_t>;
using Image=std::vector<uint16_t>;
void write_bank(const fs::path& path, uint32_t generation, uint16_t color, bool valid=true) {
    std::array<uint16_t,1536> texels;
    texels.fill(color);
    const uint32_t crc=crc32(0,reinterpret_cast<const Bytef*>(texels.data()),sizeof(texels)) ^ uint32_t(!valid);
    std::ofstream stream(path,std::ios::binary);
    stream.write(reinterpret_cast<const char*>(&generation),4);
    stream.write(reinterpret_cast<const char*>(&crc),4);
    stream.write(reinterpret_cast<const char*>(texels.data()),sizeof(texels));
    assert(stream.good());
}
void add_double(Bytes& bytes,double x) {
    const auto bits=std::bit_cast<uint64_t>(x);
    for (int n=7;n>=0;--n) bytes.push_back(uint8_t(bits>>(8*n)));
}
void test_sky_gradient() {
    using namespace mc;
    constexpr int width=Renderer::width, height=Renderer::height;
    Renderer renderer;
    World empty;
    assert(renderer.init());
    Image pixels(width*height);
    renderer.render(empty,0,64,0,0,0,pixels.data());
    const auto sky=pixels;
    renderer.render(empty,0,64,0,0,0,pixels.data());
    assert(sky==pixels);

    // At cloud height, facing away from the sun, every pixel is sky.
    renderer.render(empty,0,128,0,180,0,pixels.data());
    assert(renderer.frame_ready());
    const auto horizon=pixels[height/2*width];
    assert(pixels.front()!=horizon && pixels.back()!=horizon);
    int varied=0;
    for (int y=0;y<height;++y) {
        const auto* row=pixels.data()+y*width;
        assert(std::equal(row+4,row+width,row));
        if constexpr (Renderer::scale==1)
            assert(std::all_of(row,row+4,[&](auto p){ return p==row[0]; }));
        if (y>=height/2 && row[0]!=row[1]) ++varied;
    }
    if constexpr (Renderer::scale==1) return;
    assert(varied>height/10);

    // Compare a full dither period with the continuous gradient. The mean
    // of each channel must stay within 1/8 of one RGB565 step, even on the
    // steeper upper sky. Flat bands can compress well but fail this check.
    for (int y=0;y<height;y+=4) {
        for (int shift:{11,5,0}) {
            const auto channel=[&](int p) { return (p>>shift)&(shift==5 ? 63 : 31); };
            const int mist=channel(0xc75e), end=channel(y<height/2 ? 0x3cbd : 0xa659);
            double error=0;
            for (int j=0;j<4;++j) {
                const double dy=std::abs(height/2-y-j-.5);
                const double t=std::min(1.,dy*45/(32*Renderer::focal));
                const double ideal=mist+(end-mist)*t;
                for (int x=0;x<4;++x) {
                    const double diff=channel(pixels[(y+j)*width+x])-ideal;
                    assert(std::abs(diff)<1.);
                    error+=diff;
                }
            }
            assert(std::abs(error)/16 < .125);
        }
    }
    // Count the encoder's actual prediction misses, independent of how the
    // palette packs them. The old checkerboard missed about 9 in 10 pixels.
    astra::SpatialFrame encoder;
    const char* data=nullptr;
    const size_t bytes=encoder.encode(pixels.data(),width,height,data);
    assert(bytes>=510+pixels.size()/8 && bytes<2*pixels.size());
    size_t misses=0;
    for (size_t i=0;i<pixels.size()/8;++i)
        misses+=std::popcount(static_cast<unsigned char>(data[510+i]));
    assert(misses*5 < pixels.size()*3);
}
void test_menu_stamp() {
    mc::Inventory inv;
    inv.reset();
    astra::MenuLabels labels;
    using Result=astra::MenuLabels::Result;
    const auto frame=[&](int hover,bool animated,Result expected) {
        labels.begin(true,true,7,'P',true);
        assert(labels.accepts(&inv,hover,animated,7)==(expected==Result::draw));
        assert(labels.result==expected);
        if (expected==Result::draw) assert(labels.capture(inv,hover) && !labels.data().empty());
        labels.finish();
        assert(labels.data().empty());
    };
    frame(-1,false,Result::draw);
    frame(-1,false,Result::repeat);
    frame(12,false,Result::draw);
    frame(12,true,Result::draw); // same slot, next icon frame
    frame(12,false,Result::repeat);
    assert(inv.select(1));
    frame(12,false,Result::draw);
    assert(inv.select(1));
    frame(12,false,Result::repeat);
    labels.invalidate(); // material bank or lease changed
    frame(12,false,Result::draw);
    labels.begin(true,true,7,'P',true);
    assert(!labels.accepts(&inv,12,false,8) && labels.result==Result::sync);
    labels.begin(false,true,8,'P',true);
    assert(labels.accepts(nullptr,-1,false,8));
    assert(!labels.accepts(&inv,-1,false,9) && labels.result==Result::sync);
}
void test_preview_hud() {
    using namespace mc;
    using namespace mc::live;
    constexpr int width=Renderer::width, height=Renderer::height;
    if constexpr (Renderer::scale==1) return;
    constexpr uint16_t untouched=0xbad5;
    Image pixels(width*height+2,untouched);
    PreviewHud bar{pixels.data()+1};
    Inventory inv;
    inv.reset();
    PreviewSlots icons;
    View v;
    v.level=std::numeric_limits<int>::max();
    v.experience_known=true;
    v.experience=std::numeric_limits<float>::infinity();
    v.mining=255;
    bar.draw(inv,v,true,icons);
    auto pixel=[&](int x,int y) { return bar.pixels[bar.px(y)*width+bar.px(x)]; };
    assert(pixel(480,360)==untouched && pixel(488,360)!=untouched && pixel(480,352)!=untouched);
    assert(pixel(108,644)!=pixel(200,644));
    // An empty selected slot exposes the background under a transparent
    // stacked icon. Check the exact crop and the last gold pixel above it.
    constexpr int s=Renderer::scale, size=(19*s+1)/2;
    const int slot=inv.selected();
    assert(slot>=0 && slot<9);
    assert(bar.pixels[(162*s-1)*width+(36+23*slot)*s]==bar.rgb(0xffcb74));
    for (int y=162*s;y<162*s+size;++y) {
        const auto* row=bar.pixels+y*width+(31+23*slot)*s;
        assert(std::all_of(row,row+size,[](auto p){ return p==PreviewHud::rgb(0x353331); }));
    }
    assert(pixel(54,624)!=pixel(906,624));
    assert(pixel(52,624)!=pixel(52,610));
    v.health=1;
    v.food=3;
    v.saturation10=10;
    bar.draw(inv,v,true,icons);
    assert(pixel(54,624)!=pixel(66,624));
    assert(pixel(904,620)!=pixel(840,620));
    const auto ring=pixel(912,624), plain=pixel(886,624);
    assert(ring!=plain);
    v.saturation10=20;
    bar.draw(inv,v,true,icons);
    assert(pixel(886,624)!=plain && pixel(912,624)==ring);
    v.saturation10=0;
    bar.draw(inv,v,true,icons);
    assert(pixel(912,624)==plain && pixel(886,624)==plain);
    assert(pixel(480,388)!=untouched);
    assert(std::find(bar.pixels+152*Renderer::scale*width,bar.pixels+width*height,untouched)==bar.pixels+width*height);
    assert(pixels.front()==untouched && pixels.back()==untouched);
    std::fill(pixels.begin(),pixels.end(),untouched);
    v.camera=1;
    v.mining=0;
    bar.draw(inv,v,false,icons);
    assert(pixel(488,360)==untouched && pixel(28,626)==untouched && pixel(112,648)!=untouched);
}
void test_spatial_frame() {
    astra::SpatialFrame encoder;
    constexpr size_t w=240,h=180,length=w*h*2;
    const char* data=nullptr;
    Image frame(w*h,0);
    assert(encoder.encode(frame.data(),w,h,data)==510+w*h/8);
    for (size_t i=0;i<frame.size();++i) frame[i]=uint16_t((i/32)*43);
    const size_t n=encoder.encode(frame.data(),w,h,data);
    assert(n<length);
    const auto* source=reinterpret_cast<const uint8_t*>(data);
    size_t cursor=510+w*h/8,escapes=0;
    for (size_t i=0;i<frame.size();++i) {
        if (!(source[510+i/8]&(1<<(i%8)))) continue;
        assert(cursor<n);
        const auto index=source[cursor++];
        const size_t address=index==255 ? cursor : index*2;
        if (index==255) { cursor+=2; ++escapes; }
        assert(address+1<n && (source[address]+256*source[address+1])==frame[i]);
    }
    assert(escapes>0 && cursor==n);
    for (size_t i=0;i<frame.size();++i) frame[i]=uint16_t(i);
    assert(encoder.encode(frame.data(),w,h,data)==length);
    assert(data==reinterpret_cast<const char*>(frame.data()));
    encoder.release();
    std::fill(frame.begin(),frame.end(),0);
    assert(encoder.encode(frame.data(),w,h,data)==510+w*h/8);
    // Compare every mask bit and every decoded pixel with the scalar rule.
    // Include narrow rows, partial groups, high colors and palette overflow.
    for (size_t width:{8,16,24,240,480,960}) {
        Image source(width*180);
        for (size_t i=0;i<source.size();++i) {
            const size_t x=i%width,y=i/width;
            source[i]=uint16_t((x/5+7*(y/3))*431u);
            if ((x+y)%17==0) source[i]=0;
            if (y && (x*3+y)%11==0) source[i]=source[i-width];
        }
        const size_t bytes=encoder.encode(source.data(),width,180,data);
        assert(bytes<source.size()*2);
        const auto* packed=reinterpret_cast<const uint8_t*>(data);
        size_t next=510+source.size()/8;
        for (size_t i=0;i<source.size();++i) {
            const auto left=i%width ? source[i-1] : 0;
            const auto up=i>=width ? source[i-width] : 0;
            const auto diagonal=i>=width && i%width ? source[i-width-1] : 0;
            const auto guess=left==diagonal ? up : left;
            const bool changed=packed[510+i/8]&(1u<<(i%8));
            assert(changed==(source[i]!=guess));
            if (!changed) continue;
            assert(next<bytes);
            const unsigned code=packed[next++];
            const size_t color=code==255 ? next : code*2;
            if (code==255) next+=2;
            assert(color+1<bytes && source[i]==packed[color]+256*packed[color+1]);
        }
        assert(bytes==next);
    }
}
void check_models() {
    char root[]="/tmp/astra-mob-XXXXXX";
    assert(mkdtemp(root) && !setenv("ASTRA_PACK_DIR",root,1));
    astra::PreviewSkins skins;
    assert(!skins.load());
    auto dir=fs::path(root)/"MOB1";
    fs::create_directory(dir);
    write_bank(dir/"0A.565",1,0xf800);
    write_bank(dir/"0B.565",3,0x001f);
    write_bank(dir/"1A.565",1,0x07e0);
    write_bank(dir/"1B.565",2,0x1111,false);
    write_bank(dir/"2A.565",0,0xffff);
    write_bank(dir/"3A.565",2,0x1234);
    fs::resize_file(dir/"3A.565",3081);
    fs::create_symlink("0A.565",dir/"4A.565");
    write_bank(dir/"WA.565",2,0x5124);
    assert(skins.load()==3);
    assert(*mc::animal_skin[0]==0x001f && *mc::animal_skin[1]==0x07e0);
    assert(*mc::animal_texture(134,mc::llama,3)==0x5124);
    assert(!mc::animal_skin[2] && !mc::animal_skin[3] && !mc::animal_skin[4]);
    mc::World w;
    assert(w.init(0,16,1));
    Bytes air(24);
    air[0]=0x2c; air[10]=6;
    assert(w.ingest(air.data(),air.size()));
    auto entities=std::make_unique<mc::Entities>();
    entities->reset(-1);
    Bytes spawn{1,1};
    spawn.resize(18,3);
    spawn.push_back(30);
    for (double n:{8.5,0.,4.5}) add_double(spawn,n);
    spawn.insert(spawn.end(),{0,0,128,128,0});
    assert(entities->ingest(spawn.data(),spawn.size()));
    mc::Renderer r;
    assert(r.init());
    Image scene(r.width*r.height);
    r.render(w,8.5,.9,1.5,0,0,scene.data());
    const auto draw=[&]() {
        auto result=scene;
        entities->draw(r,8.5,.9,1.5,0,0,result.data());
        return result;
    };
    const auto blue=draw();
    write_bank(dir/"0B.565",4,0x001f,false);
    assert(skins.load()==3 && *mc::animal_skin[0]==0xf800);
    const auto red=draw();
    skins.release();
    for (auto p:mc::animal_skin) assert(!p);
    const auto fallback=draw();
    unsigned changed=0;
    for (size_t i=0; i<red.size(); ++i) {
        assert((blue[i]!=scene[i])==(red[i]!=scene[i]));
        if (red[i]!=blue[i]) ++changed;
    }
    assert(changed>100 && red!=fallback && blue!=fallback && scene!=fallback);
    assert(!chmod(root,0755) && !skins.load());
    fs::remove_all(root);
}

unsigned delta(const Image& a,const Image& b) {
    assert(a.size()==b.size());
    unsigned result=0;
    for (size_t i=0;i<a.size();++i) result+=a[i]!=b[i];
    return result;
}

void render_layer(const char* root,unsigned kind,unsigned heads) {
    assert(!setenv("ASTRA_PACK_DIR",root,1));
    astra::PreviewSkins skins;
    mc::World world;
    assert(world.init(0,16,1));
    Bytes air(24);
    air[0]=0x2c; air[10]=6;
    assert(world.ingest(air.data(),air.size()));
    auto entities=std::make_unique<mc::Entities>();
    entities->reset(-1);
    Bytes spawn{1,1};
    spawn.resize(18,5);
    spawn.push_back(uint8_t(kind));
    if (kind>=128) spawn.push_back(1);
    const double distance=kind==145 ? 7. : 3.;
    const double eye=kind==145 ? 1.75 : .3;
    for (double n:{8.5,0.,1.5+distance}) add_double(spawn,n);
    spawn.insert(spawn.end(),{0,0,128,128,0});
    assert(entities->ingest(spawn.data(),spawn.size()));
    mc::Renderer r;
    assert(r.init());
    Image scene(r.width*r.height);
    r.render(world,8.5,eye,1.5,0,0,scene.data());
    const auto draw=[&](){
        auto frame=scene;
        entities->draw(r,8.5,eye,1.5,0,0,frame.data());
        return frame;
    };
    const auto fallback=draw();
    assert(skins.load()>0);
    auto& layer=mc::preview_layers[kind];
    assert(layer.parts && layer.count);
    const auto imported=draw();
    assert(delta(imported,fallback)>100 && delta(imported,scene)>100);
    const auto* loaded=layer.parts;
    std::vector<mc::LayerPart> edits(loaded,loaded+layer.count);
    unsigned visible=0;
    for (auto& part:edits) {
        if (!part.head) continue;
        const auto original=part;
        std::fill_n(part.pixels,384,0);
        layer.parts=edits.data();
        const auto difference=delta(imported,draw());
        assert(difference>10);
        std::printf(" visible-pixels-removed=%u",difference);
        ++visible;
        part=original;
    }
    assert(visible==heads);
    layer.parts=loaded;
    if (visible) {
        const uint8_t rotate[]={0x51,1,160},reset[]={0x51,1,128};
        assert(entities->ingest(rotate,sizeof(rotate)));
        assert(delta(imported,draw())>10);
        assert(entities->ingest(reset,sizeof(reset)));
        assert(imported==draw());
    }
    std::printf(" kind=%u parts=%u visible-heads=%u changed=%u\n",
                kind,layer.count,visible,delta(imported,fallback));
    skins.release();
    assert(!layer.parts && !layer.count && draw()==fallback);
}

void test_equipment_components() {
    using I=mc::Inventory;
    I::Slot slot;
    size_t used=0;
    // Slot 4, registered sound, asset, no overlay or allowed-entity set,
    // flags, shearing sound, black dye and a separate inventory icon.
    const Bytes patch{1,1,3,0,32,4,1,1,4,'r','o','b','e',0,0,1,1,1,0,0,1,
                      42,0,0,0,0,10,4,'i','c','o','n'};
    assert(I::read_slot(patch.data(),patch.size(),slot,used)==I::Status::applied);
    assert(used==patch.size() && slot.equipment_model==mc::icon_tag("minecraft:robe",true));
    assert(slot.equipment_dye==0xff000000u && slot.icon_model==mc::icon_tag("icon",true));
    for (size_t n=0;n<patch.size();++n) {
        assert(I::read_slot(patch.data(),n,slot,used)!=I::Status::applied);
        assert(used==0 && slot.equipment_dye==0xff000000u);
    }
    const Bytes clean{1,1,0,0};
    assert(I::read_slot(clean.data(),clean.size(),slot,used)==I::Status::applied);
    assert(!slot.equipment_model && !slot.equipment_dye && !slot.icon_model);
}

void test_private_layers() {
    char root[]="/tmp/astra-layer-XXXXXX";
    assert(mkdtemp(root) && !setenv("ASTRA_PACK_DIR",root,1));
    const auto path=fs::path(root)/"layers.al1";
    astra::PreviewSkins skins;
    mc::LayerPart part{};
    part.center={0,.5f,0};
    part.extent={.4f,.42f,.3f};
    part.axes[0].x=part.axes[1].y=part.axes[2].z=1;
    part.pivot={0,.5f,0};
    part.head=1;
    std::fill_n(part.pixels,384,0x078f);
    auto write=[&](uint16_t type,bool corrupt=false) {
        const uint16_t head[]{774,1},entry[]{type,1};
        auto crc=crc32(0,reinterpret_cast<const Bytef*>(entry),sizeof(entry));
        const uint32_t sum=crc32(crc,reinterpret_cast<const Bytef*>(&part),sizeof(part))^uint32_t(corrupt);
        std::ofstream file(path,std::ios::binary);
        file.write("ALY1",4);
        file.write(reinterpret_cast<const char*>(head),sizeof(head));
        file.write(reinterpret_cast<const char*>(&sum),4);
        file.write(reinterpret_cast<const char*>(entry),sizeof(entry));
        file.write(reinterpret_cast<const char*>(&part),sizeof(part));
        assert(file.good());
    };
    write(2,true);
    assert(!skins.load() && !mc::preview_layers[2].parts);
    write(255);
    assert(!skins.load());
    write(157);
    assert(!skins.load());
    write(156);
    assert(skins.load()==1 && mc::preview_layers[156].count==1);
    skins.release();
    assert(!mc::preview_layers[156].parts);
    part.extent.y=std::numeric_limits<float>::quiet_NaN();
    write(2);
    assert(!skins.load());
    part.extent.y=.42f;
    write(2);
    fs::resize_file(path,fs::file_size(path)-1);
    assert(!skins.load());
    write(2);
    assert(!chmod(path.c_str(),0600));
    render_layer(root,2,1);
    fs::remove_all(root);
}
} // namespace
static void test_preview_turn() {
    mc::live::PreviewTurn samples;
    mc::live::View view;
    auto check=[&](uint64_t now,float yaw,float pitch,float expected_yaw,float expected_pitch) {
        view.yaw=yaw;
        view.pitch=pitch;
        samples.sample(view,now);
        assert(view.yaw==expected_yaw && view.pitch==expected_pitch);
    };
    check(1000,179,0,179,0);
    check(17667,-179,10,-180,5);
    check(34334,-179,10,-179,10);
    check(67667,-149,12,-149,12); // 30 fps, no smoothing
    check(84334,0,8,0,8);         // abrupt change
    check(86000,8,9,8,9);         // two back-to-back requests
    samples={};
    check(102667,12,14,12,14);
}
int main(int argc, char** argv) {
    if (argc==2) {
        render_layer(argv[1],145,3);
        return 0;
    }
    test_private_layers();
    test_equipment_components();
    test_preview_turn();
    test_spatial_frame();
    test_sky_gradient();
    test_menu_stamp();
    test_preview_hud();
    check_models();
    std::puts("PASS P4 MOB1 banks, texture rendering and release");
}
