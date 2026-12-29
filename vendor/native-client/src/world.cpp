#include "world.hpp"
#include "blocks.hpp"
#include "wire.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

#if defined(ESP_PLATFORM) && defined(__riscv) && defined(__GNUC__) && !defined(__clang__)
// The P4 build uses -O3 for this file. Keep the checked packet handling
// small, and optimize the packed-entry loop for speed separately.
#pragma GCC push_options
#pragma GCC optimize("Os")
#endif

namespace mc {
namespace {

constexpr size_t budget = 20u * 1024 * 1024;
constexpr unsigned cells = 4096;
constexpr unsigned layer_bytes = cells / 2;
constexpr unsigned max_sections = 254; // Dimension types in [-2032, 2032).
constexpr unsigned max_state = 29670;  // 1.21.11 reports/blocks.json, contiguous from 0.
constexpr unsigned max_entity = 48;    // reports/registries.json, block_entity_type.

unsigned state_words(unsigned palette_size) {
    if (!palette_size) return cells;
    return palette_size + (palette_size <= 16 ? cells / 4 : cells / 2);
}

// Never key retained geometry on a recycled heap address. Light and biome
// packets leave this token alone because lighting is sampled at draw time.
unsigned next_generation() {
    static std::atomic<unsigned> token{1};
    unsigned id = token.fetch_add(1, std::memory_order_relaxed);
    return id ? id : token.fetch_add(1, std::memory_order_relaxed);
}

uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

uint64_t be64(const uint8_t* p) {
    return uint64_t(be32(p)) << 32 | be32(p + 4);
}

int32_t signed32(uint32_t u) {
    int32_t v;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

// Extract a signed field from the low bits, without shifting negative values.
int32_t field(uint64_t v, unsigned bits) {
    const uint32_t sign = 1u << (bits - 1);
    return int32_t((uint32_t(v) & (2 * sign - 1)) ^ sign) - int32_t(sign);
}

struct Reader {
    const uint8_t* p;
    size_t left;

    const uint8_t* take(size_t size) {
        if (size > left) return nullptr;
        const uint8_t* start = p;
        p += size;
        left -= size;
        return start;
    }

    bool var(int32_t& value) {
        VarInt decoder;
        while (left) {
            --left;
            const Result result = decoder.push(*p++);
            if (result == Result::invalid) return false;
            if (result == Result::ready) {
                value = decoder.value();
                return true;
            }
        }
        return false;
    }

    bool count(unsigned& value, size_t limit) {
        int32_t raw;
        if (!var(raw) || raw < 0 || unsigned(raw) > limit) return false;
        value = unsigned(raw);
        return true;
    }

    bool blob(Reader& out) {
        unsigned n;
        if (!count(n, left)) return false;
        out = {take(n), n};
        return out.p != nullptr;
    }

    bool pair(int32_t& a, int32_t& b) {
        const uint8_t* data = take(8);
        if (!data) return false;
        a = signed32(be32(data));
        b = signed32(be32(data + 4));
        return true;
    }

    bool string16() {
        const uint8_t* data = take(2);
        return data && take(unsigned(data[0]) * 256 + data[1]);
    }
};

// Skip optional nameless block-entity compounds without a tree or recursive
// calls on the network task's stack. Array/list lengths are signed BE ints.
bool skip_nbt(Reader& r) {
    const uint8_t* root = r.take(1);
    if (!root) return false;
    if (!*root) return true;
    if (*root != 10) return false;
    struct Frame {
        uint32_t remaining;
        uint8_t item; // zero means a compound with named children
    };
    constexpr unsigned max_depth = 64;
    Frame frames[max_depth];
    unsigned depth = 1;
    frames[0] = {0, 0};
    while (depth) {
        Frame& parent = frames[depth - 1];
        uint8_t kind = parent.item;
        if (!kind) {
            const uint8_t* next = r.take(1);
            if (!next) return false;
            kind = *next;
            if (!kind) {
                --depth;
                continue;
            }
            if (!r.string16()) return false;
        } else if (!parent.remaining) {
            --depth;
            continue;
        } else {
            --parent.remaining;
        }

        static constexpr unsigned widths[] = {0, 1, 2, 4, 8, 4, 8};
        if (kind <= 6) {
            if (!r.take(widths[kind])) return false;
        } else if (kind == 8) {
            if (!r.string16()) return false;
        } else if (kind == 10) {
            if (depth == max_depth) return false;
            frames[depth++] = {0, 0};
        } else if (kind == 7 || kind == 9 || kind == 11 || kind == 12) {
            const uint8_t* info = r.take(kind == 9 ? 5 : 4);
            if (!info) return false;
            const uint8_t item = kind == 9 ? *info++ : (kind == 7 ? 1 : kind == 11 ? 3 : 4);
            const uint32_t n = be32(info);
            if (item > 12 || n > r.left || (n && !item)) return false;
            if (item <= 6) {
                if (n && (n > r.left / widths[item] || !r.take(n * widths[item]))) return false;
            } else if (n) {
                if (depth == max_depth) return false;
                frames[depth++] = {n, item};
            }
        } else {
            return false;
        }
    }
    return true;
}

bool skip_heightmaps(Reader& r, unsigned height) {
    unsigned bits = 0;
    for (unsigned h = height; h; h >>= 1) ++bits;
    const unsigned per_word = 64 / bits;
    const unsigned words = (256 + per_word - 1) / per_word;
    unsigned count, seen = 0;
    if (!r.count(count, 6)) return false;
    while (count--) {
        unsigned type, n;
        if (!r.count(type, 5) || (seen & (1u << type)) ||
            !r.count(n, words) || n != words || !r.take(n * 8)) return false;
        seen |= 1u << type;
    }
    return true;
}

bool skip_entities(Reader& r, unsigned height) {
    unsigned count;
    if (!r.count(count, height * 256)) return false;
    while (count--) {
        unsigned type;
        if (!r.take(3) || !r.count(type, max_entity) || !skip_nbt(r)) return false;
    }
    return true;
}

// Protocol 774 has no VarInt word count, including for single-valued containers.
// Each BE long starts a fresh set of low-bit-first entries. Ignore high padding.
struct Palette {
    uint16_t ids[256];
    unsigned bits, count;

    bool read(Reader& r, bool biome) {
        const uint8_t* width = r.take(1);
        if (!width) return false;
        bits = *width;
        if (bits == 0) {
            count = 1;
        } else if (bits <= (biome ? 3u : 8u)) {
            if ((!biome && bits < 4) || !r.count(count, 1u << bits) || !count) return false;
        } else {
            // Block states are a fixed 15-bit registry. Biomes are dynamic.
            if (biome ? bits > 16 : bits != 15) return false;
            count = 0;
        }
        for (unsigned i = 0; i < count; ++i) {
            unsigned id;
            if (!r.count(id, biome ? UINT16_MAX - 1 : max_state)) return false;
            ids[i] = uint16_t(id);
        }
        return true;
    }

    // Select the destination once, outside the packed-entry loop.
    enum class Layout { validate, values, nibble_indices, byte_indices };

    template<Layout layout>
#if defined(ESP_PLATFORM) && defined(__riscv) && defined(__GNUC__) && !defined(__clang__)
    [[gnu::optimize("O2")]]
#endif
    bool unpack(Reader& r, unsigned size, unsigned limit, uint16_t* dst = nullptr,
                uint16_t* baseline = nullptr, uint16_t* different = nullptr) const {
        if (!bits) {
            if constexpr (layout == Layout::values) std::fill_n(dst, size, ids[0]);
            return true;
        }
        const unsigned per_word = 64 / bits;
        const unsigned words = (size + per_word - 1) / per_word;
        const uint8_t* data = r.take(words * 8);
        if (!data) return false;
        const unsigned mask = (1u << bits) - 1;
        const unsigned bound = count ? count : limit;
        constexpr bool indexed = layout == Layout::nibble_indices || layout == Layout::byte_indices;
        uint8_t* indices = nullptr;
        uint16_t first = 0;
        unsigned changes = 0;
        unsigned low_nibble = 0;
        if constexpr (indexed) {
            indices = reinterpret_cast<uint8_t*>(dst + count);
            const unsigned raw = (unsigned(data[6]) * 256 + data[7]) & mask;
            if (raw >= bound) return false;
            first = ids[raw];
            // A wider wire palette can still fit in four bits locally.
            // Only width 4 packs exactly two adjacent indices per byte.
            if constexpr (layout == Layout::nibble_indices) {
                if (bits == 4) {
                    for (unsigned j = 0; j < size / 2; ++j) {
                        const uint8_t pair = data[j ^ 7u]; // Reverse each BE long.
                        const unsigned lo = pair & 15u, hi = pair >> 4;
                        if (lo >= bound || hi >= bound) return false;
                        changes += (ids[lo] != first) + (ids[hi] != first);
                        indices[j] = pair;
                    }
                    *baseline = first;
                    *different = uint16_t(changes);
                    return true;
                }
            }
        }
        unsigned i = 0;
        while (i < size) {
            uint64_t word = be64(data);
            data += 8;
            const unsigned end = std::min(size, i + per_word);
            for (; i < end; ++i, word >>= bits) {
                const unsigned raw = uint32_t(word) & mask;
                if (raw >= bound) return false;
                if constexpr (layout == Layout::values) {
                    dst[i] = count ? ids[raw] : uint16_t(raw);
                } else if constexpr (indexed) {
                    // Legal palettes can contain duplicate IDs. Compare states.
                    changes += ids[raw] != first;
                    if constexpr (layout == Layout::byte_indices) {
                        indices[i] = uint8_t(raw);
                    } else if (i & 1u) {
                        indices[i >> 1] = uint8_t(low_nibble | raw << 4);
                    } else {
                        low_nibble = raw;
                    }
                }
            }
        }
        if constexpr (indexed) {
            *baseline = first;
            *different = uint16_t(changes);
        }
        return true;
    }

    bool unpack_biomes(Reader& r, uint16_t* dst) const {
        return dst ? unpack<Layout::values>(r, 64, UINT16_MAX, dst)
                   : unpack<Layout::validate>(r, 64, UINT16_MAX);
    }
};

struct Mask {
    uint64_t words[(max_sections + 2) / 64]{};

#ifdef ESP_PLATFORM
    // Four calls per light packet. Avoid duplicating the checked reader
    // four times in the same function on our 1 MiB target.
    [[gnu::noinline]]
#endif
    bool read(Reader& r, unsigned bits) {
        unsigned n;
        if (!r.count(n, (bits + 63) / 64)) return false;
        for (unsigned i = 0; i < n; ++i) {
            const uint8_t* p = r.take(8);
            if (!p) return false;
            words[i] = be64(p);
        }
        return !(bits % 64) || !(words[bits / 64] >> (bits % 64));
    }

    bool has(unsigned i) const {
        return (words[i / 64] >> (i % 64)) & 1u;
    }
};

} // namespace

template<class T>
T* World::allocate(size_t count) {
    static_assert(std::is_trivially_destructible<T>::value, "cache storage must be trivial to release");
    if (!count || count > (memory_limit_ - bytes_) / sizeof(T)) return nullptr;
    const size_t n = sizeof(T) * count;
#ifdef ESP_PLATFORM
    void* data = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    void* data = nullptr;
    if constexpr (std::is_integral_v<T> || std::is_same_v<T,Section>) data=arena_.take(n);
    if (!data) data = std::malloc(n);
#endif
    if (!data) return nullptr;
    bytes_ += n;
    return ::new (data) T[count];
}

template<class T>
void World::release(T* data, size_t count) {
    if (!data) return;
    bytes_ -= count * sizeof(T);
#ifdef ESP_PLATFORM
    heap_caps_free(data);
#else
    if (!arena_.release(data,count*sizeof(T))) std::free(data);
#endif
}

void World::release_states(Section& s) {
    release(s.blocks, state_words(s.palette_size));
    s.blocks = nullptr;
    s.palette_size = 0;
}

void World::destroy(Section* column) {
    if (!column) return;
    const unsigned n = height_ / 16;
    for (unsigned i = 0; i <= n; ++i) {
        release_states(column[i]);
        release(column[i].sky.data, layer_bytes);
        release(column[i].emitted.data, layer_bytes);
    }
    release(column, n + 1);
}

void World::clear() {
    const unsigned n = side_ * side_;
    for (unsigned i = 0; i < n; ++i) destroy(grid_[i]);
    release(grid_, n);
    release(spare_, n);
    grid_ = spare_ = nullptr;
    side_ = height_ = 0;
    columns_ = 0;
}

World::~World() {
    clear();
}

World::ReadFrame::ReadFrame(World& source) {
    // Never read bytes_ here. A concurrent decoder may be allocating
    // storage for a column that is not reachable through either grid yet.
    world_.grid_ = source.spare_;
    world_.left_ = source.left_;
    world_.front_ = source.front_;
    world_.side_ = source.side_;
    world_.height_ = source.height_;
    world_.min_y_ = source.min_y_;
    world_.columns_ = source.columns_;
    world_.revision_ = source.revision_;
    world_.dropped_ = source.dropped_;
    if (world_.side_)
        std::memcpy(world_.grid_, source.grid_, world_.side_ * world_.side_ * sizeof(Section*));
}

World::ReadFrame::~ReadFrame() {
    // Both the table and every referenced column stay owned by the source.
    world_.grid_ = nullptr;
    world_.side_ = 0;
}

bool World::init(int min_y, int height, int radius, bool compact_states, size_t memory_limit) {
    if (radius < 0 || radius > 32 || min_y < -2032 || min_y >= 2032 ||
        height < 16 || height > 2032 - min_y || min_y % 16 || height % 16) return false;
    const unsigned side = 2u * unsigned(radius) + 1;
    const unsigned count = side * side;
    // Always leave room to validate one full replacement before discarding
    // the old column. There is an additional section for sky above the build limit.
    const size_t n = unsigned(height) / 16;
    const size_t section_bytes = (n + 1) * sizeof(Section);
    const size_t staging = section_bytes + n * (cells * sizeof(uint16_t) + 2 * layer_bytes)
                         + layer_bytes;
    if (memory_limit > budget || memory_limit < 2 * count * sizeof(Section*) +
                                               section_bytes + staging) return false;
    clear();
    ++revision_;
    dropped_ = 0;
    memory_limit_ = memory_limit;
    steady_limit_ = memory_limit - staging;
    compact_states_ = compact_states;
    grid_ = allocate<Section*>(count);
    if (!grid_) return false;
    spare_ = allocate<Section*>(count);
    if (!spare_) {
        release(grid_, count);
        grid_ = nullptr;
        return false;
    }
    std::fill_n(grid_, count, nullptr);
    side_ = side;
    min_y_ = min_y;
    height_ = unsigned(height);
    left_ = front_ = 0u - unsigned(radius);
    return true;
}

World::Section** World::slot(int32_t cx, int32_t cz) {
    const uint32_t dx = uint32_t(cx) - left_;
    const uint32_t dz = uint32_t(cz) - front_;
    if (dx >= side_ || dz >= side_) return nullptr;
    return grid_ + dz * side_ + dx;
}

void World::center(int32_t cx, int32_t cz) {
    if (!side_) return;
    const uint32_t new_left = uint32_t(cx) - side_ / 2;
    const uint32_t new_front = uint32_t(cz) - side_ / 2;
    if (new_left == left_ && new_front == front_) return;
    ++revision_;
    std::fill_n(spare_, side_ * side_, nullptr);
    for (unsigned i = 0; i < side_ * side_; ++i) {
        if (!grid_[i]) continue;
        const uint32_t dx = left_ + i % side_ - new_left;
        const uint32_t dz = front_ + i / side_ - new_front;
        if (dx < side_ && dz < side_) {
            spare_[dz * side_ + dx] = grid_[i];
        } else {
            destroy(grid_[i]);
            --columns_;
            ++dropped_;
        }
    }
    std::swap(grid_, spare_);
    left_ = new_left;
    front_ = new_front;
}

void World::trim() {
    // Dense custom dimensions can exceed the budget even inside the window.
    // Evict farthest first, and only after a packet has been fully validated.
    while (bytes_ > steady_limit_ && columns_) {
        unsigned victim = 0;
        int farthest = -1;
        for (unsigned i = 0; i < side_ * side_; ++i) {
            if (!grid_[i]) continue;
            const int dx = int(i % side_) - int(side_ / 2);
            const int dz = int(i / side_) - int(side_ / 2);
            const int distance = dx * dx + dz * dz;
            if (distance > farthest) {
                victim = i;
                farthest = distance;
            }
        }
        destroy(grid_[victim]);
        grid_[victim] = nullptr;
        --columns_;
        ++dropped_;
    }
}

void World::link_sky(Section* column) const {
    // Sparse sky storage: gaps use the bottom face of the first layer above.
    // Above all supplied layers, infer open sky only for a skylit column.
    const unsigned n = height_ / 16;
    bool has_sky = false;
    for (unsigned i = 0; i <= n; ++i) has_sky |= column[i].sky.present;
    unsigned source = n + 1;
    for (unsigned end = n + 1; end; --end) {
        const unsigned i = end - 1;
        Section& s = column[i];
        if (s.sky.present) source = i;
        s.above = source <= n ? uint16_t(source - i) : 0;
        if (!s.sky.present) s.sky.value = has_sky ? 15 : 0;
    }
}

struct World::Decoder {
    World& w;
    Reader input;

