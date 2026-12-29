#pragma once

#include "hud_text.hpp"
#include "inventory.hpp"

namespace astra {
// Only the active viewer requests this snapshot. Emit changes, never a copy
// of raw component bytes or the prompt/title of the surrounding screen.
class MerchantPanel {
    uint32_t view_ = 0, revision_ = 0;
    int window_ = 0;

    static std::string item(const mc::Inventory::Slot& s) {
        if (s.empty()) return "null";
        char key[96]{};
        mc::Inventory::item_name(s.id, key, sizeof(key));
        return "[" + std::to_string(s.id) + "," + std::to_string(s.count) + "," +
               json_string(key) + "," + json_string(s.name) + "]";
    }
public:
    std::string sample(uint32_t view, const mc::Inventory& inv, bool enabled) {
        const int window = enabled && inv.merchant() ? inv.menu_id() : 0;
        const auto* list = window ? inv.offers() : nullptr;
        const uint32_t revision = list ? list->revision : 0;
        if (!window && !window_) return {};
        if (view == view_ && revision == revision_ && window == window_) return {};
        view_ = view;
        window_ = window;
        revision_ = revision;
        std::string out = "{\"type\":\"merchant\",\"view\":" + std::to_string(view)
            + ",\"window\":" + std::to_string(window) + ",\"revision\":" + std::to_string(revision);
        if (!list) return out + "}";
        out += ",\"level\":" + std::to_string(list->level) + ",\"xp\":" + std::to_string(list->xp) +
               ",\"selected\":" + std::to_string(list->selected) +
               (list->show_progress ? ",\"regular\":true" : ",\"regular\":false") +
               (list->can_restock ? ",\"restock\":true" : ",\"restock\":false") + ",\"rows\":[";
        for (int i=0; i<list->count; ++i) {
            const auto& o = list->entries[i];
            if (i) out += ',';
            out += "[" + item(o.cost_a) + "," + item(o.cost_b) + "," + item(o.result) + "," +
                   std::to_string(o.base_count) + "," + std::to_string(o.uses) + "," +
                   std::to_string(o.max_uses) + "," + std::to_string(o.xp) +
                   (o.locked ? ",true]" : ",false]");
        }
        return out + "]}";
    }
};
} // namespace astra
