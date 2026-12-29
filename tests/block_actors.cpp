// Synthetic protocol-774 byte spans only. No sockets, client, world or packet captures.
// Standalone build: c++ -std=c++20 -Ivendor/native-client/src tests/block_actors.cpp
// Optional numeric table: add -DASTRA_TEST_ACTOR_IDS -Iclient -lz and pass the staging directory.
#include "block_actors.hpp"
#ifdef ASTRA_TEST_ACTOR_IDS
#include "preview_actor_ids.hpp"
#endif
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string_view>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
using mc::live::BlockActors;
using mc::live::block_actor_hash;
using Kind = mc::live::BlockActorKind;
using Error = mc::live::BlockActorError;
using SV = std::string_view;

[[noreturn]] void failed(int line) {
    std::fprintf(stderr, "block actor check failed on line %d\n", line);
    std::abort();
}
#define CHECK(expression) do { if (!(expression)) failed(__LINE__); } while (0)

static_assert(BlockActors::capacity >= 128 && BlockActors::capacity <= 256);
static_assert(sizeof(BlockActors) <= 7168);
static_assert(block_actor_hash("minecraft:stone") == 0xd2c88b7e4a914a2bull);
constexpr auto stair_key = block_actor_hash(
    "minecraft:oak_stairs[facing=north,half=bottom,shape=straight,waterlogged=false]");
static_assert(stair_key == 0xc8c1caf77b8a2e34ull);

void put(Bytes& b, uint64_t v, unsigned bytes) {
    while (bytes) b.push_back(uint8_t(v >> (8*--bytes)));
}
void var(Bytes& b, uint32_t v) {
    do {
        b.push_back(uint8_t((v & 127) | (v > 127 ? 128 : 0)));
        v >>= 7;
    } while (v);
}
void append(Bytes& b, const Bytes& extra) { b.insert(b.end(), extra.begin(), extra.end()); }
void str(Bytes& b, SV s) {
    put(b, s.size(), 2);
    b.insert(b.end(), s.begin(), s.end());
}
void field(Bytes& b, uint8_t type, SV key) {
    b.push_back(type);
    str(b, key);
}
void text(Bytes& b, SV key, SV value) {
    field(b, 8, key);
    str(b, value);
}
void number(Bytes& b, SV key, uint64_t value, uint8_t type = 3) {
    field(b, type, key);
    put(b, value, type == 5 ? 4u : type == 6 ? 8u : 1u << (type-1));
}
Bytes spawn(SV value, bool trial = false) {
    Bytes b{10};
    field(b, 10, trial ? "spawn_data" : "SpawnData");
    field(b, 10, "entity");
    text(b, "id", value);
    append(b, {0, 0, 0});
    return b;
}
Bytes level(unsigned levels, bool lower = false) {
    Bytes b{10};
    number(b, lower ? "levels" : "Levels", levels);
    b.push_back(0);
    return b;
}
Bytes piston(bool reverse, float progress = .625f) {
    Bytes b{10};
    field(b, 10, reverse ? "block_state" : "blockState");
    if (!reverse) text(b, "Name", "minecraft:oak_stairs");
    field(b, 10, "Properties");
    constexpr SV keys[]{"waterlogged", "half", "shape", "facing"};
    constexpr SV vals[]{"false", "bottom", "straight", "north"};
    for (int i = 0; i < 4; ++i) {
        const int j = reverse ? 3-i : i;
        text(b, keys[j], vals[j]);
    }
    b.push_back(0);
    if (reverse) text(b, "Name", "oak_stairs");
    b.push_back(0);
    if (reverse) text(b, "facing", "east");
    else number(b, "facing", 5);
    number(b, "progress", std::bit_cast<uint32_t>(progress), 5);
    number(b, "source", 1, 1);
    number(b, "extending", 0, 1);
    b.push_back(0);
    return b;
}