    // Establish a baseline for a dense decode, or rebase after losing
    // the last instance of the old baseline during an edit.
    void compact(Section& s) {
        if (!s.blocks) return;
        if (s.different == cells) {
            const auto view = s.view();
            s.uniform = view.block(0);
            if (s.palette_size) {
                for (unsigned i = 0; i < cells; ++i) s.different -= view.block(i) == s.uniform;
            } else {
                s.different = uint16_t(cells - std::count(s.blocks, s.blocks + cells, s.uniform));
            }
        }
        if (!s.different) w.release_states(s);
    }

    // Fixed widths let the compiler unroll comparisons within a long.
    // Ignore only the unused high bits and the padding in the last long.
    template<unsigned bits, class T>
    static bool equal_entries(const uint8_t* packed, const T* live) {
        constexpr unsigned per = 64 / bits;
        unsigned i = 0;
        for (; i + per <= cells; i += per, packed += 8) {
            uint64_t expected = 0;
            for (unsigned j = 0; j < per; ++j)
                expected |= uint64_t(live[i+j]) << (j * bits);
            if ((be64(packed) & (UINT64_MAX >> (64 % bits))) != expected) return false;
        }
        if constexpr (cells % per) {
            uint64_t word = be64(packed);
            for (; i < cells; ++i, word >>= bits)
                if ((word & ((1u << bits) - 1)) != live[i]) return false;
        }
        return true;
    }

