#include "inventory.hpp"
#if ASTRA_FRAME_WIDTH == 240
#include "menu_captions.hpp"
#endif
#include "entities.hpp"
#include "item_preview.hpp"
#include "wire.hpp"
#include "native_memory.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

namespace mc {
namespace {

using Slot = Inventory::Slot;
using Status = Inventory::Status;
#include "item_table.inc"

constexpr int player_slots = 46;
constexpr int player_tail = 36;  // main inventory, then hotbar
constexpr int max_slots = 90;    // double chest + player tail
constexpr int property_count = 32;
constexpr int crafter = 7, lectern = 17, merchant_menu = 19;
constexpr uint8_t menu_sizes[] = {
    9, 18, 27, 36, 45, 54, 9, 10, 3, 1, 3, 5, 10, 2, 3, 3, 5, 1, 4, 3, 27, 4, 3, 3, 2
};
constexpr Slot empty_slot{};

int player_offset(const Inventory& inv, int index) {
    if (inv.menu_open() && inv.slot_count() == inv.menu_size()) return -1;
    const int first = !inv.menu_open() || inv.menu_type() == crafter ? 9 : inv.menu_size();
    const int offset = index - first;
    return offset >= 0 && offset < player_tail ? offset : -1;
}

bool default_glint(int id) {
    switch (id) {
    case 987:  // enchanted golden apple
    case 1217: // experience bottle
    case 1221: // written book
    case 1240: // nether star
    case 1244: // enchanted book
    case 1282: // end crystal
    case 1308: // debug stick
        return true;
    default:
        return false;
    }
}

void set_defaults(Slot& item) {
    size_t lo = 0, hi = sizeof(defaults) / sizeof(defaults[0]);
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (defaults[mid].first <= item.id) lo = mid;
        else hi = mid;
    }
    const int value = defaults[lo].durability_or_negative_stack;
    item.max_stack = value < 0 ? uint8_t(-value) : 1;
    item.max_damage = value > 0 ? value : 0;
}

// Fixed-size output. Never retain NBT strings, book pages, profile properties,
// click or hover events. Only visible text is decoded for local display.
struct Text {
    char* out;
    size_t cap;
    size_t length = 0;

    void put(char ch) {
        if (length + 1 < cap) out[length++] = ch;
    }
    void append(const char* s) {
        while (*s && length + 1 < cap) put(*s++);
    }
    void number(uint32_t value) {
        char digits[10];
        int n = 0;
        do {
            digits[n++] = char('0' + value % 10);
            value /= 10;
        } while (value);
        while (n) put(digits[--n]);
    }
    void finish() {
        if (cap) out[length] = 0;
    }

    // Java NBT uses modified UTF-8, including surrogate pairs. Also tolerate
    // conventional four-byte UTF-8. Drop formatting, controls and bidi marks.
    void visible(std::string_view bytes, size_t pos) {
        char part[96];
        size_t used = 0;
        const size_t room = cap - 1 - pos;
        uint32_t high = 0;
        bool formatting = false;
        for (size_t i = 0; i < bytes.size() && used < room;) {
            uint32_t cp = uint8_t(bytes[i++]);
            if (cp >= 0x80) {
                const unsigned n = cp < 0xc0 || cp > 0xf4 ? 0 : cp < 0xe0 ? 1 : cp < 0xf0 ? 2 : 3;
                if (!n || n > bytes.size() - i) break;
                cp &= 0x7f >> (n + 1);
                unsigned j = 0;
                while (j < n && (uint8_t(bytes[i]) & 0xc0) == 0x80) {
                    cp = (cp << 6) | (uint8_t(bytes[i++]) & 63);
                    ++j;
                }
                if (j != n || cp > 0x10ffff || cp < (n == 1 ? 128u : n == 2 ? 2048u : 65536u))
                    continue;
            }
            if (cp >= 0xd800 && cp <= 0xdbff) {
                high = cp;
                continue;
            }
            if (cp >= 0xdc00 && cp <= 0xdfff) {
                if (!high) continue;
                cp = 0x10000 + ((high - 0xd800) << 10) + cp - 0xdc00;
            }
            high = 0;
            if (formatting) {
                formatting = false;
                continue;
            }
            if (cp == 0xa7) {
                formatting = true;
                continue;
            }
            if (cp < 32 || (cp >= 127 && cp < 160) || (cp >= 0x200b && cp <= 0x200f)
                || (cp >= 0x2028 && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069)) continue;
            const int n = cp < 128 ? 1 : cp < 2048 ? 2 : cp < 65536 ? 3 : 4;
            if (used + n > room || used + n > sizeof(part)) break;
            for (int j = n - 1; j > 0; --j) {
                part[used + j] = char(0x80 | (cp & 63));
                cp >>= 6;
            }
            part[used] = char(cp | (n == 1 ? 0 : n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0));
            used += n;
        }
        // Compound keys are unordered. A parent string precedes its "extra"
        // siblings even when they arrived first.
        size_t end = length;
        if (end - pos > room - used) {
            end = pos + room - used;
            while (end > pos && (uint8_t(out[end]) & 0xc0) == 0x80) --end;
        }
        std::memmove(out + pos + used, out + pos, end - pos);
        std::memcpy(out + pos, part, used);
        length = end + used;
    }
};

struct Reader {
    const uint8_t* p;
    size_t left;
    int& bad_component;
    Status failure = Status::malformed;

    bool unsupported(int component = -1) {
        failure = Status::unsupported;
        bad_component = component;
        return false;
    }
    bool skip(size_t n) {
        if (n > left) return false;
        p += n;
        left -= n;
        return true;
    }
    bool byte(uint8_t& b) {
        if (!left) return false;
        b = *p++;
        --left;
        return true;
    }
    bool flag(bool& value) {
        uint8_t b;
        if (!byte(b) || b > 1) return false;
        value = b != 0;
        return true;
    }
    bool flags(unsigned n = 1) {
        bool b;
        while (n--) if (!flag(b)) return false;
        return true;
    }
    bool var(int32_t& value) {
        VarInt decoder;
        uint8_t b;
        while (byte(b)) {
            const Result result = decoder.push(b);
            if (result == Result::invalid) return false;
            if (result == Result::ready) {
                value = decoder.value();
                return true;
            }
        }
        return false;
    }
    bool num(int32_t& value) { return var(value) && value >= 0; }
    bool integer() {
        int32_t value;
        return var(value);
    }
    bool short_int(int& value) {
        if (left < 2) return false;
        value = int(p[0]) * 256 + p[1];
        if (value >= 32768) value -= 65536;
        return skip(2);
    }
    bool fixed(int32_t& value) {
        if (left < 4) return false;
        const uint32_t bits = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16)
                            | (uint32_t(p[2]) << 8) | p[3];
        value = std::bit_cast<int32_t>(bits);
        return skip(4);
    }
    bool nbt_length(int32_t& value) { return fixed(value) && value >= 0; }
    bool nbt_string(std::string_view& s) {
        if (left < 2) return false;
        const size_t n = size_t(p[0]) * 256 + p[1];
        if (!skip(2) || n > left) return false;
        s = std::string_view(reinterpret_cast<const char*>(p), n);
        return skip(n);
    }
    bool nbt(char* label = nullptr, size_t cap = 0);

    bool string() {
        int32_t n;
        return num(n) && n <= 32767 * 3 && skip(n);
    }
    bool option_string() {
        bool b;
        return flag(b) && (!b || string());
    }
    bool option_bytes(size_t n) {
        bool b;
        return flag(b) && (!b || skip(n));
    }
    bool option_var() {
        bool b;
        return flag(b) && (!b || integer());
    }
    // All elements in these protocol arrays consume at least one byte.
    bool array(int32_t& n) {
        return num(n) && size_t(n) <= left && (n <= 16384 || unsupported());
    }
    bool ints(int32_t n) {
        while (n-- > 0) if (!integer()) return false;
        return true;
    }
    bool id_set() {
        int32_t n;
        return num(n) && (n == 0 ? string() : (n <= 16385 && ints(n - 1)));
    }
    bool option_set() {
        bool b;
        return flag(b) && (!b || id_set());
    }
    bool sound() {
        int32_t holder;
        return num(holder) && (holder || (string() && option_bytes(4)));
    }
    bool option_sound() {
        bool b;
        return flag(b) && (!b || sound());
    }
    bool string_pairs() {
        int32_t n;
        if (!array(n)) return false;
        while (n--) if (!string() || !string()) return false;
        return true;
    }
    bool material() { return string() && string_pairs() && nbt(); }
    bool effects();
    bool consumable_effects();
    bool explosion();
    bool predicate(unsigned depth, int id);
    bool profile();
    bool component(int id, Slot* out, uint32_t seen, unsigned depth);
    bool patch(Slot* out, unsigned depth, bool matcher = false);
    bool slot(Slot* out, unsigned depth = 0);
    bool cost(Slot& out);
    bool offer(Inventory::Offer& out);
};

// Iterative network NBT scanner. A frame represents a compound (left == -1)
// or a homogeneous list. No recursion proportional to untrusted NBT depth.
bool Reader::nbt(char* label, size_t cap) {
    struct Frame {
        int32_t left;
        uint8_t element;
        bool visible;
        uint8_t start;
    };
    Frame frames[32];
    size_t depth = 0;
    Text text{label, cap};
    bool visible = label != nullptr;
    size_t pos = 0;
    uint8_t type;
    if (!byte(type) || !type) return false;
    if (visible && type != 8 && type != 9 && type != 10) return false;
    for (;;) {
        if (type == 8) {
            std::string_view s;
            if (!nbt_string(s)) return false;
            if (visible) text.visible(s, pos);
        } else if (type == 9 || type == 10) {
            if (depth == sizeof(frames) / sizeof(frames[0])) return unsupported();
            Frame& f = frames[depth++];
            f = {-1, 0, visible, uint8_t(text.length)};
            if (type == 9 && (!byte(f.element) || f.element > 12 || !nbt_length(f.left)
                || (!f.element && f.left) || size_t(f.left) > left)) return false;
        } else if (type == 7 || type == 11 || type == 12) {
            int32_t n;
            const size_t width = type == 7 ? 1 : type == 11 ? 4 : 8;
            if (!nbt_length(n) || size_t(n) > left / width || !skip(size_t(n) * width)) return false;
        } else {
            constexpr uint8_t widths[] = {0, 1, 2, 4, 8, 4, 8};
            if (type == 0 || type > 6 || !skip(widths[type])) return false;
        }
        for (;;) {
            if (!depth) {
                text.finish();
                return true;
            }
            Frame& f = frames[depth - 1];
            pos = text.length;
            if (f.left < 0) {
                if (!byte(type) || type > 12) return false;
                if (type) {
                    std::string_view key;
                    if (!nbt_string(key)) return false;
                    visible = f.visible && key == "extra" && type == 9;
                    if (f.visible && type == 8 && (key == "text" || key == "translate" || key.empty())) {
                        visible = true;
                        pos = f.start;
                    }
                    break;
                }
            } else if (f.left > 0) {
                --f.left;
                type = f.element;
                visible = f.visible;
                break;
            }
            --depth;
        }
    }
}

