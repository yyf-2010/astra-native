// Synthetic protocol 774 packets only. Pass --bench for timing without assertions on reuse.
#include "world.hpp"
#include "blocks.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
using mc::World;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::abort(); \
} } while (false)

void var(Bytes& out, unsigned n) {
    while (n >= 128) {
        out.push_back((n & 127) | 128);
        n >>= 7;
    }
    out.push_back(n);
}

void word(Bytes& out, uint64_t n) {
    for (int i = 56; i >= 0; i -= 8) out.push_back(n >> i);
}

struct Section {
    unsigned bits = 4, count = 13, biome = 2;
    int changed = -1;
    unsigned replacement = 0, offset = 0;
    bool duplicate = false;

    unsigned raw(unsigned i) const {
        return int(i) == changed ? replacement : (i * 37 + i / 23) % (count ? count : 29000);
    }
    unsigned id(unsigned i) const { return duplicate ? 5 : offset + i + 1; }
    unsigned state(unsigned i) const { return count ? id(raw(i)) : raw(i); }

    void write(Bytes& out) const {
        out.insert(out.end(), {16, 1, uint8_t(bits)});
        if (bits && count) var(out, count);
        for (unsigned i = 0; i < count; ++i) var(out, id(i));
        if (bits) {
            const unsigned per = 64 / bits;
            for (unsigned i = 0; i < 4096; i += per) {
                uint64_t packed = 0;
                for (unsigned j = 0; j < per && i+j < 4096; ++j)
                    packed |= uint64_t(raw(i+j)) << (bits*j);
                word(out, packed);
            }
        }
        out.push_back(0);
        var(out, biome);
    }
};

Bytes packet(const std::vector<Section>& sections, unsigned light = 0) {
    Bytes data, out{0x2c};
    word(out, 0);
    out.push_back(0);
    for (const auto& s : sections) s.write(data);
    var(out, data.size());
    out.insert(out.end(), data.begin(), data.end());
    out.insert(out.end(), {0, 0}); // entities, sky mask
    if (light) {
        out.push_back(1);
        word(out, 2);
        out.insert(out.end(), {0, 0, 0, 1});
        var(out, 2048);
        out.insert(out.end(), 2048, light * 17);
    } else out.insert(out.end(), 5, 0);
    return out;
}

bool ingest(World& w, const Bytes& p) { return w.ingest(p.data(), p.size()); }

void verify(const World& w, const Section& s, int y = 0) {
    CHECK(w.biome(0,y,0) == s.biome);
    for (unsigned i = 0; i < 4096; ++i)
        CHECK(w.block(i&15, y+(i>>8), (i>>4)&15) == s.state(i));
}

void widths(bool compact, bool reference) {
    for (Section s : {Section{0,1}, Section{}, Section{4,16}, Section{5,13}, Section{5,29},
                      Section{6,60}, Section{7,121}, Section{8,200}, Section{15,0}}) {
        World w;
        CHECK(w.init(0,16,1,compact));
        auto p = packet({s});
        CHECK(ingest(w,p));
        verify(w,s);
        const auto live = w.view(0,0,0);
        CHECK(ingest(w,p));
        if (!reference) {
            CHECK(w.view(0,0,0).generation == live.generation);
            CHECK(w.view(0,0,0).states == live.states);
        }
        if (!s.bits) continue;
        const auto bytes = w.bytes();
        for (int index : {0,1,4094,4095}) {
            Section bad = s;
            bad.changed = index;
            bad.replacement = s.count ? s.count : 29671;
            if (bad.replacement < (1u << s.bits)) CHECK(!ingest(w,packet({bad})));
            CHECK(w.bytes() == bytes);
            verify(w,s);
        }
        s.changed = 4095;
        s.replacement = (s.raw(4094) + 3) % (s.count ? s.count : 29000);
        CHECK(ingest(w,packet({s})));
        verify(w,s);
        if (s.count) {
            s.duplicate = true;
            CHECK(ingest(w,packet({s})));
            CHECK(!w.view(0,0,0).states);
            verify(w,s);
        }
    }
}

struct Guard {
    World& world;
    unsigned generation;
    unsigned exclusive = 0, append = 0;
    static void acquire(void* p) {
        auto& g = *static_cast<Guard*>(p);
        CHECK(g.world.view(0,0,0).generation == g.generation);
        ++g.exclusive;
    }
    static void add(void* p) { ++static_cast<Guard*>(p)->append; }
    bool send(const Bytes& p) {
        generation = world.view(0,0,0).generation;
        return world.ingest(p.data(),p.size(),acquire,this,add);
    }
};