    // Match the current representation, never a remembered packet. Equality
    // with validated live indices under the same palette proves every index
    // is in range. On any mismatch leave the reader for the normal decoder.
    static bool matches(const Palette& p, Reader& data, const Section& old) {
        if (!p.bits) return !old.blocks && old.uniform == p.ids[0];
        if (!old.blocks) return false;
        const unsigned per = 64 / p.bits;
        const unsigned bytes = ((cells + per - 1) / per) * 8;
        const auto* packed = data.take(bytes);
        if (!packed) return false;
        if (p.bits == 15) return !old.palette_size && equal_entries<15>(packed, old.blocks);
        const auto* indices = reinterpret_cast<const uint8_t*>(old.blocks + old.palette_size);
        if (old.palette_size) {
            if (old.palette_size != p.count ||
                std::memcmp(old.blocks, p.ids, p.count * sizeof(uint16_t))) return false;
            if (std::endian::native == std::endian::little &&
                (p.bits == 4 || (p.bits == 8 && p.count > 16))) {
                for (unsigned i = 0; i < bytes; i += 8) {
                    uint64_t live;
                    std::memcpy(&live, indices + i, sizeof live);
                    if (be64(packed + i) != live) return false;
                }
                return true;
            }
            if (p.count > 16) {
                if (p.bits == 5) return equal_entries<5>(packed, indices);
                if (p.bits == 6) return equal_entries<6>(packed, indices);
                if (p.bits == 7) return equal_entries<7>(packed, indices);
            }
        }
        const unsigned mask = (1u << p.bits) - 1;
        for (unsigned i = 0; i < cells; packed += 8) {
            uint64_t word = be64(packed);
            const unsigned end = std::min(cells, i + per);
            for (; i < end; ++i, word >>= p.bits) {
                const unsigned raw = unsigned(word) & mask;
                if (old.palette_size) {
                    const unsigned live = p.count > 16 ? indices[i]
                        : (indices[i >> 1] >> (4 * (i & 1))) & 15;
                    if (raw != live) return false;
                } else if (raw >= p.count || p.ids[raw] != old.blocks[i]) return false;
            }
        }
        return true;
    }