uint64_t position(int x, int y, int z) {
    return ((uint64_t(x) & 0x3ffffff) << 38) | ((uint64_t(z) & 0x3ffffff) << 12) |
           (uint64_t(y) & 4095);
}
Bytes update(int x, int y, int z, unsigned type, const Bytes& nbt) {
    Bytes b{6};
    put(b, position(x, y, z), 8);
    var(b, type);
    append(b, nbt);
    return b;
}
Bytes replace(int x, int y, int z, unsigned state = 0) {
    Bytes b{8};
    put(b, position(x, y, z), 8);
    var(b, state);
    return b;
}
Bytes batch_header(int x, int y, int z, uint32_t count) {
    Bytes b{0x52};
    put(b, (uint64_t(x) << 42) | ((uint64_t(z) & 0x3fffff) << 20) | (uint64_t(y) & 0xfffff), 8);
    var(b, count);
    return b;
}
Bytes batch(int x, int y, int z, std::initializer_list<uint32_t> values) {
    auto b = batch_header(x, y, z, uint32_t(values.size()));
    for (const auto n : values) var(b, n);
    return b;
}
Bytes unload(int cx, int cz) {
    Bytes b{0x25};
    put(b, uint32_t(cz), 4);
    put(b, uint32_t(cx), 4);
    return b;
}
struct Entry { uint8_t xz; int y; unsigned type; Bytes tag; };
Bytes column_header(int cx, int cz, uint32_t count, bool light) {
    Bytes b{0x2c};
    put(b, uint32_t(cx), 4);
    put(b, uint32_t(cz), 4);
    if (light) {
        append(b, {1, 4, 22});
        b.resize(b.size()+22*8); // one synthetic heightmap
    } else b.push_back(0);
    append(b, {6, 0, 0, 0, 0, 0, 0}); // opaque section blob, air and biome 0
    var(b, count);
    return b;
}
Bytes column(int cx, int cz, std::initializer_list<Entry> entries, bool light = false) {
    auto b = column_header(cx, cz, uint32_t(entries.size()), light);
    for (const auto& e : entries) {
        b.push_back(e.xz);
        put(b, uint16_t(e.y), 2);
        var(b, e.type);
        append(b, e.tag);
    }
    if (light) {
        b.push_back(1);
        put(b, 2, 8);
        append(b, {0, 0, 0, 1});
        var(b, 2048);
        b.resize(b.size()+2048);
        b.push_back(0);
    } else append(b, {0, 0, 0, 0, 0, 0});
    return b;
}
bool observe(BlockActors& c, const Bytes& b) { return c.observe(b.data(), b.size()); }

void invariant(const BlockActors& c) {
    size_t count = 0;
    for (const auto& a : c) {
        CHECK(c.find(a.x, a.y, a.z) == &a);
        CHECK((a.kind == Kind::beacon) ? (a.levels && a.levels <= 4 && !a.key) : a.key != 0);
        ++count;
    }
    CHECK(count == c.size() && c.size() <= BlockActors::capacity);
}

// Allocate each prefix separately to put the claimed end right against
// the ASan redzone. Neither a malformed suffix nor a cut may publish a change.
void prefixes(BlockActors& c, const Bytes& packet) {
    const auto version = c.revision();
    const auto count = c.size();
    for (size_t n = 0; n < packet.size(); ++n) {
        Bytes part(packet.begin(), packet.begin()+std::ptrdiff_t(n));
        CHECK(!observe(c, part));
        CHECK(c.error() != Error::none && c.revision() == version && c.size() == count);
    }
    Bytes extra = packet;
    extra.push_back(0);
    CHECK(!observe(c, extra) && c.revision() == version);
    invariant(c);
}