bool Reader::effects() {
    int32_t n;
    if (!array(n)) return false;
    while (n--) {
        if (!integer()) return false;  // effect registry ID
        bool hidden;
        do {
            if (!integer() || !integer() || !flags(3) || !flag(hidden)) return false;
        } while (hidden);
    }
    return true;
}

bool Reader::consumable_effects() {
    int32_t n, type;
    if (!array(n)) return false;
    while (n--) {
        if (!num(type)) return false;
        switch (type) {
        case 0: if (!effects() || !skip(4)) return false; break;
        case 1: if (!id_set()) return false; break;
        case 2: break;
        case 3: if (!skip(4)) return false; break;
        case 4: if (!sound()) return false; break;
        default: return unsupported();
        }
    }
    return true;
}

bool Reader::explosion() {
    int32_t n;
    return integer() && array(n) && skip(size_t(n) * 4) && array(n)
        && skip(size_t(n) * 4) && flags(2);
}

bool Reader::predicate(unsigned depth, int id) {
    bool present, exact;
    int32_t n;
    if (!option_set() || !flag(present)) return false;
    if (present) {
        if (!array(n)) return false;
        while (n--) {
            if (!string() || !flag(exact)) return false;
            if (exact ? !string() : (!option_string() || !option_string())) return false;
        }
    }
    if (!flag(present) || (present && !nbt()) || !patch(nullptr, depth + 1, true)
        || !array(n)) return false;
    if (n > 64) return unsupported(id);
    // Partial matches use a tagged choice of predicate type or component
    // presence test, followed by a registry-aware codec value encoded as NBT.
    while (n--) {
        bool predicate_type;
        int32_t kind;
        if (!flag(predicate_type) || !num(kind)) return false;
        if (kind >= (predicate_type ? 14 : component_count)) return unsupported(id);
        if (!nbt()) return false;
    }
    return true;
}

bool Reader::profile() {
    int32_t type, n;
    if (!num(type)) return false;
    if (type == 0) {
        if (!option_string() || !option_bytes(16)) return false;
    } else if (type == 1) {
        if (!skip(16) || !string()) return false;
    } else return unsupported(68);
    if (!array(n)) return false;
    while (n--) if (!string() || !string() || !option_string()) return false;
    return option_string() && option_string() && option_string() && option_var();
}

// Added components use their individual 774 stream codecs, with no size
// envelope. Read the structural fields even for values we don't display.
// Nested stacks and exact matchers pass a null destination to avoid large
// per-level Slot temporaries and leaking their names into the parent.
bool Reader::component(int id, Slot* out, uint32_t seen, unsigned depth) {
    int32_t n, v;
    bool b;
    switch (id) {
    case 0: case 22: case 45: case 55: case 57: case 64: case 76: case 77:
        return nbt();
    case 1: // max_stack_size
        if (!num(v) || v < 1 || v > 127) return false;
        if (out) out->max_stack = uint8_t(v);
        return true;
    case 2: case 3: // max_damage, damage
        if (!num(v)) return false;
        if (out) (id == 2 ? out->max_damage : out->damage) = v;
        return true;
    case 4: case 20: case 34: return true; // unit
    case 5: return flags(2) && skip(4);
    case 6: case 9: // custom_name overrides item_name independent of patch order
        if (out && (id == 6 || !(seen & (1u << 6)))) return nbt(out->name, sizeof(out->name));
        return nbt();
    case 42: return read_equipment_dye(*this,out);
    case 7: case 43: case 50: return skip(4);
    case 8: case 93: case 94: return flag(b) && (b ? integer() : string());
    case 10: return read_icon_tag(*this,out ? &out->icon_model : nullptr,true);
    case 27: case 35: case 63: case 69: return string();
    case 11: // lore
        if (!array(n)) return false;
        while (n--) if (!nbt()) return false;
        return true;
    case 12: case 19: case 31: case 44: case 46: case 61: case 71:
    case 79: case 80: case 81: case 82: case 83: case 84: case 85: case 86:
    case 87: case 88: case 89: case 90: case 91: case 92: case 95: case 96:
    case 98: case 99: case 100: case 101: case 102: case 103:
        return integer();
    case 13: case 41: // enchantments and stored enchantments
        if (!array(n)) return false;
        if (out && n && !(seen & (1u << 21))) out->enchanted = true;
        return ints(n * 2);
    case 14: case 15:
        if (!array(n)) return false;
        while (n--) if (!predicate(depth, id)) return false;
        return true;
    case 16: // attribute modifiers
        if (!array(n)) return false;
        while (n--) {
            if (!integer() || !string() || !skip(8) || !ints(2) || !num(v)) return false;
            if (v > 2) return unsupported(id);
            if (v == 2 && !nbt()) return false;
        }
        return true;
    case 17: return read_icon_variant(*this,out); // custom_model_data
    case 18: return flags() && array(n) && ints(n);
    case 21:
        if (!flag(b)) return false;
        if (out) out->enchanted = b;
        return true;
    case 23: return integer() && skip(4) && flags();
    case 24: return skip(4) && integer() && sound() && flags() && consumable_effects();
    case 25: return slot(nullptr, depth + 1);
    case 26: return skip(4) && option_string();
    case 28: // tool
        if (!array(n)) return false;
        while (n--) {
            if (!id_set() || !option_bytes(4) || !flag(b) || (b && !flags())) return false;
        }
        return skip(4) && integer() && flags();
    case 29: return integer() && skip(4);
    case 30: return skip(24);
    case 32:
        return integer() && sound() && read_equipment_asset(*this,out) && option_string()
            && option_set() && flags(5) && sound();
    case 33: return id_set();
    case 36: return consumable_effects();
    case 37:
        if (!skip(8) || !array(n)) return false;
        while (n--) if (!skip(4) || !option_set() || !skip(8)) return false;
        return skip(12) && option_string() && option_sound() && option_sound();
    case 38: return flags(2) && option_sound() && option_sound();
    case 39:
        if (!ints(2)) return false;
        for (int i = 0; i < 3; ++i) if (!flag(b) || (b && (!integer() || !skip(8)))) return false;
        return skip(8) && option_sound() && option_sound();
    case 40: return ints(2);
    case 47: case 48: case 73: // charged projectiles, bundles, containers
        if (!array(n)) return false;
        while (n--) if (!slot(nullptr, depth + 1)) return false;
        return true;
    case 49: return option_var() && option_bytes(4) && effects() && option_string();
    case 51: return array(n) && ints(n * 2);
    case 52: // writable book
        if (!array(n)) return false;
        while (n--) if (!string() || !option_string()) return false;
        return true;
    case 53: // written book
        if (!string() || !option_string() || !string() || !integer() || !array(n)) return false;
        while (n--) if (!nbt() || !flag(b) || (b && !nbt())) return false;
        return flags();
    case 54:
        return num(v) && (v || material()) && num(v) && (v || (string() && nbt() && flags()));
    case 56: case 58: return integer() && nbt();
    case 59: case 60: case 62:
        if (!flag(b)) return false;
        if (!b) return string();
        if (!num(v)) return false;
        if (v) return true;
        if (id == 60) return material();
        if (id == 59) return sound() && skip(8) && nbt();
        return sound() && nbt() && skip(4) && integer();
    case 65: return flag(b) && (!b || (string() && skip(8))) && flags();
    case 66: return explosion();
    case 67:
        if (!integer() || !array(n)) return false;
        while (n--) if (!explosion()) return false;
        return true;
    case 68: return profile();
    case 70:
        if (!array(n)) return false;
        while (n--) if (!num(v) || (!v && (!string() || !string())) || !integer()) return false;
        return true;
    case 72: return array(n) && ints(n);
    case 74: return string_pairs();
    case 75:
        if (!array(n)) return false;
        while (n--) if (!nbt() || !ints(2)) return false;
        return true;
    case 78: return sound();
    case 97:
        return num(v) && (v || (skip(8) && string() && flag(b) && (!b || nbt())
            && flag(b) && (!b || nbt())));
    default: return unsupported(id);
    }
}

bool Reader::patch(Slot* out, unsigned depth, bool matcher) {
    if (depth > 6) return unsupported();
    int32_t added, removed = 0;
    if (!num(added) || (!matcher && !num(removed))) return false;
    if (added > component_count || removed > component_count - added) return unsupported();
    uint32_t seen[(component_count + 31) / 32]{};
    for (int32_t i = 0; i < added + removed; ++i) {
        int32_t id;
        if (!num(id)) return false;
        if (id >= component_count) return unsupported(id);
        uint32_t& bits = seen[id / 32];
        const uint32_t mask = uint32_t(1) << (id % 32);
        if (bits & mask) return false;
        bits |= mask;
        if (i < added) {
            if (!component(id, out, seen[0], depth)) return false;
        } else if (out) {
            if (id == 1) out->max_stack = 1;
            if (id == 2) out->max_damage = 0;
        }
    }
    if (out) {
        out->added = uint8_t(added);
        out->removed = uint8_t(removed);
        if (!(seen[0] & (1u << 21))) out->enchanted |= default_glint(out->id);
    }
    return true;
}

bool Reader::slot(Slot* out, unsigned depth) {
    int32_t count, id;
    if (!num(count)) return false;
    if (out) *out = {};
    if (!count) return true;
    if (!num(id) || id == 0) return false;
    if (id >= item_count) return unsupported();
    if (out) {
        out->count = count;
        out->id = id;
        set_defaults(*out);
    }
    return patch(out, depth);
}

// 774 ItemCost is an item holder, count and exact component predicate.
// Unlike an ItemStack, it has no removed-component count.
bool Reader::cost(Slot& out) {
    if (!num(out.id) || !out.id || !num(out.count) || !out.count) return false;
    if (out.id >= item_count) return unsupported();
    set_defaults(out);
    return patch(&out, 0, true);
}

