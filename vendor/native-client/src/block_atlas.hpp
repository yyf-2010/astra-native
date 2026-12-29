#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>

// ABQ1 holds render data only. Physics, routing and interaction continue to
// use the protocol's state IDs even when this optional preview cache is absent.
namespace mc {
struct BlockAtlas {
    struct Header {
        char magic[4];
        uint16_t protocol, edge;
        uint32_t states, references, models, quads, textures, bytes, crc;
    };
    struct State {
        uint32_t first;
        uint16_t count, flags;
        bool opaque() const { return flags & 1; }
        bool hidden() const { return flags & 2; }
    };
    // Models can start on an odd 16-bit word. Avoid unaligned uint32_t
    // loads on ARM and leave the archive tightly packed.
    struct Model {
        uint16_t lo, hi, count, reserved;
        unsigned first() const { return lo | (unsigned(hi) << 16); }
    };
    struct Vertex { int16_t x, y, z, u, v; };
    struct Quad {
        Vertex p[4];
        uint16_t tile;
        uint8_t cull, flags;
        bool shaded() const { return flags & 1; }
        bool cutout() const { return flags & 2; }
        bool translucent() const { return flags & 4; }
        bool double_sided() const { return flags & 8; }
    };
    struct Texture {
        uint16_t pixels[256];
        uint8_t alpha[256];
    };
    static_assert(sizeof(Header)==36 && sizeof(State)==8 && sizeof(Model)==8 &&
                  sizeof(Quad)==44 && sizeof(Texture)==768 && alignof(Model)==2 &&
                  alignof(Quad)==2 && alignof(Texture)==2);

    const State* states=nullptr;
    const uint16_t* refs=nullptr;
    const Model* models=nullptr;
    const Quad* faces=nullptr;
    const Texture* tiles=nullptr;
    uint32_t count=0;
    const State* find(uint16_t id) const {
        if (id>=count) return nullptr;
        const auto& s=states[id];
        return s.count || s.hidden() ? &s : nullptr;
    }
};

// Published before synchronous draw workers start. Unmapped after they join.
// One preview owner per account process, never accessed by the network thread.
inline const BlockAtlas* preview_blocks=nullptr;
// AOB1 has one record per selected item sprite. Slot zero is always empty.
// Ground, hand and display transforms are baked offline as matrix columns.
struct ObjectAtlas {
    // One conservative local box per shared geometry, never per entity.
    // Retain the origin just as the uncached vertex path does.
    struct Bounds {
        int16_t x0=0,y0=0,z0=0,x1=0,y1=0,z1=0;
        void include(const BlockAtlas::Vertex& p) {
            x0=std::min(x0,p.x); y0=std::min(y0,p.y); z0=std::min(z0,p.z);
            x1=std::max(x1,p.x); y1=std::max(y1,p.y); z1=std::max(z1,p.z);
        }
    };
    struct Pose { float v[12]; };
    struct Profile { Pose context[9]; };
    static_assert(sizeof(Profile)==432);
    const BlockAtlas* geometry=nullptr;
    const uint32_t* poses=nullptr;
    const Profile* profiles=nullptr;
    const Bounds* bounds=nullptr;
    const Pose* pose(uint16_t record,unsigned context) const {
        if (!geometry || !record || record>=geometry->count || context>=9) return nullptr;
        return &profiles[poses[record-1]].context[context];
    }
};
inline ObjectAtlas preview_objects{};
inline const BlockAtlas::State* block_model(uint16_t id) {
    return preview_blocks ? preview_blocks->find(id) : nullptr;
}

// Flat representations (e.g. carried blocks) borrow the requested face. A
// non-culling face is also legal, including on thin multipart decorations.
inline const uint16_t* block_sprite(uint16_t state, int direction=6) {
    const auto* s=block_model(state);
    if (!s || !s->count) return nullptr;
    const auto& a=*preview_blocks;
    const BlockAtlas::Quad* best=nullptr;
    unsigned best_score=0;
    for (unsigned i=0;i<s->count;++i) {
        const auto& m=a.models[a.refs[s->first+i]];
        for (unsigned j=0;j<m.count;++j) {
            const auto& q=a.faces[m.first()+j];
            if (q.cull==direction && q.cull) return a.tiles[q.tile].pixels;
            const auto& p=q.p[0];
            const auto& t=q.p[2];
            const unsigned score=1+unsigned(std::abs(t.u-p.u))*unsigned(std::abs(t.v-p.v));
            if (score>best_score) { best_score=score; best=&q; }
        }
    }
    return best ? a.tiles[best->tile].pixels : nullptr;
}
} // namespace mc
