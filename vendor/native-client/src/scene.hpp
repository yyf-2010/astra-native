#pragma once
#include "live_client.hpp"
#include "world.hpp"
#include "chunk_rate.hpp"
#include "blocks.hpp"
#include "entities.hpp"
#include "block_decorations.hpp"
#include "player.hpp"
#include "audio.hpp"
#include "renderer.hpp"
#include "inventory.hpp"
#include "sign.hpp"
#include "native_memory.hpp"
#include <atomic>
#include <mutex>

namespace mc::live {
struct Actions {
    Controls controls;
    bool menu = false, map = false, camera = false;
    // P4 logical coordinates. -1 hovers, 0/1 pick up, 2/3 Shift-click left/right.
    int mouse_x = -1, mouse_y = -1, click = -1;
    char command[257]{};
    // No text is sent until the user explicitly confirms the draft.
    enum class Edit : uint8_t { none, line, submit, cancel } edit{};
    unsigned line = 0;
    char text[181]{};
    // Optional, process-local correlation for a web selection or click.
    unsigned receipt = 0;
    int clicked_slot = -1, clicked_item = 0;
    bool click_sent = false;
    // A selection is never a click on the output slot. For Shift-clicks,
    // trade_index stays -1 and only merchants carry a window and list revision
    // (zero until offers arrive). Both fields are zero for all other menus.
    int trade_window = 0, trade_index = -1;
    uint32_t trade_revision = 0;
};
struct View {
    double x = 0, y = 0, z = 0, eye = 0;
    float yaw = 0, pitch = 0, health = 20, experience = 0;
    int food = 20, mode = 0, slot = 0;
    bool grounded = false, loaded = false;
    uint8_t mining = 0;
    bool water = false, swimming = false;
    uint8_t camera = 0;
    uint64_t skin = 0;
    int level = 0;
    bool experience_known = false;
    int air = 300;
    bool submerged = false;
    // Tenths of a point, unknown until the first update after login/respawn.
    int saturation10 = -1;
    bool show_air() const { return submerged || air < 300; }
};
// Borrowed only during player_info(). Absent actions leave existing fields
// alone. An empty display with the display action explicitly clears it.
struct PlayerInfo {
    const uint8_t* uuid;
    uint8_t actions;
    std::string_view name{};
    In display{nullptr,0};
    int32_t latency = -1, order = 0;
    bool listed = false;
};
struct Runtime {
    virtual ~Runtime() = default;
    virtual void print(const char* what, const char* text) = 0;
    virtual void sound(Cue) {}
    virtual void sound_event(unsigned, unsigned, unsigned) {}
    virtual void named_sound(std::string_view, unsigned, unsigned) {}
    virtual void sound_stop() {}
    virtual void item_texture(unsigned) {}
    virtual void skin_profile(uint64_t, unsigned, std::string_view) {}
    virtual void player_info(const PlayerInfo&) {}
    virtual void player_removed(const uint8_t*) {}
    virtual void player_list_reset() {}
    virtual void display_packet(int, In) {}
    virtual void display_tick(const Inventory&, const View&, bool, bool) {}
    virtual bool web_hud() const { return false; }
    // Check the actual overlay while holding the same lock used to draw it.
    // A rejected frame must not reach either the rasterizer or the viewer.
    virtual bool accept_preview(const Inventory*, int, bool) { return true; }
    virtual bool capture_hotbar(const Inventory&, const View&, bool) { return false; }
    // Under the render lock, suppress native text only for a captured menu.
    virtual bool menu_labels(const Inventory&, int) { return false; }
    virtual void input(Actions& keys) = 0;
    virtual void assist(Actions&, const Inventory&, const World&, const View&, bool) {}
    virtual void air_result(int, bool) {}
    virtual void action_result(const Actions&) {}
    // Zero disables interpolation. Both hooks must be safe from the render task.
    virtual uint64_t frame_time_us() const { return 0; }
    virtual void pending_look(int&, int&) const {}
    virtual bool dialog_input(Dialog::Input&) { return false; }
    virtual bool chat_input(ChatRequest&) { return false; }
    virtual bool stop() = 0;
    virtual void stats(const Statistics&, size_t received, size_t requested) = 0;
};
struct SceneStats {
    size_t chunks = 0, batches = 0, updates = 0, acks = 0, teleports = 0, ticks = 0, respawns = 0;
    size_t columns = 0, world_bytes = 0, entities = 0, inventory_errors = 0;
    unsigned menu = 0, terrain_revision = 0, cache_drops = 0;
    int target = 0;
    unsigned tick_gap_us = 0, lock_us = 0, ingest_us = 0;
    bool terrain_wait = false;
    View view;
};

// Only the rendered camera observes this sample. Keep the previous raw
// angle, never a filtered angle, so an input cannot drift or overshoot.
struct PreviewTurn {
    uint64_t time = 0;
    float yaw = 0, pitch = 0;
    void sample(View& view, uint64_t now);
};

// The connection task is the sole writer. The renderer takes a pose snapshot,
// then borrows terrain, entity data, and HUD under separate locks. Never hold
// a terrain lock during a socket operation or while waiting for USB.
class Scene final : public Events {
  public:
    explicit Scene(Runtime& runtime) : runtime_(runtime) {}
    bool init(const Renderer::Dispatcher* dispatch = nullptr);
    // Linux idle sessions keep protocol, world and player state without
    // allocating the rasterizer or frame caches.
    bool init_headless(size_t world_limit = 6u * 1024 * 1024, int world_radius = 4,
                       bool p4_disk_window = false);
    // Connection thread, before play. Off preserves the fixed 2 chunks/tick.
    void set_adaptive_chunks(bool enabled) { adaptive_chunks_ = enabled; }
    const Renderer& renderer() const { return renderer_; }
    void notice(const char* kind, const char* text) override { runtime_.print(kind, text); }
    void stats(const Statistics& m, size_t received, size_t requested) override;
    void reset(const ServerPack* pack) override;
    void set_pack(const ServerPack* pack) override;
    void player_uuid(const uint8_t* id) override;
    PlayHandling accept(int id, const uint8_t*, size_t, const Registry&, PlayReply) override;
    bool tick(PlayReply) override;
    bool dialog_input(Dialog::Input& input) override { return runtime_.dialog_input(input); }
    bool chat_input(ChatRequest& item) override { return runtime_.chat_input(item); }
    bool quit() override { return runtime_.stop(); }
    View frame_view(bool rendering = false);
    struct RenderTimes {
        uint32_t terrain = 0, entities = 0, hud = 0;
        bool reused = false, opaque = false;
    };
    // Headless web previews retain dst between calls. Packing is read-only,
    // in-place downsampling may overwrite its first quarter. Call
    // materials_changed() before reusing the same address for other data.
    bool render(uint16_t* dst, RenderTimes* times = nullptr, unsigned hitbox_stride = 0);
    bool frame_motion() const { return frame_motion_; } // render thread only
    Entities::AttachmentCounts frame_attachments() const { return frame_entities_.attachment_counts(); }
    void materials_changed() { backdrop_.saved=false; } // render thread only
    void release_preview();
    const SceneStats& metrics() const { return stats_; } // owner only
    const World& world() const { return terrain_; }      // owner only
  private:
    using Lock = std::lock_guard<std::mutex>;
    Runtime& runtime_;
    bool headless_ = false;
    bool adaptive_chunks_ = false;
    uint8_t world_radius_ = 12;
    uint32_t world_limit_ = 20u * 1024 * 1024;
    ChunkRate chunk_rate_;
    SceneStats stats_;
    World terrain_;
    Renderer renderer_;
    // Owned by the rendering task. Depth and projection remain live in
    // renderer_ until its next render. Never cache HUD or entity pixels.
    struct Backdrop {
        Buffer pixels;
        double x = 0, y = 0, z = 0;
        float yaw = 0, pitch = 0;
        uint32_t revision = 0;
        uint16_t rows = 0;
        uint8_t textures : 4 = 0; // Four crafting faces.
        uint8_t changes : 3 = 0;
        bool saved = false;
        const uint16_t* retained = nullptr;
    } backdrop_;
    Entities entities_;
    Entities frame_entities_; // render thread only
    bool frame_motion_=false;
    BlockActors actors_;
    std::mutex actors_lock_;
    void observe_actors(const uint8_t*,size_t);
    Inventory inventory_;
    uint32_t requested_tiles_[(item_texture_count + 31) / 32]{};
    void request_visible_tile();
    Inventory::Slot last_tip_{};
    int last_held_id_ = -1;
    uint8_t camera_ = 0;
    uint64_t avatar_skin_ = 0;
    unsigned avatar_default_ = 0;
    void update_tooltip();
    Player player_;
    double stride_ = 0, fall_ = 0;
    uint32_t audio_random_ = 0x768a35e9;
    unsigned water_pitch();
    SignEditor sign_; // Owned solely by the network and simulation task.
    void sign_line(unsigned i);
    void close_sign();
    std::mutex terrain_lock_, append_lock_, entity_lock_, hud_lock_, pose_lock_;
    // Only camera state crosses the tick/render boundary. The simulation,
    // reach tests and movement packets always use Player's exact position.
    View pose_, from_;
    PreviewTurn preview_turn_;
    uint64_t step_us_ = 0;
    uint64_t last_tick_us_ = 0;
    int turning_x_ = 0, turning_y_ = 0;
    bool allow_look_ = false;
    enum class Change { update, step, teleport };
    View position_at(uint64_t now) const;
    bool can_look() const;
    const ServerPack* pack_ = nullptr;
    bool logged_in_ = false, positioned_ = false, loaded_ = false, got_center_ = false, batch_ = false;
    bool show_inventory_ = false, show_map_ = false;
    int entity_ = 0, mode_ = 0, hover_ = -1;
    int32_t map_id_ = -1;
    uint8_t map_[128 * 128]{};
    struct Bar {
        uint8_t id[16]{};
        int color = 6;
        float progress = 0;
        bool present = false;
    } bar_;
    float health_ = 20, experience_ = 0;
    int food_ = 20, level_ = 0, saturation10_ = -1;
    bool experience_known_ = false;
    void publish(Change change = Change::update);
    bool enter(const Registry&, int dim, int mode, bool respawning);
    bool load_if_ready(PlayReply);
    bool respawn(In&, const Registry&);
    bool hud_packet(int id, In&);
    bool map_data(In&);
    bool boss(In&);
    bool controls(Actions&, PlayReply);
    void draw_hud(uint16_t*, const View&, PreviewSlots&);
    bool composite_hud(uint16_t*, const View&, int rows);
};
} // namespace mc::live