bool Reader::offer(Inventory::Offer& out) {
    bool second;
    int32_t bits;
    if (!cost(out.cost_a) || !slot(&out.result) || out.result.empty()
        || !flag(second) || (second && !cost(out.cost_b)) || !flag(out.locked)
        || !fixed(out.uses) || out.uses < 0 || !fixed(out.max_uses) || out.max_uses < 0
        || !fixed(out.xp) || out.xp < 0 || !fixed(out.special_price)
        || !fixed(bits) || !fixed(out.demand)) return false;
    out.price_multiplier = std::bit_cast<float>(bits);
    if (!std::isfinite(out.price_multiplier)) return false;
    out.locked = out.locked || out.uses >= out.max_uses;
    out.remaining = out.locked ? 0 : out.max_uses - out.uses;

    // Only the first payment changes. Keep the protocol's float rounding,
    // widening the integer product and clamping before narrowing the price.
    out.base_count = out.cost_a.count;
    const float adjustment = float(int64_t(out.base_count) * out.demand) * out.price_multiplier;
    if (!std::isfinite(adjustment)) return false;
    const double price = double(out.base_count) + out.special_price
                       + std::max(0.0, std::floor(double(adjustment)));
    out.cost_a.count = int32_t(std::clamp(price, 1.0, double(out.cost_a.max_stack)));
    return true;
}

} // namespace

Inventory::Status Inventory::read_slot(const uint8_t* bytes, size_t n, Slot& out, size_t& used) {
    used = 0;
    if (!bytes || !n) return Status::malformed;
    int bad = -1;
    Reader r{bytes, n, bad};
    Slot parsed;
    if (!r.slot(&parsed)) return r.failure;
    used = n - r.left;
    out = parsed;
    return Status::applied;
}

struct Inventory::Data {
    Slot player[player_slots];
    Slot top[max_slots];
    Slot carried;
    Slot pending[max_slots + 1]; // atomic content replacement including cursor
    int16_t properties[property_count]{};
    uint32_t properties_set = 0;
    Merchant trades;
};

Inventory::Inventory() {
    reset();
}

Inventory::~Inventory() {
    if (!data_) return;
    data_->~Data();
    external_free(data_);
}

void Inventory::reset() {
    void* storage = data_;
    if (storage) {
        data_->~Data();
    } else {
        storage = external_alloc(sizeof(Data));
    }
    data_ = storage ? new (storage) Data{} : nullptr;
    status_ = data_ ? Status::ignored : Status::no_memory;
    selected_ = player_state_ = 0;
    unsupported_component_ = -1;
    rejected_ = 0;
    clear_menu();
}

void Inventory::clear_menu() {
    ++visual_revision_;
    menu_id_ = menu_state_ = top_ = 0;
    menu_type_ = -1;
    total_ = player_slots;
    title_[0] = 0;
    if (data_) {
        data_->carried = {};
        data_->properties_set = 0;
        data_->trades = {};
    }
}

bool Inventory::select(int index) {
    if (index < 0 || index > 8) return false;
    if (selected_!=index) ++visual_revision_;
    selected_ = index;
    return true;
}

const Inventory::Slot& Inventory::player(int index) const {
    return data_ && index >= 0 && index < player_slots ? data_->player[index] : empty_slot;
}

const Inventory::Slot& Inventory::hotbar(int index) const {
    return index >= 0 && index < 9 ? player(36 + index) : empty_slot;
}

const Inventory::Slot& Inventory::cursor() const {
    return data_ ? data_->carried : empty_slot;
}

// Precondition: data_ is present and index is a checked raw window slot.
// Player storage is shared, including direct updates while a menu is open.
Inventory::Slot& Inventory::active_slot(int index) const {
    if (!menu_open()) return data_->player[index];
    const int offset = player_offset(*this, index);
    if (offset >= 0) return data_->player[9 + offset];
    // The crafter appends its output after the player slots.
    return data_->top[menu_type_ == crafter && index == 45 ? 9 : index];
}

const Inventory::Slot& Inventory::slot(int index) const {
    return data_ && index >= 0 && index < total_ ? active_slot(index) : empty_slot;
}

bool Inventory::property(int index, int& value) const {
    if (!data_ || index < 0 || index >= property_count
        || !(data_->properties_set & (uint32_t(1) << index))) return false;
    value = data_->properties[index];
    return true;
}

bool Inventory::merchant() const {
    return menu_open() && menu_type_ == merchant_menu;
}

const Inventory::Merchant* Inventory::offers() const {
    return data_ && merchant() && data_->trades.revision ? &data_->trades : nullptr;
}

uint32_t Inventory::next_merchant_revision() {
    if (++merchant_revision_ == 0) ++merchant_revision_;
    return merchant_revision_;
}

bool Inventory::ingest(const uint8_t* body, size_t n) {
    unsupported_component_ = -1;
    Reader r{body, n, unsupported_component_};
    int32_t id;
    if (!body || !r.num(id)) {
        status_ = Status::malformed;
        return false;
    }
    if (!handles(id)) {
        status_ = Status::ignored;
        return false;
    }
    status_ = data_ ? update(id, r.p, r.left) : Status::no_memory;
    if (status_==Status::applied) ++visual_revision_;
    if (status_ != Status::applied && status_ != Status::ignored) {
        ++rejected_;
        // A rejected list or window transition must not leave a usable
        // previous quote. Late updates for other windows are ignored above.
        if (data_ && (id == 0x32 || id == 0x39 || id == 0x28 || id == 0x11))
            data_->trades = {};
    }
    return true;
}

Inventory::Status Inventory::update(int id, const uint8_t* bytes, size_t n) {
    Reader r{bytes, n, unsupported_component_};
    int32_t window, state, count;
    Slot& pending = data_->pending[0];
    switch (id) {
    case 0x67:
        if (!r.num(count) || r.left || !select(count)) return r.failure;
        return Status::applied;
    case 0x5e:
        if (!r.slot(&pending) || r.left) return r.failure;
        data_->carried = pending;
        return Status::applied;
    case 0x6a: { // internal player inventory index, not a window slot
        if (!r.num(count) || count > 42 || !r.slot(&pending) || r.left) return r.failure;
        // Body and saddle belong to entity equipment, outside the 46-slot screen.
        if (count > 40) return Status::ignored;
        const int index = count < 9 ? count + 36 : count < 36 ? count : count < 40 ? 44 - count : 45;
        data_->player[index] = pending;
        return Status::applied;
    }
    default: break;
    }
    if (!r.num(window)) return r.failure;
    if (id == 0x39 || id == 0x28) {
        if (!window || !r.num(count)) return r.failure;
        char label[sizeof(title_)]{};
        int type = count;
        int top = 0;
        if (id == 0x28) {
            if (count > 5 || !r.skip(4)) return r.failure;
            type = -2;
            top = 2 + 3 * count;
            std::memcpy(label, "Mount", 6);
        } else {
            if (!r.nbt(label, sizeof(label))) return r.failure;
            if (size_t(count) < sizeof(menu_sizes)) top = menu_sizes[count];
        }
        if (r.left) return r.failure;
        clear_menu();
        menu_id_ = window;
        menu_type_ = type;
        top_ = top;
        total_ = top == 0 || type == lectern ? top : top + player_tail;
        std::memcpy(title_, label, sizeof(title_));
        for (int i = 0; i < top; ++i) data_->top[i] = {};
        return Status::applied;
    }
    if (id == 0x11) {
        if (r.left) return r.failure;
        if (window != menu_id_) return Status::ignored;
        clear_menu();
        return Status::applied;
    }
    if (id == 0x32) { // merchant_offers
        if (!merchant() || window != menu_id_) return Status::ignored;
        if (!r.num(count)) return r.failure;
        if (count > max_offers) return Status::unsupported;
        // Minimum cost, stack, two flags, six 32-bit values, plus list footer.
        if (r.left < size_t(count) * 33 + 4) return r.failure;
        std::unique_ptr<Offer[]> entries(count ? new (std::nothrow) Offer[count] : nullptr);
        if (count && !entries) return Status::no_memory;
        for (int i = 0; i < count; ++i)
            if (!r.offer(entries[i])) return r.failure;
        Merchant next;
        if (!r.num(next.level) || !r.num(next.xp) || !r.flag(next.show_progress)
            || !r.flag(next.can_restock) || r.left) return r.failure;
        next.count = count;
        next.entries = std::move(entries);
        next.revision = next_merchant_revision();
        data_->trades = std::move(next);
        return Status::applied;
    }
    if (window && window != menu_id_) return Status::ignored; // late update after close/reopen
    if (id == 0x13) {
        int index, value;
        if (!r.short_int(index) || !r.short_int(value) || r.left || index < 0) return r.failure;
        if (window != menu_id_) return Status::ignored;
        if (index >= property_count) return Status::unsupported;
        data_->properties[index] = int16_t(value);
        data_->properties_set |= uint32_t(1) << index;
        return Status::applied;
    }
    if (!r.num(state)) return r.failure;
    if (id == 0x14) {
        int index;
        if (!r.short_int(index) || index < 0 || index >= (window ? total_ : player_slots)
            || !r.slot(&pending) || r.left) return r.failure;
        (window ? active_slot(index) : data_->player[index]) = pending;
    } else { // 0x12 container_set_content
        if (!r.num(count)) return r.failure;
        if (count > max_slots) return Status::unsupported;
        const bool unknown_menu = window && menu_type_ >= int(sizeof(menu_sizes));
        if (!unknown_menu && count != (window ? total_ : player_slots)) return r.failure;
        for (int i = 0; i <= count; ++i) if (!r.slot(&data_->pending[i])) return r.failure;
        if (r.left) return r.failure;
        if (unknown_menu) top_ = total_ = count;
        for (int i = 0; i < count; ++i)
            (window ? active_slot(i) : data_->player[i]) = data_->pending[i];
        if (window == menu_id_) data_->carried = data_->pending[count];
    }
    (window ? menu_state_ : player_state_) = state;
    return Status::applied;
}

void Inventory::predict_drop(int action) {
    if (!data_ || !action) return;
    auto& stack = data_->player[35+std::abs(action)];
    if (stack.empty()) return;
    ++visual_revision_;
    if (action < 0 || stack.count == 1) stack = {};
    else --stack.count;
}

