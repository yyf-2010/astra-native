#include "blocks.hpp"

namespace mc {
namespace {

// Each range shares a color, material and flags. The shape and paint words
// are either constants or offsets into a shared sequence of state variants.
// E.g. all species of wooden stairs share one sequence of collision boxes.
struct Range {
    uint16_t first, color, shape, paint;
    Material material;
    uint8_t flags;
};

#include "block_table.inc"

constexpr int last = sizeof(ranges) / sizeof(ranges[0]) - 1;
static_assert(ranges[last].first == 29671, "wrong block state registry");
static_assert(sizeof(ranges) + sizeof(variants) + sizeof(boxes) + sizeof(pages) < 22528,
              "check flash budget after regenerating block metadata");

const Range& lookup(uint16_t state) {
    if (state >= ranges[last].first) return ranges[last];
    // Page bounds avoid a search of the whole registry in movement loops.
    const int page = state >> 6;
    int low = pages[page], high = pages[page + 1];
    while (low < high) {
        const int mid = (low + high + 1) >> 1;
        if (ranges[mid].first <= state) low = mid;
        else high = mid - 1;
    }
    return ranges[low];
}

inline uint16_t variant(uint16_t word, unsigned offset) {
    return (word & 0x8000) ? variants[(word & 0x7fff) + offset] : word;
}

inline uint16_t collision(uint16_t state) {
    const Range& range = lookup(state);
    return variant(range.shape, state - range.first);
}

}  // namespace

bool solid(uint16_t state) {
    return state != 0 && collision(state) != 0;
}

bool targetable(uint16_t state) {
    return state != 0 && (lookup(state).flags & 16) != 0;
}

bool waterlogged(uint16_t state) {
    return state < 29671 && (waterlogged_masks[waterlogged_pages[state >> 6]][(state >> 3) & 7] & (1u << (state & 7)));
}
bool liquid(uint16_t state) {
    return state != 0 && (lookup(state).flags & 32) != 0;
}

const BlockBox* block_boxes(uint16_t state, int& count) {
    const uint16_t shape = state == 0 ? 0 : collision(state);
    count = shape & 15;
    return count ? boxes + (shape >> 4) : nullptr;
}

float block_height(uint16_t state) {
    int count;
    const BlockBox* shape = block_boxes(state, count);
    int top = 0;
    for (int i = 0; i < count; ++i) {
        if (shape[i].y1 > top) top = shape[i].y1;
    }
    return top * (1.0f / 32.0f);
}

uint16_t block_color(uint16_t state) {
    return lookup(state).color;
}

BlockVisual block_visual(uint16_t state) {
    const Range& range = lookup(state);
    const unsigned offset = state - range.first;
    const uint16_t shape = variant(range.shape, offset);
    const uint16_t paint = variant(range.paint, offset);
    return {shape ? boxes + (shape >> 4) : nullptr, range.color,
            static_cast<uint8_t>(shape & 15), range.material,
            static_cast<uint8_t>(paint & 15), static_cast<uint8_t>(paint >> 4), waterlogged(state)};
}

}  // namespace mc
