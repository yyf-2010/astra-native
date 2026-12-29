#include "blocks.hpp"
#include "player.hpp"
#include "world.hpp"

#include <bit>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint16_t forward = 1, back = 2, left = 4, jump = 16, sneak = 32, sprint = 64;
constexpr uint16_t stone = 1, water = 86;
constexpr double radius = double(.6f) / 2;
constexpr double contact = .5 - 3./16 - radius;
constexpr int top = 6;

struct Face {
    int x, z; // Travel direction into the backing wall.
    float yaw;
    uint16_t wet;
};
// 1.21.11 blocks.json, north, south, west, east. Dry follows waterlogged.
constexpr Face faces[] = {{0,1,0,5518}, {0,-1,180,5520}, {1,0,-90,5522}, {-1,0,90,5524}};

void put(Bytes& b, uint64_t bits, int length) {
    for (int i = length-1; i >= 0; --i) b.push_back(uint8_t(bits >> (8*i)));
}

bool near(double a, double b) { return std::abs(a-b) < 1e-7; }

// Exercise the protocol 774 decoders and normal tick path with an in-memory column.
struct Game {
    mc::Player p;
    mc::World w;
    Face f;
    int flags = -1;
    mc::PlayReply sink{this, [](void* ctx, const uint8_t* data, size_t n) {
        if (n && data[0] >= 0x1d && data[0] <= 0x20)
            static_cast<Game*>(ctx)->flags = data[n-1];
        return true;
    }};

    explicit Game(Face face = faces[0]) : f(face) {
        assert(w.init(-16,32,1));
        Bytes b{0x2c};
        put(b,0,8);
        // Stone below zero, air above, no block entities or light data.
        b.insert(b.end(), {0,12,16,0,0,1,0,0,0,0,0,0,0,0});
        b.resize(b.size()+7);
        assert(w.ingest(b.data(),b.size()));
        p.reset(0,1);
    }

    void block(int distance, int y, uint16_t state) {
        Bytes b{8};
        put(b,(uint64_t(8+f.x*distance)<<38) | (uint64_t(8+f.z*distance)<<12) | (y&4095),8);
        while (state >= 128) {
            b.push_back(uint8_t(128 | (state & 127)));
            state >>= 7;
        }
        b.push_back(uint8_t(state));
        assert(w.ingest(b.data(),b.size()));
    }

    void course(int depth, int first = 0) {
        for (int y = 0; y < top; ++y) {
            for (int d = 1; d <= 5; ++d) block(d,y,stone);
            if (y < depth)
                for (int d = -4; d <= 0; ++d) block(d,y,water);
            if (y >= first) block(0,y,f.wet + (y >= depth));
        }
    }

    void start(double d, double y, double vy = 0) {
        Bytes b{0x46,1};
        for (double v : {8.5+d*f.x,y,8.5+d*f.z,0.,vy,0.}) put(b,std::bit_cast<uint64_t>(v),8);
        put(b,std::bit_cast<uint32_t>(f.yaw),4);
        put(b,0,8);
        assert(p.ingest(b.data(),b.size(),sink));
    }

    double distance() const { return (p.x-8.5)*f.x + (p.z-8.5)*f.z; }
    void step(uint16_t keys = 0) {
        flags = -1;
        assert(p.tick(w,{keys},sink));
        assert(!p.terrain_wait);
    }
    void steps(int n, uint16_t keys = 0) {
        for (int i = 0; i < n; ++i) step(keys);
    }
};

void ascend(Face f, int depth, int first, uint16_t keys, double d = -1, double y = 0) {
    Game g(f);
    g.course(depth, first);
    g.start(d,y);
    bool climbed = false, wet = false, swam = false;
    for (int i = 0; i < 140 && g.distance() < 1; ++i) {
        const double before = g.p.y;
        g.step(keys);
        wet |= g.p.in_water();
        swam |= g.p.swimming();
        if (g.p.y >= first+1 && g.p.y >= 2 && g.p.y < top && g.p.y > before) {
            assert(near(g.distance(),contact));
            assert(!g.p.grounded && !g.p.swimming() && g.flags == 2);
            assert(g.p.y-before <= .2);
            climbed = true;
        }
    }
    if (g.distance() < 1)
        std::fprintf(stderr,"stuck: state=%d depth=%d first=%d keys=%d d=%.4f y=%.4f\n",
                     f.wet,depth,first,keys,g.distance(),g.p.y);
    assert(climbed && g.distance() >= 1 && wet == (depth > 0));
    if (depth >= 2 && (keys & sprint) && d < 0) assert(swam);
    g.steps(30);
    assert(near(g.p.y,top) && g.p.grounded && !g.p.in_water() && !g.p.eyes_underwater(g.w));
}