namespace {

// HashedSlot carries registry-aware component hashes, not the Slot wire
// bytes. Only ordinary pickup of unmodified stacks in unrestricted slots
// predicts slot changes. The server reconciles any unhashable cursor.
struct ClickPacket {
    enum Mode : uint8_t { pickup = 0, quick_move = 1 };
    uint8_t bytes[48];
    size_t size = 0;
    ClickPacket(const Inventory& inv, int slot, int button, Mode mode) {
        byte(0x11);
        integer(inv.menu_id());
        integer(inv.state_id());
        index(slot);
        byte(uint8_t(button));
        byte(mode);
    }
    void byte(uint8_t b) { bytes[size++] = b; }
    void integer(int32_t value) { size += encode(value, bytes + size); }
    void index(int value) { byte(uint8_t(value >> 8)); byte(uint8_t(value)); }
    void hash(const Slot& s) {
        byte(!s.empty());
        if (s.empty()) return;
        integer(s.id);
        integer(s.count);
        byte(0); // added hashes
        byte(0); // removed components
    }
};

bool plain(const Slot& s) {
    return !s.added && !s.removed && s.count <= s.max_stack;
}

void transfer(Slot& from, Slot& to, int amount) {
    if (amount == 0) return;
    if (to.empty()) {
        to = from;
        to.count = 0;
    }
    to.count += amount;
    from.count -= amount;
    if (from.empty()) from = {};
}

void pickup(Slot& target, Slot& carried, int button) {
    if (carried.empty()) {
        transfer(target, carried, button ? (target.count + 1) / 2 : target.count);
    } else if (target.empty() || carried.id == target.id) {
        int amount = button ? 1 : carried.count;
        int space = carried.max_stack - target.count;
        transfer(carried, target, amount < space ? amount : space);
    } else {
        Slot tmp = target;
        target = carried;
        carried = tmp;
    }
}

} // namespace

bool Inventory::click(int index, int button, PlayReply reply) {
    if (!data_ || !reply.send || index < 0 || index >= total_ || (button != 0 && button != 1)) return false;
    Slot& target = active_slot(index);
    Slot& carried = data_->carried;
    const bool ordinary = menu_open() ? player_offset(*this, index) >= 0
                                         || (menu_type_ >= 0 && menu_type_ <= 6)
                                         || menu_type_ == 16
                                       : index >= 9;
    const bool predict = ordinary && plain(target) && plain(carried);
    Slot next = target;
    Slot hand;
    if (predict) {
        hand = carried;
        pickup(next, hand, button);
    }
    const bool changed = next.id != target.id || next.count != target.count;
    ClickPacket packet(*this, index, button, ClickPacket::pickup);
    packet.byte(changed);
    if (changed) {
        packet.index(index);
        packet.hash(next);
    }
    packet.hash(hand);
    if (!reply.send(reply.context, packet.bytes, packet.size)) return false;
    if (changed) target = next;
    carried = hand;
    ++visual_revision_;
    return true;
}

bool Inventory::quick_move(int window, int index, int button, PlayReply reply) const {
    // slot() also returns empty for invalid indices and unavailable storage.
    if (!reply.send || window != menu_id_ || (button != 0 && button != 1) || slot(index).empty())
        return false;
    if (merchant() && index == 2) {
        // Manual payment can produce a server result without a selection.
        // Leave recipe matching and the number of trades to the server.
        const auto* list = offers();
        if (!list || !list->count) return false;
        const auto* first = list->entries.get();
        if (std::all_of(first, first + list->count, [](const Offer& o) { return o.locked; })) return false;
    }
    ClickPacket packet(*this, index, button, ClickPacket::quick_move);
    packet.byte(0); // No predicted slot changes, even for ordinary stacks.
    // Shift leaves the cursor alone. Only unpatched stacks can be hashed
    // exactly here. Let the server reconcile any other carried stack.
    const Slot& hand = cursor();
    packet.hash(hand.added || hand.removed ? empty_slot : hand);
    return reply.send(reply.context, packet.bytes, packet.size);
}

bool Inventory::select_trade(int window, uint32_t revision, int index, PlayReply reply) {
    const Merchant* list = offers();
    if (!reply.send || !list || window != menu_id_ || revision != list->revision
        || index < 0 || index >= list->count || list->entries[index].locked) return false;
    // The window and revision only guard the local UI. Neither is on the wire.
    uint8_t bytes[6] = {0x32};
    const size_t n = 1 + encode(index, bytes + 1);
    if (!reply.send(reply.context, bytes, n)) return false;
    // A synchronous transport may already have delivered a replacement list.
    if (offers() && data_->trades.revision == revision) {
        data_->trades.selected = index;
        data_->trades.revision = next_merchant_revision();
    }
    return true;
}

bool Inventory::close(PlayReply reply) {
    uint8_t bytes[6] = {0x12};
    size_t n = 1 + encode(menu_id_, bytes + 1);
    if (!reply.send || !reply.send(reply.context, bytes, n)) return false;
    clear_menu();
    return true;
}

void Inventory::item_name(int id, char* out, size_t capacity) {
    if (!out || !capacity) return;
    Text text{out, capacity};
    if (id >= 0 && id < item_count) {
        const uint8_t* p = tokens + item_offsets[id / 16];
        int skip = id % 16;
        for (;;) {
            uint8_t token = *p++;
            unsigned word = token & 127;
            if (word >= 124) word = 124 + ((word - 124) << 8) + *p++;
            if (!skip) {
                const char* s = words + word_offsets[word / 16];
                for (unsigned i = 0; i < word % 16; ++i) s += std::strlen(s) + 1;
                text.append(s);
                if (!(token & 128)) text.put('_');
            }
            if ((token & 128) && skip-- == 0) break;
        }
    } else text.append("unknown");
    text.finish();
}

void Inventory::tooltip(int index, char* out, size_t capacity) const {
    if (!out || !capacity) return;
    const Slot& s = slot(index);
    Text text{out, capacity};
    if (s.empty()) {
        text.append("empty");
    } else {
        char name[48];
        item_name(s.id, name, sizeof(name));
        text.append(name);
        text.append(" x");
        text.number(s.count);
        text.append(" #");
        text.number(s.id);
        if (s.max_damage) {
            text.append(" dmg ");
            text.number(s.damage);
            text.put('/');
            text.number(s.max_damage);
        }
        if (s.enchanted) text.append(" *");
    }
    text.finish();
}

