#pragma once

#include <numbers>
#include <string>
#include <string_view>
#include <vector>

#include "petit/nav/woodcut_orchard.hpp"

namespace petit::nav::orchard_detail {

inline constexpr double kPi = std::numbers::pi;
inline constexpr double kDiagCost = 1.4142135623730951;

bool is_lower_hex(char ch) noexcept;
bool parse_int_pair(std::string_view token, int& out_x, int& out_y) noexcept;
bool in_atlas_bounds(int x, int y) noexcept;
std::string trim_ascii(std::string_view sv);
double median_value(std::vector<double> vals);

} // namespace petit::nav::orchard_detail
