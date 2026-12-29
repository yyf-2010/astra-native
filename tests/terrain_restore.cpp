// Offline synthetic protocol 774 scene. No transport, resources or disk cache.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "scene.hpp"
#include "block_atlas.hpp"
#include <algorithm>
#include "live_wire.hpp"
#include "../client/spatial_frame.hpp"
#include "../client/patch_frame.hpp"
#include <bit>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>

namespace {
using namespace mc;
using namespace mc::live;
using Bytes = std::vector<uint8_t>;
using Frame = std::vector<uint16_t>;
constexpr int w=Renderer::width, h=Renderer::height;

struct Preview final : Runtime {
    bool web=true, local=false, allow=true;
    mutable uint64_t now=1000000;
    unsigned step=0;
    void print(const char*,const char*) override {}
    void stats(const Statistics&,size_t,size_t) override {}
    void input(Actions&) override {}
    bool stop() override { return false; }
    bool web_hud() const override { return web; }
    bool capture_hotbar(const Inventory&,const View&,bool) override { return local; }
    bool accept_preview(const Inventory*,int,bool) override { return allow; }
    uint64_t frame_time_us() const override { return now+=step; }
};

struct Fixture {
    Preview runtime;
    Scene scene{runtime};
    Registry registry;
    Bytes rate;
    Bytes column{0x2c,0,0,0,0,0,0,0,0,0,12,16,0,0,1,0,0,0,0,0,0,0,0};
    PlayHandling feed(const Bytes& p) {
        return scene.accept(p.front(),p.data(),p.size(),registry,{this,
            [](void* context,const uint8_t* data,size_t n) {
                if (n==5 && data[0]==10) static_cast<Fixture*>(context)->rate.assign(data,data+n);
                return true;
            }});
    }
    void send(const Bytes& p) { assert(feed(p)==PlayHandling::accepted); }
    Fixture() {
        assert(scene.init_headless());
        Out<96> dim(7);
        dim.string("minecraft:dimension_type");
        dim.var(1);
        dim.string("x");
        const uint8_t tags[]={1,10,3,0,5,'m','i','n','_','y',255,255,255,240,
                              3,0,6,'h','e','i','g','h','t',0,0,0,32,0};
        assert(dim.append(tags,sizeof(tags)) && registry.accept(dim.data,dim.n));
        send({0x30,0,0,0,1,0,1,1,'x',1,2,2,0,0,0,0,1,'x',
              0,0,0,0,0,0,0,0,0,255,0,0,0,0,0,0});
        column.resize(column.size()+7);
        send(column);
        position();
        assert(scene.metrics().view.loaded);
    }
    void position() {
        Bytes position(62);
        position[0]=0x46;
        position[1]=1;
        position[2]=position[18]=0x40;
        position[3]=position[19]=0x20;
        send(position);
    }
    void spawn(uint8_t type=5) {
        Bytes p{1,2};
        p.resize(18);
        p.push_back(type);
        for (double coord:{8.75,0.,11.})
            for (int shift=56;shift>=0;shift-=8)
                p.push_back(uint8_t(std::bit_cast<uint64_t>(coord)>>shift));
        p.resize(p.size()+5);
        send(p);
    }
    Scene::RenderTimes draw(Frame& out,unsigned stride=0) {
        Scene::RenderTimes times;
        assert(scene.render(out.data(),&times,stride));
        return times;
    }
};

void rates() {
    ChunkRate rate;
    auto batch=[&](unsigned us,unsigned wait,bool pressure=false,bool waiting=false) {
        for (int i=0;i<3;++i) rate.observe(us,wait);
        return rate.finish(pressure,waiting);
    };
    assert(batch(100,0)==2);
    assert(batch(100,0,true)==1);
    assert(batch(100,0,false,true)==1.5f);
    assert(batch(0,0)==1.5f && batch(100,101)==1.5f);
    assert(batch(3000,2000,false,true)==1.5f);
    for (int i=0;i<16;++i) batch(50,0);
    assert(rate.finish(false,false)==4);
    assert(batch(10000,8000)==2 && batch(30000,0)==1);
    Fixture f;
    f.runtime.step=100;
    auto receive=[&](uint8_t high,uint8_t low) {
        f.send({0x0c});
        for (int i=0;i<3;++i) f.send(f.column);
        f.send({0x0b,3});
        assert(f.rate==Bytes({10,high,low,0,0}));
    };
    receive(64,0);
    f.scene.set_adaptive_chunks(true);
    receive(64,0);
    receive(64,0);
    receive(64,32);
    f.runtime.step=10000;
    receive(63,128);
    f.scene.set_adaptive_chunks(false);
    receive(64,0);
    f.send({0x0c});
    assert(f.feed({0x0b,1})!=PlayHandling::accepted);
    f.send({0x0b,0});
    f.send({0x0c});
    for (int i=0;i<ChunkRate::limit;++i) f.send(f.column);
    const auto chunks=f.scene.metrics().chunks;
    assert(f.feed(f.column)!=PlayHandling::accepted && f.scene.metrics().chunks==chunks);
    f.send({0x0b,128,8});
}

void check() {
    Fixture f;
    Frame a(w*h), other(w*h);
    assert(!f.draw(a).reused);
    const Frame clean=a;
    assert(f.draw(a).reused && a==clean);
    for (int i=0;i<4;++i) {
        f.send(f.column);
        assert(!f.draw(a).reused && a==clean);
    }
    assert(!f.draw(a).reused && a==clean); // Throttled during continuous change.
    assert(f.draw(a).reused && a==clean);
    f.spawn();
    assert(f.draw(a,2).reused && a!=clean);
    const Frame boxes=a;
    assert(f.draw(other,2).reused && other==boxes);
    f.draw(other);
    assert(other!=boxes && other!=clean);
    f.draw(a);
    assert(other==a);
    f.draw(other,2);
    assert(other==boxes);
    f.send({0x4b,1,2});
    f.draw(other);
    assert(other==clean);
    // A translucent block display changes color without writing depth.
    using B=BlockAtlas;
    B::State states[3]{{},{},{0,1,0}};
    uint16_t ref=0;
    B::Model model{0,0,1,0};
    B::Quad face{{{256,256,0,0,0},{256,0,0,0,256},{0,0,0,256,256},{0,256,0,256,0}},0,5,6};
    B::Texture tile{};
    std::fill_n(tile.pixels,256,0x07e0);
    std::fill_n(tile.alpha,256,128);
    B atlas{states,&ref,&model,&face,&tile,3};
    preview_blocks=&atlas;
    f.spawn(15);
    f.send({0x61,2,23,14,2,255});
    assert(f.draw(other).reused && other!=clean);
    const Frame blended=other;
    assert(f.draw(other).reused && other==blended);
    f.send({0x4b,1,2});
    assert(f.draw(other).reused && other==clean);
    preview_blocks=nullptr;
    astra::SpatialFrame encoder;
    astra::PatchFrame patches;
    for (int factor:{1,2,4}) {
        if (factor>Renderer::scale) continue;
        const int width=w/factor,height=h/factor;
        for (int y=0;y<height;++y)
            for (int x=0;x<width;++x)
                other[y*width+x]=other[(y*w+x)*factor];
        const char* data=nullptr;
        auto n=encoder.encode(other.data(),width,height,data);
        patches.seed(other.data(),width*height,n);
        assert(patches.sparse(other.data(),width*height,data)==2);
        assert(f.draw(other).reused && other==clean);
    }
    f.send({0x61,1,1,1,30,255});
    f.position();
    assert(f.draw(other).reused && other!=clean);
    f.send({0x61,1,1,1,172,2,255});
    f.position();
    assert(f.draw(other).reused && other==clean);
    f.runtime.local=true;
    f.draw(other);
    f.runtime.local=false;
    f.draw(other);
    assert(other==clean);
    f.runtime.web=false;
    f.draw(other);
    f.runtime.web=true;
    f.draw(other);
    assert(other==clean);
    f.send({0x39,7,19,8,0,0});
    assert(f.draw(other).opaque);
    f.send({0x11,7});
    assert(f.draw(other).reused && other==clean);
    f.runtime.allow=false;
    assert(!f.scene.render(other.data()));
    f.runtime.allow=true;
    std::fill(other.begin(),other.end(),0x1234);
    assert(f.draw(other).reused && other==clean);
    f.scene.materials_changed();
    assert(!f.draw(other).reused && other==clean);
    f.scene.release_preview();
    assert(!f.draw(other).reused && other==clean);
}

void benchmark() {
    Fixture f;
    Frame a(w*h),b(w*h);
    using Clock=std::chrono::steady_clock;
    auto sample=[&](int count,bool alternate,bool reuse) {
        const auto start=Clock::now();
        for (int i=0;i<count;++i)
            assert(f.draw(alternate && i%2 ? b : a).reused==reuse);
        return std::chrono::duration<double,std::micro>(Clock::now()-start).count()/count;
    };
    f.draw(a);
    f.draw(a);
    // Compare stable pairs, continuous revision churn and the first draw
    // after churn. Packet processing stays outside the timed region.
    double save=0,repeat=0,churn=0;
    for (int i=0;i<64;++i) {
        f.send(f.column);
        save+=sample(1,false,false);
        repeat+=sample(1,false,true);
    }
    for (int i=0;i<68;++i) {
        f.send(f.column);
        const double us=sample(1,false,false);
        if (i>=4) churn+=us;
    }
    assert(!f.draw(a).reused);
    assert(f.draw(a).reused);
    std::printf("churn=%.2f first+save=%.2f repeat=%.2f us/frame\n",churn/64,save/64,repeat/64);
    for (int actors:{0,1}) {
        if (actors) f.spawn();
        f.draw(a);
        const double full=sample(500,true,true);
        const double selective=sample(500,false,true);
        std::printf("actors=%d full=%.2f selective=%.2f us/frame\n",
                    actors,full,selective);
    }
}
}

int main() {
    rates();
    check();
    benchmark();
}