namespace {

// Keep server labels intact for the full UTF-8 display on the controller.
// The 3x5 font can only draw a short, single-byte name on the game screen.
bool small_label(const char* text) {
    if (!*text) return false;
    for (; *text; ++text) {
        if (uint8_t(*text) < 32 || uint8_t(*text) > 126) return false;
    }
    return true;
}

// Original 3x5 capitals. Each octal digit describes one row, top first.
uint16_t glyph(unsigned char c) {
    constexpr uint16_t letters[] = {
        025755, 065656, 034443, 065556, 074647, 074644, 034553, 055755, 072227,
        011152, 055655, 044447, 057755, 057775, 025552, 065644, 025573, 065655,
        034217, 072222, 055557, 055552, 055775, 055255, 055222, 071247
    };
    constexpr uint16_t digits[] = {
        075557, 026227, 071747, 071717, 055711, 074717, 074757, 071222, 075757, 075717
    };
    if (c >= 'a' && c <= 'z') c -= 32;
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    if (c >= '0' && c <= '9') return digits[c - '0'];
    switch (c) {
    case ' ': case '_': return 0;
    case '-': return 000700;
    case '+': return 002720;
    case '.': return 000002;
    case '/': return 011244;
    case ':': return 002020;
    case '%': return 051245;
    case '!': return 022202;
    case '*': return 005250;
    case '#': return 057575;
    case '\'': return 022000;
    default: return 061202;
    }
}

#if ASTRA_FRAME_WIDTH == 240
constexpr uint16_t ink = 0x10a3, panel = 0x1966, stone = 0x21c8, line = 0x3a69;
constexpr uint16_t muted = 0xa5f7, gold = 0xfda9, cyan = 0x77da;
#else
constexpr uint16_t ink = 0x0863, panel = 0x10e5, stone = 0x2126, line = 0x39ea;
constexpr uint16_t muted = 0x9d38, gold = 0xff26, cyan = 0x561f;
#endif
constexpr uint16_t white = 0xffff;
constexpr uint16_t violet = 0xe4ff;
constexpr int hotbar_end = ASTRA_FRAME_WIDTH == 240 ? player_slots : 45;

// Each original item glyph is seven pixels square, with three opaque colors
// and a transparent background.
enum Shape : uint8_t {
    parcel, cube, grass, plank, log, glass, chest, bench, furnace, leaves, ore,
    sword, shovel, pick, axe, hoe, bow, arrow, helmet, armor, legs, boots, shield,
    apple, bread, carrot, steak, fish, bowl, gem, ingot, bucket, torch, flask,
    map, compass, book, head, menu, rod, pearl, button_shape
};

struct Sprite { uint16_t row[7]; };
constexpr Sprite art(const char (&pixels)[50]) {
    Sprite result{};
    for (unsigned y = 0; y < 7; ++y) {
        for (unsigned x = 0; x < 7; ++x) {
            const char p = pixels[y * 7 + x];
            if (p != '.') result.row[y] |= uint16_t(p - '0') << (x * 2);
        }
    }
    return result;
}

constexpr Sprite sprites[] = {
    art(".2222.."   // parcel: a folded tag named in the tooltip
        ".23322."
        ".222322"
        ".223222"
        ".222222"
        ".22322."
        ".111..."),
    art("..333.."
        "3333333"
        "3233321"
        "2222111"
        "2322121"
        ".22211."
        "...21.."),
    art("..333.."
        "3333333"
        "3233323"
        "2232111"
        "2322121"
        ".22211."
        "...21.."),
    art("..3333."
        ".332332"
        "3333331"
        "222221."
        ".333332"
        ".222211"
        "..1111."),
    art("..333.."
        ".33133."
        ".31313."
        ".33333."
        ".21212."
        ".21212."
        "..111.."),
    art("..333.."
        ".3...3."
        "3.3.2.3"
        "3..3..2"
        "3.3...2"
        ".3...2."
        "..322.."),
    art("......."
        ".22222."
        "2333332"
        "1113111"
        "2223221"
        "2222221"
        ".11111."),
    art(".33333."
        "3232323"
        "3333333"
        "3232323"
        "1222221"
        "1212121"
        "1222221"),
    art("..333.."
        ".33223."
        "3333221"
        "2111321"
        "2131321"
        ".22211."
        "...21.."),
    art("..33..."
        ".33233."
        "3232323"
        "2333321"
        "2323231"
        ".22211."
        "..111.."),
    art("..222.."
        "2232222"
        "2222321"
        "2322111"
        "2222321"
        ".32211."
        "...21.."),
    art(".....23"   // sword, shovel, pick, axe, hoe (registry order)
        "....233"
        "...233."
        ".1.23.."
        "..13..."
        ".1..1.."
        "2......"),
    art("....233"
        "...2333"
        "...2332"
        "...12.."
        "..1...."
        ".1....."
        "11....."),
    art("..2332."
        ".33..23"
        "....123"
        "...1..2"
        "..1...."
        ".1....."
        "11....."),
    art("...2333"
        "...2333"
        "..13333"
        "...1.32"
        "..1...."
        ".1....."
        "11....."),
    art("...2332"
        "...32.."
        "....1.."
        "...1..."
        "..1...."
        ".1....."
        "11....."),
    art("..33..."
        ".2.13.."
        ".2..13."
        ".2...13"
        "..2.13."
        "..213.."
        "..33..."),
    art("....333"
        ".....33"
        "....3.3"
        "...1..."
        "2.1...."
        ".1....."
        "221...."),
    art("..333.."
        ".33333."
        "3322233"
        "32...23"
        "2.....2"
        "2.....2"
        "......."),
    art(".33.33."
        "3332333"
        "3222223"
        ".22222."
        ".23232."
        ".22222."
        "..111.."),
    art("3333333"
        "3222223"
        ".22.22."
        ".22.22."
        ".22.22."
        ".22.22."
        ".11.11."),
    art("......."
        ".22.22."
        ".32.32."
        ".32.32."
        "332.332"
        "222.222"
        "111.111"),
    art(".33333."
        "3322233"
        "3211123"
        "3213123"
        ".32123."
        "..323.."
        "...3..."),
    art("...13.."   // apple
        "..13..."
        ".33222."
        "3322222"
        "3222222"
        ".22222."
        "..1.1.."),
    art("...333."
        ".333323"
        "3333233"
        "3323332"
        "3233321"
        ".22221."
        "..111.."),
    art("....1.1"
        "...3311"
        "..3331."
        "..332.."
        ".332..."
        ".32...."
        "32....."),
    art("....22."
        "..32222"
        ".332222"
        "3222221"
        "322221."
        ".2221.."
        "..11..."),
    art(".1....."
        ".12.23."
        ".123333"
        "..23313"
        ".12.22."
        ".1....."
        "......."),
    art("......."
        ".33333."
        "3222223"
        "1111111"
        ".12221."
        ".12221."
        "..111.."),
    art("..333.."   // gem
        ".33323."
        "3332321"
        "2323221"
        ".23221."
        "..221.."
        "...1..."),
    art("......."
        "...333."
        "..33332"
        ".333322"
        "3333221"
        ".22211."
        "......."),
    art(".11111."   // bucket: color 3 is the fill
        "1333331"
        "1322231"
        "1222221"
        ".12221."
        ".12221."
        "..111.."),
    art("....3.."   // torch: diagonal wood, wick, warm/cool light
        "...332."
        "...333."
        "..122.."
        "..11..."
        ".11...."
        ".1....."),
    art("..222.."
        "..333.."
        "...2..."
        "..222.."
        ".23222."
        ".23332."
        "..111.."),
    art(".333321"   // map: trail in the middle, folded corners
        "3222321"
        "3233321"
        "3223221"
        "3333221"
        "3222231"
        "123333."),
    art("..222.."   // compass: asymmetric needle
        ".22222."
        "2222322"
        "2223322"
        "2233222"
        ".22222."
        "..111.."),
    art("..22231"
        ".222331"
        "2233331"
        "2211331"
        "2222331"
        "333332."
        "22222.."),
    art(".22222."   // player head
        ".22122."
        ".33333."
        ".13131."
        ".33333."
        ".33133."
        "..222.."),
    art(".22222."   // menu panel
        "2333332"
        "2222222"
        "2322322"
        "2222222"
        "2322322"
        ".22222."),
    art(".....22"   // stick or rod
        "....32."
        "...32.."
        "..32..."
        ".32...."
        "32....."
        "2......"),
    art("..333.."   // pearl or round resource
        ".33322."
        "3332221"
        "3322221"
        "3222221"
        ".22221."
        "..111.."),
    art("......."
        "......."
        ".3333.."
        "332221."
        "222221."
        ".1111.."
        ".......")
};
static_assert(sizeof(sprites) / sizeof(*sprites) == button_shape + 1);

enum Palette : uint8_t {
    neutral, shale, sand, soil, turf, wood, bark, birch, redwood, tealwood, green,
    aqua, ice, red, amber, bronze, iron, diamond, darkmetal, flame, soul,
    redflame, water, lava, frost, paper, needle, purple, skin, emerald, copper,
    dough, meat, marine
};

constexpr uint16_t rgb(uint32_t c) {
    return uint16_t(((c >> 8) & 0xf800) | ((c >> 5) & 0x07e0) | ((c >> 3) & 0x001f));
}

// The colors are RGB565 at compile time. A light edge remains visible even
// on dark items so a single pixel separates the silhouette from its background.
constexpr uint16_t pigments[][3] = {
    {rgb(0x50617d), rgb(0x8799b7), rgb(0xe5eef9)}, // neutral
    {rgb(0x566474), rgb(0x94a0a9), rgb(0xc4cfd8)}, // shale
    {rgb(0xa27942), rgb(0xe0b775), rgb(0xffe8ae)}, // sand
    {rgb(0x78462b), rgb(0xae7444), rgb(0xdca668)}, // soil
    {rgb(0x74452c), rgb(0xb27b48), rgb(0x8cdf58)}, // turf
    {rgb(0x87522a), rgb(0xca8f4b), rgb(0xffce7c)}, // wood
    {rgb(0x694229), rgb(0x9a653b), rgb(0xd8ac70)}, // bark
    {rgb(0x846447), rgb(0xd8bb92), rgb(0xffedc5)}, // birch
    {rgb(0x773c58), rgb(0xad5f77), rgb(0xf6b0ae)}, // redwood
    {rgb(0x30686c), rgb(0x48aba1), rgb(0x9ad9c1)}, // tealwood
    {rgb(0x457b43), rgb(0x63a950), rgb(0xb3e571)}, // green
    {rgb(0x4ca4b9), rgb(0x7bdde1), rgb(0xecffff)}, // aqua
    {rgb(0x4679bf), rgb(0x89c3f6), rgb(0xe8f9ff)}, // ice
    {rgb(0x81a943), rgb(0xe34d47), rgb(0xff9680)}, // red
    {rgb(0xa96528), rgb(0xf0ad3f), rgb(0xffe997)}, // amber
    {rgb(0xae7743), rgb(0xe09853), rgb(0xffd498)}, // bronze
    {rgb(0xb17d49), rgb(0xa2bbc9), rgb(0xf0f6fc)}, // iron
    {rgb(0xb17d49), rgb(0x4ac1c0), rgb(0xa0fff3)}, // diamond
    {rgb(0xa0744d), rgb(0x8b7e97), rgb(0xc4b5cd)}, // darkmetal
    {rgb(0xcc8851), rgb(0xff8244), rgb(0xffed86)}, // flame
    {rgb(0xb5a2bb), rgb(0x53bbf7), rgb(0xbaffff)}, // soul
    {rgb(0xca814e), rgb(0xdc3a43), rgb(0xffa88d)}, // redflame
    {rgb(0xb9cbd9), rgb(0x697a91), rgb(0x4ebcff)}, // water
    {rgb(0xc5c8d3), rgb(0x796d72), rgb(0xff8546)}, // lava
    {rgb(0xb9cbd9), rgb(0x697a91), rgb(0xf4fcff)}, // frost
    {rgb(0xbf945e), rgb(0xffe1a0), rgb(0x72b49c)}, // paper
    {rgb(0x65778f), rgb(0xcddce5), rgb(0xe7505b)}, // needle
    {rgb(0x6e5396), rgb(0xc592e8), rgb(0xffd3f4)}, // purple
    {rgb(0x46352c), rgb(0xa86748), rgb(0xf3ba8c)}, // skin
    {rgb(0x417b67), rgb(0x31c887), rgb(0xa4ffc4)}, // emerald
    {rgb(0x966040), rgb(0xc87955), rgb(0xffb97e)}, // copper
    {rgb(0x88502d), rgb(0xcc8653), rgb(0xf3c780)}, // dough
    {rgb(0x914d54), rgb(0xda7478), rgb(0xffb1a0)}, // meat
    {rgb(0x586789), rgb(0x7ec7cf), rgb(0xe1eaf5)}  // marine
};
static_assert(sizeof(pigments) / sizeof(*pigments) == marine + 1);

struct Icon { Shape shape; Palette palette; };
struct IconRange { uint16_t first, last; Icon icon; };

// Protocol 774 item IDs. Tools and armor form regular groups and are handled
// arithmetically below. Unlisted blocks get a cube; other items get a parcel.
constexpr IconRange art_ranges[] = {
    {27, 27, {grass, turf}},            // grass block
    {28, 32, {cube, soil}},             // dirt family and mud
    {36, 37, {plank, wood}},
    {38, 38, {plank, birch}},
    {39, 40, {plank, wood}},
    {41, 41, {plank, redwood}},
    {42, 42, {plank, bark}},
    {43, 45, {plank, birch}},
    {46, 46, {plank, redwood}},
    {47, 47, {plank, tealwood}},
    {59, 61, {cube, sand}},
    {62, 62, {cube, copper}},           // red sand
    {64, 65, {ore, darkmetal}},         // coal ore
    {66, 69, {ore, copper}},            // iron and copper ore
    {70, 71, {ore, amber}},
    {72, 73, {ore, redflame}},
    {74, 75, {ore, emerald}},
    {76, 77, {ore, ice}},
    {78, 79, {ore, diamond}},
    {80, 80, {ore, amber}},
    {81, 81, {ore, iron}},
    {134, 135, {log, bark}},
    {136, 136, {log, birch}},
    {137, 138, {log, wood}},
    {139, 139, {log, redwood}},
    {140, 140, {log, birch}},
    {141, 144, {log, bark}},
    {145, 145, {log, redwood}},
    {146, 146, {log, tealwood}},
    {147, 170, {log, birch}},           // bamboo and stripped wood
    {171, 181, {log, wood}},
    {182, 192, {leaves, green}},
    {195, 196, {glass, aqua}},
    {304, 304, {plank, copper}},        // bricks
    {317, 318, {bench, wood}},          // bookshelves
    {320, 320, {grass, turf}},          // mossy cobblestone
    {321, 321, {cube, purple}},         // obsidian
    {322, 322, {torch, flame}},
    {331, 331, {chest, amber}},
    {332, 332, {bench, wood}},          // crafting
    {334, 334, {furnace, shale}},
    {338, 339, {cube, ice}},            // ice and snow block
    {359, 359, {cube, redwood}},        // netherrack
    {360, 361, {cube, bark}},
    {365, 365, {torch, soul}},
    {408, 408, {glass, aqua}},
    {439, 439, {chest, tealwood}},
    {522, 522, {cube, ice}},
    {530, 561, {glass, aqua}},          // stained glass and panes
    {679, 679, {cube, ice}},
    {717, 717, {gem, redflame}},        // redstone dust
    {718, 718, {torch, redflame}},
    {727, 727, {furnace, shale}},       // hopper
    {745, 745, {chest, bronze}},
    {746, 746, {cube, redflame}},       // TNT
    {862, 862, {armor, purple}},        // elytra
    {887, 887, {helmet, emerald}},
    {892, 892, {bowl, wood}},
    {893, 893, {apple, red}},
    {894, 894, {bow, wood}},
    {895, 895, {arrow, iron}},
    {896, 897, {gem, darkmetal}},
    {898, 898, {gem, diamond}},
    {899, 899, {gem, emerald}},
    {900, 900, {gem, ice}},
    {901, 901, {gem, iron}},
    {902, 902, {gem, purple}},
    {903, 903, {gem, iron}},
    {904, 904, {ingot, iron}},
    {905, 905, {gem, copper}},
    {906, 906, {ingot, copper}},
    {907, 907, {gem, amber}},
    {908, 908, {ingot, amber}},
    {909, 910, {ingot, darkmetal}},
    {946, 946, {rod, wood}},            // stick
    {947, 947, {bowl, wood}},
    {953, 953, {bread, dough}},
    {983, 983, {steak, meat}},
    {984, 984, {steak, dough}},
    {986, 987, {apple, amber}},
    {1012, 1012, {bucket, iron}},
    {1013, 1013, {bucket, water}},
    {1014, 1014, {bucket, lava}},
    {1015, 1015, {bucket, frost}},
    {1016, 1016, {pearl, ice}},
    {1018, 1018, {bucket, frost}},
    {1019, 1024, {bucket, water}},
    {1028, 1028, {map, paper}},
    {1029, 1029, {book, dough}},
    {1030, 1030, {pearl, emerald}},
    {1031, 1033, {pearl, sand}},
    {1034, 1034, {compass, needle}},
    {1035, 1035, {compass, soul}},
    {1053, 1053, {rod, wood}},          // fishing rod
    {1054, 1054, {compass, amber}},
    {1057, 1060, {fish, marine}},
    {1061, 1062, {fish, dough}},
    {1102, 1102, {bread, dough}},       // cookie
    {1104, 1104, {map, paper}},
    {1106, 1106, {steak, red}},         // melon slice
    {1110, 1110, {steak, meat}},
    {1111, 1111, {steak, dough}},
    {1112, 1112, {steak, meat}},
    {1113, 1113, {steak, dough}},
    {1115, 1115, {pearl, tealwood}},
    {1121, 1121, {flask, purple}},
    {1128, 1128, {pearl, emerald}},
    {1217, 1217, {flask, emerald}},
    {1220, 1221, {book, dough}},
    {1227, 1227, {carrot, flame}},
    {1228, 1230, {bread, dough}},
    {1231, 1231, {map, paper}},
    {1232, 1232, {carrot, amber}},
    {1235, 1235, {head, skin}},
    {1241, 1241, {bread, amber}},
    {1244, 1244, {book, purple}},
    {1249, 1249, {steak, meat}},
    {1250, 1250, {steak, dough}},
    {1251, 1251, {bowl, wood}},
    {1264, 1264, {steak, meat}},
    {1265, 1265, {steak, dough}},
    {1287, 1287, {carrot, red}},
    {1290, 1291, {flask, purple}},
    {1294, 1294, {flask, soul}},
    {1295, 1295, {shield, wood}},
    {1331, 1331, {sword, diamond}},
    {1339, 1339, {bow, iron}},
    {1340, 1340, {bowl, green}},
    {1354, 1354, {chest, bark}},
    {1355, 1356, {furnace, shale}},
    {1357, 1360, {bench, wood}},
    {1363, 1363, {torch, flame}},
    {1364, 1364, {torch, soul}},
    {1373, 1373, {pearl, red}},
    {1374, 1374, {pearl, amber}},
    {1384, 1384, {cube, purple}},
    {1385, 1397, {cube, darkmetal}}
};

constexpr bool art_ranges_sorted() {
    for (size_t i = 1; i < sizeof(art_ranges) / sizeof(*art_ranges); ++i) {
        if (art_ranges[i - 1].last >= art_ranges[i].first) return false;
    }
    return true;
}
static_assert(art_ranges_sorted());

Icon icon_of(int id) {
    constexpr Palette tool_materials[] = {wood, bronze, shale, amber, iron, diamond, darkmetal};
    constexpr Palette armor_materials[] = {wood, copper, shale, iron, diamond, amber, darkmetal};
    constexpr Palette buttons[] = {shale,darkmetal,wood,bark,birch,wood,bronze,skin,bark,birch,
                                   redwood,sand,redwood,tealwood};
    if (id >= 749 && id <= 762) return {button_shape,buttons[id-749]};
    if (id >= 911 && id <= 945) {
        const int i = id - 911;
        return {Shape(sword + i % 5), tool_materials[i / 5]};
    }
    if (id >= 954 && id <= 981) {
        const int i = id - 954;
        return {Shape(helmet + i % 4), armor_materials[i / 4]};
    }
    size_t lo = 0, hi = sizeof(art_ranges) / sizeof(*art_ranges);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const IconRange& range = art_ranges[mid];
        if (id < range.first) hi = mid;
        else if (id > range.last) lo = mid + 1;
        else return range.icon;
    }
    return id > 0 && id <= 836 ? Icon{cube, shale} : Icon{parcel, neutral};
}

