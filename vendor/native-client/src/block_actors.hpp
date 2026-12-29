#pragma once

// Optional protocol-774 visual sidecar. The caller owns synchronization.
//   mc::live::BlockActors actors;
//   actors.clear();                         // new world / disconnect
//   bool ok = actors.observe(data, size);     // immutable span includes the packet ID
//   const auto* a = actors.find(x, y, z);     // or iterate: for (const auto& a : actors)
// Observe AFTER normal packet acceptance. Never use ok as a session decision.
// Inspect error(), rejected() and evictions() for local diagnostics only.
// revision() changes on cache mutation. References expire on mutation.
// No borrowed packet pointer survives observe().
// Resolve key via astra::PreviewActorIds::entity() or state() before drawing.
// A hash is a candidate, never a render ID. Require a nonnegative lookup AND
// a matching current block. Do not substitute a species or block on a miss.

#include "wire.hpp"
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mc::live {

// FNV-1a over a canonical ASCII resource, e.g. minecraft:zombie or
// minecraft:oak_stairs[facing=east,half=bottom,shape=straight,waterlogged=false].
// No terminating zero. A bare block name resolves to its report default.
inline constexpr uint64_t block_actor_hash(std::string_view value,
                                           uint64_t seed = 14695981039346656037ull) noexcept {
    for (const char c : value)
        seed = (seed ^ static_cast<uint8_t>(c)) * 1099511628211ull;
    return seed;
}

enum class BlockActorKind : uint8_t { spawner = 9, piston = 11, beacon = 15, trial_spawner = 44 };
enum class BlockActorError : uint8_t { none, malformed, limit, invalid_value };

struct BlockActor {
    uint64_t key = 0;
    int32_t x = 0, y = 0, z = 0;
    float progress = -1; // unknown, otherwise [0, 1]
    BlockActorKind kind{};
    uint8_t facing = 255; // unknown, otherwise down/up/north/south/west/east
    uint8_t levels = 0;   // only confirmed beacon levels 1..4 are retained
    bool extending = false, has_extending = false, source = false;
    bool operator==(const BlockActor&) const noexcept = default;
};
static_assert(sizeof(BlockActor) <= 32);

namespace block_actor_detail {

inline constexpr int32_t field(uint64_t n, unsigned bits) noexcept {
    const uint32_t sign = 1u << (bits - 1);
    return int32_t((uint32_t(n) & (2*sign - 1)) ^ sign) - int32_t(sign);
}

struct Reader {
    const uint8_t* p;
    size_t left;
    uint32_t budget = 65536; // total visited NBT nodes, across one column
    BlockActorError reason = BlockActorError::malformed;

    bool limit() noexcept {
        reason = BlockActorError::limit;
        return false;
    }
    bool invalid() noexcept {
        reason = BlockActorError::invalid_value;
        return false;
    }
    bool skip(size_t n) noexcept {
        if (n > left) return false;
        p += n;
        left -= n;
        return true;
    }
    bool byte(uint8_t& out) noexcept {
        if (!left) return false;
        out = *p++;
        --left;
        return true;
    }
    bool integer(unsigned width, uint64_t& out) noexcept {
        if (width > left) return false;
        out = 0;
        for (unsigned i = 0; i < width; ++i) out = (out << 8) | *p++;
        left -= width;
        return true;
    }
    bool count(uint32_t& out, size_t max) noexcept {
        VarInt val;
        uint8_t b;
        while (byte(b)) {
            const auto result = val.push(b);
            if (result == Result::invalid) return false;
            if (result == Result::ready) {
                if (val.value() < 0 || val.bits > max) return false;
                out = val.bits;
                return true;
            }
        }
        return false;
    }
    // Unselected strings and tag names are advanced by length alone.
    bool string16(std::string_view* view = nullptr) noexcept {
        uint64_t n;
        if (!integer(2, n) || n > left) return false;
        if (view) *view = std::string_view(reinterpret_cast<const char*>(p), size_t(n));
        return skip(size_t(n));
    }
    bool position(BlockActor& out) noexcept {
        uint64_t v;
        if (!integer(8, v)) return false;
        out.x = field(v >> 38, 26);
        out.y = field(v, 12);
        out.z = field(v >> 12, 26);
        return true;
    }
    bool pair(int32_t& a, int32_t& b) noexcept {
        uint64_t v;
        if (!integer(8, v)) return false;
        a = std::bit_cast<int32_t>(uint32_t(v >> 32));
        b = std::bit_cast<int32_t>(uint32_t(v));
        return true;
    }
};

inline bool token(std::string_view s, size_t max) noexcept {
    if (s.empty() || s.size() > max) return false;
    for (const char c : s)
        if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '_') return false;
    return true;
}

inline uint64_t resource(std::string_view s, bool entity) noexcept {
    constexpr std::string_view prefix = "minecraft:";
    if (s.starts_with(prefix)) s.remove_prefix(prefix.size());
    if (!token(s, 48) || (entity && s == "player")) return 0;
    if (!entity && (s == "air" || s == "cave_air" || s == "void_air" || s == "moving_piston"))
        return 0;
    return block_actor_hash(s, block_actor_hash(prefix));
}

// The longest property set in reports/blocks.json has seven members. Hold
// short views only until the end of this one compound. No NBT tree or copies.
struct Properties {
    struct Pair { std::string_view name, value; };
    Pair pairs[8];
    unsigned size = 0;

    bool add(Reader& r, std::string_view name, std::string_view value) noexcept {
        if (size == 8) return r.limit();
        if (!token(name, 32) || !token(value, 32)) return r.invalid();
        unsigned i = size;
        while (i && pairs[i-1].name > name) {
            pairs[i] = pairs[i-1];
            --i;
        }
        if (i && pairs[i-1].name == name) return r.invalid();
        pairs[i] = {name, value};
        ++size;
        return true;
    }
    uint64_t finish(uint64_t h) const noexcept {
        if (!h || !size) return h;
        for (unsigned i = 0; i < size; ++i) {
            h = block_actor_hash(i ? "," : "[", h);
            h = block_actor_hash(pairs[i].name, h);
            h = block_actor_hash("=", h);
            h = block_actor_hash(pairs[i].value, h);
        }
        return block_actor_hash("]", h);
    }
};

enum class Path : uint8_t { skip, spawner, piston, beacon, spawn, entity, state, props };
enum class Field : uint8_t {
    skip, spawn, entity, id, state, name, props, property, facing, progress, extending, source, levels
};

inline Path root_path(BlockActorKind kind) noexcept {
    switch (kind) {
    case BlockActorKind::spawner:
    case BlockActorKind::trial_spawner: return Path::spawner;
    case BlockActorKind::piston: return Path::piston;
    case BlockActorKind::beacon: return Path::beacon;
    default: return Path::skip;
    }
}

inline Field select(Path path, std::string_view key) noexcept {
    switch (path) {
    case Path::spawner:
        if (key == "SpawnData" || key == "spawn_data") return Field::spawn;
        break;
    case Path::spawn:
        if (key == "entity") return Field::entity;
        break;
    case Path::entity:
        if (key == "id") return Field::id;
        break;
    case Path::piston:
        if (key == "blockState" || key == "block_state") return Field::state;
        if (key == "facing") return Field::facing;
        if (key == "progress") return Field::progress;
        if (key == "extending") return Field::extending;
        if (key == "source") return Field::source;
        break;
    case Path::state:
        if (key == "Name") return Field::name;
        if (key == "Properties") return Field::props;
        break;
    case Path::props: return Field::property;
    case Path::beacon:
        if (key == "Levels" || key == "levels") return Field::levels;
        break;
    case Path::skip: break;
    }
    return Field::skip;
}

inline bool scalar(Reader& r, BlockActor& actor, Properties& props, Field f,
                   std::string_view key, uint8_t type) noexcept {
    if (f == Field::id || f == Field::name || f == Field::property) {
        if (type != 8) return r.invalid();
        std::string_view value;
        if (!r.string16(&value)) return false;
        if (f == Field::property) return props.add(r, key, value);
        actor.key = resource(value, f == Field::id);
        return true;
    }
    uint64_t n;
    if (f == Field::progress) {
        if (type != 5 && type != 6) return r.invalid();
        if (!r.integer(type == 5 ? 4 : 8, n)) return false;
        // Compare the positive IEEE-754 encodings before any FP operation,
        // including conversion of signaling NaNs. Allow either signed zero.
        if (type == 5) {
            if (n > std::bit_cast<uint32_t>(1.f) && n != std::bit_cast<uint32_t>(-0.f))
                return r.invalid();
            actor.progress = std::bit_cast<float>(uint32_t(n));
        } else {
            if (n > std::bit_cast<uint64_t>(1.) && n != std::bit_cast<uint64_t>(-0.))
                return r.invalid();
            actor.progress = float(std::bit_cast<double>(n));
        }
        return true;
    }
    if (f == Field::facing && type == 8) {
        std::string_view value;
        if (!r.string16(&value)) return false;
        constexpr std::string_view directions[]{"down", "up", "north", "south", "west", "east"};
        for (uint8_t i = 0; i < 6; ++i) {
            if (value == directions[i]) {
                actor.facing = i;
                return true;
            }
        }
        return r.invalid();
    }
    if (type < 1 || type > 4) return r.invalid();
    if (!r.integer(1u << (type-1), n)) return false;
    if (f == Field::facing) {
        if (n > 5) return r.invalid();
        actor.facing = uint8_t(n);
    } else if (f == Field::levels) {
        if (n > 4) return r.invalid();
        actor.levels = uint8_t(n);
    } else {
        if (n > 1) return r.invalid();
        if (f == Field::extending) {
            actor.extending = n != 0;
            actor.has_extending = true;
        } else actor.source = n != 0;
    }
    return true;
}

// Network NBT has an anonymous root. Only the three short paths above
// select scalar values. In particular no list element is ever a candidate.
inline bool nbt(Reader& r, BlockActor& actor) noexcept {
    uint8_t type;
    if (!r.byte(type)) return false;
    if (!type) return true;
    if (type != 10) return false;
    struct Frame {
        uint32_t remaining;
        uint8_t item; // zero denotes a compound
        Path path;
    };
    constexpr unsigned max_depth = 16;
    Frame stack[max_depth];
    unsigned depth = 1;
    stack[0] = {0, 0, root_path(actor.kind)};
    Properties props;
    uint32_t seen = 0;
    constexpr unsigned widths[]{0, 1, 2, 4, 8, 4, 8};
    while (depth) {
        if (!r.budget) return r.limit();
        --r.budget;
        Frame& frame = stack[depth-1];
        std::string_view key;
        Field f = Field::skip;
        if (frame.item) {
            if (!frame.remaining) {
                --depth;
                continue;
            }
            --frame.remaining;
            type = frame.item;
        } else {
            if (!r.byte(type)) return false;
            if (!type) {
                --depth;
                continue;
            }
            if (type > 12 || !r.string16(frame.path == Path::skip ? nullptr : &key)) return false;
            f = select(frame.path, key);
        }
        Path child = Path::skip;
        if (f != Field::skip) {
            if (f != Field::property) {
                const uint32_t bit = 1u << unsigned(f);
                if (seen & bit) return r.invalid(); // ambiguous aliases or repeated field
                seen |= bit;
            }
            switch (f) {
            case Field::spawn: child = Path::spawn; break;
            case Field::entity: child = Path::entity; break;
            case Field::state: child = Path::state; break;
            case Field::props: child = Path::props; break;
            default:
                if (!scalar(r, actor, props, f, key, type)) return false;
                continue;
            }
            if (type != 10) return r.invalid();
        }

        if (type <= 6) {
            if (!r.skip(widths[type])) return false;
        } else if (type == 8) {
            if (!r.string16()) return false;
        } else if (type == 10) {
            if (depth == max_depth) return r.limit();
            stack[depth++] = {0, 0, child};
        } else {
            // Byte/int/long arrays and homogeneous lists. The signed
            // count cannot exceed remaining bytes even for empty compounds.
            uint8_t item = type == 7 ? 1 : type == 11 ? 3 : 4;
            if (type == 9 && !r.byte(item)) return false;
            uint64_t n;
            if (item > 12 || !r.integer(4, n) || n > r.left || (n && !item)) return false;
            if (!n) continue;
            if (item <= 6) {
                if (n > r.left/widths[item] || !r.skip(size_t(n)*widths[item])) return false;
            } else {
                if (depth == max_depth || n > r.budget) return r.limit();
                stack[depth++] = {uint32_t(n), item, Path::skip};
            }
        }
    }
    if (actor.kind == BlockActorKind::piston) actor.key = props.finish(actor.key);
    return true;
}

inline bool heightmaps(Reader& r) noexcept {
    uint32_t count, seen = 0;
    if (!r.count(count, 6)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t type, words;
        if (!r.count(type, 5) || (seen & (1u << type)) || !r.count(words, 64) ||
            !r.skip(words*8)) return false;
        seen |= 1u << type;
    }
    return true;
}

inline bool lights(Reader& r) noexcept {
    // Up to 254 sections plus two sentinel layers. Never touch light pixels.
    uint64_t masks[2][4]{};
    uint32_t layers[2]{};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t words;
        if (!r.count(words, 4)) return false;
        for (uint32_t j = 0; j < words; ++j) {
            uint64_t bits;
            if (!r.integer(8, bits)) return false;
            if (i < 2) {
                masks[i][j] = bits;
                layers[i] += uint32_t(std::popcount(bits));
            } else if (masks[i-2][j] & bits) return false;
        }
    }
    for (uint32_t expected : layers) {
        uint32_t count;
        if (!r.count(count, 256) || count != expected) return false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t length;
            if (!r.count(length, 2048) || length != 2048 || !r.skip(length)) return false;
        }
    }
    return !r.left;
}

