#include "entities.hpp"
#include "blocks.hpp"
#include "fauna.hpp"
#include "configuration_data.hpp"
#include "inventory.hpp"
#include "renderer.hpp"
#include "raster.hpp"
#include "entity_layer.hpp"
#include "item_preview.hpp"
#include "preview_gear.hpp"
#include "block_atlas.hpp"
#include "block_decorations.hpp"
#include "block_motion.hpp"
#include "wire.hpp"
#include "world.hpp"

#include <algorithm>
#include <bit>
#include <bitset>
#include <cmath>
#include <cstring>
#include <optional>
#include <variant>

namespace mc {
#include "entity_variants.inc"

// Retain only the values needed to resolve a texture. In particular, there
// are no pointers into a packet, a slot, or a transient preview mapping.
struct EntityVisual {
    struct Icon {
        uint64_t icon_model=0, icon_option=0;
        float icon_value=0;
        uint16_t id=0;
        bool icon_number=false;
    };
    struct Quaternion { float x=0, y=0, z=0, w=1; };
    struct Display {
        raster::Vec translation{}, scale{1,1,1};
        Quaternion left{}, right{};
        float view_range=1;
        uint8_t billboard=0, context=0;
    };
    struct Worn {
        uint64_t model=0;
        uint32_t dye=0;
        uint16_t id=0;
    };
    struct Gear {
        Icon hand[2], head;
        Worn worn[4]{}; // wire slots 2..5, feet through head
        raster::Vec arm[2]{}, leg[2]{}, head_pose{}, body_pose{};
        bool small=false, left_handed=false, show_arms=false, hide_base=false;
    };
    Icon item;
    bool stack_known=false;
    uint8_t facing=3, rotation=0;
    int cart_offset=6;
    int hook_owner=-1;
    std::variant<std::monostate,Display,Gear> pose;
    template<class T> T& ensure() {
        if (auto* current=std::get_if<T>(&pose)) return *current;
        return pose.emplace<T>();
    }
};

Entities::Entities() = default;
Entities::~Entities() = default;

namespace {

thread_local bool preview_swim_static=false;

constexpr int width = Renderer::width, height = Renderer::height;
static_assert(width % 16 == 0, "cross-worker depth mask alignment");
constexpr float focal = Renderer::focal;
constexpr float near_clip = Renderer::near_clip, far_clip = Renderer::far_clip;
constexpr float radians = 0.01745329251994329577f;

// Protocol 774 dimensions and baby metadata from 1.21.11/entities.json,
// indexed by minecraft:entity_type protocol_id in the official registries.
// Geometry and interaction classes here are local approximations. Preserve
// zero-sized, display and effect records without inventing visible markers.
enum Style : uint8_t { Hidden, Object, Vehicle, Actor, Growing };
constexpr int egg_type = 39, drop_type = 71, egg_item = 1031;
constexpr bool swimming_pose(int kind,uint8_t flags,uint8_t pose) {
    return (kind==155 || kind==83) && (pose==3 || (!pose && (flags&16)));
}
constexpr bool flying_item(int type) { return type == egg_type || type == drop_type; }
constexpr float sprite_size(int type) {
    switch (type) {
    case 37: return 2.f;  // dragon fireball
    case 49: return .3f;  // experience orb
    case 156: return .5f; // fishing bobber
    default: return 0.f;
    }
}
constexpr float sprite_lift(int type) { return type==156 ? 0.f : sprite_size(type)*.25f; }
constexpr bool shaft(int type) { return type==6 || type==123 || type==135; }
constexpr bool frame_type(int kind) { return kind==60 || kind==73; }
constexpr bool hanging(int kind) { return frame_type(kind) || kind==93; }
uint8_t hanging_face(int data,float yaw,float pitch) {
    if (data>0 && data<6) return uint8_t(data);
    // The direction can be omitted until the first synchronized update.
    if (std::abs(pitch)>45) return pitch>0 ? 0 : 1;
    constexpr uint8_t directions[]={3,4,2,5};
    return directions[unsigned(std::lround(yaw/90.f))&3];
}
constexpr bool display_type(int kind) { return kind==15 || kind==72; }
constexpr bool decoration(int kind) { return kind==5 || display_type(kind) || kind==131; }
constexpr unsigned max_mount_depth=32;
constexpr bool minecart(int kind) {
    return kind==25 || kind==29 || kind==56 || kind==65 || kind==85 || kind==122 || kind==133;
}
constexpr int item_key(int kind) {
    switch (kind) {
    case 39: case 44: case 48: case 50: case 52: case 53: case 71:
    case 92: case 105: case 106: case 118: case 120: return 8;
    case 60: case 73: return 9;
    case 72: return 23;
    default: return -1;
    }
}
// The common projectile defaults may be omitted from metadata entirely.
constexpr uint16_t projectile_item(int kind) {
    switch (kind) {
    case 39: return egg_item;
    case 44: return 1115; // ender pearl
    case 48: return 1217; // experience bottle
    case 50: return 1128; // eye of ender
    case 52: case 118: return 1218; // fire charge
    case 53: return 1242; // firework rocket
    case 105: return 1291;
    case 106: return 1294;
    case 120: return 1016;
    default: return 0;
    }
}
using VisualUpdate=std::optional<EntityVisual>;
EntityVisual& edit(VisualUpdate& pending) {
    return pending ? *pending : pending.emplace();
}
const EntityVisual& visuals(const EntityVisual* art) {
    static const EntityVisual defaults{};
    return art ? *art : defaults;
}
EntityVisual::Icon object_item(int kind,const EntityVisual& art) {
    auto icon=art.item;
    if (!art.stack_known) icon.id=projectile_item(kind);
    return icon;
}
constexpr int max_block_state=29670;
constexpr uint16_t tnt_state=2141;
constexpr ItemTile egg_fallback = []{
    ItemTile tile{};
    for (int y=0; y<8; ++y)
        for (int x=0; x<8; ++x) {
            const int dx=2*x-7, dy=2*y-7, radius=2*dx*dx+dy*dy;
            if (radius <= 51) tile.texels[y*8+x] = radius > 33 ? 0xb5ad : 0xef3b;
        }
    return tile;
}();
struct Model {
    uint16_t width, height;  // 1/2000 of a block
    Style style;
};
constexpr Model model(double w, double h, Style s) {
    return {uint16_t(w * 2000 + 0.5), uint16_t(h * 2000 + 0.5), s};
}
constexpr Model models[] = {
    model(1.375, 0.5625, Vehicle),  // 0 acacia_boat
    model(1.375, 0.5625, Vehicle),  // 1 acacia_chest_boat
    model(0.35, 0.6, Actor),        // 2 allay
    model(6, 0.5, Hidden),          // 3 area_effect_cloud
    model(0.7, 0.65, Growing),      // 4 armadillo
    model(0.5, 1.975, Actor),       // 5 armor_stand
    model(0.5, 0.5, Object),        // 6 arrow
    model(0.75, 0.42, Growing),     // 7 axolotl
    model(1.375, 0.5625, Vehicle),  // 8 bamboo_chest_raft
    model(1.375, 0.5625, Vehicle),  // 9 bamboo_raft
    model(0.5, 0.9, Actor),         // 10 bat
    model(0.7, 0.6, Growing),       // 11 bee
    model(1.375, 0.5625, Vehicle),  // 12 birch_boat
    model(1.375, 0.5625, Vehicle),  // 13 birch_chest_boat
    model(0.6, 1.8, Actor),         // 14 blaze
    model(0, 0, Hidden),            // 15 block_display
    model(0.6, 1.99, Actor),        // 16 bogged
    model(0.6, 1.77, Actor),        // 17 breeze
    model(0.3125, 0.3125, Object),  // 18 breeze_wind_charge
    model(1.7, 2.375, Growing),     // 19 camel
    model(1.7, 2.375, Growing),     // 20 camel_husk
    model(0.6, 0.7, Growing),       // 21 cat
    model(0.7, 0.5, Actor),         // 22 cave_spider
    model(1.375, 0.5625, Vehicle),  // 23 cherry_boat
    model(1.375, 0.5625, Vehicle),  // 24 cherry_chest_boat
    model(0.98, 0.7, Vehicle),      // 25 chest_minecart
    model(0.4, 0.7, Growing),       // 26 chicken
    model(0.5, 0.3, Actor),         // 27 cod
    model(0.49, 0.98, Actor),       // 28 copper_golem
    model(0.98, 0.7, Vehicle),      // 29 command_block_minecart
    model(0.9, 1.4, Growing),       // 30 cow
    model(0.9, 2.7, Actor),         // 31 creaking
    model(0.6, 1.7, Actor),         // 32 creeper
    model(1.375, 0.5625, Vehicle),  // 33 dark_oak_boat
    model(1.375, 0.5625, Vehicle),  // 34 dark_oak_chest_boat
    model(0.9, 0.6, Growing),       // 35 dolphin
    model(1.3964844, 1.5, Growing), // 36 donkey
    model(1, 1, Object),            // 37 dragon_fireball
    model(0.6, 1.95, Growing),      // 38 drowned
    model(0.25, 0.25, Object),      // 39 egg
    model(1.9975, 1.9975, Actor),   // 40 elder_guardian
    model(0.6, 2.9, Actor),         // 41 enderman
    model(0.4, 0.3, Actor),         // 42 endermite
    model(16, 8, Actor),            // 43 ender_dragon
    model(0.25, 0.25, Object),      // 44 ender_pearl
    model(2, 2, Vehicle),           // 45 end_crystal
    model(0.6, 1.95, Actor),        // 46 evoker
    model(0.5, 0.8, Object),        // 47 evoker_fangs
    model(0.25, 0.25, Object),      // 48 experience_bottle
    model(0.5, 0.5, Object),        // 49 experience_orb
    model(0.25, 0.25, Object),      // 50 eye_of_ender
    model(0.98, 0.98, Object),      // 51 falling_block
    model(1, 1, Object),            // 52 fireball
    model(0.25, 0.25, Object),      // 53 firework_rocket
    model(0.6, 0.7, Growing),       // 54 fox
    model(0.5, 0.5, Growing),       // 55 frog
    model(0.98, 0.7, Vehicle),      // 56 furnace_minecart
    model(4, 4, Actor),             // 57 ghast
    model(4, 4, Growing),           // 58 happy_ghast
    model(3.6, 12, Actor),          // 59 giant
    model(0.5, 0.5, Vehicle),       // 60 glow_item_frame
    model(0.8, 0.8, Growing),       // 61 glow_squid
    model(0.9, 1.3, Growing),       // 62 goat
    model(0.85, 0.85, Actor),       // 63 guardian
    model(1.3964844, 1.4, Growing), // 64 hoglin
    model(0.98, 0.7, Vehicle),      // 65 hopper_minecart
    model(1.3964844, 1.6, Growing), // 66 horse
    model(0.6, 1.95, Growing),      // 67 husk
    model(0.6, 1.95, Actor),        // 68 illusioner
    model(0, 0, Hidden),            // 69 interaction
    model(1.4, 2.7, Actor),         // 70 iron_golem
    model(0.25, 0.25, Object),      // 71 item
    model(0, 0, Hidden),            // 72 item_display
    model(0.5, 0.5, Vehicle),       // 73 item_frame
    model(1.375, 0.5625, Vehicle),  // 74 jungle_boat
    model(1.375, 0.5625, Vehicle),  // 75 jungle_chest_boat
    model(0.375, 0.5, Vehicle),     // 76 leash_knot
    model(0, 0, Hidden),            // 77 lightning_bolt
    model(0.9, 1.87, Growing),      // 78 llama
    model(0.25, 0.25, Object),      // 79 llama_spit
    model(0.52, 0.52, Actor),       // 80 magma_cube
    model(1.375, 0.5625, Vehicle),  // 81 mangrove_boat
    model(1.375, 0.5625, Vehicle),  // 82 mangrove_chest_boat
    model(0.6, 1.8, Actor),         // 83 mannequin
    model(0, 0, Hidden),            // 84 marker
    model(0.98, 0.7, Vehicle),      // 85 minecart
    model(0.9, 1.4, Growing),       // 86 mooshroom
    model(1.3964844, 1.6, Growing), // 87 mule
    model(0.875, 0.95, Growing),    // 88 nautilus
    model(1.375, 0.5625, Vehicle),  // 89 oak_boat
    model(1.375, 0.5625, Vehicle),  // 90 oak_chest_boat
    model(0.6, 0.7, Growing),       // 91 ocelot
    model(0.25, 0.25, Object),      // 92 ominous_item_spawner
    model(0.5, 0.5, Vehicle),       // 93 painting
    model(1.375, 0.5625, Vehicle),  // 94 pale_oak_boat
    model(1.375, 0.5625, Vehicle),  // 95 pale_oak_chest_boat
    model(1.3, 1.25, Growing),      // 96 panda
    model(0.6, 1.99, Actor),        // 97 parched
    model(0.5, 0.9, Growing),       // 98 parrot
    model(0.9, 0.5, Actor),         // 99 phantom
    model(0.9, 0.9, Growing),       // 100 pig
    model(0.6, 1.95, Growing),      // 101 piglin
    model(0.6, 1.95, Actor),        // 102 piglin_brute
    model(0.6, 1.95, Actor),        // 103 pillager
    model(1.4, 1.4, Growing),       // 104 polar_bear
    model(0.25, 0.25, Object),      // 105 splash_potion
    model(0.25, 0.25, Object),      // 106 lingering_potion
    model(0.7, 0.7, Actor),         // 107 pufferfish
    model(0.4, 0.5, Growing),       // 108 rabbit
    model(1.95, 2.2, Actor),        // 109 ravager
    model(0.7, 0.4, Actor),         // 110 salmon
    model(0.9, 1.3, Growing),       // 111 sheep
    model(1, 1, Actor),             // 112 shulker
    model(0.3125, 0.3125, Object),  // 113 shulker_bullet
    model(0.4, 0.3, Actor),         // 114 silverfish
    model(0.6, 1.99, Actor),        // 115 skeleton
    model(1.3964844, 1.6, Growing), // 116 skeleton_horse
    model(0.52, 0.52, Actor),       // 117 slime
    model(0.3125, 0.3125, Object),  // 118 small_fireball
    model(1.9, 1.75, Growing),      // 119 sniffer
    model(0.25, 0.25, Object),      // 120 snowball
    model(0.7, 1.9, Actor),         // 121 snow_golem
    model(0.98, 0.7, Vehicle),      // 122 spawner_minecart
    model(0.5, 0.5, Object),        // 123 spectral_arrow
    model(1.4, 0.9, Actor),         // 124 spider
    model(1.375, 0.5625, Vehicle),  // 125 spruce_boat
    model(1.375, 0.5625, Vehicle),  // 126 spruce_chest_boat
    model(0.8, 0.8, Growing),       // 127 squid
    model(0.6, 1.99, Actor),        // 128 stray
    model(0.9, 1.7, Growing),       // 129 strider
    model(0.4, 0.3, Actor),         // 130 tadpole
    model(0, 0, Hidden),            // 131 text_display
    model(0.98, 0.98, Object),      // 132 tnt
    model(0.98, 0.7, Vehicle),      // 133 tnt_minecart
    model(0.9, 1.87, Growing),      // 134 trader_llama
    model(0.5, 0.5, Object),        // 135 trident
    model(0.5, 0.4, Actor),         // 136 tropical_fish
    model(1.2, 0.4, Growing),       // 137 turtle
    model(0.4, 0.8, Actor),         // 138 vex
    model(0.6, 1.95, Growing),      // 139 villager
    model(0.6, 1.95, Actor),        // 140 vindicator
    model(0.6, 1.95, Growing),      // 141 wandering_trader
    model(0.9, 2.9, Actor),         // 142 warden
    model(0.3125, 0.3125, Object),  // 143 wind_charge
    model(0.6, 1.95, Actor),        // 144 witch
    model(0.9, 3.5, Actor),         // 145 wither
    model(0.7, 2.4, Actor),         // 146 wither_skeleton
    model(0.3125, 0.3125, Object),  // 147 wither_skull
    model(0.6, 0.85, Growing),      // 148 wolf
    model(1.3964844, 1.4, Growing), // 149 zoglin
    model(0.6, 1.95, Growing),      // 150 zombie
    model(1.3964844, 1.6, Growing), // 151 zombie_horse
    model(0.875, 0.95, Growing),    // 152 zombie_nautilus
    model(0.6, 1.95, Growing),      // 153 zombie_villager
    model(0.6, 1.95, Growing),      // 154 zombified_piglin
    model(0.6, 1.8, Actor),         // 155 player
    model(0.25, 0.25, Object),      // 156 fishing_bobber
};
constexpr int model_count = sizeof(models) / sizeof(models[0]);
static_assert(model_count == 157, "incomplete entity type table");

bool position_ok(double x, double y, double z) {
    // Keep conversion and projection bounded even for adversarial doubles.
    constexpr double bound = 33554432.0;
    return std::abs(x) <= bound && std::abs(y) <= bound && std::abs(z) <= bound;
}

float wrap(float angle) {
    return std::abs(angle) < 360.0f ? angle : std::fmod(angle, 360.0f);
}

// Big-endian primitives plus Java's variable-length encodings. All reads
// are local to the supplied decoded packet. No borrowed span survives ingest.
struct Cursor {
    const uint8_t* p;
    size_t n;

