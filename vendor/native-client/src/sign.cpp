#include "sign.hpp"

namespace mc::live {
namespace {

struct Tag {
    In body{};
    uint8_t type = 0;
};

bool list(In& r, uint8_t& type, int32_t& count) {
    return r.byte(type) && type <= 12 && r.fixed(count) && count >= 0 &&
           (!count || type) && size_t(count) <= r.n;
}

// Scan the nameless network NBT without allocating a tree or copying strings.
bool skip_tag(In& r, uint8_t type, unsigned depth) {
    if (depth == 16) return false;
    constexpr uint8_t widths[]{0, 1, 2, 4, 8, 4, 8};
    if (type >= 1 && type <= 6) return r.skip(widths[type]);
    std::string_view ignored;
    int32_t count;
    switch (type) {
    case 8:
        return r.tag_string(ignored);
    case 9:
        if (!list(r, type, count)) return false;
        while (count--)
            if (!skip_tag(r, type, depth + 1)) return false;
        return true;
    case 10:
        while (r.byte(type)) {
            if (!type) return true;
            if (!r.tag_string(ignored) || !skip_tag(r, type, depth + 1)) return false;
        }
        return false;
    case 7: case 11: case 12: {
        const size_t width = type == 7 ? 1 : type == 11 ? 4 : 8;
        return r.fixed(count) && count >= 0 && size_t(count) <= r.n / width &&
               r.skip(size_t(count) * width);
    }
    default:
        return false;
    }
}

bool take(In& r, uint8_t type, Tag& tag) {
    tag = {r, type};
    if (!skip_tag(r, type, 0)) return false;
    tag.body.n -= r.n;
    return true;
}

bool field(In& r, std::string_view& name, Tag& tag) {
    uint8_t type;
    if (!r.byte(type)) return false;
    if (!type) {
        tag.type = 0;
        return true;
    }
    return r.tag_string(name) && take(r, type, tag);
}

// A missing side or messages field uses the default four empty lines.
bool messages(Tag side, Tag& lines, int32_t line_count) {
    if (!side.type) return true;
    if (side.type != 10) return false;
    Tag field_tag;
    std::string_view name;
    do {
        if (!field(side.body, name, field_tag)) return false;
        if (field_tag.type && name == "messages") lines = field_tag;
    } while (field_tag.type);
    if (!lines.type) return true;
    int32_t count;
    return lines.type == 9 && list(lines.body, lines.type, count) && count == line_count &&
           (lines.type == 8 || lines.type == 9 || lines.type == 10);
}

constexpr uint32_t invalid = 0xffffffff;

uint32_t utf8(std::string_view& s, bool modified) {
    const auto lead = uint8_t(s.front());
    s.remove_prefix(1);
    if (lead < 0x80) return lead;
    if (modified && lead == 0xc0 && !s.empty() && uint8_t(s.front()) == 0x80) {
        s.remove_prefix(1);
        return 0;
    }
    if (lead < 0xc2 || lead > 0xf4) return invalid;
    const unsigned tail = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    if (s.size() < tail) return invalid;
    uint32_t cp = lead & (0x7f >> (tail + 1));
    for (unsigned i = 0; i < tail; ++i) {
        const auto b = uint8_t(s[i]);
        if ((b & 0xc0) != 0x80) return invalid;
        cp = (cp << 6) | (b & 0x3f);
    }
    if ((tail == 2 && cp < 0x800) || (tail == 3 && cp < 0x10000) || cp > 0x10ffff ||
        (!modified && cp >= 0xd800 && cp <= 0xdfff)) return invalid;
    s.remove_prefix(tail);
    return cp;
}

bool printable(uint32_t cp) {
    return cp >= 0x20 && cp <= 0x10ffff && (cp < 0x7f || cp > 0x9f) &&
           cp != 0xa7 && cp != 0x61c && (cp < 0x200e || cp > 0x200f) &&
           (cp < 0x2028 || cp > 0x202e) && (cp < 0x2066 || cp > 0x2069);
}

struct Plain {
    char* out;
    size_t remaining;