inline bool column_entry(Reader& r, int32_t x, int32_t z, BlockActor& actor) noexcept {
    uint8_t offset;
    uint64_t y;
    uint32_t type;
    if (!r.byte(offset) || !r.integer(2, y) || !r.count(type, 48)) return false;
    actor.x = x + (offset >> 4);
    actor.y = field(y, 16);
    actor.z = z + (offset & 15);
    actor.kind = BlockActorKind(type);
    return nbt(r, actor);
}

} // namespace block_actor_detail

class BlockActors {
  public:
    static constexpr size_t capacity = 192;

    void clear() noexcept {
        if (size_) ++revision_;
        size_ = victim_ = 0;
        for (auto& head : heads_) head = 0;
        error_ = BlockActorError::none;
        rejected_ = evictions_ = 0;
    }
    size_t size() const noexcept { return size_; }
    const BlockActor* begin() const noexcept { return entries_; }
    const BlockActor* end() const noexcept { return entries_ + size_; }
    BlockActorError error() const noexcept { return error_; }
    uint32_t rejected() const noexcept { return rejected_; }
    uint32_t evictions() const noexcept { return evictions_; }
    uint32_t revision() const noexcept { return revision_; }

    const BlockActor* find(int32_t x, int32_t y, int32_t z) const noexcept {
        for (uint8_t n = heads_[bucket(x, y, z)]; n; n = next_[n-1]) {
            const BlockActor& a = entries_[n-1];
            if (a.x == x && a.y == y && a.z == z) return &a;
        }
        return nullptr;
    }

