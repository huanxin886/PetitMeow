#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

#include "petit/common/vision/mask_ops.hpp"
#include "petit/paving.hpp"
#include "petit/perception/frame_perception.hpp"
#include "../pond_cast_recovery_guards.hpp"
#include "../water_mask_common.hpp"

namespace petit {
namespace pond_internal {

std::optional<FishShadow> match_pond_fish_impl(const FishShadow& target,
                                               const std::vector<FishShadow>& candidates,
                                               double radius,
                                               bool require_exact_quality) {
    if (!std::isfinite(radius) || radius <= 0.0) return std::nullopt;
    const FishShadow* best = nullptr;
    double nearest = std::numeric_limits<double>::infinity();
    double second = nearest;
    for (const auto& f : candidates) {
        if (f.is_gold != target.is_gold) continue;
        if (require_exact_quality && f.quality != target.quality) continue;
        const double d = distance(center(f), center(target));
        if (d > radius) continue;
        if (d < nearest) {
            second = nearest;
            nearest = d;
            best = &f;
        } else {
            second = std::min(second, d);
        }
    }
    if (!best || second - nearest < 0.25 * radius) return std::nullopt;
    return *best;
}


bool mask_at(const ImageView& mask, Size frame, Point p) {
    if (mask.empty() || mask.channels() != 1 || frame.empty() ||
        p.x < 0 || p.x >= frame.width || p.y < 0 || p.y >= frame.height) {
        return false;
    }
    const int x = static_cast<int>(static_cast<long long>(p.x) * mask.width() / frame.width);
    const int y = static_cast<int>(static_cast<long long>(p.y) * mask.height() / frame.height);
    return mask.row(y)[x] != 0;
}

bool wet_center(const ImageView& water, Size frame, Point p, double scale) {
    const int r = std::max(1, static_cast<int>(std::lround(5.0 * scale)));
    return mask_at(water, frame, p) && mask_at(water, frame, {p.x - r, p.y}) &&
           mask_at(water, frame, {p.x + r, p.y}) && mask_at(water, frame, {p.x, p.y - r}) &&
           mask_at(water, frame, {p.x, p.y + r});
}

double distance(Point a, Point b) {
    return std::hypot(static_cast<double>(a.x) - b.x, static_cast<double>(a.y) - b.y);
}

Point offset_point_along(Point origin, double angle_rad, double dist_720, double scale) noexcept {
    return Point{
        origin.x + static_cast<int>(std::lround(std::cos(angle_rad) * dist_720 * scale)),
        origin.y + static_cast<int>(std::lround(std::sin(angle_rad) * dist_720 * scale)),
    };
}

bool ray_hits_water(const ImageView& water,
                    Size frame,
                    Point origin,
                    double angle_rad,
                    double scale,
                    bool include_far_probe) {
    if (water.empty()) return false;
    if (mask_at(water, frame, offset_point_along(origin, angle_rad, 14.0, scale)) ||
        mask_at(water, frame, offset_point_along(origin, angle_rad, 27.0, scale))) {
        return true;
    }
    return include_far_probe && mask_at(water, frame, offset_point_along(origin, angle_rad, 42.0, scale));
}

// 基于 water_mask 选择相对 base_angle 正交的干燥绕障侧（-1 左正交 / +1 右正交 / 0 两侧均涉水不可绕行）。
int select_dry_orthogonal_side(const ImageView& water,
                               Size frame,
                               Point feet,
                               double base_angle,
                               double scale) {
    // 兼顾近距防涉水（14/27px）与岸边白线到池塘水面典型间距（70-145px），准确避开邻水一侧。
    static constexpr double kProbes[7] = {14.0, 27.0, 42.0, 60.0, 80.0, 110.0, 145.0};
    auto score_side = [&](int side) -> int {
        const double ortho = base_angle + static_cast<double>(side) * (std::numbers::pi * 0.5);
        const double diag = base_angle + static_cast<double>(side) * 1.15;
        const bool ortho_safe = !ray_hits_water(water, frame, feet, ortho, scale, false);
        const bool diag_safe = !ray_hits_water(water, frame, feet, diag, scale, false);
        if (!ortho_safe && !diag_safe) {
            return -1;
        }
        int score = (ortho_safe ? 12 : 0) + (diag_safe ? 12 : 0);
        for (std::size_t i = 0; i < 7; ++i) {
            const int w = (i < 4) ? 3 : 2;
            if (!mask_at(water, frame, offset_point_along(feet, ortho, kProbes[i], scale))) score += w;
            if (!mask_at(water, frame, offset_point_along(feet, diag, kProbes[i], scale))) score += w;
        }
        return score;
    };
    const int left_score = score_side(-1);
    const int right_score = score_side(1);
    if (left_score < 0 && right_score < 0) return 0;
    if (left_score != right_score) {
        return (left_score > right_score) ? -1 : 1;
    }
    return 1;
}

// 对正交/斜前绕障候选角逐一执行严格涉水校验，全部涉水则返回 std::nullopt，绝不回退到未校验角度。
std::optional<double> pick_dry_bypass_angle(const ImageView& water,
                                            Size frame,
                                            Point feet,
                                            double base_angle,
                                            int side,
                                            bool final_wrap_step,
                                            double scale) {
    if (side == 0) return std::nullopt;
    const double s = static_cast<double>(side);
    const double candidates_evade[4] = {
        base_angle + s * 1.35,
        base_angle + s * (std::numbers::pi * 0.5),
        base_angle + s * 1.15,
        base_angle + s * 1.85,
    };
    const double candidates_wrap[4] = {
        base_angle + s * 0.55,
        base_angle + s * 1.10,
        base_angle + s * 1.35,
        base_angle + s * (std::numbers::pi * 0.5),
    };
    if (!final_wrap_step) {
        for (const double ang : candidates_evade) {
            if (!ray_hits_water(water, frame, feet, ang, scale, false)) {
                return ang;
            }
        }
        return std::nullopt;
    }
    for (const double ang : candidates_wrap) {
        if (!ray_hits_water(water, frame, feet, ang, scale, false)) {
            return ang;
        }
    }
    return std::nullopt;
}

std::optional<CornerPoint> water_mask_centroid_720(const ImageView& water_mask,
                                                   Size frame,
                                                   double scale) noexcept {
    if (frame.empty() || scale <= 0.0) {
        return std::nullopt;
    }
    const auto c = common::mask_centroid_norm(water_mask);
    if (!c.valid || c.count < 24) {
        return std::nullopt;
    }
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fx = (c.cx_px + 0.5) * (static_cast<double>(frame.width) / static_cast<double>(water_mask.width()));
    const double fy = (c.cy_px + 0.5) * (static_cast<double>(frame.height) / static_cast<double>(water_mask.height()));
    return CornerPoint{fx * inv_s, fy * inv_s};
}

// 遇前方水缘时的切线/干燥侧平滑微调：优先贴合路线切向，其次向干燥侧逐步偏转避开水缘，绝不直接致命停机。
std::optional<double> pick_tangent_water_avoid_angle(const ImageView& water,
                                                     Size frame,
                                                     Point feet,
                                                     double step_angle,
                                                     double route_heading,
                                                     double scale) {
    if (water.empty()) return std::nullopt;
    if (std::abs(std::remainder(route_heading - step_angle, 2.0 * std::numbers::pi)) >= 0.08 &&
        !ray_hits_water(water, frame, feet, route_heading, scale, false)) {
        return route_heading;
    }
    const int dry_side = select_dry_orthogonal_side(water, frame, feet, step_angle, scale);
    const int sides[2] = {(dry_side != 0) ? dry_side : 1, (dry_side != 0) ? -dry_side : -1};
    static constexpr double kOffsets[5] = {0.35, 0.65, 1.00, 1.35, std::numbers::pi * 0.5};
    for (const int side : sides) {
        for (const double off : kOffsets) {
            const double cand =
                std::remainder(step_angle + static_cast<double>(side) * off, 2.0 * std::numbers::pi);
            if (!ray_hits_water(water, frame, feet, cand, scale, false)) {
                return cand;
            }
        }
    }
    return std::nullopt;
}

// 检查沿 dir_rad 前向半平面（dist ∈ [88, 165]px 且 along >= 12px）是否仍存在连续白线（含 90° 正常弯臂），
// 用于在 same_spot_ping_pong==0 时精确区分「正常 90° 弯角」与「前方树冠/障碍截断」。
bool has_forward_route_continuation(const ImageView& line_mask,
                                    Point origin,
                                    double dir_rad,
                                    double scale) {
    if (line_mask.empty() || line_mask.channels() != 1 || !std::isfinite(scale) || scale <= 0.0) {
        return false;
    }
    const double ux = std::cos(dir_rad);
    const double uy = std::sin(dir_rad);
    const double min_d = 88.0 * scale;
    const double max_d = 165.0 * scale;
    const double min_along = 12.0 * scale;
    const int r = static_cast<int>(std::ceil(max_d));
    const int x0 = std::max(0, origin.x - r);
    const int x1 = std::min(line_mask.width() - 1, origin.x + r);
    const int y0 = std::max(0, origin.y - r);
    const int y1 = std::min(line_mask.height() - 1, origin.y + r);
    const int min_hits = std::max(12, static_cast<int>(std::lround(24.0 * scale * scale)));
    int hits = 0;
    for (int y = y0; y <= y1; ++y) {
        const std::uint8_t* row = line_mask.row(y);
        const double dy = static_cast<double>(y - origin.y);
        for (int x = x0; x <= x1; ++x) {
            if (row[x] == 0) continue;
            const double dx = static_cast<double>(x - origin.x);
            const double along = ux * dx + uy * dy;
            if (along < min_along) continue;
            const double d = std::hypot(dx, dy);
            if (d >= min_d && d <= max_d) {
                if (++hits >= min_hits) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool elapsed(TaskContext& ctx, double deadline) { return ctx.clock->now_s() >= deadline; }

bool water_valid(const RiverSegmentResult& river) {
    return !river.rejected_map_overlay && !river.rejected_coastal_beach &&
           river.river_ratio >= 0.025 && !river.mask_small.empty();
}

int min_inland_water_px(Size frame) {
    if (frame.empty()) return 2500;
    const int adaptive = static_cast<int>(std::lround(0.015 * static_cast<double>(frame.width) * static_cast<double>(frame.height)));
    return std::max(2500, adaptive);
}

bool pond_scene_water_valid(const detail::PondSceneSegment& scene) {
    if (scene.water.mask_small.empty() || scene.size.empty()) return false;
    if (scene.from_onnx) {
        return scene.water_px >= min_inland_water_px(scene.size);
    }
    return water_valid(scene.water);
}

const InlandSegmenterAI* resolve_inland_seg_ai(const TaskContext& ctx,
                                               bool use_onnx,
                                               std::string_view line_model,
                                               bool* used_v4_out,
                                               std::vector<std::string>* diag_warnings,
                                               std::string* active_version_out,
                                               bool* fell_back_out) {
    if (used_v4_out != nullptr) {
        *used_v4_out = false;
    }
    if (active_version_out != nullptr) {
        active_version_out->clear();
    }
    if (fell_back_out != nullptr) {
        *fell_back_out = false;
    }
    if (!use_onnx || ctx.coastal_ai == nullptr || normalize_inland_line_model(line_model) == "cv") {
        return nullptr;
    }
    return ctx.coastal_ai->resolve_inland_segmenter(
        line_model, ctx.resolver, used_v4_out, diag_warnings, active_version_out, fell_back_out);
}

// 统一鱼影置信度到 0~100 百分制（ONNX 与水体检测输出均为 0.0~1.0，兼容测试桩中可能传入的 0~100 分值）。
double fish_score_pct(const FishShadow& fish) noexcept {
    const double s = static_cast<double>(fish.score);
    return (s <= 1.0) ? (s * 100.0) : s;
}

// 统一干岸单岸直通校验：站在砖台边缘时若脚底单像素被水体分割渗色覆盖，
// 或站在凸砖角尖处直线射线擦过 >8px 砖角导致近岸好鱼（<=235px）被误杀，
// 在 feet 周围 ±18px 内寻找干燥且位于白线/路基上的备选起点复验单岸直通性，并返回通过校验的干岸起点；
// 不放宽远鱼与跨陆桥门禁。
std::optional<Point> resolve_dry_bank_single_shore_feet(const ImageView& water,
                                                        const ImageView& route,
                                                        Size scene_size,
                                                        Point feet,
                                                        Point target,
                                                        double scale) {
    if (water.empty()) {
        return feet;
    }
    const double s = std::max(0.25, scale);
    const int dry_r = std::max(6, static_cast<int>(std::lround(18.0 * s)));
    static constexpr std::array<std::pair<int, int>, 8> kDryOffsets = {{
        {0, 1}, {0, -1}, {1, 0}, {-1, 0}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1},
    }};
    Point shore_feet = feet;
    if (mask_at(water, scene_size, shore_feet) && !route.empty()) {
        for (const auto& [ox, oy] : kDryOffsets) {
            const Point cand{feet.x + ox * dry_r, feet.y + oy * dry_r};
            if (cand.x >= 0 && cand.x < scene_size.width && cand.y >= 0 && cand.y < scene_size.height &&
                !mask_at(water, scene_size, cand) && mask_at(route, scene_size, cand)) {
                shore_feet = cand;
                break;
            }
        }
    }
    if (detail::pond_has_single_shore(water, scene_size, shore_feet, target, scale)) {
        return shore_feet;
    }
    if (distance(feet, target) <= 235.0 * s && !route.empty()) {
        const int half_r = std::max(3, dry_r / 2);
        for (const int rad : {half_r, dry_r}) {
            for (const auto& [ox, oy] : kDryOffsets) {
                const Point cand{feet.x + ox * rad, feet.y + oy * rad};
                if (cand.x < 0 || cand.x >= scene_size.width || cand.y < 0 || cand.y >= scene_size.height) {
                    continue;
                }
                if (cand.x == shore_feet.x && cand.y == shore_feet.y) continue;
                if (!mask_at(water, scene_size, cand) && mask_at(route, scene_size, cand) &&
                    detail::pond_has_single_shore(water, scene_size, cand, target, scale)) {
                    return cand;
                }
            }
        }
    }
    return std::nullopt;
}

bool pond_has_single_shore_from_dry_bank(const ImageView& water,
                                         const ImageView& route,
                                         Size scene_size,
                                         Point feet,
                                         Point target,
                                         double scale) {
    return !water.empty() &&
           resolve_dry_bank_single_shore_feet(water, route, scene_size, feet, target, scale).has_value();
}

bool is_safe_target(const detail::PondSceneSegment& scene,
                    const CoordMapper& mapper,
                    Point feet,
                    Point target,
                    const ImageView& route,
                    double cast_dist_hysteresis_720,
                    const PondNavProfile* nav_profile,
                    double min_cast_dist_floor_720) {
    constexpr Rect kBody720 = {-30, -50, 60, 61};
    const double scale = mapper.scale();
    const int bx = target.x - feet.x;
    const int by = target.y - feet.y;
    if (bx >= kBody720.x * scale && bx < kBody720.right() * scale &&
        by >= kBody720.y * scale && by < kBody720.bottom() * scale) {
        return false;
    }
    const auto water = scene.water.mask_small.view();
    // 白线/路基排斥严格绕开 water_mask，绝不因水面白色瞄准圈或白波误遮水中鱼影。
    const bool blocked_by_road = mask_at(route, scene.size, target) && !mask_at(water, scene.size, target);
    const double base_cast_dist = std::max(
        (nav_profile != nullptr) ? nav_profile->cast_distance_720 : kCastDistance720,
        min_cast_dist_floor_720);
    const double max_cast_dist_720 = base_cast_dist + std::max(0.0, cast_dist_hysteresis_720);
    if (!pond_scene_water_valid(scene) || !mask_at(scene.hud_valid.view(), scene.size, target) ||
        blocked_by_road) {
        return false;
    }
    if (distance(feet, target) > max_cast_dist_720 * scale) {
        return false;
    }
    return pond_has_single_shore_from_dry_bank(water, route, scene.size, feet, target, scale);
}

std::vector<FishShadow> filter_pond_raw_fish_boxes(TaskContext& ctx,
                                                   const PondFishingConfig& cfg,
                                                   const ImageView& frame,
                                                   const detail::PondSceneSegment& scene,
                                                   Point feet,
                                                   const ImageView& route,
                                                   const std::vector<FishDetBox>& raw_boxes) {
    if (!pond_scene_water_valid(scene) || raw_boxes.empty() || frame.empty() || ctx.mapper == nullptr) {
        return {};
    }
    auto candidates = filter_onnx_fish_boxes(
        frame, *ctx.mapper, raw_boxes, scene.water.mask_small.view(), {}, std::nullopt,
        cfg.fishing.target_quality, /*min_y_720=*/55.0, /*max_y_720=*/720.0,
        /*water_tol_px_720=*/28.0, /*strict_water_inside=*/false, /*bazaar_layout=*/false,
        /*player_y_720=*/410.0, {}, /*pond_circular_joystick=*/true);
    if (!route.empty() && route.channels() == 1) {
        std::erase_if(candidates, [&](const FishShadow& fish) {
            return mask_at(route, scene.size, center(fish)) &&
                   !mask_at(scene.water.mask_small.view(), scene.size, center(fish));
        });
    }
    sort_inland_fish_shadows(candidates, feet, cfg.fishing.target_quality, std::max(0.25, ctx.mapper->scale()));
    const auto pond_prof = load_fishing_tuning_profile(ctx.resolver);
    const PondNavProfile* nav_p = &pond_prof->pond_nav;
    const double wl_dist_floor_720 =
        (cfg.route_material == "white_line")
            ? std::max(cfg.tuning.wl_max_fish_dist_720, pond_prof->pond_tuning.wl_max_fish_dist_720)
            : 0.0;
    const std::size_t before_safe_n = candidates.size();
    const FishShadow first_before_safe = before_safe_n > 0 ? candidates.front() : FishShadow{};
    std::erase_if(candidates, [&](const FishShadow& fish) {
        return !is_safe_target(scene, *ctx.mapper, feet, center(fish), route, 0.0, nav_p, wl_dist_floor_720);
    });
    if (before_safe_n > 0 && candidates.empty()) {
        const Point p0 = center(first_before_safe);
        PETIT_DBG_LOG(ctx, "[POND_DIAG][SAFE_DROP] filter_raw=" + std::to_string(before_safe_n) +
                               "->0 sample=(" + std::to_string(p0.x) + "," + std::to_string(p0.y) +
                               " sc=" + std::to_string(static_cast<int>(std::lround(fish_score_pct(first_before_safe)))) +
                               ") feet=(" + std::to_string(feet.x) + "," + std::to_string(feet.y) + ")");
    }
    return candidates;
}

std::vector<FishShadow> pond_fish(TaskContext& ctx,
                                  const PondFishingConfig& cfg,
                                  const ImageView& frame,
                                  const detail::PondSceneSegment& scene,
                                  Point feet,
                                  const ImageView& route,
                                  bool confirming,
                                  bool live_aiming) {
    if (!pond_scene_water_valid(scene)) return {};
    const FishDetectorOnnx* fish_ai =
        cfg.fishing.use_onnx && ctx.coastal_ai && ctx.coastal_ai->fish.ready()
            ? &ctx.coastal_ai->fish
            : nullptr;
    InlandPondFishDetectOptions popts{};
    popts.use_onnx = cfg.fishing.use_onnx;
    popts.target_quality = cfg.fishing.target_quality;
    if (confirming) {
        popts.conf_fish = 0.20;
        popts.conf_gold = 0.22;
    } else if (cfg.route_material == "white_line") {
        // 白线鱼塘斜角/游动鱼影常落在 0.24~0.34 置信区间，放宽首检阈值避免漏检近岸真鱼。
        popts.conf_fish = 0.24;
        popts.conf_gold = 0.25;
    }
    popts.max_y_720 = 720.0;
    popts.water_tol_px_720 = 28.0;
    popts.dedup_dist_px_720 = 38.0;
    popts.budget_is_single_core = (ctx.coastal_ai != nullptr && !ctx.coastal_ai->allow_parallel());
    popts.confirming = confirming;
    popts.route_exclusion_mask = route;

    const double cast_hyst_720 = confirming ? 25.0 : 0.0;
    auto candidates = detect_inland_pond_fish_shadows(
        frame, *ctx.mapper, scene.water, fish_ai, ctx.fish_detector, popts);
    if (live_aiming) {
        // 长按抛竿后游戏镜头会向水域平移缩放，开竿前记录的 feet/route_mask 已偏移；
        // 实时瞄准期间仅用当前帧新鲜水面与 HUD 有效区过滤，避免误把镜头平移后的真实鱼影全部清零。
        std::erase_if(candidates, [&](const FishShadow& fish) {
            return !mask_at(scene.hud_valid.view(), scene.size, center(fish));
        });
    } else {
        const auto pond_prof = load_fishing_tuning_profile(ctx.resolver);
        const PondNavProfile* nav_p = &pond_prof->pond_nav;
        const double wl_dist_floor_720 =
            (cfg.route_material == "white_line")
                ? std::max(cfg.tuning.wl_max_fish_dist_720, pond_prof->pond_tuning.wl_max_fish_dist_720)
                : 0.0;
        const std::size_t before_safe_n = candidates.size();
        const FishShadow first_before_safe = before_safe_n > 0 ? candidates.front() : FishShadow{};
        std::erase_if(candidates, [&](const FishShadow& fish) {
            return !is_safe_target(scene, *ctx.mapper, feet, center(fish), route, cast_hyst_720, nav_p, wl_dist_floor_720);
        });
        if (!confirming && before_safe_n > 0 && candidates.empty()) {
            const Point p0 = center(first_before_safe);
            PETIT_DBG_LOG(ctx, "[POND_DIAG][SAFE_DROP] pond_fish=" + std::to_string(before_safe_n) +
                                   "->0 sample=(" + std::to_string(p0.x) + "," + std::to_string(p0.y) +
                                   " sc=" + std::to_string(static_cast<int>(std::lround(fish_score_pct(first_before_safe)))) +
                                   ") feet=(" + std::to_string(feet.x) + "," + std::to_string(feet.y) + ")");
        }
    }
    return candidates;
}

// 巡航期间高频水体掩膜鱼影监测（纯水体背景差分 + 暗/金鱼连通域，~5-15ms/帧，无 ONNX 阻塞）。
std::vector<FishShadow> pond_fish_fast_water(TaskContext& ctx,
                                             const PondFishingConfig& cfg,
                                             const ImageView& frame,
                                             const detail::PondSceneSegment& scene,
                                             Point feet,
                                             const ImageView& route) {
    if (!pond_scene_water_valid(scene)) return {};
    InlandPondFishDetectOptions popts{};
    popts.use_onnx = false;
    popts.fast_water_only = true;
    popts.target_quality = cfg.fishing.target_quality;
    popts.max_y_720 = 720.0;
    popts.water_tol_px_720 = 28.0;
    popts.dedup_dist_px_720 = 38.0;
    popts.route_exclusion_mask = route;

    auto candidates = detect_inland_pond_fish_shadows(
        frame, *ctx.mapper, scene.water, nullptr, nullptr, popts);
    const auto pond_prof = load_fishing_tuning_profile(ctx.resolver);
    const PondNavProfile* nav_p = &pond_prof->pond_nav;
    const double wl_dist_floor_720 =
        (cfg.route_material == "white_line")
            ? std::max(cfg.tuning.wl_max_fish_dist_720, pond_prof->pond_tuning.wl_max_fish_dist_720)
            : 0.0;
    std::erase_if(candidates, [&](const FishShadow& fish) {
        return !is_safe_target(scene, *ctx.mapper, feet, center(fish), route, 0.0, nav_p, wl_dist_floor_720);
    });
    return candidates;
}

bool heading_preserves_water_side(const ImageView& water,
                                  Size frame,
                                  Point feet,
                                  double cand_heading,
                                  int locked_water_side,
                                  double scale) {
    if (locked_water_side == 0 || water.empty() || frame.empty()) return true;
    const int dry_side = select_dry_orthogonal_side(water, frame, feet, cand_heading, scale);
    if (dry_side == 0) return true;
    return (-dry_side) == locked_water_side;
}

std::optional<FishShadow> match_pond_fish_for_confirm(const FishShadow& target,
                                                      const std::vector<FishShadow>& candidates,
                                                      double radius,
                                                      std::string_view target_quality) {
    if (auto exact = match_pond_fish_impl(target, candidates, radius, /*require_exact_quality=*/true);
        exact.has_value()) {
        return exact;
    }
    if (target_quality != "all" && !(is_gold_priority_quality(target_quality) && !is_gold_only_quality(target_quality))) {
        return std::nullopt;
    }
    return match_pond_fish_impl(target, candidates, radius, /*require_exact_quality=*/false);
}

// 落水后的真实浮漂：优先纯 CV 4 边围水 + 白帽校验；夕阳/夜间未检出时，若 6 类 bpp_fishing_v5 就绪则用 bobber (class 3) 兜底。
std::vector<Point> pond_floats(const ImageView& frame,
                               const detail::PondSceneSegment& scene,
                               const CoordMapper& mapper,
                               Point feet,
                               Point landing,
                               const PondNavProfile* nav_profile,
                               const FishDetectorOnnx* fish_ai) {
    if (!pond_scene_water_valid(scene)) return {};
    const double scale = mapper.scale();
    const double max_dist = std::max(4.0, 31.0 * scale);
    auto hits = detail::find_inland_red_white_bobber(
        frame, scene.water.mask_small.view(), mapper, feet, landing, /*search_radius_720=*/36.0, nav_profile);
    std::erase_if(hits, [&](Point p) {
        return distance(p, landing) > max_dist || !is_safe_target(scene, mapper, feet, p, {}, 0.0, nav_profile);
    });
    if (hits.empty() && fish_ai != nullptr && fish_ai->ready() && fish_ai->is_multiclass_6()) {
        const auto all = fish_ai->detect_all_classes(
            frame, /*conf_fish=*/2.0, /*conf_gold=*/2.0, /*conf_bobber=*/0.35, /*conf_aim_ring=*/2.0, 0.45);
        for (const auto& b : all.bobbers) {
            const Point pt{static_cast<int>(std::lround(0.5 * (b.x1 + b.x2))),
                           static_cast<int>(std::lround(0.5 * (b.y1 + b.y2)))};
            if (distance(pt, landing) <= max_dist &&
                is_safe_target(scene, mapper, feet, pt, {}, 0.0, nav_profile)) {
                hits.push_back(pt);
            }
        }
    }
    return hits;
}

bool frame_geometry_ok(const TaskContext& ctx, const ImageView& frame, Size size, Rect safe) {
    return !frame.empty() && frame.channels() >= 3 && frame.width() == size.width &&
           frame.height() == size.height && ctx.mapper->frame_width() == size.width &&
           ctx.mapper->frame_height() == size.height && ctx.mapper->safe_rect() == safe;
}

GeometryCheckedFrames::GeometryCheckedFrames(TaskContext& ctx, Size geometry, Rect safe, double deadline)
    : ctx_(ctx),
      original_(*ctx.frames),
      geometry_(geometry),
      safe_(safe),
      deadline_(deadline),
      original_stop_(ctx.is_stopping) {
    ctx_.is_stopping = [this] {
        const bool requested_stop = externally_stopped();
        if (!requested_stop &&
            (ctx_.mapper->frame_width() != geometry_.width ||
             ctx_.mapper->frame_height() != geometry_.height ||
             ctx_.mapper->safe_rect() != safe_)) {
            failed_ = true;
        }
        return failed_ || requested_stop || elapsed(ctx_, deadline_);
    };
    ctx_.frames = this;
}

GeometryCheckedFrames::~GeometryCheckedFrames() {
    ctx_.frames = &original_;
    ctx_.is_stopping = std::move(original_stop_);
}

bool GeometryCheckedFrames::externally_stopped() const {
    return (ctx_.touch && ctx_.touch->is_stopped()) || (original_stop_ && original_stop_());
}

Result<Image> GeometryCheckedFrames::capture() {
    if (ctx_.should_stop()) return Result<Image>::failure("stopped");
    auto result = original_.capture();
    if (!result.ok() || !frame_geometry_ok(ctx_, result.value.view(), geometry_, safe_)) {
        if (!externally_stopped()) failed_ = true;
        return Result<Image>::failure("pond_capture_unverified");
    }
    if (ctx_.should_stop()) return Result<Image>::failure("stopped");
    return result;
}

} // namespace pond_internal

detail::PondSceneSegment detail::segment_pond_scene(const ImageView& frame,
                                                    const CoordMapper& mapper,
                                                    const InlandSegmenterAI* inland_seg,
                                                    bool allow_onnx) {
    InlandWaterSceneSegment shared = segment_inland_water_scene(frame, &mapper, inland_seg, allow_onnx);
    PondSceneSegment out{};
    out.white_line_mask = std::move(shared.white_line_mask);
    out.soil_mask = std::move(shared.soil_mask);
    out.water = std::move(shared.water);
    out.hud_valid = std::move(shared.hud_valid);
    out.size = shared.size;
    out.from_onnx = shared.from_onnx;
    out.water_px = shared.water_px;
    out.soil_px = shared.soil_px;
    if (!out.water.mask_small.empty() && out.water_px > 0) {
        const int removed = filter_decorative_tiled_water_mask(frame, out.water.mask_small, out.water_px);
        if (removed > 0) {
            const double full_area =
                std::max(1.0, static_cast<double>(frame.width()) * static_cast<double>(frame.height()));
            out.water.river_ratio = std::clamp(static_cast<double>(out.water_px) / full_area, 0.0, 1.0);
        }
    }
    return out;
}

bool detail::active_pond_float(TaskContext& ctx, const ImageView& frame, Point expected) {
    if (!ctx.mapper || frame.empty() || frame.channels() < 3 ||
        frame.width() != ctx.mapper->frame_width() || frame.height() != ctx.mapper->frame_height()) {
        return false;
    }
    const auto scene = segment_pond_scene(frame, *ctx.mapper, pond_internal::resolve_inland_seg_ai(ctx, true), true);
    const auto pond_prof = load_fishing_tuning_profile(ctx.resolver);
    const auto candidates = pond_internal::pond_floats(
        frame, scene, *ctx.mapper, route_feet(*ctx.mapper), expected, &pond_prof->pond_nav);
    return candidates.size() == 1 && pond_internal::distance(candidates.front(), expected) <= 10.0 * ctx.mapper->scale();
}

bool detail::pond_has_single_shore(const ImageView& water,
                                   Size frame,
                                   Point feet,
                                   Point target,
                                   double scale) {
    if (!std::isfinite(scale) || scale <= 0.0 || frame.empty() ||
        feet.x < 0 || feet.x >= frame.width || feet.y < 0 || feet.y >= frame.height ||
        !pond_internal::wet_center(water, frame, target, scale) || pond_internal::mask_at(water, frame, feet)) {
        return false;
    }
    const double len = pond_internal::distance(feet, target);
    if (!std::isfinite(len) || len > frame.width + static_cast<double>(frame.height)) return false;
    const int samples = std::max(32, static_cast<int>(std::ceil(len)));
    const double step_px_720 = (len / static_cast<double>(samples)) / scale;
    // 允许水面内部 <= 8px (720p) 的波纹/邻近鱼影掩膜微孔，但仍严格拦截真正的跨陆桥/半岛隔断。
    const int max_dry_pinhole_samples = std::max(1, static_cast<int>(std::floor(8.0 / std::max(0.25, step_px_720))));
    bool wet = false;
    int dry_after_wet = 0;
    for (int i = 1; i <= samples; ++i) {
        const double f = static_cast<double>(i) / samples;
        const Point p{static_cast<int>(std::lround(feet.x + f * (target.x - feet.x))),
                      static_cast<int>(std::lround(feet.y + f * (target.y - feet.y)))};
        if (pond_internal::mask_at(water, frame, p)) {
            dry_after_wet = 0;
            if (!wet) {
                // 半岛隔离判据：首段入水前脚下连续陆地跨度 > 180px (720p) 说明对面是隔半岛另一鱼塘，拒抛。
                const double land_span_px_720 = pond_internal::distance(feet, p) / scale;
                if (land_span_px_720 > 180.0) {
                    return false;
                }
                wet = true;
            }
        } else if (wet) {
            if (++dry_after_wet > max_dry_pinhole_samples) {
                return false;
            }
        }
    }
    return wet;
}

std::optional<double> detail::infer_pond_cancel_hint(const ImageView& water_mask,
                                                     Size frame,
                                                     Point feet,
                                                     std::optional<Point> target) {
    if (water_mask.empty() || water_mask.channels() != 1 || frame.empty()) {
        return std::nullopt;
    }
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    double sum_x = 0.0;
    double sum_y = 0.0;
    int count = 0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0) {
                sum_x += static_cast<double>(x) + 0.5;
                sum_y += static_cast<double>(y) + 0.5;
                ++count;
            }
        }
    }
    if (count < 20) {
        return std::nullopt;
    }
    const double cx = (sum_x / static_cast<double>(count)) * static_cast<double>(frame.width) / static_cast<double>(mw);
    const double cy = (sum_y / static_cast<double>(count)) * static_cast<double>(frame.height) / static_cast<double>(mh);
    double vx = cx - static_cast<double>(feet.x);
    double vy = cy - static_cast<double>(feet.y);
    if (target.has_value()) {
        // 结合水域质心与原目标方位，偏向岸边水线方向。
        const double tx = static_cast<double>(target->x - feet.x);
        const double ty = static_cast<double>(target->y - feet.y);
        const double tn = std::hypot(tx, ty);
        const double wn = std::hypot(vx, vy);
        if (tn > 1e-3 && wn > 1e-3) {
            vx = 0.65 * (vx / wn) + 0.35 * (tx / tn);
            vy = 0.65 * (vy / wn) + 0.35 * (ty / tn);
        }
    }
    if (std::hypot(vx, vy) < 1e-3) {
        return std::nullopt;
    }
    return std::atan2(vy, vx);
}

std::optional<FishShadow> detail::match_pond_fish(const FishShadow& target,
                                                  const std::vector<FishShadow>& candidates,
                                                  double radius) {
    return pond_internal::match_pond_fish_impl(target, candidates, radius, /*require_exact_quality=*/true);
}

detail::PondShoreApproach detail::choose_pond_shore_approach(Point feet, Point fish, double scale) noexcept {
    PondShoreApproach out{};
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double dx = static_cast<double>(fish.x - feet.x) * inv_s;
    const double dy = static_cast<double>(fish.y - feet.y) * inv_s;

    if (dx < -65.0) {
        out.left = true;
    } else if (dx > 65.0) {
        out.right = true;
    }
    const bool has_lateral = out.left || out.right;
    if (dy < -125.0) {
        // 对齐 #578：横向靠岸即可够到时禁止提前前移，防止底部/侧方邻近鱼影移出视野。
        if (!has_lateral || (dy < -165.0 && std::abs(dy) > std::abs(dx) * 0.75)) {
            out.forward = true;
        }
    } else if (dy > 105.0) {
        out.backward = true;
    }
    if (!out.left && !out.right && !out.forward && !out.backward) {
        if (std::abs(dx) >= std::abs(dy)) {
            if (dx < 0.0) {
                out.left = true;
            } else {
                out.right = true;
            }
        } else {
            if (dy < 0.0) {
                out.forward = true;
            } else {
                out.backward = true;
            }
        }
    }

    const double vx = (out.right ? 1.0 : 0.0) - (out.left ? 1.0 : 0.0);
    const double vy = (out.backward ? 1.0 : 0.0) - (out.forward ? 1.0 : 0.0);
    out.move_angle = std::atan2(vy, vx);
    return out;
}

double detail::PondPivotLockState::resolve_yaw_dx(double bearing_deg, double raw_yaw_dx) noexcept {
    if (lock_sign == 0) {
        lock_sign = (bearing_deg >= 0.0) ? 1 : -1;
        lock_ticks = 0;
        cum_dx = 0.0;
    }
    ++lock_ticks;
    double yaw_dx = raw_yaw_dx;
    if (yaw_dx * static_cast<double>(lock_sign) < 0.0) {
        // 对齐 #578：仅在真实 ~80-90° 对称水平线翻转且预算内（_pivot_cum_dx < 700, ticks <= 5）保持单调防震荡；
        // 一旦进入 Z 字弯（L->R）或 90° 略过冲（|bearing| < 75°），立即解锁换向，绝不强行旋转 180°！
        if (std::abs(bearing_deg) >= 75.0 && cum_dx < 700.0 && lock_ticks <= 5) {
            yaw_dx = static_cast<double>(lock_sign) * std::max(160.0, std::abs(yaw_dx));
        } else {
            lock_sign = (bearing_deg >= 0.0) ? 1 : -1;
            lock_ticks = 1;
            cum_dx = 0.0;
        }
    }
    cum_dx += std::abs(yaw_dx);
    if (lock_ticks >= 6 || cum_dx >= 900.0) {
        reset();
    }
    return yaw_dx;
}

bool detail::is_blurred_rod_occluded(IHudProbe& hud, const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty()) {
        return false;
    }
    // 移动端半透明/模糊遮罩（月卡/季卡/跳过引导）下主工具栏弱可见（is_idle_hud==true）但钓竿图标消失（!is_rod_equipped）。
    return hud.is_idle_hud(frame, mapper) && !hud.is_rod_equipped(frame, mapper);
}

} // namespace petit