void controls(Face f, int depth) {
    Game g(f);
    g.course(depth);
    g.start(contact,2.5,-1);
    g.step();
    assert(near(g.p.y,2.35));
    g.steps(12,sneak);
    g.steps(12,forward | sneak);
    g.steps(12,jump | sneak);
    assert(near(g.p.y,2.35) && !g.p.grounded && near(g.p.eye_y()-g.p.y,1.27));
    g.p.yaw += 180;
    g.steps(8,jump);
    assert(g.p.y > 3 && near(g.distance(),contact));
    const double held = g.p.y;
    g.steps(5,sneak);
    assert(near(g.p.y,held));
    g.steps(4,back);
    assert(g.p.y > held);
    g.steps(20,forward);
    assert(g.distance() < contact-.5 && g.p.y < held);

    // In the ladder cell, but still separated from the face.
    g.start(contact-.01,2.5);
    g.steps(6,sneak);
    assert(g.p.y < 2);
    g.start(contact-.01,2.5);
    g.steps(5,jump);
    assert(g.p.y < (depth ? 2.9 : 2.5));

    g.start(contact,2.5);
    g.steps(5,left);
    assert(g.p.y < 2.5);
    g.start(contact,2.5);
    g.step(sneak);
    g.block(0,2,depth ? water : 0);
    g.block(0,3,depth ? water : 0);
    g.steps(5,sneak);
    assert(g.p.y < 2.5);
}

void limits() {
    Game roof;
    roof.course(3);
    roof.block(0,5,stone);
    roof.start(-1,0);
    roof.steps(100,forward | jump);
    assert(near(roof.p.y,5-double(1.8f)) && near(roof.distance(),contact));
    roof.steps(20,forward);
    assert(near(roof.p.y,5-double(1.8f)));

    Game side;
    side.course(0);
    side.start(.1,0);
    side.p.x = 8-radius; // Press sideways into the thin edge, not the climbing face.
    side.steps(30,left);
    assert(near(side.p.x,8-radius) && side.p.grounded && near(side.p.y,0));

    Game wall;
    wall.course(0,top);
    wall.start(-1,0);
    wall.steps(25,forward);
    assert(wall.p.grounded && near(wall.p.y,0) && near(wall.distance(),.5-radius));
    wall.step(jump);
    assert(near(wall.p.y,.42));
    wall.steps(20);
    assert(wall.p.grounded && near(wall.p.y,0));

    Game flight;
    flight.course(0);
    flight.p.reset(1,1);
    flight.start(contact,2);
    flight.step(512 | jump);
    assert(near(flight.p.y,2.15));
    flight.p.reset(3,1);
    flight.start(contact,2);
    flight.steps(6,forward);
    assert(flight.distance() > .5 && near(flight.p.y,2));
}

void water_edges() {
    Game pool;
    pool.course(3,3);
    pool.start(-1,0);
    pool.steps(50,forward); // Below the first rung and out of reach.
    assert(near(pool.p.y,0) && near(pool.distance(),.5-radius));
    pool.steps(60,jump); // Up alone must not move sideways under an overhang.
    assert(near(pool.p.y,3-double(1.8f)) && near(pool.distance(),.5-radius));
    pool.steps(30,forward | jump);
    assert(pool.p.y > 3 && !pool.p.in_water());

    pool.start(contact,2.94); // Between the water surface and first dry rung.
    pool.step(forward);
    assert(pool.p.y > 3 && !pool.p.in_water());

    Game wall;
    wall.course(3,top);
    wall.start(-1,0);
    wall.steps(90,forward | jump);
    assert(wall.p.y < 3.2 && near(wall.distance(),.5-radius));

    Game rim;
    rim.course(3);
    rim.block(0,top-1,0); // The bank is one block higher than the ladder.
    rim.start(-1,0);
    rim.steps(100,forward);
    assert(near(rim.p.y,top-1) && rim.p.grounded && near(rim.distance(),.5-radius));
    rim.step(forward | jump);
    rim.steps(15,forward);
    assert(rim.p.grounded && near(rim.p.y,top) && rim.distance() > 1);
}

