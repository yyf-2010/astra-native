#pragma once

#include "fauna.hpp"
#ifdef ASTRA_RENDER_SCALE
#include "entity_layer.hpp"
#endif
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace mc {
struct MobVariant {
    uint16_t type=0, profession=0, level=0, variant=0;
};

namespace mob_variants {
// Stable *local* IDs. The order of entries sent by a server is not static.
// Keep the names in sync with tools/mob_variants.py, tested across languages.
inline constexpr std::string_view cats[] = {
    "all_black","black","british_shorthair","calico","jellie","persian",
    "ragdoll","red","siamese","tabby","white"
};
inline constexpr std::string_view wolves[] = {
    "ashen","black","chestnut","pale","rusty","snowy","spotted","striped","woods"
};
inline constexpr std::string_view climates[] = {"cold","temperate","warm"};
inline constexpr std::string_view nautilus[] = {"temperate","warm"};
inline constexpr std::string_view paintings[] = {
    "alban","aztec","aztec2","backyard","baroque","bomb","bouquet","burning_skull",
    "bust","cavebird","changing","cotan","courbet","creebet","dennis","donkey_kong",
    "earth","endboss","fern","fighters","finding","fire","graham","humble","kebab",
    "lowmist","match","meditative","orb","owlemons","passage","pigscene","plant",
    "pointer","pond","pool","prairie_ride","sea","skeleton","skull_and_roses","stage",
    "sunflowers","sunset","tides","unpacked","void","wanderer","wasteland","water",
    "wind","wither"
};
static_assert(sizeof(paintings)/sizeof(paintings[0])==51);

template<size_t N>
constexpr uint16_t named(const std::string_view (&keys)[N], std::string_view name) {
    for (size_t i=0;i<N;++i)
        if (keys[i]==name) return uint16_t(i+1);
    return 0;
}
} // namespace mob_variants

// Zero means unmapped. Resolve each dynamic registry by resource name first.
inline constexpr uint16_t mob_variant_id(int entity, std::string_view resource_name) {
    constexpr std::string_view vanilla="minecraft:";
    if (resource_name.substr(0,vanilla.size())==vanilla) resource_name.remove_prefix(vanilla.size());
    switch (entity) {
    case 21: return mob_variants::named(mob_variants::cats,resource_name);
    case 148: return mob_variants::named(mob_variants::wolves,resource_name);
    case 26: case 30: case 55: case 100: return mob_variants::named(mob_variants::climates,resource_name);
    case 93: return mob_variants::named(mob_variants::paintings,resource_name);
    case 152: return mob_variants::named(mob_variants::nautilus,resource_name);
    default: return 0;
    }
}

namespace mob_variants {
inline constexpr unsigned entity_count=157, bank_words=4*6*8*8, max_entries=4096;
struct Entry {
    uint16_t entity, animal;
    MobVariant meta;
    uint32_t bank;
};
static_assert(sizeof(MobVariant)==8 && sizeof(Entry)==16 && offsetof(Entry,meta)==4 &&
              offsetof(Entry,bank)==12 && std::is_trivially_copyable_v<Entry>);
static_assert(offsetof(MobVariant,profession)==2 && offsetof(MobVariant,level)==4 &&
              offsetof(MobVariant,variant)==6 && max_entries<=UINT16_MAX);

constexpr uint64_t key(const MobVariant& m) {
    return (uint64_t(m.type)<<48) | (uint64_t(m.profession)<<32) |
           (uint64_t(m.level)<<16) | m.variant;
}

// Access only between preview load and release. As with the P4 skins,
// rendering workers finish synchronously before the owner drops the mapping.
struct Index {
    const unsigned char* records=nullptr;
    const uint16_t* pixels=nullptr;
    uint32_t banks=0;
    uint16_t first[entity_count+1]{};
    Entry at(unsigned i) const {
        Entry e;
        std::memcpy(&e,records+size_t(i)*sizeof(Entry),sizeof(e));
        return e;
    }
};
inline const Index* active=nullptr;

constexpr bool valid(const Entry& e) {
    if (e.entity>=entity_count || e.animal>=species_count || species(e.entity)!=e.animal)
        return false;
    const auto& m=e.meta;
    if (e.entity==139 || e.entity==153)
        return m.type<7 && m.profession<15 && m.level<=5 && !m.variant;
    if (m.type || m.profession || m.level) return false;
    const unsigned v=m.variant;
    switch (e.entity) {
    case 11: return !(v&~0x108u); // nectar and anger
    case 21: case 148: {
        const unsigned id=v&255;
        if (!id || id>(e.entity==21 ? 11u : 9u)) return false;
        return v==id || (e.entity==148 && v==(id|0x200)) || (v&0xc300)==0x4100;
    }
    case 26: case 30: case 100: return v>=1 && v<=3;
    case 28: case 70: return v<4; // oxidation or cracks
    case 32: return v==1; // charged creeper
    case 54: return !(v&~0x101u); // snow and sleeping
    case 57: case 58: return v<=1;
    case 66: return (v&255)<7 && (v>>8)<5;
    case 108: return v<=5 || v==99;
    case 111: return v<=31;
    case 22: case 38: case 41: case 61: case 67: case 91: case 110:
    case 124: case 128: case 146: return !v;
    default: return false;
    }
}

constexpr MobVariant lookup(int entity, const MobVariant& m) {
    if (entity==139 || entity==153) return {m.type,m.profession,m.level,0};
    uint16_t v=m.variant;
    if (entity==21 || entity==148) {
        // Low byte is a resolved local ID. Bit 8 = tame, bit 9 = angry.
        // Bits 10..13 store dye, bit 14 distinguishes explicit white from
        // a missing collar value (the vanilla default is red).
        const unsigned id=v&255;
        if (v&0x8000) return {0,0,0,0};
        if (v&0x100) {
            const unsigned dye=v&0x4000 ? ((v>>10)&15) : 14;
            v=uint16_t(id|0x4100|(dye<<10));
        } else v=uint16_t(id|(entity==148 ? (v&0x200) : 0));
    }
    return {0,0,0,v};
}
} // namespace mob_variants

inline const uint16_t* variant_texture(int entity, int animal, const MobVariant& meta,
                                       const uint16_t* fallback) {
    const auto* table=mob_variants::active;
    if (!table || unsigned(entity)>=mob_variants::entity_count || animal<0 ||
        animal!=species(entity)) return fallback;
    unsigned lo=table->first[entity], hi=table->first[entity+1];
    const uint64_t wanted=mob_variants::key(mob_variants::lookup(entity,meta));
    while (lo<hi) {
        const unsigned mid=lo+(hi-lo)/2;
        const auto e=table->at(mid);
        const uint64_t k=mob_variants::key(e.meta);
        if (k==wanted) {
            if (e.entity!=entity || e.animal!=animal || e.bank>=table->banks) return fallback;
            return table->pixels+size_t(e.bank)*mob_variants::bank_words;
        }
        if (k<wanted) lo=mid+1;
        else hi=mid;
    }
    return fallback;
}

#ifdef ASTRA_RENDER_SCALE
namespace mob_variants {
// Imported Java meshes have their own number and order of parts. Keep
// those records separate from the fixed four-part P4 UV banks.
inline constexpr unsigned max_layer_entries=8192, max_layer_parts=49152;
inline constexpr unsigned max_order_words=max_layer_parts;
static_assert(max_layer_parts<=UINT16_MAX);
struct Layer {
    uint32_t key;
    EntityLayer model;
};
struct Layers {
    const Layer* entries=nullptr;
    unsigned count=0;
};
inline Layers layers{};

constexpr bool pooled(unsigned entity) {
    return entity==21 || entity==66 || entity==111 || entity==136 ||
           entity==139 || entity==148 || entity==153;
}

constexpr bool valid_layer(unsigned entity, unsigned variant) {
    if (variant>UINT16_MAX) return false;
    switch (entity) {
    case 7: case 98: return variant<5;
    case 11: case 21: case 26: case 28: case 30: case 54: case 57: case 58:
    case 66: case 70: case 100: case 108: case 111: case 148:
        return valid({uint16_t(entity),uint16_t(species(int(entity))),{0,0,0,uint16_t(variant)},0});
    case 32: return variant<=1;
    case 55: return variant>=1 && variant<=3;
    case 78: case 134: return variant<4;
    case 86: case 88: case 121: case 129: case 138: case 145: return variant==1;
    case 93: return variant>=1 && variant<=51;
    case 96: return variant<=6;
    case 107: case 152: return variant==1 || variant==2;
    case 112: return variant>=1 && variant<=16;
    case 136: return variant<4096 && ((variant>>1)&7)<6;
    case 139: case 153: return variant<7*15*6;
    default: return false;
    }
}
} // namespace mob_variants

inline EntityLayer variant_layer(int entity, const MobVariant& meta, const EntityLayer& fallback) {
    const auto table=mob_variants::layers;
    if (!table.count || unsigned(entity)>=mob_variants::entity_count) return fallback;
    unsigned variant=mob_variants::lookup(entity,meta).variant;
    if (entity==139 || entity==153) {
        if (meta.type>=7 || meta.profession>=15 || meta.level>5) return fallback;
        variant=(unsigned(meta.type)*15+meta.profession)*6+meta.level;
    } else if (entity==96) {
        // Brown and weak pandas require both genes to match.
        const unsigned main=variant&255, hidden=variant>>8;
        if (main>6 || hidden>6) return fallback;
        variant=((main==4 || main==5) && hidden!=main) ? 0 : main;
    }
    if (!mob_variants::valid_layer(unsigned(entity),variant)) return fallback;
    const unsigned key=(unsigned(entity)<<16)|variant;
    unsigned lo=0, hi=table.count;
    while (lo<hi) {
        const unsigned mid=lo+(hi-lo)/2;
        const auto& layer=table.entries[mid];
        if (layer.key==key) return layer.model;
        if (layer.key<key) lo=mid+1;
        else hi=mid;
    }
    return fallback;
}
#endif
} // namespace mc
