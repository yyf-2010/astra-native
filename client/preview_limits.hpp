#pragma once

namespace astra {
inline constexpr unsigned max_preview_icons = 16384;
// Object geometry has one extra state for the empty record (ABQ1).
static_assert(max_preview_icons + 1u <= 65535u);
} // namespace astra