    bool skip(size_t length) {
        if (length > n) return false;
        p += length;
        n -= length;
        return true;
    }
    bool byte(uint8_t& out) {
        if (!n) return false;
        out = *p++;
        --n;
        return true;
    }
    bool boolean(uint8_t& out) { return byte(out) && out <= 1; }
    bool var(int32_t& out) {
        VarInt value;
        uint8_t b;
        while (byte(b)) {
            const Result status = value.push(b);
            if (status == Result::invalid) return false;
            if (status == Result::ready) {
                out = value.value();
                return true;
            }
        }
        return false;
    }
    bool natural(int32_t& out) { return var(out) && out >= 0; }
    bool u32(uint32_t& out) {
        if (n < 4) return false;
        out = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
              (uint32_t(p[2]) << 8) | p[3];
        return skip(4);
    }
    bool real(float& out) {
        uint32_t bits;
        if (!u32(bits)) return false;
        std::memcpy(&out, &bits, sizeof(out));
        return std::isfinite(out);
    }
    bool real(double& out) {
        uint32_t hi, lo;
        if (!u32(hi) || !u32(lo)) return false;
        const uint64_t bits = (uint64_t(hi) << 32) | lo;
        std::memcpy(&out, &bits, sizeof(out));
        return std::isfinite(out);
    }
    bool angle(float& out) {
        uint8_t b;
        if (!byte(b)) return false;
        out = (b < 128 ? int(b) : int(b) - 256) * (360.0f / 256.0f);
        return true;
    }
    bool delta(double& pos) {
        if (n < 2) return false;
        const int raw = p[0] * 256 + p[1];
        const int d = raw < 32768 ? raw : raw - 65536;
        // The delta codec rounds the previous base with floor(x + 0.5).
        // A zero component preserves the exact previous coordinate.
        if (d) pos = (std::floor(pos * 4096.0 + 0.5) + d) / 4096.0;
        return skip(2);
    }
    bool velocity(float* values = nullptr) {
        uint8_t first, second;
        if (!byte(first)) return false;
        if (!first) return true;
        uint32_t upper;
        if (!byte(second) || !u32(upper)) return false;
        int32_t high = 0;
        if ((first & 4) && (!var(high) || !high)) return false;
        if (!high && !(first & 3)) return false;
        if (values) {
            const uint64_t packed = (uint64_t(upper) << 16) | (uint64_t(second) << 8) | first;
            const float scale = float(uint32_t(high)) * 4 + (first & 3);
            for (unsigned i=0; i<3; ++i) {
                const auto q = std::min((packed >> (3+i*15)) & 32767u, uint64_t(32766));
                values[i] = std::clamp((float(q)*(1.f/16383.f)-1)*scale, -2.f, 2.f);
            }
        }
        return true;
    }
    bool string() {
        int32_t size;
        return natural(size) && skip(size_t(size));
    }
    bool optional_string() {
        uint8_t present;
        return boolean(present) && (!present || string());
    }
    bool nbt() {
        uint8_t tag;
        if (!byte(tag)) return false;
        ConfigurationSummary summary;
        config_detail::Scanner scanner{p, n, 0, summary};
        scanner.limits = {32768, 1024, 12};
        return scanner.payload(tag, 0) && skip(scanner.offset);
    }
    bool optional_nbt() {
        uint8_t present;
        return boolean(present) && (!present || nbt());
    }
    bool painting(uint16_t& variant,const EntityVariantIds& ids) {
        int32_t holder;
        if (!natural(holder)) return false;
        if (holder) {
            variant=ids.lookup(93,holder-1);
            return true;
        }
        uint32_t w,h;
        int32_t length;
        if (!u32(w) || !u32(h) || !w || !h || w>INT32_MAX || h>INT32_MAX ||
            !natural(length) || size_t(length)>n) return false;
        const std::string_view asset(reinterpret_cast<const char*>(p),size_t(length));
        variant=mob_variant_id(93,asset);
        return skip(length) && optional_nbt() && optional_nbt();
    }
    bool slot(EntityVisual::Icon* out=nullptr,EntityVisual::Worn* worn=nullptr) {
        Inventory::Slot item;
        size_t used = 0;
        if (Inventory::read_slot(p,n,item,used) != Inventory::Status::applied || !used || !skip(used))
            return false;
        if (out) {
            if (unsigned(item.id)>=item_texture_count) return false;
            *out={item.icon_model,item.icon_option,item.icon_value,uint16_t(item.id),item.icon_number};
            if (worn) *worn={item.equipment_model,item.equipment_dye,uint16_t(item.id)};
        }
        return true;
    }
    bool particle() {
        int32_t type, value;
        float f;
        if (!natural(type) || type > 114) return false;
        switch (type) {
        case 1: case 2: case 29: case 103: case 109: case 113:
            return natural(value);
        case 8: case 38: return real(f);
        case 14: case 16: case 46: return skip(4) && real(f);
        case 15: return skip(8) && real(f);
        case 21: case 36: case 42: return skip(4);
        case 47: return slot();
        case 48:
            if (!natural(value) || value > 1) return false;
            if (value ? !(natural(value) && real(f)) : !skip(8)) return false;
            return natural(value);
        case 49: {
            double d;
            return real(d) && real(d) && real(d) && skip(4) && natural(value);
        }
        default: return true;  // Other protocol 774 particles have no payload.
        }
    }
    bool profile(uint64_t* cached_skin=nullptr) {
        int32_t type, count;
        uint8_t present=1;
        if (!natural(type) || type > 1) return false;
        if (!type && (!optional_string() || !boolean(present))) return false;
        if (cached_skin) *cached_skin=0;
        if (present) {
            if (n<16) return false;
            // Reuse only the same in-process lookup key as player spawns.
            // No profile strings, skin requests or borrowed references.
            if (cached_skin) *cached_skin=skin_key(p);
            skip(16);
        }
        if (type && !string()) return false;
        if (!natural(count) || count > 64) return false;
        while (count--) {
            if (!string() || !string() || !optional_string()) return false;
        }
        return optional_string() && optional_string() && optional_string() &&
               boolean(present) && (!present || (natural(type) && type <= 1));
    }

    bool equipment(uint8_t kind,VisualUpdate& art) {
        unsigned seen=0;
        uint8_t b;
        do {
            if (!byte(b)) return false;
            const unsigned part=b&127;
            if (part>=8 || (seen&(1u<<part))) return false;
            seen|=1u<<part;
            EntityVisual::Icon item;
            EntityVisual::Worn worn;
            if (!slot(&item,&worn)) return false;
            if (models[kind].style>=Actor && part<=5 && (item.id || art)) {
                auto& gear=edit(art).ensure<EntityVisual::Gear>();
                if (part<=1) gear.hand[part]=item;
                else gear.worn[part-2]=worn;
                if (part==5) gear.head=item;
            }
        } while (b&128);
        return true;
    }
    bool vector(raster::Vec& v) { return real(v.x) && real(v.y) && real(v.z); }
    bool rotation(EntityVisual::Quaternion& q) {
        if (!real(q.x) || !real(q.y) || !real(q.z) || !real(q.w)) return false;
        const double n=double(q.x)*q.x+double(q.y)*q.y+double(q.z)*q.z+double(q.w)*q.w;
        if (n<1e-12) return false;
        const float scale=float(1/std::sqrt(n));
        q.x*=scale; q.y*=scale; q.z*=scale; q.w*=scale;
        return true;
    }

