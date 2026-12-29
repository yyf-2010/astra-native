// Standalone offline renderer probe. terrain_water.py compares two builds.
#include "renderer.hpp"
#include "preview_cache.hpp"
#include "world.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <cstdlib>
#include <vector>

namespace {
using R = mc::Renderer;
void check(bool ok) {
    if (!ok) std::abort();
}
void put(mc::World& world, int x, int y, int z, unsigned id) {
    const uint64_t pos = (uint64_t(x) << 38) | (uint64_t(z) << 12) | unsigned(y);
    uint8_t update[12] = {8};
    for (int i = 0; i < 8; ++i) update[8-i] = uint8_t(pos >> (8*i));
    int n = 9;
    while (id >= 128) {
        update[n++] = uint8_t(id | 128);
        id >>= 7;
    }
    update[n++] = uint8_t(id);
    check(world.ingest(update, n));
}

void run(int scene, int repeats, bool dump) {
    mc::World world;
    R renderer;
    check(world.init(0, 16, 1, scene == 2) && renderer.init());
    for (int chunk = 0; chunk < 2; ++chunk) {
        uint8_t air[24] = {0x2c};
        air[8] = uint8_t(chunk);
        air[10] = 6;
        check(world.ingest(air, sizeof air));
    }
    // T1 deep pool across a section seam. T2 separated curtains, partial
    // flows, solid occluders and holes through to the bottom.
    for (int z = 0; z < 32; ++z)
        for (int x = 0; x < 16; ++x) {
            put(world, x, 0, z, 1);
            for (int y = 1; y <= 12; ++y) {
                if (scene == 1) put(world, x, y, z, 86);
                else if (z % 3 == 0 && (x+y)%9)
                    put(world, x, y, z, y == 12 ? 86+x%8 : 86);
                else if (z%5 == 2 && x%4 && y < 8) put(world, x, y, z, 1);
            }
        }
    check(world.block(8, 5, 15) == 86 && world.block(8, 0, 16) == 1);
    constexpr int count = R::width * R::height;
    std::vector<uint16_t> pixels(count);
    struct View { double x,y,z; float yaw,pitch; };
    constexpr View views[] = {
        {8,16,-3,0,24}, {8.5,7.5,1.5,0,0}, {8,5,15.999,179,7},
        {7.999,12.875,4,13,1}, {8,21,16,45,90}, {-2,4,0,-45,-12},
        {12.125,0.975,17,138.2f,-43}, {8,12.88,10,0,0}
    };
    auto frame = [&](View v) {
        renderer.render(world,v.x,v.y,v.z,v.yaw,v.pitch,pixels.data());
        check(renderer.frame_ready());
        if (dump) {
            check(renderer.depth_image() != nullptr);
            check(std::fwrite(pixels.data(), sizeof(uint16_t), count, stdout) == count);
            check(std::fwrite(renderer.depth_image(), sizeof(float), count, stdout) == count);
        }
    };
    if (!dump) for (auto v : views) frame(v);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < repeats; ++i) for (auto v : views) frame(v);
    const auto duration = std::chrono::steady_clock::now() - start;
    if (!dump) std::printf("T%d %.2f us/frame\n", scene,
        std::chrono::duration<double,std::micro>(duration).count() / (repeats * std::size(views)));
    else {
        frame({8,20,16,0,90});
        const float* depth = renderer.depth_image();
        check(std::any_of(depth, depth + count, [](float z) { return std::isfinite(z); }));
        // Edit an interior neighbor's cap across a group boundary. This
        // exposes a side that was previously hidden even from inside water.
        for (unsigned id : {0u, 562u, 2054u, 86u}) {
            put(world, 8, 6, 8, id);
            frame({8.5,5.97,8.5,0,0});
            frame({8.5,6.25,8.5,90,24});
        }
        // Invalidate a warm page at a section edge, then restore.
        for (unsigned id : {0u, 90u, 86u}) {
            put(world, 8, 6, 15, id);
            frame({8.5,5.5,14.5,0,-30});
            frame({9.5,6.5,15.5,90,0});
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    if (std::getenv("ASTRA_TEST_EXPANDED")) mc::preview_cache_mib = 4;
    const int repeats = argc > 1 ? std::atoi(argv[1]) : 1;
    for (int scene : {1,2}) run(scene, std::max(1,repeats), repeats == 0);
}
