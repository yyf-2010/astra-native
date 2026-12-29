#pragma once
#include <string_view>
namespace mc {
// Generated from the verified official 1.21.11 Registry Dump; no implementation copied.
inline size_t local_builtin_registry_count(std::string_view name) {
    if(name=="minecraft:block") return 1166;
    if(name=="minecraft:item") return 1505;
    if(name=="minecraft:game_event") return 60;
    if(name=="minecraft:fluid") return 5;
    if(name=="minecraft:entity_type") return 157;
    if(name=="minecraft:point_of_interest_type") return 21;
    return 0;
}
}