    bool block_states(const Palette& palette, Reader& data, Section* section, const Section* old) {
        using Layout = Palette::Layout;
        if (!section) return palette.unpack<Layout::validate>(data, cells, max_state + 1);
        Section& s = *section;
        Reader probe = data;
        if (old && !old->local_light &&
            (!w.compact_states_ || !palette.bits || old->palette_size == palette.count) &&
            matches(palette, probe, *old)) {
            // Leave generation zero to defer ownership transfer until commit.
            data = probe;
            s.uniform = old->uniform;
            s.different = old->different;
            return true;
        }
        s.generation = next_generation();
        if (!palette.bits) {
            s.uniform = palette.ids[0];
            return true;
        }
        s.palette_size = w.compact_states_ ? uint16_t(palette.count) : 0;
        s.blocks = w.allocate<uint16_t>(state_words(s.palette_size));
        if (!s.blocks) return false;
        if (!s.palette_size) {
            if (!palette.unpack<Layout::values>(data, cells, max_state + 1, s.blocks)) return false;
            s.different = cells;
            compact(s);
            return true;
        }

        std::copy_n(palette.ids, s.palette_size, s.blocks);
        const bool valid = s.palette_size <= 16
            ? palette.unpack<Layout::nibble_indices>(data, cells, max_state + 1,
                                                     s.blocks, &s.uniform, &s.different)
            : palette.unpack<Layout::byte_indices>(data, cells, max_state + 1,
                                                   s.blocks, &s.uniform, &s.different);
        if (valid && !s.different) w.release_states(s);
        return valid;
    }