struct Cell {
    int x, y;
#if ASTRA_FRAME_WIDTH == 240
    int w = 19, h = 14;
#else
    int w = 14, h = 10;
#endif
    bool bar = false;
};

// Shared by the renderer, PreviewSlots::bounds() and slot_at(). The 240-wide
// view leaves rows 26..40 and 64..94 free for the frontend's labels.
constexpr Cell trade_cells[] = {
#if ASTRA_FRAME_WIDTH == 240
    {20, 43, 26, 18}, {72, 43, 26, 18}, {146, 43, 26, 18}
#else
    {12, 29, 18, 16}, {47, 29, 18, 16}, {98, 29, 18, 16}
#endif
};
static_assert(menu_sizes[merchant_menu] == sizeof(trade_cells) / sizeof(Cell));

#if ASTRA_FRAME_WIDTH == 240
constexpr int side_x = 190;
constexpr int carried_x = side_x + 6, carried_y = 25;
constexpr int footer_y = 171;

Cell cell(const Inventory& inv, int index, bool expanded) {
    if (!expanded) {
        if (index == 45) return {2, Inventory::hotbar_top + 1, 21, 18, true};
        return {25 + (index - 36) * 23, Inventory::hotbar_top + 1, 22, 18, true};
    }
    const int i = player_offset(inv, index);
    if (!inv.menu_open()) {
        if (index == 0) return {162, 36};
        if (index <= 4) return {102 + ((index - 1) % 2) * 20, 28 + ((index - 1) / 2) * 15};
        if (index <= 8) return {6 + (index - 5) * 20, 28};
        if (index == 45) return {6, 65};
    } else if (i < 0) {
        const int type = inv.menu_type();
        if (type == merchant_menu) return trade_cells[index];
        if (type == 6 || type == crafter || type == 12) {
            if ((type == crafter && index == 45) || (type == 12 && index == 0))
                return {110, 37};
            const int grid = type == 12 ? index - 1 : index;
            return {26 + grid % 3 * 20, 22 + grid / 3 * 15};
        }
        if (type == -2) {
            if (index < 2) return {6, 22 + index * 15};
            const int columns = (inv.menu_size() - 2) / 3;
            const int storage = index - 2;
            return {46 + storage % columns * 20, 22 + storage / columns * 15};
        }
        return {6 + index % 9 * 20, 13 + index / 9 * 15};
    }
    return {6 + i % 9 * 20, 110 + i / 9 * 15, 19, 14, i >= 27};
}
#else
Cell cell(const Inventory& inv, int index, bool expanded) {
    if (!expanded) return {8 + (index - 36) * 16, 104, 16, 16, true};
    const int i = player_offset(inv, index);
    if (inv.menu_open() && i < 0) {
        const int type = inv.menu_type();
        if (type == merchant_menu) return trade_cells[index];
        if (type == 6 || type == crafter || type == 12) {
            if ((type == crafter && index == 45) || (type == 12 && index == 0))
                return {94, 29};
            const int grid = type == 12 ? index - 1 : index;
            return {32 + grid % 3 * 14, 19 + grid / 3 * 10};
        }
        if (type == -2) {
            if (index < 2) return {3, 19 + index * 10};
            const int columns = (inv.menu_size() - 2) / 3;
            const int storage = index - 2;
            return {32 + storage % columns * 14, 19 + storage / columns * 10};
        }
        return {3 + index % 9 * 14, 8 + index / 9 * 10};
    }
    if (!inv.menu_open()) {
        if (index == 0) return {102, 29};
        if (index <= 4) return {57 + (index - 1) % 2 * 14, 24 + (index - 1) / 2 * 10};
        if (index <= 8) return {3, 17 + (index - 5) * 10};
        if (index == 45) return {23, 47};
    }
    return {3 + i % 9 * 14, 69 + i / 9 * 10 + (i >= 27 ? 2 : 0), 14, 10, i >= 27};
}

#endif