void spawners() {
    BlockActors c;
    CHECK(!c.observe(nullptr, 0) && !c.observe(nullptr, 1));
    const uint8_t byte = 0;
    CHECK(!c.observe(&byte, (8u<<20)+1) && c.error() == Error::limit);
    CHECK(observe(c, {0x80, 1}) && c.error() == Error::none);
    CHECK(!observe(c, {0xff, 0xff, 0xff, 0xff, 0x10}));
    CHECK(observe(c, update(-33554432, -2048, 33554431, 9, spawn("minecraft:zombie"))));
    const auto* a = c.find(-33554432, -2048, 33554431);
    CHECK(a && a->kind == Kind::spawner && a->key == block_actor_hash("minecraft:zombie"));
    auto trial = update(33554431, 2047, -33554432, 44, spawn("pig", true));
    prefixes(c, trial);
    CHECK(observe(c, trial));
    a = c.find(33554431, 2047, -33554432);
    CHECK(a && a->kind == Kind::trial_spawner && a->key == block_actor_hash("minecraft:pig"));
    const auto rev = c.revision();
    CHECK(observe(c, trial) && c.size() == 2 && c.revision() == rev);
    // A missing active spawn must not inherit a previous entity or use a pool.
    Bytes other{10};
    text(other, "id", "minecraft:pig");
    field(other, 9, "SpawnPotentials");
    other.push_back(10);
    put(other, 1, 4);
    field(other, 10, "entity");
    text(other, "id", "minecraft:zombie");
    append(other, {0, 0});
    field(other, 10, "spawn_data");
    text(other, "id", "minecraft:pig");
    append(other, {0, 0});
    CHECK(observe(c, update(33554431, 2047, -33554432, 44, other)));
    CHECK(c.size() == 1);
    for (const auto value : {"", "minecraft:player", "player", "other:pig", "pig!", "minecraft:"})
        CHECK(observe(c, update(4, 5, 6, 9, spawn(value))) && !c.find(4, 5, 6));
    CHECK(observe(c, update(4, 5, 6, 1, spawn("pig"))) && !c.find(4, 5, 6));
    CHECK(observe(c, update(-33554432, -2048, 33554431, 9, {0})) && !c.size());
    CHECK(c.rejected() > 0);
    c.clear();
    CHECK(c.rejected() == 0 && c.error() == Error::none);
}

void pistons_and_beacons() {
    BlockActors c;
    auto packet = update(-11, -37, 127, 11, piston(false));
    prefixes(c, packet);
    CHECK(observe(c, packet));
    const auto* a = c.find(-11, -37, 127);
    CHECK(a && a->kind == Kind::piston && a->key == stair_key && a->facing == 5);
    CHECK(a->progress == .625f && a->has_extending && !a->extending && a->source);
    CHECK(observe(c, update(-11, -37, 127, 11, piston(true, .25f))));
    CHECK(c.size() == 1 && c.begin()->key == stair_key && c.begin()->progress == .25f);
    for (const float bad : {-1.f, 1.01f, std::bit_cast<float>(0x7f800000u),
                            std::bit_cast<float>(0x7fc00001u)}) {
        CHECK(!observe(c, update(-11, -37, 127, 11, piston(false, bad))));
        CHECK(c.error() == Error::invalid_value && c.begin()->progress == .25f);
    }
    Bytes minimal{10};
    field(minimal, 10, "blockState");
    text(minimal, "Name", "stone");
    append(minimal, {0, 0});
    CHECK(observe(c, update(-11, -37, 127, 11, minimal)));
    CHECK(c.begin()->key == block_actor_hash("minecraft:stone"));
    CHECK(!c.begin()->has_extending && c.begin()->facing == 255 && c.begin()->progress == -1);
    const auto motion = [&](uint64_t bits, unsigned direction, unsigned extending) {
        auto tag = minimal;
        tag.pop_back();
        number(tag, "progress", bits, 6);
        number(tag, "facing", direction, 1);
        number(tag, "extending", extending, 1);
        tag.push_back(0);
        return observe(c, update(-11, -37, 127, 11, tag));
    };
    CHECK(motion(std::bit_cast<uint64_t>(-0.), 0, 1) && c.begin()->progress == 0);
    CHECK(motion(std::bit_cast<uint64_t>(1.), 4, 1) && c.begin()->progress == 1);
    CHECK(c.begin()->facing == 4 && c.begin()->has_extending && c.begin()->extending);
    const auto rev = c.revision();
    CHECK(!motion(0x7ff0000000000001ull, 4, 1));
    CHECK(!motion(0x3ff0000000000001ull, 4, 1));
    CHECK(!motion(0, 6, 1) && !motion(0, 4, 2));
    CHECK(c.revision() == rev && c.error() == Error::invalid_value);
    CHECK(observe(c, update(-11, -37, 127, 15, level(4))));
    CHECK(c.begin()->kind == Kind::beacon && !c.begin()->key && c.begin()->levels == 4);
    CHECK(observe(c, update(-11, -37, 127, 15, level(2, true))) && c.begin()->levels == 2);
    CHECK(!observe(c, update(-11, -37, 127, 15, level(5))) && c.begin()->levels == 2);
    CHECK(observe(c, update(-11, -37, 127, 15, level(0))) && !c.size());
}

