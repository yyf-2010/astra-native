#include "renderer.hpp"
#include "raster.hpp"
#include "blocks.hpp"
#include "block_atlas.hpp"
#include "block_motion.hpp"
#include "entities.hpp"
#include "native_memory.hpp"
#include "world.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <type_traits>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define MC_RASTER_IRAM IRAM_ATTR
#else
#define MC_RASTER_IRAM
#endif

namespace mc {
namespace {

constexpr int w = Renderer::width, h = Renderer::height;
static_assert(w % 8 == 0 && h % 4 == 0 && w <= UINT16_MAX,
              "frame dimensions must fit the coverage mask and scan edges");
constexpr float focal = Renderer::focal;
constexpr float near_z = Renderer::near_clip, far_z = Renderer::far_clip;
constexpr float infinity = std::numeric_limits<float>::infinity();
constexpr int pixels = w * h;
constexpr uint16_t mist = 0xc75e;
constexpr uint16_t deep = 0x128f;
thread_local bool preview_water_static = false;

using raster::Scan;
using raster::Vec;
using raster::texture_coordinate;

struct Cell {
    int x, y, z;
    Cell step(int axis, int amount) const {
        return {x + (axis == 0 ? amount : 0), y + (axis == 1 ? amount : 0),
                z + (axis == 2 ? amount : 0)};
    }
};

// Patch light around changed emitters when a server only sent block states.
// Rebuild on section or camera-window changes, then both workers only sample it.
struct LocalLight {
    static constexpr int width = 24, height = 16, plane = width*width;
    Cell base{};
    unsigned generations[18]{};
    bool active = false;
    uint8_t levels[height*plane];

    uint8_t at(Cell cell) const {
        const unsigned x = unsigned(cell.x-base.x), y = unsigned(cell.y-base.y), z = unsigned(cell.z-base.z);
        if (x >= width || y >= height || z >= width) return 0;
        const auto level = levels[y*plane+z*width+x];
        return level == 255 ? 0 : level;
    }

    void refresh(const World& world, Cell eye);
};

// Work in eye-relative floats. Subtract the double-precision world position
// only once, preserving fractions even at the edges of the world.
struct Camera {
    double x, y, z;
    Cell base{};
    Vec fraction, right, down, forward, extent;
    Vec row[h], dx;
    bool ready = false;

    void set(double ex, double ey, double ez, float yaw, float pitch) {
        x = ex;
        y = ey;
        z = ez;
        base = {int(std::floor(x)), int(std::floor(y)), int(std::floor(z))};
        fraction = {float(x - base.x), float(y - base.y), float(z - base.z)};
        constexpr double degrees=3.14159265358979323846/180.0;
        const double a = std::remainder(yaw, 360.0f) * degrees;
        const double b = std::clamp(pitch, -90.0f, 90.0f) * degrees;
        const float c = std::cos(a), s = std::sin(a), p = std::sin(b), q = std::cos(b);
        right = {-c, 0, -s};
        down = {s * p, -q, -c * p};
        forward = {-s * q, -p, c * q};
        extent = {right.extent(), down.extent(), forward.extent()};
        dx = right * (1.0f / focal);
        for (int i = 0; i < h; ++i) {
            row[i] = forward + down * ((i + 0.5f - h / 2) / focal) + dx * (0.5f - w / 2);
        }
    }

    Vec local(Cell at) const {
        return {float(at.x - base.x) - fraction.x, float(at.y - base.y) - fraction.y,
                float(at.z - base.z) - fraction.z};
    }
    Vec turn(Vec v) const { return {right.dot(v), down.dot(v), forward.dot(v)}; }
};

// The separated channels let a single 32-bit multiply scale RGB565.
// All weights are in [0,32] with no overflow even at full white.
using Wide = uint32_t;
constexpr Wide mask = 0x07e0f81fu;
constexpr Wide expand(uint16_t c) { return (c | (Wide(c) << 16)) & mask; }
inline uint16_t narrow(Wide v) {
    v = (v >> 5) & mask;
    return uint16_t(v | (v >> 16));
}
inline uint16_t blend(uint16_t a, uint16_t b, unsigned weight) {
    return narrow(expand(a) * (32 - weight) + expand(b) * weight);
}

// Keep all 16 thresholds but group nearby ones along each scanline. A
// checkerboard changes both left and upper neighbours on almost every pixel
// and defeats the preview's spatial predictor. Phase stays in screen space.
struct SkyRow {
    uint16_t colors[4];
    SkyRow(int y, uint16_t start, uint16_t end, float amount) {
        const float fraction = std::clamp(amount, 0.f, 1.f);
        if constexpr (Renderer::scale == 1) {
            std::fill_n(colors, 4, blend(start, end, unsigned(32 * fraction)));
            return;
        }
        constexpr unsigned threshold[4][4] = {{7,5,3,1},{15,13,11,9},{6,4,2,0},{14,12,10,8}};
        constexpr unsigned one = 1u << 16;
        const unsigned t = unsigned(one * fraction + .5f);
        for (int i=0; i<4; ++i) {
            const unsigned bias = (2 * threshold[y & 3][i] + 1) * (one / 32);
            const auto channel = [&](int shift, int limit) {
                const unsigned a=(start >> shift)&limit, b=(end >> shift)&limit;
                // Oppose green to red and blue so rounding errors partially
                // cancel in luminance. Each channel still spans both endpoints.
                const unsigned rounding = shift == 5 ? one - bias : bias;
                return ((a*(one-t) + b*t + rounding) >> 16) << shift;
            };
            colors[i] = uint16_t(channel(11,31) | channel(5,63) | channel(0,31));
        }
    }
    void tile(uint16_t* dest) const { std::memcpy(dest, colors, sizeof colors); }
};

uint32_t noise(uint32_t x, uint32_t z) {
    uint32_t v = x * 0x9e3779b1u + z * 0x85ebca77u;
    v ^= v >> 16;
    v *= 0x7feb352du;
    return v ^ (v >> 15);
}

// Each texel selects the main pigment or its accent (bit 6), and a five-bit
// shade plus full intensity. Zero is a cutout. These are original patterns,
// drawn with small integer functions once, never sampled from a game asset.
enum Tile : uint8_t {
    Rock, Soil, Meadow, Bank, Sand, Cobble, Bark, Rings, Boards, Leaves,
    Brick, Ore, Metal, Fabric, Glass, Water, Lava, Ice, Snow, Sprig, Flower,
    Glow, Torch, Mat, Portal, Ladder, Crystal, Panel, Chest, CraftTop, CraftSide, TileCount
};

int pattern(Tile tile, int u, int v) {
    const uint32_t n = noise(u, v);
    const int speck = int(n & 3);
    const int ax = std::abs(u - 7), ay = std::abs(v - 7);
    const int edge = std::min({u, v, 15 - u, 15 - v});
    const int band = int(noise(u / 3, (v + (u / 6)) / 2) & 3);
    constexpr int accent = 64;
    switch (tile) {
    case Rock:
        return 24 + band + speck + ((u + v * 3) % 11 < 3 ? 2 : 0);
    case Soil:
        return (n % 11 == 1 ? 20 : 24 + speck + band);
    case Meadow:
        return ((n & 31) < 3 ? accent : 0) + 25 + band + speck;
    case Bank:
        return v < 3 + int(noise(u / 2, 1) & 3) ? 26 + speck + band : accent + 23 + speck + band;
    case Sand:
        return n % 13 == 0 ? 23 : 27 + speck + (band >> 1);
    case Cobble: {
        const int x = (u + (v / 5) * 3) % 7, y = v % 5;
        if (!x || !y) return 17 + speck;
        return (x == 1 || y == 1 ? 29 : 23) + speck;
    }
    case Bark:
        return 20 + int(noise((u + (v / 7)) / 2, 5) % 10) + speck;
    case Rings:
        return edge < 2 ? 22 + speck : accent + 26 + ((ax * ax + ay * ay) / 6 % 3) * 3;
    case CraftTop:
        if (edge < 1 || u==5 || u==10 || v==5 || v==10) return accent + 23;
        return 28 + speck;
    case CraftSide:
        if (v<2 || edge==0) return accent + 25;
        if ((u==5 && v>=4 && v<=12) || (v==4 && u>=3 && u<=8) ||
            (u==11 && v>=7 && v<=12)) return accent + 30;
        return 25 + speck;
    case Boards:
        if (v % 4 == 3 || (u + 5 * (v / 4)) % 16 == 0) return 19 + speck;
        return (v % 4 == 0 ? 29 : 25) + speck;
    case Leaves:
        return ((u + 2 * v + band) % 9 < 2 ? accent : 0) + 21 + 2 * band + speck;
    case Brick:
        if (v % 4 == 0 || (u + (v / 4) * 4) % 8 == 0) return accent + 29;
        return (v % 4 == 1 ? 28 : 24) + speck;
    case Ore:
        return ((u + 3 * (v / 2) + band) % 9 < 3 ? accent : 0) + 26 + speck + band;
    case Metal:
        return !edge ? 20 : 26 + ((u + v) / 3 % 7);
    case Fabric:
        return 27 + ((u ^ v) & 1) + speck;
    case Glass:
        return !edge ? accent + 29 : (u + v) % 13 < 2 ? accent + 32 : 26;
    case Water:
        return ((u + 4 * v + band) % 17 < 2 ? accent : 0) + 25 + band + speck;
    case Lava:
        return ((u + v + band) % 7 < 2 ? accent : 0) + 26 + speck + band;
    case Ice:
        return ((u + 2 * v) % 9 == 1 ? accent : 0) + 27 + band;
    case Snow:
        return 29 + (band == 0 ? speck : 2);
    case Sprig: {
        const int lean = (15 - v) / 3;
        const int leaf = std::abs(ax - lean) % 5;
        if (v < 2 + int(noise(u, 7) % 6) || leaf > 1 + v / 8) return 0;
        return (u % 3 == 0 ? accent : 0) + 28 - v / 3 + speck;
    }
    case Flower:
        if (ax + std::abs(v - 4) < 5 || (v < 7 && v > 1 && ax < 4)) return accent + 29 + speck;
        return (ax <= 1 || (ay >= 2 && ay <= 5 && ax + ay <= 7 && v > 7)) ? 26 + speck : 0;
    case Glow:
        return edge < 2 ? 22 + speck : accent + 29 + speck;
    case Torch:
        if (v < 6) return ax < 3 && ax <= v ? accent + 32 : 0;
        return ax <= 1 ? 24 + speck : 0;
    case Mat:
        return ax == 4 ? accent + 32 : (v & 3) == 1 ? 25 : 0;
    case Portal:
        return (n % 7 ? 0 : accent) + 23 + speck + band;
    case Ladder:
        return ax > 5 || v % 4 == 1 ? 25 + speck : 0;
    case Crystal:
        return ((u + v) % 8 == 1 ? accent : 0) + 23 + (ax + ay) % 10;
    case Panel:
        return ax < 6 && v > 5 && v < 13 ? accent + 26 : 24 + speck;
    case Chest:
        if (ax <= 1 && (v >= 5 && v <= 9)) return accent + 31;
        return edge < 2 || v == 7 ? 16 : 27 + speck;
    default:
        return 32;
    }
}

struct Atlas {
    uint8_t tile[TileCount][256];
    uint8_t medium[TileCount][64];
    uint8_t small[TileCount][16];
    uint8_t cloud[64][64];

