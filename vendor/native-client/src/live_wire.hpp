#pragma once
#include "wire.hpp"
#include "play_consumer.hpp"
#include "configuration_data.hpp"
#include "entities.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace mc::live {
struct In {
    const uint8_t* p;
    size_t n;
    bool skip(size_t k) {
        if (k > n) return false;
        p += k;
        n -= k;
        return true;
    }
    bool byte(uint8_t& b) {
        if (!n) return false;
        b = *p;
        return skip(1);
    }
    bool flag(bool& b) {
        uint8_t x;
        if (!byte(x) || x > 1) return false;
        b = x;
        return true;
    }
    bool var(int32_t& out) {
        VarInt v;
        while (n) {
            auto step = v.push(*p);
            skip(1);
            if (step == Result::invalid) return false;
            if (step == Result::ready) {
                out = v.value();
                return true;
            }
        }
        return false;
    }
    bool count(int32_t& out, int32_t cap) { return var(out) && out >= 0 && out <= cap; }
    bool fixed(int32_t& out) {
        if (n < 4) return false;
        uint32_t u = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
        std::memcpy(&out, &u, 4);
        return skip(4);
    }
    bool real(float& out) {
        int32_t v;
        if (!fixed(v)) return false;
        std::memcpy(&out, &v, 4);
        return std::isfinite(out);
    }
    bool string(std::string_view& view, int cap = 32767) {
        int32_t k;
        if (!count(k, cap) || size_t(k) > n) return false;
        view = {reinterpret_cast<const char*>(p), size_t(k)};
        return skip(size_t(k));
    }
    bool tag_string(std::string_view& view) {
        if (n < 2) return false;
        size_t k = size_t(p[0]) * 256 + p[1];
        skip(2);
        if (k > n) return false;
        view = {reinterpret_cast<const char*>(p), k};
        return skip(k);
    }
    bool payload(uint8_t type) {
        ConfigurationSummary summary;
        config_detail::Scanner s{p, n, 0, summary};
        s.limits = {n, 32768, 24, 4096, 65536};
        return s.payload(type, 0) && skip(s.offset);
    }
    bool nbt() {
        uint8_t type;
        return byte(type) && payload(type);
    }
};
template <size_t N> struct Out {
    uint8_t data[N]{};
    size_t n = 0;
    bool valid = true;
    explicit Out(int32_t id) { var(id); }
    bool append(const void* bytes, size_t size) {
        if (!valid || size > N - n) {
            valid = false;
            return false;
        }
        if (size) std::memcpy(data + n, bytes, size);
        n += size;
        return true;
    }
    void byte(uint8_t x) { append(&x, 1); }
    void var(int32_t x) {
        uint8_t b[5];
        size_t size = encode(x, b);
        append(b, size);
    }
    void string(std::string_view s) {
        if (s.size() > N) {
            valid = false;
            return;
        }
        var(int32_t(s.size()));
        append(s.data(), s.size());
    }
    bool send(PlayReply r) const { return valid && r.send(r.context, data, n); }
};
inline bool signal(PlayReply r, int id) {
    return Out<5>(id).send(r);
}

// Plain user-visible text only. Do not execute clickEvent, open URLs or
// forward formatting/terminal control bytes from server components.
struct Text {
    char value[1025]{};
    size_t length = 0;
    void add(std::string_view s) {
        for (size_t i = 0; i < s.size() && length + 1 < sizeof(value);) {
            unsigned char c = s[i++];
            if (c == 0xc2 && i < s.size() && uint8_t(s[i]) == 0xa7) {
                i += std::min<size_t>(2, s.size() - i);
                continue;
            }
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            if (c < 32 || c == 127) continue;
            if (c >= 128) {
                size_t count = c < 194 ? 0 : c < 224 ? 2 : c < 240 ? 3 : c < 245 ? 4 : 0;
                if (!count || count - 1 > s.size() - i || count >= sizeof(value) - length) continue;
                bool ok = true;
                for (size_t j = 0; j < count - 1; ++j)
                    if ((uint8_t(s[i + j]) & 0xc0) != 0x80) ok = false;
                if (!ok) continue;
                auto next = uint8_t(s[i]);
                if ((c == 224 && next < 160) || (c == 237 && next >= 160) || (c == 240 && next < 144) ||
                    (c == 244 && next >= 144))
                    continue;
                std::memcpy(value + length, s.data() + i - 1, count);
                length += count;
                i += count - 1;
            } else
                value[length++] = char(c);
        }
        value[length] = 0;
    }
    bool component(In& in, bool translations = false) {
        uint8_t t;
        unsigned nodes = 0;
        return in.byte(t) && part(in, t, 0, nodes, translations);
    }

    // Preview human-readable dialog fields. Never treat action ids, commands,
    // input defaults, links, hover events or raw NBT as user-visible labels.
    bool dialog(In& in) {
        uint8_t type;
        unsigned nodes = 0;
        return in.byte(type) && type == 10 && fields(in, type, 0, nodes) && !in.n;
    }

