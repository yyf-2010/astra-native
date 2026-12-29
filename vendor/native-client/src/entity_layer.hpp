#pragma once

#include "raster.hpp"
#include <cstdint>

namespace mc {
// Loaded only by the Linux preview owner. No simulation code consults
// these pointers, and the synchronous overlay workers finish before release.
struct LayerPart {
    raster::Vec center, extent, axes[3], pivot;
    uint32_t head;
    uint16_t pixels[6*64];
};
static_assert(sizeof(LayerPart)==844);

struct EntityLayer {
    const LayerPart* parts = nullptr;
    unsigned count = 0;
    float radius = 0, vertical = 0;
    // Offsets within one verified species pool. Shared hats, limbs and
    // fish patterns remain on read-only pages instead of being expanded.
    const uint16_t* order = nullptr;
    const LayerPart& part(unsigned i) const { return parts[order ? order[i] : i]; }
};
inline EntityLayer preview_layers[256]{};
} // namespace mc