    // Consume all serializers structurally so later flags remain aligned.
    bool metadata_value(int32_t type, int32_t& value, float& f) {
        uint8_t b = 0;
        switch (type) {
        case 0:
        case 8:
            if (!byte(b) || (type == 8 && b > 1)) return false;
            value = b;
            return true;
        case 1: return var(value);
        case 2: // For anger end times only presence of a positive tick matters.
            for (int i = 0; i < 10; ++i) {
                if (!byte(b) || (i == 9 && b > 1)) return false;
                if (b&127) value=i==9 ? 0 : 1;
                if (!(b & 128)) return true;
            }
            return false;
        case 3: return real(f);
        case 4: return string();
        case 5: return nbt();
        case 6: return optional_nbt();
        case 7: return slot();
        case 9: case 35: case 36:
            return real(f) && real(f) && real(f) && (type != 36 || real(f));
        case 10: return skip(8);
        case 11: case 13:
            return boolean(b) && (!b || skip(type == 11 ? 8 : 16));
        case 16: return particle();
        case 17:
            if (!natural(value) || value > 1024) return false;
            while (value--) if (!particle()) return false;
            return true;
        case 18: return natural(value) && natural(value) && natural(value);
        case 29: return boolean(b) && (!b || (string() && skip(8)));
        case 30:
            return natural(value) && (value != 0 ||
                   (skip(8) && string() && optional_nbt() && optional_nbt()));
        case 37: return profile();
        case 38: return natural(value) && value <= 1;
        default: return type >= 12 && type <= 34 && natural(value);
        }
    }
    template<class Entry>
    bool metadata(Entry& e, VisualUpdate& art, const EntityVariantIds& ids, uint16_t& air) {
        const auto kind=e.type;
        uint32_t seen[8]{};
        uint8_t key;
        while (byte(key)) {
            if (key == 255) return true;
            const uint32_t bit = uint32_t(1) << (key % 32);
            if (seen[key / 32] & bit) return false;
            seen[key / 32] |= bit;
            int32_t type, v = 0;
            if (!natural(type)) return false;
            if (key==item_key(kind)) {
                auto& visual=edit(art);
                if (type!=7 || !slot(&visual.item)) return false;
                visual.stack_known=true;
                continue;
            }
            if ((kind==139 && key==18) || (kind==153 && key==20)) {
                int32_t region, job, level;
                if (type!=18 || !natural(region) || !natural(job) || !natural(level) ||
                    region>UINT16_MAX || job>UINT16_MAX || level>UINT16_MAX) return false;
                e.mob={uint16_t(region),uint16_t(job),uint16_t(level),0};
                continue;
            }
            if (kind==86 && key==17 && type==4) {
                int32_t length;
                if (!natural(length) || size_t(length)>n) return false;
                e.mob.variant=length==5 && !std::memcmp(p,"brown",5);
                skip(length);
                continue;
            }
            if (kind==93 && key==9) {
                if (type!=30 || !painting(e.mob.variant,ids)) return false;
                continue;
            }
            if (kind==83 && key==17 && type==37) {
                if (!profile(&e.skin)) return false;
                continue;
            }
            if (display_type(kind) && key>=11 && key<=14) {
                auto& display=edit(art).ensure<EntityVisual::Display>();
                if (key<13) {
                    if (type!=35 || !vector(key==11 ? display.translation : display.scale)) return false;
                } else if (type!=36 || !rotation(key==13 ? display.left : display.right)) return false;
                continue;
            }
            if (kind==5 && key>=16 && key<=21 && type==9) {
                auto& gear=edit(art).ensure<EntityVisual::Gear>();
                auto& angle=key==16 ? gear.head_pose : key==17 ? gear.body_pose :
                            key<20 ? gear.arm[19-key] : gear.leg[21-key];
                if (!vector(angle)) return false;
                continue;
            }
            float f=0;
            if (!metadata_value(type,v,f)) return false;
            if (key == 0) {
                if (type != 0) return false;
                e.flags = uint8_t(v);
            } else if (key == 1) {
                if (type != 1) return false;
                air = uint16_t(std::clamp<int32_t>(v,0,300));
            } else if (key == 6) {
                if (type != 20 || v > 255) return false;
                e.pose = uint8_t(v);
            } else if (kind == 5 && key == 15 && type == 0) {
                // Armor stand small and marker bits.
                e.half_scale = (v & 16) ? 0 : (v & 1) ? 1 : 2;
                auto& gear=edit(art).ensure<EntityVisual::Gear>();
                gear.small=(v&1)!=0;
                gear.show_arms=(v&4)!=0;
                gear.hide_base=(v&8)!=0;
            } else if ((kind==83 || kind==155) && key==15 && type==38) {
                edit(art).ensure<EntityVisual::Gear>().left_handed=v==0;
            } else if (models[kind].style == Growing && type == 8 &&
                       key == (kind == 101 ? 17 : 16)) {
                e.half_scale = v ? 1 : 2;
            } else if ((kind == 80 || kind == 117) && key == 16 && type == 1) {
                e.half_scale = uint8_t(2 * std::clamp<int32_t>(v, 1, 16));
            } else if (hanging(kind) && key==8) {
                if (type!=12 || unsigned(v)>=6 || (kind==93 && v<2)) return false;
                edit(art).facing=uint8_t(v);
            } else if (frame_type(kind) && key==10) {
                if (type!=1) return false;
                edit(art).rotation=uint8_t(v&7);
            } else if (display_type(kind) && key==15) {
                if (type!=0 || v>3) return false;
                edit(art).ensure<EntityVisual::Display>().billboard=uint8_t(v);
            } else if (display_type(kind) && key==17) {
                if (type!=3) return false;
                edit(art).ensure<EntityVisual::Display>().view_range=f;
            } else if (kind==72 && key==24) {
                if (type!=0 || unsigned(v)>=9) return false;
                edit(art).ensure<EntityVisual::Display>().context=uint8_t(v);
            } else if ((kind==15 && key==23) || (kind==132 && key==9)) {
                if (type!=14 || v>max_block_state) return false;
                e.block=uint16_t(v);
            } else if ((kind==41 && key==16) || (minecart(kind) && key==11)) {
                if (type!=15 || v>max_block_state) return false;
                e.block=uint16_t(v);
            } else if (minecart(kind) && key==12 && type==1) {
                edit(art).cart_offset=std::clamp<int32_t>(v,-1024,1024);
            }
            update_variant(e.mob,ids,kind,key,type,v,f);
        }
        return false;  // Missing 0xff terminator.
    }
};

}  // namespace

bool Entities::reserve(size_t count) {
    if (count<=allocated_) return true;
    if (count>capacity) return false;
    const size_t size=std::max<size_t>(64,std::bit_ceil(count));
    std::unique_ptr<Slot[]> next(new(std::nothrow) Slot[size]);
    if (!next) return false;
    if (used_) std::move(slots_.get(),slots_.get()+used_,next.get());
    slots_=std::move(next);
    allocated_=size;
    return true;
}

// Store only the residual from the authoritative destination. This keeps
// sub-block precision at the world border and avoids extrapolating into a
// wall when the next movement packet is late. Unsigned ages survive wrap.
float Entities::Interval::remaining(uint32_t now) const {
    const uint32_t elapsed=now-start;
    return elapsed<duration ? 1.f-float(elapsed)/duration : 0.f;
}

void Entities::Interval::begin(uint32_t now) {
    const uint32_t gap=now-start;
    if (!duration || gap>300) duration=75;
    else if (gap>=25) duration=std::clamp(gap,50u,140u);
    start=now;
}

void Entities::Track::move(float x,float y,float z,uint32_t now) {
    if (x==0 && y==0 && z==0) return;
    if (x*x+y*y+z*z>6.25f) {
        position={}; // A large correction must not leave a moving ghost.
        return;
    }
    const float carry=position.remaining(now);
    dx=x+dx*carry;
    dy=y+dy*carry;
    dz=z+dz*carry;
    position.begin(now);
}

void Entities::Track::turn(const Entry& old,const Entry& next,uint32_t now) {
    if (old.swim!=next.swim) {
        swim=old.swim-next.swim+swim*swimming.remaining(now);
        swimming={now,150};
    }
    if (old.yaw!=next.yaw || old.pitch!=next.pitch) {
        const float carry=rotation.remaining(now);
        yaw=std::remainder(old.yaw-next.yaw+yaw*carry,360.f);
        pitch=std::remainder(old.pitch-next.pitch+pitch*carry,360.f);
        rotation.begin(now);
    }
    if (old.head_yaw!=next.head_yaw) {
        head_yaw=std::remainder(old.head_yaw-next.head_yaw+head_yaw*head.remaining(now),360.f);
        head.begin(now);
    }
}

void Entities::Track::sample(Entry& out,uint32_t now) const {
    // A quiet open console polls at 1 Hz. Keep the hint for at least
    // one poll so a moving player can wake it without mouse input.
    auto recent=[&](const Interval& t) { return t.duration && now-t.start<1250; };
    out.recent_motion=recent(position) || recent(rotation) || recent(head) || recent(swimming);
    if (const float t=position.remaining(now)) {
        out.x+=dx*t;
        out.y+=dy*t;
        out.z+=dz*t;
    }
    if (const float t=rotation.remaining(now)) {
        out.yaw+=yaw*t;
        out.pitch+=pitch*t;
    }
    if (const float t=head.remaining(now)) out.head_yaw+=head_yaw*t;
    if (const float t=swimming.remaining(now)) out.swim+=swim*t;
}

bool Entities::capture(Entities& frame,uint32_t ms) {
    if (&frame==this || !frame.reserve(used_)) return false;
    // The high-cost raster pass runs after releasing the entity lock.
    // Keep art alive for exactly this frame, independent of ID recycling.
    if (!tracks_.p) tracks_.create();
    for (size_t i=0;i<used_;++i) {
        frame.slots_[i]=slots_[i];
        if (tracks_.p) tracks_->items[i].sample(frame.slots_[i].actor,ms);
    }
    for (size_t i=used_;i<frame.used_;++i) frame.slots_[i].art.reset();
    frame.used_=used_;
    frame.mounted_=mounted_;
    frame.self_=self_;
    frame.self_visual_=self_visual_;
    frame.self_flags_=self_flags_;
    frame.self_air_=self_air_;
    std::copy_n(heads_,buckets,frame.heads_);
    std::copy_n(impacts_,std::size(impacts_),frame.impacts_);
    frame.crosshair_.depth=0;
    return true;
}

void Entities::reset(int self_id, const EntityVariantIds& variants) {
    tracks_.reset();
    attachment_counts_={};
    if (scratch_.p) scratch_->local_swim=-1;
    slots_.reset();
    allocated_=0;
    self_visual_.reset();
    self_flags_=0;
    self_air_=300;
    variants_=variants;
    std::memset(heads_, 0, sizeof(heads_));
    used_ = victim_ = mounted_ = 0;
    evictions_ = 0;
    for (auto& impact : impacts_) impact.id = -1;
    impact_next_ = 0;
    self_ = self_id;
    crosshair_.depth = 0;
}

unsigned Entities::bucket(int32_t id) {
    // Fibonacci hashing, high 12 bits. No probing through deleted records.
    static_assert(buckets == 1u << 12, "entity hash width");
    return (uint32_t(id) * 0x9e3779b9u) >> 20;
}
uint16_t* Entities::link(int32_t id) {
    uint16_t* ref = &heads_[bucket(id)];
    while (*ref && slots_[*ref - 1].actor.id != id) ref = &slots_[*ref - 1].actor.next;
    return ref;
}
uint16_t Entities::reference(int32_t id) const {
    uint16_t ref=heads_[bucket(id)];
    while (ref && slots_[ref-1].actor.id!=id) ref=slots_[ref-1].actor.next;
    return ref;
}

int Entities::vehicle(size_t index) const {
    const auto* p=std::get_if<Passenger>(&slots_[index].movement);
    return p ? p->vehicle : -1;
}

void Entities::detach(size_t index) {
    auto& slot=slots_[index];
    Entry at=slot.actor;
    if (locate(index,at)) slot.movement=Passenger{at.x,at.y,at.z,-1};
    else slot.movement=ItemMotion{};
    --mounted_;
}

void Entities::unlink_mounts(int id) {
    if (!mounted_) return;
    // Release children first: their final anchor may depend on this
    // entity's own parent. Relationships use IDs, never dense slot offsets.
    for (size_t i=0;i<used_;++i) if (vehicle(i)==id) detach(i);
    const auto ref=reference(id);
    if (ref && vehicle(ref-1)>=0) --mounted_;
}

bool Entities::passengers(int id,const uint8_t* data,size_t n) {
    // 774 Set Passengers replaces the complete list, including an empty
    // one. Consume and validate the whole packet before detaching anyone.
    Cursor r{data,n};
    int32_t count,child;
    if (!r.natural(count) || size_t(count)>capacity || size_t(count)>r.n) return false;
    std::bitset<capacity> next;
    while (count--) {
        if (!r.natural(child) || child==id) return false;
        const auto ref=reference(child);
        if (!ref) continue;
        if (next[ref-1]) return false;
        next[ref-1]=true;
    }
    if (r.n) return false;
    const auto host=reference(id);
    if (!host && id!=self_) return true;
    // A display can itself carry a display. Reject a new edge to an
    // ancestor; bounded traversal also protects draw from hostile chains.
    unsigned depth=0;
    for (auto cursor=next.any() ? host : uint16_t(0);cursor;) {
        if (next[cursor-1] || ++depth>max_mount_depth) return false;
        const int parent=vehicle(cursor-1);
        cursor=parent<0 ? 0 : reference(parent);
    }
    const bool supported=!host || decoration(slots_[host-1].actor.type) ||
                         models[slots_[host-1].actor.type].style>=Actor;
    for (size_t i=0;i<used_;++i) {
        auto& slot=slots_[i];
        if (!decoration(slot.actor.type)) continue;
        const int prior=vehicle(i);
        if (supported && next[i]) {
            if (prior==id) continue;
            if (prior<0) ++mounted_;
            slot.movement=Passenger{0,0,0,id};
            if (tracks_.p) tracks_->items[i].position={};
        } else if (prior==id || (next[i] && prior>=0)) detach(i);
    }
    crosshair_.depth=0;
    return true;
}

void Entities::erase(int32_t id) {
    uint16_t* ref = link(id);
    if (!*ref) return;
    unlink_mounts(id);
    const uint16_t index = *ref;
    *ref = slots_[index - 1].actor.next;
    if (index != used_) {
        // Unlink first, then repair the moved tail's inbound reference. This
        // also works when both IDs collide or were adjacent in the chain.
        Entry& last = slots_[used_ - 1].actor;
        *link(last.id) = index;
        slots_[index - 1]=std::move(slots_[used_ - 1]);
        if (tracks_.p) tracks_->items[index-1]=tracks_->items[used_-1];
    }
    slots_[used_ - 1]={};
    --used_;
    crosshair_.depth = 0;
}

void Entities::scale(int id,float value) {
    const auto ref=reference(id);
    if (!ref || !std::isfinite(value)) return;
    auto& e=slots_[ref-1].actor;
    if (models[e.type].style<Actor) return;
    e.model_scale=std::clamp(value,1.f/16,16.f);
    crosshair_.depth=0;
}

void Entities::hurt(int id, uint32_t ms) {
    if (id < 0 || !*link(id)) return;
    for (auto& event : impacts_) {
        if (event.id == id) {
            event.ms = ms;
            return;
        }
    }
    impacts_[impact_next_++ % 16] = {id,ms};
}

#ifdef ESP_PLATFORM
[[gnu::optimize("Os")]]
#endif
bool Entities::ingest(const uint8_t* data, size_t n, uint16_t* drop,uint32_t ms) {
    if (drop) *drop = 0;
    if (!data || !n || n > 65536) return false;
    Cursor r{data, n};
    int32_t packet, id;
    if (!r.var(packet) || !handles(packet)) return false;
    if (packet == 0x4b) {
        int32_t count;
        if (!r.natural(count) || size_t(count) > r.n) return false;
        Cursor ids = r;
        for (int32_t i = 0; i < count; ++i) if (!r.natural(id)) return false;
        if (r.n) return false;
        // Only the validated second pass touches the table. No temporary list.
        while (count--) {
            if (!ids.natural(id)) return false;
            erase(id);
        }
        return true;
    }

    if (!r.natural(id)) return false;
    if (packet==0x69) return passengers(id,r.p,r.n);
    uint16_t* ref = link(id);
    // Decode into a copy so truncation, trailing bytes or bad fields never
    // commit half a move, a visibility change or an eviction.
    Entry e{};
    if (*ref && packet != 0x01) e = slots_[*ref - 1].actor;
    if (id==self_ && (packet==0x61 || packet==0x64)) {
        e.type=155;
        e.flags=self_flags_;
        e.half_scale=2;
    }
    const bool edits_visual=packet==0x01 || packet==0x61 || packet==0x64;
    VisualUpdate pending;
    // Metadata is a delta. Publish air only after validating the entire
    // self packet, including the terminator and absence of trailing bytes.
    auto pending_air=self_air_;
    const auto* old_art=id==self_ ? self_visual_.get() : *ref ? slots_[*ref-1].art.get() : nullptr;
    if (edits_visual && packet!=0x01 && old_art) pending=*old_art;
    e.id = id;
    uint8_t ground = 0;
    float velocity[3]{};
    switch (packet) {
    case 0x01: {
        int32_t type, object_data;
        const uint8_t* uuid = r.p;
        if (!r.skip(16) || !r.natural(type) || type >= model_count ||
            !r.real(e.x) || !r.real(e.y) || !r.real(e.z) || !r.velocity(flying_item(type) ? velocity : nullptr) ||
            !r.angle(e.pitch) || !r.angle(e.yaw) || !r.angle(e.head_yaw) ||
            !r.var(object_data)) return false;
        e.type = uint8_t(type);
        if (type == 155) e.skin = skin_key(uuid);
        if (type==51) {
            if (unsigned(object_data)>max_block_state) return false;
            e.block=uint16_t(object_data);
        }
        if (type==132) e.block=tnt_state;
        if (type==139 || type==153) e.mob.type=2; // plains, level unknown
        if (hanging(type)) edit(pending).facing=hanging_face(object_data,e.yaw,e.pitch);
        // Hook spawn data identifies the angler. Metadata 8 instead names
        // what the hook has caught, and uses a different wire encoding.
        if (type==156 && object_data>=0 && object_data!=id) edit(pending).hook_owner=object_data;
        e.half_scale = 2;
        break;
    }
    case 0x23:  // Absolute position sync.
    case 0x7b: {  // Teleport with independently relative axes and angles.
        double x, y, z, vx, vy, vz;
        float yaw, pitch;
        uint32_t flags = 0;
        if (!r.real(x) || !r.real(y) || !r.real(z) ||
            !r.real(vx) || !r.real(vy) || !r.real(vz) ||
            !r.real(yaw) || !r.real(pitch)) return false;
        if (packet == 0x7b && (!r.u32(flags) || (flags & ~0x1ffu))) return false;
        if (!r.boolean(ground)) return false;
        e.x = (flags & 1) ? e.x + x : x;
        e.y = (flags & 2) ? e.y + y : y;
        e.z = (flags & 4) ? e.z + z : z;
        e.yaw = wrap((flags & 8 ? e.yaw : 0.0f) + wrap(yaw));
        e.pitch = wrap((flags & 16 ? e.pitch : 0.0f) + wrap(pitch));
        if (packet == 0x23 && e.type == egg_type) {
            velocity[0]=float(std::clamp(vx,-2.,2.));
            velocity[1]=float(std::clamp(vy,-2.,2.));
            velocity[2]=float(std::clamp(vz,-2.,2.));
        }
        break;
    }
    case 0x33: case 0x34: case 0x36:
        if (packet != 0x36 && (!r.delta(e.x) || !r.delta(e.y) || !r.delta(e.z))) return false;
        if (packet != 0x33 && (!r.angle(e.yaw) || !r.angle(e.pitch))) return false;
        if (!r.boolean(ground)) return false;
        break;
    case 0x35: {
        // 774 move_minecart steps in the supplied schema. Follow the final
        // authoritative step, without tick interpolation.
        int32_t count;
        if (!r.natural(count) || size_t(count) * 36ull != r.n) return false;
        while (count--) {
            float x, y, z, motion, weight;
            if (!r.real(x) || !r.real(y) || !r.real(z) || !position_ok(x, y, z) ||
                !r.real(motion) || !r.real(motion) || !r.real(motion) ||
                !r.real(e.yaw) || !r.real(e.pitch) || !r.real(weight)) return false;
            e.x = x;
            e.y = y;
            e.z = z;
            e.yaw = wrap(e.yaw);
            e.pitch = wrap(e.pitch);
        }
        break;
    }
    case 0x51:
        if (!r.angle(e.head_yaw)) return false;
        break;
    case 0x61:
        if (!r.metadata(e,pending,variants_,pending_air)) return false;
        break;
    case 0x63:
        if (!r.velocity(flying_item(e.type) ? velocity : nullptr)) return false;
        break;
    case 0x64:
        if (!r.equipment(e.type,pending)) return false;
        break;
    default: return false;
    }
    if (r.n || !position_ok(e.x, e.y, e.z)) return false;
    if (id!=self_ && !*ref && packet!=0x01) return true;
    // Publish immutable art only after fully validating a packet. A renderer
    // can still hold the previous version, even after an erase or respawn.
    std::shared_ptr<const EntityVisual> fresh;
    if (pending) {
        try { fresh=std::make_shared<EntityVisual>(*pending); }
        catch (const std::bad_alloc&) { return false; }
    }
    if (id==self_) {
        if (packet==0x61 || packet==0x64) {
            if (fresh) self_visual_=std::move(fresh);
            self_flags_=e.flags;
            if (packet==0x61) self_air_=pending_air;
            crosshair_.depth=0;
        }
        return true;
    }
    if (!*ref) {
        if (used_ == capacity) {
            // Bounded round-robin replacement. Eviction never aliases an ID.
            erase(slots_[victim_].actor.id);
            victim_ = (victim_ + 1) % capacity;
            ++evictions_;
            ref = link(id);
        }
        if (used_==allocated_) {
            // link() may point into the old allocation.
            if (!reserve(used_+1)) return false;
            ref=link(id);
        }
        *ref = uint16_t(++used_);
    } else {
        e.next = slots_[*ref - 1].actor.next;
        if (packet==0x01) unlink_mounts(id);
    }
    auto& slot=slots_[*ref-1];
    if (edits_visual) slot.art=std::move(fresh);
    const bool moved=packet==0x23 || packet==0x33 || packet==0x34 || packet==0x7b;
    const auto* rider=std::get_if<Passenger>(&slot.movement);
    const bool released=rider && rider->vehicle<0 && moved;
    if (packet==0x01) {
        for (auto& impact : impacts_) if (impact.id == id) impact.id = -1;
    }
    if (packet==0x01 || released) slot.movement=ItemMotion{};
    float dx=0,dy=0,dz=0;
    if (flying_item(e.type)) {
        auto& motion=std::get<ItemMotion>(slot.movement);
        const auto prior=motion;
        if (packet == 0x01 || packet == 0x63 || (packet == 0x23 && e.type == egg_type)) {
            if (packet!=0x63) motion={};
            motion.vx = velocity[0];
            motion.vy = velocity[1];
            motion.vz = velocity[2];
            motion.ticks = (velocity[0] || velocity[1] || velocity[2]) ? (e.type == egg_type ? 120 : 20) : 0;
        } else if (ground || packet == 0x23 || packet == 0x7b || packet == 0x33 || packet == 0x34) {
            motion.dx = motion.dy = motion.dz = 0;
            motion.hidden = false;
            if (ground) motion = {};
        }
        dx=prior.dx-motion.dx; dy=prior.dy-motion.dy; dz=prior.dz-motion.dz;
    }
    if (drop && flying_item(e.type) && (packet == 0x61 || packet == 0x01))
        *drop=object_item(e.type,visuals(slot.art.get())).id;
    e.swim=swimming_pose(e.type,e.flags,e.pose) ? 1.f : 0.f;
    if (tracks_.p) {
        auto& track=tracks_->items[*ref-1];
        if (packet==0x01 || packet==0x7b) track={};
        else {
            if (released || std::holds_alternative<Passenger>(slot.movement)) track.position={};
            else track.move(float(slot.actor.x-e.x)+dx,float(slot.actor.y-e.y)+dy,
                            float(slot.actor.z-e.z)+dz,ms);
            track.turn(slot.actor,e,ms);
        }
    }
    slot.actor = e;
    crosshair_.depth = 0;
    return true;
}

#ifdef ESP_PLATFORM
[[gnu::optimize("Os")]]
#endif
void Entities::advance_items(const World& world,uint32_t ms) {
    for (size_t i=0;i<used_;++i) {
        if (!flying_item(slots_[i].actor.type)) continue;
        auto& m=std::get<ItemMotion>(slots_[i].movement);
        if (!m.ticks) continue;
        const auto prior=m;
        const auto update=[&] {
            if (tracks_.p) tracks_->items[i].move(prior.dx-m.dx,prior.dy-m.dy,prior.dz-m.dz,ms);
        };
        const Entry& e=slots_[i].actor;
        const auto closed = [&](float dx, float dy, float dz) {
            const auto id = world.block(int(std::floor(e.x+dx)), int(std::floor(e.y+dy)),
                                        int(std::floor(e.z+dz)));
            return id == UINT16_MAX || solid(id);
        };
        --m.ticks;
        if (e.type == egg_type) {
            m.vy -= .03f;
            const int steps = std::max(1,int(std::ceil(4*std::max({std::abs(m.vx),std::abs(m.vy),std::abs(m.vz)}))));
            const float vx=m.vx/steps, vy=m.vy/steps, vz=m.vz/steps;
            for (int i=0; i<steps; ++i) {
                if (closed(m.dx+vx,m.dy+vy,m.dz+vz)) { m.hidden = true; m.ticks = 0; break; }
                m.dx += vx; m.dy += vy; m.dz += vz;
            }
            m.vx *= .99f; m.vy *= .99f; m.vz *= .99f;
            update();
            continue;
        }
        m.vy -= .04f;
        if (!closed(m.dx+m.vx,m.dy,m.dz)) m.dx += m.vx;
        else m.vx = 0;
        if (!closed(m.dx,m.dy,m.dz+m.vz)) m.dz += m.vz;
        else m.vz = 0;
        if (!closed(m.dx,m.dy+m.vy,m.dz)) m.dy += m.vy;
        else {
            if (m.vy < 0) {
                m.dy += float(std::floor(e.y+m.dy)-(e.y+m.dy));
                m.vx *= .6f;
                m.vz *= .6f;
            }
            m.vy = 0;
        }
        m.vx *= .98f;
        m.vy *= .98f;
        m.vz *= .98f;
        update();
    }
}

namespace {

enum class Part { hull, crown, capsule };
struct Volume {
    float center, vertical, radius;
    Part part;
};

// Non-player shapes use the same volume for picking and depth. Upright
// explorers instead use the oriented geometry below in both passes.
struct Form {
    float radius, height;
    bool paired;