Bytes ignored() {
    Bytes b{10};
    // Every scalar, array kind and list shape. Payloads contain dummy bytes.
    for (uint8_t t = 1; t < 7; ++t) number(b, "unknown", 0xabab, t);
    for (const auto t : {7, 11, 12}) {
        field(b, uint8_t(t), "array");
        put(b, 4, 4);
        b.resize(b.size() + (t == 7 ? 4u : t == 11 ? 16u : 32u), 0xee);
    }
    field(b, 9, "nested");
    b.push_back(9);
    put(b, 3, 4);
    for (const auto t : {1, 8, 10}) {
        b.push_back(uint8_t(t));
        put(b, 1, 4);
        if (t == 1) b.push_back(255);
        if (t == 8) str(b, "unused");
        if (t == 10) append(b, {0});
    }
    field(b, 9, "empty");
    append(b, {0, 0, 0, 0, 0});
    field(b, 10, "ignored");
    field(b, 10, "SpawnData");
    field(b, 10, "entity");
    text(b, "id", "pig");
    append(b, {0, 0, 0, 0});
    return b;
}

void columns() {
    BlockActors c;
    CHECK(observe(c, update(-32, 5, 80, 9, spawn("pig"))));
    CHECK(observe(c, update(80, -9, -32, 15, level(2))));
    const auto full = column(-2, 5, {
        {0x00, 5, 1, ignored()},
        {0xc3, -121, 44, spawn("zombie", true)},
        {0x11, 80, 9, ignored()},
        {0xff, 81, 9, {0}},
        {0x0e, 99, 11, piston(false)},
        {0xa2, 9, 15, level(3)}
    }, true);
    prefixes(c, full);
    CHECK(c.size() == 2 && c.find(-32, 5, 80) && c.find(80, -9, -32));
    CHECK(observe(c, full));
    CHECK(c.size() == 4 && !c.find(-32, 5, 80));
    CHECK(c.find(-20, -121, 83) && c.find(-20, -121, 83)->key == block_actor_hash("minecraft:zombie"));
    CHECK(c.find(-32, 99, 94) && c.find(-32, 99, 94)->key == stair_key);
    CHECK(c.find(-22, 9, 82) && c.find(-22, 9, 82)->levels == 3);
    auto bad = column(-2, 5, {{0xc3, -121, 9, spawn("pig")}, {0x22, 4, 11, {10, 255}}});
    CHECK(!observe(c, bad) && c.size() == 4);
    CHECK(c.find(-20, -121, 83)->key == block_actor_hash("minecraft:zombie"));
    bad = full;
    bad.back() = 1; // inconsistent light count
    CHECK(!observe(c, bad) && c.size() == 4);
    CHECK(!observe(c, column(INT32_MAX, 5, {})));
    CHECK(!observe(c, column(0, INT32_MIN, {})));
    CHECK(observe(c, column(-2, 5, {{0x19, -8, 9, spawn("pig")}})));
    CHECK(c.size() == 2 && c.find(-31, -8, 89) && c.find(80, -9, -32));
    prefixes(c, unload(-2, 5));
    CHECK(observe(c, unload(-2, 5)));
    CHECK(c.size() == 1 && c.find(80, -9, -32));
    CHECK(observe(c, column(5, -2, {})) && !c.size());
    CHECK(observe(c, column(INT32_MIN/16, INT32_MAX/16, {
        {0x0f, -32768, 15, level(1)}, {0x0f, 32767, 15, level(4)}})));
    CHECK(c.find(INT32_MIN, -32768, INT32_MAX) && c.find(INT32_MIN, 32767, INT32_MAX));
    CHECK(observe(c, unload(INT32_MIN/16, INT32_MAX/16)) && !c.size());
}