    bool sections(Reader data, Section* column, const Section* old) {
        Palette palette;
        for (unsigned i = 0; i < w.height_ / 16; ++i) {
            const uint8_t* count = data.take(2);
            // This two-byte count is a hint, never a palette length. Vanilla
            // 1.21.11 can count both a block and a fluid in the same cell.
            // Real generated terrain included 4097, 4250 and 5044 here.
            Section* s = column ? column + i : nullptr;
            if (!count || unsigned(count[0]) * 256 + count[1] > 2 * cells ||
                !palette.read(data, false) || !block_states(palette, data, s, old ? old + i : nullptr) ||
                !palette.read(data, true) || !palette.unpack_biomes(data, s ? s->biomes : nullptr)) return false;
        }
        return !data.left;
    }

    bool light_arrays(Section* column, const Mask& data, const Mask& empty, bool sky) {
        const unsigned n = w.height_ / 16;
        unsigned remaining;
        if (!input.count(remaining, n + 2)) return false;
        // Bit 0 is below the dimension, bit n+1 above it. Consume both.
        for (unsigned bit = 0; bit <= n + 1; ++bit) {
            const bool full = data.has(bit);
            const bool zero = empty.has(bit);
            if (!full && !zero) continue;
            const uint8_t* bytes = nullptr;
            if (full) {
                unsigned length;
                if (zero || !remaining || !input.count(length, layer_bytes) ||
                    length != layer_bytes || !(bytes = input.take(length))) return false;
                --remaining;
            }
            if (!column || !bit || (!sky && bit > n)) continue;
            Section& s = column[bit - 1];
            Layer& layer = sky ? s.sky : s.emitted;
            layer.present = true;
            if (!bytes) continue; // Explicit empty layer overrides any earlier data.
            if ((bytes[0] >> 4) == (bytes[0] & 15) &&
                std::memcmp(bytes, bytes + 1, layer_bytes - 1) == 0) {
                layer.value = bytes[0] & 15;
            } else {
                layer.data = w.allocate<uint8_t>(layer_bytes);
                if (!layer.data) return false;
                std::memcpy(layer.data, bytes, layer_bytes);
            }
        }
        return !remaining;
    }

