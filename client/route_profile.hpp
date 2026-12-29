#pragma once
#include <array>
#include <string_view>

// Example geometry for the offline tests. The client does not start a
// route on login. Adapt this file and its fixtures for your own world.
namespace astra::profile {
inline constexpr int floor_y=65;
inline constexpr int min_x=17, max_x=26, min_z=2, max_z=9;
static_assert(min_x<=max_x && min_z<=max_z && max_x-min_x<64 && max_z-min_z<64);
inline constexpr double lobby_x=64.5, lobby_y=64, lobby_z=64.5;
inline constexpr std::string_view book_title="Game Menu";
inline constexpr std::array<int,2> menu_slots{13,22};
inline constexpr std::array<int,3> menu_icons{20,22,24};
} // namespace astra::profile
