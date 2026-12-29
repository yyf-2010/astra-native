#pragma once
#include "disk_arena.hpp"

#include <cstddef>
#include <cstdint>

namespace mc {

// One dimension, externally synchronized. Borrowed section views expire on the next mutation.
// Positions passed to center() are chunk coordinates. Queries use block coordinates.
class World {
public:
    World() = default;
    bool disk_cache(size_t bytes) { return arena_.open(bytes); }
    ~World();
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    class ReadFrame;

    // Successful initialization clears the cache and centers it at (0, 0).
    // The budget must fit a resident empty column plus worst-case replacement staging.
    // Budgets above 20 MiB are rejected.
    bool init(int min_y, int height, int radius = 4, bool compact_states = false,
              size_t memory_limit = 20u * 1024 * 1024);
    void center(int32_t cx, int32_t cz);

    // One uncompressed clientbound Play body including its VarInt ID. Valid
    // out-of-window packets and updates for absent columns are consumed as no-ops.
    // Returns false for malformed/unsupported input or allocation failure.
    // The only writer can stage a whole column while a renderer reads the
    // published grid. Give acquire() the caller's guard, held through return.
    // Other mutations acquire before decoding. bytes() is writer-only during
    // staging because it accounts for both the old and incoming column.
    // Optional append() excludes capture of a ReadFrame and other readers
    // of the live grid. It replaces acquire() only when every previously
    // published section survives. With append enabled, readers other than
    // the sole writer must hold BOTH guards to query the live World, or
    // use the captured view under the exclusive-mutation guard alone.
    bool ingest(const uint8_t* body, size_t n,
                void (*acquire)(void*) = nullptr, void* guard = nullptr,
                void (*append)(void*) = nullptr);

    uint16_t block(int x, int y, int z) const {
        const Section* s = section(x, y, z);
        if (s) return s->view().block(index(x,y,z));
        if ((y < min_y_ || y >= min_y_ + int(height_)) && section(x,min_y_,z)) return 0;
        return UINT16_MAX;
    }

    // Only the terrain renderer holds one of these, and only inside a
    // frame's read lock. Generation zero denotes a missing section.
    struct SectionView {
        const uint16_t* states; // Non-null for nonuniform sections. Use block() to read cells.
        unsigned generation; // May survive a validated block match. Views still expire on mutation.
        uint16_t uniform;
        uint16_t palette_size = 0;
        bool local_light = false;
        uint16_t block(unsigned i) const {
            if (!states) return uniform;
            if (!palette_size) return states[i];
            const auto* indices = reinterpret_cast<const uint8_t*>(states + palette_size);
            const unsigned entry = palette_size > 16 ? indices[i]
                : (indices[i >> 1] >> ((i & 1u) * 4)) & 15u;
            return states[entry];
        }
        bool empty() const { return !states && !uniform; }
    };
    SectionView view(int x, int y, int z) const {
        const Section* s = section(x,y,z);
        if (!s) return {};
        return s->view();
    }

    uint16_t biome(int x, int y, int z) const {
        const Section* s = section(x, y, z);
        if (!s) return UINT16_MAX;
        const unsigned i = (unsigned(y) & 12u) * 4u + (unsigned(z) & 12u)
                         + ((unsigned(x) & 12u) >> 2);
        return s->biomes[i];
    }

    // The brighter of the two network light layers, zero for unloaded space.
    uint8_t light(int x, int y, int z) const {
        const Section* s = section(x, y, z);
        if (!s) return 0;
        const unsigned i = index(x, y, z);
        const uint8_t block_light = s->emitted.at(i);
        const uint8_t sky = s->above ? s[s->above].sky.at(i & 255u) : s->sky.at(i);
        return block_light > sky ? block_light : sky;
    }

    uint32_t dropped() const { return dropped_; }
    // Compare within a single world's history, with the same guards as the
    // grid. Light and biome changes invalidate frames independently of IDs.
    uint32_t revision() const { return revision_; }
    size_t columns() const { return columns_; }
    size_t bytes() const { return bytes_; } // Live allocation requests, excluding heap overhead.

private:
    DiskArena arena_;
    struct Layer {
        uint8_t* data = nullptr;
        uint8_t value = 0;
        bool present = false;

        uint8_t at(unsigned i) const {
            return data ? uint8_t((data[i >> 1] >> ((i & 1u) * 4)) & 15u) : value;
        }
    };
    struct Section {
        uint16_t* blocks = nullptr;
        unsigned generation = 0;
        uint16_t uniform = 0;
        uint16_t different = 0; // Cells differing from the baseline, for cheap re-collapse.
        Layer sky, emitted;
        uint16_t above = 0; // Distance to the next explicit sky layer, if inherited.
        uint16_t palette_size = 0; // Local IDs followed by indices in the blocks allocation.
        bool local_light = false;
        uint16_t biomes[64]; // 4x4x4. Fixed storage makes bulk biome updates allocation-free.

        SectionView view() const { return {blocks, generation, uniform, palette_size, local_light}; }
    };
    struct Decoder;

    // Both supported compilers implement signed right shift as floor division.
    static_assert((-1 >> 4) == -1, "requires arithmetic signed right shift");
    static unsigned index(int x, int y, int z) {
        return ((unsigned(y) & 15u) << 8) | ((unsigned(z) & 15u) << 4) | (unsigned(x) & 15u);
    }
    const Section* section(int x, int y, int z) const {
        const uint32_t dx = uint32_t(x >> 4) - left_;
        const uint32_t dz = uint32_t(z >> 4) - front_;
        const uint32_t dy = uint32_t(y) - uint32_t(min_y_);
        if (dx >= side_ || dz >= side_ || dy >= height_) return nullptr;
        const Section* base = grid_[dz * side_ + dx];
        return base ? base + (dy >> 4) : nullptr;
    }

    template<class T> T* allocate(size_t count);
    template<class T> void release(T* data, size_t count);
    void release_states(Section& s);
    void destroy(Section* column);
    void clear();
    void trim();
    void link_sky(Section* column) const;
    Section** slot(int32_t cx, int32_t cz);

    // Two pointer tables let a move preserve overlapping columns without copying voxels.
    uint32_t dropped_ = 0, revision_ = 0;
    Section** grid_ = nullptr;
    Section** spare_ = nullptr;
    uint32_t left_ = 0, front_ = 0, side_ = 0, height_ = 0;
    int min_y_ = 0;
    size_t columns_ = 0, bytes_ = 0, steady_limit_ = 0, memory_limit_ = 0;
    bool compact_states_ = false;
};

// One renderer may borrow the spare pointer table until the frame ends.
// Exclude replacement, eviction, modification and re-centring for the
// entire lifetime. Exclude new column insertions only during construction.
// Only query the resulting world. Allocation accounting belongs to the owner.
class World::ReadFrame {
public:
    explicit ReadFrame(World& source);
    ~ReadFrame();
    const World& view() const { return world_; }
private:
    World world_;
};

} // namespace mc