struct Canvas {
    uint16_t* pixels;
    PreviewSlots* icons = nullptr;
    bool browser_text = false;
    void rect(int x, int y, int w, int h, uint16_t color) const {
        // All rectangles come from the fixed layout, never from a packet.
        for (int j = 0; j < h; ++j) {
            uint16_t* dst = pixels + (y + j) * ASTRA_FRAME_WIDTH + x;
            for (int i = 0; i < w; ++i) dst[i] = color;
        }
    }
    void trade_symbols() const {
        constexpr int y = trade_cells[0].y + trade_cells[0].h / 2;
        constexpr int plus = (trade_cells[0].x + trade_cells[0].w + trade_cells[1].x) / 2;
        constexpr int tail = trade_cells[1].x + trade_cells[1].w + 8;
        constexpr int tip = trade_cells[2].x - 9;
        rect(plus - 5, y - 1, 10, 2, muted);
        rect(plus - 1, y - 5, 2, 10, muted);
        rect(tail, y - 1, tip - tail, 2, cyan);
        for (int i = 0; i < 6; ++i) rect(tip - i, y - 1 - i, 1, 2 + 2 * i, cyan);
    }
    void letter(int x, int y, unsigned char ch, uint16_t color) const {
        if (browser_text) return;
        unsigned bits = glyph(ch);
        for (int j = 4; j >= 0; --j) {
            for (int i = 2; i >= 0; --i, bits >>= 1) {
                if (bits & 1) pixels[(y + j) * ASTRA_FRAME_WIDTH + x + i] = color;
            }
        }
    }
    void label(int x, int y, const char* s, uint16_t color, int chars = 39) const {
        if (browser_text) return;
        while (*s && x <= ASTRA_FRAME_WIDTH - 3 && chars > 0) {
            const unsigned char c = *s++;
            if ((c & 0xc0) == 0x80) continue;
            letter(x, y, c, color);
            x += 4;
            --chars;
        }
    }
#if ASTRA_FRAME_WIDTH == 240
    void caption(int x, int y, const captions::Caption& text, uint16_t color) const {
        if (browser_text) return;
        for (auto row : text.rows) {
            auto* p = pixels + y++ * ASTRA_FRAME_WIDTH + x;
            for (; row; row &= row - 1) p[__builtin_ctz(row)] = color;
        }
    }
    void hand_key(int x, int y, bool use) const {
        if (browser_text) return;
        constexpr uint8_t keys[2][7] = {
            {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}, // X
            {0x0e,0x11,0x01,0x1d,0x11,0x11,0x0e}, // G
        };
        rect(x, y, 11, 11, line);
        rect(x + 1, y + 1, 9, 9, stone);
        for (int j = 0; j < 7; ++j)
            for (int i = 0; i < 5; ++i)
                if ((keys[use][j] >> i) & 1) pixels[(y + j + 2) * ASTRA_FRAME_WIDTH + x + i + 3] = gold;
    }
    void mouse(int x, int y, bool right) const {
        rect(x + 2, y, 7, 13, muted);
        rect(x, y + 2, 11, 9, muted);
        rect(x + 1, y + 1, 9, 11, muted);
        rect(x + 1, y + 1, 9, 10, panel);
        rect(x + 2, y + 11, 7, 1, panel);
        rect(x + 1, y + 6, 9, 1, muted);
        rect(x + 5, y + 1, 1, 5, muted);
        rect(x + (right ? 6 : 1), y + 1, 4, 5, cyan);
    }
    void gear_hint(Cell c, unsigned i) const {
        constexpr uint8_t shapes[4][7] = {
            {0x3e,0x41,0x41,0x7f,0x63,0x41,0x00},
            {0x22,0x5d,0x41,0x63,0x22,0x22,0x3e},
            {0x3e,0x3e,0x22,0x2a,0x2a,0x2a,0x36},
            {0x00,0x36,0x36,0x22,0x63,0x55,0x77},
        };
        for (int y = 0; y < 7; ++y)
            for (int x = 0; x < 7; ++x)
                if ((shapes[i][y] >> x) & 1) pixels[(c.y + y + 3) * ASTRA_FRAME_WIDTH + c.x + x + 6] = line;
    }
    void preview(const Slot& item) const {
        constexpr int x = side_x + 9, y = 65;
        rect(x - 4, y - 4, 40, 40, line);
        rect(x - 3, y - 3, 38, 38, ink);
        if (item.empty()) return;
        if (icons) {
            icons->add(item,x,y,32,32);
        } else if (const auto* tile = preview_icon(item)) {
            for (int i = 0; i < 64; ++i)
                if (uint16_t color = tile->texels[i])
                    rect(x + 4 * (i & 7), y + 4 * (i >> 3), 4, 4, color);
        } else {
            const auto art = icon_of(item.id);
            const auto& colors = pigments[art.palette];
            int dy = y + 2;
            for (uint16_t row : sprites[art.shape].row) {
                for (int dx = x + 2; row; dx += 4, row >>= 2)
                    if (const unsigned color = row & 3) rect(dx, dy, 4, 4, colors[color - 1]);
                dy += 4;
            }
        }
    }
    void heading(int x, int y, const char* s, uint16_t color) const {
        for (; *s && x + 6 <= ASTRA_FRAME_WIDTH; ++s, x += 8) {
            unsigned bits = glyph(*s);
            for (int j = 8; j >= 0; j -= 2) {
                for (int i = 4; i >= 0; i -= 2, bits >>= 1) {
                    if (bits & 1) rect(x + i, y + j, 2, 2, color);
                }
            }
        }
    }
#endif
    void number(int x, int y, unsigned count, uint16_t color) const {
        if (browser_text) return;
        char digits[11];
        Text text{digits, sizeof(digits)};
        text.number(count);
        text.finish();
        label(x, y, digits, color);
    }
    void icon(int x, int y, Icon art) const {
        const auto& colors = pigments[art.palette];
        for (uint16_t row : sprites[art.shape].row) {
            uint16_t* dst = pixels + y++ * ASTRA_FRAME_WIDTH + x;
            for (int i = 0; row; ++i, row >>= 2) {
                const unsigned color = row & 3;
                if (color) dst[i] = colors[color - 1];
            }
        }
    }
    void count_at(Cell c, unsigned count) const {
        if (browser_text) return;
        if (count < 2) return;
        const int right = c.x + c.w - 2;
#if ASTRA_FRAME_WIDTH == 240
        const int y = c.y + c.h - 7;
#else
        const bool large = c.h == 16;
        const int y = c.y + (large ? 9 : 3);
#endif
        if (count > 99) {
            letter(right - 2, y, '+', white);
            return;
        }
        if (count >= 10) {
#if ASTRA_FRAME_WIDTH != 240
            if (!large) rect(right - 6, y, 7, 5, ink);
#endif
            letter(right - 6, y, '0' + count / 10, white);
        }
        letter(right - 2, y, '0' + count % 10, white);
    }
    void stack(Cell c, const Slot& item, bool selected, bool hover, int key) const {
#if ASTRA_FRAME_WIDTH == 240
        const bool large = c.h == 18;
        const uint16_t edge = hover || key == 9 ? cyan : selected ? gold : line;
#else
        const bool large = c.h == 16;
        const uint16_t edge = hover ? cyan : selected ? gold : line;
#endif
#if ASTRA_FRAME_WIDTH == 240
        // Paint each cell pixel once before adding glyphs.
        auto* top = pixels + c.y * ASTRA_FRAME_WIDTH + c.x;
        auto* bottom = top + (c.h - 1) * ASTRA_FRAME_WIDTH;
        for (int i = 0; i < c.w; ++i) top[i] = bottom[i] = edge;
        const uint16_t fill = hover ? 0x2aab : c.bar ? stone : panel;
        for (auto* row = top + ASTRA_FRAME_WIDTH; row < bottom; row += ASTRA_FRAME_WIDTH) {
            row[0] = row[c.w - 1] = edge;
            for (int i = 1; i < c.w - 1; ++i) row[i] = fill;
        }
#else
        rect(c.x, c.y, c.w, c.h, edge);
        rect(c.x + 1, c.y + 1, c.w - 2, c.h - 2, c.bar ? stone : panel);
#endif
        if (selected && hover) {
            rect(c.x + 2, c.y, c.w - 4, 1, gold);
            rect(c.x + 2, c.y + c.h - 1, c.w - 4, 1, gold);
        }
#if ASTRA_FRAME_WIDTH == 240
        if (!browser_text && large && key >= 0)
            letter(c.x + 2, c.y + 11, key == 9 ? 'G' : '1' + key, key == 9 ? cyan : selected ? gold : muted);
        if (item.empty()) return;
        const int x = c.x + (large ? 7 : 2), y = c.y + 2;
        // The atlas is immutable once published. Load a single snapshot so
        // a tile arriving during a frame cannot produce a partially drawn icon.
        if (icons) {
            icons->add(item,c.x,c.y,c.w,c.h);
        } else if (const auto* tile = preview_icon(item)) {
            for (int r = 0; r < 8; ++r) {
                uint16_t* dst = pixels + (y + r) * ASTRA_FRAME_WIDTH + x;
                for (int i = 0; i < 8; ++i)
                    if (const auto color = tile->texels[r * 8 + i]) dst[i] = color;
            }
        } else {
            icon(c.x + (large ? 6 : 2), y, icon_of(item.id));
        }
#else
        if (large && key >= 0) letter(c.x + 2, c.y + 9, '1' + key, selected ? gold : muted);
        if (item.empty()) return;
        icon(c.x + (large ? 4 : item.count > 1 ? 1 : 3), c.y + (large ? 2 : 1),
             icon_of(item.id));
#endif
        count_at(c, item.count);
        if (item.enchanted) {
            rect(c.x + c.w - 4, c.y + 1, 1, 2, violet);
            rect(c.x + c.w - 5, c.y + 2, 3, 1, violet);
        }
        if (item.max_damage > 0 && item.damage > 0) {
            const int remaining = item.max_damage > item.damage ? item.max_damage - item.damage : 0;
            const int width = int(int64_t(remaining) * 12 / item.max_damage);
            rect(c.x + 1, c.y + c.h - 2, 12, 1, 0xd187);
            rect(c.x + 1, c.y + c.h - 2, width, 1, 0x6711);
        }
    }
};

} // namespace

#include "slot_icons.inc"

int Inventory::slot_at(int x, int y, bool show_player) const {
    const bool expanded = menu_open() || show_player;
    if (x < 0 || y < 0 || x >= ASTRA_FRAME_WIDTH || y >= ASTRA_FRAME_HEIGHT) return -1;
    for (int i = expanded ? 0 : 36; i < (expanded ? total_ : hotbar_end); ++i) {
        const Cell c = cell(*this, i, expanded);
        if (x >= c.x && y >= c.y && x < c.x + c.w && y < c.y + c.h) return i;
    }
    return -1;
}

#if ASTRA_FRAME_WIDTH == 240
void Inventory::draw_experience(uint16_t* pixels, unsigned level, float progress) {
    constexpr int y = hotbar_top - 8, middle = ASTRA_FRAME_WIDTH / 2;
    const Canvas screen{pixels};
    char digits[11];
    Text number{digits, sizeof(digits)};
    number.number(level);
    number.finish();
    screen.label(middle - 2 * int(number.length), y, digits, 0xb7d3);
    screen.rect(middle - 24, y + 6, 48, 2, 0x29e8);
    const int fill = int(std::clamp(progress, 0.f, 1.f) * 48);
    screen.rect(middle - 24, y + 6, fill, 1, 0x97fa);
    screen.rect(middle - 24, y + 7, fill, 1, 0x66b5);
}
#endif