    Volume volume(int index) const {
        if (!paired) return {height * 0.5f, height * 0.5f, radius, Part::capsule};
        if (index) return {height * 0.815f, height * 0.185f, radius * 0.88f, Part::crown};
        return {height * 0.36f, height * 0.36f, radius, Part::hull};
    }
};

Form form(uint8_t kind, uint8_t flags, uint8_t pose, uint8_t scale,float factor=1) {
    const Model& m = models[kind];
    if ((flags & 0x20) || m.style == Hidden || !scale) return {};
    const float radius = float(m.width) * (0.000125f * scale);
    // Height is in 1/2000 blocks, scale in half units. Round once so
    // e.g. a 1.8f passenger anchor agrees with the wire-sized actor.
    float h = float(m.height * scale) / 4000.f;
    if (kind == 155 || kind == 83) {
        if (pose == 1 || swimming_pose(kind,flags,pose) || pose == 4) h = 0.6f;
        else if (pose == 2 || pose == 7) h = 0.2f;         // sleeping, dying
        else if (pose == 5 || (flags & 2)) h = 1.5f;
    }
    return {radius*factor, h*factor, m.style >= Actor && h > 1.7f * radius};
}

// Ray t*D, ellipsoid center C, with Y scaled so the surface is a sphere.
// Both paths use the front root. Reject an eye inside a volume, where the
// back surface would otherwise cover the scene from the inside.
inline float front(float a, float b, float c) {
    const float discriminant = b * b - a * c;
    if (discriminant < 0 || b <= 0) return -1;
    return (b - std::sqrt(discriminant)) / a;
}

struct View {
    float sy, cy, sp, cp;
    View(float yaw, float pitch) {
        const float y = wrap(yaw) * radians, p = wrap(pitch) * radians;
        sy = std::sin(y);
        cy = std::cos(y);
        sp = std::sin(p);
        cp = std::cos(p);
    }
};

// Palette ramps use native RGB565. A bright inset points in the head
// direction and a separate collar mark follows body yaw.
constexpr uint16_t ramps[][4] = {
    {0x192b, 0x1294, 0x249c, 0x86ff},  // cobalt
    {0x5928, 0xa98a, 0xfbea, 0xfe54},  // tangerine
    {0x1169, 0x1310, 0x25b3, 0x8f99},  // lagoon
    {0x30ed, 0x61d5, 0xa37e, 0xd5df},  // violet
    {0x5146, 0xa346, 0xed87, 0xff74},  // ochre
    {0x19a9, 0x3329, 0x76cb, 0xcff6},  // lime
    {0x590d, 0xa193, 0xeb35, 0xfe1b},  // coral
    {0x19cb, 0x23b0, 0x2e9c, 0xb7ff},  // player
};

using raster::Vec;
enum class Panel { hood, jacket, sleeve, boot, robe };

// Original field gear, with an independently turning hood, goggles, two
// sleeves and boots. Geometry is anchored to the server's feet and scales
// with its pose. Both the rasterizer and the reach query visit these boxes.
struct BodyAxes {
    Vec basis[3]; // local right, up, front in camera coordinates
};
struct Piece {
    const BodyAxes& axes;
    Vec center;
    Vec extent;
    Panel panel;
    const uint16_t* texture = nullptr;
    uint16_t tint = 0;
    bool solid_coat=false;
};
bool explorer(int type, const Form& s) {
    return (type == 155 || type == 83) && s.paired;
}

#include "entity_layer.inc"

template <class Submit>
void outfit(const View& view, float camera_yaw, float x, float y, float z, Form f,
            float body, float head, float pitch, int animal, Submit&& submit, const PlayerSkin* skin = nullptr,
            const uint16_t* mob_pixels = nullptr) {
    const Vec feet{x, -z * view.sp - y * view.cp, z * view.cp - y * view.sp};
    const Vec up{0, -view.cp, -view.sp};
    auto orient = [&](float yaw) {
        const float heading = (yaw - camera_yaw) * radians;
        const float s = std::sin(heading), c = std::cos(heading);
        return BodyAxes{{{c, s * view.sp, -s * view.cp}, up, {s, -c * view.sp, c * view.cp}}};
    };
    const float r = f.radius, h = f.height;
    const BodyAxes coat = orient(body);
    BodyAxes hood = head == body ? coat : orient(head);
    if (pitch != 0) {
        const float a = std::clamp(pitch, -55.f, 55.f) * radians;
        const float p = std::sin(a), q = std::cos(a);
        const auto facing = hood.basis[2];
        hood.basis[1] = up * q + facing * p;
        hood.basis[2] = facing * q - up * p;
    }
    if (animal >= 0) {
        // Independent low-poly farm models. Local distances are fractions of
        // standing height. The exact same solids are used for ray selection.
        const bool bird = animal == chicken, is_pig = animal == pig, is_sheep = animal == sheep;
        // Distance is independent of the camera orientation, so both draw
        // workers and selection choose identical detail at the same eye.
        const float d2 = x * x + z * z + (y + .5f * h) * (y + .5f * h);
        const bool distant = d2 > 36 && d2 * 256 > focal * focal * h * h;
        const bool tiny = d2 > 36 && d2 * 100 > focal * focal * h * h;
        const float pivotY =
            (animal >= zombie && animal <= trader) || animal == tall_walker || animal == iron_guard
                ? .864f
            : animal >= cat && animal <= wolf ? .725f
            : animal == llama                 ? .53125f
            : animal == horse                 ? .88f
            : bird                            ? .82f
            : is_pig                          ? .67f
                                              : .83f;
        const float pivotZ =
            (animal >= zombie && animal <= trader) || (animal >= crawler && animal <= snow_guard) ? 0.f
            : animal >= cat && animal <= wolf ? (animal == rabbit ? .26f : .43f)
            : animal == llama                 ? .1875f
            : animal == horse                 ? .51f
            : bird                            ? .28f
            : is_pig                          ? .61f
                                              : .46f;
        const Vec pivot = feet + up * (pivotY * h) + coat.basis[2] * (pivotZ * h);
        auto box = [&](int tile, float side, float above, float forward, float w, float tall, float deep,
                       uint16_t color, bool face = false, Panel panel = Panel::jacket) {
            const auto& axes = face ? hood : coat;
            Vec center = face ? pivot + hood.basis[1] * ((above - pivotY) * h) +
                                    hood.basis[2] * ((forward - pivotZ) * h)
                              : feet + up * (above * h) + coat.basis[2] * (forward * h);
            center = center + axes.basis[0] * (side * h);
            submit(Piece{axes,
                         center,
                         {w * h, tall * h, deep * h},
                         panel,
                         mob_pixels && tile >= 0 ? mob_pixels + tile * 384 : nullptr,
                         color,animal==horse});
        };
        if (animal == trader) {
            constexpr uint16_t robe = 0x22d1, face = 0xb471;
            box(-1, 0, .618f, 0, .118f, .177f, .088f, robe);
            box(0, 0, .50f, 0, .132f, .309f, .103f, robe, false, Panel::robe);
            box(1, 0, .853f, 0, .118f, .147f, .118f, face, true);
            if (!distant) {
                box(-1, 0, .647f, .147f, .030f, .059f, .030f, face, true);
                box(3, 0, .612f, .104f, .231f, .073f, .073f, robe);
            }
            for (float side : {-1.f, 1.f})
                box(2, side * .059f, .176f, 0, .059f, .176f, .059f, 0x6309);
            return;
        }
        if (animal >= zombie && animal <= villager) {
            const bool robed = animal >= villager;
            const bool bony = animal == skeleton;
            const uint16_t body = robed ? 0x5208 : bony ? 0xc618 : 0x35cf;
            const uint16_t face = robed ? 0xb471 : bony ? 0xce59 : 0x5508;
            const float arm_x = bony ? .163f : .19f;
            const float arm_r = bony ? .029f : .053f;
            box(0, 0, .52f, 0, .139f, .212f, robed ? .102f : .078f, body);
            box(1, 0, .864f, 0, .119f, .126f, .119f, face, true);
            if (!distant) {
                for (float side : {-1.f, 1.f})
                    box(3, side * arm_x, .52f, 0, arm_r, .188f, .058f, body);
            }
            for (float side : {-1.f, 1.f})
                box(2, side * .063f, .165f, 0, bony ? .035f : .057f, .17f, .06f, body);
            return;
        }
        if (animal >= cat && animal <= wolf) {
            const bool hare = animal == rabbit, vulpine = animal == fox;
            const uint16_t fur = vulpine ? 0xca64 : animal == wolf ? 0x9cf2 : 0x9ac8;
            const float width = hare ? .24f : .19f;
            box(0, 0, .45f, -.09f, width, .23f, hare ? .30f : .53f, fur);
            box(1, 0, .725f, hare ? .26f : .43f, .19f, .195f, .19f, fur, true);
            if (!tiny) {
                box(3, 0, .53f, hare ? -.38f : -.66f, .07f, .081f, hare ? .08f : .22f, fur);
                for (float side : {-1.f, 1.f}) {
                    box(-1, side * .11f, .94f, hare ? .26f : .43f, .045f, hare ? .16f : .066f, .039f,
                        fur, true);
                    box(2, side * .12f, .16f, .20f, .065f, .16f, .065f, fur);
                    box(2, side * .12f, .16f, hare ? -.21f : -.43f, .065f, .16f, hare ? .14f : .065f,
                        fur);
                }
            }
            return;
        }
        if (animal >= crawler) {
            switch (animal) {
            case crawler:
                box(0, 0, .42f, 0, .14f, .24f, .13f, 0x4507);
                box(1, 0, .80f, 0, .18f, .18f, .17f, 0x5509, true);
                for (float side : {-1.f, 1.f})
                    for (float end : {-.108f, .108f})
                        box(2, side * .09f, .115f, end, .071f, .115f, .081f, 0x4507);
                return;
            case tall_walker:
            case iron_guard: {
                const bool tall = animal == tall_walker;
                const float arm = tall ? .13f : .235f;
                const uint16_t color = tall ? 0x2128 : 0xce36;
                box(0, 0, .60f, 0, tall ? .09f : .205f, tall ? .154f : .215f, .09f, color);
                box(1, 0, .875f, 0, tall ? .10f : .121f, .125f, .111f, color, true);
                for (float side : {-1.f, 1.f}) {
                    box(3, side * arm, .48f, 0, tall ? .026f : .066f, .22f, .055f, color);
                    box(2, side * (tall ? .049f : .08f), .235f, 0, tall ? .033f : .064f, .235f, .056f,
                        color);
                }
                return;
            }
            case snow_guard:
                box(0, 0, .21f, 0, .21f, .21f, .21f, 0xef5d);
                box(0, 0, .56f, 0, .18f, .17f, .18f, 0xef5d);
                box(-1, 0, .86f, 0, .16f, .15f, .16f, 0xe985, true);
                for (float side : {-1.f, 1.f})
                    box(-1, side * .22f, .57f, 0, .12f, .025f, .025f, 0x7a87);
                return;
            case gel:
                box(0, 0, .50f, 0, .49f, .49f, .49f, 0x65ad);
                return;
            case lava_gel:
                for (int layer = 0; layer < 3; ++layer)
                    box(0, 0, .15f + layer * .33f, 0, .48f, .15f, .48f, 0xc322);
                return;
            case bee:
            case bat: {
                const bool insect = animal == bee;
                const uint16_t color = insect ? 0xf602 : 0x5a89;
                box(0, 0, .47f, 0, .24f, .24f, insect ? .49f : .23f, color);
                box(1, 0, .57f, .22f, .215f, .18f, .18f, color, true);
                for (float side : {-1.f, 1.f})
                    box(-1, side * .50f, .58f, 0, .32f, .029f, .20f, insect ? 0xd69b : 0x4228);
                return;
            }
            case squid:
            case ghast: {
                const bool floating = animal == ghast;
                const uint16_t color = floating ? 0xe71b : 0x332c;
                box(0, 0, .66f, 0, .33f, .33f, .33f, color);
                for (float side : {-1.f, 1.f})
                    for (float end : {-.17f, .17f})
                        box(2, side * .19f, .18f, end, .053f, .18f, .052f, color);
                return;
            }
            }
        }
        if (animal == spider) {
            constexpr uint16_t shell = 0x49a7;
            box(0, 0, .56f, -.28f, .39f, .25f, .43f, shell);
            box(1, 0, .55f, .37f, .27f, .21f, .23f, shell, true);
            for (float side : {-1.f, 1.f}) {
                for (unsigned leg = 0; leg < (distant ? 2u : 4u); ++leg)
                    box(2, side * .56f, .27f, .44f - float(leg) * (distant ? .46f : .28f), .29f, .065f,
                        .038f, shell);
            }
            return;
        }
        if (animal == cod) {
            constexpr uint16_t scale = 0x9bd0;
            box(0, 0, .45f, 0, .17f, .19f, .62f, scale);
            box(1, 0, .45f, .57f, .16f, .17f, .23f, scale, true);
            if (!distant) box(3, 0, .45f, -.77f, .04f, .30f, .16f, scale);
            return;
        }
        const uint16_t base = bird || is_sheep ? 0xef5b : is_pig ? 0xf474 : 0x61c3;
        if (animal == llama) {
            constexpr uint16_t coat_color = 0xdf18;
            box(0, 0, .53125f, -.03125f, .1875f, .15625f, .28125f, coat_color);
            box(3, 0, .75f, .28125f, .125f, .28125f, .09375f, coat_color, true);
            box(1, 0, .90625f, .359375f, .0625f, .0625f, .140625f, coat_color, true);
            for (float side : {-1.f, 1.f}) {
                if (!distant)
                    box(-1, side * .078125f, 1.078125f, .28125f, .046875f, .046875f, .03125f,
                        coat_color, true);
                for (float end : {-.1875f, .15625f})
                    box(2, side * .109375f, .21875f, end, .0625f, .21875f, .0625f, coat_color);
            }
            return;
        }
        if (animal == horse) {
            const uint16_t coat_color=horse_coat(mob_pixels), mane=0x4964;
            box(0, 0, .53f, -.08f, .28f, .235f, .47f, coat_color);
            box(0, 0, .75f, .31f, .145f, .23f, .145f, coat_color);
            box(1, 0, .88f, .51f, .139f, .112f, .20f, coat_color, true);
            box(-1, 0, .82f, .63f, .12f, .078f, .09f, 0x7a47, true);
            if (!distant) {
                box(-1, 0, .74f, .18f, .051f, .235f, .06f, mane);
                box(-1, 0, .46f, -.56f, .072f, .20f, .08f, mane);
            }
            for (float side : {-1.f, 1.f}) {
                if (!distant) box(-1, side * .094f, 1.02f, .43f, .035f, .068f, .033f, coat_color, true);
                if (distant)
                    box(2, side * .18f, .165f, -.09f, .07f, .165f, .36f, coat_color);
                else
                    for (float end : {-.4f, .22f})
                        box(2, side * .18f, .165f, end, .071f, .165f, .071f, coat_color);
            }
            return;
        }
        if (bird) {
            box(0, 0, .44f, 0, .26f, .25f, .32f, base);
            box(1, 0, .82f, .28f, .18f, .26f, .14f, base, true);
            if (tiny) return;
            box(-1, 0, .78f, .47f, .16f, .074f, .095f, 0xfd25, true);
            if (distant) return;
            box(-1, 0, .64f, .44f, .073f, .08f, .05f, 0xd0c2, true);
            for (float side : {-1.f, 1.f}) {
                box(3, side * .29f, .47f, 0, .052f, .17f, .24f, 0xdedb);
                box(-1, side * .12f, .135f, 0, .046f, .135f, .052f, 0xfce3);
            }
            return;
        }
        float torso = is_pig ? .56f : .63f;
        float top = is_pig ? .67f : .83f;
        float reach = is_pig ? .61f : .46f;
        const float head_w = is_pig ? .27f : .18f;
        box(0, 0, torso, 0, is_pig ? .34f : .255f, is_pig ? .28f : .235f, is_pig ? .49f : .37f, base);
        box(1, 0, top, reach, head_w, is_pig ? .27f : .18f, is_pig ? .24f : .17f, base, true);
        if (tiny) {
            box(2, 0, .205f, 0, is_pig ? .25f : .19f, .205f, .26f, base);
            return;
        }
        if (is_pig) box(3, 0, .61f, .89f, .14f, .09f, .052f, 0xd34f, true);
        for (float side : {-1.f, 1.f}) {
            if (distant) {
                box(2, side * (is_pig ? .19f : .148f), is_pig ? .17f : .222f, 0, is_pig ? .12f : .085f,
                    is_pig ? .17f : .222f, is_pig ? .41f : .31f, is_sheep ? 0xacb0 : base);
                continue;
            }
            if (!is_pig)
                box(-1, side * .202f, is_sheep ? .88f : 1.01f, reach, .04f, is_sheep ? .039f : .063f,
                    .039f, is_sheep ? 0xb42d : 0xe6b5, true);
            for (float dir : {-1.f, 1.f})
                box(2, side * (is_pig ? .19f : .148f), is_pig ? .17f : .222f,
                    dir * (is_pig ? .36f : .27f), is_pig ? .12f : .085f, is_pig ? .17f : .222f,
                    is_pig ? .12f : .085f, is_sheep ? 0xacb0 : base);
        }
        return;
    }
    const auto texture = [&](unsigned index) { return skin ? skin->pixels + index*384 : nullptr; };
    const uint16_t mapped = skin ? 0xffff : 0;
    submit(Piece{hood, feet + up * (h * .87f), {r * .80f, h * .13f, r * .80f}, Panel::hood,
                 texture(0), mapped});
    submit(Piece{coat, feet + up * (h * .545f), {r * .62f, h * .195f, r * .72f}, Panel::jacket,
                 texture(1), mapped});
    for (float side : {-1.f, 1.f}) {
        const Vec dir = coat.basis[0] * (side * r);
        const unsigned arm = side < 0 ? 2 : 4;
        const bool slim = skin && skin->slim;
        submit(Piece{coat, feet + up * (h * .55f) + dir * (slim ? .76f : .81f),
                     {r * (slim ? .1425f : .19f), h * .177f, r * .57f}, Panel::sleeve, texture(arm), mapped});
        submit(Piece{coat, feet + up * (h * .175f) + dir * .345f,
                     {r * .345f, h * .175f, r * .61f}, Panel::boot, texture(arm+1), mapped});
    }
}

// All six faces use original 8 by 8 palette-index patterns. Reusing the
// palette and changing only the cloth ramp keeps players distinguishable.
const char* fabric(Panel panel, int axis, bool positive) {
    static constexpr char visor[] =
        "12233321" "22222222" "10000001" "05877870"
        "07777780" "10000001" "12266221" "01444410";
    static constexpr char hood[] =
        "12233321" "12222221" "12222221" "00000000"
        "10000001" "12222221" "11222211" "01444410";
    static constexpr char chest[] =
        "44444444" "24444222" "22140222" "22240232"
        "11220221" "12220221" "00044000" "01100110";
    static constexpr char pack[] =
        "14444441" "20000002" "20444402" "20644602"
        "20655602" "20666602" "10000001" "00111100";
    static constexpr char arm[] =
        "13333331" "12222221" "14444441" "12222221"
        "12222221" "11111111" "06666660" "00000000";
    static constexpr char shoe[] =
        "06666660" "06666660" "06666660" "01111110"
        "06666660" "04444440" "06666660" "00000000";
    if (axis == 1) return positive && panel == Panel::hood
        ? "12222221" "12233221" "12233221" "12233221"
          "12233221" "12233221" "12233221" "12222221"
        : nullptr;
    switch (panel) {
    case Panel::hood: return axis == 2 && positive ? visor : hood;
    case Panel::jacket: case Panel::robe: return axis == 2 && !positive ? pack : chest;
    case Panel::sleeve: return arm;
    case Panel::boot: return shoe;
    }
    return nullptr;
}

struct OutfitColors {
    uint16_t palette[3][9];
    explicit OutfitColors(int id) {
        const auto* ramp = ramps[(uint32_t(id) * 0x9e3779b9u) >> 29];
        const uint16_t base[] = {0x10c4, ramp[1], ramp[2], ramp[3], 0xfd46, 0xfffc, 0x322a, 0x24fc, 0xa7ff};
        for (unsigned i = 0; i < 9; ++i) {
            const uint16_t c = base[i];
            palette[0][i] = c;
            palette[1][i] = uint16_t(((c & 0xf7de) >> 1) + ((c & 0xe79c) >> 2));
            palette[2][i] = uint16_t((c & 0xf7de) >> 1);
        }
    }
};

// Entry along an arbitrary normalized ray. Slab boundaries are closed,
// including rays grazing the seam between the two feet.
float piece_hit(const Piece& part, Vec ray, float limit) {
    float enter = 0, leave = limit;
    for (int i = 0; i < 3; ++i) {
        const Vec basis = part.axes.basis[i];
        const float origin = part.center.dot(basis), extent = part.extent[i];
        const float speed = ray.dot(basis);
        if (std::abs(speed) < 1e-8f) {
            if (std::abs(origin) > extent + .000001f) return limit;
            continue;
        }
        const float a = (origin - extent) / speed, b = (origin + extent) / speed;
        enter = std::max(enter, std::min(a, b));
        leave = std::min(leave, std::max(a, b));
        if (enter > leave) return limit;
    }
    return enter >= near_clip ? enter : limit;
}


struct Paint {
    const uint16_t* ramp;
    Part part;
    float sy, cy, sp, cp;
    Paint(int type, Part surface, float yaw, float pitch)
        : ramp(ramps[type == 155 ? 7 : (type * 5 + 3) % 7]), part(surface),
          sy(std::sin(yaw)), cy(std::cos(yaw)),
          sp(std::sin(pitch)), cp(std::cos(pitch)) {}