    // The atlas is generated once per session. Keep unrolled texture and
    // cloud generation out of the flash budget for per-frame code.
#ifdef ESP_PLATFORM
    [[gnu::optimize("Os"), gnu::noinline]]
#endif
    void init() {
        for (int i = 0; i < TileCount; ++i) {
            for (int v = 0; v < 16; ++v)
                for (int u = 0; u < 16; ++u)
                    tile[i][v * 16 + u] = uint8_t(pattern(Tile(i), u, v));
            // Filter each mip directly from the original, preserving cutouts.
            for (int size : {4, 8}) {
                uint8_t* mip = size == 4 ? small[i] : medium[i];
                const int step = 16 / size, taps = step * step;
                for (int q = 0; q < size * size; ++q) {
                    const int start = (q / size * 16 + q % size) * step;
                    int total = 0, accent = 0, count = 0;
                    for (int k = 0; k < taps; ++k) {
                        const uint8_t t = tile[i][start + k / step * 16 + k % step];
                        count += t != 0;
                        total += t & 63;
                        accent += t >> 6;
                    }
                    mip[q] = 4 * count <= taps ? 0 : uint8_t((total + count / 2) / count +
                                                             (2 * accent >= count ? 64 : 0));
                }
            }
        }
        // Seamless two-octave value noise on a horizontal cloud deck.
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 64; ++x) {
                const auto octave = [x, y](int size) {
                    const int u = x / size, v = y / size, a = x % size, b = y % size;
                    const auto value = [size](int i, int j) {
                        return int(noise(i % (64 / size), j % (64 / size)) & 255);
                    };
                    return ((value(u, v) * (size - a) + value(u + 1, v) * a) * (size - b)
                          + (value(u, v + 1) * (size - a) + value(u + 1, v + 1) * a) * b)
                         / (size * size);
                };
                cloud[y][x] = uint8_t((3 * octave(8) + octave(2)) / 4);
            }
        }
    }
};

struct Surface {
    Tile tile;
    uint16_t base, accent;
};

// For horizontal faces (u,v)=(x,z), otherwise u runs along the wall and
// v goes down. Material details include log axis, furnace facing and ore host.
Surface surface(const BlockVisual& b, int axis, int sign) {
    const uint16_t c = b.color;
    switch (b.material) {
    case Material::Turf:
        if (axis != 1) return {Bank, c, 0xb389};
        return sign > 0 ? Surface{Meadow, c, blend(c, 0xff8e, 10)} : Surface{Soil, 0xb389, 0};
    case Material::Earth: return {Soil, c, 0};
    case Material::Sand: return {Sand, c, 0};
    case Material::Cobble: return {Cobble, c, 0};
    case Material::Bark: return {b.detail == axis ? Rings : Bark, c, blend(c, 0xff16, 18)};
    case Material::Boards: return {Boards, c, 0};
    case Material::Leaves: return {Leaves, c, blend(c, 0xff73, 9)};
    case Material::Brick: return {Brick, c, blend(c, 0xff59, 16)};
    case Material::Ore: {
        constexpr uint16_t host[] = {0x9cf5, 0x5b0e, 0x91e9};
        return {Ore, host[std::min<unsigned>(b.detail, 2)], c};
    }
    case Material::Metal: return {Metal, c, 0};
    case Material::Fabric: return {Fabric, c, 0};
    case Material::Glass: return {Glass, c, blend(c, 0xffff, 24)};
    case Material::Water: return {Water, c, 0x8f9f};
    case Material::Lava: return {Lava, c, 0xff29};
    case Material::Ice: return {Ice, c, 0xe7ff};
    case Material::Snow: return {Snow, c, 0};
    case Material::Sprig: return {Sprig, c, 0xb6ee};
    case Material::Flower: return {Flower, 0x6589, c};
    case Material::Glow: return {Glow, c, blend(c, 0xfff8, 22)};
    case Material::Torch: return {Torch, 0xba87, c};
    case Material::Mat: return {Mat, c, 0xdf1c};
    case Material::Sign:
    case Material::Gate: return {Boards, c, 0};
    case Material::Portal: return {Portal, c, 0xe59f};
    case Material::Vine: return {Sprig, c, 0x7d8a};
    case Material::Ladder: return {Ladder, c, 0};
    case Material::Crystal: return {Crystal, c, 0xf6bf};
    case Material::Panel:
        if ((axis == 2 && b.detail == (sign > 0 ? 2 : 1)) ||
            (axis == 0 && b.detail == (sign > 0 ? 4 : 3))) {
            return {Panel, c, uint16_t(b.emission ? 0xfb88 : 0x39c9)};
        }
        return {Rock, c, 0};
    case Material::Crafting: return {axis==1 && sign>0 ? CraftTop : CraftSide, c, 0x5145};
    case Material::Chest: return {Chest, c, 0xff57};
    default: return {Rock, c, 0};
    }
}

inline Vec point(int axis, float plane, float u, float v) {
    if (axis == 0) return {plane, v, u};
    if (axis == 1) return {u, plane, v};
    return {u, v, plane};
}

bool full_cube(const BlockVisual& b) {
    if (b.count != 1 || !b.boxes) return false;
    const BlockBox& p = *b.boxes;
    return p.x0 == 0 && p.z0 == 0 && p.y0 == 0 && p.x1 == 32 && p.y1 == 32 && p.z1 == 32;
}

bool opaque_cube(uint16_t id, const BlockVisual& b) {
    if (const auto* model=block_model(id)) return model->opaque();
    switch (b.material) {
    case Material::Invisible: case Material::Glass: case Material::Water: case Material::Lava:
    case Material::Sprig: case Material::Flower: case Material::Torch: case Material::Mat:
    case Material::Vine: case Material::Portal: case Material::Sign: case Material::Ladder:
        return false;
    default:
        return full_cube(b);
    }
}

void LocalLight::refresh(const World& world, Cell eye) {
    const Cell start{(eye.x & ~7)-8,(eye.y & ~3)-8,(eye.z & ~7)-8};
    bool changed = start.x != base.x || start.y != base.y || start.z != base.z;
    bool needed = false;
    unsigned i = 0;
    for (int y=start.y & ~15; y<start.y+height; y+=16)
        for (int z=start.z & ~15; z<start.z+width; z+=16)
            for (int x=start.x & ~15; x<start.x+width; x+=16) {
                const auto section = world.view(x,y,z);
                changed |= generations[i] != section.generation;
                generations[i++] = section.generation;
                needed |= section.local_light;
            }
    if (!changed) return;
    base = start;
    active = false;
    if (!needed) return;
    unsigned max_light = 0;
    uint16_t previous = UINT16_MAX;
    uint8_t value = 255;
    for (int y=0; y<height; ++y)
        for (int z=0; z<width; ++z)
            for (int x=0; x<width; ++x) {
                const uint16_t id = world.block(base.x+x,base.y+y,base.z+z);
                if (id != previous) {
                    previous = id;
                    const auto block = block_visual(id);
                    value = block.emission ? block.emission : (id == UINT16_MAX || opaque_cube(id,block) ? 255 : 0);
                    if (value != 255) max_light = std::max(max_light,unsigned(value));
                }
                levels[y*plane+z*width+x] = value;
            }
    active = max_light > 0;
    for (unsigned strength=max_light; strength>1; --strength) {
        const auto spread = [&](unsigned at) {
            if (levels[at] < strength-1) levels[at] = uint8_t(strength-1);
        };
        for (int y=0; y<height; ++y)
            for (int z=0; z<width; ++z)
                for (int x=0; x<width; ++x) {
                    const unsigned at = unsigned(y*plane+z*width+x);
                    if (levels[at] != strength) continue;
                    if (x) spread(at-1);
                    if (x+1<width) spread(at+1);
                    if (z) spread(at-width);
                    if (z+1<width) spread(at+width);
                    if (y) spread(at-plane);
                    if (y+1<height) spread(at+plane);
                }
    }
}

