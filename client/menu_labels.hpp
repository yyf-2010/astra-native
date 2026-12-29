#pragma once

#include "hud_text.hpp"
#include "inventory.hpp"
#include "item_preview.hpp"
#include <algorithm>
#include <charconv>
#include <string>

namespace astra {

// Only the two display names and small integers needed to label THIS frame.
// Never export item components, lore, full slots, chat or server dialogs.
// Resolve the static vocabulary and rebindable controls in the browser.
class MenuLabels {
    std::string text_;
    bool enabled_=false, local_=false;
    uint32_t serial_=0;
    struct Stamp {
        uint64_t revision;
        uint32_t serial;
        int hover;
        uint8_t opcode;
        bool operator==(const Stamp&) const = default;
    } last_{};
    uint8_t opcode_=0;
    bool reuse_=false;
    void number(int n) {
        char digits[16];
        text_.append(digits, std::to_chars(digits,digits+sizeof digits,n).ptr);
    }
    void field(int n) { text_+=','; number(n); }
  public:
    enum class Result { draw, sync, repeat };
    Result result=Result::draw;
    void invalidate() { last_={}; }
    void begin(bool enabled,bool local,uint32_t serial,uint8_t opcode,bool reuse) {
        enabled_=enabled;
        local_=local;
        serial_=serial;
        opcode_=opcode;
        reuse_=reuse;
        result=Result::draw;
        if (!local || !enabled) invalidate();
        text_.clear();
    }
    void finish() { text_.clear(); }
    bool accepts(const mc::Inventory* inv,int hover,bool animated,uint32_t serial) {
        if (!local_) return true;
        if (serial!=serial_ || (inv!=nullptr)!=enabled_) {
            invalidate();
            result=Result::sync;
            return false;
        }
        if (!inv) return true;
        // No image or item text is retained. The controller must also
        // possess the previous frame's tag on this exact viewing lease.
        const Stamp current{inv->visual_revision(),serial,hover,opcode_};
        if (reuse_ && !animated && current==last_) {
            result=Result::repeat;
            return false;
        }
        last_=current;
        return true;
    }
    const std::string& data() const { return text_; }
    bool capture(const mc::Inventory& inv,int hover) {
        if (!enabled_ || ASTRA_FRAME_WIDTH!=240 || inv.slot_count()<0 || inv.slot_count()>90)
            return local_; // Never fall back to bitmap text on a local-text view.
        if (hover<0 || hover>=inv.slot_count()) hover=-1;
        const auto& focus=hover>=0 ? inv.slot(hover) : inv.hotbar(inv.selected());
        const int damage=std::clamp(focus.damage,0,std::max(0,focus.max_damage));
        const int wear=focus.max_damage>0
            ? int(int64_t(focus.max_damage-damage)*100/focus.max_damage) : -1;
        int used=0;
        for (int i=9;i<=44;++i) used+=!inv.player(i).empty();
        // [version, menu type, top, total, title, selected, used, cursor,
        //  hover, focused id, count, durability, name, marks, registry key]
        text_="[1";
        field(inv.menu_open() ? inv.menu_type() : -1);
        field(inv.menu_size());
        field(inv.slot_count());
        text_+=',';
        const size_t title_start=text_.size();
        text_+=json_string(inv.menu_open() ? inv.title() : "");
        const size_t title_length=text_.size()-title_start;
        field(inv.selected());
        field(used);
        field(inv.cursor().count);
        field(hover);
        field(focus.id);
        field(focus.count);
        field(wear);
        text_+=',';
        const size_t name_start=text_.size();
        text_+=json_string(focus.empty() ? "" : focus.name);
        const size_t name_length=text_.size()-name_start;
        text_+=",[";
        // A positive mark is a right-aligned quantity. A negative mark is
        // a shortcut at the left edge (-10 is the rebindable offhand key).
        // Anchors use live slot geometry, including mounts and crafting.
        auto mark=[&](int x,int y,int n) {
            if (text_.back()!='[') text_+=',';
            number(x); field(y); field(n);
        };
        for (int i=0;i<inv.slot_count();++i) {
            const auto& s=inv.slot(i);
            const int key=inv.shortcut(i);
            if (s.count<2 && key<0) continue;
            const auto c=mc::PreviewSlots::bounds(inv,i);
            if (c.w<=0 || c.h<=0 || c.x<0 || c.y<0 ||
                c.x+c.w>240 || c.y+c.h>180) continue;
            if (key>=0 && key<=9) mark(c.x+1,c.y+c.h-4,-1-key);
            if (s.count>=2) mark(c.x+c.w-1,c.y+c.h-5,std::min(s.count,10000));
        }
        char key[48]{};
        if (!focus.empty()) mc::Inventory::item_name(focus.id,key,sizeof key);
        text_+="],";
        text_+=json_string(key);
        text_+=']';
        // Eleven high bits of the opt-in stream length. Escape-heavy names
        // may exceed that limit. Keep the numeric fields and all marks.
        if (local_ && text_.size()>2047) {
            text_.replace(name_start,name_length,"\"\"");
            text_.replace(title_start,title_length,"\"\"");
        }
        if (text_.size()>2047) text_.clear();
        return local_ || !text_.empty();
    }
};

} // namespace astra
