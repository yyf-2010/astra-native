#include "flight_stage.h"
#include "scene.hpp"
#include "item_preview.hpp"
#include "preview_hud.hpp"
#include "block_motion.hpp"
#include "play_login.hpp"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>
namespace mc::live {
namespace {
constexpr auto ok = PlayHandling::accepted, bad = PlayHandling::malformed,
               skip = PlayHandling::unsupported;
constexpr int meters_top = Inventory::hotbar_top - 8;
constexpr size_t backdrop_bytes = Renderer::width * Renderer::scale * Inventory::hotbar_top * sizeof(uint16_t);
bool survival(const View& v) { return v.mode == 0 || v.mode == 2; }
// Sound-holder IDs in the Java 1.21.11 registry.
struct BlockSounds { unsigned step, broken, placed; };
constexpr unsigned splash = 1259, heavy_splash = 1260, swim_stroke = 1261;
unsigned default_skin(const uint8_t* uuid) {
    uint32_t hash = 0;
    for (unsigned n=0; n<16; ++n) hash ^= uint32_t(uuid[n]) << (24-8*(n%4));
    const int64_t signed_hash = int64_t(hash) - (hash >> 31)*INT64_C(4294967296);
    return unsigned((signed_hash%18+18)%18);
}
BlockSounds block_sounds(uint16_t state) {
    // The renderer groups colored masonry with cloth by palette. Audio uses
    // the 774 state ranges to distinguish those blocks.
    if ((state >= 14828 && state <= 14843) ||
        (state >= 14764 && state <= 14827) ||
        (state >= 11242 && state <= 11257) || state == 12710)
        return {1544,1536,1541};
    if (state >= 14844 && state <= 14859) return {1340,1336,1339};
    if ((state >= 10 && state <= 12) || state == 124 || state == 6745 ||
        (state >= 5118 && state <= 5125)) return {732,728,731};
    if (state == 27720) return {969,965,968};
    if (state == 6797) return {1451,1450,1452};
    if (state == 6798) return {1456,1455,1457};
    switch (block_visual(state).material) {
    case Material::Earth: case Material::Turf: case Material::Leaves: return {727,723,726};
    case Material::Bark: case Material::Boards: case Material::Chest: case Material::Crafting:
    case Material::Torch: return {1784,1780,1783};
    case Material::Sand: return {1340,1336,1339};
    case Material::Snow: return {1517,1508,1516};
    case Material::Glass: return {694,690,693};
    case Material::Fabric: case Material::Mat: return {1789,1785,1788};
    case Material::Metal: return {941,935,938};
    default: return {1544,1536,1541};
    }
}
bool player_information(In packet, Runtime* receiver) {
    uint8_t actions;
    int32_t count;
    if (!packet.byte(actions) || !packet.count(count,1024)) return false;
    for (int32_t i=0; i<count; ++i) {
        PlayerInfo info{packet.p,actions};
        if (!packet.skip(16)) return false;
        std::string_view texture;
        if (actions & 1) {
            int32_t properties;
            if (!packet.string(info.name,64) || !packet.count(properties,64)) return false;
            while (properties--) {
                std::string_view key, value, signature;
                bool signed_value;
                if (!packet.string(key,128) || !packet.string(value,32767) ||
                    !packet.flag(signed_value) || (signed_value && !packet.string(signature,32767)))
                    return false;
                if (key=="textures" && value.size() <= 880 &&
                    value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")
                       == value.npos) texture = value;
            }
        }
        if (actions & 2) {
            bool initialized;
            int32_t size;
            if (!packet.flag(initialized)) return false;
            if (initialized && (!packet.skip(24) || !packet.count(size,8192) || !packet.skip(size) ||
                                !packet.count(size,8192) || !packet.skip(size))) return false;
        }
        int32_t value;
        bool flag;
        if (((actions & 4) && !packet.var(value)) ||
            ((actions & 8) && !packet.flag(info.listed)) ||
            ((actions & 16) && !packet.var(info.latency))) return false;
        if (actions & 32) {
            if (!packet.flag(flag)) return false;
            if (flag) {
                info.display=packet;
                if (!packet.nbt()) return false;
                info.display.n-=packet.n;
            }
        }
        if (((actions & 64) && !packet.var(info.order)) || ((actions & 128) && !packet.flag(flag))) return false;
        if (receiver) receiver->player_info(info);
        if (receiver && (actions & 1)) {
            const uint64_t key = skin_key(info.uuid);
            // The preview thread owns pixel lifetimes. Dedupe references on
            // the controller side, never dereference its cache on this thread.
            receiver->skin_profile(key, default_skin(info.uuid), texture);
        }
    }
    return !packet.n;
}
void wipe(void* p, size_t n) {
    volatile auto* q = static_cast<volatile unsigned char*>(p);
    while (n--)
        *q++ = 0;
}
uint16_t map_color(uint8_t id) {
    // Map data uses a material index and four brightness variants.
    static constexpr uint16_t base[] = {
        0x2945, 0x7d89, 0xf74b, 0xc618, 0xf800, 0x9d1f, 0xa534, 0x0380, 0xffff, 0xa515, 0x9b85,
        0x8430, 0x423f, 0x93c8, 0xffd9, 0xdb88, 0xb278, 0x651b, 0xe6c6, 0x7d05, 0xd3d3, 0x4a49,
        0x9492, 0x23f2, 0x82b6, 0x31d3, 0x7ae5, 0x5486, 0xb145, 0x1082, 0xfd60, 0x4f9d, 0x2149,
        0x0d68, 0x7425, 0x6184, 0xbcb1, 0xa34a, 0x936e, 0x7371, 0xbc07, 0x7567, 0xb2ca, 0x39c5,
        0x83ed, 0x52ed, 0x7a8b, 0x422e, 0x5a48, 0x5325, 0x89c4, 0x2984, 0xb186, 0x6449, 0x6ba6,
        0x48d2, 0x3a38, 0x3a52, 0x12d4, 0x2771, 0x2993, 0xd9a9, 0x632c, 0xe532};
    static constexpr unsigned shade[] = {180, 220, 255, 135};
    uint16_t c = base[id >> 2];
    unsigned s = shade[id & 3];
    return uint16_t((((c >> 11) * s / 255) << 11) | ((((c >> 5) & 63) * s / 255) << 5) |
                    ((c & 31) * s / 255));
}
} // namespace
bool Scene::init(const Renderer::Dispatcher* dispatch) {
    player_.set_inventory(&inventory_);
    player_.set_entity_picker(&entities_, Entities::pick_ray);
    if (!renderer_.init(dispatch)) return false;
    // Optional. Low memory simply falls back to the ordinary rendering path.
    backdrop_.saved = false;
    backdrop_.pixels.alloc_preview(backdrop_bytes);
    return true;
}
bool Scene::init_headless(size_t world_limit, int world_radius, bool p4_disk_window) {
    if (world_limit < 2u * 1024 * 1024 || world_limit > 20u * 1024 * 1024 ||
        world_radius < 1 || world_radius > 12)
        return false;
    player_.set_inventory(&inventory_);
    player_.set_entity_picker(&entities_, Entities::pick_ray);
    headless_ = true;
    // Match P4's retained border across centre changes without requesting
    // more chunks from the server. Fall back to the smaller RAM limits.
    constexpr size_t p4_limit = 20u * 1024 * 1024;
    const bool disk=terrain_.disk_cache(p4_disk_window ? p4_limit : world_limit);
    world_limit_ = disk && p4_disk_window ? p4_limit : world_limit;
    world_radius_ = disk && p4_disk_window ? 12 : world_radius;
    notice("CACHE", !disk ? "memory" : p4_disk_window ? "p4-disk" : "disk");
    return true;
}
bool Scene::can_look() const {
    return loaded_ && health_ > 0 && !show_inventory_ && !inventory_.menu_open() &&
           !show_map_ && !sign_.active();
}

View Scene::position_at(uint64_t now) const {
    View v = pose_;
    // A late tick just holds its final position. Never travel through a wall
    // or beyond a cliff by extrapolating the local velocity.
    if (step_us_ && now - step_us_ < 50000) {
        const double t = double(now - step_us_) * (1.0 / 50000);
        v.x = from_.x + (v.x - from_.x) * t;
        v.y = from_.y + (v.y - from_.y) * t;
        v.z = from_.z + (v.z - from_.z) * t;
        v.eye = from_.eye + (v.eye - from_.eye) * t;
    }
    return v;
}

void PreviewTurn::sample(View& view, uint64_t now) {
    const float current_yaw=view.yaw, current_pitch=view.pitch;
    // The gateway admits about 30 mouse updates per second. Only at a
    // sustained higher rendering cadence, show the angular midpoint for
    // one frame. Skip stalls, catch-up requests and abrupt corrections.
    const uint64_t gap=now-time;
    if (time && gap>=8000 && gap<24000) {
        const float dx=std::remainder(current_yaw-yaw,360.f);
        const float dy=current_pitch-pitch;
        if (std::abs(dx)<60 && std::abs(dy)<60) {
            view.yaw-=dx*.5f;
            view.pitch-=dy*.5f;
        }
    }
    time=now;
    yaw=current_yaw;
    pitch=current_pitch;
}

View Scene::frame_view(bool rendering) {
    Lock l(pose_lock_);
    const auto now=runtime_.frame_time_us();
    View v = position_at(now);
    if (allow_look_) {
        // A network tick may have taken its input but still be sending data.
        // Apply that turn first, then preview only the unconsumed motion.
        if (turning_x_ || turning_y_) Player::turn(v.yaw, v.pitch, turning_x_, turning_y_);
        int dx = 0, dy = 0;
        runtime_.pending_look(dx, dy);
        if (dx || dy) Player::turn(v.yaw, v.pitch, dx, dy);
        if (rendering && headless_) preview_turn_.sample(v,now);
    }
    return v;
}

void Scene::publish(Change change) {
    View v{player_.x,   player_.y, player_.z, player_.eye_y(), player_.yaw,      player_.pitch, health_,
           experience_, food_,     mode_,     player_.slot,    player_.grounded, loaded_,
           player_.mining_fill(), player_.in_water(), player_.swimming(), camera_, avatar_skin_, level_,
           experience_known_, entities_.self_air(),
           loaded_ && player_.eyes_underwater(terrain_), saturation10_};
    if (v.loaded && (!stats_.view.loaded || stats_.view.slot != v.slot || stats_.view.camera != v.camera)) {
        const char focus[] = {char('0' + v.slot), ' ', char('0' + v.camera), 0};
        notice("FOCUS", focus);
    }
    if (!v.loaded) last_held_id_=-1;
    if (headless_ && v.loaded) {
        const auto& item=inventory_.hotbar(v.slot);
        const int id=item.empty() ? 0 : item.id;
        if (last_held_id_!=id || stats_.view.slot!=v.slot) {
            last_held_id_=id;
            char held[32];
            std::snprintf(held,sizeof(held),"%d %d",v.slot,id);
            notice("HELD_ITEM",held);
        }
    }
    stats_.view = v;
    Lock l(pose_lock_);
    if (!can_look() || !pose_.loaded || pose_.camera!=v.camera || change==Change::teleport)
        preview_turn_={};
    if (!pose_.loaded || !v.loaded || change == Change::teleport) {
        step_us_ = 0;
    } else if (change == Change::step) {
        const auto now = runtime_.frame_time_us();
        from_ = position_at(now);
        step_us_ = (from_.x != v.x || from_.z != v.z || from_.eye != v.eye ||
                    from_.y != v.y) ? now : 0;
    }
    allow_look_ = can_look();
    turning_x_ = turning_y_ = 0;
    pose_ = v;
}
void Scene::stats(const Statistics& m, size_t received, size_t requested) {
    stats_.columns = terrain_.columns();
    stats_.world_bytes = terrain_.bytes();
    stats_.entities = entities_.count();
    stats_.inventory_errors = inventory_.rejected();
    stats_.menu = show_inventory_ || inventory_.menu_open();
    stats_.cache_drops = terrain_.dropped();
    if (loaded_) {
        char xyz[128];
        const auto& v = stats_.view;
        snprintf(xyz, sizeof(xyz), "%.2f %.2f %.2f %.1f %.1f", v.x,v.y,v.z,v.yaw,v.pitch);
        notice("POSITION",xyz);
    }
    runtime_.stats(m, received, requested);
    stats_.tick_gap_us = 0;
    stats_.lock_us = stats_.ingest_us = 0;
}
void Scene::player_uuid(const uint8_t* uuid) {
    avatar_skin_ = skin_key(uuid);
    avatar_default_ = default_skin(uuid);
}
void Scene::set_pack(const ServerPack* pack) {
    Lock l(hud_lock_);
    pack_ = pack;
}
void Scene::sign_line(unsigned i) {
    char line[184];
    snprintf(line, sizeof(line), "%u %s", i, sign_.line(i));
    notice("SIGN_LINE", line);
}
void Scene::close_sign() {
    if (sign_.active()) notice("SIGN", "closed");
    sign_.clear();
}
void Scene::observe_actors(const uint8_t* data, size_t size) {
    // Last in the lock order. Never fail a session over visual-only NBT.
    Lock l(actors_lock_);
    actors_.observe(data,size);
}
void Scene::reset(const ServerPack* pack) {
    runtime_.player_list_reset();
    close_sign();
    last_tip_ = {};
    chunk_rate_ = {};
    logged_in_ = positioned_ = loaded_ = batch_ = got_center_ = false;
    publish();
    {
        Lock l(hud_lock_);
        pack_ = pack;
        inventory_.reset();
        std::memset(requested_tiles_,0,sizeof(requested_tiles_));
        show_inventory_ = show_map_ = false;
        map_id_ = -1;
        hover_ = -1;
        bar_ = {};
    }
    {
        Lock l(entity_lock_);
        entities_.reset(-1);
    }
    // A server switching to a new configuration may need RAM for a fresh pack.
    {
        Lock l(terrain_lock_);
        terrain_.init(0, 16, 0);
        Lock actors(actors_lock_);
        actors_.clear();
    }
}
bool Scene::enter(const Registry& registry, int dim, int mode, bool respawning) {
    Dimension d;
    if (!registry.dimension(dim, d)) {
        notice("FAULT", "dimension-type");
        return false;
    }
    close_sign();
    last_tip_ = {};
    chunk_rate_ = {};
    positioned_ = loaded_ = got_center_ = batch_ = false;
    publish();
    {
        Lock l(terrain_lock_);
        {
            Lock actors(actors_lock_);
            actors_.clear();
        }
        // Servers may send a border beyond our requested view distance.
        // Keep it across center changes, since the neighbor will not be
        // retransmitted when the player walks back across the same seam.
        constexpr size_t mb = 1024u * 1024u;
        size_t limit = headless_ ? world_limit_ : 20 * mb;
#ifdef ESP_PLATFORM
        // A retained resource archive can still be resident between hosts.
        // Reserve room for the 2.5 MiB receive budget, zlib and heap overhead.
        const size_t available = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                               + terrain_.bytes();
        if (available <= 4 * mb) return false;
        limit = std::min(limit, available - 4 * mb);
#endif
        if (!terrain_.init(d.min_y, d.height, headless_ ? world_radius_ : 12, true, limit))
            return false;
    }
    {
        Lock l(entity_lock_);
        entities_.reset(entity_,registry.variants());
    }
    {
        Lock l(hud_lock_);
        show_inventory_ = show_map_ = false;
        hover_ = -1;
        bar_ = {};
        map_id_ = -1;
        if (!respawning) inventory_.reset();
        else inventory_.clear_menu(); // Inventory survives dimension changes, container quotes do not.
    }
    mode_ = mode;
    stride_ = fall_ = 0;
    player_.reset(mode_, entity_);
    health_ = 20;
    food_ = 20;
    saturation10_ = -1;
    experience_ = 0;
    level_ = 0;
    experience_known_ = false;
    if (respawning) ++stats_.respawns;
    logged_in_ = true;
    char b[100];
    snprintf(b, sizeof(b), "dim=%d min=%d height=%d mode=%d", dim, int(d.min_y), int(d.height), mode);
    notice(respawning ? "RESPAWN" : "LOGIN", b);
    return true;
}
bool Scene::respawn(In& in, const Registry& registry) {
    int32_t dim, v;
    std::string_view name;
    uint8_t mode, previous, keep;
    bool flag;
    if (!in.count(dim, 63) || !in.string(name, 256) || !in.skip(8) || !in.byte(mode) || mode > 3 ||
        !in.byte(previous) || (previous > 3 && previous != 255) || !in.flag(flag) || !in.flag(flag) ||
        !in.flag(flag))
        return false;
    if (flag && (!in.string(name, 256) || !in.skip(8))) return false;
    if (!in.var(v) || !in.var(v) || !in.byte(keep) || in.n) return false;
    return enter(registry, dim, mode, true);
}
bool Scene::load_if_ready(PlayReply reply) {
    if (!logged_in_ || loaded_ || !positioned_ || batch_ || !terrain_.columns()) return true;
    if (terrain_.block(int(std::floor(player_.x)), int(std::floor(player_.y)),
                       int(std::floor(player_.z))) == UINT16_MAX)
        return true;
    if (!signal(reply, 0x2b)) return false;
    loaded_ = true;
    last_tick_us_ = 0;
    notice("LOADED", "center-column-ready");
    publish();
    if (!headless_) {
        for (unsigned id=crafting_texture; id<texture_count; ++id)
            if (!item_tile(id)) runtime_.item_texture(id);
        for (unsigned id=1031; id<=1033; ++id)
            if (!item_tile(id)) runtime_.item_texture(id);
    }
    return true;
}
bool Scene::map_data(In& r) {
    int32_t id, n, type;
    uint8_t scale, columns, rows, x, y;
    bool icons, flag;
    if (!r.count(id, INT32_MAX) || !r.byte(scale) || scale > 4 || !r.flag(flag) || !r.flag(icons))
        return false;
    if (icons) {
        if (!r.count(n, 16384)) return false;
        while (n--)
            if (!r.var(type) || !r.skip(3) || !r.flag(flag) || (flag && !r.nbt())) return false;
    }
    if (!r.byte(columns)) return false;
    if (!columns) return !r.n;
    if (!r.byte(rows) || !r.byte(x) || !r.byte(y) || !rows || x + columns > 128 || y + rows > 128 ||
        !r.var(n) || n != rows * columns || size_t(n) != r.n)
        return false;
    if (map_id_ != id) {
        map_id_ = id;
        memset(map_, 0, sizeof(map_));
        notice("MAP", "available");
    }
    for (int j = 0; j < rows; ++j)
        std::memcpy(map_ + (y + j) * 128 + x, r.p + j * columns, columns);
    return true;
}
bool Scene::boss(In& r) {
    if (r.n < 17) return false;
    const auto* key = r.p;
    r.skip(16);
    int32_t action, color = 0, style;
    float progress = 0;
    if (!r.count(action, 5)) return false;
    if (action == 0 || action == 3) {
        Text t;
        if (!t.component(r)) return false;
        if (action == 0 && t.length) notice("BOSS", t.value);
    }
    if ((action == 0 || action == 2) && !r.real(progress)) return false;
    if ((action == 0 || action == 4) && (!r.count(color, 6) || !r.count(style, 4))) return false;
    if ((action == 0 || action == 5) && !r.skip(1)) return false;
    if (r.n) return false;
    if (action == 0) {
        std::memcpy(bar_.id, key, 16);
        bar_.present = true;
    }
    if (bar_.present && !std::memcmp(key, bar_.id, 16)) {
        if (action == 1) bar_.present = false;
        if (action == 0 || action == 2) bar_.progress = std::clamp(progress, 0.f, 1.f);
        if (action == 0 || action == 4) bar_.color = color;
    }
    return true;
}
bool Scene::hud_packet(int id, In& r) {
    Text t;
    bool action = false;
    if (!t.component(r, true)) return false;
    if (id == 0x77 && !r.flag(action)) return false;
    if (id != 0x21 && r.n) return false;
    if (t.length)
        notice(action || id == 0x55 ? "ACTION" : id == 0x70 || id == 0x6e ? "TITLE" : id == 0x77 ? "SYSTEM" : "TEXT", t.value);
    return true;
}
PlayHandling Scene::accept(int id, const uint8_t* data, size_t size, const Registry& registry,
                           PlayReply reply) {
    In r{data, size};
    int32_t check, a, b;
    if (!r.var(check) || check != id) return bad;
    // Only explicitly identified Play HUD packets reach the optional web
    // display. Keep the P4 handling of boss bars and system messages intact.
    if (headless_) {
        switch (id) {
        case 0x0e: case 0x4d: case 0x60: case 0x68: case 0x6b: case 0x6c: case 0x71: case 0x78:
            runtime_.display_packet(id,r);
            return ok;
        case 0x09: case 0x55: case 0x6e: case 0x70: case 0x77:
            runtime_.display_packet(id,r);
            break;
        }
    }
    switch (id) {
    case 0:
        return !r.n ? ok : bad;
    case 0x30: {
        PlayLoginSummary summary;
        if (!validate_play_login(data, size, summary)) return bad;
        entity_ = int(summary.entity_id);
        return enter(registry, summary.dimension, summary.mode, false) ? ok : bad;
    }
    case 0x50:
        return respawn(r, registry) ? ok : bad;
    case 0x0c:
        if (batch_ || r.n) return bad;
        batch_ = true;
        return ok;
    case 0x0b: {
        if (!r.count(a, ChunkRate::limit) || r.n || !batch_ || a != chunk_rate_.count()) return bad;
        batch_ = false;
        ++stats_.batches;
        const bool pressure = terrain_.bytes() >= world_limit_ - world_limit_ / 8;
        const float rate = adaptive_chunks_ ? chunk_rate_.finish(pressure, player_.terrain_wait) : 2.f;
        if (!adaptive_chunks_) chunk_rate_ = {};
        uint32_t bits;
        static_assert(sizeof(bits) == sizeof(rate));
        std::memcpy(&bits, &rate, sizeof(bits));
        const uint8_t packet[] = {0x0a, uint8_t(bits >> 24), uint8_t(bits >> 16),
                                  uint8_t(bits >> 8), uint8_t(bits)};
        return reply.send(reply.context, packet, sizeof(packet)) && load_if_ready(reply) ? ok : bad;
    }
    case 0x5d:
        return r.count(a, 128) && !r.n ? ok : bad;
    case 0x5c: {
        if (!r.var(a) || !r.var(b) || r.n) return bad;
        Lock l(terrain_lock_);
        terrain_.center(a, b);
        got_center_ = true;
        return ok;
    }
    case 0x08: {
        uint64_t pos = 0;
        int32_t current;
        if (!logged_in_ || r.n < 8) return bad;
        for (int i = 0; i < 8; ++i) pos = (pos << 8) | r.p[i];
        if (!r.skip(8) || !r.count(current, 29670) || r.n) return bad;
        const int x = int32_t(pos >> 32) >> 6;
        const int y = int32_t(pos << 20) >> 20;
        const int z = int32_t(pos >> 6) >> 6;
        uint16_t previous;
        {
            Lock l(terrain_lock_);
            previous = terrain_.block(x, y, z);
            if (!terrain_.ingest(data, size)) return bad;
            observe_actors(data,size);
        }
        if (loaded_ && current && previous != current && player_.placed_at(x,y,z) &&
            (!previous || liquid(previous)))
            runtime_.sound_event(block_sounds(uint16_t(current)).placed, 96, 256);
        if (loaded_ && previous != 0 && previous != UINT16_MAX &&
            (!current || !targetable(uint16_t(current))) && player_.break_feedback(x,y,z) == 1)
            runtime_.sound_event(block_sounds(previous).broken, 112, 256);
        ++stats_.terrain_revision;
        ++stats_.updates;
        return ok;
    }
    case 0x0d:
    case 0x25:
    case 0x2c:
    case 0x2f:
    case 0x52: {
        if (!logged_in_) return bad;
        int x=0, y=0, z=0;
        const bool in_batch = batch_ && id == 0x2c;
        if (in_batch && chunk_rate_.count() >= ChunkRate::limit) return bad;
        const bool check_break = loaded_ && id == 0x52 && player_.tracked_break(x,y,z);
        unsigned broken = 0;
        {
            struct Publication {
                Runtime& clock;
                std::mutex& terrain;
                std::mutex& insert;
                std::unique_lock<std::mutex> lock{};
                unsigned wait = 0;
                void take(std::mutex& target) {
                    const auto start = clock.frame_time_us();
                    flight_stage(0,6);
                    lock = std::unique_lock<std::mutex>(target);
                    flight_stage(0,7);
                    wait = unsigned(clock.frame_time_us() - start);
                }
                static void exclusive(void* context) {
                    auto& p = *static_cast<Publication*>(context);
                    p.take(p.terrain);
                }
                static void append(void* context) {
                    auto& p = *static_cast<Publication*>(context);
                    p.take(p.insert);
                }
            } publication{runtime_, terrain_lock_, append_lock_};
            // This is the sole world writer. Read the old state together
            // with the renderer, then lock only when the decoder publishes.
            const auto previous = check_break ? terrain_.block(x,y,z) : 0;
            const auto start = runtime_.frame_time_us();
            flight_stage(0,5);
            if (!terrain_.ingest(data, size, Publication::exclusive, &publication,
                                 Publication::append)) return bad;
            if (id==0x25 || id==0x2c || id==0x52) observe_actors(data,size);
            stats_.lock_us = std::max(stats_.lock_us, publication.wait);
            const unsigned total = unsigned(runtime_.frame_time_us() - start);
            flight_stage(0,2);
            if (in_batch) chunk_rate_.observe(total, publication.wait);
            stats_.ingest_us = std::max(stats_.ingest_us, total - std::min(total, publication.wait));
            if (previous && previous != UINT16_MAX) {
                const auto current = terrain_.block(x,y,z);
                if (current != previous && current != UINT16_MAX &&
                    (!current || !targetable(current)) && player_.break_feedback(x,y,z) == 1)
                    broken = block_sounds(previous).broken;
            }
        }
        if (broken) runtime_.sound_event(broken,112,256);
        ++stats_.terrain_revision;
        if (id == 0x2c) {
            ++stats_.chunks;
            return load_if_ready(reply) ? ok : bad;
        }
        if (id == 0x52) ++stats_.updates;
        return ok;
    }
    case 0x04:
    case 0x26:
    case 0x3e:
    case 0x46:
    case 0x47:
    case 0x63:
    case 0x66:
    case 0x67:
    case 0x81: {
        Player::ScaleUpdate scale;
        if (!player_.ingest(data, size, reply, &scale)) return bad;
        if (scale.id>=0) {
            Lock l(entity_lock_);
            entities_.scale(scale.id,scale.value);
        }
        if (id == 4) ++stats_.acks;
        if (id == 0x26 && r.n == 5 && r.p[0] == 3) {
            float mode;
            r.skip(1);
            if (r.real(mode)) mode_ = int(mode);
        }
        if (id == 0x66) {
            float saturation;
            if (!r.real(health_) || !r.var(a) || !r.real(saturation)) return bad;
            food_ = a;
            saturation10_ = int(std::round(std::clamp(saturation,0.f,float(std::clamp(a,0,20)))*10));
            if (health_ <= 0) {
                // A death closes the local overlay. Do not send a stale menu
                // click or sign draft, and keep the respawn key reachable.
                close_sign();
                bool menu;
                {
                    Lock l(hud_lock_);
                    menu = show_inventory_ || inventory_.menu_open();
                    show_inventory_ = show_map_ = false;
                    hover_ = -1;
                    inventory_.clear_menu();
                }
                if (menu) notice("MENU", "0");
            }
        }
        if (id == 0x67) {
            Lock l(hud_lock_);
            inventory_.select(player_.slot);
        }
        if (id == 0x46) {
            stride_ = fall_ = 0;
            ++stats_.teleports;
            positioned_ = true;
            if (!got_center_) {
                Lock l(terrain_lock_);
                terrain_.center(int(std::floor(player_.x / 16)), int(std::floor(player_.z / 16)));
            }
            if (!load_if_ready(reply)) return bad;
        }
        publish(id == 0x46 ? Change::teleport : Change::update);
        return ok;
    }
    case 0x65: {
        float progress;
        if (!r.real(progress) || !r.var(a) || !r.var(b) || r.n) return bad;
        experience_ = std::clamp(progress, 0.f, 1.f);
        level_ = std::max(0, int(a));
        experience_known_ = true;
        return ok;
    }
    case 0x31: {
        Lock l(hud_lock_);
        return map_data(r) ? ok : skip;
    }
    case 0x09: {
        Lock l(hud_lock_);
        return boss(r) ? ok : skip;
    }
    case 0x06:
        if (logged_in_) observe_actors(data,size);
        return sign_.observe(r) ? ok : skip;
    case 0x3a:
        if (!sign_.open(r)) return bad;
        publish();
        notice("SIGN", "open");
        for (unsigned i = 0; i < 4; ++i) sign_line(i);
        return ok;
    case 0x43:
        // Validate the complete packet before removing even the first UUID.
        if (!r.count(a,1024) || r.n!=size_t(a)*16) return skip;
        for (int i=0;i<a;++i) runtime_.player_removed(r.p+16*i);
        return ok;
    case 0x44:
        return player_information(r,nullptr) && player_information(r,&runtime_) ? ok : skip;
    case 0x21:
    case 0x55:
    case 0x6e:
        return hud_packet(id, r) ? ok : skip;
    case 0x19:
    case 0x29: {
        if (!r.count(a, INT32_MAX)) return bad;
        if (id == 0x19) {
            bool position;
            for (int i = 0; i < 3; ++i) if (!r.count(b, INT32_MAX)) return bad;
            if (!r.flag(position) || (position && !r.skip(24))) return bad;
        } else {
            float angle;
            if (!r.real(angle)) return bad;
        }
        if (r.n) return bad;
        Lock lock(entity_lock_);
        entities_.hurt(a,uint32_t(runtime_.frame_time_us()/1000));
        return ok;
    }
    case 0x2d: {
        // Break particles carry the old block-state ID. Java also uses it to
        // choose the break sound, independently of sound-event packets.
        int32_t effect, state;
        uint64_t pos = 0;
        bool global;
        if (!r.fixed(effect) || r.n < 8) return bad;
        for (int i = 0; i < 8; ++i) pos = (pos << 8) | r.p[i];
        r.skip(8);
        if (!r.fixed(state) || !r.flag(global) || r.n) return bad;
        if (loaded_ && effect == 2001 && state > 0 && state < 29671) {
            const double dx = (int32_t(pos >> 32) >> 6) + .5 - player_.x;
            const double dy = (int32_t(pos << 20) >> 20) + .5 - player_.eye_y();
            const double dz = (int32_t(pos >> 6) >> 6) + .5 - player_.z;
            const double distance = std::sqrt(dx*dx + dy*dy + dz*dz);
            const int matched = player_.break_feedback(int32_t(pos >> 32) >> 6,
                int32_t(pos << 20) >> 20, int32_t(pos >> 6) >> 6);
            if (matched != 2 && (global || distance < 16)) {
                const unsigned gain = global ? 96 : unsigned(96*(1-distance/16));
                runtime_.sound_event(block_sounds(uint16_t(state)).broken,
                                     gain, 205);
            }
        }
        return ok;
    }
    case 0x72:
    case 0x73: {
        int32_t holder, category, sound_entity=0, x=0, y=0, z=0;
        float volume, pitch;
        std::string_view name;
        if (!r.count(holder, 32767)) return bad;
        if (!holder) {
            bool has_range;
            float range;
            if (!r.string(name, 256) || !r.flag(has_range) || (has_range && !r.real(range))) return bad;
        }
        if (!r.count(category, 31)) return bad;
        if (id == 0x72 ? !r.count(sound_entity, INT32_MAX) :
            !(r.fixed(x) && r.fixed(y) && r.fixed(z))) return bad;
        if (!r.real(volume) || !r.real(pitch) || !r.skip(8) || r.n) return bad;
        if (!loaded_ || volume <= 0 || pitch <= 0) return ok;
        double at[] = {x/8.0,y/8.0,z/8.0};
        if (id == 0x72) {
            uint16_t item = 0;
            if (sound_entity == entity_) { at[0]=player_.x; at[1]=player_.y; at[2]=player_.z; }
            else if (entities_.label(sound_entity,item,at) < 0) return ok;
        }
        const double dx=at[0]-player_.x, dy=at[1]-player_.eye_y(), dz=at[2]-player_.z;
        const double distance = std::sqrt(dx*dx+dy*dy+dz*dz);
        const double reach = 16.0*std::max(1.0f, volume);
        const unsigned gain = unsigned(std::lround(128*std::min(volume,1.f)*std::max(0.,1-distance/reach)));
        const unsigned rate = unsigned(std::clamp(pitch,.5f,2.f)*256);
        if (gain && holder) runtime_.sound_event(unsigned(holder), gain, rate);
        else if (gain && !name.empty() && name.size() <= 128 &&
                 name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789:_/.-") == name.npos)
            runtime_.named_sound(name, gain, rate);
        return ok;
    }
    case 0x75: {
        uint8_t flags;
        std::string_view name;
        if (!r.byte(flags) || flags > 3 || ((flags&1) && !r.count(a,31)) ||
            ((flags&2) && !r.string(name,256)) || r.n) return bad;
        if (!flags) runtime_.sound_stop();
        return ok;
    }
    case 0x70:
    case 0x77:
        return hud_packet(id, r) ? ok : skip;
    case 0x0a:
        return r.n == 2 && r.p[0] <= 3 && r.p[1] <= 1 ? ok : bad;
    case 0x6d:
        return r.count(a, 256) && !r.n ? ok : bad;
    case 0x6f:
        return r.n == 17 ? ok : bad;
    default:
        break;
    }
    if (Entities::handles(id)) {
        uint16_t drop;
        {
            Lock l(entity_lock_);
            const auto ms=entities_.presenting() ? uint32_t(runtime_.frame_time_us()/1000) : 0;
            if (!entities_.ingest(data,size,&drop,ms)) return skip;
        }
        if (drop && !headless_ && !item_tile(drop)) runtime_.item_texture(drop);
        return ok;
    }
    if (Inventory::handles(id)) {
        Lock l(hud_lock_);
        if (!inventory_.ingest(data, size)) return skip;
        if (inventory_.status() == Inventory::Status::ignored) return ok;
        if (inventory_.status() != Inventory::Status::applied) {
            if (inventory_.rejected() < 5) {
                char s[80];
                snprintf(s, sizeof(s), "id=%02x component=%d", id, inventory_.unsupported_component());
                notice("INVENTORY_ERROR", s);
            }
            return skip;
        }
        if (id == 0x39 || id == 0x28 || id == 0x11) {
            hover_ = -1;
            show_inventory_ = false;
            publish();
            notice("MENU", inventory_.menu_open() ? "1" : "0");
            Text t;
            t.add(inventory_.title());
            if (t.length) notice("TITLE", t.value);
        }
        return ok;
    }
    return skip;
}
bool Scene::controls(Actions& a, PlayReply reply) {
    if (a.command[0]) {
        auto input = std::string_view(a.command, strnlen(a.command, sizeof(a.command)));
        if (input.size() > 1 && input.size() <= 256 && input[0] == '/' &&
            input.find_first_of("\r\n") == input.npos) {
            Out<260> message(6);
            message.string(input.substr(1));
            bool sent = message.send(reply);
            wipe(message.data, sizeof(message.data));
            wipe(a.command, sizeof(a.command));
            if (!sent) return false;
        }
        wipe(a.command, sizeof(a.command));
    }
    if (health_ <= 0) return true;
    if (a.camera && can_look()) camera_ = uint8_t((camera_+1)%3);
    if (sign_.active()) {
        switch (a.edit) {
        case Actions::Edit::line:
            if (sign_.update(a.line, {a.text, strnlen(a.text, sizeof(a.text))})) sign_line(a.line);
            else notice("SIGN_ERROR", "invalid-line");
            break;
        case Actions::Edit::submit:
            if (!sign_.submit(reply)) return false;
            notice("SIGN", "closed");
            break;
        case Actions::Edit::cancel:
            close_sign();
            break;
        case Actions::Edit::none:
            break;
        }
        a.controls = {};
        return true;
    }
    if (a.menu || a.map || a.mouse_x >= 0 || a.click >= 0 || show_inventory_ || inventory_.menu_open() ||
        show_map_) {
        Lock l(hud_lock_);
        if (a.menu) {
            if (show_map_)
                show_map_ = false;
            else if (inventory_.menu_open() || show_inventory_) {
                if (!inventory_.close(reply)) return false;
                show_inventory_ = false;
            } else
                show_inventory_ = true;
            hover_ = -1;
            notice("MENU", (show_inventory_ || inventory_.menu_open()) ? "1" : "0");
        }
        if (a.map && map_id_ >= 0) show_map_ = !show_map_;
        const bool interactive = !a.menu && !a.map && !show_map_;
        if (a.trade_index >= 0 && interactive && a.click == -1)
            inventory_.select_trade(a.trade_window, a.trade_revision, a.trade_index, reply);
        if (show_inventory_ || inventory_.menu_open()) {
            if (interactive && a.mouse_x >= 0) {
                const int idx = inventory_.slot_at(a.mouse_x, a.mouse_y, show_inventory_);
                hover_ = idx;
                if (idx >= 0 && a.trade_index == -1 && a.click >= 0 && a.click <= 3) {
                    // Normal pickup can immediately swap the slot and cursor.
                    // Sample before prediction, using the actual P4 hit test.
                    a.clicked_slot=idx;
                    const auto& before=inventory_.slot(idx);
                    a.clicked_item=before.empty() ? 0 : before.id;
                    if (a.click <= 1) {
                        a.click_sent = inventory_.click(idx, a.click, reply);
                    } else {
                        // The input thread validated the preview. Recheck the
                        // merchant snapshot under the same lock as the hit test.
                        const auto* list = inventory_.offers();
                        const bool current = inventory_.merchant()
                            ? a.trade_window == inventory_.menu_id() &&
                              a.trade_revision == (list ? list->revision : 0)
                            : a.trade_window == 0 && a.trade_revision == 0;
                        a.click_sent = current &&
                            inventory_.quick_move(inventory_.menu_id(), idx, a.click - 2, reply);
                    }
                    if (!a.click_sent) notice("MENU_ERROR", "click-rejected");
                }
            }
            a.controls = {};
        }
        if (show_map_) a.controls = {};
    }
    return true;
}
// At most one inventory tile per simulation tick, including after a full
// window update. Keep UART work out of the HUD lock and off the draw path.
void Scene::request_visible_tile() {
    if (stats_.ticks % 600 == 0) std::memset(requested_tiles_, 0, sizeof(requested_tiles_));
    const bool menu = show_inventory_ || inventory_.menu_open();
    const int count = menu ? inventory_.slot_count() : 10;
    for (int i = -1; i < count; ++i) {
        const auto& item = menu ? (i < 0 ? inventory_.cursor() : inventory_.slot(i))
                                : inventory_.player(36 + (i < 0 ? inventory_.selected() : i));
        const unsigned id = unsigned(item.id);
        if (item.empty() || !id || id >= item_texture_count) continue;
        auto& word = requested_tiles_[id >> 5];
        const uint32_t bit = 1u << (id & 31);
        if (word & bit) continue;
        word |= bit;
        if (item_tile(id)) continue;
        runtime_.item_texture(id);
        break;
    }
}

// Only the simulation task writes inventory data. Emit once per visible
// change, including server-side updates with a stationary cursor. No serial
// writes under the rendering lock and no registry lookups on idle ticks.
void Scene::update_tooltip() {
    const bool in_menu = show_inventory_ || inventory_.menu_open();
    const int index = show_map_ || sign_.active() ? -1 :
                      in_menu ? hover_ : 36 + inventory_.selected();
    const auto& s = inventory_.slot(index);
    if (s.empty()) {
        if (!last_tip_.empty()) {
            last_tip_ = {};
            notice("TOOLTIP", "");
        }
        return;
    }
    if (s.id == last_tip_.id && s.count == last_tip_.count && s.damage == last_tip_.damage &&
        s.max_damage == last_tip_.max_damage && s.enchanted == last_tip_.enchanted &&
        !std::strcmp(s.name, last_tip_.name))
        return;
    last_tip_ = s;
    char tip[112];
    inventory_.tooltip(index, tip, sizeof(tip));
    Text t;
    t.add(tip);
    if (*s.name) {
        t.add(" ");
        t.add(s.name);
    }
    notice("TOOLTIP", t.value);
}
unsigned Scene::water_pitch() {
    const auto next = [&] {
        audio_random_ ^= audio_random_ << 13;
        audio_random_ ^= audio_random_ >> 17;
        audio_random_ ^= audio_random_ << 5;
        return int(audio_random_ % 103);
    };
    const int first = next();
    return unsigned(256 + first - next());
}

bool Scene::tick(PlayReply reply) {
    Actions a;
    {
        // Keep preview and consumption atomic. No lock is held across a send.
        Lock l(pose_lock_);
        runtime_.input(a);
        allow_look_ = can_look() && !a.menu && !a.map;
        if (allow_look_) {
            turning_x_ = a.controls.dx;
            turning_y_ = a.controls.dy;
        }
    }
    if (!logged_in_) return true;
    if (loaded_) runtime_.assist(a, inventory_, terrain_, stats_.view, can_look());
    if (!controls(a, reply)) return false;
    if (!loaded_) return true;
    const auto& prev = stats_.view;
    const auto now = runtime_.frame_time_us();
    if (last_tick_us_ && now > last_tick_us_)
        stats_.tick_gap_us = std::max(stats_.tick_gap_us, unsigned(now-last_tick_us_));
    last_tick_us_ = now;
    if (avatar_skin_ && camera_ && !prev.camera)
        runtime_.skin_profile(avatar_skin_,avatar_default_,{});
    if (!player_.tick(terrain_, a.controls, reply)) return false;
    if (a.receipt) {
        // The player may select a hotbar slot and use it in the same tick.
        // Only send identifiers, never labels, titles, tags or chat.
        const auto& held=inventory_.hotbar(player_.slot);
        const auto& offhand=inventory_.player(45);
        const int kind=inventory_.menu_open() ? 2 : show_inventory_ ? 1 : 0;
        char message[128];
        std::snprintf(message,sizeof(message),"%u %d %d %d %d %d %d %d %d",a.receipt,
                      player_.slot,held.empty() ? 0 : held.id,offhand.empty() ? 0 : offhand.id,
                      kind,kind==2 ? inventory_.menu_size() : 0,a.clicked_slot,
                      a.clicked_item,int(a.click_sent));
        notice("ITEM_RESULT",message);
    }
    if (a.controls.only_air) runtime_.air_result(a.controls.only_air, player_.using_in_air());
    runtime_.action_result(a);
    if (const int dropped = player_.take_drop()) {
        Lock l(hud_lock_);
        inventory_.predict_drop(dropped);
    }
    {
        Lock l(entity_lock_);
        entities_.advance_items(terrain_,uint32_t(runtime_.frame_time_us()/1000));
    }
    if (const auto state = player_.take_break_sound())
        runtime_.sound_event(block_sounds(state).broken,112,256);
    if (mode_ != 3 && health_ > 0) {
        const double dx = player_.x - prev.x, dz = player_.z - prev.z;
        const double dy = player_.y - prev.y;
        const bool water = player_.in_water();
        if (water || dy > 0) fall_ = 0;
        else if (dy < 0) fall_ -= dy;
        if (player_.grounded) {
            if (!water && (mode_ == 0 || mode_ == 2) && fall_ > 3.01)
                runtime_.sound_event(fall_ > 7 ? 1248 : 1258, 115, 256);
            fall_ = 0;
        }
        const double self_gain = 128*(1-(player_.eye_y()-player_.y)/16);
        if (const double entry = player_.water_entry_speed()) {
            runtime_.sound_event(entry >= .25 ? heavy_splash : splash,
                                 unsigned(std::lround(entry*self_gain)), water_pitch());
        }
        if (!(player_.grounded && (a.controls.keys & 32))) {
            const double horizontal = dx*dx+dz*dz;
            if (water || player_.grounded) stride_ += .6*std::sqrt(horizontal);
            if (stride_ >= 1) {
                stride_ -= std::floor(stride_);
                if (water)
                    runtime_.sound_event(swim_stroke,
                        unsigned(std::lround(std::min(1.,.35*std::sqrt(.2*horizontal+dy*dy))*self_gain)),
                        water_pitch());
                const auto ground = terrain_.block(int(std::floor(player_.x)),
                    int(std::floor(player_.y-.01)), int(std::floor(player_.z)));
                if (player_.grounded && (!water || !player_.swimming()))
                    runtime_.sound_event(block_sounds(ground).step, water ? 6 : 18, water ? 205 : 256);
            }
        }
    }
    if (player_.slot != inventory_.selected()) {
        Lock l(hud_lock_);
        inventory_.select(player_.slot);
    }
    stats_.terrain_wait = player_.terrain_wait;
    if (!headless_) request_visible_tile();
    update_tooltip();
    if (stats_.ticks%3 == 0) {
        const auto focus = can_look() ? player_.focus(terrain_,Entities::inspect_ray) : Player::Focus{};
        uint16_t item = 0;
        const int type = focus.entity < 0 ? -1 : entities_.label(focus.entity,item);
        const int target = type < 0 ? int(focus.block) : item ? -1024-int(item) : -1-type;
        if (stats_.target != target) {
            stats_.target = target;
            char aim[16];
            std::snprintf(aim,sizeof(aim),"%d",target);
            notice("AIM",aim);
        }
    }
    ++stats_.ticks;
    publish(Change::step);
    if (headless_ && runtime_.web_hud())
        runtime_.display_tick(inventory_,stats_.view,show_map_ && map_id_>=0,
                              show_inventory_ || inventory_.menu_open());
    return true;
}
void Scene::draw_hud(uint16_t* out, const View& v, PreviewSlots& icons) {
    constexpr int width = ASTRA_FRAME_WIDTH, height = ASTRA_FRAME_HEIGHT;
    constexpr int mx = width / 2, my = height / 2;
    if (show_map_ && map_id_ >= 0) {
        constexpr int side = (width-height)/2;
        for (int y = 0; y < height; y++) {
            auto* row = out + y*width;
            std::fill_n(row, side, 0x0863);
            std::fill_n(row + side + height, side, 0x0863);
            for (int x = 0; x < height; x++)
                row[x+side] = map_color(map_[(y*128/height)*128+x*128/height]);
        }
        return;
    }
    if (v.health <= 0) {
        Inventory::draw_respawn(out);
        return;
    }
    if (show_inventory_ || inventory_.menu_open()) {
        const bool labels=runtime_.menu_labels(inventory_,hover_);
        inventory_.render(out, hover_, show_inventory_, &icons,labels);
        return;
    }
    if (bar_.present && pack_ && !runtime_.web_hud()) pack_->draw_bar(out, bar_.progress, bar_.color);
#if ASTRA_FRAME_WIDTH == 240
    // Open center for precise picking. The small dark keyline keeps all
    // four arms legible against both snow and the inside of a cave.
    constexpr uint16_t ink = 0x10a3;
    if (!v.camera) {
        auto* center = out + my * width + mx;
        for (int dir : {-1, 1}) {
            for (int i = 2; i <= 4; ++i) {
                const int k = dir * i;
                center[k] = center[k * width] = 0xffff;
                center[k - width] = center[k + width] = ink;
                center[k * width - 1] = center[k * width + 1] = ink;
            }
            center[dir * 5] = center[dir * 5 * width] = ink;
        }
    }
    if (v.mining) {
        for (int j = 0; j < 4; ++j) {
            auto* strip = out + (my + 8 + j) * width + mx - 17;
            std::fill_n(strip, 34, ink);
            if (j == 1 || j == 2) std::fill_n(strip + 1, 2 * v.mining, uint16_t(0xfda9));
        }
    }
    if (survival(v)) {
        auto* band = out + meters_top * width;
        std::fill_n(band, 8 * width, ink);
        // Ten paired cells each preserve the half-unit steps. Tiny
        // silhouettes distinguish the two gauges without relying on color.
        for (int y = 0; y < 5; ++y) {
            auto* row = band + (y + 1) * width;
            for (int x = 0; x < 7; ++x) {
                if (x < 5 && (x == 2 || y == 2))
                    row[3+x] = 0xfaa9;
                constexpr uint8_t leaf[5] = {0x38, 0x7c, 0x7e, 0x3f, 0x0d};
                if (leaf[y] & (1 << x)) row[width - 10 + x] = 0xfda9;
            }
            if (y == 4) continue;
            for (int i = 0; i < 20; ++i) {
                const int x = 13 + i * 3 + i / 2 * 2;
                std::fill_n(row + x, 3, uint16_t(v.health > i ? (y ? 0xfaa9 : 0xfc50) : 0x49a8));
                std::fill_n(row + width - x - 3, 3, uint16_t(v.food > i ? (y ? 0xfda9 : 0xfed1) : 0x4245));
            }
        }
        Inventory::draw_experience(out, v.level, v.experience);
        if (v.show_air()) {
            // Compact fallback for the unscaled view. Keep it above the
            // food meter so it never changes the hotbar's hit targets.
            for (int i=0;i<10;++i) {
                auto* p=band-7*width+(width-20-i*8);
                const int n=std::clamp(v.air-30*i,0,30);
                for (int y=0;y<6;++y) {
                    const int inset=(y==0 || y==5);
                    std::fill_n(p+y*width+inset,6-2*inset,ink);
                    if (y>0 && y<5)
                        std::fill_n(p+y*width+1,4,uint16_t((5-y)*30<=n*4+29 ?
                            (v.air<=60 ? 0xfba9 : 0x55ff) : 0x31a7));
                }
            }
        }
    }
#else
    constexpr int left = (width - 160) / 2;
    for (int k = -3; v.camera == 0 && k <= 3; k++)
        if (k) {
            out[my*width + mx + k] ^= 0xffff;
            out[(my+k)*width + mx] ^= 0xffff;
        }
    if (v.mining) {
        for (int y = 6; y < 10; ++y) {
            uint16_t* row = out + (my+y)*width + mx-9;
            std::fill_n(row, 18, uint16_t(0x1083));
            if (y == 7 || y == 8) std::fill_n(row + 1, v.mining, uint16_t(0xfec4));
        }
    }
    if (survival(v)) {
        for (int i = 0; i < 20; i++)
            for (int j = 0; j < 2; j++) {
                int base = (height - 21 + j)*width + left;
                out[base + 8 + i * 3] = out[base + 9 + i * 3] = v.health > i ? 0xf9ca : 0x3106;
                out[base + 150 - i * 3] = out[base + 151 - i * 3] = v.food > i ? 0xff25 : 0x3983;
            }
        for (int x = 8; x < 152; x++)
            out[(height-18)*width + left + x] = (x - 8) < v.experience * 144 ? 0x87e5 : 0x18c3;
    }
#endif
    inventory_.render(out, hover_, show_inventory_, &icons);
}
// Only the scaled web overlay has bounded writes above the skipped rows.
bool Scene::composite_hud(uint16_t* dst, const View& v, int rows) {
    PreviewSlots icons;
    if constexpr (Renderer::scale == 1) {
        draw_hud(dst,v,icons);
        icons.paint(dst,1);
        return false;
    }
    // Preserve P4's logical slot hitboxes. Only the overlay uses the small
    // grid. Leave all untouched terrain and entity samples at full resolution.
    constexpr int w=Renderer::width, s=Renderer::scale;
    const bool opaque=!rows || (show_map_ && map_id_>=0) ||
                      (v.health>0 && (show_inventory_ || inventory_.menu_open()));
    if (!opaque && v.health>0 && runtime_.web_hud()) {
        if (runtime_.capture_hotbar(inventory_,v,survival(v))) {
            // Terrain skips these rows. Clear them even after entity drawing
            // or a previous menu: no old glyphs or uninitialized pixels.
            std::fill(dst+rows*w,dst+Renderer::height*w,uint16_t{});
            PreviewHud{dst}.aim(v);
            return true;
        }
        PreviewHud{dst}.draw(inventory_,v,survival(v),icons);
        return true;
    }
    uint16_t hud[ASTRA_FRAME_HEIGHT*ASTRA_FRAME_WIDTH]{};
    if (!opaque)
        for (int y=0; y*s<rows; ++y)
            for (int x=0; x<ASTRA_FRAME_WIDTH; ++x)
                hud[y*ASTRA_FRAME_WIDTH+x]=dst[(y*w+x)*s];
    draw_hud(hud,v,icons);
    for (int y=0; y<ASTRA_FRAME_HEIGHT; ++y) {
        for (int x=0; x<ASTRA_FRAME_WIDTH; ++x) {
            auto* p=dst+(y*w+x)*s;
            const auto color=hud[y*ASTRA_FRAME_WIDTH+x];
            if (!opaque && y*s<rows && *p==color) continue;
            for (int line=0; line<s; ++line) std::fill_n(p+line*w,s,color);
        }
    }
    icons.paint(dst,s);
    return false;
}
void Scene::release_preview() {
    {
        Lock l(pose_lock_);
        preview_turn_={};
    }
    renderer_.release();
    backdrop_.saved=false;
    backdrop_.retained=nullptr;
    backdrop_.changes=0;
    backdrop_.pixels.reset();
    frame_entities_.release_preview();
    frame_entities_.reset(-1);
    Lock l(entity_lock_);
    entities_.release_preview();
}
bool Scene::render(uint16_t* dst, RenderTimes* times,unsigned hitbox_stride) {
    // Consume once. Opaque HUD, rejected samples and failed draws must
    // never leave a partial frame eligible for selective restoration.
    const bool retained=backdrop_.retained==dst;
    backdrop_.retained=nullptr;
    frame_motion_=false;
    flight_stage(2,2);
    const View v = frame_view(true);
    if (!v.loaded || !dst) return false;
    const auto start = times ? runtime_.frame_time_us() : 0;
    const uint64_t visual_tick=runtime_.frame_time_us()/50000;
    const bool icons_changed=icon_motion && icon_motion->advance(visual_tick);
    const auto accepted=[&] {
        const bool menu=v.health>0 && !(show_map_ && map_id_>=0) &&
                        (show_inventory_ || inventory_.menu_open());
        if (!runtime_.accept_preview(menu ? &inventory_ : nullptr,hover_,icons_changed)) return false;
        // Keep visible animation tracks on repeats. On a fresh menu only
        // the icons actually drawn here should invalidate the next sample.
        if (menu && icon_motion) icon_motion->begin_draw();
        return true;
    };
    {
        // Check and draw under one lock. The map and open containers cover
        // every pixel, so they require neither a world lock nor a raster job.
        Lock l(hud_lock_);
        if (!accepted()) return false;
        if ((show_map_ && map_id_ >= 0) ||
            (v.health > 0 && (show_inventory_ || inventory_.menu_open()))) {
            composite_hud(dst,v,0);
            if (times) *times = {0, 0, uint32_t(runtime_.frame_time_us()-start), false, true};
            return true;
        }
    }
    if (headless_) {
        if (!renderer_.init()) return false;
        if (!backdrop_.pixels.data) backdrop_.pixels.alloc_preview(backdrop_bytes);
    }
    if (object_motion) object_motion->advance(visual_tick);
    bool reused = false;
    const int rows = Renderer::scale * (ASTRA_FRAME_WIDTH == 240 && survival(v) && v.health > 0 ?
                     meters_top : Inventory::hotbar_top);
    double x=v.x, y=v.eye, z=v.z, space=0;
    BlockDecorations decor;
    const float yaw = v.camera==2 ? v.yaw+180 : v.yaw;
    const float pitch = v.camera==2 ? -v.pitch : v.pitch;
    {
        Lock l(terrain_lock_);
        flight_stage(2,3);
        std::unique_lock<std::mutex> appends(append_lock_);
        if (v.camera) {
            constexpr double r = .01745329251994329577;
            const double a=yaw*r, b=pitch*r;
            const double dx=std::sin(a)*std::cos(b), dy=std::sin(b), dz=-std::cos(a)*std::cos(b);
            space = Player::camera_distance(terrain_,x,y,z,dx,dy,dz);
            x += dx*space; y += dy*space; z += dz*space;
        }
        {
            Lock actors(actors_lock_);
            decor.collect(actors_,terrain_,x,y,z);
        }
        auto& bg = backdrop_;
        const auto revision = terrain_.revision();
        // Crafting faces can arrive over UART without a world update. Each
        // published tile is immutable for the rest of the boot.
        unsigned textures = 0;
        for (unsigned i = 0; i < 4; ++i)
            if (item_tile(crafting_texture + i)) textures |= 1u << i;
        const bool same = bg.pixels.data && bg.revision == revision && bg.textures == textures && bg.rows == rows &&
                          x == bg.x && y == bg.y && z == bg.z && yaw == bg.yaw && pitch == bg.pitch;
        const bool animated=preview_motion && preview_motion->advance(visual_tick);
        // P4 adaptive save: make the first repeat cheap, then back off
        // after four consecutive changes during travel or chunk loading.
        bg.changes = same ? 0 : std::min(4, bg.changes+1);
        reused = same && bg.saved && !animated;
        if (!reused) {
            if (preview_motion) preview_motion->begin_draw();
            // Only the short camera and grid capture needs both locks.
            // Writers take exactly one. Keep old columns alive until both
            // workers have finished, while allowing new chunks to arrive.
            World::ReadFrame frame(terrain_);
            appends.unlock();
            flight_stage(2,4);
            renderer_.render(frame.view(),x,y,z,yaw,pitch,dst,rows);
            if (!renderer_.frame_ready()) {
                bg.saved=false;
                return false;
            }
            bg.saved = bg.pixels.data && (same || (headless_ && bg.changes<4));
            bg.x = x; bg.y = y; bg.z = z; bg.yaw = yaw; bg.pitch = pitch;
            bg.revision = revision;
            bg.rows = rows;
            bg.textures = textures;
        }
    }
    flight_stage(2,6);
    const size_t bytes = rows * Renderer::width * sizeof(*dst);
    if (reused && retained) {
        constexpr int w=Renderer::width, s=Renderer::scale;
        constexpr int prefix=w*Renderer::height/4;
        static_assert(prefix%16==0);
        const auto* src=reinterpret_cast<const uint16_t*>(backdrop_.pixels.data);
        // The previous request may have compacted a half-resolution frame
        // in place. Restore that prefix even when this request is full size.
        std::memcpy(dst,src,prefix*sizeof(*dst));
        frame_entities_.restore_overlay(dst,src,prefix,rows*w);
        // PreviewHud::aim (including mining) and the optional breath meter.
        for (int y=84*s; y<100*s; ++y)
            std::memcpy(dst+y*w+110*s,src+y*w+110*s,20*s*sizeof(*dst));
        for (int y=144*s; y<150*s; ++y)
            std::memcpy(dst+y*w+148*s,src+y*w+148*s,84*s*sizeof(*dst));
    } else if (reused) std::memcpy(dst, backdrop_.pixels.data, bytes);
    else if (backdrop_.saved) std::memcpy(backdrop_.pixels.data, dst, bytes);
    const auto terrain_end = times ? runtime_.frame_time_us() : 0;
    uint32_t ms;
    {
        Lock l(entity_lock_);
        ms=uint32_t(runtime_.frame_time_us()/1000);
        if (!entities_.capture(frame_entities_,ms)) return false;
    }
    const Entities::Avatar avatar{v.x,v.y,v.z,v.yaw,v.pitch,v.skin,
                                 uint8_t(v.swimming ? 3 : v.eye-v.y < 1.45 ? 5 : 0)};
    frame_entities_.draw(renderer_,x,y,z,yaw,pitch,dst,ms,
                         space>.45 && v.mode!=3 ? &avatar : nullptr,decor.count ? &decor : nullptr,
                         hitbox_stride);
    frame_motion_=frame_entities_.visible_motion();
    const auto entities_end = times ? runtime_.frame_time_us() : 0;
    {
        Lock l(hud_lock_);
        // A menu can open while terrain and entities are being drawn.
        if (!accepted()) return false;
        if (composite_hud(dst,v,rows) && ASTRA_FRAME_WIDTH==240 && headless_ && backdrop_.saved)
            backdrop_.retained=dst;
    }
    if (times) *times = {uint32_t(terrain_end-start), uint32_t(entities_end-terrain_end),
                         uint32_t(runtime_.frame_time_us()-entities_end), reused, false};
    return true;
}
} // namespace mc::live
