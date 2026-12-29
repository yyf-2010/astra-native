#pragma once
#include "frame_resolution.h"

#include "play_consumer.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mc {

// Protocol 774. The caller serializes access (including drawing) and owns the
// transport. There is no I/O in ingest(). The backing store lives in PSRAM
// on ESP-IDF. No receive buffer is retained.
struct PreviewSlots;
class Inventory {
public:
    struct Slot {
        int32_t id = 0;
        int32_t count = 0;
        int32_t damage = 0;
        int32_t max_damage = 0;
        uint8_t max_stack = 0;
        uint8_t added = 0;
        uint8_t removed = 0;
        bool enchanted = false;
        uint64_t icon_model = 0, icon_option = 0;
        uint64_t equipment_model = 0;
        uint32_t equipment_dye = 0;
        float icon_value = 0;
        bool icon_number = false;
        char name[64]{};  // Optional visible server text (UTF-8), for UI only.
        bool empty() const { return count == 0; }
    };
    struct Offer {
        Slot cost_a, cost_b, result; // cost_a.count is the current price, cost_b may be empty
        int base_count = 0, uses = 0, max_uses = 0, remaining = 0, xp = 0;
        int special_price = 0, demand = 0;
        float price_multiplier = 0;
        bool locked = false;
    };
    struct Merchant {
        uint32_t revision = 0; // Nonzero for a complete snapshot, even an empty list.
        int selected = -1;     // Last successfully sent index for this list, not a purchase.
        int count = 0, level = 0, xp = 0;
        bool show_progress = false, can_restock = false;
        std::unique_ptr<const Offer[]> entries;
    };
    static constexpr int max_offers = 256;
    enum class Status { ignored, applied, unsupported, malformed, no_memory };

    Inventory();
    ~Inventory();
    Inventory(const Inventory&) = delete;
    Inventory& operator=(const Inventory&) = delete;
    void reset();

    // One decoded Play packet INCLUDING its VarInt ID. Returns true for
    // inventory packets even on error. Check status() separately. A bad or
    // unsupported packet never commits a partial inventory or ends Play.
    static constexpr bool handles(int id) {
        return (id >= 0x11 && id <= 0x14) || id == 0x28 || id == 0x32 || id == 0x39
            || id == 0x5e || id == 0x67 || id == 0x6a;
    }
    bool ingest(const uint8_t* body, size_t n);
    Status status() const { return status_; }
    int unsupported_component() const { return unsupported_component_; } // -1 if none
    uint32_t rejected() const { return rejected_; }

    // Parse one clientbound Slot prefix for other packet consumers. On
    // failure used == 0 and out is unchanged. Discard the containing packet
    // then: added components on this path have no individual length field.
    static Status read_slot(const uint8_t* bytes, size_t n, Slot& out, size_t& used);

    // select() only updates the local view. The caller sends held-slot
    // selection separately. All indices are zero based.
    bool select(int index);
    int selected() const { return selected_; }
    int selected_count() const { return hotbar(selected_).count; }
    void predict_drop(int action);
    const Slot& hotbar(int index) const; // 0..8
    const Slot& player(int index) const; // window 0, slots 0..45
    const Slot& cursor() const;

    bool menu_open() const { return menu_id_ != 0; }
    int menu_id() const { return menu_id_; }
    int menu_type() const { return menu_type_; } // -1 player, -2 mount
    int menu_size() const { return top_; }       // count excluding shared player slots
    int slot_count() const { return total_; }    // all active raw click indices
    int state_id() const { return menu_open() ? menu_state_ : player_state_; }
    // Includes local prediction. The server can reuse its state ID.
    uint64_t visual_revision() const { return visual_revision_; }
    const char* title() const { return title_; } // UI only, may be a translation key
    bool property(int index, int& value) const;
    const Slot& slot(int index) const;           // invalid indices read as empty

    bool merchant() const;
    // Borrow under the same lock as slot(). Null until this window has a
    // complete list. Keep only the window ID and revision across UI events.
    const Merchant* offers() const;
    // Send only the selected recipe index. Success consumes the revision.
    // No predicted item moves or clicks.
    bool select_trade(int window, uint32_t revision, int index, PlayReply reply);

    // Normal pickup, button 0 (left) or 1 (right). Only the explicit reply
    // callback can transmit bytes. The callback consumes the span synchronously.
    // Component-bearing stacks and restricted slots use server reconciliation.
    bool click(int slot, int button, PlayReply reply);
    // Shift + left/right. Use the window of the hit test (0 for the player).
    // The server alone moves items, crafts or completes trades.
    bool quick_move(int window, int slot, int button, PlayReply reply) const;
    bool close(PlayReply reply); // also closes a local player inventory (id 0)

    // Registry labels and log-safe summaries. Neither emits server-supplied text.
    static void item_name(int id, char* out, size_t capacity);
    void tooltip(int slot, char* out, size_t capacity) const;

    void clear_menu();  // Drop transient window and carried stack without a packet.
    static void draw_respawn(uint16_t* pixels);
#if ASTRA_FRAME_WIDTH == 240
    static void draw_experience(uint16_t* pixels, unsigned level, float progress);
#endif
    static constexpr int hotbar_top = ASTRA_FRAME_HEIGHT - (ASTRA_FRAME_WIDTH == 240 ? 20 : 16);
    // Native RGB565 frame. A server menu takes precedence
    // over show_player. Otherwise fill the opaque rows from hotbar_top down.
    // slot_at() returns a raw click index or -1 for background.
    int shortcut(int index) const;
    void render(uint16_t* pixels, int hover = -1, bool show_player = false,
                PreviewSlots* icons = nullptr, bool browser_text = false) const;
    int slot_at(int x, int y, bool show_player = false) const;

private:
    struct Data;
    Data* data_ = nullptr;
    Status status_ = Status::ignored;
    int unsupported_component_ = -1;
    uint32_t rejected_ = 0;
    uint32_t merchant_revision_ = 0; // Survives reset and window ID reuse.
    uint64_t visual_revision_ = 0;
    int selected_ = 0;
    int menu_id_ = 0, menu_type_ = -1, top_ = 0, total_ = 46;
    int player_state_ = 0, menu_state_ = 0;
    char title_[96]{};

    Slot& active_slot(int index) const;
    uint32_t next_merchant_revision();
    Status update(int id, const uint8_t* bytes, size_t n);
};

} // namespace mc
