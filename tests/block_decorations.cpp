// Synthetic 774 updates -> World + BlockActors -> collect -> native RGB565 frame.
// No preview files or network. Link against astra_protocol at the same render scale.
#include "block_atlas.hpp"
#include "block_decorations.hpp"
#include "blocks.hpp"
#include "entities.hpp"
#include "entity_layer.hpp"
#include "player.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace {
using namespace mc;
using Kind = BlockDecorations::Kind;
using live::block_actor_hash;
constexpr int spawner = 3687, trial = 29463, moving_east = 2111, beacon = 9779;
struct Pos { int x, y, z; };
constexpr Pos cell{8, 8, 8};

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "block_decorations:%d: %s\n", __LINE__, #expr); std::abort(); \
} } while (false)

struct Packet : std::vector<uint8_t> {
    Packet() = default;
    explicit Packet(uint8_t id) { push_back(id); }
    void big(uint64_t value, int bytes) {
        while (bytes) push_back(uint8_t(value >> (8 * --bytes)));
    }
    void var(int value) {
        uint8_t b[5];
        const auto n = encode(value, b);
        insert(end(), b, b + n);
    }
    void position(Pos p) {
        big(((uint64_t(p.x) & 0x3ffffff) << 38) | ((uint64_t(p.z) & 0x3ffffff) << 12)
            | (uint64_t(p.y) & 4095), 8);
    }
    void string16(std::string_view s) {
        big(s.size(), 2);
        insert(end(), s.begin(), s.end());
    }
    void tag(uint8_t type, std::string_view key) {
        push_back(type);
        string16(key);
    }
    Packet(Pos p, Kind kind) : Packet(0x06) {
        position(p);
        var(int(kind));
        push_back(10); // anonymous compound
    }
};

struct Fixture {
    World world;
    live::BlockActors actors;
    BlockDecorations extras;
    int zombie = 150, stone = 1;

    static int lookup(const void* context, uint64_t key, bool state) {
        const auto& f = *static_cast<const Fixture*>(context);
        if (state) return key == block_actor_hash("minecraft:stone") ? f.stone : -1;
        if (key == block_actor_hash("minecraft:zombie")) return f.zombie;
        if (key == block_actor_hash("minecraft:cow")) return 30;
        return -1;
    }
    Fixture() {
        CHECK(world.init(0, 16, 1));
        Packet air(0x2c);
        air.resize(24);
        air[10] = 6; // one air section, no block entities or lighting
        ingest(air);
        preview_actor_index = {this, lookup};
    }
    ~Fixture() { preview_actor_index = {}; }

    void ingest(const Packet& p) {
        CHECK(world.ingest(p.data(), p.size()));
        CHECK(actors.observe(p.data(), p.size()));
    }

    // Deliberately allow the state to change independently of cached metadata.
    void put(int state, Pos pos = cell) {
        Packet p(0x08);
        p.position(pos);
        p.var(state);
        CHECK(world.ingest(p.data(), p.size()));
        CHECK(world.block(pos.x, pos.y, pos.z) == state);
    }
    void observe(Packet& p) {
        p.push_back(0);
        CHECK(actors.observe(p.data(), p.size()));
    }
    static void spawn_data(Packet& p, Kind kind, std::string_view id) {
        p.tag(10, kind == Kind::spawner ? "SpawnData" : "spawn_data");
        p.tag(10, "entity");
        if (!id.empty()) {
            p.tag(8, "id");
            p.string16(id);
        }
        p.big(0, 2);
    }
    void spawn(Kind kind, std::string_view id, Pos pos = cell) {
        Packet p(pos, kind);
        spawn_data(p, kind, id);
        observe(p);
    }
    void piston(float progress, int facing = 5, int extending = 1) {
        Packet p(cell, Kind::piston);
        p.tag(10, "blockState");
        p.tag(8, "Name");
        p.string16("minecraft:stone");
        p.push_back(0);
        if (facing >= 0) { p.tag(3, "facing"); p.big(unsigned(facing), 4); }
        if (progress >= 0) { p.tag(5, "progress"); p.big(std::bit_cast<uint32_t>(progress), 4); }
        if (extending >= 0) { p.tag(1, "extending"); p.push_back(uint8_t(extending)); }
        observe(p);
    }
    void levels(int n) {
        Packet p(cell, Kind::beacon);
        if (n >= 0) { p.tag(3, "Levels"); p.big(unsigned(n), 4); }
        observe(p);
    }
    unsigned collect(double x = 8.5, double y = 8.5, double z = 5.5) {
        const auto generation = world.revision(), version = actors.revision();
        extras.collect(actors, world, x, y, z);
        CHECK(world.revision() == generation && actors.revision() == version);
        return extras.count;
    }
    const BlockDecorations::Instance& only(Kind kind, int id) {
        CHECK(collect() == 1);
        const auto& item = extras.items[0];
        CHECK(item.kind == kind && item.id == id);
        return item;
    }
};

