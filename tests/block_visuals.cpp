#include "preview_blocks.hpp"
#include "blocks.hpp"
#include "world.hpp"
#include "renderer.hpp"
#include <cmath>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <vector>

namespace {
using A=mc::BlockAtlas;
using Bytes=std::vector<uint8_t>;
namespace fs=std::filesystem;
template<class T> void put(Bytes& buffer,const T& item) {
    const auto* p=reinterpret_cast<const uint8_t*>(&item);
    buffer.insert(buffer.end(),p,p+sizeof(T));
}
struct Sample {
    // Deliberately odd reference count. Models are only 2-byte aligned.
    A::State states[4]={{0,0,2},{0,1,0},{0,0,0},{0,1,1}};
    uint16_t ref=0;
    A::Model model{0,0,1,0};
    A::Quad face{{{256,256,0,0,0},{256,0,0,0,256},
                  {0,0,0,256,256},{0,256,0,256,0}},0,5,1};
    A::Texture tile{};
    Sample() {
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            tile.pixels[16*y+x]=y<8 ? (x<8 ? 0xf800 : 0x07e0) : (x<8 ? 0x001f : 0xffe0);
            tile.alpha[16*y+x]=255;
        }
    }
    Bytes bytes() const {
        Bytes data,full;
        put(data,states); put(data,ref); put(data,model); put(data,face); put(data,tile);
        A::Header header{{'A','B','Q','1'},774,16,4,1,1,1,1,uint32_t(data.size()),
                         uint32_t(crc32(0,data.data(),unsigned(data.size())))};
        put(full,header); full.insert(full.end(),data.begin(),data.end());
        return full;
    }
};
struct Temp {
    char path[36]="/tmp/astra-models-XXXXXX";
    int fd=-1;
    astra::PreviewBlocks loaded;
    Temp() {
        assert(mkdtemp(path));
        fd=open(path,O_RDONLY|O_DIRECTORY);
        assert(fd>=0);
    }
    ~Temp() { loaded.release(); close(fd); fs::remove_all(path); }
    unsigned load(const Bytes& bytes) {
        loaded.release();
        int file=openat(fd,"blocks.abq",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
        assert(file>=0);
        assert(write(file,bytes.data(),bytes.size())==ssize_t(bytes.size()));
        close(file);
        return loaded.load(fd);
    }
};

void test_index() {
    Temp t;
    const auto valid=Sample{}.bytes();
    assert(!mc::block_sprite(1));
    assert(t.load(valid)==4);
    assert(mc::block_model(0)->hidden() && !mc::block_sprite(0));
    assert(mc::block_sprite(1,5)[0]==0xf800 && mc::block_sprite(1)[255]==0xffe0);
    assert(!mc::block_model(2) && mc::block_model(3)->opaque());
    assert(!mc::block_model(4) && !mc::block_sprite(UINT16_MAX));
    t.loaded.release();
    assert(!mc::block_model(1));
    for (const unsigned index : {0u,4u,6u,8u,12u,16u,20u,24u,28u,32u,36u,150u}) {
        auto changed=valid;
        changed[index]^=127;
        assert(!t.load(changed));
    }
    for (size_t size : {size_t(0),sizeof(A::Header)-1,valid.size()-1}) {
        assert(!t.load(Bytes(valid.begin(),valid.begin()+size)));
    }
    auto bad=[&](auto change) {
        Sample s;
        change(s);
        assert(!t.load(s.bytes()) && !mc::preview_blocks);
    };
    bad([](auto& s){s.states[1].first=0xffffffffu;});
    bad([](auto& s){s.states[0].flags=1;});
    bad([](auto& s){s.states[1].flags=2;});
    bad([](auto& s){s.states[1].count=65535;});
    bad([](auto& s){s.ref=1;});
    bad([](auto& s){s.model.hi=1;});
    bad([](auto& s){s.model.count=0;});
    bad([](auto& s){s.model.reserved=1;});
    bad([](auto& s){s.face.p[2].x=256;});
    bad([](auto& s){s.face.tile=1;});
    bad([](auto& s){s.face.cull=7;});
    bad([](auto& s){s.face.flags=16;});
    assert(t.load(valid)==4);
    assert(fchmodat(t.fd,"blocks.abq",0644,0)==0 && !t.loaded.load(t.fd));
    assert(renameat(t.fd,"blocks.abq",t.fd,"other")==0);
    assert(fchmodat(t.fd,"other",0600,0)==0);
    assert(symlinkat("other",t.fd,"blocks.abq")==0 && !t.loaded.load(t.fd));
    assert(!mc::preview_blocks);
}
void test_object_atlas() {
    Temp t;
    const auto terrain=Sample{}.bytes();
    assert(t.load(terrain)==4);
    const auto* original=mc::preview_blocks;
    astra::PreviewBlocks objects;
    auto try_object=[&](unsigned index,float scale,uint32_t checksum,bool corrupt) {
        objects.release();
        mc::ObjectAtlas::Profile profile{};
        profile.context[7].v[0]=scale;
        Bytes data,full;
        put(data,index); put(data,0u); put(data,0u); put(data,profile);
        data.insert(data.end(),terrain.begin(),terrain.end());
        put(full,0x31424f41u); put(full,uint16_t(774)); put(full,uint16_t(432));
        put(full,987u); put(full,3u); put(full,1u);
        put(full,uint32_t(crc32(0,data.data(),unsigned(data.size()))));
        if (corrupt) data[31]^=3;
        full.insert(full.end(),data.begin(),data.end());
        const int fd=openat(t.fd,"objects.abq",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
        assert(fd>=0 && write(fd,full.data(),full.size())==ssize_t(full.size()));
        close(fd);
        return objects.load(t.fd,3,checksum);
    };
    assert(try_object(0,.5f,987,false)==4);
    const auto& bank=mc::preview_objects;
    assert(bank.geometry!=original && bank.geometry->find(1)->count);
    assert(!bank.pose(0,1) && !bank.pose(4,1) && !bank.pose(2,9));
    assert(bank.pose(1,7)->v[0]==.5f && mc::preview_blocks==original);
    assert(!try_object(0,.5f,988,false) && !bank.geometry);
    assert(!try_object(0,.5f,987,true));
    assert(!try_object(1,.5f,987,false));
    assert(!try_object(0,NAN,987,false));
    assert(!try_object(0,10,987,false));
    assert(!bank.geometry && mc::preview_blocks==original);
}

void test_animation() {
    Temp t;
    auto image=Sample{}.bytes();
    uint32_t crc=0;
    std::memcpy(&crc,image.data()+32,sizeof(crc));
    Bytes file{'A','B','A','1'};
    put(file,uint16_t(774)); put(file,uint16_t(16));
    put(file,crc);
    for (uint32_t word:{1,1,2,2,0}) put(file,word);
    put(file,0u); put(file,0u);
    put(file,uint16_t(2)); put(file,uint16_t(1)); put(file,4u);
    put(file,2u); put(file,0u);
    put(file,4u); put(file,1u);
    A::Texture tile{};
    std::fill_n(tile.alpha,256,uint8_t(255));
    std::fill_n(tile.pixels,256,uint16_t(0xf800)); put(file,tile);
    std::fill_n(tile.pixels,256,uint16_t(0x001f)); put(file,tile);
    auto load=[&](const Bytes& b,bool valid,bool fresh=true) {
        t.loaded.release();
        Bytes out=b;
        if (fresh) {
            const uint32_t sum=uint32_t(crc32(crc32(0,b.data(),28),b.data()+32,unsigned(b.size()-32)));
            std::memcpy(out.data()+28,&sum,4);
        }
        int fd=openat(t.fd,"blocks.aba",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
        assert(fd>=0 && write(fd,out.data(),out.size())==ssize_t(out.size()));
        close(fd);
        assert(t.load(image)==4 && bool(mc::preview_motion)==valid);
        assert(mc::block_sprite(1)[0]==0xf800);
    };
    load(file,true);
    auto& motion=*mc::preview_motion;
    assert(!mc::moving_tile(1) && !mc::fluid_tile(false,false));
    assert(mc::moving_tile(0)->pixels[0]==0xf800 && !motion.advance(0));
    assert(motion.advance(1));
    assert(mc::moving_tile(0)->pixels[0]==0x8010 && !motion.advance(1));
    assert(motion.advance(2) && mc::moving_tile(0)->pixels[0]==0x001f);
    motion.begin_draw();
    assert(!motion.advance(4)); // Invisible transitions must not invalidate the backdrop.
    assert(mc::moving_tile(0)->pixels[0]==0xf800);
    assert(motion.advance(UINT64_C(999999999998)));
    assert(mc::moving_tile(0)->pixels[0]==0x001f);
    {
        using Clock=astra::PreviewMotion;
        Clock models,icons;
        for (auto* name:{"icons.aba","objects.aba"}) fs::copy_file(
            fs::path(t.path)/"blocks.aba",fs::path(t.path)/name);
        assert(!models.load(t.fd,crc^1,1,Clock::Target::Object));
        assert(!mc::object_motion);
        assert(models.load(t.fd,crc,1,Clock::Target::Object));
        assert(icons.load(t.fd,crc,1,Clock::Target::Icon));
        // Static sampling never requests interpolation. Both halves of a
        // subsequent live draw must see the correct first sample on demand.
        assert(mc::moving_object(0,true)->pixels[0]==0xf800);
        assert(!models.advance(1) && !models.slots[0]->visible.load());
        assert(models.slots[0]->current->pixels[0]==0xf800);
        auto sample=[] { assert(mc::moving_object(0)->pixels[0]==0x8010); };
        std::thread worker(sample);
        sample();
        worker.join();
        assert(models.advance(0));
        assert(mc::moving_object(0)->pixels[0]==0xf800 && !mc::moving_object(1));
        assert(mc::icon_motion->sample(0)->pixels[0]==0xf800);
        models.advance(1);
        assert(mc::moving_object(0)->pixels[0]==0x8010);
        assert(mc::moving_object(0,true)->pixels[0]==0xf800);
        assert(icons.advance(2) && icons.sample(0,true)->pixels[0]==0xf800);
        assert(icons.sample(0)->pixels[0]==0x001f && icons.advance(0));
        assert(mc::icon_motion->sample(0)->pixels[0]==0xf800);
        assert(mc::moving_tile(0)->pixels[0]==0x001f);
        models.release();
        icons.release();
        // Skip a transparent lead-in. Pure black with alpha is visible in
        // meshes but pixel zero is the transparency key for a flat icon.
        for (bool opaque:{false,true}) {
            auto strip=file;
            auto start=strip.end()-2*sizeof(A::Texture);
            std::fill(start,start+(opaque ? 512 : sizeof(A::Texture)),uint8_t(0));
            load(strip,true);
            for (auto* name:{"icons.aba","objects.aba"}) fs::copy_file(
                fs::path(t.path)/"blocks.aba",fs::path(t.path)/name,fs::copy_options::overwrite_existing);
            assert(models.load(t.fd,crc,1,Clock::Target::Object));
            assert(icons.load(t.fd,crc,1,Clock::Target::Icon));
            assert(models.sample(0,true)->pixels[0]==(opaque ? 0 : 0x001f));
            assert(icons.sample(0,true)->pixels[0]==0x001f);
            assert(!models.sample(0)->pixels[0] && !icons.sample(0)->pixels[0]);
            models.release();
            icons.release();
        }
    }
    assert(!mc::object_motion && !mc::icon_motion && mc::preview_motion==&motion);
    load(file,false,false);
    for (unsigned i:{0,4,6,8,12,16,20,24,32,36,40,42,44,48,52,54,56,60,62}) {
        auto b=file;
        b[i]^=0x7f;
        load(b,false);
    }
    file.pop_back();
    load(file,false);
    assert(!mc::preview_motion && !mc::moving_tile(0));
}

struct Scene {
    static constexpr int w=mc::Renderer::width,h=mc::Renderer::height;
    static constexpr int dx=int(mc::Renderer::focal/8);
    Temp t;
    mc::World world;
    mc::Renderer renderer;
    std::vector<uint16_t> pixels=std::vector<uint16_t>(w*h+2,0xc50);
    int index(int x,int y) const { return 1+(h/2+y)*w+w/2+x; }
    uint16_t color(int x,int y) const { return pixels[index(x,y)]; }
    float depth(int x,int y) const { return renderer.depth(w/2+x,h/2+y); }

    Scene() {
        assert(world.init(0,16,1));
        Bytes air(24);
        air[0]=0x2c; air[10]=6;
        assert(world.ingest(air.data(),air.size()));
        Bytes change{8};
        const uint64_t pos=(uint64_t(8)<<38)|(uint64_t(8)<<12)|8;
        for (int i=7;i>=0;--i) change.push_back(uint8_t(pos>>(i*8)));
        change.push_back(1);
        assert(world.ingest(change.data(),change.size()) && world.block(8,8,8)==1);
    }
    void render(const Sample& s,bool back=false) {
        renderer.release();
        assert(t.load(s.bytes())==4 && renderer.init());
        renderer.render(world,8.5,8.5,back ? 10. : 6.,back ? 180.f : 0.f,0,pixels.data()+1);
        assert(renderer.frame_ready() && pixels.front()==0xc50 && pixels.back()==0xc50);
    }
};

void test_raster() {
    Scene scene;
    constexpr int k=Scene::dx;
    Sample s;
    // Face order is upper left, lower left, lower right, upper right.
    scene.render(s);
    const auto red=scene.color(-k,-k);
    assert((red&0xf800) && !(red&0x07ff));
    assert((scene.color(k,-k)&0x07e0) && !(scene.color(k,-k)&0xf81f));
    assert((scene.color(-k,k)&0x001f) && !(scene.color(-k,k)&0xffe0));
    assert((scene.color(k,k)&0xf800) && (scene.color(k,k)&0x07e0));
    assert(std::abs(scene.depth(0,0)-2)<.0001f);
    scene.render(s,true);
    assert(std::isinf(scene.depth(0,0)));
    s.face.flags|=8;
    scene.render(s,true);
    assert(std::abs(scene.depth(0,0)-2)<.0001f);
    s.face.flags=7;
    std::fill_n(s.tile.alpha,128,uint8_t(0));
    scene.render(s);
    assert(std::isinf(scene.depth(-k,-k)) && !std::isinf(scene.depth(k,k)));
    const auto sky=scene.color(-k,-k);
    std::fill_n(s.tile.alpha,128,uint8_t(128));
    scene.render(s);
    assert(scene.color(-k,-k)!=sky && scene.color(-k,-k)!=red);
    // Spin the UV rectangle and tilt the surface away from the viewer.
    s=Sample{};
    for (auto& vertex:s.face.p) {
        vertex.z=vertex.x/2;
        const auto u=vertex.u;
        vertex.u=vertex.v;
        vertex.v=int16_t(256-u);
    }
    scene.render(s);
    assert(scene.depth(-k,0)>scene.depth(k,0));
    assert((scene.color(-k,-k)&0x1f) && !(scene.color(-k,-k)&0xffe0));
    assert((scene.color(k,-k)&0xf800) && !(scene.color(k,-k)&0x07ff));
    // The near clipper touches all four sides and the eye plane in this sweep.
    for (int i=-18;i<=18;++i) {
        scene.renderer.render(scene.world,8.5,8.5,8.25+i*.003,i*10.f,i*4.f,scene.pixels.data()+1);
        assert(scene.pixels.front()==0xc50 && scene.pixels.back()==0xc50);
    }
    // No visual model may replace a solid's collision hull.
    assert(mc::solid(1) && mc::block_height(1)==1);
    scene.renderer.release();
    scene.t.loaded.release();
    assert(!mc::preview_blocks && mc::solid(1) && mc::block_height(1)==1);
}
} // namespace

int main() {
    test_object_atlas();
    test_index();
    test_raster();
    test_animation();
}