struct Cached {
    BlockVisual visual;
    uint16_t id;
    bool opaque;
};
struct Filter {
    float depth;
    uint16_t color;
    uint8_t alpha;
};

struct Voxel {
    Cell cell;
    Vec origin;
    BlockVisual visual;
    uint32_t hash;
};


// Faces are ordered -X, +X, -Y, +Y, -Z, +Z. Complex shapes use the
// ordinary exact path. Each 4x4x4 group is built only on first visibility.
constexpr uint8_t complex_shape = 64, primary_state = 128;
struct SurfaceGroup {
    uint32_t slots[2];
    uint8_t faces[64];
    uint8_t directions;
    // Reuse the alignment padding to avoid two dependent PSRAM loads for
    // the first material and all its repeats. Bit 7 never enters directions.
    uint16_t primary;
};
static_assert(sizeof(SurfaceGroup) == 76, "surface cache storage budget");
struct SurfacePage {
    unsigned source, adjacent[6];
    uint8_t valid[8], present[8];
    SurfaceGroup groups[64];
};
struct SurfaceCache {
    // The largest active world window is much bigger than the visible
    // surface. Reserve only 144 pages, then reuse in FIFO order.
    static constexpr unsigned capacity = 144;
    // Include diagonal frustum corners at the longer Linux preview range.
    static constexpr int side = Renderer::scale >= 2 ? 15 : 9;
    uint8_t directory[side * side * side]{};
    unsigned cursor = 0;
    SurfacePage pages[capacity];
    uint8_t shape[29671]{};
    SurfaceCache() {
        for (auto& page : pages) page.source = 0;
        shape[0] = 1;
    }
};


bool spans(Scan& scan, const Camera& camera, int axis, float plane,
           float u0, float v0, float u1, float v1) {
    const Vec quad[] = {camera.turn(point(axis, plane, u0, v0)),
                        camera.turn(point(axis, plane, u1, v0)),
                        camera.turn(point(axis, plane, u1, v1)),
                        camera.turn(point(axis, plane, u0, v1))};
    return scan.project(quad);
}

}  // namespace

bool set_preview_water_static(bool enabled) {
    const bool changed = preview_water_static != enabled;
    preview_water_static = enabled;
    return changed;
}

struct Renderer::Data {
    Camera cam;
    Atlas* atlas = nullptr; // One immutable copy for both workers.
    LocalLight* local_light = nullptr;
    Cached cache[128];
    Scan scan;
    const World* world = nullptr;
    uint16_t* out = nullptr;
    uint8_t covered[h / 4][w / 4];
    int remaining;
    bool submerged = false, filtered = false, static_water = false;
    float* zbuf;
    bool owns_depth = false;
    uint32_t* filter_mask;
    Filter* filters;
    int area = 0;
    Vec sides[4];
    float widths[4];
    uint32_t elapsed = 0;
    const Dispatcher* timer = nullptr;
    void part();
    static void run(void* data) { static_cast<Data*>(data)->part(); }

    const Cached& info(uint16_t id) {
        Cached& entry = cache[id & 127];
        if (entry.id != id) {
            entry.visual = block_visual(id);
            // Kelp and seagrass have a liquid registry flag but no
            // waterlogged property. Treat them as water-bearing only in
            // this visual cache, also for fluid adjacency and eye fog.
            if (entry.visual.material==Material::Sprig && liquid(id) && block_model(id))
                entry.visual.waterlogged=true;
            entry.id = id;
            entry.opaque = opaque_cube(id,entry.visual);
        }
        return entry;
    }

    uint16_t state(Cell at) const { return world->block(at.x, at.y, at.z); }
    static bool same_fluid(Material fluid, const BlockVisual& neighbor) {
        return fluid == neighbor.material || (fluid == Material::Water && neighbor.waterlogged);
    }
    int fluid_height(Cell at, const BlockVisual& visual) {
        const uint16_t above = state(at.step(1, 1));
        if (above != 0 && above != UINT16_MAX && same_fluid(visual.material, info(above).visual))
            return 32;
        const int level = visual.waterlogged || visual.detail >= 8 ? 0 : visual.detail;
        return ((8 - level) * 32 + 4) / 9;
    }
    bool closed(Cell at) {
        const uint16_t id = state(at);
        return id != 0 && id != UINT16_MAX && info(id).opaque;
    }

    void face(const Voxel& b, int axis, float plane, float u0, float v0, float u1,
              float v1, bool boundary, bool stretch = false, bool exposed = false);
    void box(const Voxel& b, BlockBox bounds);
    void draw_model(const Voxel& b, const BlockAtlas::State& model, unsigned exposed);
    void model_face(const Voxel& b, const BlockAtlas::Quad& q);
    void draw(Cell cell, uint16_t id);
    bool visible(Cell low, int size) const;
    SurfaceCache& surfaces;
    explicit Data(SurfaceCache& cache_storage) : surfaces(cache_storage) {}
    uint8_t classify(uint16_t id);
    SurfacePage& page(Cell low, World::SectionView section);
    void build_group(SurfaceGroup& g, Cell low, World::SectionView section);
    void group(const SurfaceGroup& g, Cell low, World::SectionView section);
    void geometry();
    void sky();
    void composite();
};

#include "block_renderer.inc"