void eyes() {
    Game g;
    g.block(0,0,water);
    g.start(0,0);
    g.step();
    assert(g.p.in_water() && !g.p.eyes_underwater(g.w));
    g.block(0,1,water);
    assert(g.p.eyes_underwater(g.w));
    g.block(0,1,102); // Lava.
    assert(!g.p.eyes_underwater(g.w));
    g.block(0,1,5134); // Waterlogged oak sign.
    assert(g.p.eyes_underwater(g.w));
    g.block(0,1,0);
    g.block(1,1,water);
    g.start(.4,0); // Only the front of the body overlaps the water at eye height.
    g.step();
    assert(g.p.in_water() && !g.p.eyes_underwater(g.w));

    // Give the feet room below zero when sampling very shallow flows.
    for (int y = -3; y < 0; ++y) g.block(0,y,water);
    for (int level = 0; level < 8; ++level) {
        g.block(0,1,water+level);
        const double surface = 1 + (8-level)/9.;
        g.start(0,surface-1.62-.0001);
        assert(g.p.eyes_underwater(g.w));
        g.start(0,surface-1.62);
        assert(!g.p.eyes_underwater(g.w));
        g.start(0,surface-1.62+.0001);
        assert(!g.p.eyes_underwater(g.w));
    }
    g.block(0,2,water); // A covered water cell is full, even above its own surface.
    g.start(0,1.96-1.62);
    assert(g.p.eyes_underwater(g.w));

    g.start(9,0); // Unloaded column.
    assert(!g.p.eyes_underwater(g.w));
    g.start(0,-2.2);
    g.step();
    assert(g.p.in_water() && g.p.eyes_underwater(g.w));
    g.block(0,-1,0);
    assert(!g.p.eyes_underwater(g.w));

    Game pose;
    pose.block(0,0,water);
    pose.block(0,1,water+4);
    pose.start(0,0);
    pose.step();
    assert(!pose.p.eyes_underwater(pose.w));
    pose.step(sneak);
    assert(pose.p.eyes_underwater(pose.w));
    pose.step();
    assert(!pose.p.eyes_underwater(pose.w));
    pose.step(forward | sprint);
    assert(pose.p.swimming() && pose.p.eyes_underwater(pose.w));

    for (Face f : faces) {
        Game ladder(f);
        ladder.course(3);
        ladder.start(contact,0);
        ladder.step();
        assert(ladder.p.in_water() && ladder.p.eyes_underwater(ladder.w));
        ladder.start(contact,1.4);
        ladder.step();
        assert(ladder.p.in_water() && !ladder.p.eyes_underwater(ladder.w));
        ladder.step(sneak);
        assert(ladder.p.eyes_underwater(ladder.w));
        ladder.steps(18,forward);
        assert(!ladder.p.in_water() && !ladder.p.eyes_underwater(ladder.w));
    }
}
} // namespace

int main() {
    eyes();
    for (Face f : faces) {
        for (int depth : {0,3,top}) {
            ascend(f,depth,0,forward);
            ascend(f,depth,0,forward | jump);
            ascend(f,depth,0,forward | sprint);
        }
        controls(f,0);
        controls(f,top);
        ascend(f,1,1,forward);
        ascend(f,3,3,forward,contact,2.5);
        ascend(f,3,3,forward | jump);
        // Already against the wall, swimming up under a projecting bottom rung.
        ascend(f,3,3,forward | jump,.5-radius);
        ascend(f,3,3,forward | jump | sprint);
        ascend(f,4,3,forward | jump | sprint,.5-radius);
    }
    limits();
    water_edges();
    std::puts("PASS ladder: protocol 774, dry and waterlogged faces, water exit, controls and eyes");
}
