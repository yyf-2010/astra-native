#pragma once
#include <cstdint>

namespace mc {
// Runtime skin storage is immutable once published.
enum Species { cow, pig, sheep, chicken, horse, cat, fox, rabbit, wolf, zombie,
               skeleton, villager, trader, spider, llama, cod,
               crawler, tall_walker, iron_guard, snow_guard, gel, lava_gel, bee, bat,
               squid, ghast, species_count };
inline constexpr int trader_llama_skin = 29;
inline constexpr int animal_skin_count = trader_llama_skin + 4;
inline const uint16_t* animal_skin[animal_skin_count]{};
constexpr bool is_llama(int type) { return type == 78 || type == 134; }

inline const uint16_t* animal_texture(int type, int animal, unsigned variant) {
    if (animal < 0) return nullptr;
    if (animal != llama) return animal_skin[animal];
    if (variant > 3) variant = 0;
    const int coat = variant ? 25 + int(variant) : llama;
    if (type == 134)
        if (const auto* decorated = animal_skin[trader_llama_skin + variant]) return decorated;
    return animal_skin[coat] ? animal_skin[coat] : animal_skin[llama];
}

constexpr int species(int type) {
    switch (type) {
    case 30: return cow;
    case 100: return pig;
    case 111: return sheep;
    case 26: return chicken;
    case 66: return horse;
    case 21: case 91: return cat;
    case 54: return fox;
    case 108: return rabbit;
    case 148: return wolf;
    case 150: case 38: case 67: return zombie;
    case 115: case 128: case 146: return skeleton;
    case 139: case 153: return villager;
    case 141: return trader;
    case 124: case 22: return spider;
    case 78: case 134: return llama;
    case 27: case 110: return cod;
    case 32: return crawler;
    case 41: return tall_walker;
    case 28: case 70: return iron_guard;
    case 121: return snow_guard;
    case 117: return gel;
    case 80: return lava_gel;
    case 11: return bee;
    case 10: return bat;
    case 61: case 127: return squid;
    case 57: case 58: return ghast;
    default: return -1;
    }
}
} // namespace mc
