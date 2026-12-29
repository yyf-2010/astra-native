#pragma once

#include "play_consumer.hpp"

namespace mc {

class World;

struct Controls {
    // Held buttons. Low seven bits match protocol 774 Player Input in order:
    // forward, back, left, right, jump, sneak, sprint. Bits 7..10 are
    // dig/attack, main hand use, toggle flight, respawn, swap hands, offhand use.
    uint16_t keys = 0;
    int dx = 0, dy = 0;  // Mouse displacement since last tick, right/down positive.
    int slot = -1;       // Requested hotbar index 0..8, or -1 for no change.
    int only_air = 0;    // For one guarded use, require this exact item and an empty ray.
};

class Player {
public:
    Player() = default;

    double x = 0, y = 0, z = 0;  // Feet, centered horizontally.
    float yaw = 0, pitch = 0;    // Degrees. Yaw 0 faces +Z, positive pitch looks down.
    int slot = 0;
    bool grounded = false;
    bool terrain_wait = false;
    bool in_water() const { return in_water_; }
    // Sample the current eye position, independently of foot contact or air supply.
    bool eyes_underwater(const World&) const;
    bool using_in_air() const { return using_item_ != 0; }
    bool swimming() const { return swimming_; }
    double water_entry_speed() const { return water_entry_speed_; }
    double eye_y() const { return y + (pose_ == Pose::low ? .4 : pose_ == Pose::crouching ? 1.27 : 1.62); }
    struct Focus { uint16_t block = 0; int entity = -1; };
    static double camera_distance(const World&, double x, double y, double z, double dx, double dy, double dz);

    // Shared with the camera preview. This does not consume input or send packets.
    static void turn(float& yaw, float& pitch, int dx, int dy);
    void reset(int mode, int entity_id);
    // A local work estimate in pixels. Zero hides the gauge. Only a block
    // update from the server can actually remove anything from the world.
    uint8_t mining_fill() const;
    bool placed_at(int x, int y, int z);
    // 0 unrelated, 1 first confirmation, 2 already played.
    int break_feedback(int x, int y, int z);
    bool tracked_break(int& x, int& y, int& z) const;
    uint16_t take_break_sound();
    int take_drop() { const int action = dropped_; dropped_ = 0; return action; }
    // Input is an unframed Play packet, including its VarInt ID. Returns false
    // for unsupported or malformed input and for any failed synchronous send.
    // Update Attributes is already validated here for every entity. Forward
    // just the final size to the scene without re-parsing remote modifiers.
    struct ScaleUpdate { int id=-1; float value=1; };
    bool ingest(const uint8_t* packet, size_t n, PlayReply reply,ScaleUpdate* scale=nullptr);
    // Call once every 50 ms after the session has sent Player Loaded. Includes
    // Client Tick End. A failed send is terminal for the current connection.
    bool tick(const World&, const Controls&, PlayReply);

    // Optional non-owning entity ray query. Return the nearest interactable
    // entity ID, or -1. Direction is normalized and reach excludes terrain
    // behind the first block or unloaded cell.
    using EntityPicker = int (*)(const void*, double x, double y, double z,
                                 double dx, double dy, double dz, double reach);
    Focus focus(const World&, EntityPicker inspect) const;
    void set_entity_picker(const void* context, EntityPicker pick) {
        entities_ = context;
        pick_entity_ = pick;
    }

    // Optional borrowed hotbar. Bind with set_inventory(&inventory). Read it
    // only on a mining tick, after applying that tick's slot selection.
    template<class Inventory> void set_inventory(const Inventory* inventory) {
        inventory_ = inventory;
        item_at_ = [](const void* ctx, int index) {
            const auto& item = static_cast<const Inventory*>(ctx)->hotbar(index);
            return item.empty() ? 0 : int(item.id);
        };
    }

private:
    struct Attributes {
        double speed = 0.1, gravity = 0.08, jump = 0.42, step = 0.6, sneak = 0.3;
        double block_reach = 4.5, entity_reach = 3, mining = 1, submerged = 0.2;
        double efficiency = 0;
    } attr_;
    struct Dig {
        int x = 0, y = 0, z = 0;
        uint16_t state = 0;  // Zero when idle.
        uint8_t face = 0;
        double remaining = 0, total = 0;
        int item = 0;
    } dig_;

    const void* entities_ = nullptr;
    EntityPicker pick_entity_ = nullptr;
    const void* inventory_ = nullptr;
    int (*item_at_)(const void*, int) = nullptr;
    double vx_ = 0, vy_ = 0, vz_ = 0;
    double sent_x_ = 0, sent_y_ = 0, sent_z_ = 0;
    float sent_yaw_ = 0, sent_pitch_ = 0, fly_speed_ = 0.05f;
    int entity_id_ = 0, mode_ = 0, food_ = 20, requested_slot_ = -1;
    int32_t sequence_ = 0;
    uint16_t buttons_ = 0;
    int8_t dropped_ = 0;
    uint8_t input_ = 0, sent_flags_ = 0, idle_ticks_ = 0, jump_delay_ = 0;
    enum class Pose { standing, crouching, low };
    Pose pose_ = Pose::standing;
    static double height(Pose p) {
        return p == Pose::low ? double(.6f) : p == Pose::crouching ? 1.5 : double(1.8f);
    }
    bool positioned_ = false, dead_ = false, sprinting_ = false;
    bool in_water_ = false, swimming_ = false;
    double water_entry_speed_ = 0;
    bool can_fly_ = false, flying_ = false, instant_ = false;
    uint16_t using_item_ = 0;
    uint8_t use_delay_ = 0, attack_delay_ = 0;
    struct Placement {
        int x = 0, y = 0, z = 0;
        uint8_t ticks = 0;
    } placement_;
    struct MiningSound : Placement { bool played = false; };
    MiningSound mining_sound_;
    uint16_t break_sound_ = 0, last_break_ = 0;

    void change_mode(int mode);
    bool move(const World&, uint16_t keys, PlayReply);
    bool send_motion(PlayReply, bool horizontal_collision);
    bool interact(const World&, uint16_t keys, uint16_t pressed, PlayReply, int only_air);
    bool dig_packet(PlayReply, uint8_t action);
    int32_t next_sequence();
};

}  // namespace mc