void replacements() {
    BlockActors c;
    for (int i = 0; i < 160; ++i) CHECK(observe(c, update(i, 0, -7, 15, level(2))));
    CHECK(observe(c, update(-47, -26, 123, 9, spawn("pig"))));
    CHECK(observe(c, update(-33, -32, 112, 9, spawn("pig"))));
    CHECK(observe(c, update(-47, -25, 123, 11, piston(false))));
    const auto multi = batch(-3, -2, 7, {0x1b6, (29670u << 12) | 0xf00u, 0x1b6});
    prefixes(c, multi);
    CHECK(!observe(c, batch(-3, -2, 7, {0x1b6, 29671u << 12})));
    CHECK(c.find(-47, -26, 123) && c.find(-33, -32, 112));
    CHECK(observe(c, multi));
    CHECK(!c.find(-47, -26, 123) && !c.find(-33, -32, 112) && c.find(-47, -25, 123));
    CHECK(c.size() == 161);
    prefixes(c, replace(-47, -25, 123, 1));
    CHECK(!observe(c, replace(-47, -25, 123, 29671)) && c.size() == 161);
    CHECK(observe(c, replace(-47, -25, 123, 29670)) && c.size() == 160);
    CHECK(observe(c, batch(0, 0, -1, {0x090, 0x190, 0x490, 0x990})));
    CHECK(c.size() == 156);
    invariant(c);
    CHECK(observe(c, batch(0, 0, -1, {})) && c.size() == 156);
    CHECK(observe(c, update(-33554432, -2048, 33554431, 9, spawn("pig"))));
    CHECK(observe(c, batch(-2097152, -128, 2097151, {0x0f0})));
    CHECK(!c.find(-33554432, -2048, 33554431));
}

void limits() {
    BlockActors c;
    CHECK(observe(c, update(0, 1, 2, 9, spawn("pig"))));
    const auto rev = c.revision();
    for (const Bytes& b : std::initializer_list<Bytes>{
            {10, 13, 0, 0, 0}, {10, 8, 0xff, 0xff, 0},
            {10, 7, 0, 0, 255, 255, 255, 255, 0}, {10, 11, 0, 0, 0, 0, 0, 2, 0},
            {10, 12, 0, 0, 127, 255, 255, 255, 0},
            {10, 9, 0, 0, 0, 0, 0, 0, 1, 0}, {10, 9, 0, 0, 13, 0, 0, 0, 0, 0},
            {10, 9, 0, 0, 10, 0, 0, 0, 2, 0}, {8, 0, 0}}) {
        CHECK(!observe(c, update(0, 1, 2, 9, b)));
        CHECK(c.error() == Error::malformed && c.revision() == rev);
    }
    Bytes deep{10};
    for (int i = 0; i < 16; ++i) field(deep, 10, "x");
    deep.resize(deep.size()+17);
    CHECK(!observe(c, update(0, 1, 2, 9, deep)) && c.error() == Error::limit);
    Bytes wide{10};
    field(wide, 9, "x");
    wide.push_back(10);
    put(wide, 65536, 4);
    wide.resize(wide.size()+65537);
    CHECK(!observe(c, update(0, 1, 2, 9, wide)) && c.error() == Error::limit);
    Bytes dup = spawn("pig");
    dup.resize(dup.size()-3);
    text(dup, "id", "zombie");
    append(dup, {0, 0, 0});
    CHECK(!observe(c, update(0, 1, 2, 9, dup)) && c.error() == Error::invalid_value);
    for (int mode = 0; mode < 3; ++mode) {
        Bytes props{10};
        field(props, 10, "blockState");
        text(props, "Name", "minecraft:oak_log");
        field(props, 10, "Properties");
        if (!mode) {
            text(props, "axis", "y");
            text(props, "axis", "z");
        } else if (mode == 1) {
            for (const char k : SV("abcdefghi")) text(props, SV(&k, 1), "x");
        } else text(props, "axis", "y,a=b");
        append(props, {0, 0, 0});
        CHECK(!observe(c, update(0, 1, 2, 11, props)));
        CHECK(c.error() == (mode == 1 ? Error::limit : Error::invalid_value));
    }
    CHECK(c.revision() == rev && c.size() == 1 && c.begin()->key == block_actor_hash("minecraft:pig"));
}