    uint16_t color(float x, float y, float z) const {
        const float light = -0.43f * x + 0.78f * y - 0.4f * z;
        const int facet = (light > -0.32f) + (light > 0.18f) + (light > 0.78f);
        const float facing = x * sy + z * cy;
        if (part == Part::crown) {
            const float up = y * cp + facing * sp;
            if (std::abs(up) < 0.31f && facing * cp - y * sp > 0.45f) {
                const float side = std::abs(x * cy - z * sy);
                return side + std::abs(up) < 0.27f ? 0xffde : 0x0843;
            }
            if (up < -0.64f) return ramp[0];
        } else if (part == Part::hull) {
            if (y > 0.62f && y < 0.8f) return ramp[0];
            if (facing > 0.77f && std::abs(x * cy - z * sy) < 0.20f - y * 0.19f)
                return 0xff54;
        } else if (std::abs(y) < 0.2f) {
            return facing > 0.75f ? 0xffde : ramp[0];
        }
        return ramp[facet];
    }
};

struct Span { int lo, hi; };

// Conservative projection of a camera-space box, including the case where
// the center is behind the near plane. Clamp before converting to integers.
Span project_span(float center, float extent, float front_z, float back_z, int size) {
    const float a = center - extent, b = center + extent;
    const float left = size * 0.5f + focal * a / (a < 0 ? front_z : back_z);
    const float right = size * 0.5f + focal * b / (b > 0 ? front_z : back_z);
    return {int(std::clamp(left, 0.0f, float(size))),
            int(std::clamp(right + 1.0f, 0.0f, float(size)))};
}

// GCC/Clang native vectors (SSE2 or NEON). Keep the scalar operation
// order, including division and the final truncation to a texel. No
// reciprocal estimate, incremental UV or relaxed floating-point mode.
using Float4 = float __attribute__((vector_size(16)));
using Int4 = int __attribute__((vector_size(16)));
using Color4 = uint16_t __attribute__((vector_size(8)));

inline Float4 depths4(const float* p) {
    Float4 values;
    std::memcpy(&values,p,sizeof(values));
    return values;
}
inline Color4 colors4(const uint16_t* pixels,Int4 indices) {
    return Color4{pixels[indices[0]],pixels[indices[1]],pixels[indices[2]],pixels[indices[3]]};
}
inline uint64_t mask4(Int4 lanes) {
    return std::bit_cast<uint64_t>(__builtin_convertvector(lanes,Color4));
}
inline int coordinate(float x,int last) {
    return raster::texture_coordinate(x,last);
}
inline Int4 coordinate(Float4 x,int last) {
    const float edge=float(last);
    return __builtin_convertvector(x>0.f ? (x<edge ? x : edge) : 0.f,Int4);
}

struct Raster {
    const float* terrain;
    const View& view;
    uint16_t* pixels;
    float* depth;
    uint16_t* written;
    int* owners;
    int first_column, last_column, rows;
    float* covered;
    struct Sampled {
        Vec center,extent;
        BodyAxes axes;
        const uint16_t* cutout;
    };
    Sampled sampled[128]{};
    bool used[128]{};
    bool repeated(const Piece& p) {
        // The material may change but equal depth always belongs to the
        // first writer. Only transparent layers can change coverage.
        const auto bits=[](float f){return std::bit_cast<uint32_t>(f);};
        // Co-located actors often share a centre but face different ways.
        const unsigned key=bits(p.center.x)*7u+bits(p.center.y)*11u+bits(p.center.z)*23u+
                           bits(p.extent.x)+bits(p.axes.basis[0].x)*31u;
        const unsigned bucket=key*2654435761u>>25;
        const auto* cutout=p.panel==Panel::robe ? p.texture : nullptr;
        const auto same=[](Vec a,Vec b){return a.x==b.x && a.y==b.y && a.z==b.z;};
        unsigned slot=bucket;
        for (unsigned i=0;i<4;++i) {
            const unsigned at=(bucket+i)&127;
            if (!used[at]) { slot=at; break; }
            const auto& prev=sampled[at];
            if (prev.cutout==cutout && same(prev.center,p.center) && same(prev.extent,p.extent) &&
                same(prev.axes.basis[0],p.axes.basis[0]) && same(prev.axes.basis[1],p.axes.basis[1]) &&
                same(prev.axes.basis[2],p.axes.basis[2])) return true;
        }
        sampled[slot]={p.center,p.extent,p.axes,cutout};
        used[slot]=true;
        return false;
    }
    bool hurt = false;
    bool animated=false,visible_motion=false;
    bool filter_pass=false, defer_filters=false, needs_filter=false;
    template<class Color>
    Color shade(Color color,bool dim=false) const {
        if (dim) color=((color&0xf7de)>>1)+((color&0xe79c)>>2);
        if (hurt) color=((color&0xf7de)>>1)+0x7800;
        return color;
    }

    // Each overlay worker owns whole 16x8 tiles. Depth can only decrease
    // after a pixel is written. A cached upper bound may cost extra work
    // later in this frame but can never hide a newly visible fragment.
    float cover(int x,int y) const {
        float& bound=covered[(y/8)*(width/16)+x/16];
        if (bound>0) return bound;
        return tile_depth(x,y,bound);
    }

    // Positive bounds come from 128 written samples. Until then, a
    // negative cache entry is the negated maximum of the immutable terrain
    // alone. A sky pixel (+infinity) or an incomplete band cannot occlude.
    // Recheck the row masks so actors can take over a terrain-only tile.
    [[gnu::noinline]] float tile_depth(int x,int y,float& bound) const {
        constexpr int stride=width/16;
        const int k=y*width+x;
        if (y+8>rows) return 0;
        const float* source=depth;
        for (int i=0;i<8;++i) {
            if (written[(k>>4)+stride*i]==0xffff) continue;
            if (bound<0) return -bound<=far_clip ? -bound : 0;
            if (!(terrain[k]<=far_clip)) return 0;
            source=terrain;
            break;
        }
        // Independent columns avoid a 128-element dependency chain.
        float wide[16]{};
        for (int i=0;i<8;++i) {
            const float* d=source+k+i*width;
            for (int j=0;j<16;++j) wide[j]=std::max(wide[j],d[j]);
        }
        float high=0;
        for (float val : wide) high=std::max(high,val);
        bound=source==depth ? high : -high;
        return high<=far_clip ? high : 0;
    }

    void write_depth(int x,int y,int k,uint16_t mask,float t) {
        if (animated) visible_motion=true;
        if (covered) {
            float& bound=covered[(y/8)*(width/16)+x/16];
            // Only a positive bound guarantees an initialized depth.
            if (bound>0 && bound==depth[k]) bound=0;
        }
        written[k>>4]|=mask;
        depth[k]=t;
    }

