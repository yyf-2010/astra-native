#pragma once
#include "renderer.hpp"
#include "native_memory.hpp"
#include "mob_variants.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <variant>

namespace mc {

class Renderer;
class World;
struct BlockDecorations;

// Set on the thread calling Entities::draw. Each frame shares one setting
// with both overlay workers. New render threads use animated strokes.
void set_preview_swim_static(bool enabled);

struct PlayerSkin { uint64_t key; uint16_t pixels[6*6*64]; bool slim; };
inline std::atomic<const PlayerSkin*> player_skins[128]{};
inline size_t skin_bucket(uint64_t key) { return size_t(key ^ (key >> 32)) & 127; }
inline const PlayerSkin* player_skin(uint64_t key) {
    if (!key) return nullptr;
    const size_t start = skin_bucket(key);
    for (unsigned i=0; i<128; ++i) {
        const auto* skin = player_skins[(start+i)&127].load();
        if (!skin || skin->key == key) return skin;
    }
    return nullptr;
}
inline uint64_t skin_key(const uint8_t* uuid) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i=0; i<16; ++i) h = (h ^ uuid[i])*0x100000001b3ull;
    return h ? h : 1;
}
constexpr unsigned item_texture_count = 1505;
constexpr unsigned crafting_texture = item_texture_count;
constexpr unsigned texture_count = crafting_texture + 4;
struct ItemTile { uint16_t texels[64]; };
using ItemCache = std::atomic<const ItemTile*>;
inline ItemCache* item_tiles = nullptr;
inline const ItemTile* item_tile(unsigned id) {
    return item_tiles && id < texture_count ? item_tiles[id].load() : nullptr;
}

// The order of data-driven registries belongs to the connection. Keep only
// recognized numeric assignments, never borrowed names or a global mapping.
class EntityVariantIds {
public:
    void add(std::string_view registry, int index, std::string_view resource);
    uint16_t lookup(int entity, int index) const;
private:
    struct Mapping { uint16_t index; uint8_t entity, variant; };
    Mapping entries_[128]{}; // 34 animal variants plus the 51 vanilla paintings.
    unsigned count_ = 0;
};

struct EntityVisual;

// The simulation owns the authoritative instance. The renderer snapshots
// it under the owner lock, then uses the separate frame without that lock.
class Entities {
public:
    // Hard ceiling only. Active storage grows with the population and is
    // released on a world change; idle sessions don't reserve 4096 slots.
    static constexpr size_t capacity = 4096;

    Entities();
    ~Entities();
    Entities(const Entities&) = delete;
    Entities& operator=(const Entities&) = delete;

    // Call on Play login and world changes. ID 0 is valid, -1 means no self.
    void reset(int self_id, const EntityVariantIds& variants = {});
    void release_preview() { scratch_.reset(); tracks_.reset(); crosshair_.depth=0; }
    bool presenting() const { return tracks_.p!=nullptr; }
    bool capture(Entities& frame,uint32_t ms);
    // Restore previous overlay runs before capture/draw replaces the mask.
    void restore_overlay(uint16_t* dst, const uint16_t* terrain, int first, int end) const;
    bool visible_motion() const { return visible_motion_; }
    // Aggregate render paths before screen culling. No IDs, model names,
    // positions or packet data. Read on the preview owner after draw().
    struct AttachmentCounts {
        uint16_t stands=0, wearers=0, displays=0, mounted=0;
    };
    AttachmentCounts attachment_counts() const { return attachment_counts_; }
    int self_air() const { return self_air_; }
    static constexpr bool handles(int packet) {
        return packet == 0x01 || packet == 0x23 || (packet >= 0x33 && packet <= 0x36)
            || packet == 0x4b || packet == 0x51 || packet == 0x61 || packet == 0x63
            || packet == 0x64 || packet == 0x69 || packet == 0x7b;
    }
    // One decoded clientbound Play body, including its VarInt packet ID.
    // False for malformed or unsupported data. A valid update to an unknown
    // ID (including self or a replaced entity) is consumed without insertion.
    bool ingest(const uint8_t* data, size_t n, uint16_t* drop = nullptr, uint32_t ms = 0);
    void advance_items(const World&,uint32_t ms = 0);
    void hurt(int id, uint32_t ms);
    void scale(int id,float value);
    size_t count() const { return used_; }
    uint32_t evictions() const { return evictions_; }
    struct Avatar { double x,y,z; float yaw,pitch; uint64_t skin; uint8_t pose; };
    int label(int id, uint16_t& item, double* position = nullptr);

    // After Renderer::render with the same camera, before drawing the HUD.
    // Draws only into the native RGB565 frame supplied by the caller.
    void draw(const Renderer&, double eye_x, double eye_y, double eye_z,
              float yaw, float pitch, uint16_t* out, uint32_t ms = 0, const Avatar* avatar = nullptr,
              const BlockDecorations* extras = nullptr, unsigned hitbox_stride = 0) const;