    bool lights(Section* column) {
        Mask sky, block, empty_sky, empty_block;
        const unsigned bits = w.height_ / 16 + 2;
        return sky.read(input, bits) && block.read(input, bits) &&
               empty_sky.read(input, bits) && empty_block.read(input, bits) &&
               light_arrays(column, sky, empty_sky, true) &&
               light_arrays(column, block, empty_block, false) && !input.left;
    }

    bool map_chunk(void (*acquire)(void*), void* guard, void (*append)(void*)) {
        int32_t cx, cz;
        Reader data{};
        if (!input.pair(cx, cz) || !skip_heightmaps(input, w.height_) ||
            !input.blob(data) || !skip_entities(input, w.height_)) return false;
        Section** dest = w.slot(cx, cz);
        Section* next = dest ? w.allocate<Section>(w.height_ / 16 + 1) : nullptr;
        if (dest && !next) return false;
        if (!lights(next) || !sections(data, next, dest ? *dest : nullptr)) {
            w.destroy(next);
            return false;
        }
        if (dest) w.link_sky(next);
        // Until this point no section reachable by a frame has been changed.
        // The decoder is the sole writer, so dest cannot move during staging.
        // The frame holds its own table. A genuinely new column may be
        // inserted concurrently unless trim() could evict a live column.
        const bool additive = !dest || (!*dest && w.bytes_ <= w.steady_limit_);
        if (acquire) (append && additive ? append : acquire)(guard);
        ++w.revision_;
        if (dest) {
            if (!*dest) {
                ++w.columns_;
            } else {
                for (unsigned j = 0; j < w.height_ / 16; ++j) {
                    if (next[j].generation) continue;
                    Section& old = (*dest)[j];
                    next[j].generation = old.generation;
                    next[j].blocks = std::exchange(old.blocks, nullptr);
                    next[j].palette_size = std::exchange(old.palette_size, 0);
                }
            }
            w.destroy(*dest);
            *dest = next;
            w.trim();
        } else {
            ++w.dropped_;
        }
        return true;
    }

