#pragma once

#include <string_view>

#include "petit/nav/woodcut_orchard.hpp"

namespace petit::nav::orchard_detail {

inline constexpr double kDiagCost = 1.4142135623730951;

bool is_lower_hex(char ch) noexcept;
bool parse_int_pair(std::string_view token, int& out_x, int& out_y) noexcept;
bool in_atlas_bounds(int x, int y) noexcept;

} // namespace petit::nav::orchard_detail