// A span is a set of rays hitting a single axis-aligned plane. Intersect
// directly to obtain perspective-correct UVs and forward depth. Ground and
// ceiling spans need just one divide per row, even at steep camera angles.
void MC_RASTER_IRAM Renderer::Data::face(const Voxel& b, int axis, float plane, float u0, float v0,
                          float u1, float v1, bool boundary, bool stretch, bool exposed) {
    const int u = axis == 0 ? 2 : 0, v = axis == 1 ? 2 : 1;
    const int sign = plane > 0 ? -1 : 1;
    const Cell light_cell = boundary ? b.cell.step(axis, sign) : b.cell;
    const Material material = b.visual.material;
    if (boundary && !exposed) {
        const uint16_t id = state(light_cell);
        if (id != 0 && id != UINT16_MAX) {
            const Cached& side = info(id);
            if (side.opaque) return;
            if (same_fluid(material, side.visual)) {
                if (material == Material::Glass && side.visual.color == b.visual.color &&
                    full_cube(side.visual)) return;
                if (material == Material::Water || material == Material::Lava) {
                    const BlockVisual neighbor = side.visual;
                    const int height = fluid_height(light_cell, neighbor);
                    if (axis == 1) {
                        if (sign > 0 || height == 32) return;
                    } else {
                        v0 = std::max(v0, b.origin.y + height * (1.0f / 32));
                    }
                }
            }
        }
    }
    if (plane == 0 || !(u0 < u1 && v0 < v1) ||
        !spans(scan, cam, axis, plane, u0, v0, u1, v1)) return;

    // Reject occluded faces before fetching any light, palette or AO data.
    // Along one row n = ray[axis] is affine. If an old positive depth times
    // |n| is strictly less than |plane|, plane/n cannot beat that depth.
    // Keep equality (including rounding ties) for the exact test below.
    // Infinite depths are clear pixels, and zero denominators never draw.
    const float dn = cam.dx[axis];
    const float distance_to_plane = std::abs(plane);
    for (; scan.first < scan.last; ++scan.first) {
        const int y = scan.first;
        const int a = scan.edge[0][y], e = scan.edge[1][y];
        const int left = std::min(a, e), right = std::max(a, e);
        const float start = cam.row[y][axis];
        const float* row = zbuf + y * w;
        int x = left;
        if (material == Material::Water && filtered && !preview_blocks && !preview_motion) {
            // The nearest transparent sample also hides later water.
            // Keep ties for the normal per-pixel depth test.
            for (; x < right; ++x) {
                const float n = std::abs(start + x * dn);
                if (n * row[x] < distance_to_plane) continue;
                const int i = y * w + x;
                if (!(filter_mask[i >> 5] & (1u << (i & 31))) ||
                    !(n * filters[i].depth < distance_to_plane)) break;
            }
        } else {
            while (x < right && std::abs(start + x * dn) * row[x] < distance_to_plane) ++x;
        }
        if (x < right) {
            scan.edge[a > e][y] = uint16_t(x);
            break;
        }
    }
    if (scan.first == scan.last) return;

    const Surface paint = surface(b.visual, axis, sign);
    const bool transparent = material == Material::Glass || material == Material::Water;
    const Vec center = point(axis, plane, (u0 + u1) * 0.5f, (v0 + v1) * 0.5f);
    const float distance_sq = center.dot(center);
    // Use distance to the face so turning in place does not switch mip levels.
    constexpr float medium_start = focal / 8, small_start = focal / 4;
    const int size = stretch || distance_sq <= medium_start * medium_start ? 16 :
                     distance_sq <= small_start * small_start ? 8 : 4;
    const uint8_t* texture = size == 16 ? atlas->tile[paint.tile] :
                             size == 8 ? atlas->medium[paint.tile] : atlas->small[paint.tile];
    const float su = stretch ? size / (u1 - u0) : float(size);
    const float sv = stretch ? size / (v1 - v0) : float(size);
    const float ou = stretch ? u0 : b.origin[u], ov = stretch ? v0 : b.origin[v];
    const int flip = axis == 1 ? 0 : size - 1;

    int light = std::max(b.visual.emission, world->light(light_cell.x, light_cell.y, light_cell.z));
    if (material == Material::Water && axis == 1 && sign > 0)
        light = std::max(light, int(world->light(b.cell.x,b.cell.y+1,b.cell.z)));
    if (light < 14 && local_light && local_light->active)
        light = std::max(light, int(local_light->at(light_cell)));
    int slope = axis == 1 ? (sign > 0 ? 32 : 17) : axis == 0 ? (sign < 0 ? 29 : 23)
                                                           : (sign > 0 ? 27 : 24);
    if (stretch) slope = 30;
    constexpr int ambient = Renderer::scale == 1 ? 9 : 13;
    const int illumination = std::max((slope * (ambient + (light * (32-ambient) + 7) / 15)) >> 5,
                                      int(b.visual.emission) * 2);
    const bool uniform = material == Material::Boards || material == Material::Water ||
                         material == Material::Crafting;
    const unsigned shine = unsigned(std::max(ambient*2/3, illumination - int(!uniform && (b.hash & 1))));
    // Pre-tint the two palette entries once per sunlit face. Distance to the
    // eye is independent of yaw. Water, emitters and caves keep their contrast.
    unsigned air = 0;
    if constexpr (Renderer::scale > 1) {
        if (!submerged && !transparent && light > 6 && b.visual.emission < 9 && distance_sq > 324.f)
            air = unsigned(std::min(1.f,(distance_sq - 324.f) / (64.f*64.f - 324.f)) * (light-6) + .5f);
    }
    const auto shade = [&](uint16_t color) {
        const auto lit = narrow(expand(color) * shine);
        return expand(air ? blend(lit, mist, air) : lit);
    };
    const Wide primary = shade(paint.base);
    const Wide accent = shade(paint.accent);
    const ItemTile* block_tile = nullptr;
    const BlockAtlas::Texture* liquid_art = nullptr;
    if (material == Material::Water || material == Material::Lava) {
        const bool flow = axis != 1 || b.visual.detail != 0;
        liquid_art = static_water && material == Material::Water && preview_motion ?
            preview_motion->first_water[flow] : fluid_tile(material == Material::Lava, flow);
    }
    if (material == Material::Crafting) {
        const unsigned face = axis == 1 ? (sign > 0 ? 0 : 3) : (sign < 0 ? 1 : 2);
        block_tile = item_tile(crafting_texture+face);
    }
    constexpr float water_fade = 32.0f / 2.6f;
    const unsigned fog = !submerged ? 0 : distance_sq >= water_fade * water_fade ? 32 :
                         unsigned(std::sqrt(distance_sq) * 2.6f);
    const Wide haze = expand(deep) * fog;
    unsigned shade_u0 = 0, shade_u1 = 0, shade_v0 = 0, shade_v1 = 0;
    if (boundary && !transparent && size == 16 && b.visual.emission < 9 &&
        cam.forward.dot(center) < 9.0f) {
        shade_u0 = closed(light_cell.step(u, -1)) ? 5 : 0;
        shade_u1 = closed(light_cell.step(u, 1)) ? 5 : 0;
        shade_v0 = closed(light_cell.step(v, -1)) ? 5 : 0;
        shade_v1 = closed(light_cell.step(v, 1)) ? 5 : 0;
    }
    const bool ao = (shade_u0 | shade_u1 | shade_v0 | shade_v1) != 0;
    const int mirror = !uniform && (b.hash & 2) ? size - 1 : 0;
    const float du = cam.dx[u], dv = cam.dx[v];
    const bool constant_depth = dn == 0;
    // Select once per face. The common opaque, unshaded span avoids
    // transparent filter, AO, special texture and underwater checks.
    const auto rasterize = [&](auto mode) {
        constexpr bool simple = decltype(mode)::value;
        const int last = size - 1;
        // Power-of-two tiles let both flips share one linear index mask.
        const int texture_mask = flip * size + mirror;
        for (int y = scan.first; y < scan.last; ++y) {
            const int a = scan.edge[0][y], e = scan.edge[1][y];
            if (a == e) continue;
            const int left = std::min(a, e), right = std::max(a, e);
            const Vec ray = cam.row[y];
            float flat = 0;
            if (constant_depth) {
                if (ray[axis] == 0) continue;
                flat = plane / ray[axis];
                if (!(flat >= near_z && flat <= far_z)) continue;
            }
            if constexpr (simple) {
                const auto opaque_span = [&](auto depth_mode) {
                    constexpr bool perspective = decltype(depth_mode)::value;
                    float* const depth = zbuf + y * w;
                    uint16_t* const color = out + y * w;
                    uint8_t* const coverage = covered[y >> 2];
                    const float ru = ray[u];
                    // A varying denominator is possible only on a vertical face.
                    // The horizontal ray step has no Y component.
                    const float rv = perspective ? ray.y : ray[v];
                    const float rn = axis == 0 ? ray.x : ray.z;
                    for (int x = left; x < right; ++x) {
                        float z = flat;
                        if constexpr (perspective) {
                            const float n = rn + x * dn;
                            if (n == 0) continue;
                            z = plane / n;
                            if (!(z >= near_z && z <= far_z)) continue;
                        }
                        const float old = depth[x];
                        if (!(z < old)) continue;
                        const int tx = texture_coordinate(((ru + x * du) * z - ou) * su, last);
                        float tex_v = rv;
                        if constexpr (!perspective) tex_v = rv + x * dv;
                        const int ty = texture_coordinate((tex_v * z - ov) * sv, last);
                        const unsigned texel = texture[(ty * size + tx) ^ texture_mask];
                        if (!texel) continue;
                        if (old == infinity) {
                            ++coverage[x >> 2];
                            --remaining;
                        }
                        depth[x] = z;
                        color[x] = narrow((texel & 64 ? accent : primary) * (texel & 63u));
                    }
                };
                if (constant_depth) opaque_span(std::false_type{});
                else opaque_span(std::true_type{});
                continue;
            }
            for (int x = left; x < right; ++x) {
                const int i = y * w + x;
                float z = flat;
                if (!constant_depth) {
                    const float n = ray[axis] + x * dn;
                    if (n == 0) continue;
                    z = plane / n;
                }
                if (!(z >= near_z && z <= far_z && z < zbuf[i])) continue;
                const uint32_t bit = uint32_t(1) << (i & 31);
                if (transparent && (filter_mask[i >> 5] & bit) && z >= filters[i].depth) continue;
                const int tx = texture_coordinate(((ray[u] + x * du) * z - ou) * su, size - 1);
                const int ty = texture_coordinate(((ray[v] + x * dv) * z - ov) * sv, size - 1);
                const unsigned texel = texture[(ty ^ flip) * size + (tx ^ mirror)];
                if (!texel && !liquid_art) continue;
                unsigned level = texel & 63u;
                if (ao) {
                    constexpr uint8_t falloff[] = {5,3,2,1};
                    const auto edge = [&](int t, unsigned lo, unsigned hi) -> unsigned {
                        if constexpr (Renderer::scale == 1) return t < 3 ? lo : t > 12 ? hi : 0;
                        if (t < 4 && lo) return falloff[t];
                        if (t > 11 && hi) return falloff[15-t];
                        return 0;
                    };
                    const unsigned shadow = edge(tx,shade_u0,shade_u1) + edge(ty,shade_v0,shade_v1);
                    level -= std::min(level,shadow);
                }
                uint16_t color;
                unsigned opacity=material==Material::Water ? 19 : (texel & 64 ? 17 : 6);
                if (liquid_art) {
                    const int index=((ty^flip)*16/size)*16+tx*16/size;
                    const unsigned alpha=liquid_art->alpha[index];
                    if (!alpha) continue;
                    color=narrow(expand(liquid_art->pixels[index])*shine);
                    if (transparent) opacity=std::clamp((alpha*32+127)/255,1u,20u);
                } else if (block_tile) {
                    const unsigned col = (tx * 8) / size, row = ((ty ^ flip) * 8) / size;
                    color = narrow(expand(block_tile->texels[row*8+col]) * shine);
                } else color = narrow((texel & 64 ? accent : primary) * level);
                if (fog) color = narrow(expand(color) * (32 - fog) + haze);
                if (transparent) {
                    // Panes can have several boxes in one cell. Retain the nearest
                    // translucent surface independently of their traversal order.
                    filters[i] = {z, color, uint8_t(opacity)};
                    filter_mask[i >> 5] |= bit;
                    filtered = true;
                    continue;
                }
                if (zbuf[i] == infinity) {
                    ++covered[y >> 2][x >> 2];
                    --remaining;
                }
                zbuf[i] = z;
                out[i] = color;
            }
        }
    };
    if (!transparent && !ao && !block_tile && !liquid_art && !fog) rasterize(std::true_type{});
    else rasterize(std::false_type{});
}