void selection() {
    Fixture f;
    f.spawn(Kind::spawner, "zombie");
    for (int state : {0, 1, spawner + 1, trial, moving_east, beacon}) {
        f.put(state);
        CHECK(!f.collect());
    }
    f.put(spawner);
    const auto a = f.only(Kind::spawner, 150);
    CHECK(a.x == 0 && a.y == 0 && a.z == 3 && a.distance == 9);
    CHECK(f.collect(40.5, 8.5, 8.5) == 1 && f.extras.items[0].distance == 1024);
    CHECK(!f.collect(40.5, 8.5, 8.75)); // just outside the sphere
    CHECK(!f.collect(8.5, -24, 8.5));
    CHECK(f.collect() == 1);
    f.extras.collect(f.actors, f.world, 8.5, 8.5, 5.5, {});
    CHECK(!f.extras.count);
    for (int id : {-1, 157, 65536}) {
        f.zombie = id;
        CHECK(!f.collect());
    }
    f.spawn(Kind::spawner, "unknown");
    CHECK(!f.collect());
    f.spawn(Kind::trial_spawner, "minecraft:cow");
    CHECK(!f.collect());
    for (int state = 29454; state <= 29467; ++state) {
        f.put(state);
        if (state == 29454 || state == 29467) CHECK(!f.collect());
        else f.only(Kind::trial_spawner, 30);
    }
    f.put(trial);
    f.spawn(Kind::trial_spawner, "");
    CHECK(!f.collect());
    f.levels(4);
    CHECK(!f.collect());
    f.put(beacon);
    for (int n : {1, 2, 3, 4, 0, -1}) {
        f.levels(n);
        if (n > 0) f.only(Kind::beacon, n);
        else CHECK(!f.collect());
        f.extras.collect(f.actors, f.world, 8.5, 8.5, 5.5, {});
        CHECK(f.extras.count==unsigned(n>0));
    }
    f.spawn(Kind::spawner, "cow", {16, 8, 8}); // absent column
    CHECK(!f.collect());
}

void nearest() {
    static_assert(BlockDecorations::limit == 32);
    Fixture f;
    struct Expected { float x, z, d2; };
    std::vector<Expected> all;
    // Far entries arrive first. Fractional eye coordinates also exercise tied distances.
    for (int x = 0; x < 8; ++x) for (int z = 0; z < 8; ++z) {
        const Pos pos{x, 8, z};
        f.put(spawner, pos);
        f.spawn(Kind::spawner, "cow", pos);
        const float dx = float(x) - 7.625f, dz = float(z) - 7.8125f;
        all.push_back({dx, dz, dx * dx + dz * dz});
    }
    f.spawn(Kind::spawner, "cow"); // nearer than all valid entries, but the cell is air
    std::stable_sort(all.begin(), all.end(), [](auto a, auto b) { return a.d2 < b.d2; });
    CHECK(f.collect(8.125, 8.5, 8.3125) == 32);
    for (unsigned i = 0; i < f.extras.count; ++i) {
        const auto& item = f.extras.items[i];
        CHECK(item.distance == all[i].d2 && item.x == all[i].x && item.z == all[i].z);
        CHECK(item.y == 0 && item.kind == Kind::spawner && item.id == 30);
    }
    f.actors.clear();
    CHECK(!f.collect());
}

