#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/nav/pose_estimator.hpp"

namespace petit::nav::pl_detail {

inline constexpr double kFeetBackOffsetRatio = 0.330;
inline constexpr int kDx8[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
inline constexpr int kDy8[8] = {-1, -1, -1, 0, 0, 1, 1, 1};

struct HsvLabCache {
    int w = 0;
    int h = 0;
    std::vector<std::uint8_t> h_u8;
    std::vector<std::uint8_t> s_u8;
    std::vector<std::uint8_t> v_u8;
    std::vector<std::uint8_t> l_u8;
    std::vector<std::uint8_t> a_u8;
    std::vector<std::uint8_t> b_u8;

    static HsvLabCache build(const ImageView& bgr);
    std::size_t at(int x, int y) const noexcept {
        return static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
    }
};

struct TriangleYawResult {
    bool valid = false;
    Vec2d apex{};
    double yaw_deg = 0.0;
    double tri_area = 0.0;
    double hull_area = 0.0;
};

// allow_single_char=true 时放行已验证浮动名牌或用户显式配置的单字中文/单字母昵称（修复 Issue #5）。
std::string clean_name_token(std::string_view raw,
                             std::string_view planet_name = {},
                             bool allow_single_char = false);
double fuzzy_name_sim(std::string_view obs_raw, std::string_view tgt_raw);

// 自动剔除超宽屏（如 1600x720）两侧黑边，返回真实 16:9 游戏视口矩形及全画幅 UI 掩膜标记。
Rect active_16_9_frame_rect(const ImageView& bgr,
                            std::optional<bool> apply_ui_mask,
                            bool* out_is_full = nullptr);
bool is_full_16_9_frame(int w, int h, std::optional<bool> apply_ui_mask);
Rect viewport_rect_for_frame(const Rect& act, bool is_full);
bool in_fixed_ui_zone(double cx, double cy, const Rect& act, bool is_full);
std::vector<std::uint8_t> build_search_roi_mask(int w, int h, const Rect& act, bool is_full);

double median_u8(std::vector<std::uint8_t>& vals);
TriangleYawResult extract_yaw_from_points(const std::vector<Point>& pts, double cx, double cy);
Rect estimate_name_roi(double cx, double cy, double sq_area, int w, int h);
Vec2d unit_vec2(double dx, double dy);
bool rects_close_px(const Rect& a, const Rect& b, double tol);

std::pair<bool, double> is_floating_name_badge(const HsvLabCache& c, const Rect& box);
std::optional<OffscreenArrowHit> find_edge_arrow_near_box(const HsvLabCache& c,
                                                          const Rect& box,
                                                          const Rect& vp,
                                                          double scale);
std::vector<OffscreenArrowHit> scan_visual_offscreen_arrows(const HsvLabCache& c,
                                                            const Rect& vp,
                                                            const Rect& act,
                                                            double scale,
                                                            bool is_full);

} // namespace petit::nav::pl_detail