  private:
    bool fields(In& in, uint8_t type, unsigned depth, unsigned& nodes) {
        if (depth >= 18 || ++nodes > 2048) return false;
        if (type == 9) {
            uint8_t subtype;
            int32_t n;
            if (!in.byte(subtype) || subtype > 12 || !in.fixed(n) || n < 0 || n > 512 ||
                (n && !subtype)) return false;
            while (n--)
                if (!fields(in, subtype, depth + 1, nodes)) return false;
            return true;
        }
        if (type == 8) {
            std::string_view text;
            if (!in.tag_string(text)) return false;
            if (length && !text.empty()) add(" ");
            add(text);
            return true;
        }
        if (type != 10) return in.payload(type);
        for (;;) {
            std::string_view key;
            if (!in.byte(type)) return false;
            if (!type) return true;
            if (!in.tag_string(key)) return false;
            if (key == "title" || key == "body" || key == "contents" || key == "labels" ||
                key == "label" || key == "text" || key == "extra" || key == "inputs" ||
                key == "actions" || key == "exit_action" || key == "yes" || key == "no" ||
                key == "with" || key == "translate" || key == "messages" || key == "front_text" ||
                key == "back_text" || key == "button") {
                if (!fields(in, type, depth + 1, nodes)) return false;
            } else if (!in.payload(type)) return false;
        }
    }
    // Only the external message display needs structured translation arguments.
    // add() strips all C0 characters from network text. These delimiters can
    // only be generated here and never appear in dialogs or player input.
    void mark(char c) {
        if (length + 1 < sizeof value) {
            value[length++] = c;
            value[length] = 0;
        }
    }
    bool numeric(In& in, uint8_t type) {
        const size_t bytes = type == 5 ? 4 : type == 6 ? 8 : size_t(1) << (type - 1);
        if (in.n < bytes) return false;
        uint64_t bits = (in.p[0] & 0x80) ? UINT64_MAX : 0;
        for (size_t i = 0; i < bytes; ++i) bits = bits * 256 + in.p[i];
        in.skip(bytes);
        char decimal[32];
        if (type == 5 || type == 6) {
            double value;
            if (type == 5) {
                const uint32_t word = uint32_t(bits);
                float small;
                std::memcpy(&small, &word, sizeof(small));
                value = small;
            } else {
                std::memcpy(&value, &bits, sizeof(value));
            }
            if (!std::isfinite(value)) return false;
            std::snprintf(decimal, sizeof(decimal), type == 5 ? "%.7g" : "%.15g", value);
        } else {
            int64_t integer;
            std::memcpy(&integer, &bits, sizeof(integer));
            std::snprintf(decimal, sizeof(decimal), "%lld", static_cast<long long>(integer));
        }
        add(decimal);
        return true;
    }
    bool part(In& in, uint8_t t, unsigned depth, unsigned& nodes, bool rich, bool arguments = false) {
        if (depth >= 20 || ++nodes > 4096) return false;
        if (rich && t >= 1 && t <= 6) return numeric(in, t);
        std::string_view s;
        if (t == 8) {
            if (!in.tag_string(s)) return false;
            add(s);
            return true;
        }
        if (t == 9) {
            uint8_t child;
            int32_t count;
            if (!in.byte(child) || child > 12 || !in.fixed(count) || count < 0 || count > 2048 ||
                (!child && count))
                return false;
            while (count--) {
                if (arguments) mark('\x1e');
                if (!part(in, child, depth + 1, nodes, rich)) return false;
            }
            return true;
        }
        if (t != 10) return in.payload(t);
        // NBT compound ordering is not guaranteed. Decode the base text
        // ahead of extra/with even when a proxy serializes these fields first.
        In suffix{nullptr, 0}, parameters{nullptr, 0};
        uint8_t suffix_type = 0, parameter_type = 0;
        std::string_view fallback;
        bool tagged = false;
        for (;;) {
            uint8_t child;
            if (!in.byte(child)) return false;
            if (!child) break;
            if (!in.tag_string(s)) return false;
            // Heterogeneous lists wrap primitive values in an unnamed field.
            // Do not descend into named click/hover metadata.
            if (rich && s.empty() && (child <= 6 || child == 8)) {
                if (!part(in, child, depth + 1, nodes, rich)) return false;
            } else if ((s == "text" || s == "translate" || s == "fallback" || s == "keybind") && child == 8) {
                const bool key = rich && s == "translate", alt = rich && s == "fallback";
                if (!in.tag_string(s)) return false;
                if (alt) {
                    fallback = s;
                    continue;
                }
                if (key) {
                    mark('\x1d');
                    tagged = true;
                }
                add(s);
            } else {
                auto saved = in;
                if (!in.payload(child)) return false;
                saved.n -= in.n;
                if (s == "extra") {
                    suffix = saved;
                    suffix_type = child;
                } else if (s == "with") {
                    parameters = saved;
                    parameter_type = child;
                }
            }
        }
        if (!fallback.empty()) {
            if (tagged) mark('\x1c');
            add(fallback);
        }
        if (parameter_type) {
            if (!tagged) add(" ");
            else if (parameter_type != 9) mark('\x1e');
            if (!part(parameters, parameter_type, depth + 1, nodes, rich, tagged)) return false;
        }
        if (tagged) mark('\x1f');
        return !suffix_type || part(suffix, suffix_type, depth + 1, nodes, rich);
    }
};
struct Dimension {
    int32_t min_y = 0, height = 0;
};
class Registry {
  public:
    const EntityVariantIds& variants() const { return variants_; }
    size_t count = 0, bytes = 0, tags = 0;
    bool accept(const uint8_t* data, size_t size);
    bool dimension(int id, Dimension& d) const {
        if (id < 0 || id >= dimension_count_) return false;
        d = dimensions_[id];
        return d.height > 0;
    }

  private:
    struct Entry {
        char name[128]{};
        int size = 0;
    };
    Entry entries_[96]{};
    EntityVariantIds variants_{};
    Dimension dimensions_[64]{};
    int dimension_count_ = 0;
    bool read_dimension(In& in, Dimension& d);
    int lookup(std::string_view key) const;
};
bool valid_nick(std::string_view name);
void offline_uuid(std::string_view name, uint8_t out[16]);
} // namespace mc::live