void Inventory::draw_respawn(uint16_t* pixels) {
    // The terrain pass culls the hotbar. Cover every pixel of those rows
    // even on the death screen so no data from a previous frame is exposed.
    if (!pixels) return;
    const Canvas screen{pixels};
    screen.rect(0, hotbar_top, ASTRA_FRAME_WIDTH, ASTRA_FRAME_HEIGHT - hotbar_top, ink);
#if ASTRA_FRAME_WIDTH == 240
    screen.rect(58, 76, 124, 28, panel);
    screen.rect(58, 76, 124, 1, cyan);
    screen.rect(66, 82, 46, 16, gold);
    screen.heading(70, 85, "ENTER", ink);
    screen.heading(120, 85, "RESPAWN", white);
#else
    screen.rect(49, 52, 62, 16, ink);
    screen.rect(53, 55, 22, 10, 0xfec4);
    screen.label(54, 57, "ENTER", ink);
    screen.label(79, 57, "RESPAWN", white);
#endif
}

int Inventory::shortcut(int index) const {
    if (ASTRA_FRAME_WIDTH == 240 && !menu_open() && index == 45) return 9;
    return player_offset(*this, index) - 27;
}

void Inventory::render(uint16_t* pixels, int hover, bool show_player, PreviewSlots* icons,
                       bool browser_text) const {
    if (!pixels) return;
    const bool expanded = menu_open() || show_player;
    const Canvas screen{pixels,icons,browser_text && expanded && ASTRA_FRAME_WIDTH == 240};
    if (!expanded) {
        // The world pass skips these rows, including the gaps between cells.
        screen.rect(0, hotbar_top, ASTRA_FRAME_WIDTH, ASTRA_FRAME_HEIGHT - hotbar_top, ink);
#if ASTRA_FRAME_WIDTH != 240
        for (int x : {0, 152}) screen.rect(x + 3, 109, 2, 6, line);
        const auto& offhand = player(45);
        if (!offhand.empty()) {
            screen.rect(0, 104, 8, 16, stone);
            screen.icon(0, 106, icon_of(offhand.id));
            screen.letter(2, 113, 'G', cyan);
        }
#endif
    } else {
        screen.rect(0, 0, ASTRA_FRAME_WIDTH, ASTRA_FRAME_HEIGHT, ink);
#if ASTRA_FRAME_WIDTH == 240
        screen.rect(0, 0, ASTRA_FRAME_WIDTH, 13, panel);
        screen.rect(side_x, 13, ASTRA_FRAME_WIDTH - side_x, footer_y - 14, panel);
#else
        screen.rect(130, 8, 29, 103, panel);
#endif
        const auto title=[&] {
            const char* name=menu_open() ? title_ : "Inventory";
            if (!std::strcmp(name,"container.chestDouble")) return "Large chest";
            if (!std::strcmp(name,"container.shulkerBox")) return "Shulker box";
            return !std::strncmp(name,"container.",10) ? name+10 : name;
        };
        const Icon heading = !menu_open() ? Icon{head, skin}
            : menu_type_ <= 5 && menu_type_ >= 0 ? Icon{chest, amber}
            : menu_type_ == crafter || menu_type_ == 12 ? Icon{bench, wood} : Icon{menu, neutral};
#if ASTRA_FRAME_WIDTH == 240
        screen.icon(6, 3, heading);
        const Slot& carried = cursor();
        if (!menu_open()) {
            screen.rect(35, 20, 50, 1, line);
            screen.rect(131, 20, 50, 1, line);
            screen.rect(145, 42, 11, 1, cyan);
            for (int i = 0; i < 4; ++i) screen.rect(155-i,42-i,1,1+i*2,cyan);
        }
        if (!menu_open() || total_ != top_) {
            const int y = menu_open() && top_ > 45 ? 104 : 99;
            screen.rect(35, y + 2, 124, 1, line);
        }
        screen.stack({carried_x, carried_y, 27, 18, true}, carried, false, false, -1);
        screen.preview(hover >= 0 && hover < total_ ? slot(hover) : hotbar(selected_));
        screen.rect(carried_x, 125, 38, 1, line);
        screen.mouse(carried_x, 131, false);
        screen.mouse(carried_x, 150, true);
        // Skip even title lookup, caption layout and the second occupancy
        // count when the viewer renders text from the frame metadata.
        if (!screen.browser_text) {
            const char* name=title();
            screen.label(178, 4, "R / ESC", gold);
            screen.caption(210, 1, captions::close, white);
            if (!menu_open()) {
                screen.caption(17, 1, captions::inventory, white);
                screen.label(47, 4, "Inventory", muted);
                screen.caption(6, 15, captions::gear, muted);
                screen.caption(102, 15, captions::craft, muted);
                screen.caption(160, 22, captions::output, muted);
                screen.caption(6, 51, captions::offhand, cyan);
                screen.caption(32, 66, captions::in_game, muted);
                screen.caption(58, 66, captions::in, muted);
                screen.hand_key(79, 66, false);
                screen.caption(94, 66, captions::swap, white);
                screen.hand_key(127, 66, true);
                screen.caption(142, 66, captions::use, white);
            } else if (!std::strcmp(name, "crafting")) {
                screen.caption(17, 1, captions::workbench, white);
                screen.caption(43, 1, captions::table, white);
            } else if (!std::strcmp(name, "chest")) {
                screen.caption(17, 1, captions::chest, white);
            } else if (small_label(name)) {
                screen.label(17, 4, name, white, 40);
            } else {
                screen.caption(17, 1, captions::container, white);
            }
            if (!menu_open() || total_ != top_) {
                // A six-row container leaves only seven rows for the divider.
                if (menu_open() && top_ > 45) screen.label(6, 104, "Pack", muted);
                else screen.caption(6, 96, captions::items, muted);
                unsigned used = 0;
                for (int i = 9; i <= 44; ++i) used += !player(i).empty();
                const int y = menu_open() && top_ > 45 ? 104 : 99;
                screen.number(used < 10 ? 170 : 166, y, used, muted);
                screen.label(174, y, "/36", muted);
            }
            screen.caption(carried_x, 13, captions::cursor, cyan);
            if (carried.count > 99) screen.number(carried_x, 43, carried.count, white);
            if (hover >= 0 && hover < total_) {
                screen.caption(carried_x, 49, captions::slot, muted);
                screen.number(carried_x + 16, 52, hover, cyan);
            } else {
                screen.caption(carried_x, 49, captions::selected, gold);
            }
            screen.caption(carried_x + 16, 132, carried.empty() ? captions::take : captions::put, white);
            if (carried.empty()) screen.caption(carried_x + 16, 151, captions::split, white);
            else screen.label(carried_x + 16, 154, "+1", white);
        }
        constexpr int text_y = footer_y + 2, width = ASTRA_FRAME_WIDTH;
        constexpr int wear_x = carried_x, wear_y = 106;
#else
        const char* name=title();
        screen.icon(3, 0, heading);
        screen.label(13, 1, small_label(name) ? name : "Container", gold);
        if (!menu_open()) {
            screen.label(3, 10, "Gear", muted);
            screen.label(22, 40, "Off", muted);
            screen.label(57, 17, "Craft", muted);
            screen.label(102, 22, "Out", muted);
        }
        screen.label(136, 11, "Hand", muted);
        screen.stack({136, 19, 16, 16}, cursor(), false, false, -1);
        screen.label(134, 41, "Slot", muted);
        if (hover >= 0 && hover < total_) screen.number(135, 49, hover, cyan);
        screen.label(134, 92, "Key", muted);
        screen.number(135, 100, selected_ + 1, gold);
        constexpr int footer_y = 112, text_y = 113, width = 160;
        constexpr int wear_x = 134, wear_y = 67;
#endif
        if (merchant()) screen.trade_symbols();
        const Slot& focus = hover >= 0 && hover < total_ ? slot(hover) : hotbar(selected_);
        screen.rect(0, footer_y, width, ASTRA_FRAME_HEIGHT - footer_y, panel);
        if (!screen.browser_text && !focus.empty()) {
            char registry[48];
            item_name(focus.id, registry, sizeof(registry));
            char count[12];
            Text quantity{count, sizeof(count)};
            quantity.put('x');
            quantity.number(focus.count);
            quantity.finish();
            const int qty_x = width - 2 - int(quantity.length) * 4;
            const int label_width = (qty_x - 6) / 4;
            const char* label = small_label(focus.name) ? focus.name : registry;
            int glyphs = 0;
            for (const char* p = label; *p; ++p) glyphs += (uint8_t(*p) & 0xc0) != 0x80;
            if (glyphs > label_width) {
                screen.label(3, text_y, label, white, label_width - 3);
                screen.label(3 + (label_width - 3) * 4, text_y, "...", muted);
            } else {
                screen.label(3, text_y, label, white, label_width);
            }
            screen.label(qty_x, text_y, count, ASTRA_FRAME_WIDTH == 240 ? white : gold);
            if (focus.max_damage > 0) {
                const int remaining = focus.damage < focus.max_damage ? focus.max_damage - focus.damage : 0;
                const unsigned percent = unsigned(int64_t(remaining) * 100 / focus.max_damage);
                char wear[5];
                Text percentage{wear, sizeof(wear)};
                percentage.number(percent);
                percentage.put('%');
                percentage.finish();
#if ASTRA_FRAME_WIDTH == 240
                screen.caption(wear_x, wear_y, captions::durability, muted);
                screen.label(wear_x + 1, wear_y + 13, wear, percent < 20 ? gold : white);
#else
                screen.label(wear_x, wear_y, "Wear", muted);
                screen.label(wear_x + 1, wear_y + 8, wear, percent < 20 ? gold : white);
#endif
            }
        } else if (hover >= 0 && hover < total_) {
            screen.label(3, text_y, "Empty slot", muted);
        }
    }
    for (int i = expanded ? 0 : 36; i < (expanded ? total_ : hotbar_end); ++i) {
        const Cell c = cell(*this, i, expanded);
        const int key = shortcut(i);
        screen.stack(c, slot(i), c.bar && key == selected_, i == hover, key);
#if ASTRA_FRAME_WIDTH == 240
        if (expanded && !menu_open() && i >= 5 && i <= 8 && slot(i).empty())
            screen.gear_hint(c, unsigned(i-5));
#endif
    }
}

} // namespace mc