void Renderer::Data::box(const Voxel& b, BlockBox bounds) {
    const Vec lo = b.origin + Vec{float(bounds.x0), float(bounds.y0), float(bounds.z0)} * (1.0f / 32);
    const Vec hi = b.origin + Vec{float(bounds.x1), float(bounds.y1), float(bounds.z1)} * (1.0f / 32);
    if (lo.x > 0 || hi.x < 0)
        face(b, 0, lo.x > 0 ? lo.x : hi.x, lo.z, lo.y, hi.z, hi.y,
             lo.x > 0 ? bounds.x0 == 0 : bounds.x1 == 32);
    if (lo.y > 0 || hi.y < 0)
        face(b, 1, lo.y > 0 ? lo.y : hi.y, lo.x, lo.z, hi.x, hi.z,
             lo.y > 0 ? bounds.y0 == 0 : bounds.y1 == 32);
    if (lo.z > 0 || hi.z < 0)
        face(b, 2, lo.z > 0 ? lo.z : hi.z, lo.x, lo.y, hi.x, hi.y,
             lo.z > 0 ? bounds.z0 == 0 : bounds.z1 == 32);
}

void Renderer::Data::draw(Cell cell, uint16_t id) {
    // Copy the descriptor: looking up a neighbor can reuse the cache slot.
    const BlockVisual visual = info(id).visual;
    const auto* model=block_model(id);
    if (!model && visual.material == Material::Invisible) return;
    const Vec p = cam.local(cell);
    const Voxel b{cell, p, visual, noise(uint32_t(cell.x), uint32_t(cell.z) ^ uint32_t(cell.y))};
    if ((visual.waterlogged && visual.material != Material::Water) ||
        (model && visual.material == Material::Water)) {
        BlockVisual water = block_visual(86);
        const Voxel fluid{cell, p, water, b.hash};
        box(fluid, {0, 0, 0, 32, int8_t(fluid_height(cell, water)), 32});
    }
    if (model) {
        draw_model(b,*model,63);
        return;
    }
    const int detail = visual.detail;
    const float height = detail * (1.0f / 32);
    switch (visual.material) {
    case Material::Button: {
        Voxel button = b;
        button.visual.material = detail & 32 ? Material::Boards : Material::Rock;
        box(button,button_shape(detail));
        return;
    }
    case Material::Snow:
        box(b, {0, 0, 0, 32, int8_t(detail), 32});
        return;
    case Material::Water:
    case Material::Lava: {
        box(b, {0, 0, 0, 32, int8_t(fluid_height(cell, visual)), 32});
        return;
    }
    case Material::Torch: {
        BlockBox stick = torch_shape(detail);
        BlockBox flame = stick;
        flame.y0 = int8_t(stick.y1-5);
        stick.y1 = flame.y0;
        Voxel wood = b;
        wood.visual.material = Material::Boards;
        wood.visual.color = 0x9ac7;
        Voxel tip = b;
        tip.visual.material = Material::Glow;
        if (detail) {
            BlockBox base = stick;
            base.y1 = stick.y0 = int8_t(stick.y0+6);
            if (detail == 1) { base.z1 = 32; flame.z0 -= 3; flame.z1 -= 3; }
            if (detail == 2) { base.z0 = 0; flame.z0 += 3; flame.z1 += 3; }
            if (detail == 3) { base.x1 = 32; flame.x0 -= 3; flame.x1 -= 3; }
            if (detail == 4) { base.x0 = 0; flame.x0 += 3; flame.x1 += 3; }
            box(wood,base);
        }
        box(wood,stick);
        box(tip,flame);
        return;
    }
    case Material::Sprig:
    case Material::Flower: {
        const float top = p.y + height;
        face(b, 0, p.x+.5f, p.z, p.y, p.z+1, top, false, true);
        face(b, 2, p.z+.5f, p.x, p.y, p.x+1, top, false, true);
        return;
    }
    case Material::Vine:
        for (int i = 0; i < 6; ++i) {
            if (!(detail & (1 << i))) continue;
            const int axis = i >> 1;
            const float u = axis == 0 ? p.z : p.x, v = axis == 1 ? p.z : p.y;
            face(b, axis, p[axis] + (i & 1 ? 0.98f : 0.02f), u, v, u + 1, v + 1, false, true);
        }
        return;
    case Material::Mat:
        face(b, 1, p.y + height, p.x, p.z, p.x + 1, p.z + 1, false, true);
        return;
    case Material::Portal:
    case Material::Sign: {
        const int axis = (visual.material == Material::Portal ? detail != 0 : detail < 3) ? 2 : 0;
        const float u = axis == 2 ? p.x : p.z;
        const float y0 = visual.material == Material::Sign ? 0.3f : 0;
        face(b, axis, p[axis] + 0.5f, u, p.y + y0, u + 1, p.y + 1, false, true);
        return;
    }
    case Material::Gate:
        if (!visual.count) {
            // Open gates keep side posts, with a clear central passage.
            const int axis = detail < 3 ? 0 : 2;
            const float u = axis == 0 ? p.z : p.x;
            for (float inset : {0.1f, 0.9f})
                face(b, axis, p[axis] + inset, u, p.y + 0.3f, u + 1, p.y + 1, false);
            return;
        }
        break;
    default:
        break;
    }
    // Collision boxes are also the low-poly mesh for stairs, doors, panes,
    // slabs, chests, etc. Keep the visual hull inside its cell. For example,
    // the collision extension above a fence is intentionally not painted.
    for (int i = 0; i < visual.count; ++i) {
        BlockBox bounds = visual.boxes[i];
        bounds.x0 = std::max<int8_t>(0, bounds.x0);
        bounds.y0 = std::max<int8_t>(0, bounds.y0);
        bounds.z0 = std::max<int8_t>(0, bounds.z0);
        bounds.x1 = std::min<int8_t>(32, bounds.x1);
        bounds.y1 = std::min<int8_t>(32, bounds.y1);
        bounds.z1 = std::min<int8_t>(32, bounds.z1);
        if (bounds.x0 < bounds.x1 && bounds.y0 < bounds.y1 && bounds.z0 < bounds.z1)
            box(b, bounds);
    }
}

// Test a world-space cube against the view planes, then its screen footprint.
// The grid traversal always visits the near child first on each axis. Every
// ray hitting two different children must hit them in that order. A completely
// filled 4x4 screen tile therefore occludes all subsequent groups on that ray.
bool MC_RASTER_IRAM Renderer::Data::visible(Cell low, int size) const {
    if (!remaining) return false;
    const int half = size / 2;
    const Vec loc = cam.local({low.x + half, low.y + half, low.z + half});
    const float depth = cam.forward.dot(loc);
    const float radius = cam.extent.z * float(half);
    const float z0 = depth - radius, z1 = depth + radius;
    if (z1 < near_z || z0 > far_z) return false;
    for (int i = 0; i != 4; ++i)
        if (sides[i].dot(loc) + widths[i] * float(half) < -0.002f) return false;
    if (z0 < near_z || remaining == area) return true;
    const Vec c{cam.right.dot(loc), cam.down.dot(loc), depth};
    const Vec e = cam.extent * float(half);

    const float back = (focal / 4) / z1, front = (focal / 4) / z0;
    // Clamp before casting and expand very slightly to retain grazing rays.
    constexpr float pad = 0.001f;
    // Preserve the half-tile offset of the optical centre at 240x180.
    constexpr float centre_x = w / 8.0f, centre_y = h / 8.0f;
    const int left = texture_coordinate(centre_x + (c.x - e.x) * (c.x > e.x ? back : front) - pad, w / 4 - 1);
    const int right = texture_coordinate(centre_x + (c.x + e.x) * (c.x < -e.x ? back : front) + pad, w / 4 - 1);
    const int top = texture_coordinate(centre_y + (c.y - e.y) * (c.y > e.y ? back : front) - pad, h / 4 - 1);
    const int bottom = texture_coordinate(centre_y + (c.y + e.y) * (c.y < -e.y ? back : front) + pad, h / 4 - 1);
    for (int y = std::max(top,scan.top / 4); y <= std::min(bottom,scan.bottom / 4 - 1); ++y)
        for (int x = left; x <= right; ++x)
            if (covered[y][x] != 16) return true;
    return false;
}

uint8_t Renderer::Data::classify(uint16_t id) {
    if (id >= sizeof(surfaces.shape)) return 1;
    uint8_t& shape = surfaces.shape[id];
    if (!shape) {
        if (const auto* model=block_model(id)) {
            shape=model->opaque() ? 3 : model->hidden() && !waterlogged(id) ? 1 : 2;
            return shape;
        }
        const Cached& item = info(id);
        shape = item.opaque ? 3 : item.visual.material == Material::Invisible ? 1 : 2;
    }
    return shape;
}