    // A group never crosses a depth word, worker boundary or the centre
    // column. Commit all four together only when every lane wins and the
    // material is opaque. Mixed coverage, cutouts, blending and the ends
    // of a span use the original per-pixel decisions without any prewrite.
    template<class Pixel,class Batch>
    void plane_row(int y,int left,int right,float nx,float nz,float plane,int owner,
                   Pixel pixel,Batch batch) {
        const int base=y*width;
        for (int x=left;x<right;++x) {
            const int k=base+x;
            if (!(x&3) && x+4<=right) {
                const auto side=(Float4{.5f,1.5f,2.5f,3.5f}+float(x-width/2))*(1.f/focal);
                const Float4 denom=nz+nx*side;
                // Map parallel rays to t=-1. Both callers reject zero planes.
                const Float4 t=plane/(denom!=0.f ? denom : -plane);
                Int4 visible=(t>=near_clip)&(t<=far_clip)&(t+.0001f<depths4(terrain+k));
                const unsigned mask=15u<<(x&15);
                const unsigned done=written[k>>4]&mask;
                if (done==mask) visible&=t<depths4(depth+k);
                const auto pass=mask4(visible);
                if (!pass) { x+=3; continue; }
                if (pass==~uint64_t(0) && (!done || done==mask) && batch(k,side,t)) {
                    if (covered) {
                        float& bound=covered[(y/8)*(width/16)+x/16];
                        if (bound>0 && mask4(depths4(depth+k)==bound)) bound=0;
                    }
                    std::memcpy(depth+k,&t,sizeof(t));
                    written[k>>4]|=mask;
                    if (animated) visible_motion=true;
                    const int j=y-(height/2-1);
                    if (unsigned(j)<2 && (x==width/2-4 || x==width/2))
                        owners[2*j+(x>=width/2)]=owner;
                    x+=3;
                    continue;
                }
            }
            const float side=(x+.5f-width/2)*(1.f/focal);
            const float denom=nz+nx*side;
            if (!denom) continue;
            const float t=plane/denom;
            if (!(t>=near_clip && t<=far_clip && t+.0001f<terrain[k])) continue;
            const uint16_t mask=uint16_t(1u<<(x&15));
            if ((written[k>>4]&mask) && depth[k]<=t) continue;
            if (!pixel(k,side,t)) continue;
            write_depth(x,y,k,mask,t);
            const int i=x-(width/2-1),j=y-(height/2-1);
            if (unsigned(i)<2 && unsigned(j)<2) owners[2*j+i]=owner;
        }
    }

    template<class Row>
    void spans(const raster::Scan& scan, Vec normal, float plane, Row row) const {
        const auto run=[&](int first,int last,int begin,int end) {
            for (int y=first;y<last;++y) {
                const int l=scan.edge[0][y], r=scan.edge[1][y];
                const int left=std::max(std::min(l,r),begin);
                const int right=std::min(std::max(l,r),end);
                if (left<right) row(y,left,right);
            }
        };
        if (!covered || scan.last-scan.first<12) {
            run(scan.first,scan.last,first_column,last_column);
            return;
        }
        // The denominator of the ray/plane intersection is affine. Its
        // extreme in the sign of the plane gives the nearest possible
        // positive depth anywhere in this band, even at the near clip.
        const bool high_x=(normal.x>0)==(plane>0);
        const bool high_y=(normal.y>0)==(plane>0);
        for (int top=scan.first&~7;top<scan.last;top+=8) {
            const int first=std::max(scan.first,top),last=std::min(scan.last,top+8);
            int a=last_column,b=first_column;
            for (int y=first;y<last;++y) {
                const int l=scan.edge[0][y],r=scan.edge[1][y];
                a=std::min(a,std::min(l,r));
                b=std::max(b,std::max(l,r));
            }
            a=std::max(first_column,a);
            b=std::min(last_column,b);
            if (a>=b) continue;
            const int py=high_y?last-1:first;
            const float nz=normal.z+normal.y*((py+.5f-height/2)*(1.f/focal));
            int begin=a;
            for (int x=a&~15;x<b;x+=16) {
                const float bound=cover(x,top);
                if (!bound) continue;
                const int px=high_x?x+15:x;
                const float denom=nz+normal.x*((px+.5f-width/2)*(1.f/focal));
                if (!denom || !(plane/denom>=bound)) continue;
                if (x>begin) run(first,last,begin,x);
                begin=x+16;
            }
            if (begin<b) run(first,last,begin,b);
        }
    }

    template<class Row>
    void rectangle(int left,int right,int top,int bottom,float nearest,Row row) const {
        if (left>=right || top>=bottom) return;
        if (!covered || bottom-top<12 || right-left<16) {
            for (int y=top;y<bottom;++y) row(y,left,right);
            return;
        }
        raster::Scan scan;
        scan.first=top;
        scan.last=bottom;
        std::fill(scan.edge[0]+top,scan.edge[0]+bottom,left);
        std::fill(scan.edge[1]+top,scan.edge[1]+bottom,right);
        spans(scan,{0,0,1},nearest,row);
    }

    // A dense crowd can hide a complete arm, hood or imported model part.
    // Fit all eight corners in camera space, expanded outwards for rounding.
    // Near-plane crossings and even a single uncovered pixel take the normal
    // scan path. Check only tiles belonging to this half of the overlay.
    bool hidden(const Piece& part) const {
        if (part.center.z < .6f) return false;
        const auto reach=[&](int n) {
            return std::abs(part.axes.basis[0][n])*part.extent.x+
                   std::abs(part.axes.basis[1][n])*part.extent.y+
                   std::abs(part.axes.basis[2][n])*part.extent.z+.002f;
        };
        const float z=reach(2),front=part.center.z-z;
        if (front<=.4f) return false;
        const float back=part.center.z+z;
        const auto span=project_span(part.center.x,reach(0),front,back,width);
        const int left=std::max(first_column,span.lo),right=std::min(last_column,span.hi);
        if (left>=right) return true;
        const auto lines=project_span(part.center.y,reach(1),front,back,height);
        const int top=lines.lo,bottom=std::min(rows,lines.hi);
        if (top>=bottom) return true;
        float nearest=front;
        // Tighten the depth test with the actual face equations before
        // walking the tiles. A single failing tile now ends the walk even
        // for a nearly edge-on or quantized basis.
        for (int n=0;n<3;++n) {
            const Vec normal=part.axes.basis[n];
            const float distance=part.center.dot(normal);
            if (std::abs(distance)<=part.extent[n]) continue;
            const float plane=distance-std::copysign(part.extent[n],distance);
            const int x=(normal.x>0)==(plane>0) ? right-1 : left;
            const int y=(normal.y>0)==(plane>0) ? bottom-1 : top;
            const float nz=normal.z+normal.y*((y+.5f-height/2)*(1.f/focal));
            const float denom=nz+normal.x*((x+.5f-width/2)*(1.f/focal));
            if (!denom) return false;
            const float t=plane/denom;
            if (!(t>0)) return false;
            nearest=std::min(nearest,t);
        }
        for (int y=top&~7;y<bottom;y+=8) {
            for (int x=left&~15;x<right;x+=16) {
                const float bound=cover(x,y);
                if (!bound || nearest<bound) return false;
            }
        }
        return true;
    }

    // One scan converter handles near-plane clipping and the shared edges
    // of both terrain and oriented gear. The entity depth stays separate.
    void piece(const Piece& part, int id, const OutfitColors& dye,bool stable=true) {
        if (covered && ((stable && repeated(part)) || hidden(part))) return;
        raster::Scan scan;
        scan.top = 0;
        scan.bottom = rows;
        for (int n = 0; n < 3; ++n) {
            const Vec normal = part.axes.basis[n];
            const float distance = part.center.dot(normal);
            if (std::abs(distance) <= part.extent[n]) continue;
            const bool positive = distance < 0;
            const float offset = positive ? part.extent[n] : -part.extent[n];
            const float plane = distance + offset;
            const auto* tex = part.texture ? part.texture + (n*2 + int(positive))*64 : nullptr;
            // Zero is transparent only on cutout faces (including ALY1/AVL1).
            if (tex && part.panel==Panel::robe) {
                uint16_t any=0;
                for (int i=0;i<64;++i) any|=tex[i];
                if (!any) continue;
            }
            const Vec mid = part.center + normal * offset;
            const int u = n == 0 ? 2 : 0, v = n == 1 ? 2 : 1;
            const Vec a = part.axes.basis[u], b = part.axes.basis[v];
            const Vec half_a = a * part.extent[u], half_b = b * part.extent[v];
            const Vec quad[] = {mid - half_a - half_b, mid + half_a - half_b,
                                mid + half_a + half_b, mid - half_a + half_b};
            if (!scan.project(quad)) continue;
            const char* tile = part.tint ? nullptr : fabric(part.panel, n, positive);
            const float light = (positive ? 1 : -1) * (-normal.y - .55f * normal.x - .70f * normal.z);
            const uint16_t* colors = dye.palette[light > .38f ? 0 : light > -.25f ? 1 : 2];
            const float ca = part.center.dot(a), cb = part.center.dot(b);
            const float sa = 4 / part.extent[u], sb = 4 / part.extent[v];
            spans(scan,normal,plane,[&](int y,int left,int right) {
                const float down = (y + .5f - height / 2) * (1.f / focal);
                const float nz = normal.z + normal.y * down;
                const float az = a.z + a.y * down, bz = b.z + b.y * down;
                const auto texel=[&](auto side,auto t) {
                    const auto tx=coordinate(((az+a.x*side)*t-ca)*sa+4.f,7);
                    const auto ty=coordinate(4.f-((bz+b.x*side)*t-cb)*sb,7);
                    return ty*8+tx;
                };
                const bool dim=part.tint && light<.38f;
                const uint16_t solid=part.tint ? part.tint : colors[positive ? 2 : 0];
                plane_row(y,left,right,normal.x,nz,plane,id,[&](int k,float side,float t) {
                    uint16_t color=solid;
                    if (tex || tile) {
                        const int index=texel(side,t);
                        if (tex) {
                            color=tex[index];
                            if (!color && part.panel==Panel::robe) return false;
                            if (!color && part.solid_coat) color=part.tint;
                        } else color=colors[tile[index]-'0'];
                    }
                    pixels[k]=shade(color,dim);
                    return true;
                },[&](int k,Float4 side,Float4 t) {
                    Color4 color=Color4{}+solid;
                    if (tex || tile) {
                        const Int4 index=texel(side,t);
                        if (tex) {
                            color=colors4(tex,index);
                            if (part.panel==Panel::robe && std::bit_cast<uint64_t>(color==0))
                                return false;
                            if (part.solid_coat) color=color==0 ? part.tint : color;
                        } else for (int i=0;i<4;++i) color[i]=colors[tile[index[i]]-'0'];
                    }
                    color=shade(color,dim);
                    std::memcpy(pixels+k,&color,sizeof(color));
                    return true;
                });
            });
        }
    }


    void item(Vec center,float size,const uint16_t* texels,int edge) {
        const float d=center.z;
        if (d < near_clip || d > far_clip) return;
        const float scale = focal/d;
        const float cx = width*.5f + center.x*scale;
        const float cy = height*.5f + center.y*scale;
        const float radius = .5f*size*scale;
        const int left = std::max(first_column, raster::limit_ceil(cx-radius-.5f,width));
        const int right = std::min(last_column, raster::limit_ceil(cx+radius-.5f,width));
        const int top = raster::limit_ceil(cy-radius-.5f,rows);
        const int bottom = raster::limit_ceil(cy+radius-.5f,rows);
        const float half=.5f*edge, inverse=half/radius;
        rectangle(left,right,top,bottom,d,[&](int py,int begin,int end) {
            const auto* row=texels+edge*raster::texture_coordinate((py+.5f-cy)*inverse+half,edge-1);
            for (int px=begin; px<end; ++px) {
                const int k = py*width+px;
                if (!(d+.0001f < terrain[k])) continue;
                const unsigned mask = 1u<<(k&15);
                if ((written[k>>4]&mask) && d >= depth[k]) continue;
                const uint16_t color=row[raster::texture_coordinate((px+.5f-cx)*inverse+half,edge-1)];
                if (!color) continue;
                write_depth(px,py,k,mask,d);
                pixels[k] = color;
                const int u=px-(width/2-1), v=py-(height/2-1);
                if (unsigned(u)<2 && unsigned(v)<2) owners[2*v+u]=-1;
            }
        });
    }