    bool update_light() {
        int32_t cx, cz;
        if (!input.var(cx) || !input.var(cz)) return false;
        Section** dest = w.slot(cx, cz);
        if (!dest || !*dest) return lights(nullptr);
        const unsigned n = w.height_ / 16;
        Section* patch = w.allocate<Section>(n + 1);
        if (!patch) return false;
        const bool valid = lights(patch);
        if (valid) {
            for (unsigned i = 0; i <= n; ++i) {
                Section& s = (*dest)[i];
                if (patch[i].sky.present) std::swap(s.sky, patch[i].sky);
                if (patch[i].emitted.present) std::swap(s.emitted, patch[i].emitted);
            }
            w.link_sky(*dest);
        }
        w.destroy(patch);
        if (valid) w.trim();
        return valid;
    }

    bool biomes(Reader r, bool apply) {
        unsigned count;
        if (!r.count(count, r.left / 9)) return false;
        Palette palette;
        while (count--) {
            int32_t cx, cz;
            Reader data{};
            if (!r.pair(cz, cx) || !r.blob(data)) return false;
            Section** dest = w.slot(cx, cz);
            Section* column = apply && dest ? *dest : nullptr;
            for (unsigned i = 0; i < w.height_ / 16; ++i) {
                if (!palette.read(data, true) ||
                    !palette.unpack_biomes(data, column ? column[i].biomes : nullptr)) return false;
            }
            if (data.left) return false;
        }
        return !r.left;
    }

    bool unload() {
        int32_t cx, cz;
        if (!input.pair(cz, cx) || input.left) return false;
        Section** dest = w.slot(cx, cz);
        if (dest && *dest) {
            w.destroy(*dest);
            *dest = nullptr;
            --w.columns_;
        }
        return true;
    }

    Section* target(int32_t cx, int32_t sy, int32_t cz) {
        Section** dest = w.slot(cx, cz);
        const unsigned dy = uint32_t(sy) - uint32_t(w.min_y_ / 16);
        if (!dest || !*dest || dy >= w.height_ / 16) return nullptr;
        return *dest + dy;
    }

    static unsigned palette_index(const Section& s, uint16_t value) {
        return unsigned(std::find(s.blocks, s.blocks + s.palette_size, value) - s.blocks);
    }

    static bool needs_expand(const Section& s, uint16_t value) {
        if (s.palette_size) return palette_index(s, value) == s.palette_size;
        return !s.blocks && value != s.uniform;
    }

