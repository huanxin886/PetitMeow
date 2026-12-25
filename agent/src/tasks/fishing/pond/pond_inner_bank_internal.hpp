#pragma once

#include <cstddef>
#include <numbers>
#include <optional>
#include <string_view>
#include <vector>

#include "pond_inner_bank.hpp"

namespace petit::inner_bank_detail {

inline constexpr double kPi = std::numbers::pi;
inline constexpr int kGridW = kInnerBankGridW;
inline constexpr int kGridH = kInnerBankGridH;

struct InnerCompStat {
    int label = 0;
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;
    int area = 0;

    int width() const noexcept { return (area > 0) ? (max_x - min_x + 1) : 0; }
    int height() const noexcept { return (area > 0) ? (max_y - min_y + 1) : 0; }
};

struct BankLane {
    Point origin_720{640, 450};
    Image ground_small;
    std::vector<Point> pts_720;
    std::size_t start_idx = 0;
    int sign = 0;
};

std::vector<int> connected_components_with_stats(const ImageView& binary,
                                                 std::vector<InnerCompStat>& out_stats);
std::vector<float> chamfer_dist_to_zero(const ImageView& binary);
Image morph_close_rect_replicate(const ImageView& src, int kw, int kh);
Image fill_convex_polygon_mask(int w, int h, const std::vector<Point>& hull);
Image flip_horizontal(const ImageView& src);
std::vector<std::vector<Point>> trace_binary_contours(const ImageView& binary);
std::optional<InnerBankDivider> find_divider(const std::vector<int>& labels,
                                             const std::vector<InnerCompStat>& stats,
                                             const std::vector<std::uint8_t>& keep);

bool fish_matches_quality(const FishShadow& f, std::string_view quality) noexcept;
double fish_dist_720(const FishShadow& f, double scale) noexcept;
bool close_ahead_720(const FishShadow& f, double scale) noexcept;
std::optional<BankLane> build_bank_lane(const ImageView& water_mask, int inward_sign);
bool ground_at_720(const Image& ground_small, Point pt_720) noexcept;
std::optional<std::size_t> bank_index_for_fish(const FishShadow& fish,
                                               const ImageView& water_mask,
                                               Size frame_size,
                                               const BankLane& lane,
                                               double vx_720,
                                               double vy_720,
                                               double scale);
BankPosition compute_safe_stride(const std::vector<Point>& path_720,
                                 const Image& ground_small,
                                 const FishShadow* approach_fish,
                                 double scale);

} // namespace petit::inner_bank_detail
