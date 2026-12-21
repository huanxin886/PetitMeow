#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::flower_detail {

struct NpyArray {
    std::string descr;
    std::vector<std::size_t> shape;
    std::vector<std::uint8_t> raw;

    std::size_t total_elements() const;
};

std::optional<NpyArray> load_npy_file(const std::filesystem::path& path);
std::optional<Image> load_npy_gray8(const std::filesystem::path& path);
std::optional<Image> load_npy_bgr24(const std::filesystem::path& path);

Image in_range_bgr(const ImageView& src,
                   std::array<std::uint8_t, 3> low,
                   std::array<std::uint8_t, 3> high);

double mask_mean_u8(const ImageView& mask);
std::vector<Rect> sorted_component_rects(const ImageView& mask);
double median_value(std::vector<double> vals);

// 求解小规模线性方程组 A x = b（高斯消元+列主元），失败返回 false。
bool solve_linear_system(std::vector<std::vector<double>> a,
                         std::vector<double> b,
                         std::vector<double>& out_x);

} // namespace petit::flower_detail