    bool observe(const uint8_t* data, size_t size) noexcept {
        Reader r{data, size};
        error_ = BlockActorError::none;
        if (size > (8u << 20)) r.limit();
        else if (data && size && packet(r)) return true;
        error_ = r.reason;
        if (rejected_ != UINT32_MAX) ++rejected_;
        return false;
    }

  private:
    using Reader = block_actor_detail::Reader;
    BlockActor entries_[capacity]{};
    // Dense iteration with an intrusive one-based position index. Zero
    // terminates a chain. No tombstones, rehash, or per-frame allocation.
    uint8_t heads_[256]{}, next_[capacity]{};
    uint8_t size_ = 0, victim_ = 0;
    BlockActorError error_ = BlockActorError::none;
    uint32_t rejected_ = 0, evictions_ = 0, revision_ = 0;
    static_assert(capacity < 256);

    static uint8_t bucket(int32_t x, int32_t y, int32_t z) noexcept {
        const uint32_t h = (uint32_t(x)*73856093u) ^ (uint32_t(y)*19349663u) ^
                           (uint32_t(z)*83492791u);
        return uint8_t(h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24));
    }
    uint8_t& head(unsigned index) noexcept {
        const auto& a = entries_[index];
        return heads_[bucket(a.x, a.y, a.z)];
    }
    void link(unsigned index) noexcept {
        auto& first = head(index);
        next_[index] = first;
        first = uint8_t(index+1);
    }
    void unlink(unsigned index) noexcept {
        auto* link = &head(index);
        while (*link != index+1) link = &next_[*link-1];
        *link = next_[index];
    }
    void remove(unsigned index) noexcept {
        ++revision_;
        unlink(index);
        --size_;
        if (index != size_) {
            unlink(size_);
            entries_[index] = entries_[size_];
            link(index);
        }
    }
    void unload(int32_t cx, int32_t cz) noexcept {
        for (unsigned n = size_; n; --n) {
            const auto& a = entries_[n-1];
            if ((a.x >> 4) == cx && (a.z >> 4) == cz) remove(n-1);
        }
    }
    void store(const BlockActor& value) noexcept {
        const bool keep = value.key || value.levels;
        if (const auto* old = find(value.x, value.y, value.z)) {
            const auto i = unsigned(old - entries_);
            if (!keep) remove(i);
            else if (value != *old) {
                entries_[i] = value;
                ++revision_;
            }
            return;
        }
        if (!keep) return;
        unsigned index;
        if (size_ == capacity) {
            index = victim_;
            victim_ = uint8_t((victim_+1u) % capacity);
            unlink(index);
            if (evictions_ != UINT32_MAX) ++evictions_;
        } else index = size_++;
        entries_[index] = value;
        link(index);
        ++revision_;
    }

    bool column(Reader& r) noexcept {
        int32_t cx, cz;
        if (!r.pair(cx, cz)) return false;
        if (cx < INT32_MIN/16 || cx > INT32_MAX/16 || cz < INT32_MIN/16 || cz > INT32_MAX/16)
            return r.invalid();
        uint32_t bytes, count;
        if (!block_actor_detail::heightmaps(r) || !r.count(bytes, r.left) || !r.skip(bytes) ||
            !r.count(count, r.left/5)) return false;
        if (count > 8192) return r.limit();

        // Validate before replacing a column. Replay the immutable span
        // only for columns with actors, avoiding a second cache on the stack.
        Reader records = r;
        bool relevant = false;
        for (uint32_t i = 0; i < count; ++i) {
            BlockActor a;
            if (!block_actor_detail::column_entry(r, cx*16, cz*16, a)) return false;
            relevant |= a.key || a.levels;
        }
        if (!block_actor_detail::lights(r)) return false;
        unload(cx, cz);
        if (relevant) {
            for (uint32_t i = 0; i < count; ++i) {
                BlockActor a;
                if (!block_actor_detail::column_entry(records, cx*16, cz*16, a)) return false;
                store(a);
            }
        }
        return true;
    }

    bool batch(Reader& r) noexcept {
        using block_actor_detail::field;
        uint64_t section;
        uint32_t count;
        if (!r.integer(8, section) || !r.count(count, 4096)) return false;
        const int32_t x = field(section >> 42, 22)*16, z = field(section >> 20, 22)*16;
        const int32_t y = field(section, 20)*16;
        uint64_t erase[(capacity+63)/64]{};
        for (uint32_t i = 0; i < count; ++i) {
            // A 774 state (<=29670) plus the 12-bit XZY offset fits a
            // positive VarInt, as in World::multi_block_update.
            uint32_t raw;
            if (!r.count(raw, (29670u << 12) | 4095u)) return false;
            const auto* a = find(x + int32_t((raw >> 8) & 15), y + int32_t(raw & 15),
                                 z + int32_t((raw >> 4) & 15));
            if (a) {
                const auto slot = unsigned(a - entries_);
                erase[slot/64] |= uint64_t(1) << (slot%64);
            }
        }
        if (r.left) return false;
        for (unsigned n = size_; n; --n)
            if (erase[(n-1)/64] & (uint64_t(1) << ((n-1)%64))) remove(n-1);
        return true;
    }

    bool packet(Reader& r) noexcept {
        uint32_t id;
        if (!r.count(id, INT32_MAX)) return false;
        switch (id) {
        case 0x2c: return column(r);
        case 0x06: {
            BlockActor a;
            uint32_t type;
            if (!r.position(a) || !r.count(type, 48)) return false;
            a.kind = BlockActorKind(type);
            if (!block_actor_detail::nbt(r, a) || r.left) return false;
            store(a);
            return true;
        }
        case 0x25: {
            int32_t cx, cz;
            if (!r.pair(cz, cx) || r.left) return false;
            unload(cx, cz);
            return true;
        }
        case 0x08: {
            BlockActor pos;
            uint32_t state;
            if (!r.position(pos) || !r.count(state, 29670) || r.left) return false;
            store(pos); // replacement invalidates all metadata at this position
            return true;
        }
        case 0x52: return batch(r);
        default: return true;
        }
    }
};

static_assert(sizeof(BlockActors) <= 7*1024);

} // namespace mc::live