void motion() {
    Fixture f;
    f.piston(.5f);
    for (int state : {1, 2108, 2121, spawner}) {
        f.put(state);
        CHECK(!f.collect());
    }
    f.put(moving_east);
    for (int id : {-1, 0, 2109, 2120, 29671}) {
        f.stone = id;
        CHECK(!f.collect());
    }
    f.stone = 1;
    f.piston(-1);
    CHECK(!f.collect());
    f.piston(.5f, -1);
    CHECK(!f.collect());
    f.piston(.5f, 5, -1);
    CHECK(!f.collect());
    // State IDs alternate normal/sticky, ordered north, east, south, west, up, down.
    constexpr int directions[] = {2, 5, 3, 4, 1, 0};
    for (int state = 2109; state <= 2120; ++state) {
        f.put(state);
        const int face = directions[(state - 2109) / 2];
        for (int extend : {0, 1}) for (float progress : {0.f, .25f, 1.f}) {
            f.piston(progress, face, extend);
            const auto& item = f.only(Kind::piston, 1);
            const float d = extend ? progress - 1 : 1 - progress;
            CHECK(item.x == (face == 5 ? d : face == 4 ? -d : 0));
            CHECK(item.y == (face == 1 ? d : face == 0 ? -d : 0));
            CHECK(item.z == 3 + (face == 3 ? d : face == 2 ? -d : 0));
        }
    }
}

constexpr int w = Renderer::width, h = Renderer::height, middle = h / 2 * w + w / 2;
constexpr uint16_t red = 0xf800, green = 0x07e0, blue = 0x001f;

// A solid north face for stone, a cutout cage with a horizontal bar crossing
// the miniature, and two asymmetrical, differently colored model layers.
struct Artwork {
    using A = BlockAtlas;
    std::vector<A::State> states = std::vector<A::State>(29467);
    uint16_t refs[2]{0, 1};
    A::Model models[2]{{0, 0, 1, 0}, {1, 0, 1, 0}};
    A::Quad faces[2]{};
    A::Texture tiles[2]{};
    A atlas{states.data(), refs, models, faces, tiles, uint32_t(states.size())};
    LayerPart layers[2]{};

    Artwork() {
        states[1] = states[beacon] = {0, 1, 1};
        states[spawner] = states[trial] = {1, 1, 0};
        states[moving_east] = {0, 0, 2};
        for (int i = 0; i < 2; ++i) {
            faces[i] = {{{256,256,0,0,0}, {256,0,0,0,256}, {0,0,0,256,256}, {0,256,0,256,0}},
                        uint16_t(i), 5, uint8_t(i ? 2 : 1)};
            std::fill_n(tiles[i].pixels, 256, i ? 0x8410 : red);
            std::fill_n(tiles[i].alpha, 256, 255);
            auto& part = layers[i];
            part.center = {0, .5f, 0};
            part.extent = {.25f, .5f, .125f};
            part.axes[0].x = part.axes[1].y = part.axes[2].z = 1;
            std::fill_n(part.pixels, 384, i ? blue : green);
            preview_layers[i ? 30 : 150] = {&part, 1, .6f, .6f};
        }
        for (int y = 2; y < 14; ++y) for (int x = 2; x < 14; ++x)
            if (y != 6) tiles[1].alpha[16 * y + x] = 0;
        preview_blocks = &atlas;
    }
    ~Artwork() {
        preview_blocks = nullptr;
        preview_layers[30] = preview_layers[150] = {};
    }
};

struct Frame : Fixture {
    Artwork art;
    Renderer renderer;
    Entities entities;
    Player player;
    std::vector<uint16_t> base, pixels;
    static constexpr double x = 8.5, y = 8.5, z = 5.5;

    Frame() : base(w * h) {
        CHECK(renderer.init());
        entities.reset(-1);
        player.reset(0, -1);
        player.x = x;
        player.y = y - 1.62;
        player.z = z;
        player.set_entity_picker(&entities, Entities::pick_ray);
    }
    int pick() const { return entities.pick(x, y, z, 0, 0, 10); }
    void rays(int expected) const {
        CHECK(Entities::pick_ray(&entities, x, y, z, 0, 0, 1, 10) == expected);
        CHECK(Entities::inspect_ray(&entities, x, y, z, 0, 0, 1, 10) == expected);
    }
    void draw(uint32_t ms = 0, bool enabled = true, int rows = h) {
        const auto revision = world.revision();
        const auto count = entities.count();
        const auto before = player.focus(world, Entities::inspect_ray);
        const auto space = Player::camera_distance(world, x, y, z, 0, 0, 1);
        collect(x, y, z);
        std::fill(base.begin(), base.end(), 0xabcd);
        renderer.render(world, x, y, z, 0, 0, base.data(), rows);
        CHECK(renderer.frame_ready());
        const auto depth = renderer.depth(w/2, h/2);
        pixels = base;
        entities.draw(renderer, x, y, z, 0, 0, pixels.data(), ms, nullptr,
                      enabled && extras.count ? &extras : nullptr);
        CHECK(std::equal(pixels.begin() + rows * w, pixels.end(), base.begin() + rows * w));
        CHECK(renderer.depth(w/2, h/2) == depth && world.revision() == revision);
        CHECK(entities.count() == count);
        CHECK(Player::camera_distance(world, x, y, z, 0, 0, 1) == space);
        const auto after = player.focus(world, Entities::inspect_ray);
        CHECK(after.block == before.block && after.entity == before.entity);
        if (!count) {
            CHECK(after.entity == -1 && pick() == -1);
            rays(-1);
        }
    }
    int changed() const {
        int n = 0;
        for (size_t k = 0; k < pixels.size(); ++k) n += pixels[k] != base[k];
        return n;
    }
};