    // Crosshair query on the last matching draw. -1 for no visible target.
    // Limit reach to the first blocking terrain or unloaded cell as well.
    int pick(double eye_x, double eye_y, double eye_z,
             float yaw, float pitch, float max_distance) const;

    // Direct Player::EntityPicker adapter for input between frames. Requires
    // a normalized direction and reach ALREADY clipped by Player's world ray.
    static int pick_ray(const void* context, double x, double y, double z,
                        double dx, double dy, double dz, double reach);
    static int inspect_ray(const void* context, double x, double y, double z,
                           double dx, double dy, double dz, double reach);

private:
    struct Entry {
        double x, y, z;
        uint64_t skin;
        int32_t id;
        float yaw, pitch, head_yaw;
        uint8_t type, flags, pose, half_scale;
        uint16_t next, block; // Global state for carried, falling and displayed blocks.
        MobVariant mob{};
        float swim=0;
        bool recent_motion=false;
        float model_scale=1;
    };
    struct Candidate {
        float right, up, forward;
        uint16_t next;
        uint8_t halves;
    };
    struct Crosshair {
        double x, y, z;
        float yaw, pitch, depth;
        int owner[4];
    };

    // Dense active prefix. Hash links are one-based, zero terminates a chain.
    static constexpr unsigned buckets = 4096;
    struct ItemMotion {
        float dx = 0, dy = 0, dz = 0;
        float vx = 0, vy = 0, vz = 0;
        unsigned ticks = 0;
        bool hidden = false;
    };
    // Only stands and displays ride visual anchors. They never run dropped
    // item physics, so share that storage. On release, keep the last anchor
    // separately from the base for the next relative network movement.
    struct Passenger {
        double x=0,y=0,z=0;
        int32_t vehicle=-1;
    };
    struct Slot {
        Entry actor{};
        // Immutable across presentation frames. Sparse for most entities.
        std::shared_ptr<const EntityVisual> art;
        std::variant<ItemMotion,Passenger> movement{ItemMotion{}};
    };
    struct Interval {
        uint32_t start=0, duration=0;
        float remaining(uint32_t now) const;
        void begin(uint32_t now);
    };
    struct Track {
        Interval position,rotation,head,swimming;
        float dx=0,dy=0,dz=0,yaw=0,pitch=0,head_yaw=0;
        float swim=0;
        void move(float x,float y,float z,uint32_t now);
        void turn(const Entry& old,const Entry& next,uint32_t now);
        void sample(Entry& out,uint32_t now) const;
    };
    struct Tracks { Track items[capacity]; };
    External<Tracks,true> tracks_;
    std::unique_ptr<Slot[]> slots_;
    size_t allocated_ = 0;
    bool reserve(size_t count);
    std::shared_ptr<const EntityVisual> self_visual_;
    EntityVariantIds variants_{};
    uint16_t heads_[buckets]{};
    static unsigned bucket(int32_t id);
    uint16_t* link(int32_t id);
    uint16_t reference(int32_t id) const;
    size_t mounted_=0;
    int vehicle(size_t index) const;
    bool passengers(int id,const uint8_t* data,size_t n);
    void detach(size_t index);
    void unlink_mounts(int id);
    bool locate(size_t index,Entry& actor,const Entry* self=nullptr,unsigned depth=0) const;
    int ray_target(double x, double y, double z, double dx, double dy, double dz, double reach, bool items) const;
    void erase(int32_t id);
    size_t used_ = 0, victim_ = 0;
    int self_ = -1;
    uint8_t self_flags_=0;
    uint16_t self_air_=300;
    uint32_t evictions_ = 0;
    struct Impact { int id = -1; uint32_t ms = 0; };
    Impact impacts_[16]{};
    unsigned impact_next_ = 0;

    // Only the preview uses pixel-sized storage. Retain model state in idle mode.
    struct Scratch {
        float depth[Renderer::width * Renderer::height];
        uint16_t written[Renderer::width * Renderer::height / 16];
        float covered[Renderer::width / 16 * ((Renderer::height + 7) / 8)];
        Candidate visible[capacity+1];
        float local_swim=-1;
        uint32_t local_ms=0;
        int local_id=-1;
        Avatar last_avatar{};
    };
    mutable External<Scratch,true> scratch_;
    mutable Crosshair crosshair_{};
    enum class Coverage : uint8_t { empty, masked, full };
    mutable Coverage coverage_ = Coverage::empty;
    mutable bool visible_motion_=false;
    mutable AttachmentCounts attachment_counts_{};
};

static_assert(sizeof(Entities) <= 100000, "idle entity budget");

}  // namespace mc