    bool expand(Section& s) {
        uint16_t* blocks = w.allocate<uint16_t>(cells);
        if (!blocks) return false;
        if (s.palette_size) {
            const auto view = s.view();
            for (unsigned i = 0; i < cells; ++i) blocks[i] = view.block(i);
            w.release_states(s);
        } else {
            std::fill_n(blocks, cells, s.uniform);
        }
        s.blocks = blocks;
        return true;
    }

    // Preflight ensures the section is direct or the value has a palette entry.
    static void assign(Section& s, unsigned index, uint16_t value) {
        const uint16_t old = s.view().block(index);
        if (old == value) return;
        if (!s.local_light && block_visual(old).emission != block_visual(value).emission)
            s.local_light = true;
        if (old == s.uniform) ++s.different;
        if (value == s.uniform) --s.different;
        if (!s.palette_size) {
            s.blocks[index] = value;
        } else {
            const unsigned entry = palette_index(s, value);
            auto* indices = reinterpret_cast<uint8_t*>(s.blocks + s.palette_size);
            if (s.palette_size > 16) {
                indices[index] = uint8_t(entry);
            } else {
                const unsigned shift = (index & 1u) * 4;
                uint8_t& pair = indices[index >> 1];
                pair = uint8_t((pair & ~(15u << shift)) | (entry << shift));
            }
        }
        s.generation = next_generation();
    }

    bool block_update() {
        const uint8_t* data = input.take(8);
        unsigned value;
        if (!data || !input.count(value, max_state) || input.left) return false;
        const uint64_t pos = be64(data);
        const int x = field(pos >> 38, 26), z = field(pos >> 12, 26), y = field(pos, 12);
        Section* s = target(x >> 4, y >> 4, z >> 4);
        if (!s || (!s->blocks && value == s->uniform)) return true;
        if (needs_expand(*s, uint16_t(value)) && !expand(*s)) return false;
        assign(*s, index(x, y, z), uint16_t(value));
        compact(*s);
        w.trim();
        return true;
    }

    bool multi_block_update() {
        const uint8_t* data = input.take(8);
        unsigned count;
        if (!data || !input.count(count, cells)) return false;
        const uint64_t pos = be64(data);
        Section* s = target(field(pos >> 42, 22), field(pos, 20), field(pos >> 20, 22));
        // 774 VarLong records fit in 27 bits (15-bit state and 12-bit XZY).
        // Validate the entire batch before expanding or touching any cells.
        Reader records = input;
        bool expand_needed = false;
        bool check_values = s && (s->palette_size || !s->blocks);
        for (unsigned i = 0; i < count; ++i) {
            unsigned raw;
            if (!input.count(raw, (max_state << 12) | 4095u)) return false;
            if (check_values && needs_expand(*s, uint16_t(raw >> 12))) {
                expand_needed = true;
                check_values = false;
            }
        }
        if (input.left) return false;
        if (!s || !count || (!s->blocks && !expand_needed)) return true;
        if (expand_needed && !expand(*s)) return false;
        for (unsigned i = 0; i < count; ++i) {
            int32_t raw = 0;
            records.var(raw); // Same immutable input just validated above.
            const unsigned offset = ((raw & 15) << 8) | (raw & 240) | ((raw >> 8) & 15);
            assign(*s, offset, uint16_t(raw >> 12));
        }
        compact(*s);
        w.trim();
        return true;
    }
};

bool World::ingest(const uint8_t* body, size_t n, void (*acquire)(void*), void* guard,
                   void (*append)(void*)) {
    if (!side_ || !body || !n || n > 8u * 1024 * 1024) return false;
    Decoder decoder{*this, {body, n}};
    int32_t id;
    if (!decoder.input.var(id)) return false;
    if (id == 0x2c) return decoder.map_chunk(acquire, guard, append);
    // The remaining decoders can edit live sections in place, including
    // light and biome data. Keep the guard across validation and mutation.
    if (acquire) acquire(guard);
    ++revision_;
    switch (id) {
    case 0x08: return decoder.block_update();
    case 0x0d: // Two passes make a multi-column update atomic without a batch-sized copy.
        return decoder.biomes(decoder.input, false) && decoder.biomes(decoder.input, true);
    case 0x25: return decoder.unload();
    case 0x2f: return decoder.update_light();
    case 0x52: return decoder.multi_block_update();
    default: return false;
    }
}

} // namespace mc

#if defined(ESP_PLATFORM) && defined(__riscv) && defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif
