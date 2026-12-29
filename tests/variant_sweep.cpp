// Offline AVL1 acceptance probe. Link astra_protocol at the same width and scale.
// variant-sweep <absolute-private-cache-directory> > variants.csv
// stdout is numeric CSV plus a mode label. Only synthetic 774 registry, spawn
// and metadata packets enter the renderer. No replacement layers or file writes.
#ifndef ASTRA_RENDER_SCALE
#define ASTRA_RENDER_SCALE 1
#endif
#ifndef ASTRA_FRAME_WIDTH
#define ASTRA_FRAME_WIDTH 240
#endif
#include "preview_skins.hpp"
#include "live_wire.hpp"
#include "world.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <zlib.h>

namespace {
using namespace mc;
namespace mv = mc::mob_variants;
constexpr int w = Renderer::width, h = Renderer::height;
constexpr uint8_t angles[] = {128, 88, 24, 192}; // front, oblique front/back, side
constexpr unsigned expected_rows = 4891, expected_fish = 3072;

struct Packet : std::vector<uint8_t> {
    using std::vector<uint8_t>::vector;
    void var(int32_t n) {
        uint8_t data[5];
        const auto count = encode(n, data);
        insert(end(), data, data + count);
    }
    void big(uint64_t n, int bytes) {
        while (bytes) push_back(uint8_t(n >> (8 * --bytes)));
    }
    void real(double n) { big(std::bit_cast<uint64_t>(n), 8); }
    void text(std::string_view s) {
        var(int(s.size()));
        insert(end(), s.begin(), s.end());
    }
    void tag(uint8_t key, int serializer) {
        push_back(key);
        var(serializer);
    }
    void field(uint8_t key, int serializer, int value) {
        tag(key, serializer);
        if (serializer == 0 || serializer == 8) push_back(uint8_t(value));
        else var(value); // includes one-byte positive VarLong anger times
    }
    bool apply(Entities& entities) const { return entities.ingest(data(), size()); }
};

struct Registries {
    live::Registry registry;
    int count[mv::entity_count]{};

    template<size_t N>
    bool add(int id, std::string_view name, const std::string_view (&names)[N]) {
        // Reverse the local order so blindly using the protocol index fails.
        Packet p{7};
        p.text(name);
        p.var(int(N));
        for (size_t i = N; i; --i) {
            p.text(std::string("minecraft:").append(names[i-1]));
            p.insert(p.end(), {1, 10, 0}); // present, empty anonymous compound
        }
        if (!registry.accept(p.data(), p.size())) return false;
        count[id] = int(N);
        for (int i = 0; i < count[id]; ++i)
            if (registry.variants().lookup(id, i) != count[id] - i) return false;
        return true;
    }
    bool init() {
        return add(21, "minecraft:cat_variant", mv::cats) &&
               add(26, "minecraft:chicken_variant", mv::climates) &&
               add(30, "minecraft:cow_variant", mv::climates) &&
               add(55, "minecraft:frog_variant", mv::climates) &&
               add(93, "minecraft:painting_variant", mv::paintings) &&
               add(100, "minecraft:pig_variant", mv::climates) &&
               add(148, "minecraft:wolf_variant", mv::wolves) &&
               add(152, "minecraft:zombie_nautilus_variant", mv::nautilus);
    }
};

// Invert the local AVL1 key into protocol metadata, never a raw layer index.
// Return the corresponding rendered height from entities.cpp (including babies).
double metadata(Packet& p, const Registries& ids, int type, int v) {
    const int wire = ids.count[type] - (v & 255);
    switch (type) {
    case 7: p.field(17, 1, v); return .42;
    case 11:
        p.field(17, 0, v & 8);
        p.field(18, 2, (v >> 8) & 1);
        return .6;
    case 21: case 148: {
        const bool cat = type == 21;
        p.field(cat ? 19 : 22, cat ? 21 : 23, wire);
        p.field(17, 0, (v & 0x100) ? 4 : 0);
        if (!cat) p.field(21, 2, (v & 0x200) ? 40 : 0);
        if (v & 0x4000) p.field(cat ? 22 : 20, 1, (v >> 10) & 15);
        return cat ? .7 : .85;
    }
    case 26: p.field(17, 27, wire); return .7;
    case 28: p.field(16, 34, v); return .98;
    case 30: p.field(17, 22, wire); return 1.4;
    case 32: p.field(17, 8, v); return 1.7;
    case 54:
        p.field(17, 1, v & 1);
        p.field(18, 0, (v & 0x100) ? 32 : 0);
        return .7;
    case 55: p.field(17, 25, wire); return .5;
    case 57: p.field(16, 8, v); return 4;
    case 58: p.field(16, 8, v); return v ? 2 : 4;
    case 66: p.field(18, 1, v); return 1.6;
    case 70:
        p.tag(9, 3);
        p.big(std::bit_cast<uint32_t>(90.f - 25.f * float(v)), 4);
        return 2.7;
    case 78: case 134: p.field(20, 1, v); return 1.87;
    case 86: p.tag(17, 4); p.text("brown"); return 1.4;
    case 88: p.field(16, 8, v); return .475;
    case 93:
        p.field(8, 12, 2); // north facing
        p.field(9, 30, wire + 1); // holder 0 is an inline definition
        return .5;
    case 96:
        p.field(20, 0, v);
        p.field(21, 0, v); // both panda genes must agree for recessive coats
        return 1.25;
    case 98: p.field(19, 1, v); return .9;
    case 100: p.field(18, 26, wire); return .9;
    case 107: p.field(17, 1, v); return .7;
    case 108: p.field(17, 1, v); return .5;
    case 111: p.field(17, 0, v); return 1.3; // dye in low nibble, sheared bit 4
    case 112: p.field(18, 0, v - 1); return 1;
    case 121: p.field(16, 0, 0); return 1.9;
    case 129: p.field(18, 8, v); return 1.7;
    case 136: {
        const int shape = v & 1, pattern = (v >> 1) & 7;
        const int body = (v >> 4) & 15, dye = (v >> 8) & 15;
        p.field(17, 1, shape | (pattern << 8) | (body << 16) | (dye << 24));
        return .4;
    }
    case 138: p.field(16, 0, 1); return .8;
    case 139: case 153:
        p.tag(type == 139 ? 18 : 20, 18);
        p.var(v / 90); p.var((v / 6) % 15); p.var(v % 6);
        return 1.95;
    case 145: p.field(19, 1, 40); return 3.5;
    case 152: p.field(20, 28, wire); return .95;
    default: return 0;
    }
}

// One framing per species. Bound its rotated geometry in model units, including
// transparent panels, so colors and mesh differences are compared at equal zoom.
struct Bounds {
    float low = 100, high = -100, radius = 0;

    void add(const EntityLayer& model) {
        for (unsigned i = 0; i < model.count; ++i) {
            const auto& p = model.part(i); // AVL1 may use a shared indexed part pool
            for (int corner = 0; corner < 8; ++corner) {
                auto point = p.center;
                for (int k = 0; k < 3; ++k)
                    point = point + p.axes[k] * ((corner & (1 << k)) ? p.extent[k] : -p.extent[k]);
                low = std::min(low, point.y);
                high = std::max(high, point.y);
                radius = std::max(radius, std::hypot(point.x, point.z));
            }
        }
    }
    double distance() const {
        return radius + Renderer::focal * std::max(2 * radius / w, (high - low) / h) / .9;
    }
};

struct Metrics {
    unsigned changed = 0, palette = 0;
    uLong crc = 0;
};

// The parts pointer alone is shared by *all* entries in an indexed species.
// Resolve each part before classifying a repeated rendered CRC as a source alias.
bool same_parts(const EntityLayer& a, const EntityLayer& b) {
    if (a.count != b.count) return false;
    for (unsigned i = 0; i < a.count; ++i)
        if (std::memcmp(&a.part(i), &b.part(i), sizeof(LayerPart))) return false;
    return true;
}

struct Sweep {
    Registries ids;
    World world;
    Renderer renderer;
    Entities entities;
    Bounds bounds[mv::entity_count]{};
    std::vector<uint16_t> sky = std::vector<uint16_t>(w * h), pixels;
    std::array<uint16_t, 65536> seen{};
    unsigned frames = 0, empty_views = 0, clipped = 0;

    bool init() {
        if (!ids.init() || !world.init(0, 16, 1) || !renderer.init()) return false;
        renderer.render(world, 0, 0, 0, 0, 0, sky.data());
        return renderer.frame_ready();
    }

    bool draw(int type, const Packet& fields, double height, uint8_t yaw) {
        entities.reset(-1, ids.registry.variants());
        const auto& box = bounds[type];
        Packet spawn{1, 1};
        spawn.resize(18); // synthetic entity 1 with 16 zero bytes
        spawn.var(type);
        spawn.real(0);
        spawn.real(-.5 * (box.low + box.high) * height);
        spawn.real(box.distance() * height + Renderer::near_clip);
        spawn.insert(spawn.end(), {0, 0, yaw, yaw}); // velocity, pitch, body and head yaw
        spawn.var(type == 93 ? 2 : 0);
        if (!spawn.apply(entities) || !fields.apply(entities) || entities.count() != 1)
            return false;
        pixels = sky;
        entities.draw(renderer, 0, 0, 0, 0, 0, pixels.data(), 1250);
        return true;
    }

    // changed is summed over views, palette is the union of non-background
    // RGB565 values. CRC32 covers the ordered full frames, not the source atlas.
    void measure(Metrics& m, uint16_t serial) {
        const auto previous = m.changed;
        bool border = false;
        m.crc = crc32(m.crc, reinterpret_cast<const Bytef*>(pixels.data()), unsigned(w * h * 2));
        for (size_t i = 0; i < pixels.size(); ++i) {
            const auto color = pixels[i];
            if (color == sky[i]) continue;
            ++m.changed;
            if (seen[color] != serial) {
                seen[color] = serial;
                ++m.palette;
            }
            border |= i < w || i >= (h - 1) * w || i % w == 0 || i % w == w - 1;
        }
        ++frames;
        empty_views += m.changed == previous;
        clipped += border;
    }

    bool run(mv::Layers rows) {
        unsigned indexed = 0, fish = 0, types = 0, blank = 0;
        for (unsigned i = 0; i < rows.count; ++i) {
            const auto& layer = rows.entries[i];
            const auto id = layer.key >> 16;
            if (!mv::valid_layer(id, layer.key & 65535) || !layer.model.parts || !layer.model.count)
                return false;
            indexed += layer.model.order != nullptr;
            fish += id == 136;
            types += !i || id != (rows.entries[i - 1].key >> 16);
            bounds[id].add(layer.model);
        }
        std::map<std::pair<int, uLong>, unsigned> first;
        unsigned different = 0;
        std::puts("id,variant,mode,changed,palette,crc");
        for (unsigned i = 0; i < rows.count; ++i) {
            const auto key = rows.entries[i].key;
            const int id = int(key >> 16), variant = int(key & 65535);
            Packet fields{0x61, 1};
            const double height = metadata(fields, ids, id, variant);
            fields.push_back(255);
            Metrics m;
            for (uint8_t yaw : angles) {
                if (!(height > 0) || !draw(id, fields, height, yaw)) {
                    std::fprintf(stderr, "metadata rejected id=%d variant=%d\n", id, variant);
                    return false;
                }
                measure(m, uint16_t(i + 1));
                if (id == 93) break; // wall-facing paintings ignore entity yaw
            }
            if (!m.changed) ++blank;
            const auto [match, fresh] = first.emplace(std::pair{id, m.crc}, i);
            if (!fresh && !same_parts(rows.entries[match->second].model, rows.entries[i].model))
                ++different;
            if (std::printf("%d,%d,metadata,%u,%u,%08lx\n", id, variant, m.changed, m.palette, m.crc) < 0)
                return false;
        }
        std::fprintf(stderr,
            "AVL1 %dx%d rows=%u types=%u indexed=%u fish=%u frames=%u blank=%u "
            "empty_views=%u border_views=%u repeated_crc_within_id=%zu different_parts=%u\n",
            w, h, rows.count, types, indexed, fish, frames, blank, empty_views, clipped,
            size_t(rows.count) - first.size(), different);
        // A repeated frame can be intentional, e.g. job levels without a badge.
        return std::fflush(stdout) == 0 && rows.count == expected_rows && fish == expected_fish &&
               !blank && !empty_views && !clipped;
    }
};
} // namespace

int main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] != '/' || setenv("ASTRA_PACK_DIR", argv[1], 1)) {
        std::fputs("usage: variant-sweep <absolute-private-cache-directory>\n", stderr);
        return 2;
    }
    astra::PreviewSkins assets;
    if (!assets.load() || !mc::mob_variants::layers.count) {
        std::fputs("No valid AVL1 variant table in the supplied preview cache\n", stderr);
        return 1;
    }
    auto sweep = std::make_unique<Sweep>();
    if (!sweep->init()) {
        std::fputs("Could not initialize the synthetic registries or renderer\n", stderr);
        return 1;
    }
    return sweep->run(mc::mob_variants::layers) ? 0 : 1;
}
