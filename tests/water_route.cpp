#include "water_route.hpp"
#include <bit>
#include <cassert>
#include <cstdio>
#include <string_view>

namespace {
using Bytes=std::vector<uint8_t>;
void put(Bytes& out, uint64_t n, int length) {
    for (int i=length-1; i>=0; --i) out.push_back(uint8_t(n>>(8*i)));
}
struct Island {
    mc::World world;
    mc::Player player;
    astra::WaterRoute walk;
    mc::PlayReply sink{nullptr,[](void*,const uint8_t*,size_t){return true;}};
    uint16_t pressed=0;
    int ticks=0;

    Island(double x=12.5, double z=5.5, double y=65.) {
        assert(world.init(48,32,3));
        world.center(1,0);
        for (int cx=0;cx<3;++cx) {
            Bytes b{0x2c};
            put(b,cx,4); put(b,0,4);
            b.insert(b.end(),{0,12});
            b.resize(b.size()+19);
            assert(world.ingest(b.data(),b.size()));
        }
        for (int i=8;i<=34;++i)
            for (int j=0;j<=14;++j) block(i,64,j,1);
        player.reset(0,1);
        Bytes teleport{0x46,1};
        for (double v:{x,y,z,0.,0.,0.}) put(teleport,std::bit_cast<uint64_t>(v),8);
        put(teleport,0,8);
        put(teleport,0,4);
        assert(player.ingest(teleport.data(),teleport.size(),sink));
    }
    void block(int x,int y,int z,int state) {
        Bytes b{8};
        put(b,(uint64_t(x)<<38)|(uint64_t(z)<<12)|(y&4095),8);
        assert(state>=0 && state<UINT16_MAX);
        for (int n=state;;n>>=7) {
            b.push_back(uint8_t((n&127)|(n>=128 ? 128 : 0)));
            if (n<128) break;
        }
        assert(world.ingest(b.data(),b.size()) && world.block(x,y,z)==state);
    }
    const char* step() {
        mc::live::View v;
        v.x=player.x; v.y=player.y; v.z=player.z;
        v.yaw=player.yaw; v.pitch=player.pitch;
        v.grounded=player.grounded; v.water=player.in_water(); v.loaded=true;
        mc::Controls c;
        const char* result=walk.tick(c,world,v);
        assert((c.keys & ~(1|16|32))==0);
        pressed|=c.keys;
        assert(player.tick(world,c,sink));
        assert(player.y>=64.999);
        ++ticks;
        return result;
    }
    void expect(std::string_view outcome) {
        const char* status=nullptr;
        for (unsigned i=0; i<2500 && !status; ++i) status=step();
        if (!status || status!=outcome)
            std::fprintf(stderr,"wanted %.*s, got %s at %.3f %.3f %.3f (%d ticks)\n",
                int(outcome.size()),outcome.data(),status ? status : "no status",player.x,player.y,player.z,ticks);
        assert(status && status==outcome);
        if (outcome=="arrived") {
            for (int n=0;n<32;++n) assert(player.tick(world,{},sink));
            assert(player.x>=17 && player.x<27 && player.z>=2 && player.z<10);
            assert(std::abs(player.y-65)<.01 && player.in_water());
        }
    }
};
} // namespace

int main() {
    {
        // A raised spawn enclosed by stair treads. Only the descending
        // half-block path reaches the shore. No jump or drop off the side.
        Island a(11.5,5.5,69.);
        a.block(11,68,5,1);
        a.block(12,68,5,15945);
        for (int i=0;i<6;++i) a.block(13+i,68-(i+1)/2,5,i%2 ? 13225 : 13227);
        a.block(19,65,5,1);
        a.block(20,65,5,86);
        a.expect("arrived");
        assert(a.pressed==1);
    }
    {
        // Restart on a half slab and cross an inside corner.
        Island a(12.5,5.5,65.5);
        a.block(12,65,5,13227);
        a.block(13,65,5,15947);
        a.block(14,65,5,13227);
        a.block(17,65,5,86);
        a.expect("arrived");
        assert(a.pressed==1);
    }
    for (int unsafe : {13227,29402,22919}) {
        // A 1.5 block drop or a narrow support must not become a path.
        Island a(12.5,5.5,67.);
        a.block(12,66,5,1);
        a.block(13,65,5,unsafe);
        a.block(17,65,5,86);
        a.expect("blocked");
        assert(!a.pressed);
    }
    {
        // A bottom slab under water would settle the feet below Y=65.
        Island a;
        a.block(17,64,5,13227);
        a.block(17,65,5,86);
        a.expect("blocked");
        assert(!a.pressed);
    }
    {
        Island a;
        a.block(23,65,5,86);
        for (int z=3; z<=7; ++z) {
            a.block(16,65,z,1);
            a.block(16,66,z,1);
        }
        a.expect("arrived");
        assert(a.pressed==1);
    }
    {
        Island a;
        a.block(20,65,5,86);
        for (int z=0; z<=14; ++z) a.block(15,65,z,1);
        a.expect("arrived");
        assert(a.pressed & 16);
    }
    {
        Island a(18.30,9.70);
        a.block(18,65,9,86);
        a.expect("arrived");
        assert(!a.pressed);
    }
    {
        Island a(29.5,11.5);
        a.block(26,65,9,86);
        a.block(27,65,10,86); // Nearby water outside the assigned area.
        a.expect("arrived");
        assert(a.pressed==1);
    }
    {
        Island a;
        a.block(17,65,2,86);
        a.block(17,64,2,0); // No support under the target pool.
        a.expect("blocked");
        assert(!a.pressed);
    }
    {
        Island a;
        a.block(20,65,5,86);
        for (int z=0; z<=14; ++z) a.block(15,64,z,0);
        a.expect("blocked");
        assert(!a.pressed);
    }
    {
        Island a;
        for (int i=0;i<55;++i) assert(!a.step());
        assert(!a.pressed);
        a.block(20,65,5,86);
        a.expect("arrived");
    }
    {
        Island a;
        a.block(20,65,5,86);
        for (int i=0;i<17;++i) assert(!a.step());
        a.block(20,65,5,0);
        a.expect("blocked");
        assert(a.player.x<16);
    }
    std::puts("PASS water route with P4 world and player physics");
}