SurfacePage& Renderer::Data::page(Cell low, World::SectionView section) {
    constexpr auto side = SurfaceCache::side;
    const auto index = [](int n) { return ((n >> 4) % side + side) % side; };
    const int coord = index(low.x) + (index(low.z) + index(low.y)*side)*side;
    auto& slot = surfaces.directory[coord];
    const bool replace = surfaces.pages[slot].source != section.generation;
    if (replace) {
        slot = uint8_t(surfaces.cursor);
        surfaces.cursor = (surfaces.cursor + 1) % SurfaceCache::capacity;
    }
    auto& m = surfaces.pages[slot];
    if (replace) {
        m.source = section.generation;
        std::memset(m.valid, 0, sizeof(m.valid));
        std::memset(m.present, 0, sizeof(m.present));
    }
    // A neighboring section can appear, disappear, or change at any time.
    // Invalidate only groups sharing that face. Directional AO remains live.
    for (int d = 0; d < 6; ++d) {
        const int axis = d >> 1;
        const Cell at = low.step(axis, d & 1 ? 16 : -16);
        const auto gen = world->view(at.x, at.y, at.z).generation;
        if (!replace && m.adjacent[d] == gen) continue;
        m.adjacent[d] = gen;
        if (!replace) {
            static constexpr uint8_t edge[6] = {0x55,0xaa,0x33,0xcc,0x0f,0xf0};
            for (int o = 0; o < 8; ++o)
                if ((edge[d] >> o) & 1) m.valid[o] &= uint8_t(~edge[d]);
        }
    }
    return m;
}

void Renderer::Data::build_group(SurfaceGroup& g, Cell low, World::SectionView section) {
    // Slots form a 4x4x4 bit grid, in X, Z, Y order. Classify each cube
    // once, then compare shifted masks for neighbors inside the group.
    constexpr uint64_t rim[6] = {0x1111111111111111ull, 0x8888888888888888ull,
                                0x000000000000ffffull, 0xffff000000000000ull,
                                0x000f000f000f000full, 0xf000f000f000f000ull};
    constexpr int step[3] = {1, 256, 16};
    const unsigned base = (low.x & 12) + ((low.z & 12) << 4) + ((low.y & 12) << 8);
    const auto offset = [base](unsigned i) {
        return base + (i & 3) + ((i & 12) << 2) + ((i & 48) << 4);
    };
    uint32_t solid[2] = {}, complex[2] = {};
    if (!section.states) {
        const unsigned shape = classify(section.uniform);
        if (shape == 3) solid[0] = solid[1] = UINT32_MAX;
        if (shape == 2) complex[0] = complex[1] = UINT32_MAX;
    } else {
        for (unsigned word = 0; word < 2; ++word) {
            for (unsigned bit = 0; bit < 32; ++bit) {
                const unsigned i = 32 * word + bit;
                const uint16_t id = section.block(offset(i));
                const unsigned shape = classify(id);
                if (shape == 3) solid[word] |= 1u << bit;
                if (shape == 2) complex[word] |= 1u << bit;
            }
        }
    }

    // Only plain source water. Stay within this section so the page's
    // own generation covers every dependency, including diagonal cells.
    // Above fills this cell, this cell fills the one below, and each
    // horizontal neighbor needs its own water above to hide the full side.
    constexpr uint16_t source = 86;
    if (!preview_blocks && !preview_motion && (complex[0] | complex[1])) {
        for (unsigned word = 0; word < 2; ++word) {
            for (uint32_t bits = complex[word]; bits; bits &= bits - 1) {
                const unsigned bit = __builtin_ctz(bits);
                const unsigned i = offset(32 * word + bit);
                const unsigned x = i & 15, z = (i >> 4) & 15, y = i >> 8;
                if (!x || x == 15 || !y || y == 15 || !z || z == 15) continue;
                const auto full_source = [&](unsigned cell) {
                    return section.block(cell) == source && section.block(cell + 256) == source;
                };
                if (full_source(i) && section.block(i - 256) == source &&
                    full_source(i - 1) && full_source(i + 1) &&
                    full_source(i - 16) && full_source(i + 16))
                    complex[word] &= ~(1u << bit);
            }
        }
    }

    uint32_t faces[6][2] = {};
    const uint64_t cells = solid[0] | (uint64_t(solid[1]) << 32);
    if (cells) {
        const uint64_t adjacent[6] = {cells << 1, cells >> 1, cells << 16,
                                      cells >> 16, cells << 4, cells >> 4};
        for (int d = 0; d < 6; ++d) {
            const uint64_t open = cells & ~(rim[d] | adjacent[d]);
            faces[d][0] = uint32_t(open);
            faces[d][1] = uint32_t(open >> 32);
            const uint64_t border = cells & rim[d];
            if (!border) continue;

            // Only rim cells need a lookup. If they cross the section
            // boundary, resolve the neighboring section once for this side.
            const int axis = d >> 1;
            const int direction = d & 1 ? 1 : -1;
            const int coord = axis == 0 ? low.x : axis == 1 ? low.y : low.z;
            const bool crosses = (coord & 12) == (direction > 0 ? 12 : 0);
            World::SectionView neighbor = section;
            if (crosses) {
                const Cell at = low.step(axis, 4 * direction);
                neighbor = world->view(at.x, at.y, at.z);
            }
            if (!neighbor.states) {
                // A missing section has the same open-face classification
                // as air, including outside the world's vertical range.
                if (classify(neighbor.uniform) != 3) {
                    faces[d][0] |= uint32_t(border);
                    faces[d][1] |= uint32_t(border >> 32);
                }
                continue;
            }
            const int delta = step[axis] * (crosses ? -15 * direction : direction);
            uint32_t edge[2] = {uint32_t(border), uint32_t(border >> 32)};
            for (unsigned word = 0; word < 2; ++word) {
                for (uint32_t bits = edge[word]; bits; bits &= bits - 1) {
                    const unsigned bit = __builtin_ctz(bits);
                    const uint16_t id = neighbor.block(offset(32 * word + bit) + delta);
                    if (classify(id) != 3) faces[d][word] |= 1u << bit;
                }
            }
        }
    }

    uint8_t any = 0;
    for (unsigned word = 0; word < 2; ++word) {
        const uint32_t a = faces[0][word], b = faces[1][word], c = faces[2][word];
        const uint32_t d = faces[3][word], e = faces[4][word], f = faces[5][word];
        g.slots[word] = a | b | c | d | e | f | complex[word];
        for (uint32_t bits = g.slots[word]; bits; bits &= bits - 1) {
            const unsigned bit = __builtin_ctz(bits);
            const uint8_t flags = ((a >> bit) & 1u) | (((b >> bit) & 1u) << 1) |
                (((c >> bit) & 1u) << 2) | (((d >> bit) & 1u) << 3) |
                (((e >> bit) & 1u) << 4) | (((f >> bit) & 1u) << 5) |
                (((complex[word] >> bit) & 1u) << 6);
            const unsigned i = 32 * word + bit;
            const uint16_t id = section.block(offset(i));
            if (!any) g.primary = id;
            any |= flags;
            g.faces[i] = flags | (id == g.primary ? primary_state : 0);
        }
    }
    g.directions = any;
}

void Renderer::Data::group(const SurfaceGroup& g, Cell low, World::SectionView section) {
    const unsigned base = (low.x & 12) + ((low.z & 12) << 4) + ((low.y & 12) << 8);
    const Vec origin = cam.local(low);
    const unsigned wanted = complex_shape | (origin.x > -3 ? 1 : 0) | (origin.x < -1 ? 2 : 0) |
        (origin.y > -3 ? 4 : 0) | (origin.y < -1 ? 8 : 0) |
        (origin.z > -3 ? 16 : 0) | (origin.z < -1 ? 32 : 0);
    if (!(g.directions & wanted)) return;
    const bool straddles_eye = unsigned(cam.base.x - low.x) < 4 ||
                               unsigned(cam.base.y - low.y) < 4 ||
                               unsigned(cam.base.z - low.z) < 4;
    // Test occupied 2x2x2 subgroups against the tiles filled by earlier
    // groups. Compute both masks before drawing either half. Linear slot
    // order inside one group does not guarantee near-to-far traversal.
    uint32_t active[2] = {g.slots[0], g.slots[1]};
    for (unsigned word = 0; word != 2; ++word) {
        uint32_t& slots = active[word];
        if (slots) {
            for (int n = 0; n < 4; ++n) {
                const int dx = 2 * (n & 1), dz = n & 2;
                const uint32_t mask = 0x00330033u << (dx + dz * 4);
                if ((slots & mask) && !visible({low.x + dx, low.y + 2 * int(word), low.z + dz}, 2))
                    slots &= ~mask;
            }
        }
    }
    for (unsigned word = 0; word != 2; ++word) {
        for (uint32_t bits = active[word]; bits; bits &= bits - 1) {
            const unsigned i = (word << 5) + __builtin_ctz(bits);
            const unsigned record = g.faces[i];
            unsigned flags = record & wanted;
            if (!flags) continue;
            const unsigned offset = base + (i & 3) + ((i & 12) << 2) + ((i & 48) << 4);
            const uint16_t id = record & primary_state ? g.primary : section.block(offset);
            const Cell at{low.x + int(i & 3), low.y + int(i >> 4), low.z + int((i >> 2) & 3)};
            if (flags & complex_shape) {
                draw(at,id);
                continue;
            }
            const Vec p = cam.local(at);
            const Vec hi = p + Vec{1,1,1};
            // For a group entirely on one side of every eye plane,
            // wanted already removed every possible back face.
            if (straddles_eye) {
                flags &= (p.x > 0 ? 1 : hi.x < 0 ? 2 : 0) | (p.y > 0 ? 4 : hi.y < 0 ? 8 : 0) |
                         (p.z > 0 ? 16 : hi.z < 0 ? 32 : 0);
                if (!flags) continue;
            }
            Voxel b{at, p, info(id).visual, noise(uint32_t(at.x), uint32_t(at.z) ^ uint32_t(at.y))};
            if (const auto* model=block_model(id)) {
                draw_model(b,*model,flags);
                continue;
            }
            if (flags & 3)
                face(b, 0, flags & 1 ? p.x : hi.x, p.z,p.y,hi.z,hi.y,true,false,true);
            if (flags & 12)
                face(b, 1, flags & 4 ? p.y : hi.y, p.x,p.z,hi.x,hi.z,true,false,true);
            if (flags & 48)
                face(b, 2, flags & 16 ? p.z : hi.z, p.x,p.y,hi.x,hi.y,true,false,true);
        }
    }
}