    void paint(float x, float y, float z, Volume v, int id, const Paint& material) {
        y += v.center;
        const float scale = v.radius / v.vertical;
        const float scaled_y = y * scale;
        const float c = x*x + scaled_y*scaled_y + z*z - v.radius*v.radius;
        if (c <= 0) return;
        const float cz = z * view.cp - y * view.sp;
        const float cy = -z * view.sp - y * view.cp;
        const float dz = v.radius * std::abs(view.cp) + v.vertical * std::abs(view.sp);
        const float dy = v.radius * std::abs(view.sp) + v.vertical * std::abs(view.cp);
        const float lo = std::max(near_clip, cz - dz);
        const float hi = std::min(far_clip, cz + dz);
        if (hi < lo) return;
        Span xs = project_span(x, v.radius, lo, hi, width);
        Span ys = project_span(cy, dy, lo, hi, height);
        xs.lo = std::max(xs.lo, first_column);
        xs.hi = std::min(xs.hi, last_column);
        ys.hi = std::min(ys.hi, rows);
        if (xs.lo >= xs.hi || ys.lo >= ys.hi) return;
        const float inv_r = 1.0f / v.radius;
        // Rotate the ray into horizontal-right, world-up, horizontal-forward
        // coordinates. Pixel X changes only its first component. The ray is
        // deliberately unnormalized: its parameter t is camera-forward depth.
        rectangle(xs.lo,xs.hi,ys.lo,ys.hi,lo-.001f,[&](int j,int begin,int end) {
            const float down = (j + 0.5f - height * 0.5f) * (1.0f / focal);
            const float up = (-view.sp - down * view.cp) * scale;
            const float ahead = view.cp - down * view.sp;
            const float row_a = up * up + ahead * ahead;
            const float row_b = up * scaled_y + ahead * z;
            for (int i = begin; i < end; ++i) {
                const float side = (i + 0.5f - width * 0.5f) * (1.0f / focal);
                const float t = front(row_a + side * side, row_b + side * x, c);
                if (t < near_clip || t > far_clip) continue;
                const int k = j * width + i;
                const uint16_t mask = uint16_t(1u << (k & 15));
                if ((written[k >> 4] & mask) && depth[k] <= t) continue;
                // Terrain wins ties. Never modify the renderer's depth image.
                if (!(t + 0.0001f < terrain[k])) continue;
                write_depth(i,j,k,mask,t);
                pixels[k] = shade(material.color((side * t - x) * inv_r,
                                                 (up * t - scaled_y) * inv_r,
                                                 (ahead * t - z) * inv_r));
                const int u = i - (width / 2 - 1), w = j - (height / 2 - 1);
                if (unsigned(u) < 2 && unsigned(w) < 2) owners[2 * w + u] = id;
            }
        });
    }
};

#include "entity_objects.inc"
#include "block_decoration.inc"
#include "entity_gear.inc"
}  // namespace

void set_preview_swim_static(bool enabled) {
    preview_swim_static=enabled;
}

// Resolve against this frame's already interpolated host. The per-entity
// wire position stays untouched, even when a passenger moves independently.
bool Entities::locate(size_t index,Entry& actor,const Entry* self,unsigned depth) const {
    const auto* p=std::get_if<Passenger>(&slots_[index].movement);
    if (!p) return true;
    if (p->vehicle<0) {
        actor.x=p->x; actor.y=p->y; actor.z=p->z;
        return true;
    }
    if (depth>=max_mount_depth) return false;
    Entry host;
    if (p->vehicle==self_) {
        // Local attachments must not cover the first-person camera.
        if (!self) return false;
        host=*self;
    } else {
        const auto ref=reference(p->vehicle);
        if (!ref) return false;
        host=slots_[ref-1].actor;
        if (!locate(ref-1,host,self,depth+1)) return false;
    }
    // Invisibility hides the host, not its passenger anchor. A marker
    // stand or another display has zero height. Displays use their own yaw.
    actor.x=host.x; actor.z=host.z;
    actor.y=host.y+form(host.type,host.flags&~0x20u,host.pose,host.half_scale,host.model_scale).height;
    actor.recent_motion|=host.recent_motion;
    if (actor.type==5 && models[host.type].style>=Actor) {
        const float delta=std::clamp(std::remainder(actor.head_yaw-host.yaw,360.f),-85.f,85.f);
        actor.yaw=actor.head_yaw-delta+(std::abs(delta)>50.f ? delta*.2f : 0.f);
    }
    return true;
}

void Entities::restore_overlay(uint16_t* dst, const uint16_t* terrain, int first, int end) const {
    if (coverage_ == Coverage::empty || first >= end) return;
    if (coverage_ == Coverage::full || !scratch_.p) {
        std::memcpy(dst+first,terrain+first,(end-first)*sizeof(*dst));
        return;
    }
    // Four adjacent mask words cover 128 bytes of RGB565. Fixed-size
    // copies avoid a memcpy call for each short run on thin silhouettes.
    const auto* mask=scratch_->written;
    int k=first;
    for (;k+64<=end;k+=64) {
        uint64_t group;
        std::memcpy(&group,mask+k/16,sizeof(group));
        if (group) std::memcpy(dst+k,terrain+k,64*sizeof(*dst));
    }
    if (k<end) std::memcpy(dst+k,terrain+k,(end-k)*sizeof(*dst));
}

void Entities::draw(const Renderer& renderer, double eye_x, double eye_y, double eye_z,
                    float yaw, float pitch, uint16_t* out, uint32_t ms, const Avatar* avatar,
                    const BlockDecorations* extras,unsigned hitbox_stride) const {
    crosshair_.depth = 0;
    coverage_=Coverage::empty;
    visible_motion_=false;
    attachment_counts_={};
    if (!avatar && scratch_.p) scratch_->local_swim=-1;
    if (!out || (!used_ && !avatar && !extras) || !renderer.frame_ready() || !position_ok(eye_x, eye_y, eye_z) ||
        !std::isfinite(yaw) || !std::isfinite(pitch)) return;
    const View view(yaw, pitch);
    // Verify the depth image and supplied camera agree before projecting.
    float sx, sy, sz;
    if (!renderer.project(eye_x - view.sy * view.cp, eye_y - view.sp,
                          eye_z + view.cy * view.cp, sx, sy, sz) ||
        !(std::abs(sx - width * 0.5f) < 0.02f && std::abs(sy - height * 0.5f) < 0.02f &&
          std::abs(sz - 1.0f) < 0.001f)) return;

    // Front-to-back order fills the occlusion tiles early. Screen area
    // determines scheduling only, never whether another actor is shown.
    if (!scratch_.p && !scratch_.create()) return;
    auto& buf=*scratch_;
    auto& depth_=buf.depth;
    auto& written_=buf.written;
    auto& covered_=buf.covered;
    auto& visible_=buf.visible;
    // Near the eye give each 1/32 block its own bin, including boxes
    // straddling the camera. Beyond two blocks use half-block bins.
    constexpr unsigned close_bins=128;
    constexpr unsigned bin_count = close_bins + unsigned((far_clip-2)*2) + 1;
    constexpr int cost_pixels = (width * height + 239) / 240;
    uint16_t bins[bin_count]{};
    const int rows = renderer.visible_rows();
    int total = 0;
    unsigned sides = 0;
    bool has_hooks=false;
    const bool still_swim=preview_swim_static;
    Entry self{};
    if (avatar) {
        self = {avatar->x,avatar->y,avatar->z,avatar->skin,self_,avatar->yaw,avatar->pitch,
                avatar->yaw,155,uint8_t(self_flags_&~16u),avatar->pose,2,0,0};
        const float target=avatar->pose==3 ? 1.f : 0.f;
        const float advance=float(ms-buf.local_ms)/150.f;
        if (buf.local_swim<0 || self_!=buf.local_id) buf.local_swim=target;
        else {
            // The local avatar bypasses Track::sample. Keep actual motion
            // and the entry/exit blend visible even without a stroke cycle.
            const auto& prev=buf.last_avatar;
            if (still_swim && (target>0 || buf.local_swim>0))
                self.recent_motion=buf.local_swim!=target || prev.x!=self.x || prev.y!=self.y ||
                                   prev.z!=self.z || prev.yaw!=self.yaw || prev.pitch!=self.pitch;
            buf.local_swim=std::clamp(target,buf.local_swim-advance,buf.local_swim+advance);
        }
        buf.last_avatar=*avatar;
        buf.local_ms=ms;
        buf.local_id=self_;
        self.swim=buf.local_swim;
    }
    const auto entry = [&](size_t i) {
        if (i==used_) return self;
        Entry out=slots_[i].actor;
        if (decoration(out.type) && !locate(i,out,avatar ? &self : nullptr)) out.id=-1;
        return out;
    };
    const auto visual = [&](size_t i) -> const EntityVisual& {
        return visuals(i==used_ ? self_visual_.get() : slots_[i].art.get());
    };
    const auto prone=[](const Entry& e) {
        return e.swim>0 || swimming_pose(e.type,e.flags,e.pose);
    };
    const auto swimming=[&view,still_swim,ms](const Entry& e,Vec at,const PlayerSkin* skin) {
        // Both the ID offset and time feed the stroke phase. Phase zero
        // reaches forward with straight legs. Drawing still uses the real ID.
        return Swimmer(view,at,e.yaw,e.head_yaw,e.pitch,e.swim,
                       still_swim ? 0 : e.id,still_swim ? 0 : ms,skin && skin->slim,e.model_scale);
    };
    // Use identical anchors in culling, solid drawing and the later
    // transparency pass. Resolve from the current account's frame only.
    const auto attachments=[&](const Entry& e,const EntityVisual& art,Vec feet,auto&& submit) {
        const auto* gear=std::get_if<EntityVisual::Gear>(&art.pose);
        if (!gear || (!gear->head.id && !gear->hand[0].id && !gear->hand[1].id)) return;
        const auto* skin=player_skin(e.skin);
        const bool crouching=e.pose==5 || (e.flags&2);
        std::optional<Swimmer> swim;
        if (prone(e)) {
            swim=swimming(e,feet,skin);
            feet=swim->root;
        }
        const float h=swim ? Swimmer::height : gear_height(e.type,e.pose,e.half_scale,art);
        if (gear->head.id) {
            const auto body=swim ? swim->body : actor_axes(view,e.yaw);
            const auto head=swim ? swim->head : head_axes(view,*gear,e.type,e.yaw,e.head_yaw,e.pitch);
            submit(head_item(*gear,feet,h,e.type,body.scaled(e.model_scale),head.scaled(e.model_scale),
                             bool(swim),crouching),gear->head,true);
        }
        for (int slot=0;slot<2;++slot) if (gear->hand[slot].id)
            submit(hand_object(view,*gear,feet,h*e.model_scale,e.yaw,e.type,slot,e.model_scale,crouching,
                               skin && skin->slim,swim ? &*swim : nullptr),gear->hand[slot],false);
    };
    // Prepending in reverse keeps equal-depth ties in the same order as
    // pick_ray. Two stationary players can occupy exactly the same spot.
    for (size_t i = used_+bool(avatar); i-- > 0;) {
        const Entry& e = entry(i);
        if (i<used_ && e.id<0) continue;
        if (i<used_ && decoration(e.type) && vehicle(i)>=0) ++attachment_counts_.mounted;
        const Form shape = form(e.type, e.flags, e.pose, e.half_scale, e.model_scale);
        const auto& art=visual(i);
        const bool gear=has_gear(art);
        // The display's native hitbox is intentionally empty. Invisible
        // frames and living entities can still carry visible gear.
        if (!shape.radius && !(display_type(e.type) && !(e.flags&0x20)) &&
            !(frame_type(e.type) && art.item.id) && !gear) continue;
        if (e.type==156 && art.hook_owner>=0) has_hooks=true;
        if ((e.type==15 || e.type==51) && !e.block) continue;
        if (e.block && (e.type==15 || e.type==51 || e.type==132))
            if (const auto* state=block_model(e.block); state && state->hidden()) continue;
        if (e.type==72 && !art.item.id) continue;
        if (item_key(e.type)==8 && art.stack_known && !art.item.id) continue;
        // Subtract in double first to preserve sub-block motion at the border.
        float dx = float(e.x - eye_x), y = float(e.y - eye_y), dz = float(e.z - eye_z);
        if (flying_item(e.type)) {
            const auto& m=std::get<ItemMotion>(slots_[i].movement);
            if (m.hidden) continue;
            dx+=m.dx; y+=m.dy; dz+=m.dz;
        }
        if (e.type == egg_type && dx*dx+y*y+dz*dz < .35f*.35f) continue;
        const float x = -view.cy * dx - view.sy * dz;
        const float z = -view.sy * dx + view.cy * dz;
        // Rotating a hood or sleeve can extend beyond an axis-aligned
        // cylinder. Cull conservatively, then use actual face depths.
        const int mapped=species(e.type);
        const bool animal = mapped >= 0;
        const bool dressed = animal || explorer(e.type, shape);
        const auto meta=visible_mob(e.type,e.mob,e.half_scale==1);
        const auto layer=variant_layer(e.type,meta,preview_layers[e.type]);
        const bool imported=use_imported(layer,e.type,mapped,meta);
        float radius = imported ? shape.height * layer.radius :
            animal ? shape.height * 1.08f : dressed ? shape.radius * 1.22f : shape.radius;
        const float half = 0.5f * shape.height;
        float vertical = imported ? shape.height * layer.vertical :
            animal ? .74f*shape.height : half + (dressed ? shape.radius * .36f : 0);
        if (e.type==5 && imported && std::holds_alternative<EntityVisual::Gear>(art.pose)) {
            radius=std::max(radius,.7f*shape.height);
            vertical=std::max(vertical,.8f*shape.height);
        }
        if (prone(e)) {
            // Include the extended stroke and the standing end of a transition.
            radius=1.35f*e.model_scale;
            vertical=radius+std::abs((.9f-.6f*e.swim)*e.model_scale-half);
        }
        if (gear) {
            const float h=e.model_scale*(prone(e) ? Swimmer::height : gear_height(e.type,e.pose,e.half_scale,art));
            radius=std::max(radius,h);
            vertical=std::max(vertical,shape.height ? h : h*1.25f);
            gear_bounds(std::get<EntityVisual::Gear>(art.pose),h,half,radius,vertical);
        }
        if (minecart(e.type) && (e.block || cart_payload(e.type))) {
            radius=std::max(radius,.75f);
            vertical=std::max(vertical,1.f+.05f*std::abs(art.cart_offset-8));
        }
        ObjectBounds bounds{camera_point(view,x,y+half,z),
            {radius,radius*std::abs(view.sp)+vertical*std::abs(view.cp),
                    radius*std::abs(view.cp)+vertical*std::abs(view.sp)}};
        if (gear) {
            // A pack can shift a whole model several blocks away from its
            // marker. Use the identical pose for worker selection and draw.
            attachments(e,art,camera_point(view,x,y,z),[&](const DisplayObject& d,const auto&,bool head) {
                if (head && d.record) {
                    if (e.type==5) ++attachment_counts_.stands;
                    else ++attachment_counts_.wearers;
                }
                if (!d.visible) return;
                const auto extra=object_bounds(d,0);
                const Vec span=magnitude(extra.center-bounds.center)+extra.extent;
                bounds.extent={std::max(bounds.extent.x,span.x),std::max(bounds.extent.y,span.y),
                               std::max(bounds.extent.z,span.z)};
            });
        }
        if (display_type(e.type) || e.type==51 || e.type==132) {
            const Vec anchor=camera_point(view,x,y,z);
            const auto d=display_type(e.type) ?
                display_object(art,anchor,view,e.yaw,e.pitch,yaw,pitch) : falling_object(anchor,view);
            if (!d.visible) continue;
            if (e.type==72 && d.record) ++attachment_counts_.displays;
            bounds=object_bounds(d,e.block);
        } else if (e.type==71 && preview_objects.geometry) {
            if (auto record=mesh_for(art.item)) {
                const auto d=loose_item(record,camera_point(view,x,y,z),view,e.id,ms);
                bounds=object_bounds(d,0);
            }
        } else if (frame_type(e.type)) {
            bounds={camera_point(view,x,y,z),{.55f,.55f,.55f}};
        } else if (sprite_size(e.type) && layer.parts) {
            const float r=sprite_size(e.type)*.5f;
            bounds={camera_point(view,x,y+sprite_lift(e.type),z),{r,r,0}};
        } else if (shaft(e.type) && imported) {
            const float r=shape.height*std::hypot(layer.radius,layer.vertical);
            bounds={camera_point(view,x,y,z),{r,r,r}};
        }
        const float right=bounds.center.x, down=bounds.center.y, forward=bounds.center.z;
        radius=bounds.extent.x;
        const float extent_z=bounds.extent.z, extent_y=bounds.extent.y;
        const float lo = forward - extent_z, hi = forward + extent_z;
        if (hi < near_clip || lo > far_clip ||
            std::abs(right) > radius + hi * (width * 0.5f / focal) ||
            std::abs(down) > extent_y + hi * (height * 0.5f / focal)) continue;
        const float front_z = std::max(near_clip, lo);
        const auto xs = project_span(right, radius, front_z, hi, width);
        const auto ys = project_span(down, extent_y, front_z, hi, height);
        const int lines = std::min(ys.hi, rows) - ys.lo;
        if (lines <= 0 || xs.hi <= xs.lo) continue;
        const unsigned bin = lo<2 ? unsigned(std::max(0.f,(lo+2)*32)) :
                                   close_bins + unsigned((lo-2)*2);
        const auto cost = uint8_t(((xs.hi - xs.lo) * lines + cost_pixels - 1) / cost_pixels);
        const auto halves = uint8_t((xs.lo < Renderer::overlay_split ? 1 : 0) | (xs.hi > Renderer::overlay_split ? 2 : 0));
        total += cost;
        sides |= halves;
        visible_[i] = {x, y, z, bins[bin], halves};
        bins[bin] = uint16_t(i + 1);
    }

    std::memset(written_, 0, sizeof(written_));
    const bool dense=total>=480;
    if (dense) std::memset(covered_,0,sizeof(covered_));
    crosshair_ = {eye_x, eye_y, eye_z, yaw, pitch, far_clip, {-1, -1, -1, -1}};
    for (int j = height / 2 - 1; j <= height / 2; ++j) {
        for (int i = width / 2 - 1; i <= width / 2; ++i) {
            const float block = renderer.depth(i, j);
            if (!(block > 0)) crosshair_.depth = 0;
            else crosshair_.depth = std::min(crosshair_.depth, block);
        }
    }
    int flashes[16];
    unsigned num_flashes = 0;
    for (const auto& impact : impacts_)
        if (impact.id >= 0 && ms - impact.ms < 440) flashes[num_flashes++] = impact.id;
    const float camera_yaw = wrap(yaw);
    bool motion[2]{}, filtered[2]{};
    renderer.overlay(sides == 3 && total >= 45, [&](int first, int last) {
        Raster raster{renderer.depth_image(), view, out, depth_, written_, crosshair_.owner,
                      first, last, rows, dense ? covered_ : nullptr};
        const int mask = (first == 0 ? 1 : 0) | (last == width ? 2 : 0);
        // Per worker and frame. A hash match alone never skips an actor.
        uint16_t upright[512]{};
        // Defer translucent samples until all solid depth is known. Queue
        // only objects that actually contributed a partial-alpha pixel.
        uint16_t filters[capacity+1];
        unsigned pending=0;
        const auto draw_block=[&](size_t index,Vec anchor,int hand_owner=-1) {
            const auto& e=entry(index);
            const auto& art=visual(index);
            raster.needs_filter=false;
            raster.defer_filters=!raster.filter_pass;
            if (e.type==72) {
                const auto d=display_object(art,anchor,view,e.yaw,e.pitch,yaw,pitch);
                const bool mounted=index<used_ && vehicle(index)>=0;
                if (d.record) mesh_object(raster,d,-1,mounted);
                else if (const auto texture=icon_texture(art.item,mounted); texture.pixels)
                    panel(raster,d.origin,d.axes.x,d.axes.y*-1,texture,-1);
            } else if (e.type==71) {
                const auto d=loose_item(mesh_for(art.item),anchor,view,e.id,ms);
                mesh_object(raster,d,-1);
            } else if (frame_type(e.type)) {
                frame(raster,art,anchor,e.type==60,e.flags&0x20,e.id);
            } else if (e.type==15 || e.type==51 || e.type==132) {
                const auto d=e.type==15 ? display_object(art,anchor,view,e.yaw,e.pitch,yaw,pitch)
                                        : falling_object(anchor,view);
                block_object(raster,e.block,d.origin,d.axes,-1);
            } else {
                if (e.type==41 || minecart(e.type))
                    carried_block(raster,e.type,e.block,anchor,e.yaw,art.cart_offset,e.id);
                attachments(e,art,anchor,[&](const DisplayObject& d,const auto& item,bool head) {
                    // Only the original collision shape can pass the ray test.
                    // A hand covering it still belongs to the same actor.
                    const int owner=head ? -1 : hand_owner;
                    if (d.record) mesh_object(raster,d,owner,true);
                    else if (d.visible && !raster.filter_pass) {
                        const auto texture=icon_texture(item,true);
                        if (texture.pixels) panel(raster,d.origin,d.axes.x,d.axes.y*-1,texture,owner);
                    }
                });
            }
            raster.defer_filters=false;
            if (raster.needs_filter && !raster.filter_pass && pending<capacity+1)
                filters[pending++]=uint16_t(index);
        };
        if (extras) {
            raster.defer_filters=true;
            draw_decorations(raster,*extras,camera_yaw,ms);
            raster.defer_filters=false;
        }
        for (uint16_t head : bins) {
            while (head) {
                const size_t index=head-1;
                const Entry& e = entry(index);
                const Candidate& p = visible_[index];
                head = p.next;
                if (!(p.halves & mask)) continue;
                raster.hurt = std::find(flashes, flashes + num_flashes, e.id) != flashes + num_flashes;
                raster.animated=e.recent_motion || (e.swim>0 && (!still_swim || raster.hurt));
                const Form shape = form(e.type, e.flags, e.pose, e.half_scale, e.model_scale);
                const auto& art=visual(index);
                const auto anchor=camera_point(view,p.right,p.up,p.forward);
                if (e.type==72 || frame_type(e.type) || (e.type==71 && mesh_for(art.item)) ||
                    e.type==15 || e.type==51 || (e.type==132 &&
                    (e.block!=tnt_state || block_model(e.block) || !preview_layers[e.type].parts))) {
                    draw_block(index,anchor);
                    continue;
                }
                if (item_key(e.type)==8) {
                    const auto item=object_item(e.type,art);
                    auto texture=icon_texture(item);
                    if (!texture.pixels && e.type==egg_type) texture={egg_fallback.texels,8};
                    if (texture.pixels) {
                        raster.item(camera_point(view,p.right,p.up+shape.height*.5f,p.forward),
                                    shape.height,texture.pixels,texture.edge);
                        continue;
                    }
                }
                const int animal = species(e.type);
                const auto* worn=std::get_if<EntityVisual::Gear>(&art.pose);
                if ((worn && (worn->head.id || worn->hand[0].id || worn->hand[1].id)) ||
                    (e.type==41 && e.block) || minecart(e.type))
                    draw_block(index,anchor,shape.radius ? e.id : -1);
                if (prone(e)) {
                    const auto* skin=player_skin(e.skin);
                    const auto pose=swimming(e,anchor,skin);
                    if (has_gear(art))
                        draw_gear(raster,std::get<EntityVisual::Gear>(art.pose),pose.root,Swimmer::height*e.model_scale,
                                  e.yaw,e.head_yaw,e.pitch,e.type,shape.radius ? e.id : -1,&pose);
                    if (shape.radius) pose.draw(raster,e.id,skin);
                    continue;
                }
                if (has_gear(art)) {
                    const auto& gear=std::get<EntityVisual::Gear>(art.pose);
                    const float h=gear_height(e.type,e.pose,e.half_scale,art)*e.model_scale;
                    draw_gear(raster,gear,anchor,h,e.yaw,e.head_yaw,e.pitch,e.type,shape.radius ? e.id : -1);
                    if (!shape.radius) continue;
                }
                const auto meta=visible_mob(e.type,e.mob,e.half_scale==1);
                const auto layer=variant_layer(e.type,meta,preview_layers[e.type]);
                if (use_imported(layer,e.type,animal,meta)) {
                    if (e.type==5) {
                        stand_layer(raster,layer,art,anchor,shape.height,e.yaw,e.id);
                        continue;
                    }
                    if (sprite_size(e.type) || item_key(e.type)==8) {
                        // ALY1 stores compatible crossed planes. Sample the
                        // unmirrored +Z face once, aligned with the camera.
                        const float edge=sprite_size(e.type);
                        const float lift=edge ? sprite_lift(e.type) : shape.height*.5f;
                        const auto center=camera_point(view,p.right,p.up+lift,p.forward);
                        raster.item(center,edge ? edge : shape.height,layer.part(0).pixels+320,8);
                        continue;
                    }
                    if (e.type==93) {
                        // Hanging art uses +X toward the viewer's right.
                        rigid_layer(raster,layer,hanging_axes(view,art.facing),anchor,shape.height,e.id);
                        continue;
                    }
                    if (shaft(e.type)) {
                        // The ALY1 shaft points down local +Z, pivot (0,.5,0).
                        // Unlike actors its positive pitch points upward.
                        auto axes=oriented(view,-e.yaw,-e.pitch);
                        axes.x=axes.x*-1;
                        rigid_layer(raster,layer,axes,anchor-axes.y*(shape.height*.5f),shape.height,e.id);
                        continue;
                    }
                    const OutfitColors dye(e.id);
                    draw_layer(layer,view,camera_yaw,p.right,p.up,p.forward,shape.height,
                               e.yaw,e.head_yaw,e.pitch,[&](const Piece& part) { raster.piece(part,e.id,dye); });
                    continue;
                }
                if (animal >= 0 || explorer(e.type, shape)) {
                    // The six upright boxes are opaque even for a zero skin
                    // texel. At equal depth the first writer keeps ownership.
                    // Gear was drawn independently above. Swimmers and
                    // cutout models never enter this cache.
                    if (dense && animal<0) {
                        const auto bits=[](float f) { return std::bit_cast<uint32_t>(f); };
                        const unsigned key=bits(p.right)*7u+bits(p.forward)*11u+bits(e.yaw);
                        auto& last=upright[key*2654435761u>>23];
                        if (last) {
                            const auto& prev=entry(last-1);
                            const auto& q=visible_[last-1];
                            if (p.right==q.right && p.forward==q.forward && p.up==q.up &&
                                prev.yaw==e.yaw && prev.pitch==e.pitch && prev.head_yaw==e.head_yaw &&
                                prev.type==e.type && prev.flags==e.flags && prev.pose==e.pose &&
                                prev.half_scale==e.half_scale && prev.model_scale==e.model_scale &&
                                prev.skin==e.skin) continue;
                        }
                        last=uint16_t(index+1);
                    }
                    const OutfitColors dye(e.id);
                    outfit(view, camera_yaw, p.right, p.up, p.forward, shape, e.yaw, e.head_yaw, e.pitch, animal,
                           [&](const Piece& part) { raster.piece(part, e.id, dye); }, player_skin(e.skin),
                           mob_texture(e.type,animal,meta));
                    continue;
                }
                for (int i = 0; i <= int(shape.paired); ++i) {
                    const Volume v = shape.volume(i);
                    const float direction = i ? e.head_yaw : e.yaw;
                    const Paint material(e.type, v.part, (direction - camera_yaw) * radians,
                                         i ? e.pitch * radians : 0.0f);
                    raster.paint(p.right, p.up, p.forward, v, e.id, material);
                }
            }
        }
        motion[first!=0]=raster.visible_motion;
        raster.animated=false;
        // A line can intersect the viewport even when both endpoints lie
        // outside it. Resolve the current owner, never a stale dense index.
        if (has_hooks) for (size_t i=0;i<used_;++i) {
            const auto& hook=slots_[i].actor;
            if (hook.type!=156 || (hook.flags&0x20)) continue;
            const int owner=visual(i).hook_owner;
            if (owner<0) continue;
            const auto origin=[&](const Entry& actor) {
                return camera_axes(view,{float(actor.x-eye_x),float(actor.y-eye_y),float(actor.z-eye_z)});
            };
            const Vec hook_pos=origin(hook);
            if (owner==self_ && !avatar) {
                // First-person rod tip in camera space, below the horizon.
                const auto* held=std::get_if<EntityVisual::Gear>(&visual(used_).pose);
                const bool offhand=held && held->hand[0].id!=1053 && held->hand[1].id==1053;
                const bool left=held && (held->left_handed!=offhand);
                fishing_line(raster,hook_pos,{left ? -.33f : .33f,.19f,.55f});
                continue;
            }
            const auto ref=owner==self_ ? used_+1 : reference(owner);
            if (!ref) continue;
            const auto& player=entry(ref-1);
            if (player.type!=155 || (player.flags&0x20)) continue;
            const auto& equipment=visual(ref-1);
            const auto* gear=std::get_if<EntityVisual::Gear>(&equipment.pose);
            const float h=form(155,player.flags,player.pose,player.half_scale,player.model_scale).height;
            const Vec feet=origin(player);
            Vec rod;
            constexpr unsigned rod_item=1053;
            if (gear && (gear->hand[0].id==rod_item || gear->hand[1].id==rod_item)) {
                const int slot=gear->hand[0].id==rod_item ? 0 : 1;
                std::optional<Swimmer> pose;
                const auto* skin=player_skin(player.skin);
                if (prone(player)) pose=swimming(player,feet,skin);
                const auto held=hand_object(view,*gear,pose ? pose->root : feet,
                    pose ? Swimmer::height*player.model_scale : h,player.yaw,155,slot,
                    player.model_scale,player.pose==5 || (player.flags&2),skin && skin->slim,
                    pose ? &*pose : nullptr);
                const bool left=gear->left_handed!=bool(slot);
                // Use the usual diagonal tip in the same local coordinates
                // as the rendered rod. A sprite is centred, a mesh isn't.
                rod=held.origin+held.axes.map(held.record ? Vec{left ? .14f : .86f,.86f,.5f}
                                                           : Vec{.36f,.36f,0});
            } else {
                const auto body=oriented(view,player.yaw,0);
                rod=feet+body.map({gear && gear->left_handed ? .19f : -.19f,.66f,.44f})*h;
            }
            fishing_line(raster,hook_pos,rod);
        }
        // Alpha blending leaves depth untouched. Diagnostic lines, including
        // hitboxes, do mark written and need no special handling.
        filtered[first!=0]=pending!=0;
        raster.filter_pass=true;
        raster.defer_filters=false;
        raster.hurt=false;
        if (extras) draw_decorations(raster,*extras,camera_yaw,ms);
        while (pending) {
            const size_t index=filters[--pending];
            const auto& p=visible_[index];
            const int id=entry(index).id;
            raster.hurt=std::find(flashes,flashes+num_flashes,id)!=flashes+num_flashes;
            draw_block(index,camera_point(view,p.right,p.up,p.forward));
        }
        // A local diagnostic, after all solid geometry. Never label an
        // invisible actor or let a wire edge confer a crosshair hit.
        if (hitbox_stride) {
            const int stroke=std::max(width>=960 ? 2 : 1,int(std::min(hitbox_stride,4u)));
            for (uint16_t head:bins) while (head) {
                const size_t i=head-1;
                const Candidate& p=visible_[i];
                head=p.next;
                const auto& e=entry(i);
                if (i<used_ && e.id<0) continue;
                const auto box=form(e.type,e.flags,e.pose,e.half_scale,e.model_scale);
                if (!box.radius || !box.height || display_type(e.type)) continue;
                const Vec at=camera_point(view,p.right,p.up,p.forward);
                collision_box(raster,at,box,i==used_,stroke);
            }
        }
    });
    coverage_ = extras || filtered[0] || filtered[1] ? Coverage::full : Coverage::masked;
    visible_motion_=motion[0] || motion[1];
}

int Entities::pick_ray(const void* context, double x, double y, double z,
                       double dx, double dy, double dz, double reach) {
    return context ? static_cast<const Entities*>(context)->ray_target(x,y,z,dx,dy,dz,reach,false) : -1;
}

int Entities::inspect_ray(const void* context, double x, double y, double z,
                          double dx, double dy, double dz, double reach) {
    return context ? static_cast<const Entities*>(context)->ray_target(x,y,z,dx,dy,dz,reach,true) : -1;
}

int Entities::label(int id, uint16_t& item, double* pos) {
    const uint16_t ref = *link(id);
    if (!ref) return -1;
    Entry e = slots_[ref-1].actor;
    item = flying_item(e.type) ? object_item(e.type,visuals(slots_[ref-1].art.get())).id : 0;
    if (pos) {
        locate(ref-1,e);
        pos[0]=e.x; pos[1]=e.y; pos[2]=e.z;
    }
    return e.type;
}

int Entities::ray_target(double x, double y, double z,
                         double dx, double dy, double dz, double reach, bool items) const {
    if (!position_ok(x, y, z) || !std::isfinite(reach) || reach <= 0 ||
        !(std::abs(dx * dx + dy * dy + dz * dz - 1.0) < 0.0001)) return -1;
    const float rx = float(dx), ry = float(dy), rz = float(dz);
    float best = float(std::min(reach, double(far_clip)));
    int result = -1;
    for (size_t i = 0; i < used_; ++i) {
        Entry e = slots_[i].actor;
        if (models[e.type].style < Vehicle && !(items && e.type == drop_type)) continue;
        const Form shape = form(e.type, e.flags, e.pose, e.half_scale, e.model_scale);
        if (!shape.radius || (decoration(e.type) && !locate(i,e))) continue;
        float cx = float(e.x - x), cy = float(e.y - y), cz = float(e.z - z);
        if (e.type == drop_type) {
            const auto& m=std::get<ItemMotion>(slots_[i].movement);
            if (m.hidden) continue;
            cx+=m.dx; cy+=m.dy; cz+=m.dz;
        }
        const bool animal = species(e.type) >= 0;
        const bool dressed = animal || explorer(e.type, shape);
        const float pad = animal ? shape.height : dressed ? .36f * shape.radius : 0;
        if (std::abs(cx) > best + shape.radius + pad || std::abs(cz) > best + shape.radius + pad ||
            cy > best || cy + shape.height + pad < -best) continue;
        if (swimming_pose(e.type,e.flags,e.pose)) {
            // The stroke can extend beyond the low, axis-aligned player box.
            // Never make an extended hand a new interaction target.
            constexpr BodyAxes axes{{{1,0,0},{0,1,0},{0,0,1}}};
            const float half=shape.height*.5f;
            const Piece box{axes,{cx,cy+half,cz},{shape.radius,half,shape.radius},Panel::jacket};
            const float t=piece_hit(box,{rx,ry,rz},best);
            if (t<best) { best=t; result=e.id; }
            continue;
        }
        if (dressed) {
            // The zero-yaw camera's right vector points toward world -X.
            outfit(View(0, 0), 0, -cx, cy, cz, shape, e.yaw, e.head_yaw, e.pitch, species(e.type),
                   [&](const Piece& piece) {
                       const float t = piece_hit(piece, {-rx, -ry, rz}, best);
                       if (t < best) {
                           best = t;
                           result = e.id;
                       }
                   });
            continue;
        }
        for (int part = 0; part <= int(shape.paired); ++part) {
            const Volume v = shape.volume(part);
            const float scale = v.radius / v.vertical;
            const float sy = (cy + v.center) * scale;
            const float c = cx * cx + sy * sy + cz * cz - v.radius * v.radius;
            if (c <= 0) continue;
            const float up = ry * scale;
            const float t = front(rx * rx + up * up + rz * rz, cx * rx + sy * up + cz * rz, c);
            if (t >= near_clip && t < best) {
                best = t;
                result = e.id;
            }
        }
    }
    return result;
}

int Entities::pick(double x, double y, double z, float yaw, float pitch, float max_distance) const {
    const Crosshair& last = crosshair_;
    if (last.depth <= 0 || !std::isfinite(max_distance) || max_distance <= 0 ||
        last.x != x || last.y != y || last.z != z || last.yaw != yaw || last.pitch != pitch)
        return -1;
    const View view(yaw, pitch);
    const int id = pick_ray(this, x, y, z, -view.sy * view.cp, -view.sp, view.cy * view.cp,
                            std::min(max_distance, last.depth));
    // Continuous center (80,60) lies between four samples. Require at least
    // one actually visible pixel as well as a geometric center-ray hit.
    for (int owner : last.owner) if (owner == id) return id;
    return -1;
}

}  // namespace mc