void angled_view(Frame& f) {
    // Off-axis camera with nonzero pitch. The same nearby actor is still
    // collected when looking away, but it must then contribute no pixels.
    constexpr double x = 7, y = 7.5, z = 5.5;
    constexpr float pitch = -16;
    CHECK(f.collect(x, y, z) == 1);
    for (float yaw : {-25.f, 155.f}) {
        f.renderer.render(f.world, x, y, z, yaw, pitch, f.base.data());
        CHECK(f.renderer.frame_ready());
        f.pixels = f.base;
        f.entities.draw(f.renderer, x, y, z, yaw, pitch, f.pixels.data(), 0, nullptr, &f.extras);
        if (yaw > 0) {
            CHECK(f.pixels == f.base);
            continue;
        }
        float u, v, depth;
        CHECK(f.renderer.project(8.5, 8.5, 8.5, u, v, depth));
        CHECK(u >= 0 && u < w && v >= 0 && v < h);
        const size_t k = size_t(v) * w + size_t(u);
        CHECK(f.pixels[k] != f.base[k] && (f.pixels[k] & ~green) == 0);
    }
}

void cages(Frame& f) {
    // One column installs both terrain and an already populated spawner.
    // Four-bit palette [air, spawner], cell 0x888 is slot 8 in word 0x88.
    Packet section;
    section.big(1, 2);
    section.insert(section.end(), {4, 2, 0});
    section.var(spawner);
    for (int i = 0; i < 256; ++i) section.big(i == 0x88 ? 1ULL << 32 : 0, 8);
    section.big(0, 2); // uniform biome
    Packet chunk(0x2c);
    chunk.big(0, 8);
    chunk.var(0); // no heightmaps
    chunk.var(int(section.size()));
    chunk.insert(chunk.end(), section.begin(), section.end());
    chunk.insert(chunk.end(), {1, 0x88, 0, 8, uint8_t(Kind::spawner), 10});
    Fixture::spawn_data(chunk, Kind::spawner, "minecraft:zombie");
    chunk.big(0, 7); // compound end and empty lighting
    f.ingest(chunk);
    CHECK(f.world.block(8, 8, 8) == spawner && f.actors.size() == 1);
    f.draw();
    CHECK(f.pixels[middle] == green && f.pixels[middle] != f.base[middle]);
    const int bar = h/2 - int(Renderer::focal * .09f / 2.5f);
    CHECK(std::abs(f.renderer.depth(w/2, bar) - 2.5f) < .001f);
    CHECK(f.pixels[bar * w + w/2] == f.base[bar * w + w/2]);
    const auto front = f.changed();
    f.draw(1800); // quarter turn about the model's vertical axis
    CHECK(f.changed() > 0 && f.changed() < front);
    CHECK(f.player.focus(f.world, Entities::inspect_ray).block == spawner);
    angled_view(f);
    f.put(trial);
    f.draw();
    CHECK(f.base == f.pixels); // stale regular spawner in a trial cell
    f.spawn(Kind::trial_spawner, "cow");
    f.draw();
    CHECK(f.pixels[middle] == blue && f.pixels[middle] != f.base[middle]);
    const auto cow = preview_layers[30];
    preview_layers[30] = {};
    f.draw();
    CHECK(f.changed() > 0); // native animal geometry without an imported layer
    preview_layers[30] = cow;
    f.put(1, {8, 8, 7});
    f.draw();
    CHECK(f.extras.count == 1 && f.base == f.pixels); // opaque terrain occludes it
    f.put(0, {8, 8, 7});
    f.spawn(Kind::trial_spawner, "unknown");
    f.draw();
    CHECK(f.base == f.pixels);
}