    void add(std::string_view s) {
        while (remaining && !s.empty()) {
            const auto* bytes = s.data();
            uint32_t cp = utf8(s, true);
            size_t len = size_t(s.data() - bytes);
            char encoded[4];
            if (cp >= 0xd800 && cp <= 0xdfff) {
                if (cp >= 0xdc00 || s.empty()) continue;
                auto rest = s;
                const uint32_t low = utf8(rest, true);
                if (low < 0xdc00 || low > 0xdfff) continue;
                cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                s = rest;
                encoded[0] = char(0xf0 | (cp >> 18));
                encoded[1] = char(0x80 | ((cp >> 12) & 0x3f));
                encoded[2] = char(0x80 | ((cp >> 6) & 0x3f));
                encoded[3] = char(0x80 | (cp & 0x3f));
                bytes = encoded;
                len = sizeof(encoded);
            }
            if (cp == '\n' || cp == '\r' || cp == '\t') {
                bytes = " ";
                len = 1;
            } else if (cp == 0xa7 && !s.empty()) {
                const auto code = uint8_t(s.front()) | 0x20;
                if ((code >= '0' && code <= '9') || (code >= 'a' && code <= 'f') ||
                    (code >= 'k' && code <= 'o') || code == 'r' || code == 'x') s.remove_prefix(1);
                continue;
            } else if (!printable(cp)) continue;
            if (len > remaining) {
                remaining = 0;
                break;
            }
            std::memcpy(out, bytes, len);
            out += len;
            remaining -= len;
        }
        *out = 0;
    }

    void component(Tag tag) {
        while (remaining && tag.type == 10) tag = compound(tag.body);
        if (remaining && tag.type == 9) {
            uint8_t type;
            int32_t count;
            Tag element;
            if (list(tag.body, type, count))
                while (remaining && count-- && take(tag.body, type, element)) component(element);
        } else if (remaining && tag.type == 8) {
            std::string_view value;
            if (tag.body.tag_string(value)) add(value);
        }
    }

    Tag compound(In r) {
        std::string_view name, value, text, translate, fallback;
        Tag item, extra, wrapped;
        unsigned fields = 0;
        for (;;) {
            if (!field(r, name, item)) return {};
            if (!item.type) break;
            ++fields;
            if (name.empty()) wrapped = item;
            else if (name == "extra" && item.type == 9) extra = item;
            else if (item.type == 8 && item.body.tag_string(value)) {
                if (name == "text") text = value;
                else if (name == "translate") translate = value;
                else if (name == "fallback") fallback = value;
            }
        }
        // Heterogeneous NBT lists wrap non-compound elements under an empty key.
        if (fields == 1 && wrapped.type) return wrapped;
        if (text.data()) add(text);
        else if (translate.data()) add(fallback.data() ? fallback : translate);
        return extra;
    }
};

} // namespace

bool SignEditor::observe(In r) {
    const auto* position = r.p;
    int32_t type;
    uint8_t root;
    if (!position || !r.skip(sizeof(observed_pos_)) || !r.var(type) ||
        (type != 7 && type != 8) || !r.byte(root) || (root != 0 && root != 10)) return false;

    Tag sides[2], item;
    std::string_view name;
    if (root) {
        for (;;) {
            if (!field(r, name, item)) return false;
            if (!item.type) break;
            if (name == "front_text") sides[0] = item;
            else if (name == "back_text") sides[1] = item;
        }
    }
    Tag content[2];
    if (r.n || !messages(sides[0], content[0], line_count) ||
        !messages(sides[1], content[1], line_count)) return false;

    // Both lists have already been checked structurally by field().
    for (unsigned side = 0; side < 2; ++side) {
        for (auto& line : observed_[side]) {
            line[0] = 0;
            if (content[side].type && take(content[side].body, content[side].type, item))
                Plain{line, max_bytes}.component(item);
        }
    }
    std::memcpy(observed_pos_, position, sizeof(observed_pos_));
    known_ = true;
    return true;
}

bool SignEditor::open(In r) {
    const auto* position = r.p;
    bool front;
    if (!position || !r.skip(sizeof(draft_pos_)) || !r.flag(front) || r.n) return false;
    std::memcpy(draft_pos_, position, sizeof(draft_pos_));
    if (known_ && !std::memcmp(observed_pos_, position, sizeof(observed_pos_)))
        std::memcpy(draft_, observed_[front ? 0 : 1], sizeof(draft_));
    else
        for (auto& line : draft_) line[0] = 0;
    front_ = front;
    active_ = true;
    return true;
}

const char* SignEditor::line(unsigned index) const {
    return active_ && index < line_count ? draft_[index] : "";
}

bool SignEditor::update(unsigned index, std::string_view s) {
    if (!active_ || index >= line_count || s.size() > max_bytes) return false;
    for (auto rest = s; !rest.empty();)
        if (!printable(utf8(rest, false))) return false;
    if (!s.empty()) std::memmove(draft_[index], s.data(), s.size());
    draft_[index][s.size()] = 0;
    return true;
}

bool SignEditor::submit(PlayReply reply) {
    if (!active_ || !reply.send) return false;
    Out<1 + sizeof(draft_pos_) + 1 + line_count * (2 + max_bytes)> packet(0x3b);
    packet.append(draft_pos_, sizeof(draft_pos_));
    packet.byte(front_);
    for (const auto& line : draft_) packet.string(line);
    if (!packet.send(reply)) return false;
    active_ = false;
    return true;
}

void SignEditor::clear() {
    known_ = false;
    active_ = false;
}

} // namespace mc::live
