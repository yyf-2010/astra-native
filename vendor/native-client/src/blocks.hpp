#pragma once
#include <cstdint>

namespace mc {

// Protocol 774 global block state IDs. Unloaded (65535) and out-of-range
// states have full collision but no visible surface or interaction target.
bool solid(uint16_t state);
bool targetable(uint16_t state);
bool waterlogged(uint16_t state);
bool liquid(uint16_t state);  // Water/lava and submerged vegetation, not waterlogged solids.
float block_height(uint16_t state);  // Highest collision surface above the cell base, or zero.
uint16_t block_color(uint16_t state);  // Base tint in native RGB565, zero for invisible states.

// Static collision boxes in units of 1/32 block relative to the cell origin.
// Some extend outside the cell, e.g. fences reach y1=48. Count may be zero.
struct BlockBox {
    int8_t x0, y0, z0, x1, y1, z1;
};
inline BlockBox torch_shape(unsigned facing) {
    // Wall torches extend away from the block on the opposite side of facing.
    const int x = facing == 3 ? 23 : facing == 4 ? 9 : 16;
    const int z = facing == 1 ? 23 : facing == 2 ? 9 : 16;
    return {int8_t(x-3),int8_t(facing ? 7 : 0),int8_t(z-3),
            int8_t(x+3),int8_t(facing ? 26 : 20),int8_t(z+3)};
}
inline BlockBox button_shape(unsigned detail) {
    const unsigned facing = (detail & 3)+1;
    const int8_t depth = detail & 16 ? 2 : 4;
    const uint8_t face = detail & 12;
    if (face) {
        const int8_t x = facing < 3 ? 10 : 12, z = facing < 3 ? 12 : 10;
        return {x,int8_t(face == 4 ? 0 : 32-depth),z,int8_t(32-x),
                int8_t(face == 4 ? depth : 32),int8_t(32-z)};
    }
    if (facing < 3) return {10,12,int8_t(facing==1 ? 32-depth : 0),
                           22,20,int8_t(facing==1 ? 32 : depth)};
    return {int8_t(facing==3 ? 32-depth : 0),12,10,int8_t(facing==3 ? 32 : depth),20,22};
}
const BlockBox* block_boxes(uint16_t state, int& count);

// One metadata lookup for the renderer. The palette and material assignments
// are local artwork. IDs, state variants and collision geometry come from the
// supplied compatibility data. Boxes have the same lifetime as block_boxes().
enum class Material : uint8_t {
    Invisible, Rock, Earth, Turf, Sand, Cobble, Bark, Boards, Leaves, Brick,
    Ore, Metal, Fabric, Glass, Water, Lava, Ice, Snow, Sprig, Flower, Glow,
    Torch, Mat, Sign, Portal, Gate, Vine, Ladder, Crystal, Panel, Chest, Crafting, Button
};
struct BlockVisual {
    const BlockBox* boxes;
    uint16_t color;
    uint8_t count;
    Material material;
    uint8_t emission;
    uint8_t detail;  // Material-specific level, orientation or visual height.
    bool waterlogged = false;
};
BlockVisual block_visual(uint16_t state);

}  // namespace mc