void Renderer::Data::geometry() {
    // Bound the section walk by the world-axis extents of the view frustum.
    // Retain section order and pad the bounds for grazing raster hits.
    int origins[3][SurfaceCache::side], count[3];
    const int base[] = {cam.base.x, cam.base.y, cam.base.z};
    for (int axis = 0; axis < 3; ++axis) {
        const float spread = std::abs(cam.right[axis]) * (w / 2 / focal) +
                             std::abs(cam.down[axis]) * (h / 2 / focal);
        const float low = std::min(0.f, (cam.forward[axis] - spread) * far_z) - 0.01f;
        const float high = std::max(0.f, (cam.forward[axis] + spread) * far_z) + 0.01f;
        count[axis] = 0;
        for (int i = 0; i < SurfaceCache::side; ++i) {
            const int origin = (base[axis] & ~15) + (i & 1 ? -((i + 1) / 2) : i / 2) * 16;
            const float offset = float(origin - base[axis]) - cam.fraction[axis];
            if (offset <= high && offset + 16 >= low)
                origins[axis][count[axis]++] = origin;
        }
    }
    const auto nearest = [this](Cell low, int half) {
        return int(cam.base.x >= low.x + half) | (cam.base.y >= low.y + half ? 2 : 0) |
            (cam.base.z >= low.z + half ? 4 : 0);
    };
    const auto child = [](Cell low, int half, int i) {
        return Cell{low.x + ((i & 1) ? half : 0), low.y + ((i & 2) ? half : 0),
                    low.z + ((i & 4) ? half : 0)};
    };
    for (int j = 0; j < count[1]; ++j) {
        for (int k = 0; k < count[2]; ++k) {
            for (int i = 0; i < count[0]; ++i) {
                const Cell s{origins[0][i], origins[1][j], origins[2][k]};
                const auto section = world->view(s.x,s.y,s.z);
                if (section.empty() || !visible(s,16)) continue;
                if (!section.states && classify(section.uniform)==1) continue;
                SurfacePage& m = page(s,section);
                const int first = nearest(s,8);
                for (int oct = 0; oct < 8; ++oct) {
                    const int o = oct ^ first;
                    if (m.valid[o] == 255 && !m.present[o]) continue;
                    const Cell a = child(s,8,o);
                    if (!visible(a, 8)) continue;
                    const int inner = nearest(a,4);
                    for (int sub = 0; sub < 8; ++sub) {
                        const int u = sub ^ inner;
                        const uint8_t bit = uint8_t(1u << u);
                        if ((m.valid[o] & bit) && !(m.present[o] & bit)) continue;
                        const Cell b = child(a,4,u);
                        if (!visible(b,4)) continue;
                        auto& g = m.groups[o*8+u];
                        if (!(m.valid[o] & bit)) {
                            build_group(g,b,section);
                            m.valid[o] |= bit;
                            if (g.directions) m.present[o] |= bit;
                            else m.present[o] &= uint8_t(~bit);
                        }
                        if (g.directions) group(g,b,section);
                        if (!remaining) return;
                    }
                }
            }
        }
    }
}

void Renderer::Data::sky() {
    // Sky and the cloud deck have no depth. Fill just the pixels the terrain
    // left uncovered. Ray height is constant across each scanline.
    constexpr uint16_t zenith = 0x3cbd, low_sky = 0xa659;
    constexpr uint16_t cloud_light = 0xef9e, sunlight = 0xffdb;
    constexpr Vec sun{-0.28f, 0.48f, 0.83138f};
    const Vec sun_cam = cam.turn(sun);
    const bool lit = !submerged && sun_cam.z > 0.5f;
    const float sun_scale = lit ? focal / sun_cam.z : 0.0f;
    const float sun_x = w / 2 - 0.5f + sun_cam.x * sun_scale;
    const float sun_y = h / 2 - 0.5f + sun_cam.y * sun_scale;
    const float halo = 0.105f * sun_scale;
    const float halo_sq = halo * halo;

    // Each texel covers eight world blocks. Keep cloud UVs bounded and retain
    // sub-block motion even at large world coordinates.
    const float cloud_x = float(unsigned(cam.base.x) & 511u) + cam.fraction.x;
    const float cloud_z = float(unsigned(cam.base.z) & 511u) + cam.fraction.z;
    const double deck = 128.0 - cam.y;
    for (int y = scan.top; y < scan.bottom; ++y) {
        const Vec ray = cam.row[y];
        const SkyRow background(y, submerged ? deep : mist,
            submerged ? 0x2c77 : ray.y > 0 ? zenith : low_sky,
            submerged ? std::clamp(12.f + ray.y*12.f,0.f,26.f)/32.f : std::abs(ray.y)*45.f/32.f);
        const float dy = y - sun_y;
        const bool sun_row = lit && std::abs(dy) < halo;
        float distance = 0.0f;
        if (!submerged && std::abs(deck) < 600.0 && std::abs(ray.y) > 0.01f &&
            (deck > 0) == (ray.y > 0)) {
            distance = float(deck) / ray.y;
        }
        const bool clouds = distance > 0.0f && distance < 480.0f;
        const float cloud_scale = distance * (1.0f / 8);
        // Bias by a whole period so all coordinates are positive before truncation.
        const float u = 128.0f + cloud_x * (1.0f / 8) + ray.x * cloud_scale;
        const float v = 128.0f + cloud_z * (1.0f / 8) + ray.z * cloud_scale;
        const float du = cam.dx.x * cloud_scale, dv = cam.dx.z * cloud_scale;
        const unsigned opacity = clouds ? unsigned(std::min(24.0f, (480.0f - distance) * 0.1f)) : 0;

        if (!opacity && !sun_row && remaining == area) {
            for (int x=0; x<w; x+=4) background.tile(out + y*w + x);
            continue;
        }

        for (int tile = 0; tile < w / 4; ++tile) {
            const unsigned used = covered[y >> 2][tile];
            if (used == 16) continue;
            if (!used && !opacity && !sun_row) {
                background.tile(out + y*w + 4*tile);
                continue;
            }
            for (int x = 4 * tile; x < 4 * tile + 4; ++x) {
                const int i = y * w + x;
                if (zbuf[i] != infinity) continue;
                uint16_t color = background.colors[x & 3];
                if (sun_row) {
                    const float dx = x - sun_x;
                    const float radius_sq = dx * dx + dy * dy;
                    if (radius_sq < halo_sq) {
                        const float t = radius_sq / halo_sq;
                        const unsigned glow = t < 0.11f ? 32u : unsigned((1.0f - t) * 16.0f);
                        color = blend(color, sunlight, glow);
                    }
                }
                if (opacity) {
                    const int cover = atlas->cloud[unsigned(v + x * dv) & 63u]
                                                 [unsigned(u + x * du) & 63u];
                    if (cover > 139) {
                        const unsigned alpha = std::min(32u, unsigned(cover - 139)) * opacity / 32;
                        color = blend(color, cloud_light, alpha);
                    }
                }
                out[i] = color;
            }
        }
    }
}

void Renderer::Data::composite() {
    // Sparse mask avoids scanning full filter records even when only a few
    // pixels of water or glass were visible.
    for (int i = scan.top*w/32; i < scan.bottom*w/32; ++i) {
        for (uint32_t mask = filter_mask[i]; mask; mask &= mask - 1) {
            const int pixel = i * 32 + __builtin_ctz(mask);
            const Filter& filter = filters[pixel];
            if (filter.depth < zbuf[pixel])
                out[pixel] = blend(out[pixel], filter.color, filter.alpha);
        }
    }
}

static void* hot_memory(size_t n) {
#ifdef ESP_PLATFORM
    // Leave internal memory for Wi-Fi bursts, the TCP window and task stacks.
    const unsigned caps = MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL;
    if (heap_caps_get_free_size(caps) >= n + 102400) {
        if (void* p = heap_caps_malloc(n, caps)) return p;
    }
#endif
    return external_alloc(n);
}

