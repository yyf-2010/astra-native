#pragma once
#include "block_atlas.hpp"
#include <atomic>

namespace mc {
// Only draw workers mark visible tracks. The owner switches frame pointers
// between synchronous renders. Hidden/offscreen animations never dirty a view.
struct BlockMotion {
    using Tile=BlockAtlas::Texture;
    struct Binding {
        const Tile* current=nullptr;
        mutable std::atomic<bool> visible{false};
        const Tile* still=nullptr;
    };
    Binding** slots=nullptr;
    unsigned base_count=0;
    // Capture the two initially scheduled fluid tiles before interpolation.
    // A still water sample must never dirty the terrain cache.
    const Tile* first_water[2]{};
    void remember_water() {
        for (unsigned i=0;i<2;++i) {
            const auto* track=slots[base_count+i];
            first_water[i]=track ? track->current : nullptr;
        }
    }
    virtual bool advance(uint64_t tick)=0;
    virtual void begin_draw()=0;
    virtual ~BlockMotion()=default;

    // Object and icon banks may defer advancing unused tracks. A wearable
    // never activates a track, even if the same tile animates in a menu.
    virtual void activate(Binding& track) const {
        track.visible.store(true,std::memory_order_release);
    }
    const Tile* sample(unsigned id,bool still=false) const {
        auto* track=slots[id];
        if (!track) return nullptr;
        if (still) return track->still ? track->still : track->current;
        if (!track->visible.load(std::memory_order_acquire)) activate(*track);
        return track->current;
    }
};
inline BlockMotion* preview_motion=nullptr;
inline BlockMotion* object_motion=nullptr;
inline BlockMotion* icon_motion=nullptr;
inline const BlockAtlas::Texture* moving_object(unsigned id,bool still=false) {
    return object_motion && id<object_motion->base_count ? object_motion->sample(id,still) : nullptr;
}
inline const BlockAtlas::Texture* moving_tile(unsigned id) {
    return preview_motion && id<preview_motion->base_count ? preview_motion->sample(id) : nullptr;
}
inline const BlockAtlas::Texture* fluid_tile(bool lava,bool flow) {
    return preview_motion ? preview_motion->sample(preview_motion->base_count+2*unsigned(lava)+flow) : nullptr;
}
} // namespace mc