void replacement(bool reference) {
    World w;
    CHECK(w.init(0,32,1,true));
    Guard guard{w,0};
    Section a, b{5,25};
    CHECK(guard.send(packet({a,b},3)));
    CHECK(guard.append == 1 && !guard.exclusive);
    auto first = w.view(0,0,0), second = w.view(0,16,0);
    const auto bytes = w.bytes();
    const auto revision = w.revision();
    a.biome = 11;
    b.offset = 100; // Identical packed indices with a new palette.
    CHECK(guard.send(packet({a,b},9)));
    CHECK(w.light(0,0,0) == 9 && w.revision() == revision+1);
    CHECK(guard.exclusive == 1 && guard.append == 1);
    verify(w,a);
    verify(w,b,16);
    if (!reference) CHECK(w.view(0,0,0).states == first.states);
    CHECK(w.view(0,16,0).generation != second.generation);

    // A matched first section must remain published if the second fails.
    auto bad = b;
    bad.changed = 4095;
    bad.replacement = bad.count;
    CHECK(!guard.send(packet({a,bad},4)));
    bad = b;
    bad.biome = 65535;
    CHECK(!guard.send(packet({a,bad},4)));
    auto truncated = packet({a,b},4);
    truncated.pop_back();
    CHECK(!guard.send(truncated));
    CHECK(w.bytes() == bytes && w.revision() == revision+1);
    CHECK(guard.exclusive == 1 && w.light(0,0,0) == 9);
    verify(w,a);
    verify(w,b,16);

    Bytes edit{0x08};
    word(edit,0);
    var(edit,2);
    CHECK(ingest(w,edit) && w.block(0,0,0) == 2);
    CHECK(guard.send(packet({a,b})));
    verify(w,a);
    CHECK(w.light(0,0,0) == 0 && w.bytes() == bytes);
    // Restoring a cell does not clear local lighting. An authoritative
    // replacement must reset it and invalidate the renderer generation.
    unsigned emitting = 1;
    while (emitting <= 29670 && !mc::block_visual(emitting).emission) ++emitting;
    CHECK(emitting <= 29670);
    edit.resize(9);
    var(edit,emitting);
    CHECK(ingest(w,edit));
    edit.resize(9);
    var(edit,a.state(0));
    CHECK(ingest(w,edit));
    auto dirty = w.view(0,0,0);
    CHECK(dirty.local_light);
    CHECK(guard.send(packet({a,b})));
    CHECK(!w.view(0,0,0).local_light && w.view(0,0,0).generation != dirty.generation);
    auto outside = packet({a,b});
    outside[4] = 3;
    CHECK(guard.send(outside) && w.dropped() == 1 && w.columns() == 1);
    outside = packet({a,Section{4,13,2,4095,15}});
    outside[4] = 3;
    CHECK(!guard.send(outside) && w.dropped() == 1);
    verify(w,a);
}

void bench(const char* name, Section s, bool alternate, bool late = false) {
    World w;
    CHECK(w.init(0,384,1,true));
    auto a = packet(std::vector<Section>(24,s));
    if (alternate) s.offset = 50;
    if (late) {
        s.replacement = (s.raw(4095) + 1) % s.count;
        s.changed = 4095;
    }
    auto b = packet(std::vector<Section>(24,s));
    CHECK(ingest(w,a));
    constexpr int loops = 500;
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < loops; ++i) CHECK(ingest(w,i&1 ? a : b));
    double us = std::chrono::duration<double,std::micro>(
        std::chrono::steady_clock::now()-start).count();
    std::printf("%s %.2f us/column %zu bytes\n", name, us/loops, w.bytes());
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1],"--bench")) {
        bench("changed-palette", {}, true);
        bench("last-cell4", {}, false, true);
        bench("repeat4", {}, false);
        bench("repeat5", {5,29}, false);
        bench("repeat8", {8,200}, false);
        bench("repeat15", {15,0}, false);
        return 0;
    }
    const bool reference = argc == 2 && !std::strcmp(argv[1],"--reference");
    widths(true,reference);
    widths(false,reference);
    replacement(reference);
    std::puts("terrain decode OK");
}