Renderer::Data* Renderer::create(Data* other, DepthBuffer* reserved) {
    void* cold = preview_alloc(sizeof(SurfaceCache));
    if (!cold) return nullptr;
    auto* storage = hot_memory(sizeof(Data));
    if (!storage) { preview_free(cold,sizeof(SurfaceCache)); return nullptr; }
    auto* cache = new (cold) SurfaceCache;
    auto* d = new (storage) Data(*cache);
    // Mask words, depth and filters are partitioned along whole scan lines.
    d->owns_depth = !other && !reserved;
    d->zbuf = other ? other->zbuf : reserved ? reserved->z :
        static_cast<float*>(preview_alloc(sizeof(float)*pixels));
    d->atlas = other ? other->atlas : static_cast<Atlas*>(hot_memory(sizeof(Atlas)));
    if (other) d->local_light = other->local_light;
    else if (void* light = external_alloc(sizeof(LocalLight))) d->local_light = new (light) LocalLight;
    d->filter_mask = other ? other->filter_mask :
        static_cast<uint32_t*>(hot_memory(sizeof(uint32_t)*(pixels/32)));
    d->filters = other ? other->filters : static_cast<Filter*>(preview_alloc(sizeof(Filter)*pixels));
    if (!d->zbuf || !d->atlas || !d->filter_mask || !d->filters) {
        dispose(d, !other);
        return nullptr;
    }
    for (auto& entry : d->cache) entry.id = UINT16_MAX;
    if (!other) {
        new (d->atlas) Atlas;
        d->atlas->init();
    }
    return d;
}

void Renderer::dispose(Data* d, bool owner) {
    if (!d) return;
    if (owner) {
        if (d->owns_depth) preview_free(d->zbuf,sizeof(float)*pixels);
        external_free(d->atlas);
        external_free(d->local_light);
        external_free(d->filter_mask);
        preview_free(d->filters,sizeof(Filter)*pixels);
    }
    auto* storage = &d->surfaces;
    d->~Data();
    storage->~SurfaceCache();
    preview_free(storage,sizeof(SurfaceCache));
    external_free(d);
}

Renderer::~Renderer() {
    release();
}

void Renderer::release() {
    dispose(helper_,false);
    dispose(data_,true);
    helper_ = data_ = nullptr;
    dispatch_ = nullptr;
}

bool Renderer::init(const Dispatcher* dispatch) {
    if (!data_) data_ = create(nullptr, dispatch ? dispatch->depth : nullptr);
    if (!data_) return false;
    if (dispatch && dispatch->start && dispatch->join && dispatch->micros && !helper_) {
        helper_ = create(data_);
        if (helper_) dispatch_ = dispatch;
    }
    return true;
}

void Renderer::Data::part() {
    const uint32_t start = timer ? timer->micros() : 0;
    const int first = scan.top * w;
    remaining = area = (scan.bottom - scan.top) * w;
    const float clip_top = float(scan.top - h/2) / focal;
    const float clip_bottom = float(scan.bottom - h/2) / focal;
    // World-space planes include the actual rows assigned to this worker.
    // Their L1 norms turn the cube half width into a projected radius.
    sides[0] = cam.down - cam.forward * clip_top;
    sides[1] = cam.forward * clip_bottom - cam.down;
    sides[2] = cam.forward * (w / 2 / focal) + cam.right;
    sides[3] = cam.forward * (w / 2 / focal) - cam.right;
    for (int k = 0; k != 4; ++k) widths[k] = sides[k].extent();
    filtered = false;
    std::memset(covered + scan.top/4, 0, size_t(area / 16));
    std::memset(filter_mask + first/32, 0, sizeof(uint32_t)*size_t(area/32));
    std::fill_n(zbuf + first, area, infinity);
    if (world->columns()) geometry();
    if (remaining) sky();
    if (filtered) composite();
    elapsed = timer ? uint32_t(timer->micros() - start) : 0;
    world = nullptr;
    out = nullptr;
}

void Renderer::render(const World& world, double eye_x, double eye_y, double eye_z,
                      float yaw, float pitch, uint16_t* out, int rows) {
    if (!data_) return;
    Data& d = *data_;
    d.cam.ready = false;
    const auto coordinate_ok = [](double value) {
        // The aligned section walker and neighbor light/AO accesses need
        // headroom on either side of the floored eye coordinate.
        return value >= double(std::numeric_limits<int>::min()) + 128 &&
               value <= double(std::numeric_limits<int>::max()) - 128;
    };
    if (!out || !coordinate_ok(eye_x) || !coordinate_ok(eye_y) || !coordinate_ok(eye_z) ||
        !std::isfinite(yaw) || !std::isfinite(pitch)) return;

    if (rows < 32 || rows > h || rows % 4) return;
    if (rows != rows_) {
        if (rows < rows_) std::fill(d.zbuf + rows * w, d.zbuf + rows_ * w, infinity);
        rows_ = rows;
        boundary_ = std::min(boundary_, rows_ - 16);
        balance_ = 0;
    }
    const Cell previous_cell = d.cam.base;
    const bool was_submerged = d.submerged;
    d.cam.set(eye_x, eye_y, eye_z, yaw, pitch);
    if (d.local_light) d.local_light->refresh(world,d.cam.base);
    d.world = &world;
    d.out = out;
    d.submerged = false;
    const uint16_t eye = d.state(d.cam.base);
    if (eye && eye != UINT16_MAX) {
        const BlockVisual visual = d.info(eye).visual;
        if (visual.material == Material::Water || visual.waterlogged) {
            BlockVisual water = visual;
            water.material = Material::Water;
            const Cell at = d.cam.base;
            const bool same_cell = previous_cell.x == at.x && previous_cell.y == at.y &&
                                   previous_cell.z == at.z;
            const double height = d.fluid_height(at, water) * (1.0/32);
            const double hysteresis = was_submerged && same_cell ? .025 : 0;
            d.submerged = eye_y-at.y < height+hysteresis;
            if (d.submerged && visual.waterlogged) {
                const Vec f = d.cam.fraction * 32.f;
                for (unsigned i = 0; i < visual.count; ++i) {
                    const BlockBox& b = visual.boxes[i];
                    if (f.x >= b.x0 && f.x < b.x1 && f.y >= b.y0 && f.y < b.y1 &&
                        f.z >= b.z0 && f.z < b.z1) d.submerged = false;
                }
            }
        }
    }
    // Snapshot the owner's setting for both halves before starting the worker.
    d.static_water = preview_water_static;
    d.timer = dispatch_;
    bool working = false;
    if (helper_) {
        Data& t = *helper_;
        t.cam = d.cam;
        t.world = &world;
        t.out = out;
        t.submerged = d.submerged;
        t.static_water = d.static_water;
        t.timer = dispatch_;
        t.scan.top = 0;
        t.scan.bottom = boundary_;
        working = dispatch_->start(&Data::run,helper_);
        if (!working) {
            t.out = nullptr;
            t.world = nullptr;
        }
    }
    d.scan.top = working ? boundary_ : 0;
    d.scan.bottom = rows_;
    d.part();
    lower_ = d.elapsed;
    upper_ = 0;
    if (working) {
        dispatch_->join();
        upper_ = helper_->elapsed;
        // Transfer rows only after two consistent samples. A single USB
        // interrupt or Wi-Fi burst must not change the partition. A large
        // imbalance can move two complete tiles after a camera turn.
        const uint32_t shorter = std::min(upper_, lower_);
        const uint32_t excess = std::max(upper_, lower_) - shorter;
        const int direction = upper_ > lower_ ? -1 : 1;
        if (excess <= std::max<uint32_t>(200, shorter / 14)) {
            balance_ = 0;
        } else if (balance_ != direction) {
            balance_ = direction;
        } else {
            const int step = excess > shorter / 4 ? 8 : 4;
            boundary_ = std::clamp(boundary_ + direction * step, 16, rows_ - 16);
            balance_ = 0;
        }
    }
    d.cam.ready = true;
}

bool Renderer::frame_ready() const {
    return data_ && data_->cam.ready;
}

const float* Renderer::depth_image() const {
    return frame_ready() ? data_->zbuf : nullptr;
}

float Renderer::depth(int x, int y) const {
    if (!frame_ready() || unsigned(x) >= unsigned(w) || unsigned(y) >= unsigned(h))
        return infinity;
    return data_->zbuf[y * w + x];
}

bool Renderer::project(double x, double y, double z, float& sx, float& sy, float& z_cam) const {
    if (!frame_ready()) return false;
    const Camera& cam = data_->cam;
    const double dx = x - cam.x, dy = y - cam.y, dz = z - cam.z;
    const auto dot = [dx, dy, dz](Vec v) { return dx * v.x + dy * v.y + dz * v.z; };
    const double depth = dot(cam.forward);
    constexpr double max_float = std::numeric_limits<float>::max();
    if (!(depth >= near_z && depth <= max_float)) return false;
    const double factor = focal / depth;
    const double px = w * 0.5 + dot(cam.right) * factor;
    const double py = h * 0.5 + dot(cam.down) * factor;
    if (!(std::abs(px) <= max_float && std::abs(py) <= max_float)) return false;
    sx = float(px);
    sy = float(py);
    z_cam = float(depth);
    return true;
}

}  // namespace mc