void bulk_limits() {
    BlockActors c;
    for (int i = 0; i < int(BlockActors::capacity); ++i)
        CHECK(observe(c, update(i >> 4, i & 15, 9, 15, level(2))));
    const auto rev = c.revision();
    for (const uint32_t n : {4097u, 4096u}) {
        auto packet = batch_header(0, 0, 0, n);
        for (uint32_t i = 0; i < n; ++i) var(packet, (29670u << 12) | (i & 4095));
        if (n == 4097) CHECK(!observe(c, packet) && c.revision() == rev);
        else CHECK(observe(c, packet) && !c.size());
    }
    CHECK(observe(c, update(0, 0, 0, 9, spawn("pig"))));
    for (const uint32_t n : {8193u, 8192u}) {
        auto packet = column_header(0, 0, n, false);
        for (uint32_t i = 0; i < n; ++i) {
            packet.push_back(uint8_t(i));
            put(packet, i >> 8, 2);
            var(packet, 1);
            packet.push_back(0);
        }
        append(packet, {0, 0, 0, 0, 0, 0});
        if (n == 8193) CHECK(!observe(c, packet) && c.error() == Error::limit && c.size() == 1);
        else CHECK(observe(c, packet) && !c.size());
    }
}

void capacity() {
    BlockActors c;
    const auto full = int(BlockActors::capacity);
    for (int i = 0; i < full+10; ++i) {
        CHECK(observe(c, update(i, -i, i+1, 15, level(3))));
        invariant(c);
    }
    CHECK(c.size() == BlockActors::capacity && !c.find(0, 0, 1) && c.evictions() == 10);
    CHECK(c.find(10, -10, 11) && c.find(full+9, -full-9, full+10));
    // Exercise deletion with tail relocation and recycling under collisions.
    uint32_t seed = 774;
    for (int n = 0; n < 10000; ++n) {
        seed = seed*1664525u + 1013904223u;
        const int k = int((seed >> 8) % 500);
        if (seed & 7) {
            CHECK(observe(c, update(k, 16, -k, 15, level(1u+(seed%4)))));
            CHECK(c.find(k, 16, -k));
        } else {
            CHECK(observe(c, replace(k, 16, -k)) && !c.find(k, 16, -k));
        }
        if (n%37 == 0) invariant(c);
    }
    invariant(c);
    c.clear();
    CHECK(c.begin() == c.end() && c.evictions() == 0);
}

#ifdef ASTRA_TEST_ACTOR_IDS
void mapping(const char* directory) {
    astra::PreviewActorIds ids;
    CHECK(ids.entity(block_actor_hash("minecraft:zombie")) < 0);
    const int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0 && ids.load(fd) == 30604);
    close(fd);
    BlockActors c;
    CHECK(observe(c, update(1, 2, 3, 44, spawn("zombie", true))));
    CHECK(ids.entity(c.begin()->key) == 150);
    CHECK(observe(c, update(1, 2, 3, 44, spawn("not_a_mob", true))));
    CHECK(c.size() == 1 && ids.entity(c.begin()->key) == -1);
    CHECK(observe(c, update(1, 2, 3, 11, piston(true))));
    CHECK(ids.state(c.begin()->key) == 3717);
    CHECK(ids.entity(block_actor_hash("minecraft:player")) == -1);
    CHECK(ids.entity(block_actor_hash("minecraft:not_a_mob")) == -1);
    CHECK(ids.entity(block_actor_hash("minecraft:acacia_boat")) == 0);
    CHECK(ids.state(block_actor_hash("minecraft:oak_log")) == 137);
    CHECK(ids.state(block_actor_hash("minecraft:oak_stairs[facing=north]")) == -1);
    CHECK(ids.state(block_actor_hash("minecraft:air")) == 0);
    ids.release();
    CHECK(ids.state(stair_key) == -1);
}
#endif
} // namespace

int main(int argc, char** argv) {
    spawners();
    pistons_and_beacons();
    columns();
    replacements();
    limits();
    bulk_limits();
    capacity();
#ifdef ASTRA_TEST_ACTOR_IDS
    CHECK(argc == 2);
    mapping(argv[1]);
#else
    (void)argc;
    (void)argv;
#endif
    std::printf("block actor checks passed (%zu slots, %zu bytes)\n",
                BlockActors::capacity, sizeof(BlockActors));
}