void moving_block(Frame& f) {
    f.put(moving_east);
    for (int extend : {0, 1}) for (float progress : {0.f, .5f, 1.f}) {
        f.piston(progress, 5, extend);
        f.draw();
        // The visible plane is half a block nearer than the block center.
        // At yaw zero world +X is screen left.
        const float expected = w/2 + (extend ? 1 : -1) * (1 - progress) * Renderer::focal / 2.5f;
        int left = w, right = -1;
        for (int x = 0; x < w; ++x) {
            const size_t k = h/2 * w + size_t(x);
            if (f.pixels[k] == f.base[k]) continue;
            CHECK(f.pixels[k] == red);
            left = std::min(left, x);
            right = x;
        }
        CHECK(right >= left && std::abs((left + right + 1) * .5 - expected) < 1);
        CHECK(std::abs((right - left + 1) - Renderer::focal / 2.5) < 2);
        const auto state = f.world.block(8, 8, 8);
        CHECK(state == moving_east && !solid(state) && !targetable(state));
        CHECK(f.player.focus(f.world, Entities::inspect_ray).block == 0);
        CHECK(Player::camera_distance(f.world, f.x, f.y, f.z, 0, 0, 1) > 3.8);
    }
    f.draw(0, true, (h/2) & ~3); // leave the HUD rows untouched
    CHECK(f.changed() > 0);
    f.put(1, {8, 8, 7});
    f.draw();
    CHECK(f.extras.count == 1 && f.base == f.pixels);
    f.put(0, {8, 8, 7});
}

void picking(Frame& f) {
    f.put(moving_east);
    f.piston(1);
    // One ordinary synthetic zombie is the positive control. Only the raster
    // visibility test should lose it when a moving block covers all four samples.
    for (double z : {7.5, 9.5}) {
        Packet entity(0x01);
        entity.var(42);
        entity.resize(entity.size() + 16);
        entity.var(150);
        for (double value : {f.x, f.y - .975, z}) entity.big(std::bit_cast<uint64_t>(value), 8);
        entity.big(0, 5); // zero velocity, pitch, yaw, head yaw and spawn data
        CHECK(f.entities.ingest(entity.data(), entity.size()) && f.entities.count() == 1);
        f.draw(0, false);
        CHECK(f.pick() == 42 && f.pixels[middle] == green);
        f.draw();
        f.rays(42);
        if (z < cell.z) {
            CHECK(f.pixels[middle] == green && f.pick() == 42);
            CHECK(f.player.focus(f.world, Entities::inspect_ray).entity == 42);
        } else {
            CHECK(f.pixels[middle] == red && f.pick() == -1);
        }
        f.entities.reset(-1);
    }
    f.draw();
    CHECK(f.pixels[middle] == red && f.entities.count() == 0);
}

void beams(Frame& f) {
    f.put(beacon);
    for (int n : {-1, 0, 1, 4, 0}) {
        f.levels(n);
        f.draw();
        if (n <= 0) {
            CHECK(f.pixels == f.base);
            continue;
        }
        CHECK(f.pixels[middle] == f.base[middle]); // solid base hides beam origin
        const int top = h/8 * w + w/2;
        CHECK(f.pixels[top] != f.base[top]);
        CHECK(f.pixels[top - w/8] == f.base[top - w/8]);
        CHECK(std::equal(f.pixels.begin() + h/2 * w, f.pixels.end(), f.base.begin() + h/2 * w));
    }
    f.levels(4);
    CHECK(f.collect() == 1);
    Packet unload(0x25);
    unload.big(0, 8);
    f.ingest(unload);
    f.draw();
    CHECK(f.world.block(8, 8, 8) == UINT16_MAX && !f.actors.size() && f.pixels == f.base);
}
} // namespace

int main() {
    selection();
    nearest();
    motion();
    Frame frame;
    cages(frame);
    moving_block(frame);
    picking(frame);
    beams(frame);
    std::printf("block decorations passed (%d x %d)\n", w, h);
}
