#include "petit/cast_adaptive_v2.hpp"
#include "petit/pond.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <sstream>

#include "petit/dialogue_detector.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/json_lite.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/network_recovery.hpp"
#include "petit/paving.hpp"
#include "petit/pond_recheck_guard.hpp"
#include "petit/route_metrics.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "pond_cast_audit.hpp"
#include "pond_cast_gate.hpp"
#include "pond_inner_bank.hpp"
#include "pond_patrol_guard.hpp"
#include "pond_stall_watchdog.hpp"
#include "pond_water_edge.hpp"
#include "task_internal.hpp"
#include "water_mask_common.hpp"

namespace petit {
namespace {

constexpr int kMaxLostFrames = 3;
// 抛竿/退岸偏离路线时的有界回线步数上限、弯角脱线重获独立上限与防 180° 折返震荡夹角阈值（约 135°）。
constexpr int kMaxGuideBackSteps = 6;
constexpr int kMaxOfftrackReacquireSteps = 6;
constexpr double kGuideBackMaxReversalRad = 2.35;
// 对齐上游 missing_ticks <= 6：树冠遮挡期前向防落水短惯性滑步上限，避免单帧遮挡立刻反向回线。
constexpr int kMaxCanopyInertiaTicks = 6;
// 停滞自愈（P0-3）：先原位 reseat 重按左摇杆，再向无水侧执行有界正交绕障微步。
constexpr int kMaxPondObstacleBypassSteps = 3;
// 低纹理水面/土路 VO 返回 Unknown 时允许按路线连续跟进兜底的有界上限 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;
// 鱼塘抛竿落水浮漂确认：仅跳过 0.08s 抬指瞬态后立即以 30Hz 并发监视按钮黄波早咬，
// 同时保持 0.25s..1.75s 窗口内最多 10×0.14s 浮漂双帧确认（连续 3 次未确认才停机 [H-04]）。
constexpr double kFloatPreSettleS = 0.08;
constexpr double kFloatDetectStartS = 0.25;
constexpr double kFloatConfirmWindowS = 1.75;
constexpr int kFloatConfirmPolls = 10;
constexpr double kFloatConfirmPollIntervalS = 0.14;
constexpr int kMaxConsecutiveFloatUnverified = 3;
// 鱼塘岸边常隔红砖+草埂，720p 下近岸鱼影距脚底多在 180~255px；260px 兼顾可抛竿距离与隔半岛防误抛（pond_has_single_shore 限制陆地跨度 <= 180px）。
constexpr double kCastDistance720 = 360.0;
constexpr double kLockRadius720 = 42.0;
constexpr double kHeadingForward = -VirtualJoystick::kPi / 2.0;
// #507 鱼塘直道可选疾跑闭环参数（对齐移动端多指契约：先左指外圈满推驻留，再副指 contact 2 点按，同代次暗点有上限）。
constexpr double kPondSprintFullHoldSettleS = 0.055;
constexpr double kPondSprintTapDebounceS = 1.5;
constexpr double kPondSprintStepDurS = 0.18;
constexpr double kPondBendCruiseStepDurS = 0.12;
// 移动端一格宽窄路急弯/回线微步切片（80ms）：补偿移动端无右键视角转正导致的斜推冲出路面问题。
constexpr double kPondSharpBendCruiseStepDurS = 0.08;
constexpr int kPondSprintMaxDarkTapsPerGen = 2;

struct PondSprintState {
    std::uint64_t last_hold_gen = 0;
    double last_tap_s = -1e9;
    int same_gen_dark_taps = 0;
    bool last_visual_sprinting = false;
};

Point center(const FishShadow& fish) { return {fish.cx, fish.cy}; }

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
                    bool include_far_probe = false) {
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

std::optional<PondCornerPoint> water_mask_centroid_720(const ImageView& water_mask,
                                                       Size frame,
                                                       double scale) noexcept {
    if (water_mask.empty() || water_mask.channels() != 1 || frame.empty() || scale <= 0.0) {
        return std::nullopt;
    }
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    double sx = 0.0;
    double sy = 0.0;
    int cnt = 0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0) {
                sx += static_cast<double>(x) + 0.5;
                sy += static_cast<double>(y) + 0.5;
                ++cnt;
            }
        }
    }
    if (cnt < 24) {
        return std::nullopt;
    }
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fx = (sx / static_cast<double>(cnt)) * (static_cast<double>(frame.width) / static_cast<double>(mw));
    const double fy = (sy / static_cast<double>(cnt)) * (static_cast<double>(frame.height) / static_cast<double>(mh));
    return PondCornerPoint{fx * inv_s, fy * inv_s};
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

bool parse_sun_hours_hhmm(std::string_view text, int& out_sunrise, int& out_sunset) {
    auto minutes = [&](std::size_t i) -> int {
        auto digit = [&](std::size_t k) {
            return i + k < text.size() && text[i + k] >= '0' && text[i + k] <= '9';
        };
        if (!digit(0) || !digit(1) || i + 2 >= text.size() || text[i + 2] != ':' ||
            !digit(3) || !digit(4)) {
            return -1;
        }
        const int h = 10 * (text[i] - '0') + (text[i + 1] - '0');
        const int m = 10 * (text[i + 3] - '0') + (text[i + 4] - '0');
        return (h < 24 && m < 60) ? (60 * h + m) : -1;
    };
    if (text.size() != 11 || text[5] != '-') return false;
    const int rise = minutes(0);
    const int set = minutes(6);
    if (rise < 0 || set < 0 || rise == set) return false;
    out_sunrise = rise;
    out_sunset = set;
    return true;
}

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
                                               std::string_view line_model = "v7",
                                               bool* used_v4_out = nullptr,
                                               std::vector<std::string>* diag_warnings = nullptr,
                                               std::string* active_version_out = nullptr,
                                               bool* fell_back_out = nullptr) {
    if (used_v4_out != nullptr) {
        *used_v4_out = false;
    }
    if (active_version_out != nullptr) {
        active_version_out->clear();
    }
    if (fell_back_out != nullptr) {
        *fell_back_out = false;
    }
    if (!use_onnx || ctx.coastal_ai == nullptr) {
        return nullptr;
    }
    return ctx.coastal_ai->resolve_inland_segmenter(
        line_model, ctx.resolver, used_v4_out, diag_warnings, active_version_out, fell_back_out);
}

// 统一鱼影置信度到 0~100 百分制（ONNX 与水体检测输出均为 0.0~1.0，兼容测试桩中可能传入的 0~100 分值）。
double fish_score_pct(const FishShadow& fish) {
    const double s = static_cast<double>(fish.score);
    return (s <= 1.0) ? (s * 100.0) : s;
}

bool is_safe_target(const detail::PondSceneSegment& scene,
                    const CoordMapper& mapper,
                    Point feet,
                    Point target,
                    const ImageView& route = {},
                    double cast_dist_hysteresis_720 = 0.0) {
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
    const double max_cast_dist_720 = kCastDistance720 + std::max(0.0, cast_dist_hysteresis_720);
    // 站在砖台边缘时若脚底单像素被水体分割渗色覆盖，而在 ±18px 邻域内存在干燥砖面/白线，
    // 将单岸射线起点微移到最近干燥砖点，避免整帧所有真实鱼影被 pond_has_single_shore 误杀。
    Point shore_feet = feet;
    if (mask_at(water, scene.size, shore_feet) && !route.empty()) {
        const int r = std::max(6, static_cast<int>(std::lround(18.0 * std::max(0.25, scale))));
        static constexpr std::array<std::pair<int, int>, 8> kDryOffsets = {{
            {0, 1}, {0, -1}, {1, 0}, {-1, 0}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1},
        }};
        for (const auto& [ox, oy] : kDryOffsets) {
            const Point cand{feet.x + ox * r, feet.y + oy * r};
            if (cand.x >= 0 && cand.x < scene.size.width && cand.y >= 0 && cand.y < scene.size.height &&
                !mask_at(water, scene.size, cand) && mask_at(route, scene.size, cand)) {
                shore_feet = cand;
                break;
            }
        }
    }
    return pond_scene_water_valid(scene) && mask_at(scene.hud_valid.view(), scene.size, target) &&
           !blocked_by_road &&
           distance(feet, target) <= max_cast_dist_720 * scale &&
           detail::pond_has_single_shore(water, scene.size, shore_feet, target, scale);
}

std::vector<FishShadow> pond_fish_fast_water(TaskContext& ctx,
                                             const PondFishingConfig& cfg,
                                             const ImageView& frame,
                                             const detail::PondSceneSegment& scene,
                                             Point feet,
                                             const ImageView& route = {});

std::vector<FishShadow> pond_fish(TaskContext& ctx,
                                  const PondFishingConfig& cfg,
                                  const ImageView& frame,
                                  const detail::PondSceneSegment& scene,
                                  Point feet,
                                  const ImageView& route = {},
                                  bool confirming = false,
                                  bool live_aiming = false) {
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
        std::erase_if(candidates, [&](const FishShadow& fish) {
            return !is_safe_target(scene, *ctx.mapper, feet, center(fish), route, cast_hyst_720);
        });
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
    std::erase_if(candidates, [&](const FishShadow& fish) {
        return !is_safe_target(scene, *ctx.mapper, feet, center(fish), route, 0.0);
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

// 复核态匹配封装：先走严格同品质 detail::match_pond_fish；若目标策略为 all/gold_priority 且因 1-2px
// 框抖动导致 Small/Medium/Large 跨档，则允许同 is_gold 跨尺寸兜底并保持 0.25*radius 歧义安全边际。
std::optional<FishShadow> match_pond_fish_for_confirm(const FishShadow& target,
                                                      const std::vector<FishShadow>& candidates,
                                                      double radius,
                                                      std::string_view target_quality) {
    if (auto exact = detail::match_pond_fish(target, candidates, radius); exact.has_value()) {
        return exact;
    }
    if (!std::isfinite(radius) || radius <= 0.0) return std::nullopt;
    if (target_quality != "all" && target_quality != "gold_priority") {
        return std::nullopt;
    }
    const FishShadow* best = nullptr;
    double nearest = std::numeric_limits<double>::infinity();
    double second = nearest;
    for (const auto& f : candidates) {
        if (f.is_gold != target.is_gold) continue;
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

// 落水后的真实浮漂：委托 4 边围水 + 白帽联合校验 find_inland_red_white_bobber 并按落点半径收紧。
std::vector<Point> pond_floats(const ImageView& frame,
                               const detail::PondSceneSegment& scene,
                               const CoordMapper& mapper,
                               Point feet,
                               Point landing) {
    if (!pond_scene_water_valid(scene)) return {};
    const double scale = mapper.scale();
    const double max_dist = std::max(4.0, 31.0 * scale);
    auto hits = detail::find_inland_red_white_bobber(
        frame, scene.water.mask_small.view(), mapper, feet, landing, /*search_radius_720=*/36.0);
    std::erase_if(hits, [&](Point p) {
        return distance(p, landing) > max_dist || !is_safe_target(scene, mapper, feet, p);
    });
    return hits;
}

bool frame_geometry_ok(const TaskContext& ctx, const ImageView& frame, Size size, Rect safe) {
    return !frame.empty() && frame.channels() >= 3 && frame.width() == size.width &&
           frame.height() == size.height && ctx.mapper->frame_width() == size.width &&
           ctx.mapper->frame_height() == size.height && ctx.mapper->safe_rect() == safe;
}

// 共享瞄准/收线辅助期间锁存几何尺寸，分辨率或安全区漂移时立即阻断后续触控。
class GeometryCheckedFrames final : public IFrameSource {
public:
    GeometryCheckedFrames(TaskContext& ctx, Size geometry, Rect safe, double deadline)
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
    ~GeometryCheckedFrames() override {
        ctx_.frames = &original_;
        ctx_.is_stopping = std::move(original_stop_);
    }

    bool externally_stopped() const {
        return (ctx_.touch && ctx_.touch->is_stopped()) || (original_stop_ && original_stop_());
    }
    bool failed() const { return failed_; }
    Result<Image> capture() override {
        if (ctx_.should_stop()) return Result<Image>::failure("stopped");
        auto result = original_.capture();
        if (!result.ok() || !frame_geometry_ok(ctx_, result.value.view(), geometry_, safe_)) {
            if (!externally_stopped()) failed_ = true;
            return Result<Image>::failure("pond_capture_unverified");
        }
        if (ctx_.should_stop()) return Result<Image>::failure("stopped");
        return result;
    }

private:
    TaskContext& ctx_;
    IFrameSource& original_;
    Size geometry_;
    Rect safe_;
    double deadline_;
    std::function<bool()> original_stop_;
    bool failed_ = false;
};

} // namespace

int detail::filter_decorative_tiled_water_mask(const ImageView& frame,
                                               Image& water_mask_small,
                                               int& water_px) {
    if (frame.empty() || frame.channels() < 3 ||
        water_mask_small.empty() || water_mask_small.channels() != 1) {
        return 0;
    }
    const int sw = water_mask_small.width();
    const int sh = water_mask_small.height();
    const int fw = frame.width();
    const int fh = frame.height();
    if (sw <= 0 || sh <= 0 || fw <= 0 || fh <= 0) return 0;

    const int n = sw * sh;
    std::vector<int> labels(static_cast<std::size_t>(n), 0);
    struct CompStats {
        int area = 0;
        int pale_tile = 0;
        int glow_dot = 0;
        int grid_step = 0;
        bool reject = false;
        bool strong_reject = false;
    };
    std::vector<CompStats> comps;
    comps.emplace_back(); // 1-based label

    const int edge_step = std::max(4, static_cast<int>(std::lround(6.0 * static_cast<double>(fw) / 1024.0)));
    std::vector<int> q;
    q.reserve(1024);

    auto luma_at = [&](int x, int y) -> int {
        const std::uint8_t* p = frame.ptr(x, y);
        return (static_cast<int>(p[0]) * 29 + static_cast<int>(p[1]) * 150 + static_cast<int>(p[2]) * 77) >> 8;
    };

    int total_water_small = 0;
    for (int sy = 0; sy < sh; ++sy) {
        const std::uint8_t* mrow = water_mask_small.ptr(0, sy);
        for (int sx = 0; sx < sw; ++sx) {
            const int idx = sy * sw + sx;
            if (mrow[sx] == 0 || labels[static_cast<std::size_t>(idx)] != 0) continue;
            const int cid = static_cast<int>(comps.size());
            comps.emplace_back();
            CompStats& st = comps.back();
            q.clear();
            q.push_back(idx);
            labels[static_cast<std::size_t>(idx)] = cid;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cx = cur % sw;
                const int cy = cur / sw;
                ++st.area;
                ++total_water_small;

                const int fx = std::clamp((cx * fw + fw / 2) / sw, 0, fw - 1);
                const int fy = std::clamp((cy * fh + fh / 2) / sh, 0, fh - 1);
                const std::uint8_t* px = frame.ptr(fx, fy);
                const int b = px[0];
                const int g = px[1];
                const int r = px[2];
                const int vmax = std::max({b, g, r});
                const int vmin = std::min({b, g, r});
                const int sat = (vmax > 0) ? ((vmax - vmin) * 255 / vmax) : 0;

                if (vmax >= 145 && sat <= 62) {
                    ++st.glow_dot;
                }
                if (vmax >= 125 && sat <= 95 && b >= 95 && r >= 85) {
                    ++st.pale_tile;
                }
                if (fx + edge_step < fw && fy + edge_step < fh) {
                    const int c0 = luma_at(fx, fy);
                    const int dx = std::abs(luma_at(fx + edge_step, fy) - c0);
                    const int dy = std::abs(luma_at(fx, fy + edge_step) - c0);
                    if (dx + dy >= 24) {
                        ++st.grid_step;
                    }
                }

                constexpr int kDx[4] = {-1, 1, 0, 0};
                constexpr int kDy[4] = {0, 0, -1, 1};
                for (int d = 0; d < 4; ++d) {
                    const int nx = cx + kDx[d];
                    const int ny = cy + kDy[d];
                    if (nx < 0 || nx >= sw || ny < 0 || ny >= sh) continue;
                    const int nidx = ny * sw + nx;
                    if (labels[static_cast<std::size_t>(nidx)] != 0) continue;
                    if (*water_mask_small.ptr(nx, ny) == 0) continue;
                    labels[static_cast<std::size_t>(nidx)] = cid;
                    q.push_back(nidx);
                }
            }
        }
    }

    int kept_real_area = 0;
    int any_rejected = 0;
    for (std::size_t cid = 1; cid < comps.size(); ++cid) {
        CompStats& st = comps[cid];
        if (st.area < 40) {
            kept_real_area += st.area;
            continue;
        }
        const double pale_ratio = static_cast<double>(st.pale_tile) / st.area;
        const double glow_ratio = static_cast<double>(st.glow_dot) / st.area;
        const double grid_ratio = static_cast<double>(st.grid_step) / st.area;
        if (pale_ratio >= 0.42 && glow_ratio >= 0.11 && (grid_ratio >= 0.10 || glow_ratio >= 0.16)) {
            st.reject = true;
            st.strong_reject = (pale_ratio >= 0.50 && glow_ratio >= 0.15 && grid_ratio >= 0.11);
            ++any_rejected;
        } else {
            kept_real_area += st.area;
        }
    }
    if (any_rejected == 0) return 0;

    // 安全护栏：若剔除后剩余真实水域极少，仅剔除确凿无疑的强发光蓝灯瓷砖块，避免极端强反光整帧清空。
    const bool allow_soft_reject = (kept_real_area >= 120);
    int removed_small = 0;
    for (int sy = 0; sy < sh; ++sy) {
        std::uint8_t* mrow = water_mask_small.ptr(0, sy);
        for (int sx = 0; sx < sw; ++sx) {
            const int cid = labels[static_cast<std::size_t>(sy * sw + sx)];
            if (cid <= 0) continue;
            const CompStats& st = comps[static_cast<std::size_t>(cid)];
            if (st.reject && (allow_soft_reject || st.strong_reject)) {
                mrow[sx] = 0;
                ++removed_small;
            }
        }
    }
    if (removed_small > 0) {
        const int remain_small = std::max(0, total_water_small - removed_small);
        const double scale_area =
            (static_cast<double>(fw) * static_cast<double>(fh)) /
            std::max(1.0, static_cast<double>(sw) * static_cast<double>(sh));
        water_px = static_cast<int>(std::lround(static_cast<double>(remain_small) * scale_area));
    }
    return removed_small;
}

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
            const double full_area = std::max(1.0, static_cast<double>(frame.width()) * static_cast<double>(frame.height()));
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
    const auto scene = segment_pond_scene(frame, *ctx.mapper, resolve_inland_seg_ai(ctx, true), true);
    const auto candidates = pond_floats(frame, scene, *ctx.mapper, route_feet(*ctx.mapper), expected);
    return candidates.size() == 1 && distance(candidates.front(), expected) <= 10.0 * ctx.mapper->scale();
}

bool detail::pond_has_single_shore(const ImageView& water,
                                   Size frame,
                                   Point feet,
                                   Point target,
                                   double scale) {
    if (!std::isfinite(scale) || scale <= 0.0 || frame.empty() ||
        feet.x < 0 || feet.x >= frame.width || feet.y < 0 || feet.y >= frame.height ||
        !wet_center(water, frame, target, scale) || mask_at(water, frame, feet)) {
        return false;
    }
    const double len = distance(feet, target);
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
        if (mask_at(water, frame, p)) {
            dry_after_wet = 0;
            if (!wet) {
                // 半岛隔离判据：首段入水前脚下连续陆地跨度 > 180px (720p) 说明对面是隔半岛另一鱼塘，拒抛。
                const double land_span_px_720 = distance(feet, p) / scale;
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

std::vector<Point> detail::find_inland_red_white_bobber(const ImageView& frame,
                                                        const ImageView& water_mask,
                                                        const CoordMapper& mapper,
                                                        Point feet,
                                                        std::optional<Point> landing_hint,
                                                        double search_radius_720) {
    std::vector<Point> hits;
    if (frame.empty() || frame.channels() < 3 || water_mask.empty() || water_mask.channels() != 1) {
        return hits;
    }
    const Size frame_sz{frame.width(), frame.height()};
    const double scale = std::max(0.25, mapper.scale());
    const double scale2 = scale * scale;

    Rect window{0, 0, frame.width(), frame.height()};
    if (landing_hint.has_value() && search_radius_720 > 0.0) {
        const int r = std::max(8, static_cast<int>(std::lround(search_radius_720 * scale)));
        window = Rect{landing_hint->x - r, landing_hint->y - r, 2 * r + 1, 2 * r + 1}
                     .clamped(frame.width(), frame.height());
    } else {
        window = mapper.safe_rect().clamped(frame.width(), frame.height());
    }
    if (window.empty()) return hits;

    Image red_mask(window.w, window.h, 1, 0);
    for (int y = 0; y < window.h; ++y) {
        std::uint8_t* dst = red_mask.row(y);
        for (int x = 0; x < window.w; ++x) {
            const auto* bgr = frame.ptr(window.x + x, window.y + y);
            const int b = bgr[0], g = bgr[1], r = bgr[2];
            bool is_red = (r >= 150 && r - b >= 45 && r - g >= 15);
            if (!is_red && r >= 120 && r > b + 35 && r > g + 20) {
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r), hh, ss, vv);
                is_red = ((hh <= 14 || hh >= 165) && ss >= 85 && vv >= 120);
            }
            if (is_red) {
                dst[x] = 255;
            }
        }
    }

    const double ring_r = 56.0 * scale;
    const double ring_r2 = ring_r * ring_r;
    const int ring_i = std::max(4, static_cast<int>(std::lround(ring_r)));
    const int ring_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
    const int cap_half = std::max(6, static_cast<int>(std::lround(24.0 * scale)));
    const double player_excl_r = 78.0 * scale;

    // #613 懒采样当前帧水域中位 BGR，仅在存在通过步骤 1~3 的浮漂候选时计算一次。
    bool water_bgr_ready = false;
    bool water_bgr_valid = false;
    int water_med_b = 0;
    int water_med_g = 0;
    int water_med_r = 0;
    auto ensure_water_median_bgr = [&]() -> bool {
        if (water_bgr_ready) return water_bgr_valid;
        water_bgr_ready = true;
        std::vector<int> bs;
        std::vector<int> gs;
        std::vector<int> rs;
        const int stride = std::max(2, static_cast<int>(std::lround(4.0 * scale)));
        const Rect safe = mapper.safe_rect().clamped(frame.width(), frame.height());
        for (int y = safe.y; y < safe.bottom(); y += stride) {
            for (int x = safe.x; x < safe.right(); x += stride) {
                if (!mask_at(water_mask, frame_sz, {x, y})) continue;
                const auto* bgr = frame.ptr(x, y);
                bs.push_back(bgr[0]);
                gs.push_back(bgr[1]);
                rs.push_back(bgr[2]);
            }
        }
        if (bs.size() < 24) {
            water_bgr_valid = false;
            return false;
        }
        const std::size_t mid = bs.size() / 2;
        std::nth_element(bs.begin(), bs.begin() + static_cast<std::ptrdiff_t>(mid), bs.end());
        std::nth_element(gs.begin(), gs.begin() + static_cast<std::ptrdiff_t>(mid), gs.end());
        std::nth_element(rs.begin(), rs.begin() + static_cast<std::ptrdiff_t>(mid), rs.end());
        water_med_b = bs[mid];
        water_med_g = gs[mid];
        water_med_r = rs[mid];
        water_bgr_valid = true;
        return true;
    };

    for (const auto& part : connected_components(red_mask.view())) {
        const double area_720 = static_cast<double>(part.area) / scale2;
        if (area_720 < 35.0 || area_720 > 380.0) {
            continue;
        }
        const Point p{window.x + part.x + part.w / 2, window.y + part.y + part.h / 2};

        // 1. 剔除角色 78px 半径内误检（防止粉红袖口/衣领混入浮漂）。
        if (distance(p, feet) <= player_excl_r) {
            continue;
        }

        // 2. 56px 环水覆盖 >= 0.52 且上下左右 4 个正交扇区水域均值均 >= 0.22。
        int ring_total = 0;
        int ring_water = 0;
        int sec_total[4] = {0, 0, 0, 0}; // 0:上, 1:下, 2:左, 3:右
        int sec_water[4] = {0, 0, 0, 0};
        for (int dy = -ring_i; dy <= ring_i; dy += ring_step) {
            const int sy = p.y + dy;
            for (int dx = -ring_i; dx <= ring_i; dx += ring_step) {
                const int d2 = dx * dx + dy * dy;
                if (d2 == 0 || static_cast<double>(d2) > ring_r2) continue;
                const int sx = p.x + dx;
                const bool in_water = (sx >= 0 && sx < frame.width() && sy >= 0 && sy < frame.height()) &&
                                      mask_at(water_mask, frame_sz, {sx, sy});
                ++ring_total;
                if (in_water) ++ring_water;

                const int sec = (std::abs(dy) >= std::abs(dx)) ? ((dy < 0) ? 0 : 1) : ((dx < 0) ? 2 : 3);
                ++sec_total[sec];
                if (in_water) ++sec_water[sec];
            }
        }
        if (ring_total == 0 || static_cast<double>(ring_water) / static_cast<double>(ring_total) < 0.52) {
            continue;
        }
        bool all_four_wet = true;
        for (int s = 0; s < 4; ++s) {
            if (sec_total[s] == 0 || static_cast<double>(sec_water[s]) / static_cast<double>(sec_total[s]) < 0.22) {
                all_four_wet = false;
                break;
            }
        }
        if (!all_four_wet) {
            continue;
        }

        // 3. 周围 48x48 窗口白色浮帽像素（S <= 70 && V >= 155）>= 40 px (720p 归一化)。
        const int wx0 = std::max(0, p.x - cap_half);
        const int wx1 = std::min(frame.width() - 1, p.x + cap_half - 1);
        const int wy0 = std::max(0, p.y - cap_half);
        const int wy1 = std::min(frame.height() - 1, p.y + cap_half - 1);
        int white_px = 0;
        for (int y = wy0; y <= wy1; ++y) {
            for (int x = wx0; x <= wx1; ++x) {
                const auto* bgr = frame.ptr(x, y);
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(bgr[0], bgr[1], bgr[2], hh, ss, vv);
                if (ss <= 70 && vv >= 155) {
                    ++white_px;
                }
            }
        }
        const double white_px_720 = static_cast<double>(white_px) / scale2;
        if (white_px_720 < 40.0) {
            continue;
        }

        // 4. (#613) 113x113 邻域水域颜色一致性校验（剔除中心 12px 浮漂本体），拒绝镜头偏转时岸边衣物误判。
        if (ensure_water_median_bgr()) {
            const int nb_half = std::max(8, static_cast<int>(std::lround(56.0 * scale)));
            const double core_r2 = (12.0 * scale) * (12.0 * scale);
            const int nb_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
            int nb_total = 0;
            int nb_match = 0;
            int q_total[4] = {0, 0, 0, 0};
            int q_match[4] = {0, 0, 0, 0};
            for (int dy = -nb_half; dy <= nb_half; dy += nb_step) {
                const int sy = p.y + dy;
                if (sy < 0 || sy >= frame.height()) continue;
                for (int dx = -nb_half; dx <= nb_half; dx += nb_step) {
                    const int sx = p.x + dx;
                    if (sx < 0 || sx >= frame.width()) continue;
                    if (static_cast<double>(dx * dx + dy * dy) <= core_r2) continue;
                    const auto* bgr = frame.ptr(sx, sy);
                    const int l1 = std::abs(static_cast<int>(bgr[0]) - water_med_b) +
                                   std::abs(static_cast<int>(bgr[1]) - water_med_g) +
                                   std::abs(static_cast<int>(bgr[2]) - water_med_r);
                    bool water_like = (l1 <= 95);
                    if (!water_like) {
                        std::uint8_t hh = 0, ss = 0, vv = 0;
                        bgr_to_hsv_pixel(bgr[0], bgr[1], bgr[2], hh, ss, vv);
                        water_like = (vv <= 90 && ss <= 120);
                    }
                    const int qi = (dy >= 0 ? 2 : 0) + (dx >= 0 ? 1 : 0);
                    ++nb_total;
                    ++q_total[qi];
                    if (water_like) {
                        ++nb_match;
                        ++q_match[qi];
                    }
                }
            }
            if (nb_total > 0) {
                const double overall = static_cast<double>(nb_match) / static_cast<double>(nb_total);
                int q_ge_50 = 0;
                bool all_q_ge_22 = true;
                for (int qi = 0; qi < 4; ++qi) {
                    if (q_total[qi] == 0) {
                        all_q_ge_22 = false;
                        break;
                    }
                    const double qr = static_cast<double>(q_match[qi]) / static_cast<double>(q_total[qi]);
                    if (qr < 0.22) all_q_ge_22 = false;
                    if (qr >= 0.50) ++q_ge_50;
                }
                if (overall < 0.65 || !all_q_ge_22 || q_ge_50 < 3) {
                    continue;
                }
            }
        }

        hits.push_back(p);
    }

    if (landing_hint.has_value() && hits.size() > 1) {
        std::sort(hits.begin(), hits.end(), [&](Point a, Point b) {
            return distance(a, *landing_hint) < distance(b, *landing_hint);
        });
    }
    return hits;
}

std::optional<FishShadow> detail::match_pond_fish(const FishShadow& target,
                                                  const std::vector<FishShadow>& candidates,
                                                  double radius) {
    if (!std::isfinite(radius) || radius <= 0.0) return std::nullopt;
    const FishShadow* best = nullptr;
    double nearest = std::numeric_limits<double>::infinity();
    double second = nearest;
    for (const auto& f : candidates) {
        if (f.quality != target.quality || f.is_gold != target.is_gold) continue;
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

detail::PondShoreFaceTurnPlan detail::plan_pond_shore_face_turn(Point feet,
                                                                Point fish,
                                                                const ImageView& water_mask,
                                                                Size frame_size,
                                                                double scale) noexcept {
    PondShoreFaceTurnPlan plan{};
    plan.approach = choose_pond_shore_approach(feet, fish, scale);
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;

    const bool has_mask = !water_mask.empty() && water_mask.channels() == 1 && !frame_size.empty();
    if (has_mask) {
        // 沿靠岸移动方向与鱼影方向两条射线取较近水缘距离（对齐上游 _effective_shore_distance_px）。
        auto ray_shore_dist_720 = [&](double angle_rad) -> std::optional<double> {
            constexpr double kStep720 = 4.0;
            constexpr double kMaxScan720 = 260.0;
            const double ux = std::cos(angle_rad);
            const double uy = std::sin(angle_rad);
            for (double d = 4.0; d <= kMaxScan720; d += kStep720) {
                const Point pt{
                    feet.x + static_cast<int>(std::lround(ux * d * s)),
                    feet.y + static_cast<int>(std::lround(uy * d * s)),
                };
                if (pt.x < 0 || pt.x >= frame_size.width || pt.y < 0 || pt.y >= frame_size.height) {
                    break;
                }
                if (mask_at(water_mask, frame_size, pt)) {
                    return d;
                }
            }
            return std::nullopt;
        };
        const auto d_move = ray_shore_dist_720(plan.approach.move_angle);
        const double fish_ang =
            std::atan2(static_cast<double>(fish.y - feet.y), static_cast<double>(fish.x - feet.x));
        const auto d_fish = ray_shore_dist_720(fish_ang);
        auto take_min = [&](std::optional<double> cand) {
            if (!cand.has_value()) return;
            if (!plan.init_shore_dist_px_720.has_value() || *cand < *plan.init_shore_dist_px_720) {
                plan.init_shore_dist_px_720 = cand;
            }
        };
        take_min(d_move);
        take_min(d_fish);
        if (plan.approach.right) take_min(ray_shore_dist_720(0.0));
        if (plan.approach.left) take_min(ray_shore_dist_720(std::numbers::pi));
        if (plan.approach.forward) take_min(ray_shore_dist_720(-std::numbers::pi * 0.5));
        if (plan.approach.backward) take_min(ray_shore_dist_720(std::numbers::pi * 0.5));
    }

    const double fish_dist_720 =
        std::hypot(static_cast<double>(fish.x - feet.x), static_cast<double>(fish.y - feet.y)) * inv_s;
    plan.already_at_edge =
        plan.init_shore_dist_px_720.has_value() && *plan.init_shore_dist_px_720 <= kShoreAlreadyAtEdgePx720;
    plan.already_close_no_mask = !has_mask && fish_dist_720 <= kShoreApproachCloseFishPx720;

    if (plan.already_at_edge || plan.already_close_no_mask) {
        if (plan.approach.left || plan.approach.right || plan.approach.backward) {
            plan.needs_face_turn = true;
            plan.turn_pulse_s = kShoreFaceTurnPulseS;
            plan.turn_angle = plan.approach.move_angle;
        }
    }
    return plan;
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

namespace {

bool dismiss_stuck_mobile_map_in_pond(TaskContext& ctx,
                                      const ImageView& frame,
                                      VirtualJoystick* stick = nullptr) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty() || !is_map_overlay_frame(frame)) {
        return false;
    }
    if (stick != nullptr && stick->is_camera_held()) {
        stick->release_camera(TouchReleaseReason::Interact);
    }
    // 移动端严禁发送键盘 M / Esc / keyevent 4；仅点击右上角地图关闭按钮 (1212, 54)。
    const Point close_pt = detail::map_pt_720(*ctx.mapper, nav::kMobileMapCloseX, nav::kMobileMapCloseY);
    detail::emit_info(ctx, "检测到世界地图意外滞留，点击移动端右上角关闭钮恢复鱼塘巡逻");
    (void)ctx.touch->click(close_pt.x, close_pt.y);
    ctx.clock->sleep_s(0.35);
    return true;
}

bool try_mobile_safe_overlay_dismiss(TaskContext& ctx,
                                     VirtualJoystick& stick,
                                     const ImageView& frame,
                                     bool allow_corner_skip) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    if (dismiss_stuck_mobile_map_in_pond(ctx, frame, &stick)) {
        return true;
    }
    if (dismiss_photo_mode_if_open(ctx, frame, &stick)) {
        return true;
    }
    if (detail::dismiss_blocking_overlay_if_safe(ctx, frame)) {
        return true;
    }
    if (allow_corner_skip) {
        if (const auto skip_pt = find_corner_skip_button(ctx, frame); skip_pt.has_value()) {
            detail::emit_info(ctx, "检测到模糊遮罩角标「跳过」按钮，安全点击关闭恢复巡逻");
            (void)ctx.touch->click(skip_pt->x, skip_pt->y);
            ctx.clock->sleep_s(0.45);
            return true;
        }
    }
    return false;
}

bool has_pond_main_world_toolbar_ocr(TaskContext& ctx, const ImageView& frame) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || frame.empty() || ctx.should_stop()) {
        return false;
    }
    if (is_map_overlay_frame(frame) || DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper)) {
        return false;
    }
    const Rect roi = detail::map_720(*ctx.mapper, 1040.0, 10.0, 235.0, 95.0).clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return false;
    }
    const auto hits = detail::ocr_roi(ctx, frame, roi);
    if (ctx.should_stop() || hits.empty()) {
        return false;
    }
    static constexpr std::array<std::string_view, 5> kBlockingWords = {
        "关闭", "退出", "返回", "跳过", "跳過",
    };
    static constexpr std::array<std::string_view, 7> kToolbarWords = {
        "背包", "络米足迹", "足迹", "星湾", "星海唤舟", "活动中心", "回家",
    };
    bool matched_toolbar = false;
    for (const auto& h : hits) {
        if (h.text.empty()) continue;
        for (std::string_view blk : kBlockingWords) {
            if (h.text.find(blk) != std::string::npos) {
                return false;
            }
        }
        if (!matched_toolbar) {
            for (std::string_view kw : kToolbarWords) {
                if (h.text.find(kw) != std::string::npos) {
                    matched_toolbar = true;
                    break;
                }
            }
        }
    }
    return matched_toolbar;
}

} // namespace

detail::PondPopupGuardOutcome detail::guard_pond_patrol_overlay(TaskContext& ctx,
                                                                VirtualJoystick& stick,
                                                                const ImageView& frame,
                                                                PondPopupGuardState& state,
                                                                bool allow_blurred_rod_hint,
                                                                std::optional<bool>* out_rod_equipped) {
    if (out_rod_equipped != nullptr) {
        out_rod_equipped->reset();
    }
    if (ctx.should_stop()) {
        return PondPopupGuardOutcome::Stopped;
    }
    if (!ctx.mapper || !ctx.touch || !ctx.clock || !ctx.hud_probe || frame.empty()) {
        return PondPopupGuardOutcome::Ok;
    }

    const double now = ctx.clock->now_s();

    // 1. 节流检测右上角「友邻来电」胶囊并纯触控挂断。
    if (stick.is_camera_held() && (now - state.last_call_check_s) >= 1.5 &&
        detect_incoming_call_popup(frame, *ctx.mapper).has_value()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }
    if (dismiss_incoming_call_if_present(ctx, frame, state.last_call_check_s, 1.5)) {
        stick.release_all(TouchReleaseReason::Interact);
        state.reset_after_overlay();
        return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
    }

    // 2. 滞留世界地图或误入拍照模式（零 OCR 极速检测，移动端纯触控关闭）。
    if (dismiss_stuck_mobile_map_in_pond(ctx, frame, &stick) || dismiss_photo_mode_if_open(ctx, frame, &stick)) {
        stick.release_all(TouchReleaseReason::Interact);
        state.reset_after_overlay();
        return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
    }

    // 3. 对话气泡误判逃生（对齐 #547：暖色月卡/季卡弹窗若连续 3 帧被误判为对话，每 3 帧节流走安全弹窗关闭，
    //    连续 12 帧且 HUD 持续受阻时收敛为 OverlayBlocked，绝不死循环点推进）。
    const auto d_hit = ctx.dialogue ? ctx.dialogue->detect(frame, *ctx.mapper) : std::optional<DialogueHit>{};
    if (d_hit.has_value()) {
        stick.release_all(TouchReleaseReason::Interact);
        ++state.consecutive_skip_ticks;
        if (state.consecutive_skip_ticks >= 3 && (state.consecutive_skip_ticks % 3) == 0) {
            if (try_mobile_safe_overlay_dismiss(ctx, stick, frame, /*allow_corner_skip=*/true)) {
                state.reset_after_overlay();
                return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
            }
            const bool hud_blocked =
                !ctx.hud_probe->is_idle_hud(frame, *ctx.mapper) ||
                (allow_blurred_rod_hint && is_blurred_rod_occluded(*ctx.hud_probe, frame, *ctx.mapper));
            if (state.consecutive_skip_ticks >= 6 && (state.consecutive_skip_ticks % 6) == 0 && hud_blocked) {
                ++state.dialogue_recovery_failures;
                if (state.dialogue_recovery_failures >= 2) {
                    emit_warn(ctx, "鱼塘巡逻对话/遮挡弹窗连续恢复失败，收敛停止触控");
                    return PondPopupGuardOutcome::OverlayBlocked;
                }
            }
        }
        const Point adv = ctx.mapper->point("dialogue_continue");
        (void)ctx.touch->click(adv.x, adv.y);
        ctx.clock->sleep_s(0.35);
        return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
    }
    state.consecutive_skip_ticks = 0;
    state.dialogue_recovery_failures = 0;

    // 4. 半透明/模糊月卡/季卡遮挡检测（#547）：工具栏仍可见但钓竿连续 >=3 帧消失且未在冷却期内时，
    //    抢在主循环第 3 帧 pond_route_lost 熔断前尝试移动端安全关闭与角标「跳过」钮恢复；
    //    透出本帧已探测的持竿状态供主循环复用，零冗余调用。
    const bool idle_now = ctx.hud_probe->is_idle_hud(frame, *ctx.mapper);
    bool rod_now = true;
    bool rod_checked = false;
    bool blurred_now = false;
    if (allow_blurred_rod_hint && idle_now) {
        rod_now = ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper);
        rod_checked = true;
        blurred_now = !rod_now;
    }
    if (out_rod_equipped != nullptr) {
        *out_rod_equipped = rod_checked ? std::optional<bool>(rod_now) : std::nullopt;
    }
    if (blurred_now) {
        ++state.blurred_rod_occluded_streak;
    } else {
        state.blurred_rod_occluded_streak = 0;
    }
    // 冷却节流前置：冷却期内不重复触发模糊遮挡恢复与无谓 OCR。
    const bool blurred_modal_hint =
        (state.blurred_rod_occluded_streak >= kPondBlurredRodOccludedTicks) &&
        (now >= state.next_blurred_recovery_at);
    const bool popup_cue = (now >= state.next_popup_check_at) &&
                           (detect_friend_summary_popup(frame, *ctx.mapper).has_value() ||
                            has_center_guide_modal_cue(frame, *ctx.mapper));

    if (!idle_now || popup_cue || blurred_modal_hint) {
        stick.release_all(TouchReleaseReason::Interact);
        // 刚钓上鱼或收杆瞬间主世界 HUD 淡入约需 0.2~0.4s，前 2 帧纯非空闲态（无弹窗线索/模糊遮挡）
        // 直接短等 0.12s 复检，避免立刻触发 ~1.9s 全屏 OCR 导致原地发呆 2~4 秒。
        if (!idle_now && !popup_cue && !blurred_modal_hint && state.hidden_hud_miss_streak < 2) {
            ++state.hidden_hud_miss_streak;
            ctx.clock->sleep_s(0.12);
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
        if (try_mobile_safe_overlay_dismiss(ctx, stick, frame, /*allow_corner_skip=*/blurred_modal_hint || !idle_now)) {
            state.reset_after_overlay();
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
        if (popup_cue) {
            state.next_popup_check_at = ctx.clock->now_s() + 5.0;
        }
        if (blurred_modal_hint) {
            state.next_blurred_recovery_at = ctx.clock->now_s() + 8.0;
            state.blurred_rod_occluded_streak = 0;
            // 若模糊遮挡未识别出已知安全弹窗按钮，交由主循环继续做常规切竿检查，不误判普通空手为阻挡。
            return PondPopupGuardOutcome::Ok;
        }
        if (!idle_now) {
            if (!popup_cue && has_pond_main_world_toolbar_ocr(ctx, frame)) {
                state.hidden_hud_miss_streak = 0;
                state.hidden_hud_diag_logged = false;
                return PondPopupGuardOutcome::Ok;
            }
            ++state.hidden_hud_miss_streak;
            if (state.hidden_hud_miss_streak >= 12) {
                state.hidden_hud_diag_logged = true;
                emit_warn(ctx, "鱼塘巡逻主界面工具栏连续 12 帧被未知界面遮挡，安全停止触控");
                return PondPopupGuardOutcome::OverlayBlocked;
            }
            ctx.clock->sleep_s(0.20);
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
    }

    state.hidden_hud_miss_streak = 0;
    state.hidden_hud_diag_logged = false;
    return PondPopupGuardOutcome::Ok;
}

PondFishingConfig PondFishingConfig::from_json(std::string_view json) {
    PondFishingConfig cfg;
    cfg.fishing = PatrolFishingConfig::from_json(json);
    // 独立视觉鱼塘路线：强制关闭地图、缓存、海边寻路与海岸遗留三态疾跑，防止旧覆写带入 sprint_mode=always ([M-02])。
    cfg.fishing.use_map = false;
    cfg.fishing.use_cached_map = false;
    cfg.fishing.auto_nav_to_coast = false;
    cfg.fishing.continuous_sprint = false;
    cfg.fishing.sprint_mode = PatrolSprintMode::Off;
    cfg.fishing.sprint_mode_explicit = false;
    cfg.fishing.enable_sprint = false;
    cfg.fishing.auto_claim_footprints = false;
    cfg.fishing.patrol_only = false;

    const auto root = parse_json(json);
    if (!root.ok() || !root.value.is_object()) {
        cfg.error = "invalid_config";
        return cfg;
    }
    if (const auto* acf = root.value.find("auto_claim_footprints"); acf != nullptr && acf->is_bool()) {
        cfg.fishing.auto_claim_footprints = acf->as_bool();
    }
    parse_footprints_schedule_json(root.value, cfg.fishing.footprints_schedule);
    const auto timeout = [&](std::string_view key, int lo, int hi, double& dest) {
        const auto* v = root.value.find(key);
        if (!v) return true;
        const double n = v->as_double();
        if (!v->is_number() || !std::isfinite(n) || n < lo || n > hi || std::trunc(n) != n) {
            return false;
        }
        dest = n;
        return true;
    };
    if (!timeout("bite_timeout_s", 8, 40, cfg.fishing.bite_timeout_s) ||
        !timeout("reel_timeout_s", 15, 120, cfg.fishing.reel_timeout_s)) {
        cfg.error = "invalid_pond_timeout";
        return cfg;
    }
    if (const auto* sun = root.value.find("sun_hours")) {
        if (!sun->is_string() || !parse_sun_hours_hhmm(sun->as_string(), cfg.sunrise, cfg.sunset)) {
            cfg.error = "invalid_sun_hours";
            return cfg;
        }
    }
    if (const auto* spr = root.value.find("enable_sprint")) {
        if (!spr->is_bool()) {
            cfg.error = "invalid_enable_sprint";
            return cfg;
        }
        cfg.enable_sprint = spr->as_bool();
        cfg.fishing.enable_sprint = cfg.enable_sprint;
    }
    if (const auto* alp = root.value.find("auto_lock_pitch")) {
        if (!alp->is_bool()) {
            cfg.error = "invalid_auto_lock_pitch";
            return cfg;
        }
        cfg.auto_lock_pitch = alp->as_bool();
    }
    if (const auto* material = root.value.find("route_material")) {
        cfg.route_material = material->as_string_or("");
        if (cfg.route_material.empty()) cfg.error = "invalid_route_material";
    }
    if (const auto* ps = root.value.find("patrol_source")) {
        if (!ps->is_string()) {
            cfg.error = "invalid_patrol_source";
        } else {
            const std::string normalized = normalize_pond_patrol_source(ps->as_string());
            if (normalized.empty()) {
                cfg.error = "invalid_patrol_source";
            } else {
                cfg.patrol_source = normalized;
            }
        }
    }
    if (const auto* wef = root.value.find("water_edge_fallback")) {
        if (!wef->is_bool()) {
            cfg.error = "invalid_water_edge_fallback";
        } else {
            cfg.water_edge_fallback = wef->as_bool();
        }
    }
    if (const auto* tcm = root.value.find("trial_cast_mode")) {
        if (!tcm->is_bool()) {
            cfg.error = "invalid_trial_cast_mode";
        } else {
            cfg.trial_cast_mode = tcm->as_bool();
        }
    }
    if (const auto* lm = root.value.find("line_model")) {
        if (!lm->is_string()) {
            cfg.error = "invalid_line_model";
        } else {
            const std::string normalized = normalize_inland_line_model(lm->as_string());
            if (normalized.empty()) {
                cfg.error = "invalid_line_model";
            } else {
                cfg.line_model = normalized;
            }
        }
    }
    if (const auto* custom = root.value.find("custom_hsv")) {
        if (!custom->is_string()) {
            cfg.error = "invalid_custom_hsv";
        } else {
            cfg.custom_hsv = custom->as_string();
        }
    }
    if (cfg.error.empty() && cfg.route_material != "white_line" &&
        !valid_paving_config(cfg.route_material, cfg.custom_hsv)) {
        cfg.error = "invalid_route_material";
    }
    auto apply_tuning_obj = [](const JsonValue& obj, PondTuningConfig& t) {
        if (!obj.is_object()) return;
        const auto rd_bool = [&](std::string_view k, bool& dst) {
            if (const auto* v = obj.find(k); v != nullptr && v->is_bool()) dst = v->as_bool();
        };
        const auto rd_int = [&](std::string_view k, int lo, int hi, int& dst) {
            if (const auto* v = obj.find(k); v != nullptr && v->is_number()) {
                const double n = v->as_double();
                if (std::isfinite(n)) dst = std::clamp(static_cast<int>(std::lround(n)), lo, hi);
            }
        };
        const auto rd_dbl = [&](std::string_view k, double lo, double hi, double& dst) {
            if (const auto* v = obj.find(k); v != nullptr && v->is_number()) {
                const double n = v->as_double();
                if (std::isfinite(n)) dst = std::clamp(n, lo, hi);
            }
        };
        if (const auto* tf = obj.find("tuning_file"); tf != nullptr && tf->is_string()) {
            t.tuning_file = tf->as_string();
        }
        rd_dbl("hot_reload_interval_s", 0.5, 30.0, t.hot_reload_interval_s);
        rd_bool("water_watch_enabled", t.water_watch_enabled);
        rd_int("water_watch_slice_ms", 20, 200, t.water_watch_slice_ms);
        rd_dbl("water_watch_min_score", 10.0, 120.0, t.water_watch_min_score);
        rd_dbl("water_watch_false_brake_cooldown_s", 0.2, 10.0, t.water_watch_false_brake_cooldown_s);
        rd_dbl("water_watch_confirm_fail_cooldown_s", 0.2, 10.0, t.water_watch_confirm_fail_cooldown_s);
        rd_bool("water_watch_during_guide_back", t.water_watch_during_guide_back);
        rd_bool("allow_fish_during_turn", t.allow_fish_during_turn);
        rd_bool("prefer_closest_fish", t.prefer_closest_fish);
        rd_bool("skip_confirm_when_still", t.skip_confirm_when_still);
        rd_bool("direct_turn_to_fish_on_sight", t.direct_turn_to_fish_on_sight);
        rd_dbl("confirm_min_score", 20.0, 95.0, t.confirm_min_score);
        rd_dbl("confirm_match_radius_720", 60.0, 260.0, t.confirm_match_radius_720);
        rd_dbl("turn_to_fish_mag", 0.35, 0.90, t.turn_to_fish_mag);
        rd_int("corner_red_sidestep_ms", 0, 400, t.corner_red_sidestep_ms);
        rd_dbl("wl_min_fish_cy_720", 95.0, 360.0, t.wl_min_fish_cy_720);
        rd_dbl("wl_max_fish_dist_720", 120.0, 420.0, t.wl_max_fish_dist_720);
        rd_dbl("confirm_settle_moving_s", 0.04, 0.40, t.confirm_settle_moving_s);
        rd_dbl("confirm_settle_still_s", 0.04, 0.40, t.confirm_settle_still_s);
        rd_int("post_move_lost_recoveries", 1, 15, t.post_move_lost_recoveries);
        rd_bool("skip_pitch_after_catch_if_fish", t.skip_pitch_after_catch_if_fish);
        rd_int("post_fish_pitch_passes", 0, 3, t.post_fish_pitch_passes);
        rd_dbl("cruise_step_s", 0.0, 1.5, t.cruise_step_s);
        rd_dbl("wl_fast_bite_timeout_s", 5.0, 40.0, t.wl_fast_bite_timeout_s);
        rd_bool("fast_bite", t.fast_bite);
        rd_bool("allow_visual_toast_catch_fallback", t.allow_visual_toast_catch_fallback);
        rd_dbl("post_reel_wait_s", 0.2, 2.5, t.post_reel_wait_s);
        rd_bool("patrol_only", t.running_mode);
        rd_bool("running_mode", t.running_mode);
        rd_int("target_laps", 0, 100, t.running_mode_target_laps);
        rd_int("running_mode_target_laps", 0, 100, t.running_mode_target_laps);
    };
    // 同时支持扁平键与嵌套 "pond_tuning": {...} 对象（嵌套键优先级高于扁平键），便于 MCP param_override 与配置文件共用同一套 Schema。
    apply_tuning_obj(root.value, cfg.tuning);
    if (const auto* pt = root.value.find("pond_tuning"); pt != nullptr && pt->is_object()) {
        apply_tuning_obj(*pt, cfg.tuning);
    }
    return cfg;
}

namespace {

bool apply_pond_tuning_json_text(std::string_view json_text, PondTuningConfig& dst) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;
    const JsonValue* obj = &parsed.value;
    if (const auto* nested = parsed.value.find("pond_tuning"); nested != nullptr && nested->is_object()) {
        obj = nested;
    }
    const auto rd_bool = [&](std::string_view k, bool& v_dst) {
        if (const auto* v = obj->find(k); v != nullptr && v->is_bool()) v_dst = v->as_bool();
    };
    const auto rd_int = [&](std::string_view k, int lo, int hi, int& v_dst) {
        if (const auto* v = obj->find(k); v != nullptr && v->is_number()) {
            const double n = v->as_double();
            if (std::isfinite(n)) v_dst = std::clamp(static_cast<int>(std::lround(n)), lo, hi);
        }
    };
    const auto rd_dbl = [&](std::string_view k, double lo, double hi, double& v_dst) {
        if (const auto* v = obj->find(k); v != nullptr && v->is_number()) {
            const double n = v->as_double();
            if (std::isfinite(n)) v_dst = std::clamp(n, lo, hi);
        }
    };
    rd_dbl("hot_reload_interval_s", 0.5, 30.0, dst.hot_reload_interval_s);
    rd_bool("water_watch_enabled", dst.water_watch_enabled);
    rd_int("water_watch_slice_ms", 20, 200, dst.water_watch_slice_ms);
    rd_dbl("water_watch_min_score", 10.0, 120.0, dst.water_watch_min_score);
    rd_dbl("water_watch_false_brake_cooldown_s", 0.2, 10.0, dst.water_watch_false_brake_cooldown_s);
    rd_dbl("water_watch_confirm_fail_cooldown_s", 0.2, 10.0, dst.water_watch_confirm_fail_cooldown_s);
    rd_bool("water_watch_during_guide_back", dst.water_watch_during_guide_back);
    rd_bool("allow_fish_during_turn", dst.allow_fish_during_turn);
    rd_bool("prefer_closest_fish", dst.prefer_closest_fish);
    rd_bool("skip_confirm_when_still", dst.skip_confirm_when_still);
    rd_bool("direct_turn_to_fish_on_sight", dst.direct_turn_to_fish_on_sight);
    rd_dbl("confirm_min_score", 20.0, 95.0, dst.confirm_min_score);
    rd_dbl("confirm_match_radius_720", 60.0, 260.0, dst.confirm_match_radius_720);
    rd_dbl("turn_to_fish_mag", 0.35, 0.90, dst.turn_to_fish_mag);
    rd_int("corner_red_sidestep_ms", 0, 400, dst.corner_red_sidestep_ms);
    rd_dbl("wl_min_fish_cy_720", 95.0, 360.0, dst.wl_min_fish_cy_720);
    rd_dbl("wl_max_fish_dist_720", 120.0, 420.0, dst.wl_max_fish_dist_720);
    rd_dbl("confirm_settle_moving_s", 0.04, 0.40, dst.confirm_settle_moving_s);
    rd_dbl("confirm_settle_still_s", 0.04, 0.40, dst.confirm_settle_still_s);
    rd_int("post_move_lost_recoveries", 1, 15, dst.post_move_lost_recoveries);
    rd_bool("skip_pitch_after_catch_if_fish", dst.skip_pitch_after_catch_if_fish);
    rd_int("post_fish_pitch_passes", 0, 3, dst.post_fish_pitch_passes);
    rd_dbl("cruise_step_s", 0.0, 1.5, dst.cruise_step_s);
    rd_dbl("wl_fast_bite_timeout_s", 5.0, 40.0, dst.wl_fast_bite_timeout_s);
    rd_bool("fast_bite", dst.fast_bite);
    rd_bool("allow_visual_toast_catch_fallback", dst.allow_visual_toast_catch_fallback);
    rd_dbl("post_reel_wait_s", 0.2, 2.5, dst.post_reel_wait_s);
    rd_bool("patrol_only", dst.running_mode);
    rd_bool("running_mode", dst.running_mode);
    rd_int("target_laps", 0, 100, dst.running_mode_target_laps);
    rd_int("running_mode_target_laps", 0, 100, dst.running_mode_target_laps);
    return true;
}

bool wl_fish_reachable_720(const FishShadow& fish,
                           Point feet,
                           double scale,
                           const PondFishingConfig& cfg,
                           const PondTuningConfig& tuning) {
    if (cfg.route_material != "white_line" ||
        !is_v037_or_newer(cfg.fishing.cast_strategy)) {
        return true;
    }
    const double s = std::max(0.25, scale);
    const Point fpt = center(fish);
    const double cy_720 = static_cast<double>(fpt.y) / s;
    if (cy_720 < tuning.wl_min_fish_cy_720) return false;
    const double dist_720 = std::hypot(static_cast<double>(fpt.x - feet.x),
                                       static_cast<double>(fpt.y - feet.y)) / s;
    if (dist_720 > tuning.wl_max_fish_dist_720) return false;
    return true;
}

// 白线砖台防误判湿脚：分割边缘单帧抖动可能把脚底 1~2px 判成水，若脚底 ±18px 邻域存在白线/路基像素则仍视为站在干燥砖台上。
bool feet_truly_wet_wl(const detail::PondSceneSegment& scene,
                       const ImageView& route_mask,
                       Point feet,
                       double scale,
                       const PondFishingConfig& cfg) {
    if (!mask_at(scene.water.mask_small.view(), scene.size, feet)) return false;
    if (cfg.route_material != "white_line" || route_mask.empty()) return true;
    const int r = std::max(6, static_cast<int>(std::lround(18.0 * std::max(0.25, scale))));
    static constexpr std::array<std::pair<int, int>, 9> kOffsets = {{
        {0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1},
    }};
    for (const auto& [ox, oy] : kOffsets) {
        if (mask_at(route_mask, scene.size, Point{feet.x + ox * r, feet.y + oy * r})) {
            return false;
        }
    }
    return true;
}

} // namespace

PatrolFishingResult run_pond_fishing(TaskContext& ctx, const PondFishingConfig& cfg) {
    PatrolFishingResult out;
    auto fail = [&](std::string code, std::string message) {
        out.ok = false;
        out.error_code = std::move(code);
        out.message = std::move(message);
    };
    if (!cfg.error.empty()) fail(cfg.error, "鱼塘路线配置无效");
    if (ctx.should_stop()) fail("stopped", "已停止鱼塘钓鱼");
    if (!out.ok) return out;
    if (!ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch || !ctx.hud_probe ||
        !ctx.bite || !ctx.bite->ready() || !ctx.vision || !ctx.vision->bobber.has_templates()) {
        fail("pond_missing_vision", "缺少鱼塘所需的画面、钓竿、咬钩或瞄准识别，未执行触控");
        return out;
    }

    const double start_s = ctx.clock->now_s();
    const double deadline = start_s + cfg.fishing.effective_patrol_seconds();
    // 4.0 全时段自适应：自动开启 NightGamma 3x256 水域 LUT（白天/早晨 luma>=0.28 自动 identity 零开销，
    // 黄昏/暗夜低亮度水域自动柔和提亮鱼影对比度），退出时 RAII 恢复原配置不影响 0.3.7 及其他任务。
    struct V040FishLutGuard {
        CoastalAiBundle* ai = nullptr;
        FishDetLutConfig prev{};
        bool active = false;
        ~V040FishLutGuard() {
            if (active && ai != nullptr) {
                ai->fish.set_lut_config(prev);
            }
        }
    } v040_lut_guard;
    if (cfg.fishing.cast_strategy == CastStrategy::V040Adaptive &&
        ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready() &&
        !ctx.coastal_ai->fish.lut_config().enabled) {
        v040_lut_guard.ai = const_cast<CoastalAiBundle*>(ctx.coastal_ai);
        v040_lut_guard.prev = ctx.coastal_ai->fish.lut_config();
        v040_lut_guard.ai->fish.set_lut_config(
            make_fish_det_lut_preset(FishDetLutPreset::NightGamma, /*enabled=*/true));
        v040_lut_guard.active = true;
        detail::emit_info(ctx, "4.0 全时段自适应：已启用暗夜/暮光 3x256 水域 LUT 对比度增强（白天自动直通）");
    }
    int escaped = 0;
    int timeouts = 0;
    detail::FishSessionMetricGuard session(ctx, "PetitInlandLakeFishing", "pond", start_s, [&] {
        detail::FishSessionEndMetric report{};
        report.casts = out.casts_attempted;
        report.catches = out.total_catches;
        report.radiant_catches = out.radiant_catches;
        report.new_catches = out.new_catches;
        report.red_events = out.red_events;
        report.eats = out.eat_attempts;
        report.escaped = escaped;
        report.bite_timeouts = out.bite_timeouts;
        report.reel_timeouts = out.reel_timeouts;
        report.timeouts = std::max(timeouts, out.bite_timeouts + out.reel_timeouts);
        return report;
    });

    const int catch_limit = cfg.fishing.effective_max_catches();
    const Size geometry{ctx.mapper->frame_width(), ctx.mapper->frame_height()};
    const Rect safe = ctx.mapper->safe_rect();
    const int server_minute = cfg.now_epoch_sec_override > 0
                                  ? static_cast<int>(((cfg.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
                                  : -1;
    bool using_v4_line_model = false;
    std::string active_line_model;
    bool line_model_fell_back = false;
    std::vector<std::string> line_model_warnings;
    const InlandSegmenterAI* inland_ai = resolve_inland_seg_ai(
        ctx,
        cfg.fishing.use_onnx,
        cfg.line_model,
        &using_v4_line_model,
        &line_model_warnings,
        &active_line_model,
        &line_model_fell_back);
    for (const auto& warn : line_model_warnings) {
        if (ctx.log) {
            ctx.log("鱼塘白线模型提示: " + warn);
        }
    }
    if (cfg.fishing.use_onnx && ctx.log) {
        if (inland_ai == nullptr) {
            ctx.log("鱼塘白线 AI 模型(" + cfg.line_model + ")不可用，已回退传统视觉 CV");
        } else if (line_model_fell_back) {
            ctx.log("鱼塘白线模型 " + cfg.line_model + " 不可用，已自动回退至 " + active_line_model);
        } else if (using_v4_line_model) {
            ctx.log("鱼塘白线模型已切换至三类轻量经典 v4（320x192 + 经典白线融合）");
        } else if (active_line_model == "v6") {
            ctx.log("鱼塘白线模型已切换至四类 v6（480x288）");
        } else {
            ctx.log("鱼塘白线模型使用多光照四类 v7（480x288）");
        }
    }
    const bool inner_bank_requested = (cfg.patrol_source == "inner_bank");
    const bool inner_bank_enabled = inner_bank_requested && (inland_ai != nullptr);
    const bool water_edge_requested = (cfg.patrol_source == "water_edge");
    const bool water_edge_enabled = water_edge_requested && (inland_ai != nullptr) && (cfg.route_material == "white_line");
    if (inner_bank_requested && !inner_bank_enabled && ctx.log) {
        ctx.log("分段环塘内岸模式需要 AI 水面分割，已自动回退白线巡逻");
    } else if (inner_bank_enabled && ctx.log) {
        ctx.log("鱼塘巡逻路线来源：分段环塘内岸（inner_bank，无需白线，自动凸包修整凹岸与塘间岔路恢复）");
    }
    if (water_edge_requested && !water_edge_enabled && ctx.log) {
        ctx.log("鱼塘贴岸水缘模式未满足条件（需 AI 水面分割且路线材质为白线），已自动回退白线巡逻");
    } else if (water_edge_enabled && ctx.log) {
        ctx.log("鱼塘巡逻路线来源：沿塘水岸（water_edge，丢失时" +
                std::string(cfg.water_edge_fallback ? "连续 3 次丢岸自动回退白线，岸线恢复自动切回" : "不自动回退白线") + "）");
    }
    {
        detail::FishSessionStrategyMeta strategy_meta{};
        strategy_meta.target_quality = cfg.fishing.target_quality;
        strategy_meta.patrol_strategy =
            inner_bank_enabled ? "inner_bank" : (water_edge_enabled ? "water_edge" : "white_line");
        strategy_meta.cast_strategy = detail::cast_strategy_wire_name(cfg.fishing.cast_strategy);
        strategy_meta.line_model = detail::format_effective_line_model(
            cfg.line_model, active_line_model, inland_ai != nullptr, line_model_fell_back);
        session.set_strategy_meta(std::move(strategy_meta));
    }
    int locked_water_side = 0;
    int water_edge_miss_streak = 0;
    bool water_edge_fallback_active = false;
    std::string last_water_edge_fallback_reason;
    InnerBankRoute inner_bank_route;
    int last_inner_bank_rejoin_dx_720 = 0;
    PondCastGateStats cast_gate_stats;
    PondFailSkipZone fail_skip_zone;
    PondSkipAuditTracker skip_audit;
    double last_cast_gate_log_s = -1e9;
    PondFastAimWindow fast_aim_window;
    auto segment_frame = [&](const ImageView& fv) {
        return detail::segment_pond_scene(fv, *ctx.mapper, inland_ai, cfg.fishing.use_onnx);
    };
    auto observe_pond_route = [&](const ImageView& fv, double cur_heading, const detail::PondSceneSegment& sc) {
        last_inner_bank_rejoin_dx_720 = 0;
        if (inner_bank_enabled) {
            const ImageView wa_edge = pond_scene_water_valid(sc) ? sc.water.mask_small.view() : ImageView{};
            auto ib = inner_bank_route.plan(wa_edge, *ctx.mapper, cur_heading);
            last_inner_bank_rejoin_dx_720 = ib.rejoin_dx_720;
            if (inner_bank_route.inward != 0) {
                locked_water_side = (inner_bank_route.inward > 0) ? -1 : 1;
            }
            return ib.observation;
        }
        if (water_edge_enabled) {
            const ImageView wa_edge = pond_scene_water_valid(sc) ? sc.water.mask_small.view() : ImageView{};
            auto we = observe_water_edge_route(fv, wa_edge, *ctx.mapper, cur_heading, locked_water_side);
            if (we.observation.status == RouteStatus::Follow) {
                if (water_edge_fallback_active && ctx.log) {
                    ctx.log("鱼塘水岸线已恢复，自动切回沿塘水岸寻路");
                }
                water_edge_miss_streak = 0;
                water_edge_fallback_active = false;
                last_water_edge_fallback_reason.clear();
                return we.observation;
            }
            ++water_edge_miss_streak;
            if (!cfg.water_edge_fallback) {
                return we.observation;
            }
            if (!water_edge_fallback_active && water_edge_miss_streak < 3) {
                if (ctx.log && we.fallback_reason != last_water_edge_fallback_reason) {
                    last_water_edge_fallback_reason = we.fallback_reason;
                    ctx.log("鱼塘贴岸水缘路线未命中（连续 " + std::to_string(water_edge_miss_streak) +
                            "/3 次，原因=" + we.fallback_reason + "），暂不切换白线");
                }
                return we.observation;
            }
            if (!water_edge_fallback_active) {
                water_edge_fallback_active = true;
                last_water_edge_fallback_reason = we.fallback_reason;
                if (ctx.log) {
                    ctx.log("鱼塘贴岸水缘连续 3 次未锁定岸线（原因=" + we.fallback_reason + "），自动回退白线寻路");
                }
            }
        }
        const ImageView nn_wl = (cfg.route_material == "white_line") ? sc.white_line_mask.view() : ImageView{};
        const ImageView wa_m = (cfg.route_material == "white_line" && pond_scene_water_valid(sc))
                                   ? sc.water.mask_small.view()
                                   : ImageView{};
        const ImageView nn_soil = (cfg.route_material == "white_line") ? sc.soil_mask.view() : ImageView{};
        // v7/v6（4 类）优先纯神经+耕土掩膜；v4（3 类轻量经典）关闭 prefer_nn，启用经典 CV+NN 白线并集融合。
        const bool prefer_nn = (cfg.route_material == "white_line" && !nn_wl.empty() && !using_v4_line_model);
        auto obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                 server_minute, cfg.sunrise, cfg.sunset, false, false,
                                 nn_wl, wa_m, nn_soil, prefer_nn);
        // 放宽白线脱线判定：常规 58px 挂线半径未命中时，自动用宽半径（104px）继续跟线，避免轻微贴边或过弯瞬移误判脱线。
        if (cfg.route_material == "white_line" && obs.status != RouteStatus::Follow) {
            auto wide_obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                          server_minute, cfg.sunrise, cfg.sunset, false, /*returning=*/true,
                                          nn_wl, wa_m, nn_soil, prefer_nn);
            if (wide_obs.status != RouteStatus::Follow && prefer_nn) {
                // 夜间/低照度下 v7/v6 INT8 白线分割可能偏碎导致误判 Lost/End：自动回退 NN+CV 白线并集融合兜底。
                wide_obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                         server_minute, cfg.sunrise, cfg.sunset, false, /*returning=*/true,
                                         nn_wl, wa_m, nn_soil, /*prefer_nn=*/false);
            }
            if (wide_obs.status == RouteStatus::Follow) {
                const double s = std::max(0.25, ctx.mapper->scale());
                const double off_px_720 =
                    std::hypot(static_cast<double>(wide_obs.nearest.x - wide_obs.feet.x),
                               static_cast<double>(wide_obs.nearest.y - wide_obs.feet.y)) /
                    s;
                const double h_diff =
                    std::abs(std::remainder(wide_obs.heading - cur_heading, 2.0 * std::numbers::pi));
                if (off_px_720 <= 85.0 && h_diff <= 0.42) {
                    wide_obs.bend = false;
                }
                return wide_obs;
            }
        } else if (prefer_nn && obs.status != RouteStatus::Follow) {
            auto fused = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                       server_minute, cfg.sunrise, cfg.sunset, false, false,
                                       nn_wl, wa_m, nn_soil, /*prefer_nn=*/false);
            if (fused.status == RouteStatus::Follow) {
                return fused;
            }
        }
        return obs;
    };

    GeometryCheckedFrames frames(ctx, geometry, safe, deadline);
    const TouchCommandScope touch_gate(*ctx.touch, [&] { return !ctx.should_stop(); });
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    stick.set_external_stop_probe([&] { return ctx.should_stop() || elapsed(ctx, deadline); });
    IlluminantCache illuminant;
    NetworkReconnectGuard net_guard{};
    double last_call_check_s = ctx.clock->now_s();
    double heading = kHeadingForward;

    // 拆分 UI 遮挡计数、真死路确认计数（#578 DEAD_END=3）与路线丢失计数 ([M-07])；
    // 解耦缓存帧与低纹理 VO 兜底 ([H-05])；连续未确认浮漂容错 ([H-04])；模糊遮挡状态机 (#547)。
    int ui_blocked_frames = 0;
    int non_idle_hud_ticks = 0;
    int route_lost_frames = 0;
    int post_move_lost_recoveries = 0;
    bool retried_line_loss_popup = false;
    int dead_end_ticks = 0;
    int unchanged_moves = 0;
    int low_texture_steps = 0;
    int reliable_still = 0;
    double reliable_still_since = 0.0;
    int consecutive_float_unverified = 0;
    bool moved = false;
    bool rod_select_attempted = false;
    bool rod_seen_once = false;
    bool has_prev_route = false;
    Point prev_nearest{};
    double prev_heading = heading;
    Result<Image> after{};
    Image before_step;
    Image before_step_water_mask;
    double before_step_s = -1e9;
    int before_step_ticks = 0;
    double before_step_move_angle = heading;
    nav::SlidingWindowStallGuard pond_all_day_stall_guard{};
    auto clear_motion_anchor = [&]() {
        before_step = {};
        before_step_water_mask = {};
        before_step_s = -1e9;
        before_step_ticks = 0;
        before_step_move_angle = heading;
        pond_all_day_stall_guard.mark_non_cruise_event();
    };
    auto set_motion_anchor = [&](const ImageView& img, const ImageView& water_m, double now_s, double move_ang) {
        before_step = img.empty() ? Image{} : Image::from_view(img);
        before_step_water_mask = water_m.empty() ? Image{} : Image::from_view(water_m);
        before_step_s = now_s;
        before_step_ticks = 0;
        before_step_move_angle = move_ang;
    };
    bool fishing_last_tick = false;
    bool skip_search_once = false;
    bool chain_fish_ready = false;
    // 可热重载调优配置：启动时及运行期按 mtime 定时热重载，免重建 APK 实时调参。
    PondTuningConfig tuning = cfg.tuning;
    std::string tuning_file_path = tuning.tuning_file;
#if defined(__ANDROID__) && defined(PETIT_DEBUG_LOG)
    if (tuning_file_path.empty()) {
        tuning_file_path = "/sdcard/Android/data/io.github.huanxin886.petitmeow/files/debug/pond_tuning.json";
    }
#endif
    std::filesystem::file_time_type tuning_last_mtime{};
    bool has_tuning_mtime = false;
    double next_tuning_reload_s = -1e9;
    auto maybe_hot_reload_tuning = [&](bool force) {
        if (tuning_file_path.empty()) return;
        const double now_s = ctx.clock->now_s();
        if (!force && now_s < next_tuning_reload_s) return;
        next_tuning_reload_s = now_s + std::clamp(tuning.hot_reload_interval_s, 0.5, 30.0);
        std::error_code ec;
        if (!std::filesystem::exists(tuning_file_path, ec) || ec) return;
        const auto mtime = std::filesystem::last_write_time(tuning_file_path, ec);
        if (ec) return;
        if (has_tuning_mtime && mtime == tuning_last_mtime) return;
        std::ifstream ifs(tuning_file_path, std::ios::binary);
        if (!ifs) return;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        PondTuningConfig next = cfg.tuning;
        if (apply_pond_tuning_json_text(oss.str(), next)) {
            tuning = std::move(next);
            tuning_last_mtime = mtime;
            has_tuning_mtime = true;
            if (ctx.log) {
                ctx.log("[POND][HOT_RELOAD] 已热重载调优配置: " + tuning_file_path +
                        " (ww=" + std::string(tuning.water_watch_enabled ? "1" : "0") +
                        " slice=" + std::to_string(tuning.water_watch_slice_ms) + "ms" +
                        " min_sc=" + std::to_string(static_cast<int>(std::lround(tuning.water_watch_min_score))) +
                        " min_cy=" + std::to_string(static_cast<int>(std::lround(tuning.wl_min_fish_cy_720))) +
                        " max_d=" + std::to_string(static_cast<int>(std::lround(tuning.wl_max_fish_dist_720))) +
                        " closest=" + std::string(tuning.prefer_closest_fish ? "1" : "0") +
                        " bite=" + std::to_string(static_cast<int>(std::lround(tuning.wl_fast_bite_timeout_s))) + "s" +
                        " vis_fb=" + std::string(tuning.allow_visual_toast_catch_fallback ? "1" : "0") + ")");
            }
        }
    };
    maybe_hot_reload_tuning(/*force=*/true);

    // 巡航期间基于水体掩膜算法的持续鱼影监测缓存与防抖状态：
    // 复用上一帧水体分割掩膜在巡航切片及主循环分割前以 ~5-15ms/帧持续盯紧水面，命中即刻刹停。
    std::optional<detail::PondSceneSegment> last_valid_water_scene;
    Image last_valid_route_mask;
    bool early_water_fish_braked = false;
    double water_watch_false_brake_until_s = -1e9;
    auto cache_water_scene = [&](const detail::PondSceneSegment& src_scene, const ImageView& route_m) {
        if (!pond_scene_water_valid(src_scene)) return;
        detail::PondSceneSegment cached{};
        cached.size = src_scene.size;
        cached.water.mask_small = src_scene.water.mask_small.clone();
        cached.water.mode = src_scene.water.mode;
        cached.water.river_area_720 = src_scene.water.river_area_720;
        cached.water.river_ratio = src_scene.water.river_ratio;
        cached.water.med_h = src_scene.water.med_h;
        cached.water.med_v = src_scene.water.med_v;
        cached.hud_valid = src_scene.hud_valid.clone();
        last_valid_water_scene = std::move(cached);
        last_valid_route_mask = route_m.empty() ? Image{} : Image::from_view(route_m);
    };
    auto water_watch_sees_fish = [&](const ImageView& fv,
                                     const detail::PondSceneSegment& watch_scene,
                                     const ImageView& watch_route_m,
                                     Point watch_feet) -> bool {
        if (tuning.running_mode || !tuning.water_watch_enabled) return false;
        if (!pond_scene_water_valid(watch_scene) || fv.empty()) return false;
        const double now_s = ctx.clock->now_s();
        if (now_s < water_watch_false_brake_until_s) return false;
        const double w_scale = ctx.mapper->scale();
        fail_skip_zone.prune(now_s);
        const ImageView watch_water = watch_scene.water.mask_small.view();
        if (feet_truly_wet_wl(watch_scene, watch_route_m, watch_feet, w_scale, cfg)) return false;
        auto fast_cands = pond_fish_fast_water(ctx, cfg, fv, watch_scene, watch_feet, watch_route_m);
        for (const auto& fish : fast_cands) {
            if (!fish.is_gold && fish_score_pct(fish) < tuning.water_watch_min_score) continue;
            if (!wl_fish_reachable_720(fish, watch_feet, w_scale, cfg, tuning)) continue;
            const Point fpt = center(fish);
            if (fail_skip_zone.remaining_s(fpt, fish.is_gold, now_s, w_scale) > 0.0) continue;
            const auto dec = evaluate_pond_cast_gate(
                fish, geometry, watch_feet, watch_water, w_scale, locked_water_side, water_edge_enabled);
            if (dec.allowed) return true;
        }
        return false;
    };
    bool last_cast_released_here = false;
    int guide_back_steps = 0;
    int guide_back_no_improve = 0;
    int reacquire_steps = 0;
    std::optional<double> last_guide_back_angle;
    std::optional<double> last_reacquire_angle;
    double last_guide_back_dist = std::numeric_limits<double>::infinity();
    // P0-2: 树冠短遮挡前向惯性与同位 guide_back -> Follow -> 撞障 180° 拉锯阻断状态。
    int stable_follow_ticks = 0;
    int canopy_missing_ticks = 0;
    int water_edge_bridge_steps = 0;
    bool returned_from_guide_back = false;
    int follow_steps_after_gb = 0;
    double follow_progress_after_gb = 0.0;
    std::optional<double> recent_gb_angle;
    std::optional<double> blocked_heading_hint;
    int same_spot_ping_pong = 0;
    bool ping_pong_bypass_used = false;

    // P0-3 + 上游 #727 统一真卡顿看门狗与短周期物理自愈状态机（绝不双看门狗互抢，且绝无 35s 强停）：
    enum class StallHealStage { None, Reseated, Bypassing, Exhausted };
    StallHealStage stall_heal_stage = StallHealStage::None;
    PondStallWatchdog stall_watchdog{};
    stall_watchdog.init(start_s, 0, 0);
    PondReseatProgressGuard reseat_guard{};
    PondWaterCameraTracker water_cam_tracker{};
    bool need_water_cam_realign = true;
    bool just_water_cam_aligned = false;
    double last_water_cam_align_s = -1e9;
    int stall_reseat_count = 0;
    int stall_bypass_steps_total = 0;
    int stall_bypass_remaining = 0;
    int stall_bypass_side = 0;
    bool stall_bypass_backout_tried = false;
    bool stall_bypass_narrow_rim = false;
    double stall_bypass_base_angle = heading;
    double stall_episode_since = 0.0;
    int stall_progress_confirm = 0;
    bool need_stall_reseat = false;
    bool need_stall_bypass_plan = false;
    double last_move_angle = heading;
    double last_move_mag = 1.0;
    RouteMotionSample last_motion_sample{};

    PondSprintState sprint_state{};
    detail::PondPivotLockState pivot_lock{};
    PondPivotEscapeGuard pivot_escape_guard{};
    PondMissingLineResetGuard missing_line_guard{};
    // #646 原地转向退出门限（18°）与 10 帧弯向记忆（TURN_HINT），供丢线/直角弯冲出时定向重获。
    constexpr double kPondPivotExitDeg = 18.0;
    constexpr int kPondTurnHintDecayFrames = 10;
    bool pivot_turn_active = false;
    int turn_hint_sign = 0;
    int turn_hint_ttl = 0;
    auto clear_stale_turn_state = [&]() {
        pivot_turn_active = false;
        turn_hint_sign = 0;
        turn_hint_ttl = 0;
        pivot_lock.reset();
        pivot_escape_guard.reset();
        missing_line_guard.reset();
    };
    detail::PondPopupGuardState popup_state{};
    popup_state.last_call_check_s = start_s;
    detail::HudFootprintsClaimState fp_state{};
    fp_state.configure_scheduler(cfg.fishing.footprints_schedule, start_s);
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "pond");
    RouteMetrics route_metrics(ctx, "PetitInlandLakeFishing");
    RuntimeShotThrottle shot_throttle(RuntimeShotThrottle::kDefaultWindowS);
    std::string last_gb_diag = "none";
    double pond_find_t0 = start_s;
    double pond_nav_step_sum_s = 0.0;
    int pond_nav_steps = 0;
    bool pond_startup_fp_checked = false;
    double last_pond_fp_poll_s = -1e9;
    constexpr int kPondStartupPitchPasses = 5;
    constexpr int kPondPostFishPitchPasses = 3;

    auto release_sprint_hold = [&](TouchReleaseReason reason) {
        if (stick.is_move_held() || stick.is_camera_held()) {
            stick.release_all(reason);
        }
        stick.set_sprinting_state(false);
    };
    auto reset_guide_back_memory = [&]() {
        guide_back_steps = 0;
        guide_back_no_improve = 0;
        reacquire_steps = 0;
        last_guide_back_angle.reset();
        last_reacquire_angle.reset();
        last_guide_back_dist = std::numeric_limits<double>::infinity();
        returned_from_guide_back = false;
        follow_steps_after_gb = 0;
        follow_progress_after_gb = 0.0;
        recent_gb_angle.reset();
        blocked_heading_hint.reset();
        same_spot_ping_pong = 0;
        ping_pong_bypass_used = false;
    };
    auto reset_stall_heal = [&]() {
        stall_heal_stage = StallHealStage::None;
        reseat_guard.reset();
        stall_reseat_count = 0;
        stall_bypass_steps_total = 0;
        stall_bypass_remaining = 0;
        stall_bypass_side = 0;
        stall_bypass_backout_tried = false;
        stall_bypass_narrow_rim = false;
        stall_progress_confirm = 0;
        need_stall_reseat = false;
        need_stall_bypass_plan = false;
    };
    // 俯视角真机实测标定（bench20 实测单段无拆分下 dx=270-275 恰好转正 ~90°，>=280 会触发 drag_camera 拆成 2 段）：
    // 采用 dz=105, k=1.89，单拍硬上限 275px (< kMaxCameraSegDx720=280)，一次转正不拆段不过转。
    constexpr double kPondTopDownDegPerPx720 = 0.48;
    auto pond_corner_yaw_dx = [](double turn_deg) -> double {
        if (std::abs(turn_deg) < 12.0) return 0.0;
        const double sign = (turn_deg >= 0.0) ? 1.0 : -1.0;
        const double abs_deg = std::abs(turn_deg);
        return sign * std::clamp(105.0 + abs_deg * 1.89, 130.0, 275.0);
    };
    double running_mode_cum_yaw_deg = 0.0;
    double running_mode_lap_yaw_deg = 0.0;
    int running_mode_lap_move_steps = 0;
    int running_mode_laps = 0;
    int running_mode_slew_count = 0;
    int running_mode_backward_blocks = 0;
    double running_mode_lap_start_s = start_s;
    int last_corner_turn_sign = 0;
    double last_corner_turn_s = -1e9;
    int corner_turn_burst_steps = 0;
    double corner_turn_burst_deg = 0.0;
    double corner_turn_cooldown_until_s = -1e9;
    int post_turn_forward_steps = 0;
    auto maybe_count_running_lap = [&]() {
        if (!tuning.running_mode) return;
        // 诚实计圈：必须同时满足本圈净转角 >= 340° 且真实前向巡航步数 >= 12，杜绝原地打转刷假圈。
        if (std::abs(running_mode_lap_yaw_deg) >= 340.0 && running_mode_lap_move_steps >= 12) {
            const double now_lap_s = ctx.clock->now_s();
            const double lap_dt = std::max(0.0, now_lap_s - running_mode_lap_start_s);
            ++running_mode_laps;
            running_mode_lap_yaw_deg = 0.0;
            running_mode_lap_move_steps = 0;
            running_mode_lap_start_s = now_lap_s;
            detail::emit_info(
                ctx,
                "[跑步模式] 完成第 " + std::to_string(running_mode_laps) + " 圈（本圈 " +
                    std::to_string(static_cast<int>(std::lround(lap_dt))) + "s，累计转角 " +
                    std::to_string(static_cast<int>(std::lround(std::abs(running_mode_cum_yaw_deg)))) +
                    "°，主动转镜 " + std::to_string(running_mode_slew_count) +
                    " 次，拦截倒退 " + std::to_string(running_mode_backward_blocks) + " 次）");
        }
    };
    auto apply_camera_yaw_rotation = [&](double yaw_deg) {
        heading = rotate_pond_angle_by_camera_yaw(heading, yaw_deg);
        last_move_angle = rotate_pond_angle_by_camera_yaw(last_move_angle, yaw_deg);
        last_guide_back_angle = rotate_pond_optional_angle_by_camera_yaw(last_guide_back_angle, yaw_deg);
        last_reacquire_angle = rotate_pond_optional_angle_by_camera_yaw(last_reacquire_angle, yaw_deg);
        recent_gb_angle = rotate_pond_optional_angle_by_camera_yaw(recent_gb_angle, yaw_deg);
        blocked_heading_hint = rotate_pond_optional_angle_by_camera_yaw(blocked_heading_hint, yaw_deg);
        stall_bypass_base_angle = rotate_pond_angle_by_camera_yaw(stall_bypass_base_angle, yaw_deg);
        has_prev_route = false;
        clear_motion_anchor();
        if (moved && std::isfinite(yaw_deg) && std::abs(yaw_deg) >= 1.0) {
            ++running_mode_slew_count;
            running_mode_cum_yaw_deg += yaw_deg;
            running_mode_lap_yaw_deg += yaw_deg;
            maybe_count_running_lap();
        }
    };

    bool pond_network_fatal = false;
    if (tuning.running_mode && cfg.route_material == "white_line") {
        detail::emit_info(
            ctx,
            std::string("白线鱼塘（全时段通用寻路 / 跑步模式）：已切换至 WhiteLineNavigator 统一内核（目标 ") +
                (tuning.running_mode_target_laps > 0
                     ? (std::to_string(tuning.running_mode_target_laps) + " 圈")
                     : std::string("持续绕塘")) +
                "）");
        class PondRunningHooks final : public nav::IWhiteLineTaskHooks {
        public:
            PondRunningHooks(TaskContext& c, Size geom, double sc, int target_laps)
                : ctx_(c), geometry_(geom), scale_(sc), target_laps_(target_laps) {}

            nav::WhiteLineHookResult on_start_ready(Image& /*frame*/,
                                                    const nav::WhiteLineSnapshot& snap,
                                                    VirtualJoystick& /*j*/) override {
                lock_water_side_if_needed(snap);
                return {};
            }

            nav::WhiteLineHookResult on_frame_observed(Image& /*frame*/,
                                                       int /*forward_steps*/,
                                                       const nav::WhiteLineSnapshot& snap,
                                                       VirtualJoystick& /*j*/) override {
                lock_water_side_if_needed(snap);
                return {};
            }

            nav::WhiteLineHookResult on_corner_before_turn(Image& /*frame*/,
                                                           double /*heading*/,
                                                           VirtualJoystick& /*j*/) override {
                ++corner_turns_;
                if (target_laps_ > 0 && corner_turns_ >= target_laps_ * 4) {
                    return {nav::HookDecision::Complete,
                            "跑步模式已完成目标 " + std::to_string(target_laps_) + " 圈验证"};
                }
                return {};
            }

            int preferred_turn_sign() const override {
                return (locked_water_side_ != 0) ? -locked_water_side_ : 0;
            }

        private:
            void lock_water_side_if_needed(const nav::WhiteLineSnapshot& snap) {
                if (locked_water_side_ != 0 || snap.water_mask.empty()) return;
                if (const auto wc = water_mask_centroid_720(snap.water_mask.view(), geometry_, scale_);
                    wc.has_value()) {
                    const double fx720 = static_cast<double>(snap.route.feet.x) / std::max(0.25, scale_);
                    locked_water_side_ = (wc->x < fx720) ? -1 : 1;
                    detail::emit_info(
                        ctx_,
                        locked_water_side_ < 0
                            ? "白线鱼塘（通用寻路）：水体位于视角左侧，锁定左侧保水"
                            : "白线鱼塘（通用寻路）：水体位于视角右侧，锁定右侧保水");
                }
            }

            TaskContext& ctx_;
            Size geometry_{};
            double scale_ = 1.0;
            int target_laps_ = 0;
            int locked_water_side_ = 0;
            int corner_turns_ = 0;
        };

        nav::WhiteLineNavConfig nav_cfg{};
        nav_cfg.task_label = "白线鱼塘";
        nav_cfg.line_detector = (inland_ai != nullptr) ? "ai" : "cv";
        nav_cfg.dead_end_mode = "uturn";
        nav_cfg.auto_lock_pitch = cfg.auto_lock_pitch;
        nav_cfg.auto_jump = cfg.fishing.auto_jump;
        nav_cfg.continuous_cruise = true;
        nav_cfg.max_total_minutes = std::max(1.0, (deadline - start_s) / 60.0);
        nav_cfg.hot_reload_path = "/data/local/tmp/petit_pond_white_line_tuning.json";

        PondRunningHooks hooks(ctx, geometry, ctx.mapper->scale(), tuning.running_mode_target_laps);
        nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
        const nav::WhiteLineRunStats stats = navigator.run();
        out.ok = stats.completed;
        out.message = stats.reason;
        return out;
    }
    if (tuning.running_mode) {
        detail::emit_info(
            ctx,
            std::string("已开启跑步模式（只巡逻不钓鱼，强制纯左/右侧锁水 + 强转镜 + 单向前进，目标 ") +
                (tuning.running_mode_target_laps > 0
                     ? (std::to_string(tuning.running_mode_target_laps) + " 圈")
                     : std::string("持续绕塘")) +
                "）");
    } else {
        detail::emit_info(ctx, cfg.enable_sprint
                                   ? "鱼塘沿线视觉钓鱼：不开地图、直道可选疾跑；丢失路线或鱼影时停止触控"
                                   : "鱼塘沿线视觉钓鱼：不开地图、不疾跑；丢失路线或鱼影时停止触控");
    }
    if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        (void)lock_top_down_pitch(ctx, stick, kPondStartupPitchPasses);
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            detail::emit_info(ctx, "鱼塘沿线钓鱼开局已自动压至俯视角");
        }
    }
    double last_auto_jump_s = -1e9;
    detail::NoCatchAlertTracker pond_no_catch_alert("PetitInlandLakeFishing", "pond");
    if (!tuning.running_mode) {
        pond_no_catch_alert.start(start_s, route_metrics.paused_s());
    }
    while (!ctx.should_stop() && !elapsed(ctx, deadline)) {
        if (!tuning.running_mode) {
            pond_no_catch_alert.sync_paused_total(route_metrics.paused_s());
            pond_no_catch_alert.tick(ctx, ctx.clock->now_s());
        }
        if (tuning.running_mode && tuning.running_mode_target_laps > 0 &&
            running_mode_laps >= tuning.running_mode_target_laps) {
            out.message = "跑步模式已完成目标 " + std::to_string(running_mode_laps) + " 圈验证";
            detail::emit_info(
                ctx,
                "[跑步模式] 已跑满 " + std::to_string(running_mode_laps) +
                    " 圈，安全停机（累计转角 " +
                    std::to_string(static_cast<int>(std::lround(std::abs(running_mode_cum_yaw_deg)))) +
                    "°，转镜 " + std::to_string(running_mode_slew_count) +
                    " 次，拦截倒退 " + std::to_string(running_mode_backward_blocks) + " 次）");
            break;
        }
        if (catch_limit > 0 && out.total_catches >= catch_limit) {
            out.message = cfg.fishing.custom_stop ? "已达自定义钓获条数" : "达到鱼塘钓鱼数量上限";
            break;
        }
        const double cap_t0 = ctx.clock->now_s();
        auto cap_metric = route_metrics.measure(RoutePhase::Capture);
        auto cap = after.value.empty() ? ctx.frames->capture() : std::move(after);
        after = {};
        cap_metric.finish(cap.ok() ? RouteResult::Ok : RouteResult::Failed);
        if (ctx.should_stop()) break;
        funnel.record_stage_s(FunnelStage::Capture, std::max(0.0, ctx.clock->now_s() - cap_t0));
        if (!cap.ok() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) {
            fail("pond_capture", "鱼塘截屏失败或显示区域发生变化");
            break;
        }
        if (ctx.should_stop() || elapsed(ctx, deadline)) break;
        const auto frame = cap.value.view();
        if (cfg.fishing.auto_jump && (ctx.clock->now_s() - last_auto_jump_s) >= 0.55 &&
            JumpPromptDetector::is_visible(frame, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
            last_auto_jump_s = ctx.clock->now_s();
        }
        auto handle_net_boundary = [&](bool require_visual_hint) -> int {
            const auto nr = require_visual_hint
                                ? net_guard.check_throttled(ctx, frame, &stick, 2.0, true, 8.0)
                                : net_guard.check_and_recover(ctx, frame, &stick, false);
            if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
            if (nr.recovered()) {
                release_sprint_hold(TouchReleaseReason::Interact);
                clear_motion_anchor();
                ui_blocked_frames = 0;
                route_lost_frames = 0;
                dead_end_ticks = 0;
                unchanged_moves = 0;
                reliable_still = 0;
                stable_follow_ticks = 0;
                canopy_missing_ticks = 0;
                reset_stall_heal();
                fail_skip_zone.clear();
                rod_select_attempted = false;
                return 1;
            }
            if (nr.is_fatal()) {
                pond_network_fatal = true;
            }
            fail(nr.error_code.empty() ? "network_fatal" : nr.error_code, nr.message);
            return -1;
        };
        if (const int rc = handle_net_boundary(/*require_visual_hint=*/true); rc < 0) {
            break;
        } else if (rc > 0) {
            continue;
        }

        bool pending_low_texture_verify = false;
        if (!before_step.empty()) {
            const auto motion = route_motion_detail(before_step.view(), frame, before_step_water_mask.view());
            if (!motion.frame_changed) {
                release_sprint_hold(TouchReleaseReason::StaleFrame);
                reliable_still = 0;
                if (++unchanged_moves >= kMaxLostFrames) {
                    const int rc = handle_net_boundary(/*require_visual_hint=*/false);
                    if (rc < 0) break;
                    if (rc > 0) continue;
                    fail("pond_frame_unverified", "移动后未能确认画面更新，已松开摇杆");
                    break;
                }
                ctx.clock->sleep_s(0.12);
                continue;
            }
            unchanged_moves = 0;
            const double observed_s = ctx.clock->now_s();
            const double anchor_elapsed_s =
                (before_step_s > -1e8) ? std::max(0.0, observed_s - before_step_s) : 0.35;
            if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
                // 画面已刷新但低纹理场景 VO 不可信：先观察路线连续性，避免 3 帧直接误熔断 ([H-05])。
                reliable_still = 0;
                pending_low_texture_verify = true;
                if (++before_step_ticks >= 2 || anchor_elapsed_s >= 0.55) {
                    clear_motion_anchor();
                }
            } else if (motion.status == RouteMotionStatus::NoProgress) {
                if (cfg.route_material == "white_line") {
                    (void)pond_all_day_stall_guard.update(frame, observed_s, ctx.mapper->scale());
                }
                last_motion_sample = motion;
                stick.set_sprinting_state(false);
                sprint_state.last_visual_sprinting = false;
                low_texture_steps = 0;
                stall_progress_confirm = 0;
                if (reliable_still++ == 0) {
                    reliable_still_since = observed_s;
                    if (stall_heal_stage == StallHealStage::None) {
                        stall_episode_since = observed_s;
                    }
                }
                // 保留 before_step 锚帧跨 2 拍累积微小位移，避免慢走/过弯单拍 <1.2px 被每拍清零误判停滞。
                if (++before_step_ticks >= 2 || anchor_elapsed_s >= 0.35) {
                    clear_motion_anchor();
                }
                const double stage_elapsed = observed_s - reliable_still_since;
                const bool stage_stalled = (reliable_still >= 2 && stage_elapsed >= 0.9) || reliable_still >= 3;
                if (stall_heal_stage == StallHealStage::None && stage_stalled) {
                    // 停滞自愈阶段 1：先标记待原位 reseat，延后至本帧通过遮挡/HUD/持竿与水体守卫后再执行，绝不在弹窗或临水态盲按。
                    need_stall_reseat = true;
                } else if (stall_heal_stage == StallHealStage::Reseated && stage_stalled) {
                    // 停滞自愈阶段 2：reseat 后仍无位移，待本帧分割完成即基于 water_mask 规划无水侧正交绕障微步。
                    need_stall_bypass_plan = true;
                } else if (stall_heal_stage == StallHealStage::Bypassing) {
                    if ((stall_bypass_remaining > 0 && reliable_still >= 2) ||
                        (stall_bypass_remaining == 0 && stage_stalled && !stall_bypass_backout_tried)) {
                        if (!stall_bypass_backout_tried) {
                            // 干燥侧正交绕障仍顶在突起石头/崖壁上时，执行 1 次反向退离并顺岸换向，避免死顶耗尽停机；
                            // 白线保水侧锁定下不翻转主航向 heading（防与保水侧 180° 翻转打架并冲出草地），仅退离 1 步。
                            stall_bypass_backout_tried = true;
                            stall_bypass_base_angle =
                                std::remainder(stall_bypass_base_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                            if (cfg.route_material != "white_line" || locked_water_side == 0) {
                                heading = stall_bypass_base_angle;
                                stall_bypass_remaining = 2;
                            } else {
                                stall_bypass_remaining = 1;
                            }
                            stall_bypass_side = -stall_bypass_side;
                            reliable_still = 0;
                            reliable_still_since = observed_s;
                            release_sprint_hold(TouchReleaseReason::Risk);
                            detail::emit_warn(ctx, "正交绕障侧仍受阻（疑卡石/崖角），反向退离并换向脱困");
                        } else {
                            // 反向退离亦受阻，终止剩余微步并进入耗尽收敛。
                            stall_bypass_remaining = 0;
                            stall_heal_stage = StallHealStage::Exhausted;
                        }
                    } else if (stall_bypass_remaining == 0 && stage_stalled) {
                        stall_heal_stage = StallHealStage::Exhausted;
                    }
                }
                if (stall_heal_stage == StallHealStage::Exhausted &&
                    (reliable_still >= 2 || (observed_s - stall_episode_since) >= 2.5)) {
                    // 全时段滑窗受阻复核：在黄昏/夜晚低对比度下以光照不变归一化灰度 VO 二次确认，杜绝误报停机。
                    if (cfg.route_material == "white_line" &&
                        pond_all_day_stall_guard.update(frame, observed_s, ctx.mapper->scale()) ==
                            nav::StallCheckResult::Ok) {
                        reliable_still = 0;
                        reset_stall_heal();
                        clear_motion_anchor();
                        continue;
                    }
                    stall_watchdog.mark_exhausted_stop();
                    release_sprint_hold(TouchReleaseReason::Risk);
                    const int elapsed_ms = static_cast<int>(std::lround((observed_s - stall_episode_since) * 1000.0));
                    const double vo_norm = std::hypot(last_motion_sample.vo_dx_px, last_motion_sample.vo_dy_px);
                    fail("pond_movement_stalled",
                         "连续沿线移动未能造成有效位移，已完成摇杆重按(" + std::to_string(stall_reseat_count) +
                             "次)与无水侧正交绕障(" + std::to_string(stall_bypass_steps_total) +
                             "步)自愈仍受阻，已松开摇杆 [elapsed_ms=" + std::to_string(elapsed_ms) +
                             ", vo_px=" + std::to_string(static_cast<int>(std::lround(vo_norm * 10.0))) + "/10]");
                    break;
                }
            } else {
                last_motion_sample = motion;
                const double vo_norm_px = std::hypot(motion.vo_dx_px, motion.vo_dy_px);
                const double vo_norm_720 = vo_norm_px / std::max(0.25, ctx.mapper->scale());
                const bool real_step = reseat_guard.observe_moved(vo_norm_720);
                if (!(stall_heal_stage == StallHealStage::Bypassing && stall_bypass_remaining == 0 && !real_step)) {
                    reliable_still = 0;
                }
                low_texture_steps = 0;
                clear_motion_anchor();
                if (returned_from_guide_back) {
                    follow_progress_after_gb += vo_norm_px;
                }
                if (stall_heal_stage != StallHealStage::None && stall_bypass_remaining == 0) {
                    if (stall_heal_stage == StallHealStage::Reseated) {
                        if (reseat_guard.confirmed_escaped()) {
                            reset_stall_heal();
                        }
                    } else if (real_step && ++stall_progress_confirm >= 2) {
                        reset_stall_heal();
                    }
                }
            }
        }
        if (stall_heal_stage == StallHealStage::Reseated && !need_stall_bypass_plan &&
            reseat_guard.should_escalate_to_bypass(ctx.clock->now_s())) {
            need_stall_bypass_plan = true;
        }

        // 上游 #727 运动感知 85s 真卡顿看门狗：仅当无抛竿/渔获进展且地面位移持续 < 2.5px 达 85s（跳过 gold_only 与短自愈期）
        // 时执行 1 次无破坏脱困（停步、俯视角复位、短暂后退 0.45s、清转向/水侧锁），绝不强停任务。
        const double wd_now = ctx.clock->now_s();
        const double wd_motion_px = std::hypot(last_motion_sample.vo_dx_px, last_motion_sample.vo_dy_px);
        const bool short_heal_active =
            (stall_heal_stage != StallHealStage::None) || need_stall_reseat || need_stall_bypass_plan;
        if (stall_watchdog.observe(wd_now, wd_motion_px, funnel.casts(), out.total_catches,
                                   cfg.fishing.target_quality == "gold_only", short_heal_active) ==
            PondWatchdogAction::LongStallRescue) {
            const int idle_s = static_cast<int>(std::lround(stall_watchdog.idle_seconds(wd_now)));
            stall_watchdog.mark_rescue_executed(wd_now);
            detail::emit_warn(ctx, "防卡看门狗触发脱困：已连续 " + std::to_string(idle_s) +
                                       "s 无有效位移与抛竿进展，执行俯视复位与后退 0.45s 并重置巡逻锁");
            emit_stuck_shot(ctx, "pond_stall_watchdog", "idle_escape", nullptr, &shot_throttle);
            release_sprint_hold(TouchReleaseReason::Risk);
            reset_stall_heal();
            fail_skip_zone.clear();
            // 保持初始锁定的保水侧（左/右）不变，确保脱困后继续按同一侧保水与同向环塘。
            pivot_turn_active = false;
            turn_hint_sign = 0;
            turn_hint_ttl = 0;
            clear_motion_anchor();
            last_water_cam_align_s = -1e9;
            if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                (void)lock_top_down_pitch(ctx, stick, kPondPostFishPitchPasses);
                need_water_cam_realign = true;
                water_cam_tracker.reset();
            }
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                const double back_angle = std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
                (void)stick.step_move(back_angle, 0.72, 0.45, true);
                ctx.clock->sleep_s(0.08);
            }
            continue;
        }

        // #547 移动端安全遮挡守卫（来电/滞留地图/拍照/对话误判逃生/模糊月卡季卡 3 帧恢复/12 帧收敛）；
        // 传入 rod_seen_once 启用模糊遮挡追踪，同时透出 frame_rod_equipped 供下方复用，零冗余持竿探测。
        std::optional<bool> frame_rod_equipped;
        const auto overlay_guard = detail::guard_pond_patrol_overlay(
            ctx, stick, frame, popup_state, /*allow_blurred_rod_hint=*/rod_seen_once, &frame_rod_equipped);
        if (overlay_guard == detail::PondPopupGuardOutcome::Stopped) {
            break;
        }
        if (overlay_guard == detail::PondPopupGuardOutcome::OverlayBlocked) {
            release_sprint_hold(TouchReleaseReason::Risk);
            fail("pond_overlay_blocked", "主世界界面被遮挡且安全恢复失败，已停止触控");
            break;
        }
        if (overlay_guard == detail::PondPopupGuardOutcome::Continue) {
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            reliable_still = 0;
            need_stall_reseat = false;
            need_stall_bypass_plan = false;
            route_lost_frames = 0;
            dead_end_ticks = 0;
            continue;
        }

        if (!is_pre_eat_hud_ready(ctx, frame, false)) {
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            reliable_still = 0;
            need_stall_reseat = false;
            need_stall_bypass_plan = false;
            ++ui_blocked_frames;
            // 若因残留活动鱼线/黄波触发 pre_eat_hud_ready 失败，主动收竿自愈，避免 3 帧内误停整个鱼塘任务。
            const bool active_line_signal =
                !is_map_overlay_frame(frame) &&
                !detect_incoming_call_popup(frame, *ctx.mapper).has_value() &&
                !detect_friend_summary_popup(frame, *ctx.mapper).has_value() &&
                (BiteDetector::detect_cast_button_gold_ring(frame, *ctx.mapper) ||
                 (ctx.bite != nullptr && ctx.bite->detect(frame, *ctx.mapper).has_value()) ||
                 (rod_seen_once && ctx.hud_probe != nullptr && !ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)));
            if (active_line_signal && (ui_blocked_frames == 2 || ui_blocked_frames == 6)) {
                detail::emit_warn(ctx, "鱼塘巡逻检测到活动鱼线/黄波信号，执行自动收竿恢复");
                (void)retract_if_line_still_active(ctx, frame, 0.08);
                ctx.clock->sleep_s(0.18);
                continue;
            }
            constexpr int kPondMaxUiBlockedFrames = 12;
            if (ui_blocked_frames >= kPondMaxUiBlockedFrames) {
                const int rc = handle_net_boundary(/*require_visual_hint=*/false);
                if (rc < 0) break;
                if (rc > 0) continue;
                const std::string block_reason =
                    is_map_overlay_frame(frame) ? "map"
                    : detect_incoming_call_popup(frame, *ctx.mapper).has_value() ? "call"
                    : detect_friend_summary_popup(frame, *ctx.mapper).has_value() ? "friend"
                    : (ctx.dialogue != nullptr && ctx.dialogue->detect(frame, *ctx.mapper).has_value()) ? "dialogue"
                    : DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper) ? "cream_bubble"
                    : BiteDetector::detect_cast_button_gold_ring(frame, *ctx.mapper) ? "gold_ring"
                    : (ctx.bite != nullptr && ctx.bite->detect(frame, *ctx.mapper).has_value()) ? "bite"
                    : "other";
                detail::emit_warn(ctx, "鱼塘主世界 HUD 连续被遮挡（reason=" + block_reason + "）");
                fail("pond_ui_blocked", "主世界界面被遮挡或有活动鱼线，停止沿线移动");
                break;
            }
            ctx.clock->sleep_s(0.13);
            continue;
        }
        ui_blocked_frames = 0;
        if (rod_seen_once && ctx.hud_probe != nullptr && !ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
            if (++non_idle_hud_ticks >= 2) {
                non_idle_hud_ticks = 0;
                release_sprint_hold(TouchReleaseReason::Interact);
                clear_motion_anchor();
                reliable_still = 0;
                detail::emit_warn(ctx, "鱼塘巡逻检测到非空闲HUD（疑似残留鱼线），执行自动收竿恢复");
                (void)retract_if_line_still_active(ctx, frame, 0.12);
                continue;
            }
        } else {
            non_idle_hud_ticks = 0;
        }
        maybe_hot_reload_tuning(/*force=*/false);

        // 在执行 ~350-500ms 重型 inland_seg 之前，先用上一帧水体掩膜跑 ~5-15ms 轻量水体鱼影算法：
        // 若正在正常巡航且水面已出现可达鱼影，立刻松杆刹停，避免边跑边分割导致 180-250px 过冲丢鱼；
        // 处于回线恢复中（guide_back_steps > 0）时默认先完成回线，可通过热重载配置调整。
        if (stick.is_move_held() && !skip_search_once &&
            (tuning.water_watch_during_guide_back || guide_back_steps == 0) &&
            last_valid_water_scene.has_value() &&
            water_watch_sees_fish(frame, *last_valid_water_scene, last_valid_route_mask.view(),
                                  route_feet(*ctx.mapper))) {
            release_sprint_hold(TouchReleaseReason::Interact);
            early_water_fish_braked = true;
            PETIT_DBG_LOG(ctx, "[水体连续找鱼] 分割前命中水中鱼影，立即松杆刹停");
        }

        // budget == 1 严守串行：每帧先 1 核跑 4 类 inland_seg 拿到白线、水域与耕土，达标后再串行跑 fish_det。
        const auto scene = segment_frame(frame);
        LineObservation route = observe_pond_route(frame, heading, scene);
        const ImageView scene_water_view = pond_scene_water_valid(scene) ? scene.water.mask_small.view() : ImageView{};
        cache_water_scene(scene, route.mask.view());
        const double cur_scale = ctx.mapper->scale();
        const Point cur_feet = route_feet(*ctx.mapper);
        const double cur_feet_x_720 = static_cast<double>(cur_feet.x) / std::max(0.25, cur_scale);
        const double cur_feet_y_720 = static_cast<double>(cur_feet.y) / std::max(0.25, cur_scale);
        // 开局首次见到水体时，按水体位于视角左半屏（-1）还是右半屏（+1）永久锁定固定保水侧，
        // 后续全程保持水体在视角同一侧，并以此唯一确定沿线巡逻方向。
        if (locked_water_side == 0 && cfg.route_material == "white_line" && !scene_water_view.empty()) {
            const int init_side = detect_initial_pond_water_side_720(
                scene_water_view, geometry, cur_scale, cur_feet_x_720, cur_feet_y_720);
            if (init_side != 0) {
                locked_water_side = init_side;
                detail::emit_info(ctx, locked_water_side < 0
                                           ? "初始水体在视角左侧，锁定左侧固定保水并以此确定巡逻方向"
                                           : "初始水体在视角右侧，锁定右侧固定保水并以此确定巡逻方向");
            }
        }
        // 屏幕视角固定侧边保水对齐（单镜头控制器）：
        // 巡逻中正常直道与 90° 拐角全权交由「拐角前向门控 + 多指 slew_camera」处理，此处保持静默；
        // 仅在开局 (!moved)、脱困/钓鱼恢复俯视角、或水体彻底丢失/翻到对侧连续 2 帧 (need_water_cam_realign) 时才介入。
        const bool can_search_missing_water =
            (inland_ai != nullptr) && need_water_cam_realign && (locked_water_side != 0 || !moved);
        const bool want_water_cam_align =
            cfg.auto_lock_pitch && cfg.fishing.use_onnx &&
            (!scene_water_view.empty() || can_search_missing_water) &&
            !need_stall_reseat && !need_stall_bypass_plan &&
            stall_bypass_remaining == 0 && stall_heal_stage == StallHealStage::None &&
            need_water_cam_realign;
        if (want_water_cam_align) {
            // 开局强制多拍把水体转到纯左侧(-72°)或纯右侧(+72°)；
            // 巡逻中仅在丢水/水体翻侧兜底时介入，使用真实俯视角标定灵敏度 kPondTopDownDegPerPx720。
            const int max_passes = !moved ? 5 : 2;
            const double deadband_deg =
                (locked_water_side != 0)
                    ? (moved ? 18.0 : 16.0)
                    : (moved ? 20.0 : 15.0);
            const double max_step_dx = 260.0;
            const double deg_per_px = kPondTopDownDegPerPx720;
            bool turned_any = false;
            ImageView align_water = scene_water_view;
            detail::PondSceneSegment align_scene_buf{};
            Image align_frame_buf;
            double align_heading_rad = (route.status == RouteStatus::Follow) ? route.heading : heading;
            for (int pass = 0; pass < max_passes && !ctx.should_stop() && !elapsed(ctx, deadline); ++pass) {
                double yaw_dx = 0.0;
                const auto wc = !align_water.empty()
                                    ? compute_weighted_water_centroid_720(
                                          align_water, geometry, cur_scale, cur_feet_x_720, cur_feet_y_720)
                                    : std::nullopt;
                if (wc.has_value()) {
                    if (locked_water_side == 0 && cfg.route_material == "white_line") {
                        const int init_side = detect_initial_pond_water_side_720(
                            align_water, geometry, cur_scale, cur_feet_x_720, cur_feet_y_720);
                        if (init_side != 0) {
                            locked_water_side = init_side;
                            detail::emit_info(ctx, locked_water_side < 0
                                                       ? "寻水定位在视角左侧，锁定左侧固定保水并以此确定巡逻方向"
                                                       : "寻水定位在视角右侧，锁定右侧固定保水并以此确定巡逻方向");
                        }
                    }
                    const double target_bearing_deg =
                        static_cast<double>(locked_water_side) * kPondWaterSideTargetBearingDeg;
                    const double w_dx = wc->x - cur_feet_x_720;
                    const double w_dy_up = cur_feet_y_720 - wc->y;
                    const double w_bearing = std::atan2(w_dx, w_dy_up) * (180.0 / std::numbers::pi);
                    const double w_signed = w_bearing * static_cast<double>(locked_water_side);
                    const double h_err_deg =
                        std::isfinite(align_heading_rad)
                            ? (std::remainder(align_heading_rad - (-std::numbers::pi * 0.5),
                                              2.0 * std::numbers::pi) *
                               (180.0 / std::numbers::pi))
                            : 180.0;
                    if (moved && locked_water_side != 0 && std::isfinite(align_heading_rad) &&
                        w_signed >= -20.0 && w_signed <= 165.0 && std::abs(h_err_deg) <= 135.0) {
                        if (std::abs(h_err_deg) >= 16.0) {
                            yaw_dx = std::clamp((h_err_deg / deg_per_px) * 0.85, -max_step_dx, max_step_dx);
                        } else {
                            yaw_dx = 0.0;
                        }
                    } else {
                        yaw_dx = compute_pond_water_camera_yaw_dx720(
                            wc->x, wc->y, cur_feet_x_720, cur_feet_y_720,
                            deg_per_px, deadband_deg, max_step_dx, target_bearing_deg);
                    }
                } else if (locked_water_side != 0) {
                    yaw_dx = static_cast<double>(locked_water_side) * 200.0;
                } else if (!moved) {
                    yaw_dx = 200.0;
                } else {
                    break;
                }
                if (std::abs(yaw_dx) < 24.0) break;
                if (!turned_any) {
                    release_sprint_hold(TouchReleaseReason::Interact);
                    detail::emit_info(
                        ctx,
                        std::string("鱼塘视角固定") +
                            (locked_water_side < 0 ? "左侧" : (locked_water_side > 0 ? "右侧" : "前方")) +
                            "保水对齐（drag_dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) + "）");
                }
                (void)stick.drag_camera(yaw_dx, 0.0, 6, 0.014, /*resume_move=*/false);
                apply_camera_yaw_rotation(yaw_dx * deg_per_px);
                align_heading_rad = rotate_pond_angle_by_camera_yaw(align_heading_rad, yaw_dx * deg_per_px);
                turned_any = true;
                ctx.clock->sleep_s(0.10);
                if (pass + 1 < max_passes && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                    auto recap = ctx.frames->capture();
                    if (!recap.ok() || recap.value.empty()) break;
                    align_frame_buf = std::move(recap.value);
                    align_scene_buf = segment_frame(align_frame_buf.view());
                    align_water = pond_scene_water_valid(align_scene_buf)
                                      ? align_scene_buf.water.mask_small.view()
                                      : ImageView{};
                }
            }
            need_water_cam_realign = false;
            water_cam_tracker.reset();
            last_water_cam_align_s = ctx.clock->now_s();
            if (turned_any) {
                just_water_cam_aligned = true;
                after = {};
                continue;
            }
        }
        // 开局尚未建立巡逻方向时，以 locked_water_side（水体在左/右）唯一确定沿白线前进方向：
        // 优先前向（-90°）及四向中满足「水体保持在 locked_water_side 一侧」的干侧 Follow 臂。
        const bool startup_side_mismatch =
            !moved && route.status == RouteStatus::Follow && locked_water_side != 0 &&
            cfg.route_material == "white_line" && !scene_water_view.empty() &&
            !heading_preserves_water_side(
                scene_water_view, geometry, cur_feet, route.heading, locked_water_side, cur_scale);
        if (!moved && (route.status != RouteStatus::Follow || startup_side_mismatch) &&
            cfg.route_material == "white_line") {
            const double side_d = (locked_water_side != 0) ? static_cast<double>(locked_water_side) : 1.0;
            const double kStartupHeadings[6] = {
                -std::numbers::pi * 0.5,
                std::remainder(-std::numbers::pi * 0.5 + side_d * (std::numbers::pi * 0.25), 2.0 * std::numbers::pi),
                std::remainder(-std::numbers::pi * 0.5 - side_d * (std::numbers::pi * 0.25), 2.0 * std::numbers::pi),
                0.0,
                std::numbers::pi,
                std::numbers::pi * 0.5,
            };
            std::optional<LineObservation> fallback_follow;
            bool locked_follow = false;
            for (const double cand_h : kStartupHeadings) {
                auto resolved = observe_pond_route(frame, cand_h, scene);
                if (resolved.status != RouteStatus::Follow) continue;
                if (ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) continue;
                if (locked_water_side == 0 ||
                    heading_preserves_water_side(
                        scene_water_view, geometry, cur_feet, resolved.heading, locked_water_side, cur_scale)) {
                    route = std::move(resolved);
                    heading = route.heading;
                    locked_follow = true;
                    detail::emit_info(ctx, "开局按固定水体侧自动确定脚下白线巡逻方向");
                    break;
                }
                if (!fallback_follow.has_value()) {
                    fallback_follow = std::move(resolved);
                }
            }
            if (!locked_follow && route.status != RouteStatus::Follow && fallback_follow.has_value()) {
                route = std::move(*fallback_follow);
                heading = route.heading;
                detail::emit_info(ctx, "开局自动对齐脚下白线方向，开始沿线巡逻");
            }
        } else if (moved && (fishing_last_tick || just_water_cam_aligned) &&
                   cfg.route_material == "white_line") {
            const double resume_fwd_err_deg =
                (route.status == RouteStatus::Follow)
                    ? std::abs(std::remainder(route.heading - (-std::numbers::pi * 0.5), 2.0 * std::numbers::pi) *
                               (180.0 / std::numbers::pi))
                    : 180.0;
            const bool resume_backward_arm = just_water_cam_aligned && resume_fwd_err_deg > 95.0;
            const bool resume_side_mismatch =
                route.status == RouteStatus::Follow && locked_water_side != 0 && !scene_water_view.empty() &&
                !heading_preserves_water_side(
                    scene_water_view, geometry, cur_feet, route.heading, locked_water_side, cur_scale);
            if (route.status != RouteStatus::Follow || resume_backward_arm || resume_side_mismatch) {
                // 钓后恢复俯视角或停步转镜后，以屏幕正上方 (-90°) 为锚点优先重锁前向干侧白线臂，
                // 杜绝因内部 heading 残留偏差错抓身后回退臂导致原地打转。
                int preferred_sign = (locked_water_side != 0)
                                         ? locked_water_side
                                         : ((pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign);
                if (preferred_sign == 0) {
                    preferred_sign =
                        select_dry_orthogonal_side(scene_water_view, geometry, cur_feet, heading, cur_scale);
                }
                const int first_sign = (preferred_sign != 0) ? preferred_sign : -1;
                const double cand_headings[6] = {
                    -std::numbers::pi * 0.5,
                    std::remainder(-std::numbers::pi * 0.5 + static_cast<double>(first_sign) * (std::numbers::pi * 0.25),
                                   2.0 * std::numbers::pi),
                    std::remainder(-std::numbers::pi * 0.5 - static_cast<double>(first_sign) * (std::numbers::pi * 0.25),
                                   2.0 * std::numbers::pi),
                    heading,
                    std::remainder(-std::numbers::pi * 0.5 + static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                                   2.0 * std::numbers::pi),
                    std::remainder(-std::numbers::pi * 0.5 - static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                                   2.0 * std::numbers::pi),
                };
                std::optional<LineObservation> fallback_follow;
                bool locked_follow = false;
                for (const double cand_h : cand_headings) {
                    auto resolved = observe_pond_route(frame, cand_h, scene);
                    if (resolved.status != RouteStatus::Follow) continue;
                    if (ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) {
                        continue;
                    }
                    if (locked_water_side == 0 ||
                        heading_preserves_water_side(
                            scene_water_view, geometry, cur_feet, resolved.heading, locked_water_side, cur_scale)) {
                        route = std::move(resolved);
                        heading = route.heading;
                        locked_follow = true;
                        detail::emit_info(ctx, "钓后/转视角按固定水体侧重锁白线方向，继续沿线巡逻");
                        break;
                    }
                    if (!fallback_follow.has_value()) {
                        fallback_follow = std::move(resolved);
                    }
                }
                if (!locked_follow && route.status != RouteStatus::Follow && fallback_follow.has_value()) {
                    route = std::move(*fallback_follow);
                    heading = route.heading;
                    detail::emit_info(ctx, "钓后/转视角自动重锁脚下白线方向，继续沿线巡逻");
                }
            }
        }
        just_water_cam_aligned = false;
        // 回线或拐弯垂直回到单条横向/纵向白线时，旧航向与左右双臂夹角约 90°（< 110° 来路剔除阈值），
        // observe_route 会因双臂并存返回 Ambiguous 并跳过所有自救通道。按转向记忆或无水侧探测正交航向：
        // 仅当正交航向能消解为唯一 Follow 臂且前方无水时采纳（360° 满载环与真三岔口仍维持 Ambiguous）。
        if (route.status == RouteStatus::Ambiguous &&
            (returned_from_guide_back || pivot_turn_active || turn_hint_sign != 0 ||
             pivot_lock.lock_sign != 0 || locked_water_side != 0)) {
            int preferred_sign = (locked_water_side != 0)
                                     ? locked_water_side
                                     : ((pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign);
            if (preferred_sign == 0) {
                preferred_sign = select_dry_orthogonal_side(scene_water_view, geometry, cur_feet, heading, cur_scale);
            }
            const int first_sign = (preferred_sign != 0) ? preferred_sign : -1;
            const double cand_headings[2] = {
                std::remainder(heading + static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                               2.0 * std::numbers::pi),
                std::remainder(heading - static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                               2.0 * std::numbers::pi),
            };
            std::optional<LineObservation> fallback_arm;
            bool resolved_locked = false;
            for (const double cand_h : cand_headings) {
                auto resolved = observe_pond_route(frame, cand_h, scene);
                if (resolved.status != RouteStatus::Follow ||
                    ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) {
                    continue;
                }
                if (locked_water_side == 0 ||
                    heading_preserves_water_side(
                        scene_water_view, geometry, cur_feet, resolved.heading, locked_water_side, cur_scale)) {
                    route = std::move(resolved);
                    heading = route.heading;
                    resolved_locked = true;
                    detail::emit_info(ctx, "回线/入线遇双臂歧义，按固定水体侧选定单向前行航向恢复跟线");
                    break;
                }
                if (!fallback_arm.has_value()) {
                    fallback_arm = std::move(resolved);
                }
            }
            if (!resolved_locked && fallback_arm.has_value()) {
                route = std::move(*fallback_arm);
                heading = route.heading;
                detail::emit_info(ctx, "回线/入线遇双臂歧义，已沿无水侧有效航向恢复跟线");
            }
        }
        bool guiding_back = false;
        bool canopy_coasting = false;
        bool bypass_step_active = false;

        // P0-3 停滞自愈阶段 1：已通过遮挡守卫与主世界 HUD 校验，再核验持竿且原方向非临水后执行原位 reseat；
        // 若原方向已临水则跳过盲目重按，直接升级至阶段 2 无水侧正交绕障。
        if (need_stall_reseat) {
            need_stall_reseat = false;
            if (cfg.auto_lock_pitch && water_edge_bridge_steps > 0 &&
                !ctx.should_stop() && !elapsed(ctx, deadline)) {
                release_sprint_hold(TouchReleaseReason::Risk);
                (void)lock_top_down_pitch(ctx, stick, kPondPostFishPitchPasses);
                water_edge_bridge_steps = 0;
                fishing_last_tick = true;
                clear_stale_turn_state();
                clear_motion_anchor();
                reliable_still = 0;
                reliable_still_since = ctx.clock->now_s();
                detail::emit_warn(ctx, "鱼塘失线桥接期间停滞，先重压俯视角恢复脚下白线视野");
                continue;
            }
            const bool rod_ok_for_reseat = frame_rod_equipped.has_value()
                                               ? *frame_rod_equipped
                                               : ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper);
            const bool wet_for_reseat =
                ray_hits_water(scene_water_view, geometry, cur_feet, last_move_angle, cur_scale, false);
            if (rod_ok_for_reseat && !wet_for_reseat) {
                detail::emit_warn(ctx, "鱼塘沿线移动停滞，先执行原位重按左摇杆 (reseat) 尝试恢复推进");
                const double reseat_mag = std::clamp(last_move_mag, 0.86, 1.0);
                if (stick.is_multitouch()) {
                    (void)stick.reseat(last_move_angle, reseat_mag, 0.06);
                } else {
                    release_sprint_hold(TouchReleaseReason::Risk);
                    ctx.clock->sleep_s(0.06);
                }
                stall_heal_stage = StallHealStage::Reseated;
                reseat_guard.begin(ctx.clock->now_s());
                ++stall_reseat_count;
                stall_watchdog.record_short_reseat();
                reliable_still = 0;
                reliable_still_since = ctx.clock->now_s();
                if (stick.is_multitouch()) {
                    set_motion_anchor(frame, scene_water_view, ctx.clock->now_s(), last_move_angle);
                    if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                        ctx.clock->sleep_s(kPondSprintStepDurS);
                    }
                    continue;
                }
                clear_motion_anchor();
            } else if (wet_for_reseat) {
                release_sprint_hold(TouchReleaseReason::Risk);
                stall_heal_stage = StallHealStage::Reseated;
                reseat_guard.begin(ctx.clock->now_s());
                need_stall_bypass_plan = true;
            }
        }

        // P0-3 停滞自愈阶段 2：在 reseat 无效后，基于当前帧 water_mask 选择无水侧正交绕障微步；
        // 若正交两侧均邻水（如贴弯岸/半岛石沿），优先向背水/反向干燥扇区撤离 1-2 步，而非 1.8s 立刻强停。
        if (need_stall_bypass_plan) {
            need_stall_bypass_plan = false;
            reseat_guard.reset();
            const int dry_side = select_dry_orthogonal_side(
                scene_water_view, geometry, cur_feet, last_move_angle, cur_scale);
            const int remaining_budget = std::max(0, kMaxPondObstacleBypassSteps - stall_bypass_steps_total);
            if (dry_side != 0 && remaining_budget > 0) {
                release_sprint_hold(TouchReleaseReason::Risk);
                stall_heal_stage = StallHealStage::Bypassing;
                stall_bypass_side = dry_side;
                stall_bypass_base_angle = last_move_angle;
                stall_bypass_remaining = remaining_budget;
                reliable_still = 0;
                reliable_still_since = ctx.clock->now_s();
                detail::emit_warn(ctx, "鱼塘移动重按后仍停滞，向无水侧正交绕障微步脱困（上限 " +
                                           std::to_string(remaining_budget) + " 步）");
            } else if (remaining_budget > 0 && !stall_bypass_backout_tried) {
                std::optional<double> backout_ang;
                const auto wc = water_mask_centroid_720(scene_water_view, geometry, cur_scale);
                const double feet_x_720 = static_cast<double>(cur_feet.x) / std::max(0.25, cur_scale);
                const double feet_y_720 = static_cast<double>(cur_feet.y) / std::max(0.25, cur_scale);
                const double away_water = wc.has_value()
                                              ? std::atan2(feet_y_720 - wc->y, feet_x_720 - wc->x)
                                              : std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                const double pref_nudge = (locked_water_side != 0) ? static_cast<double>(locked_water_side) : 1.0;
                const double back_candidates[7] = {
                    std::remainder(last_move_angle + pref_nudge * 0.61, 2.0 * std::numbers::pi),
                    std::remainder(last_move_angle - pref_nudge * 0.61, 2.0 * std::numbers::pi),
                    away_water,
                    std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi),
                    std::remainder(away_water + 0.55, 2.0 * std::numbers::pi),
                    std::remainder(away_water - 0.55, 2.0 * std::numbers::pi),
                    std::remainder(last_move_angle + 2.35, 2.0 * std::numbers::pi),
                };
                for (const double cand : back_candidates) {
                    if (!ray_hits_water(scene_water_view, geometry, cur_feet, cand, cur_scale, false)) {
                        backout_ang = cand;
                        break;
                    }
                }
                bool narrow_rim_fallback = false;
                if (!backout_ang.has_value() && !scene.white_line_mask.empty()) {
                    int wl_cnt = 0;
                    for (int y = 0; y < scene.white_line_mask.height(); ++y) {
                        const auto* r = scene.white_line_mask.row(y);
                        for (int x = 0; x < scene.white_line_mask.width(); ++x) wl_cnt += (r[x] > 0);
                    }
                    if (wl_cnt >= 400) {
                        // 窄白线石沿（如池塘与蓝砖下沉庭院夹缝）双侧均被分割判为邻水时，允许沿原路反向撤离 2 步脱困。
                        backout_ang = std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                        narrow_rim_fallback = true;
                    }
                }
                if (backout_ang.has_value()) {
                    release_sprint_hold(TouchReleaseReason::Risk);
                    stall_heal_stage = StallHealStage::Bypassing;
                    stall_bypass_backout_tried = true;
                    stall_bypass_narrow_rim = narrow_rim_fallback;
                    stall_bypass_side = 1;
                    stall_bypass_base_angle = *backout_ang;
                    heading = *backout_ang;
                    stall_bypass_remaining = std::min(2, remaining_budget);
                    reliable_still = 0;
                    reliable_still_since = ctx.clock->now_s();
                    detail::emit_warn(ctx, "正交两侧均邻水，改为背水干燥方向撤离脱困（上限 " +
                                               std::to_string(stall_bypass_remaining) + " 步）");
                } else {
                    release_sprint_hold(TouchReleaseReason::Risk);
                    const int elapsed_ms =
                        static_cast<int>(std::lround((ctx.clock->now_s() - stall_episode_since) * 1000.0));
                    fail("pond_movement_stalled",
                         "连续沿线移动未能造成有效位移，摇杆重按(" + std::to_string(stall_reseat_count) +
                             "次)无效且周边均邻水无法安全绕障，已松开摇杆 [elapsed_ms=" +
                             std::to_string(elapsed_ms) + "]");
                    break;
                }
            } else {
                release_sprint_hold(TouchReleaseReason::Risk);
                const int elapsed_ms =
                    static_cast<int>(std::lround((ctx.clock->now_s() - stall_episode_since) * 1000.0));
                fail("pond_movement_stalled",
                     "连续沿线移动未能造成有效位移，摇杆重按(" + std::to_string(stall_reseat_count) +
                         "次)无效且正交两侧均邻水无法安全绕障，已松开摇杆 [elapsed_ms=" +
                         std::to_string(elapsed_ms) + "]");
                break;
            }
        }

        // 执行有界无水侧正交绕障微步（全部候选角逐一过严格涉水校验，完成后自然回归路线/回线重获）。
        if (stall_bypass_remaining > 0) {
            const bool final_wrap_step = (stall_bypass_remaining == 1) || stall_bypass_backout_tried;
            std::optional<double> chosen_ang;
            if (stall_bypass_backout_tried &&
                (stall_bypass_narrow_rim ||
                 !ray_hits_water(scene_water_view, geometry, cur_feet, stall_bypass_base_angle, cur_scale, false))) {
                chosen_ang = stall_bypass_base_angle;
            } else {
                chosen_ang = pick_dry_bypass_angle(
                    scene_water_view, geometry, cur_feet, stall_bypass_base_angle,
                    stall_bypass_side, final_wrap_step, cur_scale);
            }
            if (chosen_ang.has_value()) {
                LineObservation bypass_obs{};
                bypass_obs.status = RouteStatus::Follow;
                bypass_obs.feet = cur_feet;
                bypass_obs.nearest = cur_feet;
                bypass_obs.angle = *chosen_ang;
                bypass_obs.bend = true;
                bypass_obs.heading = heading;
                bypass_obs.mask = std::move(route.mask);
                route = std::move(bypass_obs);
                bypass_step_active = true;
                --stall_bypass_remaining;
                ++stall_bypass_steps_total;
                stall_watchdog.record_short_bypass_step();
                dead_end_ticks = 0;
                canopy_missing_ticks = 0;
                guide_back_steps = 0;
                guide_back_no_improve = 0;
                last_guide_back_angle.reset();
            } else {
                stall_bypass_remaining = 0;
                stall_heal_stage = StallHealStage::Exhausted;
            }
        }

        if (!bypass_step_active && route.status == RouteStatus::Follow) {
            // P0-2 同位 guide_back -> Follow -> 再撞树 180° 拉锯振荡阻断：
            // 1) 若已发生同位往返（same_spot_ping_pong >= 1）且仍朝向曾受阻旧航向，重估有效航向或进入单次有界绕障；
            // 2) 若 same_spot_ping_pong == 0 仅因一次反向回线回到 Follow，绝不把正常 90° 拐角（已转向或前向存在连续弯臂）
            //    误判成受阻倒车，仅当仍直指受阻旧航向且前方明确涉水或 88..165px 前向白线截断时才重估航向。
            if (returned_from_guide_back && recent_gb_angle.has_value()) {
                const bool retreated_opposite =
                    std::abs(std::remainder(*recent_gb_angle - heading, 2.0 * std::numbers::pi)) > 2.0;
                const bool heading_matches_blocked =
                    blocked_heading_hint.has_value() &&
                    std::abs(std::remainder(route.heading - *blocked_heading_hint, 2.0 * std::numbers::pi)) < 0.70;
                bool forward_blocked_now = false;
                if (retreated_opposite && heading_matches_blocked) {
                    if (ray_hits_water(scene_water_view, geometry, cur_feet, route.angle, cur_scale, false)) {
                        forward_blocked_now = true;
                    } else if (route.bend && cfg.route_material == "white_line") {
                        Image check_wl;
                        if (!scene.white_line_mask.empty() || !scene.soil_mask.empty()) {
                            check_wl = nav::fuse_all_day_white_line_mask(
                                frame, scene.white_line_mask.view(), scene_water_view,
                                ctx.mapper, scene.soil_mask.view());
                        } else {
                            check_wl = nav::extract_adaptive_white_line_ridge(frame, scene_water_view, ctx.mapper);
                        }
                        if (!check_wl.empty() &&
                            !has_forward_route_continuation(check_wl.view(), route.nearest, route.heading, cur_scale)) {
                            forward_blocked_now = true;
                        }
                    }
                }
                const bool should_reevaluate =
                    (same_spot_ping_pong >= 1 && heading_matches_blocked) || forward_blocked_now;
                if (should_reevaluate) {
                    // 单向绕塘不变量：绝不盲目把反向回拉向量 *recent_gb_angle 当作新航向（否则拐角回线后立刻错误 180° 掉头）。
                    // 优先尝试保持水面仍在 locked_water_side 一侧的前向/90° 拐角臂（转角 < 120°）；
                    // 仅在同位往返 >= 2 次（确认为物理死胡同）且无前向拐角臂时，才允许采用反向臂。
                    const int pref_turn =
                        (locked_water_side != 0)
                            ? locked_water_side
                            : ((pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : 1);
                    const double corner_candidates[2] = {
                        std::remainder(heading + static_cast<double>(pref_turn) * (std::numbers::pi * 0.5),
                                       2.0 * std::numbers::pi),
                        std::remainder(heading - static_cast<double>(pref_turn) * (std::numbers::pi * 0.5),
                                       2.0 * std::numbers::pi),
                    };
                    std::optional<LineObservation> best_alt;
                    for (const double cand_h : corner_candidates) {
                        const auto cand_r = observe_pond_route(frame, cand_h, scene);
                        if (cand_r.status != RouteStatus::Follow) continue;
                        if (ray_hits_water(scene_water_view, geometry, cur_feet, cand_r.angle, cur_scale, false)) continue;
                        const double turn_rad =
                            std::abs(std::remainder(cand_r.heading - heading, 2.0 * std::numbers::pi));
                        if (turn_rad >= 2.10) continue; // 严禁 120° 以上误掉头
                        if (!heading_preserves_water_side(scene_water_view, geometry, cur_feet, cand_r.heading,
                                                          locked_water_side, cur_scale)) {
                            continue;
                        }
                        best_alt = cand_r;
                        break;
                    }
                    if (!best_alt.has_value() && same_spot_ping_pong >= 2) {
                        const auto rev_r = observe_pond_route(frame, *recent_gb_angle, scene);
                        if (rev_r.status == RouteStatus::Follow &&
                            !ray_hits_water(scene_water_view, geometry, cur_feet, rev_r.angle, cur_scale, false)) {
                            best_alt = rev_r;
                        }
                    }
                    if (best_alt.has_value() && (!best_alt->bend || same_spot_ping_pong >= 1)) {
                        route = std::move(*best_alt);
                        reset_guide_back_memory();
                        detail::emit_info(ctx, "回线恢复 Follow 沿单向绕塘不变量重选有效拐角航向");
                    } else if (same_spot_ping_pong >= 1 && heading_matches_blocked) {
                        const int remaining_budget =
                            std::max(0, kMaxPondObstacleBypassSteps - stall_bypass_steps_total);
                        if (same_spot_ping_pong == 1 && !ping_pong_bypass_used && remaining_budget > 0) {
                            const int dry_side = select_dry_orthogonal_side(
                                scene_water_view, geometry, cur_feet, route.heading, cur_scale);
                            const auto chosen =
                                (dry_side != 0)
                                    ? pick_dry_bypass_angle(scene_water_view, geometry, cur_feet,
                                                            route.heading, dry_side, /*final_wrap_step=*/false, cur_scale)
                                    : std::nullopt;
                            if (chosen.has_value()) {
                                ping_pong_bypass_used = true;
                                ++same_spot_ping_pong;
                                stall_heal_stage = StallHealStage::Bypassing;
                                stall_bypass_side = dry_side;
                                stall_bypass_base_angle = route.heading;
                                const int planned = std::min(2, remaining_budget);
                                stall_bypass_remaining = planned - 1;
                                route.angle = *chosen;
                                route.bend = true;
                                bypass_step_active = true;
                                ++stall_bypass_steps_total;
                                stall_watchdog.record_short_bypass_step();
                                dead_end_ticks = 0;
                                canopy_missing_ticks = 0;
                                stable_follow_ticks = 0;
                                detail::emit_warn(ctx, "同位回线后旧航向仍受阻，切入无水侧正交绕障避免 180° 拉锯");
                            } else {
                                route.status = RouteStatus::Lost;
                            }
                        } else {
                            route.status = RouteStatus::Lost;
                        }
                    }
                }
            }
        }

        if (!bypass_step_active && route.status == RouteStatus::Follow) {
            dead_end_ticks = 0;
            canopy_missing_ticks = 0;
            water_edge_bridge_steps = 0;
            ++stable_follow_ticks;
            if (locked_water_side == 0 && cfg.route_material == "white_line" && !scene_water_view.empty()) {
                const int dry_now = select_dry_orthogonal_side(
                    scene_water_view, geometry, cur_feet, route.heading, cur_scale);
                if (dry_now != 0) {
                    locked_water_side = -dry_now;
                }
            }
            if (returned_from_guide_back) {
                ++follow_steps_after_gb;
                // 延迟清零回线/振荡守卫：必须持续跟线推进 >=5 步且累计位移 >=60px（或低纹理 >=6 步）才确认已脱离撞障区。
                if ((follow_steps_after_gb >= 5 && follow_progress_after_gb >= 60.0 * cur_scale) ||
                    follow_steps_after_gb >= 6) {
                    reset_guide_back_memory();
                }
            } else {
                guide_back_steps = 0;
                guide_back_no_improve = 0;
                reacquire_steps = 0;
                last_guide_back_angle.reset();
                last_reacquire_angle.reset();
                last_guide_back_dist = std::numeric_limits<double>::infinity();
            }
            const double bearing_deg =
                std::remainder(route.angle - heading, 2.0 * std::numbers::pi) * 180.0 / std::numbers::pi;
            missing_line_guard.observe_follow(bearing_deg);
            const bool legacy_white_line = (cfg.patrol_source == "white_line_legacy");
            pivot_lock.maybe_unlock_aligned(
                bearing_deg, legacy_white_line ? kPondPivotUnlockLegacyDeg : kPondPivotUnlockAlignedDeg);
            if (route.bend && std::abs(bearing_deg) >= 35.0) {
                // 移动端鱼塘 2D 固定俯视模式下启用 pivot_turn_active 降速/松杆；
                // 白线+自动转镜模式直行摇杆已限幅正前 ±18° 且拐角由停步转镜处理，严禁置位 pivot_turn_active
                // 导致每拍仅按 185ms 后强松杆（直行出现走 185ms/停 505ms 的锯齿卡顿）。
                if (!(cfg.route_material == "white_line" && cfg.auto_lock_pitch)) {
                    pivot_turn_active = true;
                }
                const double raw_dx = std::clamp(bearing_deg * 4.5, -240.0, 240.0);
                (void)pivot_lock.resolve_yaw_dx(bearing_deg, raw_dx);
            } else if (pivot_turn_active && std::abs(bearing_deg) <= kPondPivotExitDeg) {
                // #646 转正退出门限 PIVOT_EXIT_DEG = 18°：未转正前保持降速跟线，转正后恢复直道巡航。
                pivot_turn_active = false;
            }
            // #737 摇摆死锁破除：连续小角度左右翻转 >=3 次或原地卡转 >=10 帧且偏角可控时，强制退出 pivot 并清锁。
            if (pivot_escape_guard.observe(pivot_turn_active, bearing_deg)) {
                pivot_turn_active = false;
                pivot_lock.reset();
            }
            if (pivot_lock.lock_sign != 0) {
                turn_hint_sign = pivot_lock.lock_sign;
                turn_hint_ttl = kPondTurnHintDecayFrames;
            } else if (std::abs(bearing_deg) >= 22.0) {
                turn_hint_sign = (bearing_deg >= 0.0) ? 1 : -1;
                turn_hint_ttl = kPondTurnHintDecayFrames;
            } else if (turn_hint_ttl > 0 && --turn_hint_ttl == 0) {
                turn_hint_sign = 0;
            }
        } else if (!bypass_step_active && chain_fish_ready &&
                   (route.status == RouteStatus::Lost || route.status == RouteStatus::End)) {
            // 原地连钓/补食连钓触发帧：眼前已确认有可达鱼影，优先直达找鱼下竿，
            // 严禁被拐角顶点 90° 转镜或失线回线打断（Round 32 t=24.8s 实测浪费 13s）。
            LineObservation chain_obs{};
            chain_obs.status = RouteStatus::Follow;
            chain_obs.feet = cur_feet;
            chain_obs.nearest = cur_feet;
            chain_obs.angle = kHeadingForward;
            chain_obs.heading = kHeadingForward;
            chain_obs.bend = false;
            chain_obs.mask = std::move(route.mask);
            route = std::move(chain_obs);
            dead_end_ticks = 0;
            canopy_missing_ticks = 0;
        } else if (!bypass_step_active && (route.status == RouteStatus::Lost || route.status == RouteStatus::End)) {
            if (missing_line_guard.observe_missing()) {
                pivot_turn_active = false;
                pivot_lock.reset();
            }
            // 若刚从回线回到 Follow 仅推进 <=3 步（或累计位移 <40px）便再次失线，记录同位拉锯计数，阻断撞树死循环。
            if (returned_from_guide_back && follow_steps_after_gb > 0 &&
                (follow_steps_after_gb <= 3 || follow_progress_after_gb < 40.0 * cur_scale)) {
                ++same_spot_ping_pong;
                follow_steps_after_gb = 0;
                follow_progress_after_gb = 0.0;
            }

            Image precomputed_wl;
            if (cfg.route_material == "white_line" &&
                (!scene.white_line_mask.empty() || !scene.soil_mask.empty())) {
                precomputed_wl = nav::fuse_all_day_white_line_mask(
                    frame,
                    scene.white_line_mask.view(),
                    scene_water_view,
                    ctx.mapper,
                    scene.soil_mask.view());
            }

            Image cv_reacquire_wl;
            ImageView reacquire_mask = precomputed_wl.view();
            if (cfg.route_material == "white_line" && reacquire_mask.empty()) {
                cv_reacquire_wl = nav::extract_adaptive_white_line_ridge(frame, scene_water_view, ctx.mapper);
                reacquire_mask = cv_reacquire_wl.view();
            }

            // 前方直臂优先 + 拐角顶点防倒退：
            // 1) 先检查正前方走廊（y < feet-35px, |x-feet| <= 135px）是否已有白线：只要前方有白线或刚转完弯需迈步离开，
            //    严禁转镜、严禁回线倒退，直接摇杆正前（仅 ±18° 居中微调）向前走；
            // 2) 仅当正前方确实已无白线（fwd_arm_px < 15）且脚边仍有垂直侧臂（距线 <=115px）时，
            //    才判定为真 90° 拐角：停步单次校准转镜 90°，并强制接下来至少前向走 2 步离开拐角，彻底杜绝原地左右来回转。
            if (cfg.auto_lock_pitch && cfg.route_material == "white_line" && moved &&
                locked_water_side != 0 && !reacquire_mask.empty()) {
                const int rw = reacquire_mask.width();
                const int rh = reacquire_mask.height();
                const int scan_r = std::max(60, static_cast<int>(std::lround(185.0 * cur_scale)));
                const int x0 = std::max(0, cur_feet.x - scan_r);
                const int x1 = std::min(rw - 1, cur_feet.x + scan_r);
                const int y0 = std::max(0, cur_feet.y - scan_r);
                const int y1 = std::min(rh - 1, cur_feet.y + scan_r);
                const double fwd_y_near = -35.0 * cur_scale;
                const double fwd_x_half = 135.0 * cur_scale;
                const double arm_x_min = 60.0 * cur_scale;
                const double arm_y_max = 90.0 * cur_scale;
                double min_d2 = 1e18;
                int fwd_arm_px = 0;
                double fwd_sum_x = 0.0;
                double fwd_sum_y = 0.0;
                int left_arm_px = 0;
                int right_arm_px = 0;
                for (int yy = y0; yy <= y1; yy += 3) {
                    const std::uint8_t* mrow = reacquire_mask.row(yy);
                    const double dy = static_cast<double>(yy - cur_feet.y);
                    const bool in_fwd_y = (dy <= fwd_y_near);
                    const bool in_arm_y = (std::abs(dy) <= arm_y_max);
                    for (int xx = x0; xx <= x1; xx += 3) {
                        if (mrow[xx] == 0) continue;
                        const double dx = static_cast<double>(xx - cur_feet.x);
                        const double d2 = dx * dx + dy * dy;
                        if (d2 < min_d2) min_d2 = d2;
                        if (in_fwd_y && std::abs(dx) <= fwd_x_half) {
                            ++fwd_arm_px;
                            fwd_sum_x += static_cast<double>(xx);
                            fwd_sum_y += static_cast<double>(yy);
                        }
                        if (in_arm_y) {
                            if (dx <= -arm_x_min) ++left_arm_px;
                            else if (dx >= arm_x_min) ++right_arm_px;
                        }
                    }
                }
                const double min_wl_dist_720 = std::sqrt(min_d2) / std::max(0.25, cur_scale);
                if (fwd_arm_px >= 15 || (post_turn_forward_steps > 0 && min_wl_dist_720 <= 160.0)) {
                    double steer_ang = kHeadingForward;
                    Point tgt_pt = cur_feet;
                    if (fwd_arm_px >= 15) {
                        tgt_pt = Point{static_cast<int>(std::lround(fwd_sum_x / fwd_arm_px)),
                                       static_cast<int>(std::lround(fwd_sum_y / fwd_arm_px))};
                        const double raw_ang = std::atan2(
                            static_cast<double>(tgt_pt.y - cur_feet.y),
                            static_cast<double>(tgt_pt.x - cur_feet.x));
                        const double err_deg = std::clamp(
                            std::remainder(raw_ang - kHeadingForward, 2.0 * std::numbers::pi) *
                                (180.0 / std::numbers::pi),
                            -18.0, 18.0);
                        steer_ang = kHeadingForward + err_deg * (std::numbers::pi / 180.0);
                    }
                    LineObservation fwd_obs{};
                    fwd_obs.status = RouteStatus::Follow;
                    fwd_obs.feet = cur_feet;
                    fwd_obs.nearest = tgt_pt;
                    fwd_obs.angle = steer_ang;
                    fwd_obs.heading = kHeadingForward;
                    fwd_obs.bend = false;
                    fwd_obs.mask = std::move(route.mask);
                    route = std::move(fwd_obs);
                    dead_end_ticks = 0;
                    canopy_missing_ticks = 0;
                } else if (min_wl_dist_720 <= 115.0 && post_turn_forward_steps == 0 &&
                           ctx.clock->now_s() >= corner_turn_cooldown_until_s) {
                    int turn_sign = -locked_water_side;
                    if (left_arm_px >= 10 && static_cast<double>(left_arm_px) >= static_cast<double>(right_arm_px) * 1.35) {
                        turn_sign = -1;
                    } else if (right_arm_px >= 10 && static_cast<double>(right_arm_px) >= static_cast<double>(left_arm_px) * 1.35) {
                        turn_sign = 1;
                    }
                    const double turn_deg = static_cast<double>(turn_sign) * 90.0;
                    const double yaw_dx = pond_corner_yaw_dx(turn_deg);
                    const double now_c = ctx.clock->now_s();
                    ++running_mode_backward_blocks;
                    release_sprint_hold(TouchReleaseReason::Interact);
                    last_corner_turn_sign = turn_sign;
                    last_corner_turn_s = now_c;
                    corner_turn_burst_steps = 1;
                    corner_turn_burst_deg = 90.0;
                    post_turn_forward_steps = 3;
                    detail::emit_info(
                        ctx,
                        std::string("拐角顶点前方无白线，停步一次性转镜 90°（距线 ") +
                            std::to_string(static_cast<int>(std::lround(min_wl_dist_720))) +
                            "px，前=" + std::to_string(fwd_arm_px) +
                            " 左=" + std::to_string(left_arm_px) +
                            " 右=" + std::to_string(right_arm_px) +
                            "，dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) + "）");
                    (void)stick.drag_camera(yaw_dx, 0.0, 8, 0.012, /*resume_move=*/false);
                    apply_camera_yaw_rotation(turn_deg);
                    fail_skip_zone.clear();
                    const double post_turn_now_s = ctx.clock->now_s();
                    last_corner_turn_s = post_turn_now_s;
                    corner_turn_cooldown_until_s = post_turn_now_s + 1.20;
                    last_water_cam_align_s = post_turn_now_s;
                    need_water_cam_realign = false;
                    water_cam_tracker.reset();
                    ctx.clock->sleep_s(0.04);
                    continue;
                }
            }

            // #578 + #646 拐弯冲出草地脱线重获（独立门控 reacquire_steps < kMaxOfftrackReacquireSteps，
            // 仅在已建立有效巡逻移动 moved==true 后允许触发，严禁开局首帧尚未确认路线时盲追远处亮边/路缘）。
            const int preferred_turn_sign =
                (pivot_lock.lock_sign != 0)
                    ? pivot_lock.lock_sign
                    : ((turn_hint_sign != 0) ? turn_hint_sign : locked_water_side);
            if (turn_hint_ttl > 0 && --turn_hint_ttl == 0) {
                turn_hint_sign = 0;
            }
            if (moved && cfg.route_material == "white_line" && reacquire_steps < kMaxOfftrackReacquireSteps &&
                !reacquire_mask.empty()) {
                if (const auto reacquire = check_offtrack_reacquire(
                        reacquire_mask, cur_feet, cur_scale, heading,
                        preferred_turn_sign, ctx.mapper);
                    reacquire.has_value() && reacquire->found &&
                    reacquire->dist_to_line_px > 110.0 * cur_scale) {
                    const bool reversal =
                        last_reacquire_angle.has_value() &&
                        std::abs(std::remainder(reacquire->angle - *last_reacquire_angle, 2.0 * std::numbers::pi)) >
                            kGuideBackMaxReversalRad;
                    if (!reversal) {
                        LineObservation synthetic{};
                        synthetic.status = RouteStatus::Follow;
                        synthetic.feet = cur_feet;
                        synthetic.nearest = reacquire->target_xy;
                        synthetic.angle = reacquire->angle;
                        synthetic.bend = true;
                        synthetic.heading = heading;
                        synthetic.mask = std::move(route.mask);
                        route = std::move(synthetic);
                        guiding_back = true;
                        ++reacquire_steps;
                        dead_end_ticks = 0;
                        canopy_missing_ticks = 0;
                        stable_follow_ticks = 0;
                        last_reacquire_angle = reacquire->angle;
                        (void)pivot_lock.resolve_yaw_dx(
                            reacquire->bearing_deg,
                            std::clamp(reacquire->bearing_deg * 2.5, -240.0, 240.0));
                        detail::emit_info(ctx, "拐弯冲出草地脱线重获（距线约 " +
                                                   std::to_string(static_cast<int>(std::lround(reacquire->dist_to_line_px))) +
                                                   "px，横向臂 " +
                                                   std::to_string(static_cast<int>(std::lround(reacquire->reach_px))) +
                                                   "px）");
                    }
                }
            }

            // P0-2 树冠短遮挡前向短惯性前冲（对齐上游 missing_ticks <= 6）：
            // 仅在稳定跟线后突发 Lost、未停滞、未发生同位拉锯、无模糊遮挡、全图仍具白线/耕土上下文时启用。
            if (!guiding_back && cfg.route_material == "white_line" && route.status == RouteStatus::Lost &&
                (stable_follow_ticks >= 2 || canopy_missing_ticks > 0) &&
                canopy_missing_ticks < kMaxCanopyInertiaTicks &&
                reliable_still == 0 && same_spot_ping_pong == 0 &&
                frame_rod_equipped.value_or(true)) {
                const bool has_route_context =
                    (!reacquire_mask.empty() && count_nonzero(reacquire_mask) > 0) ||
                    scene.soil_px > 0 ||
                    (!route.mask.empty() && count_nonzero(route.mask.view()) > 0);
                if (has_route_context) {
                    LineObservation inertia{};
                    inertia.status = RouteStatus::Follow;
                    inertia.feet = cur_feet;
                    inertia.nearest = cur_feet;
                    inertia.angle = heading;
                    inertia.bend = true;
                    inertia.heading = heading;
                    inertia.mask = std::move(route.mask);
                    route = std::move(inertia);
                    canopy_coasting = true;
                    ++canopy_missing_ticks;
                    dead_end_ticks = 0;
                    if (canopy_missing_ticks == 1) {
                        detail::emit_info(ctx, "树冠短暂遮挡白线，启用前向短惯性滑步穿越遮挡");
                    }
                }
            }

            // 上游 PR #517：抛竿退岸或真正远离白线（>110px）时才触发安全回线引导，严禁在拐角近线处往回倒退。
            if (!guiding_back && !canopy_coasting && guide_back_steps < kMaxGuideBackSteps &&
                same_spot_ping_pong < 2 &&
                (route.status == RouteStatus::Lost ||
                 (route.status == RouteStatus::End && (!moved || fishing_last_tick || guide_back_steps > 0)))) {
                const GuideBackConfig loose_wl_cfg{420.0, 110.0, 120};
                const GuideBackConfig near_cfg{420.0, 12.0, 120};
                const bool use_loose_wl = (moved && cfg.route_material == "white_line");
                std::string gb_src = "nn";
                auto gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                             cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                             precomputed_wl.view(),
                                             use_loose_wl ? loose_wl_cfg : GuideBackConfig{});
                if (!gb.has_value() && !precomputed_wl.empty() && !use_loose_wl) {
                    gb_src = "nn_near";
                    gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                            cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                            precomputed_wl.view(), near_cfg);
                }
                if (!gb.has_value() && cfg.route_material == "white_line" && !precomputed_wl.empty()) {
                    gb_src = "cv";
                    gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                            cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                            ImageView{},
                                            use_loose_wl ? loose_wl_cfg : GuideBackConfig{});
                    if (!gb.has_value() && !use_loose_wl) {
                        gb_src = "cv_near";
                        gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                                cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                                ImageView{}, near_cfg);
                    }
                }
                if (gb.has_value()) {
                    const bool reversal =
                        guide_back_steps > 0 &&
                        last_guide_back_angle.has_value() &&
                        std::abs(std::remainder(gb->angle - *last_guide_back_angle, 2.0 * std::numbers::pi)) >
                            kGuideBackMaxReversalRad;
                    const bool backward_pull =
                        use_loose_wl &&
                        std::abs(std::remainder(gb->angle - kHeadingForward, 2.0 * std::numbers::pi)) > 2.00;
                    const bool stalled_dist =
                        guide_back_steps > 0 && gb->dist_px >= last_guide_back_dist - 3.0 * cur_scale;
                    const int next_no_improve = stalled_dist ? (guide_back_no_improve + 1) : 0;
                    const bool m14 = !scene_water_view.empty() &&
                                     mask_at(scene_water_view, geometry,
                                             offset_point_along(gb->synthetic.feet, gb->angle, 14.0, cur_scale));
                    const bool m27 = !scene_water_view.empty() &&
                                     mask_at(scene_water_view, geometry,
                                             offset_point_along(gb->synthetic.feet, gb->angle, 27.0, cur_scale));
                    const bool m_tgt = !scene_water_view.empty() &&
                                       mask_at(scene_water_view, geometry, gb->target);
                    const bool m_back = !scene_water_view.empty() &&
                                        mask_at(scene_water_view, geometry,
                                                offset_point_along(gb->synthetic.feet, gb->angle + std::numbers::pi,
                                                                   27.0, cur_scale));
                    const bool stepping_away_from_water =
                        m_back && !m_tgt && gb->dist_px <= 185.0 * cur_scale;
                    const bool wet_ahead =
                        (cfg.route_material != "white_line") && (m_tgt || (m27 && !stepping_away_from_water));
                    last_gb_diag = gb_src + ":d=" + std::to_string(static_cast<int>(std::lround(gb->dist_px))) +
                                   ",tgt=(" + std::to_string(gb->target.x) + "," + std::to_string(gb->target.y) + ")" +
                                   ",w14=" + std::to_string(m14 ? 1 : 0) +
                                   ",w27=" + std::to_string(m27 ? 1 : 0) +
                                   ",wt=" + std::to_string(m_tgt ? 1 : 0) +
                                   ",wb=" + std::to_string(m_back ? 1 : 0) +
                                   ",rev=" + std::to_string(reversal ? 1 : 0) +
                                   ",bk=" + std::to_string(backward_pull ? 1 : 0) +
                                   ",ni=" + std::to_string(next_no_improve);
                    PETIT_DBG_LOG(ctx, "[鱼塘回线] " + last_gb_diag);
                    const bool near_line_stalled =
                        guide_back_steps >= 2 && stalled_dist && gb->dist_px <= 36.0 * cur_scale;
                    if (!reversal && !backward_pull && !near_line_stalled && next_no_improve < 4 && !wet_ahead) {
                        double exec_gb_angle = gb->angle;
                        if (next_no_improve >= 2) {
                            const double tan_a =
                                std::remainder(gb->angle + std::numbers::pi * 0.5, 2.0 * std::numbers::pi);
                            const double tan_b =
                                std::remainder(gb->angle - std::numbers::pi * 0.5, 2.0 * std::numbers::pi);
                            const bool dry_a = !ray_hits_water(scene_water_view, geometry, cur_feet, tan_a, cur_scale, false);
                            const bool dry_b = !ray_hits_water(scene_water_view, geometry, cur_feet, tan_b, cur_scale, false);
                            const double align_a =
                                std::abs(std::remainder(tan_a - heading, 2.0 * std::numbers::pi));
                            const double align_b =
                                std::abs(std::remainder(tan_b - heading, 2.0 * std::numbers::pi));
                            if (dry_a && !dry_b) {
                                exec_gb_angle = tan_a;
                            } else if (dry_b && !dry_a) {
                                exec_gb_angle = tan_b;
                            } else if (next_no_improve == 2) {
                                exec_gb_angle = (align_a <= align_b) ? tan_a : tan_b;
                            } else {
                                exec_gb_angle = (align_a <= align_b) ? tan_b : tan_a;
                            }
                            gb->synthetic.angle = exec_gb_angle;
                            detail::emit_info(ctx, "回线直行连续受阻（ni=" + std::to_string(next_no_improve) +
                                                       "），改沿护栏切线侧移脱困");
                        }
                        const bool retreating_opposite =
                            std::abs(std::remainder(exec_gb_angle - heading, 2.0 * std::numbers::pi)) > 2.0;
                        route = std::move(gb->synthetic);
                        guiding_back = true;
                        ++guide_back_steps;
                        guide_back_no_improve = next_no_improve;
                        last_guide_back_angle = gb->angle;
                        last_guide_back_dist = gb->dist_px;
                        returned_from_guide_back = true;
                        follow_steps_after_gb = 0;
                        follow_progress_after_gb = 0.0;
                        recent_gb_angle = exec_gb_angle;
                        if (retreating_opposite) {
                            blocked_heading_hint = heading;
                        }
                        stable_follow_ticks = 0;
                        canopy_missing_ticks = 0;
                        detail::emit_info(ctx, "偏离鱼塘路线，启动安全回线引导（来源=" + gb_src + "，距线约 " +
                                                   std::to_string(static_cast<int>(std::lround(gb->dist_px))) +
                                                   "px，第 " + std::to_string(guide_back_steps) + "/" +
                                                   std::to_string(kMaxGuideBackSteps) + " 步）");
                    } else {
                        detail::emit_warn(ctx, "[鱼塘回线被拒] " + last_gb_diag);
                    }
                } else {
                    last_gb_diag = "nullopt";
                    PETIT_DBG_LOG(ctx, "[鱼塘回线] nullopt (precomputed_empty=" +
                                           std::to_string(precomputed_wl.empty() ? 1 : 0) + ")");
                }
            }

            // 浓密树冠遮挡白线桥接：已建立巡逻且 ONNX 水面清晰可见，但白线被树冠完全盖住时，
            // 临时借用贴岸水缘寻路（water_edge，上限 12 步且严格防涉水）顺岸穿过树荫并自动重接白线。
            if (!guiding_back && !canopy_coasting && moved && scene.from_onnx &&
                !scene_water_view.empty() && cfg.route_material == "white_line" &&
                (route.status == RouteStatus::Lost || route.status == RouteStatus::End) &&
                water_edge_bridge_steps < 12) {
                auto we = observe_water_edge_route(frame, scene_water_view, *ctx.mapper, heading, locked_water_side);
                if (we.observation.status == RouteStatus::Follow &&
                    !ray_hits_water(scene_water_view, geometry, cur_feet, we.observation.angle, cur_scale, false)) {
                    route = std::move(we.observation);
                    canopy_coasting = true;
                    ++water_edge_bridge_steps;
                    dead_end_ticks = 0;
                    if (water_edge_bridge_steps == 1) {
                        detail::emit_info(ctx, "树冠大面积遮挡白线，临时沿池塘水缘桥接穿越树荫");
                    }
                }
            }
        }
        if (route.status != RouteStatus::Follow) {
            release_sprint_hold(TouchReleaseReason::NormalHold);
            clear_motion_anchor();
            reliable_still = 0;
            stable_follow_ticks = 0;
            canopy_missing_ticks = 0;
            if (inner_bank_enabled && last_inner_bank_rejoin_dx_720 != 0) {
                if (inner_bank_route.attempts < kInnerBankMaxRejoinAttempts) {
                    const double strafe_ang = (last_inner_bank_rejoin_dx_720 > 0) ? 0.0 : std::numbers::pi;
                    const double strafe_dur = std::clamp(
                        std::abs(static_cast<double>(last_inner_bank_rejoin_dx_720)) / kInnerBankWalkPxPerSec + 0.05,
                        0.14, 0.45);
                    if (stick.step_move(strafe_ang, 0.68, strafe_dur, /*release_after=*/true)) {
                        ++inner_bank_route.attempts;
                        detail::emit_info(
                            ctx, "分段环塘内岸检测到塘间岔路，干地向内横移恢复（第 " +
                                     std::to_string(inner_bank_route.attempts) + "/" +
                                     std::to_string(kInnerBankMaxRejoinAttempts) + " 次，dx=" +
                                     std::to_string(last_inner_bank_rejoin_dx_720) + "px）");
                        if (!ctx.should_stop()) ctx.clock->sleep_s(0.08);
                        route_lost_frames = 0;
                        continue;
                    }
                    if (ctx.should_stop()) break;
                } else {
                    emit_stuck_shot(ctx, "pond_inner_bank_junction_stuck", "rejoin_exhausted", nullptr, &shot_throttle);
                    fail("pond_inner_bank_junction_stuck",
                         "分段环塘内岸连续 " + std::to_string(kInnerBankMaxRejoinAttempts) +
                             " 次岔路恢复未返回主岸，已安全停机");
                    break;
                }
            }
            if (route.status == RouteStatus::End) {
                route_lost_frames = 0;
                if (++dead_end_ticks < kPondDeadEndConfirmTicks) {
                    ctx.clock->sleep_s(0.13);
                    continue;
                }
                const int rc = handle_net_boundary(/*require_visual_hint=*/false);
                if (rc < 0) break;
                if (rc > 0) continue;
                if (moved && !fishing_last_tick) {
                    out.message = "白线/铺路尽头，已停步";
                } else {
                    if (!moved) {
                        int wl_nz = 0;
                        if (!scene.white_line_mask.empty()) {
                            const auto* d = scene.white_line_mask.data();
                            const std::size_t n = static_cast<std::size_t>(scene.white_line_mask.width()) *
                                                  static_cast<std::size_t>(scene.white_line_mask.height());
                            for (std::size_t i = 0; i < n; ++i) {
                                if (d[i] != 0) ++wl_nz;
                            }
                        }
                        detail::emit_info(ctx, "[鱼塘开局诊断] status=End onnx=" +
                                                   std::to_string(scene.from_onnx ? 1 : 0) +
                                                   " wl_px=" + std::to_string(wl_nz) +
                                                   " soil_px=" + std::to_string(scene.soil_px) +
                                                   " water_px=" + std::to_string(scene.water_px) +
                                                   " gb=" + last_gb_diag);
                        detail::emit_warn(ctx, "开局未能识别脚下路线（当前材质=" + cfg.route_material +
                                                   "）：请确认路线材质与地面一致（如柏油路需选城市柏油路），并站上路线对准前方");
                    }
                    emit_stuck_shot(ctx, "pond_route_end_lost", moved ? "post_move" : "startup", nullptr, &shot_throttle);
                    fail("pond_route_lost", "未能重新确认脚下路线，请站上路线并对准前方后重试");
                }
                break;
            }
            dead_end_ticks = 0;
            if (++route_lost_frames < kMaxLostFrames) {
                ctx.clock->sleep_s(0.13);
                continue;
            }
            const int rc = handle_net_boundary(/*require_visual_hint=*/false);
            if (rc < 0) break;
            if (rc > 0) continue;
            if (moved && cfg.auto_lock_pitch && post_move_lost_recoveries < tuning.post_move_lost_recoveries &&
                !ctx.should_stop() && !elapsed(ctx, deadline)) {
                ++post_move_lost_recoveries;
                route_lost_frames = 0;
                guide_back_steps = 0;
                guide_back_no_improve = 0;
                last_guide_back_angle.reset();
                // 90° 尖角处旧 heading 常指向拐角外侧水面导致连续失线：置位 fishing_last_tick 触发下一帧
                // 干侧正交白线臂重锁（保持 locked_water_side 单向巡塘），避免站在线上却 3 次失线强停。
                fishing_last_tick = true;
                clear_stale_turn_state();
                release_sprint_hold(TouchReleaseReason::Risk);
                if (pond_scene_water_valid(scene)) {
                    // 画面水面仍清晰可见时，镜头俯角正常：优先直接朝可见白线最近像素跨步回线，
                    // 避免角色钓完鱼停在岸边石坎上却沿旧 heading 原地撞墙/撞瀑布隔断连续失线。
                    const double cur_scale = ctx.mapper->scale();
                    const ImageView rec_water = scene.water.mask_small.view();
                    double step_ang = heading;
                    bool found_dry = false;
                    if (cfg.route_material == "white_line" && !scene.white_line_mask.empty()) {
                        const auto& wl = scene.white_line_mask;
                        const int mw = wl.width();
                        const int mh = wl.height();
                        if (mw > 0 && mh > 0) {
                            const double sx = static_cast<double>(geometry.width) / static_cast<double>(mw);
                            const double sy = static_cast<double>(geometry.height) / static_cast<double>(mh);
                            const double fx = static_cast<double>(route.feet.x);
                            const double fy = static_cast<double>(route.feet.y);
                            double best_d2 = 1e18;
                            double best_x = fx;
                            double best_y = fy;
                            const auto* d = wl.data();
                            for (int y = 0; y < mh; ++y) {
                                const auto* row = d + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
                                for (int x = 0; x < mw; ++x) {
                                    if (row[x] == 0) continue;
                                    const double gx = (static_cast<double>(x) + 0.5) * sx;
                                    const double gy = (static_cast<double>(y) + 0.5) * sy;
                                    const double dx = gx - fx;
                                    const double dy = gy - fy;
                                    const double d2 = dx * dx + dy * dy;
                                    if (d2 >= (18.0 * cur_scale) * (18.0 * cur_scale) && d2 < best_d2) {
                                        best_d2 = d2;
                                        best_x = gx;
                                        best_y = gy;
                                    }
                                }
                            }
                            if (best_d2 < 1e17) {
                                step_ang = std::atan2(best_y - fy, best_x - fx);
                                if (post_move_lost_recoveries >= 3) {
                                    const double jitter = (post_move_lost_recoveries % 2 == 0) ? 0.55 : -0.55;
                                    step_ang = std::remainder(step_ang + jitter, 2.0 * std::numbers::pi);
                                }
                                found_dry = true;
                            }
                        }
                    }
                    if (!found_dry) {
                        const auto wc = compute_weighted_water_centroid_720(
                            rec_water, geometry, cur_scale,
                            static_cast<double>(route.feet.x) / std::max(0.25, cur_scale),
                            static_cast<double>(route.feet.y) / std::max(0.25, cur_scale));
                        if (wc.has_value()) {
                            const double away_water = std::atan2(
                                static_cast<double>(route.feet.y) / std::max(0.25, cur_scale) - wc->y,
                                static_cast<double>(route.feet.x) / std::max(0.25, cur_scale) - wc->x);
                            const double offset = (post_move_lost_recoveries % 3 == 1)
                                                      ? 0.0
                                                      : ((post_move_lost_recoveries % 3 == 2) ? 0.70 : -0.70);
                            step_ang = std::remainder(away_water + offset, 2.0 * std::numbers::pi);
                            found_dry = !ray_hits_water(rec_water, geometry, route.feet, step_ang, cur_scale, false);
                        }
                    }
                    if (!found_dry) {
                        for (const double delta : {0.0, std::numbers::pi * 0.5, -std::numbers::pi * 0.5, std::numbers::pi}) {
                            const double cand = std::remainder(heading + delta, 2.0 * std::numbers::pi);
                            if (!ray_hits_water(rec_water, geometry, route.feet, cand, cur_scale, false)) {
                                step_ang = cand;
                                found_dry = true;
                                break;
                            }
                        }
                    }
                    if (found_dry) {
                        const double rec_dur = (post_move_lost_recoveries >= 2) ? 0.42 : 0.34;
                        (void)stick.step_move(step_ang, 0.70, rec_dur, /*release_after=*/true);
                    }
                    clear_motion_anchor();
                    detail::emit_warn(ctx, "巡逻途中短暂失线（第 " + std::to_string(post_move_lost_recoveries) +
                                               "/6 次），水面清晰已朝白线/干侧跨步重锁白线");
                } else {
                    (void)lock_top_down_pitch(ctx, stick, kPondPostFishPitchPasses);
                    need_water_cam_realign = true;
                    water_cam_tracker.reset();
                    clear_motion_anchor();
                    detail::emit_warn(ctx, "巡逻途中短暂失线（第 " + std::to_string(post_move_lost_recoveries) +
                                               "/6 次），已重置旧航向并重压俯视角恢复脚下白线");
                }
                continue;
            }
            // 对齐 PR #828：宣告白线丢失前绕过冷却复查社交/引导/领奖弹窗，确认 HUD 恢复后重置寻线。
            if (!retried_line_loss_popup && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                retried_line_loss_popup = true;
                auto fresh = ctx.frames->capture();
                if (fresh.ok() && frame_geometry_ok(ctx, fresh.value.view(), geometry, safe)) {
                    const auto fv = fresh.value.view();
                    const bool had_popup =
                        detect_friend_summary_popup(fv, *ctx.mapper).has_value() ||
                        detail::has_center_guide_modal_cue(fv, *ctx.mapper) ||
                        !ctx.hud_probe->is_idle_hud(fv, *ctx.mapper) ||
                        detail::is_blurred_rod_occluded(*ctx.hud_probe, fv, *ctx.mapper);
                    if (had_popup && try_mobile_safe_overlay_dismiss(ctx, stick, fv, /*allow_corner_skip=*/true)) {
                        // 连续两帧复核（间隔 100ms），确认弹窗彻底关闭且主世界钓鱼界面恢复后再重置丢线保护。
                        ctx.clock->sleep_s(0.20);
                        auto v1 = ctx.frames->capture();
                        if (!ctx.should_stop() && v1.ok()) {
                            ctx.clock->sleep_s(0.10);
                        }
                        auto v2 = (!ctx.should_stop() && v1.ok()) ? ctx.frames->capture() : Result<Image>{};
                        const auto hud_restored = [&](const Result<Image>& cap) {
                            if (!cap.ok() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) return false;
                            const auto v = cap.value.view();
                            return !detect_friend_summary_popup(v, *ctx.mapper).has_value() &&
                                   !detail::has_center_guide_modal_cue(v, *ctx.mapper) &&
                                   ctx.hud_probe->is_idle_hud(v, *ctx.mapper) &&
                                   !detail::is_blurred_rod_occluded(*ctx.hud_probe, v, *ctx.mapper);
                        };
                        if (hud_restored(v1) && hud_restored(v2)) {
                            route_lost_frames = 0;
                            dead_end_ticks = 0;
                            popup_state.reset_after_overlay();
                            detail::emit_info(ctx, "白线丢失前检测到弹窗，已关闭并重新寻找白线");
                            continue;
                        }
                        detail::emit_info(ctx, "弹窗处理后尚未确认钓鱼界面恢复，保留丢线保护");
                    }
                }
            }
            if (!moved) {
                int wl_nz = 0;
                if (!scene.white_line_mask.empty()) {
                    const auto* d = scene.white_line_mask.data();
                    const std::size_t n = static_cast<std::size_t>(scene.white_line_mask.width()) *
                                                  static_cast<std::size_t>(scene.white_line_mask.height());
                    for (std::size_t i = 0; i < n; ++i) {
                        if (d[i] != 0) ++wl_nz;
                    }
                }
                detail::emit_info(ctx, "[鱼塘开局诊断] status=" +
                                           std::string(route.status == RouteStatus::Ambiguous ? "Ambiguous" : "Lost") +
                                           " onnx=" + std::to_string(scene.from_onnx ? 1 : 0) +
                                           " wl_px=" + std::to_string(wl_nz) +
                                           " soil_px=" + std::to_string(scene.soil_px) +
                                           " water_px=" + std::to_string(scene.water_px) +
                                           " gb=" + last_gb_diag);
                detail::emit_warn(ctx, "开局未能识别脚下路线（当前材质=" + cfg.route_material +
                                           "）：请确认路线材质与地面一致（如柏油路需选城市柏油路），并站上路线对准前方");
            }
            emit_stuck_shot(ctx, route.status == RouteStatus::Ambiguous ? "pond_route_ambiguous" : "pond_route_lost",
                            moved ? "post_move" : "startup", nullptr, &shot_throttle);
            fail(route.status == RouteStatus::Ambiguous ? "pond_route_ambiguous" : "pond_route_lost",
                 route.status == RouteStatus::Ambiguous
                     ? "脚下白线出现多分支歧义，未能确认唯一前进方向，请对准单一前进路线后重试"
                     : "未能重新确认脚下路线，请站上路线并对准前方后重试");
            break;
        }
        route_lost_frames = 0;
        retried_line_loss_popup = false;
        dead_end_ticks = 0;
        if (!guiding_back) {
            fishing_last_tick = false;
            post_move_lost_recoveries = 0;
        }

        if (pending_low_texture_verify) {
            const double scale = ctx.mapper->scale();
            const bool route_progressed =
                has_prev_route &&
                (distance(route.nearest, prev_nearest) >= 2.0 * scale ||
                 std::abs(std::remainder(route.heading - prev_heading, 2.0 * std::numbers::pi)) >= 0.03);
            if (route_progressed) {
                low_texture_steps = 0;
            } else if (++low_texture_steps > kMaxLowTextureFallbackSteps) {
                fail("pond_motion_unverified", "低纹理路段连续推进未确认进展，已停止推进");
                break;
            }
        }

        const bool rod_equipped_now = frame_rod_equipped.has_value()
                                          ? *frame_rod_equipped
                                          : ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper);
        if (!rod_equipped_now) {
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            // #547 半透明/模糊月卡/季卡遮挡复核：曾确认手持钓竿且工具栏仍可见却脱竿时，先尝试移动端安全关闭/跳过钮。
            if (rod_seen_once &&
                try_mobile_safe_overlay_dismiss(ctx, stick, frame, /*allow_corner_skip=*/true)) {
                rod_select_attempted = false;
                popup_state.reset_after_overlay();
                continue;
            }
            if (rod_select_attempted) {
                fail("pond_rod_unverified", "无法确认手持钓竿或处于空闲状态");
                break;
            }
            detail::ensure_rod_equipped(ctx, frame);
            rod_select_attempted = true;
            // 修复 [M-07]：切竿后等待 0.35s 结算切竿动画，避免下一帧立刻误报未装备。
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                ctx.clock->sleep_s(0.35);
            }
            continue;
        }
        // 修复 [M-07]：确认已装备钓竿后复位尝试标志，后续意外脱竿仍可正常重装。
        rod_select_attempted = false;
        rod_seen_once = true;
        popup_state.blurred_rod_occluded_streak = 0;

        const double pond_det_t0 = ctx.clock->now_s();
        const bool chain_ready_now = chain_fish_ready;
        chain_fish_ready = false;
        const ImageView feet_route_mask =
            !route.mask.empty() ? route.mask.view() : scene.white_line_mask.view();
        const bool feet_wet_for_fish =
            feet_truly_wet_wl(scene, feet_route_mask, route.feet, ctx.mapper->scale(), cfg);
        // 解除 guiding_back / pivot_turn_active / canopy_coasting 对找鱼的屏蔽（可由热重载配置切换），避免弯道或回线时路过满塘鱼影视而不见。
        // 原地连钓触发帧角色仍站在刚上鱼的干燥岸位，放行本帧直接找鱼，避免先被回线步走离池塘背对水面。
        const bool allow_fish_search =
            !tuning.running_mode &&
            (!feet_wet_for_fish || chain_ready_now) && !bypass_step_active && !skip_search_once &&
            pond_scene_water_valid(scene) &&
            (chain_ready_now || tuning.allow_fish_during_turn ||
             (!guiding_back && !pivot_turn_active && !canopy_coasting));
        auto candidates = allow_fish_search
                              ? pond_fish(ctx, cfg, frame, scene, route.feet, route.mask.view(), /*confirming=*/false)
                              : std::vector<FishShadow>{};
        const double pond_det_s = std::max(0.0, ctx.clock->now_s() - pond_det_t0);
        if (allow_fish_search) {
            funnel.record_stage_s(FunnelStage::Recognition, pond_det_s);
        }
        skip_search_once = false;
        if (early_water_fish_braked) {
            if (candidates.empty()) {
                // 轻量水体提前刹停未在全量找鱼中检出鱼影时，短冷却防止静态水纹/反光引发高频误刹。
                water_watch_false_brake_until_s = ctx.clock->now_s() + tuning.water_watch_false_brake_cooldown_s;
            }
            early_water_fish_braked = false;
        }
        if (!candidates.empty()) {
            const double gate_now_s = ctx.clock->now_s();
            const double gate_scale = ctx.mapper->scale();
            fail_skip_zone.prune(gate_now_s);
            const ImageView gate_water = scene.water.mask_small.view();
            PondCastGateDecision first_reject{};
            bool has_reject = false;
            std::erase_if(candidates, [&](const FishShadow& fish) {
                const Point fpt = center(fish);
                const bool reachable_wl =
                    wl_fish_reachable_720(fish, route.feet, gate_scale, cfg, tuning) ||
                    (chain_ready_now &&
                     (distance(fpt, route.feet) / std::max(0.25, gate_scale) <= tuning.wl_max_fish_dist_720 + 25.0));
                if (!reachable_wl) {
                    cast_gate_stats.record(PondCastGateReason::TooFar);
                    if (!has_reject) {
                        first_reject = PondCastGateDecision{};
                        first_reject.allowed = false;
                        first_reject.reason = PondCastGateReason::TooFar;
                        first_reject.detail = "白线可达包络过滤(远距/高位鱼影)";
                        has_reject = true;
                    }
                    return true;
                }
                const double skip_left = fail_skip_zone.remaining_s(fpt, fish.is_gold, gate_now_s, gate_scale);
                if (skip_left > 0.0) {
                    if (const auto line = skip_audit.observe(
                            PondSkipAuditReason::FilterSkipZone, fpt, fish.is_gold, gate_now_s, gate_scale,
                            "剩余 " + std::to_string(static_cast<int>(std::lround(skip_left))) + "s");
                        line.has_value() && ctx.log) {
                        ctx.log(*line);
                    }
                    return true;
                }
                const auto dec = evaluate_pond_cast_gate(
                    fish, geometry, route.feet, gate_water, gate_scale,
                    locked_water_side, water_edge_enabled);
                cast_gate_stats.record(dec.reason);
                if (!dec.allowed) {
                    if (const auto line = skip_audit.observe(
                            pond_skip_audit_reason_from_gate(dec.reason), fpt, fish.is_gold,
                            gate_now_s, gate_scale, dec.detail);
                        line.has_value() && ctx.log) {
                        ctx.log(*line);
                    }
                    if (!has_reject) {
                        first_reject = dec;
                        has_reject = true;
                    }
                }
                return !dec.allowed;
            });
            if (inner_bank_enabled && inner_bank_route.inward != 0 && pond_scene_water_valid(scene) &&
                candidates.size() > 1) {
                const std::string bank_q =
                    (cfg.fishing.target_quality == "gold_first" || cfg.fishing.target_quality == "gold")
                        ? "gold_priority"
                        : cfg.fishing.target_quality;
                candidates = order_fish_along_inner_bank(
                    candidates, scene.water.mask_small.view(), geometry,
                    inner_bank_route.inward, bank_q, ctx.mapper->scale());
            } else if (tuning.prefer_closest_fish && candidates.size() > 1) {
                const bool gold_priority =
                    (cfg.fishing.target_quality == "gold_first" ||
                     cfg.fishing.target_quality == "gold_only" ||
                     cfg.fishing.target_quality == "gold");
                std::stable_sort(candidates.begin(), candidates.end(), [&](const FishShadow& a, const FishShadow& b) {
                    if (gold_priority && a.is_gold != b.is_gold) return a.is_gold;
                    const Point pa = center(a);
                    const Point pb = center(b);
                    const double da = std::hypot(static_cast<double>(pa.x - route.feet.x),
                                                 static_cast<double>(pa.y - route.feet.y));
                    const double db = std::hypot(static_cast<double>(pb.x - route.feet.x),
                                                 static_cast<double>(pb.y - route.feet.y));
                    return da < db;
                });
            }
            if (candidates.empty() && has_reject && ctx.log) {
                if (gate_now_s - last_cast_gate_log_s >= 2.5) {
                    last_cast_gate_log_s = gate_now_s;
                    ctx.log(std::string("【出杆可达门控】本帧候选鱼影均不可达，继续沿岸推进（原因=") +
                            pond_cast_gate_reason_name(first_reject.reason) +
                            (first_reject.detail.empty() ? "" : ("，" + first_reject.detail)) + "）");
                }
            }
        }
        std::optional<detail::PondSceneSegment> cached_after_scene;
        std::optional<LineObservation> cached_after_route;
        if (!candidates.empty()) {
            const bool was_in_motion = stick.is_move_held() || stick.is_camera_held();
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            reliable_still = 0;
            low_texture_steps = 0;
            const double scan_elapsed_s = std::max(0.0, ctx.clock->now_s() - pond_det_t0);
            const double confirm_wait_s = was_in_motion
                                              ? tuning.confirm_settle_moving_s
                                              : std::min(tuning.confirm_settle_still_s,
                                                         compute_pond_chain_recheck_delay_s(
                                                             scan_elapsed_s, cfg.fishing.cast_strategy));
            ctx.clock->sleep_s(confirm_wait_s);
            if (ctx.should_stop() || elapsed(ctx, deadline)) break;
            auto confirm = ctx.frames->capture();
            if (ctx.should_stop()) break;
            if (!confirm.ok() || !frame_geometry_ok(ctx, confirm.value.view(), geometry, safe)) {
                fail("pond_capture", "找鱼复核失败或显示区域发生变化");
                break;
            }
            auto cf = confirm.value.view();
            if (route_frame_changed(frame, cf) && ctx.hud_probe->is_rod_equipped(cf, *ctx.mapper)) {
                const bool fast_still_direct =
                    cfg.route_material == "white_line" &&
                    is_v037_or_newer(cfg.fishing.cast_strategy) &&
                    (tuning.direct_turn_to_fish_on_sight ||
                     (!was_in_motion && tuning.skip_confirm_when_still)) &&
                    (candidates.front().is_gold ||
                     fish_score_pct(candidates.front()) >= tuning.confirm_min_score);
                detail::PondSceneSegment confirmed_scene{};
                LineObservation confirmed_route{};
                if (fast_still_direct) {
                    confirmed_scene.white_line_mask = scene.white_line_mask.empty() ? Image{} : scene.white_line_mask.clone();
                    confirmed_scene.soil_mask = scene.soil_mask.empty() ? Image{} : scene.soil_mask.clone();
                    confirmed_scene.water.mask_small = scene.water.mask_small.empty() ? Image{} : scene.water.mask_small.clone();
                    confirmed_scene.water.mode = scene.water.mode;
                    confirmed_scene.water.river_area_720 = scene.water.river_area_720;
                    confirmed_scene.water.river_ratio = scene.water.river_ratio;
                    confirmed_scene.water.med_h = scene.water.med_h;
                    confirmed_scene.water.med_v = scene.water.med_v;
                    confirmed_scene.hud_valid = scene.hud_valid.empty() ? Image{} : scene.hud_valid.clone();
                    confirmed_scene.size = scene.size;
                    confirmed_scene.from_onnx = scene.from_onnx;
                    confirmed_scene.water_px = scene.water_px;
                    confirmed_scene.soil_px = scene.soil_px;
                    confirmed_route = route;
                    if (!route.mask.empty()) confirmed_route.mask = route.mask.clone();
                } else {
                    confirmed_scene = segment_frame(cf);
                    confirmed_route = observe_pond_route(cf, heading, confirmed_scene);
                }
                const bool confirm_feet_dry =
                    pond_scene_water_valid(confirmed_scene) &&
                    !feet_truly_wet_wl(confirmed_scene,
                                       confirmed_route.mask.empty() ? route.mask.view() : confirmed_route.mask.view(),
                                       confirmed_route.feet, ctx.mapper->scale(), cfg);
                bool confirm_route_direct = (confirmed_route.status == RouteStatus::Follow);
                bool confirm_route_usable =
                    confirm_route_direct ||
                    (route.status == RouteStatus::Follow && pond_scene_water_valid(confirmed_scene)) ||
                    (tuning.allow_fish_during_turn && confirm_feet_dry);
                if (!confirm_route_direct && confirm_route_usable) {
                    // 停步复核帧仅因夜间/边缘单帧路线抖动丢线或预对准微偏离线时，沿用已确认脚位与路面掩膜完成鱼影核验，
                    // 仍由 pond_fish / is_safe_target 严格校验水域与防跨陆桥门控。
                    confirmed_route.feet = route.feet;
                    if (confirmed_route.mask.empty() && !route.mask.empty()) {
                        confirmed_route.mask = route.mask.clone();
                    }
                }
                auto confirmed_fish = fast_still_direct
                                          ? candidates
                                          : (confirm_route_usable
                                                 ? pond_fish(ctx, cfg, cf, confirmed_scene,
                                                             confirmed_route.feet,
                                                             confirmed_route.mask.view(),
                                                             /*confirming=*/true)
                                                 : std::vector<FishShadow>{});
                if (!fast_still_direct && !confirmed_fish.empty()) {
                    const double c_scale = ctx.mapper->scale();
                    std::erase_if(confirmed_fish, [&](const FishShadow& f) {
                        return !wl_fish_reachable_720(f, confirmed_route.feet, c_scale, cfg, tuning);
                    });
                }
                const double base_match_r =
                    (cfg.route_material == "white_line")
                        ? std::max(was_in_motion ? 180.0 : kLockRadius720, tuning.confirm_match_radius_720)
                        : (was_in_motion ? 180.0 : kLockRadius720);
                const double first_match_radius = base_match_r * ctx.mapper->scale();
                std::optional<FishShadow> locked;
                if (fast_still_direct) {
                    locked = candidates.front();
                } else if (confirm_route_usable) {
                    for (const auto& cand : candidates) {
                        locked = match_pond_fish_for_confirm(
                            cand, confirmed_fish, first_match_radius, cfg.fishing.target_quality);
                        if (locked.has_value()) break;
                    }
                }
                // 动转静惯性偏大导致首帧未匹配，或停稳首帧单帧漏检时：
                // 保持静止 0.14s 再抓 cf2（白线模式下静止态 cf_n=0 也允许补抓 1 帧，杜绝单帧水纹遮挡误判 confirm_failed）。
                bool cf2_ran = false;
                bool cf2_changed = false;
                std::size_t cf2_fish_n = 0;
                const bool allow_cf2 =
                    (!confirmed_fish.empty() || was_in_motion || cfg.route_material == "white_line");
                if (!locked && confirm_route_usable && allow_cf2 &&
                    !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.45) {
                    ctx.clock->sleep_s(0.14);
                    if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                        auto confirm2 = ctx.frames->capture();
                        if (confirm2.ok() && frame_geometry_ok(ctx, confirm2.value.view(), geometry, safe) &&
                            !route_frame_changed(cf, confirm2.value.view()) &&
                            !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.30) {
                            ctx.clock->sleep_s(0.14);
                            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                                confirm2 = ctx.frames->capture();
                            }
                        }
                        if (confirm2.ok() && frame_geometry_ok(ctx, confirm2.value.view(), geometry, safe)) {
                            const auto cf2 = confirm2.value.view();
                            cf2_changed = route_frame_changed(cf, cf2);
                            if (cf2_changed && ctx.hud_probe->is_rod_equipped(cf2, *ctx.mapper)) {
                                cf2_ran = true;
                                auto scene2 = segment_frame(cf2);
                                auto route2 = observe_pond_route(cf2, heading, scene2);
                                const bool route2_direct = (route2.status == RouteStatus::Follow);
                                const bool route2_usable =
                                    route2_direct || pond_scene_water_valid(scene2);
                                if (!route2_direct && route2_usable) {
                                    route2.feet = confirmed_route.feet;
                                    if (route2.mask.empty() && !confirmed_route.mask.empty()) {
                                        route2.mask = confirmed_route.mask.clone();
                                    }
                                }
                                if (route2_usable) {
                                    auto fish2 = pond_fish(
                                        ctx, cfg, cf2, scene2, route2.feet, route2.mask.view(),
                                        /*confirming=*/true);
                                    if (!fish2.empty()) {
                                        const double c2_scale = ctx.mapper->scale();
                                        std::erase_if(fish2, [&](const FishShadow& f) {
                                            return !wl_fish_reachable_720(f, route2.feet, c2_scale, cfg, tuning);
                                        });
                                    }
                                    cf2_fish_n = fish2.size();
                                    if (!confirmed_fish.empty()) {
                                        const double strict_radius = kLockRadius720 * ctx.mapper->scale();
                                        for (const auto& prev_f : confirmed_fish) {
                                            locked = match_pond_fish_for_confirm(
                                                prev_f, fish2, strict_radius, cfg.fishing.target_quality);
                                            if (locked.has_value()) break;
                                        }
                                    } else {
                                        for (const auto& cand : candidates) {
                                            locked = match_pond_fish_for_confirm(
                                                cand, fish2, first_match_radius, cfg.fishing.target_quality);
                                            if (locked.has_value()) break;
                                        }
                                    }
                                    if (locked.has_value() || (confirmed_fish.empty() && !fish2.empty())) {
                                        confirm = std::move(confirm2);
                                        cf = confirm.value.view();
                                        confirmed_scene = std::move(scene2);
                                        confirmed_route = std::move(route2);
                                        confirm_route_direct = route2_direct;
                                        confirm_route_usable = route2_usable;
                                        confirmed_fish = fish2;
                                    }
                                }
                            }
                        }
                    }
                }
                // 停稳帧直接锁鱼兜底：当停稳帧仍存在合法可达鱼影，仅因制动惯性位移、鱼影微游或虚拟屏 cf2 未刷新导致
                // 旧框匹配失败时，直接锁定静止帧中最高分的合法鱼影，不再白白触发 confirm_failed 丢鱼。
                const bool allow_direct_fallback =
                    was_in_motion || (cfg.route_material == "white_line" && tuning.direct_turn_to_fish_on_sight);
                if (!locked && allow_direct_fallback && confirm_route_usable && !confirmed_fish.empty()) {
                    const double lock_now_s = ctx.clock->now_s();
                    const double lock_scale = ctx.mapper->scale();
                    fail_skip_zone.prune(lock_now_s);
                    const ImageView lock_water = confirmed_scene.water.mask_small.view();
                    for (const auto& sf : confirmed_fish) {
                        if (cfg.route_material == "white_line" && !sf.is_gold &&
                            fish_score_pct(sf) < tuning.confirm_min_score) {
                            continue;
                        }
                        if (!wl_fish_reachable_720(sf, confirmed_route.feet, lock_scale, cfg, tuning)) {
                            continue;
                        }
                        const Point fpt = center(sf);
                        if (fail_skip_zone.remaining_s(fpt, sf.is_gold, lock_now_s, lock_scale) > 0.0) continue;
                        const auto dec = evaluate_pond_cast_gate(
                            sf, geometry, confirmed_route.feet, lock_water, lock_scale,
                            locked_water_side, water_edge_enabled);
                        if (dec.allowed) {
                            locked = sf;
                            PETIT_DBG_LOG(ctx, "[见鱼即停] 停稳帧直接锁定合法鱼影，避免偏移/静止误丢");
                            break;
                        }
                    }
                }
                // 若动转静停稳后鱼影刚好因惯性滑出视野，沿反方向安全短回退 0.16s 补查一帧。
                if (!locked && was_in_motion && confirm_route_usable && confirmed_fish.empty() &&
                    !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.60) {
                    const double rev_ang = std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                    if (!ray_hits_water(confirmed_scene.water.mask_small.view(), geometry, confirmed_route.feet,
                                        rev_ang, cur_scale, false) &&
                        stick.step_move(rev_ang, 0.72, 0.16, /*release_after=*/true)) {
                        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                            ctx.clock->sleep_s(0.12);
                        }
                        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                            auto rev_cap = ctx.frames->capture();
                            if (rev_cap.ok() && frame_geometry_ok(ctx, rev_cap.value.view(), geometry, safe) &&
                                ctx.hud_probe->is_rod_equipped(rev_cap.value.view(), *ctx.mapper)) {
                                auto rev_scene = segment_frame(rev_cap.value.view());
                                auto rev_route = observe_pond_route(rev_cap.value.view(), heading, rev_scene);
                                const bool rev_direct = (rev_route.status == RouteStatus::Follow);
                                const bool rev_usable = rev_direct || pond_scene_water_valid(rev_scene);
                                if (!rev_direct && rev_usable) {
                                    rev_route.feet = confirmed_route.feet;
                                    if (rev_route.mask.empty() && !confirmed_route.mask.empty()) {
                                        rev_route.mask = confirmed_route.mask.clone();
                                    }
                                }
                                if (rev_usable) {
                                    auto rev_fish = pond_fish(ctx, cfg, rev_cap.value.view(), rev_scene,
                                                              rev_route.feet, rev_route.mask.view(),
                                                              /*confirming=*/true);
                                    const double rev_now_s = ctx.clock->now_s();
                                    const double rev_scale = ctx.mapper->scale();
                                    fail_skip_zone.prune(rev_now_s);
                                    const ImageView rev_water = rev_scene.water.mask_small.view();
                                    for (const auto& rf : rev_fish) {
                                        const Point fpt = center(rf);
                                        if (fail_skip_zone.remaining_s(fpt, rf.is_gold, rev_now_s, rev_scale) > 0.0) continue;
                                        const auto dec = evaluate_pond_cast_gate(
                                            rf, geometry, rev_route.feet, rev_water, rev_scale,
                                            locked_water_side, water_edge_enabled);
                                        if (dec.allowed) {
                                            locked = rf;
                                            confirm = std::move(rev_cap);
                                            cf = confirm.value.view();
                                            confirmed_scene = std::move(rev_scene);
                                            confirmed_route = std::move(rev_route);
                                            confirm_route_direct = rev_direct;
                                            confirm_route_usable = rev_usable;
                                            confirmed_fish = std::move(rev_fish);
                                            PETIT_DBG_LOG(ctx, "[见鱼即停] 惯性滑出后短回退补查命中鱼影");
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (locked && !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.3) {
                    auto fishing_metric = route_metrics.measure(RoutePhase::Fishing);
                    const double pond_find_s = std::max(0.0, ctx.clock->now_s() - pond_find_t0);
                    funnel.record_stage_s(FunnelStage::FindFish, pond_find_s);
                    if (pond_nav_steps > 0) {
                        funnel.record_stage_s(FunnelStage::PatrolNav, pond_nav_step_sum_s);
                    }
                    PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=pond find_ms=" +
                                           std::to_string(static_cast<int>(std::lround(pond_find_s * 1000.0))) +
                                           " nav_ms=" +
                                           std::to_string(static_cast<int>(std::lround(pond_nav_step_sum_s * 1000.0))) +
                                           " nav_steps=" + std::to_string(pond_nav_steps) +
                                           " det_ms=" +
                                           std::to_string(static_cast<int>(std::lround(pond_det_s * 1000.0))) +
                                           " xy=(" + std::to_string(locked->cx) + "," +
                                           std::to_string(locked->cy) + ")");
                    pond_nav_step_sum_s = 0.0;
                    pond_nav_steps = 0;
                    ++out.fish_sighted;
                    emit_fish_shot(ctx, "pond_fish_locked", locked->is_gold ? "gold" : "normal", nullptr, &shot_throttle);
                    PETIT_DBG_LOG(ctx, "[鱼塘锁鱼] pos=(" + std::to_string(center(*locked).x) + "," +
                                           std::to_string(center(*locked).y) + ") gold=" +
                                           std::to_string(locked->is_gold ? 1 : 0) + " score=" +
                                           std::to_string(static_cast<int>(std::lround(locked->score * 100.0))));
                    bool release_verified = false;
                    bool saw_live_fish = false;
                    double last_live_fish_t = -1e9;
                    double confirmed_fish_t = ctx.clock->now_s();
                    FishShadow tracked = *locked;
                    Image last_live_frame = confirm.value.clone();
                    Image pre_aim_frame = confirm.value.clone();
                    // 修复 [M-07]：瞄准回调全程透传 confirmed_route.mask.view()，屏蔽路面暗斑；
                    // 改用 match_pond_fish_for_confirm（允许 all/gold_priority 跨尺寸抖动）并放宽首帧重锁半径
                    // 至 165px/跟踪 95px，避免预对准转身或鱼影游动导致 live 恒空触发“瞄准起始未检出真实鱼影”。
                    // 识鱼效率优化：长按抛竿期间镜头仅在首帧平移缩放，随后静止，缓存 live_aim_scene 避免每帧重复跑全图水面 ONNX 分割。
                    bool live_miss_logged = false;
                    detail::PondSceneSegment live_aim_scene{};
                    bool has_live_aim_scene = false;
                    auto live = [&](const ImageView& fv) -> std::vector<FishShadow> {
                        if (ctx.should_stop() || elapsed(ctx, deadline) ||
                            !frame_geometry_ok(ctx, fv, geometry, safe) ||
                            !route_frame_changed(last_live_frame.view(), fv)) {
                            return {};
                        }
                        last_live_frame = Image::from_view(fv);
                        if (!has_live_aim_scene || !pond_scene_water_valid(live_aim_scene)) {
                            live_aim_scene = segment_frame(fv);
                            has_live_aim_scene = pond_scene_water_valid(live_aim_scene);
                        }
                        const detail::PondSceneSegment& fresh_scene =
                            has_live_aim_scene ? live_aim_scene : confirmed_scene;
                        const ImageView live_route_mask = fresh_scene.white_line_mask.empty()
                                                              ? ImageView{}
                                                              : fresh_scene.white_line_mask.view();
                        const auto fresh_fish_raw = pond_fish(
                            ctx, cfg, fv, fresh_scene, confirmed_route.feet,
                            live_route_mask, /*confirming=*/true, /*live_aiming=*/true);
                        // 白线模式同步过滤高位不可达远鱼（留 15px 缓冲防临界抖动），防止 live 跟踪切去追 y<175 远鱼撞 clamped。
                        std::vector<FishShadow> fresh_fish;
                        fresh_fish.reserve(fresh_fish_raw.size());
                        const double min_live_cy =
                            (cfg.route_material == "white_line" && tuning.wl_min_fish_cy_720 > 0.0)
                                ? std::max(0.0, tuning.wl_min_fish_cy_720 - 15.0) * ctx.mapper->scale()
                                : 0.0;
                        for (const auto& f : fresh_fish_raw) {
                            if (min_live_cy > 0.0 && static_cast<double>(f.cy) < min_live_cy) continue;
                            fresh_fish.push_back(f);
                        }
                        const double live_radius = (saw_live_fish ? 95.0 : 165.0) * ctx.mapper->scale();
                        auto same = match_pond_fish_for_confirm(
                            tracked, fresh_fish, live_radius, cfg.fishing.target_quality);
                        if (!same && !fresh_fish.empty()) {
                            const FishShadow* nearest = nullptr;
                            double best_d = 95.0 * ctx.mapper->scale();
                            for (const auto& f : fresh_fish) {
                                if (f.is_gold != tracked.is_gold) continue;
                                const double d = distance(center(f), center(tracked));
                                if (d <= best_d) {
                                    best_d = d;
                                    nearest = &f;
                                }
                            }
                            // 白线模式：首次 live 尚未建立时（如预对准转身导致鱼影在屏幕上整体平移），放宽至 260px 就近重锁任意可达活鱼，
                            // 避免 live 恒空空瞄 3.6s + 4.5s 取消收竿；一旦已锁定 live（saw_live_fish=true），严格维持 110px + 脚距门控防跨塘跳鱼。
                            if (!nearest && cfg.route_material == "white_line") {
                                const double cur_scale = ctx.mapper->scale();
                                double best_alt_d = (saw_live_fish ? 110.0 : 260.0) * cur_scale;
                                const double tracked_feet_d = distance(center(tracked), confirmed_route.feet);
                                for (const auto& f : fresh_fish) {
                                    if (cfg.fishing.target_quality == "gold_only" && !f.is_gold) continue;
                                    if (!wl_fish_reachable_720(f, confirmed_route.feet, cur_scale, cfg, tuning)) {
                                        continue;
                                    }
                                    if (saw_live_fish &&
                                        distance(center(f), confirmed_route.feet) > tracked_feet_d + 35.0 * cur_scale) {
                                        continue;
                                    }
                                    const double d = distance(center(f), center(tracked));
                                    if (d <= best_alt_d) {
                                        best_alt_d = d;
                                        nearest = &f;
                                    }
                                }
                            }
                            if (nearest) same = *nearest;
                        }
                        if (!same) {
                            if (!live_miss_logged) {
                                live_miss_logged = true;
                                PETIT_DBG_LOG(ctx, "[鱼塘live空] fresh_n=" + std::to_string(fresh_fish.size()) +
                                                       " water_ok=" + std::to_string(pond_scene_water_valid(fresh_scene) ? 1 : 0) +
                                                       " tracked=(" + std::to_string(tracked.cx) + "," + std::to_string(tracked.cy) + ")");
                            }
                            // 绝不把未通过距离/可达过滤的远端 fresh_fish 泄漏给 aim_and_cast，否则会直接跳追 200px 外不可达鱼触发 clamped。
                            return {};
                        }
                        tracked = *same;
                        saw_live_fish = true;
                        last_live_fish_t = ctx.clock->now_s();
                        confirmed_fish_t = last_live_fish_t;
                        std::vector<FishShadow> ordered;
                        ordered.reserve(fresh_fish.size());
                        ordered.push_back(*same);
                        for (const auto& f : fresh_fish) {
                            if (f.cx == same->cx && f.cy == same->cy && f.is_gold == same->is_gold) continue;
                            ordered.push_back(f);
                        }
                        return ordered;
                    };
                    auto authorize = [&](const ImageView& fv, Point bobber) {
                        if (ctx.should_stop() || elapsed(ctx, deadline) ||
                            !frame_geometry_ok(ctx, fv, geometry, safe)) {
                            return false;
                        }
                        // 瞄准阶段优先复用 confirmed_scene；但若因见鱼转向跨步导致旧水面掩膜偏移而未命中，
                        // 必须对当前帧现跑一次分割再判定，避免将水体中正中鱼影的白圈误判为 unsafe_target。
                        auto bobber_in_water_nbhd = [&](const detail::PondSceneSegment& sc) -> bool {
                            if (!pond_scene_water_valid(sc) ||
                                !mask_at(sc.hud_valid.view(), sc.size, bobber)) {
                                return false;
                            }
                            if (mask_at(sc.water.mask_small.view(), sc.size, bobber)) {
                                return true;
                            }
                            const int r = std::max(4, static_cast<int>(std::lround(12.0 * ctx.mapper->scale())));
                            const Point offs[] = {{r, 0}, {-r, 0}, {0, r}, {0, -r}};
                            for (const auto& o : offs) {
                                const Point p{std::clamp(bobber.x + o.x, 0, sc.size.width - 1),
                                              std::clamp(bobber.y + o.y, 0, sc.size.height - 1)};
                                if (mask_at(sc.water.mask_small.view(), sc.size, p)) return true;
                            }
                            return false;
                        };
                        detail::PondSceneSegment owned_auth_scene{};
                        const detail::PondSceneSegment& base_auth_scene =
                            (has_live_aim_scene && pond_scene_water_valid(live_aim_scene))
                                ? live_aim_scene
                                : confirmed_scene;
                        bool bobber_on_live_water =
                            pond_scene_water_valid(base_auth_scene) && bobber_in_water_nbhd(base_auth_scene);
                        if (!bobber_on_live_water) {
                            owned_auth_scene = segment_frame(fv);
                            bobber_on_live_water = bobber_in_water_nbhd(owned_auth_scene);
                        }
                        const detail::PondSceneSegment& fresh_scene =
                            !owned_auth_scene.water.mask_small.empty() ? owned_auth_scene : base_auth_scene;
                        const ImageView auth_route_mask = fresh_scene.white_line_mask.empty()
                                                              ? ImageView{}
                                                              : fresh_scene.white_line_mask.view();
                        if (!bobber_on_live_water) {
                            PETIT_DBG_LOG(ctx, "[鱼塘放行拒收] unsafe_target bob=(" +
                                                   std::to_string(bobber.x) + "," + std::to_string(bobber.y) + ")");
                            return false;
                        }
                        // 实线白圈命中鱼头/鱼尾时距中心可达 45~65px，放宽至 72px 避免误取消真实白圈命中。
                        const double auth_tol = 72.0 * ctx.mapper->scale();
                        const auto fresh_fish = pond_fish(
                            ctx, cfg, fv, fresh_scene, confirmed_route.feet,
                            auth_route_mask, /*confirming=*/true, /*live_aiming=*/true);
                        // 优先就近认领白圈正下方的同品质鱼影，避免多鱼池塘中 tracked 仍指向邻鱼导致误拒。
                        std::optional<FishShadow> same;
                        if (!fresh_fish.empty()) {
                            const FishShadow* hit_any = nullptr;
                            double best_bob_d = auth_tol;
                            for (const auto& f : fresh_fish) {
                                if (cfg.fishing.target_quality == "gold_only" && !f.is_gold) continue;
                                const double d = distance(center(f), bobber);
                                if (d <= best_bob_d) {
                                    best_bob_d = d;
                                    hit_any = &f;
                                }
                            }
                            if (hit_any) same = *hit_any;
                        }
                        if (!same) {
                            same = match_pond_fish_for_confirm(
                                tracked, fresh_fish, (saw_live_fish ? 95.0 : 140.0) * ctx.mapper->scale(),
                                cfg.fishing.target_quality);
                        }
                        // 首拍与基线帧/最近实采帧比对防冻结帧；首拍已通过后的 60ms 二次复核不再因静止白圈自拒。
                        const bool frame_ok = release_verified ||
                                              route_frame_changed(pre_aim_frame.view(), fv) ||
                                              route_frame_changed(last_live_frame.view(), fv);
                        const double now_auth_s = ctx.clock->now_s();
                        const double bob_d = same ? distance(center(*same), bobber) : distance(center(tracked), bobber);
                        const bool fresh_enough =
                            (saw_live_fish && (now_auth_s - last_live_fish_t) <= 2.2) ||
                            ((now_auth_s - confirmed_fish_t) <= 3.5);
                        if (same && bob_d <= auth_tol) {
                            tracked = *same;
                            saw_live_fish = true;
                            last_live_fish_t = now_auth_s;
                            confirmed_fish_t = now_auth_s;
                            release_verified = frame_ok;
                        } else {
                            // 实线白圈正压在暗色鱼影上方时，单帧鱼影检测易被白圈遮挡（多鱼池塘中可能只检出 200px+ 外的邻鱼）；
                            // 若 ONNX 实线分类器已确认高亮实线且落点在实时有效水面内、近期有新鲜鱼影观测，允许遮挡放行（非仅钓金鱼时放宽至 260px）。
                            const double occluded_tol =
                                cfg.fishing.use_onnx
                                    ? ((cfg.fishing.target_quality == "gold_only" ? 185.0 : 260.0) * ctx.mapper->scale())
                                    : auth_tol;
                            release_verified = fresh_enough && bob_d <= occluded_tol && frame_ok;
                        }
                        if (!release_verified) {
                            PETIT_DBG_LOG(ctx, "[鱼塘放行拒收] same=" + std::to_string(same ? 1 : 0) +
                                                   " d=" + std::to_string(static_cast<int>(std::lround(bob_d))) +
                                                   " frame_ok=" + std::to_string(frame_ok ? 1 : 0) +
                                                   " saw_live=" + std::to_string(saw_live_fish ? 1 : 0) +
                                                   " age_ms=" + std::to_string(static_cast<int>(std::lround((now_auth_s - confirmed_fish_t) * 1000.0))));
                        }
                        return release_verified;
                    };
                    // 预对准短推左摇杆后角色仅原地小幅转向，水面掩膜基本不变：
                    // 直接复用已有的 confirmed_scene 跑鱼影检测（省去 1~2 次 400ms inland_seg_v7 推理），
                    // 仅当 confirmed_scene 水面无效时才回退重跑分割。
                    auto reacquire_after_align = [&](bool force_resegment = false) {
                        const bool reuse_scene = !force_resegment && pond_scene_water_valid(confirmed_scene);
                        for (int attempt = 0; attempt < 2; ++attempt) {
                            if (ctx.should_stop() || elapsed(ctx, deadline)) return;
                            auto post = frames.capture();
                            if (!post.ok() || !frame_geometry_ok(ctx, post.value.view(), geometry, safe)) return;
                            const auto post_fv = post.value.view();
                            if (!reuse_scene) {
                                auto post_scene = segment_frame(post_fv);
                                // 预对准后重检仅用于刷新画面/水掩膜与路由观察，不污染内岸巡逻状态机。
                                const auto saved_inner_route = inner_bank_route;
                                const int saved_rejoin_dx = last_inner_bank_rejoin_dx_720;
                                auto post_route = observe_pond_route(post_fv, heading, post_scene);
                                inner_bank_route = saved_inner_route;
                                last_inner_bank_rejoin_dx_720 = saved_rejoin_dx;
                                const bool post_direct = (post_route.status == RouteStatus::Follow);
                                const bool post_usable = post_direct || pond_scene_water_valid(post_scene);
                                if (!post_usable) return;
                                if (!post_direct) {
                                    post_route.feet = confirmed_route.feet;
                                    if (post_route.mask.empty() && !confirmed_route.mask.empty()) {
                                        post_route.mask = confirmed_route.mask.clone();
                                    }
                                }
                                confirmed_scene = std::move(post_scene);
                                confirmed_route = std::move(post_route);
                            }
                            const auto post_fish_raw = pond_fish(
                                ctx, cfg, post_fv, confirmed_scene, confirmed_route.feet,
                                confirmed_route.mask.view(), /*confirming=*/true);
                            last_live_frame = post.value.clone();
                            pre_aim_frame = post.value.clone();
                            std::vector<FishShadow> post_fish;
                            post_fish.reserve(post_fish_raw.size());
                            const double re_scale = ctx.mapper->scale();
                            for (const auto& f : post_fish_raw) {
                                if (wl_fish_reachable_720(f, confirmed_route.feet, re_scale, cfg, tuning)) {
                                    post_fish.push_back(f);
                                }
                            }
                            if (!post_fish.empty()) {
                                confirmed_fish = post_fish;
                                const double re_r = (cfg.route_material == "white_line" ? 240.0 : 160.0) * re_scale;
                                auto rematched = match_pond_fish_for_confirm(
                                    tracked, post_fish, re_r, cfg.fishing.target_quality);
                                if (!rematched) {
                                    const FishShadow* nearest = nullptr;
                                    double best_d = re_r;
                                    for (const auto& f : post_fish) {
                                        const double d = distance(center(f), center(tracked));
                                        if (d < best_d) {
                                            best_d = d;
                                            nearest = &f;
                                        }
                                    }
                                    if (nearest) rematched = *nearest;
                                }
                                if (rematched) {
                                    const Point old_pt = center(tracked);
                                    tracked = *rematched;
                                    confirmed_fish_t = ctx.clock->now_s();
                                    detail::emit_info(
                                        ctx, "预对准后刷新鱼影坐标 (" + std::to_string(old_pt.x) + "," +
                                                 std::to_string(old_pt.y) + ")->(" + std::to_string(tracked.cx) +
                                                 "," + std::to_string(tracked.cy) + ")");
                                }
                                return;
                            }
                            if (attempt == 0 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                                ctx.clock->sleep_s(0.10);
                            }
                        }
                        detail::emit_info(ctx, "预对准后两帧未复检到鱼影，沿用原坐标继续瞄准");
                    };
                    // 按下抛竿前检查角色身体朝向与目标鱼影夹角：超过 ±45° 时仅做原地短推转向（禁止后退以免脱离白线），
                    // 避免背对水域按下抛竿导致落点圈刷在白砖路面上全程零检出（aim_cancelled）。
                    auto angle_rad_to_screen_deg = [](double angle_rad) {
                        double deg = (angle_rad + std::numbers::pi * 0.5) * (180.0 / std::numbers::pi);
                        while (deg > 180.0) deg -= 360.0;
                        while (deg < -180.0) deg += 360.0;
                        return deg;
                    };
                    const double body_heading_deg = angle_rad_to_screen_deg(last_move_angle);
                    const double fish_turn_ang = std::atan2(
                        static_cast<double>(center(tracked).y - confirmed_route.feet.y),
                        static_cast<double>(center(tracked).x - confirmed_route.feet.x));
                    double turn_diff_deg = angle_rad_to_screen_deg(fish_turn_ang) - body_heading_deg;
                    while (turn_diff_deg > 180.0) turn_diff_deg -= 360.0;
                    while (turn_diff_deg < -180.0) turn_diff_deg += 360.0;
                    // 保持侧面俯视角看鱼（不强制转正镜头以免人物头/身遮挡鱼影），仅在偏角 >22° 时原地短推左摇杆让角色身体面向鱼影。
                    bool aligned_pushed = false;
                    if (inner_bank_enabled && inner_bank_route.inward != 0 && pond_scene_water_valid(confirmed_scene)) {
                        if (const auto stance = compute_inner_bank_position(
                                tracked, confirmed_scene.water.mask_small.view(), geometry,
                                inner_bank_route.inward, 0.0, 0.0, ctx.mapper->scale());
                            stance.has_value() && stance->needs_move) {
                            const double stride_dur =
                                std::clamp(stance->length_720() / kInnerBankWalkPxPerSec + 0.04, 0.12, 0.56);
                            if (stick.step_move(stance->move_angle, 0.72, stride_dur, /*release_after=*/true)) {
                                aligned_pushed = true;
                                last_move_angle = stance->move_angle;
                                if (!ctx.should_stop()) ctx.clock->sleep_s(0.08);
                                detail::emit_info(
                                    ctx, "分段环塘内岸沿岸对位（垂直岸线步进 " +
                                             std::to_string(static_cast<int>(std::lround(stride_dur * 1000.0))) +
                                             "ms）");
                            }
                        }
                    }
                    if (!aligned_pushed && cfg.route_material == "white_line" && tuning.direct_turn_to_fish_on_sight) {
                        const double abs_diff = std::abs(turn_diff_deg);
                        if (abs_diff > 22.0) {
                            const double base_mag = std::clamp(tuning.turn_to_fish_mag, 0.35, 0.85);
                            const double turn_mag = abs_diff > 110.0
                                                        ? std::max(base_mag, 0.66)
                                                        : (abs_diff > 65.0 ? std::max(base_mag, 0.56)
                                                                           : std::clamp(base_mag, 0.50, 0.62));
                            const double turn_dur = abs_diff > 110.0 ? 0.255 : (abs_diff > 65.0 ? 0.160 : 0.120);
                            const double settle_s = abs_diff > 110.0 ? 0.09 : (abs_diff > 65.0 ? 0.07 : 0.06);
                            if (stick.step_move(fish_turn_ang, turn_mag, turn_dur, /*release_after=*/true)) {
                                aligned_pushed = true;
                                last_move_angle = fish_turn_ang;
                                if (!ctx.should_stop()) ctx.clock->sleep_s(settle_s);
                                detail::emit_info(
                                    ctx, std::string("见鱼摇杆分档转向面向水体（偏角 ") +
                                             std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                                             "°, " + std::to_string(static_cast<int>(std::lround(turn_dur * 1000.0))) +
                                             "ms@" + std::to_string(turn_mag).substr(0, 4) + "）");
                            }
                        }
                    } else if (!aligned_pushed && cfg.route_material == "white_line" && std::abs(turn_diff_deg) > 115.0) {
                        if (stick.step_move(fish_turn_ang, 0.65, 0.235, /*release_after=*/true)) {
                            aligned_pushed = true;
                            last_move_angle = fish_turn_ang;
                            if (!ctx.should_stop()) ctx.clock->sleep_s(0.16);
                            detail::emit_info(ctx, "按下抛竿前大偏角 " +
                                                       std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                                                       "° 一步到位转向（235ms@0.65 面向鱼影）");
                        }
                    } else if (!aligned_pushed) {
                        // 鱼塘巡逻/转视角后 last_move_angle 往往不再等于角色真实朝向，开竿前强制短推左摇杆面向鱼影；
                        // 若刚刚在同一站位抛竿上鱼且未移动，角色已面朝鱼塘，仅在偏角超出 ±45° 时补转向。
                        const auto pre_align = ensure_body_facing_fish_before_cast(
                            ctx, stick, center(tracked), body_heading_deg,
                            /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false,
                            /*force_align=*/!last_cast_released_here);
                        aligned_pushed = pre_align.aligned_pushed;
                        if (aligned_pushed) {
                            last_move_angle = fish_turn_ang;
                        }
                    }
                    // #900 贴岸早退前轻点 0.10s 朝水面转身：当未触发转向且已贴近水边（<=95px）
                    // 但目标位于侧方/后方时轻点转身再刷新目标，避免人物背水导致红圈刷在陆地取消。
                    if (!aligned_pushed && !last_cast_released_here) {
                        const ImageView wm_view = pond_scene_water_valid(confirmed_scene)
                                                      ? confirmed_scene.water.mask_small.view()
                                                      : ImageView{};
                        const auto face_plan = detail::plan_pond_shore_face_turn(
                            confirmed_route.feet, center(tracked), wm_view, geometry, ctx.mapper->scale());
                        if (face_plan.needs_face_turn) {
                            if (stick.step_move(face_plan.turn_angle, 0.56, face_plan.turn_pulse_s,
                                                /*release_after=*/true)) {
                                aligned_pushed = true;
                                last_move_angle = face_plan.turn_angle;
                                if (!ctx.should_stop()) ctx.clock->sleep_s(0.06);
                                detail::emit_info(ctx, "已贴近水边，轻点 100ms 朝水面转身后再抛竿");
                            }
                        }
                    }
                    if (aligned_pushed) {
                        reacquire_after_align(/*force_resegment=*/inner_bank_enabled);
                    }
                    // 识鱼效率优化：瞄准期间绑定 300x300 局部裁窗跟踪回调（零重跑分割），失锁/触边自动回退 live 全图检测。
                    auto make_pond_local_fish_fn = [&]() -> LocalFishDetectFn {
                        const FishDetectorOnnx* fish_ai =
                            cfg.fishing.use_onnx && ctx.coastal_ai && ctx.coastal_ai->fish.ready()
                                ? &ctx.coastal_ai->fish
                                : nullptr;
                        if (fish_ai == nullptr) return {};
                        const detail::PondSceneSegment& sc =
                            (has_live_aim_scene && pond_scene_water_valid(live_aim_scene))
                                ? live_aim_scene
                                : confirmed_scene;
                        if (!pond_scene_water_valid(sc)) return {};
                        LocalFishCropFilterOptions fopts{};
                        fopts.min_y_720 = (cfg.route_material == "white_line" && tuning.wl_min_fish_cy_720 > 0.0)
                                              ? std::max(0.0, tuning.wl_min_fish_cy_720 - 15.0)
                                              : 0.0;
                        fopts.max_y_720 = 720.0;
                        fopts.conf_fish = 0.20;
                        fopts.conf_gold = 0.22;
                        return make_water_mask_local_fish_detect_fn(
                            *ctx.mapper, sc.water.mask_small.view(), fish_ai,
                            cfg.fishing.target_quality, {}, 28.0, fopts);
                    };
                    // 使用 PondFastAimWindow 自适应收缩普通鱼影瞄准超时，超时自动重置回退。
                    // #1053: IndependentReticle 默认瞄准上限放宽至 10.0s，其余策略维持 5.5s（白线回退保持）。
                    const double aim_t0 = ctx.clock->now_s();
                    const double aim_default_s = (cfg.fishing.cast_strategy == CastStrategy::IndependentReticle)
                                                     ? kIndependentAimWindowDefaultS
                                                     : 5.5;
                    const double aim_budget_s =
                        std::min(fast_aim_window.timeout_s(tracked, geometry, aim_default_s), deadline - aim_t0);
                    auto aim = aim_and_cast_reticle_guarded(
                        ctx, center(tracked), 0.2, aim_budget_s,
                        true, true, OceanSide::None, false, {}, live, std::nullopt,
                        cfg.fishing.cast_strategy, make_pond_local_fish_fn(), authorize, cfg.fishing.use_onnx);
                    // 若首轮仍触发红球无效态/拒抛（如站在 90° 砖角或背水转身未到位），
                    // 白线模式结合水面掩膜与鱼影投影择优沿白线顺/逆切向侧移脱角，再强扭矩面向鱼影重检并重试；
                    // 若为远鱼物理限幅（浮漂距鱼心仍 >60px）或 4.0 已确认准星持续虚线（木桥/浅滩/不可抛点），
                    // 严禁重复向同一位置死磕抛竿，直接加入跳过区并切换次优鱼影或继续巡逻。
                    // 若因远鱼限幅（clamped）取消且目标鱼影仍在白线前方，沿白线往前走一小段缩短到舒适抛距再重试一次；
                    // 仅当鱼在正侧方（往前走拉不近）或逼近后依然够不着时才放弃并加入跳过区。
                    if (!aim.cast_released && aim.clamped &&
                        cfg.route_material == "white_line" &&
                        !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
                        !aim.dashed_aborted && deadline - ctx.clock->now_s() >= 2.0) {
                        const Point fish_ref =
                            (aim.final_fish.x > 0 && aim.final_fish.y > 0) ? aim.final_fish : center(tracked);
                        const double approach_scale = std::max(0.25, ctx.mapper->scale());
                        const double fdx_720 = static_cast<double>(fish_ref.x - confirmed_route.feet.x) / approach_scale;
                        const double fdy_720 = static_cast<double>(fish_ref.y - confirmed_route.feet.y) / approach_scale;
                        const double proj_fwd_720 = fdx_720 * std::cos(heading) + fdy_720 * std::sin(heading);
                        const double perp_720 = std::abs(-fdx_720 * std::sin(heading) + fdy_720 * std::cos(heading));
                        if (std::abs(proj_fwd_720) > 55.0 && perp_720 <= 235.0) {
                            const double approach_ang = (proj_fwd_720 >= 0.0) ? heading : std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
                            const double approach_s = std::clamp(std::abs(proj_fwd_720) / 260.0, 0.22, 0.48);
                            if (stick.step_move(approach_ang, 0.70, approach_s, /*release_after=*/true)) {
                                if (!ctx.should_stop()) ctx.clock->sleep_s(0.08);
                                detail::emit_info(
                                    ctx, "远鱼限幅沿白线前移 " +
                                             std::to_string(static_cast<int>(std::lround(approach_s * 1000.0))) +
                                             "ms 缩短至舒适抛距再试 (proj=" +
                                             std::to_string(static_cast<int>(std::lround(proj_fwd_720))) + "px)");
                                last_move_angle = heading;
                                reacquire_after_align(/*force_resegment=*/true);
                                if (wl_fish_reachable_720(tracked, confirmed_route.feet, approach_scale, cfg, tuning)) {
                                    // 前移后仅轻点左摇杆让角色身体面向鱼影（不转镜头，保持侧面看鱼）
                                    const double retry_fish_ang = std::atan2(
                                        static_cast<double>(center(tracked).y - confirmed_route.feet.y),
                                        static_cast<double>(center(tracked).x - confirmed_route.feet.x));
                                    if (stick.step_move(retry_fish_ang, 0.64, 0.220, /*release_after=*/true)) {
                                        if (!ctx.should_stop()) ctx.clock->sleep_s(0.08);
                                        last_move_angle = retry_fish_ang;
                                        reacquire_after_align(/*force_resegment=*/false);
                                    }
                                    release_verified = false;
                                    saw_live_fish = false;
                                    has_live_aim_scene = false;
                                    last_live_fish_t = -1e9;
                                    confirmed_fish_t = ctx.clock->now_s();
                                    const double retry_t0 = ctx.clock->now_s();
                                    const double retry_budget_s =
                                        std::min(fast_aim_window.timeout_s(tracked, geometry, 4.2), deadline - retry_t0);
                                    aim = aim_and_cast_reticle_guarded(
                                        ctx, center(tracked), 0.2, retry_budget_s,
                                        true, true, OceanSide::None, false, {}, live, std::nullopt,
                                        cfg.fishing.cast_strategy, make_pond_local_fish_fn(), authorize, cfg.fishing.use_onnx);
                                }
                            }
                        }
                    }
                    const bool far_unreach_clamp =
                        aim.clamped &&
                        aim.final_bobber.x > 0 && aim.final_fish.x > 0 &&
                        distance(aim.final_bobber, aim.final_fish) > 60.0 * ctx.mapper->scale();
                    if (!aim.cast_released &&
                        !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
                        !far_unreach_clamp && !aim.dashed_aborted &&
                        (aim.invalid_knob_early_abort || aim.status == AimCastStatus::CastRejected ||
                         (cfg.route_material == "white_line" && aim.clamped)) &&
                        deadline - ctx.clock->now_s() >= 1.5) {
                        bool is_corner_red = false;
                        if (cfg.route_material == "white_line" && tuning.corner_red_sidestep_ms > 0) {
                            const double sidestep_s =
                                std::clamp(static_cast<double>(tuning.corner_red_sidestep_ms) * 0.001, 0.08, 0.35);
                            const double fwd_ang = heading;
                            const double bwd_ang = std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
                            const bool fwd_wet = ray_hits_water(
                                confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                                confirmed_route.feet, fwd_ang, ctx.mapper->scale(), /*include_far_probe=*/true);
                            const bool bwd_wet = ray_hits_water(
                                confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                                confirmed_route.feet, bwd_ang, ctx.mapper->scale(), /*include_far_probe=*/true);
                            // 仅在真正 90° 砖角（前后仅一侧有水）时沿白线侧移脱角；
                            // 直线宽砖道上红球多因角色站位离水缘石坎尚差 1–2 步，侧移无效，应直接大步贴岸。
                            if (fwd_wet != bwd_wet) {
                                is_corner_red = true;
                                const double sidestep_ang = fwd_wet ? bwd_ang : fwd_ang;
                                const char* dir_tag = fwd_wet ? "退步脱角" : "顺行脱角";
                                if (stick.step_move(sidestep_ang, 0.62, sidestep_s, /*release_after=*/true)) {
                                    if (!ctx.should_stop()) ctx.clock->sleep_s(0.10);
                                    detail::emit_info(
                                        ctx, std::string("红球早停沿白线") + dir_tag + "侧移 " +
                                                 std::to_string(tuning.corner_red_sidestep_ms) + "ms");
                                }
                            }
                        }
                        const double turn_ang = std::atan2(
                            static_cast<double>(center(tracked).y - confirmed_route.feet.y),
                            static_cast<double>(center(tracked).x - confirmed_route.feet.x));
                        const double retry_mag = cfg.route_material == "white_line"
                                                     ? (is_corner_red ? std::max(0.60, std::clamp(tuning.turn_to_fish_mag, 0.45, 0.72))
                                                                      : 0.72)
                                                     : 0.62;
                        const double retry_dur_s = (cfg.route_material == "white_line")
                                                       ? (is_corner_red ? 0.22 : 0.42)
                                                       : 0.24;
                        if (stick.step_move(turn_ang, retry_mag, retry_dur_s, /*release_after=*/true)) {
                            if (!ctx.should_stop()) ctx.clock->sleep_s(0.14);
                            detail::emit_info(
                                ctx, "红球早停二次强对准，推左摇杆 " +
                                         std::to_string(static_cast<int>(std::lround(retry_dur_s * 1000.0))) + "ms@" +
                                         std::to_string(retry_mag).substr(0, 4) +
                                         (is_corner_red ? " 脱角面向鱼影" : " 贴近水缘石坎面对鱼影"));
                            last_move_angle = turn_ang;
                            reacquire_after_align(/*force_resegment=*/true);
                            release_verified = false;
                            saw_live_fish = false;
                            has_live_aim_scene = false;
                            last_live_fish_t = -1e9;
                            confirmed_fish_t = ctx.clock->now_s();
                            const double retry_t0 = ctx.clock->now_s();
                            const double retry_budget_s =
                                std::min(fast_aim_window.timeout_s(tracked, geometry, 5.5), deadline - retry_t0);
                            aim = aim_and_cast_reticle_guarded(
                                ctx, center(tracked), 0.2, retry_budget_s,
                                true, true, OceanSide::None, false, {}, live, std::nullopt,
                                cfg.fishing.cast_strategy, make_pond_local_fish_fn(), authorize, cfg.fishing.use_onnx);
                        }
                    }
                    const double aim_elapsed_s = ctx.clock->now_s() - aim_t0;
                    const bool aim_timed_out = !aim.cast_released && aim_elapsed_s >= aim_budget_s * 0.90;
                    fast_aim_window.observe(
                        tracked, geometry, aim.cast_released && aim.hit_fish,
                        aim_timed_out, aim_elapsed_s);
                    if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
                        !aim.stamina_exhausted &&
                        aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed) {
                        detail::emit_info(
                            ctx, "[鱼塘瞄准诊断] status=" + std::to_string(static_cast<int>(aim.status)) +
                                     " ms=" + std::to_string(static_cast<int>(std::lround(aim_elapsed_s * 1000.0))) +
                                     " knob_red=" + std::to_string(aim.invalid_knob_early_abort ? 1 : 0) +
                                     " dashed=" + std::to_string(aim.dashed_aborted ? 1 : 0) +
                                     " clamped=" + std::to_string(aim.clamped ? 1 : 0) +
                                     " saw_live=" + std::to_string(saw_live_fish ? 1 : 0) +
                                     " bob=(" + std::to_string(aim.final_bobber.x) + "," +
                                     std::to_string(aim.final_bobber.y) + ") fish=(" +
                                     std::to_string(aim.final_fish.x) + "," +
                                     std::to_string(aim.final_fish.y) + ")");
                        detail::emit_warn(ctx, aim.dashed_aborted
                                                   ? "[鱼塘瞄准取消] 准星持续虚线已跳过该点，禁止重复抛竿"
                                                   : "[鱼塘瞄准取消] 首次瞄准未抛竿，已加入跳过区");
                        emit_cast_shot(ctx, "pond_aim_cancelled", "primary", nullptr, &shot_throttle);
                        const double cancel_now_s = ctx.clock->now_s();
                        const Point cancelled_pt = center(tracked);
                        fail_skip_zone.add(cancelled_pt, tracked.is_gold, cancel_now_s, ctx.mapper->scale());
                        if (aim.final_fish.x > 0 && aim.final_fish.y > 0 &&
                            distance(aim.final_fish, cancelled_pt) > 20.0 * ctx.mapper->scale()) {
                            fail_skip_zone.add(aim.final_fish, tracked.is_gold, cancel_now_s, ctx.mapper->scale());
                        }
                        if (aim.final_bobber.x > 0 && aim.final_bobber.y > 0 &&
                            distance(aim.final_bobber, cancelled_pt) > 20.0 * ctx.mapper->scale()) {
                            fail_skip_zone.add(aim.final_bobber, tracked.is_gold, cancel_now_s, ctx.mapper->scale());
                        }
                        if (const auto line = skip_audit.observe(
                                PondSkipAuditReason::AimCancelled, cancelled_pt, tracked.is_gold,
                                cancel_now_s, ctx.mapper->scale());
                            line.has_value() && ctx.log) {
                            ctx.log(*line);
                        }
                    }
                    // #578 瞄准取消后原地单次切换另一条安全鱼影（屏蔽原目标 65px 半径，防盲目重瞄死循环）；
                    // 若刚因站位红球早停连败两次（invalid_knob_early_abort）或远鱼限幅（clamped），直接跳过原地换鱼继续沿白线巡逻。
                    if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
                        aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed &&
                        !aim.stamina_exhausted && !aim.invalid_knob_early_abort && !aim.clamped &&
                        deadline - ctx.clock->now_s() >= 0.5) {
                        const Point cancelled_pt = center(tracked);
                        const double alt_scale = ctx.mapper->scale();
                        const double skip_r = 65.0 * alt_scale;
                        const double alt_now_s = ctx.clock->now_s();
                        // 白线模式先抓一帧实时复检次优鱼影，避免复用 5s 前旧列表对已游走鱼影空瞄 6s+。
                        std::vector<FishShadow> alt_pool = confirmed_fish;
                        if (cfg.route_material == "white_line") {
                            alt_pool.clear();
                            if (auto alt_cap = ctx.frames->capture();
                                alt_cap.ok() && frame_geometry_ok(ctx, alt_cap.value.view(), geometry, safe)) {
                                alt_pool = pond_fish(
                                    ctx, cfg, alt_cap.value.view(), confirmed_scene,
                                    confirmed_route.feet, confirmed_route.mask.view(),
                                    /*confirming=*/true);
                            }
                        }
                        const FishShadow* alt_fish = nullptr;
                        for (const auto& cand : alt_pool) {
                            if (distance(center(cand), cancelled_pt) <= skip_r) continue;
                            if (!wl_fish_reachable_720(cand, confirmed_route.feet, alt_scale, cfg, tuning)) {
                                continue;
                            }
                            if (fail_skip_zone.contains(center(cand), cand.is_gold, alt_now_s, alt_scale)) {
                                continue;
                            }
                            if (!is_safe_target(confirmed_scene, *ctx.mapper, confirmed_route.feet,
                                                center(cand), confirmed_route.mask.view())) {
                                continue;
                            }
                            alt_fish = &cand;
                            break;
                        }
                        if (alt_fish != nullptr) {
                            tracked = *alt_fish;
                            release_verified = false;
                            saw_live_fish = false;
                            has_live_aim_scene = false;
                            last_live_fish_t = -1e9;
                            confirmed_fish_t = ctx.clock->now_s();
                            detail::emit_info(ctx, "鱼塘首条鱼瞄准取消，原地切换同屏次优鱼影重试一次");
                            const auto alt_align = ensure_body_facing_fish_before_cast(
                                ctx, stick, center(tracked), angle_rad_to_screen_deg(last_move_angle),
                                /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false,
                                /*force_align=*/true);
                            if (alt_align.aligned_pushed) {
                                last_move_angle = std::atan2(
                                    static_cast<double>(center(tracked).y - confirmed_route.feet.y),
                                    static_cast<double>(center(tracked).x - confirmed_route.feet.x));
                                reacquire_after_align();
                            }
                            const double alt_t0 = ctx.clock->now_s();
                            const double alt_base_s = (cfg.route_material == "white_line") ? 3.6 : 5.5;
                            const double alt_budget_s =
                                std::min(fast_aim_window.timeout_s(tracked, geometry, alt_base_s), deadline - alt_t0);
                            aim = aim_and_cast_reticle_guarded(
                                ctx, center(tracked), 0.2, alt_budget_s,
                                true, true, OceanSide::None, false, {}, live, std::nullopt,
                                cfg.fishing.cast_strategy, make_pond_local_fish_fn(), authorize, cfg.fishing.use_onnx);
                            const double alt_elapsed_s = ctx.clock->now_s() - alt_t0;
                            const bool alt_timed_out = !aim.cast_released && alt_elapsed_s >= alt_budget_s * 0.90;
                            fast_aim_window.observe(
                                tracked, geometry, aim.cast_released && aim.hit_fish,
                                alt_timed_out, alt_elapsed_s);
                            if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
                                aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed) {
                                detail::emit_warn(ctx, "[鱼塘瞄准取消] 次优鱼影换鱼重试仍未抛竿，elapsed=" +
                                                           std::to_string(static_cast<int>(std::lround(alt_elapsed_s * 1000.0))) +
                                                           "ms hit=" + std::to_string(aim.hit_fish ? 1 : 0) +
                                                           " clamped=" + std::to_string(aim.clamped ? 1 : 0) +
                                                           " bob=(" + std::to_string(aim.final_bobber.x) + "," +
                                                           std::to_string(aim.final_bobber.y) + ") fish=(" +
                                                           std::to_string(aim.final_fish.x) + "," +
                                                           std::to_string(aim.final_fish.y) + ")");
                                emit_cast_shot(ctx, "pond_aim_cancelled", "alt_retry", nullptr, &shot_throttle);
                                const double alt_cancel_s = ctx.clock->now_s();
                                fail_skip_zone.add(center(tracked), tracked.is_gold, alt_cancel_s, ctx.mapper->scale());
                                if (const auto line = skip_audit.observe(
                                        PondSkipAuditReason::AimCancelled, center(tracked), tracked.is_gold,
                                        alt_cancel_s, ctx.mapper->scale(), "alt_retry");
                                    line.has_value() && ctx.log) {
                                    ctx.log(*line);
                                }
                            }
                        }
                    }
                    fishing_last_tick = true;
                    skip_search_once = !aim.cast_released;
                    last_cast_released_here = aim.cast_released;
                    has_prev_route = false;
                    if (frames.failed()) break;
                    if (ctx.should_stop() || aim.status == AimCastStatus::Stopped) break;
                    if (aim.status == AimCastStatus::CaptureFailed) {
                        fail("pond_aim_capture", "瞄准时截屏失败");
                        break;
                    }
                    if (!aim.cast_released && pond_scene_water_valid(confirmed_scene)) {
                        // 安全边界：移动端鱼塘瞄准取消后仅做原地单次换鱼与靠岸方位日志提示，
                        // 有意不向水边盲目移动以避免涉水或脱线；choose_pond_shore_approach 仅标注纯横移倾向。
                        const auto approach = detail::choose_pond_shore_approach(
                            confirmed_route.feet, center(tracked), ctx.mapper->scale());
                        if (const auto cancel_hint = detail::infer_pond_cancel_hint(
                                confirmed_scene.water.mask_small.view(), geometry, confirmed_route.feet,
                                center(tracked));
                            cancel_hint.has_value()) {
                            const int deg = static_cast<int>(std::lround(*cancel_hint * 180.0 / std::numbers::pi));
                            detail::emit_info(
                                ctx,
                                std::string("鱼塘瞄准取消，记录靠岸水线方位提示 (") + std::to_string(deg) +
                                    "°" + ((approach.left || approach.right) && !approach.forward ? "，侧方纯横移" : "") +
                                    ")");
                        }
                    }

                    auto reel = detail::PondReelOutcome::Miss;
                    if (aim.cast_released && aim.hit_fish && release_verified) {
                        ++out.casts_attempted;
                        funnel.record_cast();
                        const double pond_cast_t0 = ctx.clock->now_s();
                        const int esc_before = escaped;
                        const int bite_to_before = out.bite_timeouts;
                        const int reel_to_before = out.reel_timeouts;
                        std::optional<Point> real_float;
                        std::optional<Point> candidate;
                        const auto pre_release = aim.last_frame.view();
                        // 瞄准阶段角色原地未动，若 confirmed_scene 水面有效直接复用，省去抛竿后 400ms 冗余 ONNX 分割并提前启动早咬黄波监视。
                        const detail::PondSceneSegment owned_old_scene =
                            pond_scene_water_valid(confirmed_scene) ? detail::PondSceneSegment{} : segment_frame(pre_release);
                        const detail::PondSceneSegment& old_scene =
                            pond_scene_water_valid(confirmed_scene) ? confirmed_scene : owned_old_scene;
                        auto old_floats = pond_floats(pre_release, old_scene, *ctx.mapper,
                                                      confirmed_route.feet, aim.final_bobber);
                        const auto earlier = pond_floats(cf, confirmed_scene, *ctx.mapper,
                                                         confirmed_route.feet, aim.final_bobber);
                        old_floats.insert(old_floats.end(), earlier.begin(), earlier.end());
                        Image previous = aim.last_frame.clone();
                        Image last_poll_frame;

                        // 缩短前置抬竿盲等并在浮漂确认窗口并发运行按钮小 ROI 黄波监视，早咬钩可即时中断浮漂确认直接提竿。
                        CastButtonWatcher pond_btn_watcher;
                        bool early_bite_hit = false;
                        const double confirm_start_s = ctx.clock->now_s();
                        if (pond_scene_water_valid(old_scene) && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                            ctx.clock->sleep_s(kFloatPreSettleS);
                        }
                        int float_polls = 0;
                        int non_idle_confirm_polls = 0;
                        double last_float_poll_s = confirm_start_s - kFloatConfirmPollIntervalS;
                        while (pond_scene_water_valid(old_scene) && float_polls < kFloatConfirmPolls &&
                               !ctx.should_stop() && !elapsed(ctx, deadline) &&
                               (ctx.clock->now_s() - confirm_start_s) < kFloatConfirmWindowS) {
                            const double tick_start_s = ctx.clock->now_s();
                            const double next_tick_s = tick_start_s + kWaitBiteFastPollS;
                            auto cast_frame = ctx.frames->capture();
                            if (!cast_frame.ok()) {
                                if (!ctx.should_stop() || frames.failed()) {
                                    reel = detail::PondReelOutcome::CaptureFailed;
                                }
                                break;
                            }
                            const auto cast_view = cast_frame.value.view();
                            const double now_confirm_s = ctx.clock->now_s();
                            last_poll_frame = cast_frame.value.clone();

                            // 每帧并发运行 <0.05ms 按钮黄波检测，捕获抛竿后早期咬钩无需苦等 2 轮 inland_seg ONNX。
                            const CastButtonWatchResult btn =
                                pond_btn_watcher.step(cast_view, *ctx.mapper, now_confirm_s);
                            if (btn.triggered && !ctx.hud_probe->is_idle_hud(cast_view, *ctx.mapper)) {
                                early_bite_hit = true;
                                real_float = aim.final_bobber;
                                detail::emit_info(ctx, "鱼塘浮漂确认期捕获早期按钮黄波咬钩，直接提竿收线");
                                break;
                            }

                            const double since_cast_s = now_confirm_s - confirm_start_s;
                            if (since_cast_s >= kFloatDetectStartS &&
                                (now_confirm_s - last_float_poll_s) >= kFloatConfirmPollIntervalS) {
                                last_float_poll_s = now_confirm_s;
                                ++float_polls;
                                const bool hud_idle_now = ctx.hud_probe->is_idle_hud(cast_view, *ctx.mapper);
                                if (!hud_idle_now) {
                                    ++non_idle_confirm_polls;
                                } else {
                                    non_idle_confirm_polls = 0;
                                }
                                if (since_cast_s >= 0.42 && non_idle_confirm_polls >= 2) {
                                    real_float = aim.final_bobber;
                                    detail::emit_info(ctx, "抛竿后非空闲 HUD 快速确认落水（non_idle=" +
                                                               std::to_string(non_idle_confirm_polls) +
                                                               "），直接进入等咬收线");
                                    break;
                                }
                                if (route_frame_changed(previous.view(), cast_view)) {
                                    const auto cast_scene = segment_frame(cast_view);
                                    const auto observed = pond_floats(cast_view, cast_scene, *ctx.mapper,
                                                                      confirmed_route.feet, aim.final_bobber);
                                    const double same_radius = 10.0 * ctx.mapper->scale();
                                    const double remote_float_limit = 140.0 * ctx.mapper->scale();
                                    const bool within_drop_guard =
                                        observed.size() == 1 &&
                                        distance(observed.front(), aim.final_bobber) <= remote_float_limit;
                                    const bool unique_new =
                                        within_drop_guard &&
                                        !hud_idle_now &&
                                        std::none_of(old_floats.begin(), old_floats.end(), [&](Point p) {
                                            return distance(p, observed.front()) <= same_radius;
                                        });
                                    previous = std::move(cast_frame.value);
                                    if (!unique_new) {
                                        candidate.reset();
                                    } else if (candidate && distance(*candidate, observed.front()) <= same_radius) {
                                        real_float = observed.front();
                                        break;
                                    } else {
                                        candidate = observed.front();
                                    }
                                }
                            }
                            detail::sleep_until_deadline(ctx.clock, next_tick_s);
                        }
                        if (!real_float && reel != detail::PondReelOutcome::CaptureFailed &&
                            !ctx.should_stop() && !elapsed(ctx, deadline) &&
                            non_idle_confirm_polls >= 2 && !last_poll_frame.empty() &&
                            !ctx.hud_probe->is_idle_hud(last_poll_frame.view(), *ctx.mapper)) {
                            // 实线白圈放行后若因绿水/波纹/镜头回切未检出红白浮漂像素，但连续多帧确认非空闲 HUD
                            // （说明鱼线已在水中等咬），直接沿用落点进入等咬收线，避免一抛下有鱼就误收钩。
                            real_float = aim.final_bobber;
                            detail::emit_info(ctx, "抛竿后非空闲 HUD 已确认落水（non_idle=" +
                                                       std::to_string(non_idle_confirm_polls) +
                                                       "），直接进入等咬收线");
                        }

                        if (real_float && !ctx.should_stop()) {
                            consecutive_float_unverified = 0;
                            // 白线高吞吐模式：实机有效咬钩多在 4.5~7.5s 内触发；默认 20s 等咬超时在鱼影背向游走时白耗 20s，
                            // 仅在白线 + v037_fast_precise 且使用默认 20s 配置时收紧至 11.0s（不改写用户自定义超时与 v034_classic）。
                            PatrolFishingConfig pond_reel_cfg = cfg.fishing;
                            if (cfg.fishing.cast_strategy == CastStrategy::IndependentReticle) {
                                pond_reel_cfg.bite_timeout_s = resolve_inland_bite_timeout_s(
                                    pond_reel_cfg.bite_timeout_s, cfg.fishing.cast_strategy);
                            } else if (cfg.route_material == "white_line" &&
                                       is_v037_or_newer(cfg.fishing.cast_strategy) &&
                                       pond_reel_cfg.bite_timeout_s >= 19.5 && pond_reel_cfg.bite_timeout_s <= 20.5) {
                                pond_reel_cfg.bite_timeout_s = tuning.wl_fast_bite_timeout_s;
                            }
                            reel = detail::reel_pond_cast(ctx, pond_reel_cfg, illuminant, out,
                                                          last_call_check_s, deadline, *real_float,
                                                          tracked.is_gold, session.session_id(),
                                                          start_s, escaped, timeouts, early_bite_hit,
                                                          tuning.allow_visual_toast_catch_fallback,
                                                          tuning.post_reel_wait_s,
                                                          tuning.fast_bite);
                            if (reel == detail::PondReelOutcome::Caught) {
                                funnel.record_catch();
                                pond_no_catch_alert.sync_paused_total(route_metrics.paused_s());
                                pond_no_catch_alert.on_catch(ctx, ctx.clock->now_s());
                                emit_fishing_shot(ctx, "pond_catch", tracked.is_gold ? "gold" : "normal", nullptr, &shot_throttle);
                            } else if (reel == detail::PondReelOutcome::Miss) {
                                // 断线脱钩与收线拉鱼超时均归为咬钩后脱钩（hooked_lost），仅等咬超时计为空竿。
                                if (escaped > esc_before) {
                                    detail::emit_fish_cast_result(ctx, "pond_fishing", "pond", session.session_id(),
                                                                  "escaped", escaped, out.bite_timeouts, out.reel_timeouts);
                                    funnel.record_hooked_lost();
                                    emit_fishing_shot(ctx, "pond_escaped", "escaped", nullptr, &shot_throttle);
                                    // 脱钩/断线后将当前贴角/受阻点位加入短时跳过区，避免原地反复对同一条卡位鱼连脱 3 竿浪费 50s+。
                                    const double es_now_s = ctx.clock->now_s();
                                    const double es_scale = ctx.mapper->scale();
                                    fail_skip_zone.add(center(tracked), tracked.is_gold, es_now_s, es_scale);
                                    if (aim.final_bobber.x > 0 && aim.final_bobber.y > 0) {
                                        fail_skip_zone.add(aim.final_bobber, tracked.is_gold, es_now_s, es_scale);
                                    }
                                    detail::emit_info(ctx, "[鱼塘脱钩跳过] 当前鱼影脱钩，已加入跳过区继续沿岸找鱼");
                                } else if (out.reel_timeouts > reel_to_before) {
                                    detail::emit_fish_cast_result(ctx, "pond_fishing", "pond", session.session_id(),
                                                                  "reel_timeout", escaped, out.bite_timeouts, out.reel_timeouts);
                                    funnel.record_hooked_lost();
                                    emit_fishing_shot(ctx, "pond_reel_timeout", "reel_timeout", nullptr, &shot_throttle);
                                } else if (out.bite_timeouts > bite_to_before) {
                                    detail::emit_fish_cast_result(ctx, "pond_fishing", "pond", session.session_id(),
                                                                  "bite_timeout", escaped, out.bite_timeouts, out.reel_timeouts);
                                    funnel.record_empty_cast();
                                    emit_fishing_shot(ctx, "pond_bite_timeout", "bite_timeout", nullptr, &shot_throttle);
                                    // 等咬超时后将目标鱼影与落漂点加入跳过区，避免原地反复对同一条贴墙/假影死磕。
                                    const double bt_now_s = ctx.clock->now_s();
                                    const double bt_scale = ctx.mapper->scale();
                                    const Point tracked_pt = center(tracked);
                                    fail_skip_zone.add(tracked_pt, tracked.is_gold, bt_now_s, bt_scale);
                                    if (aim.final_bobber.x > 0 && aim.final_bobber.y > 0) {
                                        fail_skip_zone.add(aim.final_bobber, tracked.is_gold, bt_now_s, bt_scale);
                                    }
                                    detail::emit_info(ctx, "[鱼塘等咬超时] 鱼影未咬钩，已加入跳过区防原地反复空竿");
                                } else {
                                    funnel.record_hooked_lost();
                                }
                            }
                            const double pond_cycle_s = std::max(0.0, ctx.clock->now_s() - pond_cast_t0);
                            funnel.record_stage_s(FunnelStage::Cycle, pond_cycle_s);
                            PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=pond outcome=" +
                                                   std::string(reel == detail::PondReelOutcome::Caught ? "caught" : "miss") +
                                                   " total_ms=" +
                                                   std::to_string(static_cast<int>(std::lround(pond_cycle_s * 1000.0))) +
                                                   " aim_ms=" +
                                                   std::to_string(static_cast<int>(std::lround(aim_elapsed_s * 1000.0))) +
                                                   " early_bite=" + std::to_string(early_bite_hit ? 1 : 0));
                            if (funnel.should_emit_periodic(10)) {
                                funnel.mark_periodic_emitted();
                                detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_s));
                            }
                        } else if (reel != detail::PondReelOutcome::CaptureFailed &&
                                   !ctx.should_stop() && !elapsed(ctx, deadline)) {
                            funnel.record_verify_reject();
                            funnel.record_empty_cast();
                            // 修复 [H-04]：单次未确认浮漂时先安全收竿防挂线并记 Miss，连续 3 次未确认再报错停机。
                            if (!last_poll_frame.empty() &&
                                frame_geometry_ok(ctx, last_poll_frame.view(), geometry, safe)) {
                                (void)retract_if_line_still_active(ctx, last_poll_frame.view(), 0.15);
                            } else if (auto recover = ctx.frames->capture();
                                       recover.ok() && frame_geometry_ok(ctx, recover.value.view(), geometry, safe)) {
                                (void)retract_if_line_still_active(ctx, recover.value.view(), 0.15);
                            }
                            ++consecutive_float_unverified;
                            fail_skip_zone.add(aim.final_bobber, tracked.is_gold, ctx.clock->now_s(), ctx.mapper->scale());
                            detail::emit_warn(ctx, "抛竿后未确认水中浮漂，已尝试安全收竿（连续 " +
                                                       std::to_string(consecutive_float_unverified) + "/" +
                                                       std::to_string(kMaxConsecutiveFloatUnverified) + " 次）");
                            emit_cast_shot(ctx, "pond_float_unverified", "unverified", nullptr, &shot_throttle);
                            if (consecutive_float_unverified >= kMaxConsecutiveFloatUnverified) {
                                fail("pond_float_unverified", "连续抛竿未能确认水中浮漂，已停止触控");
                                break;
                            }
                            reel = detail::PondReelOutcome::Miss;
                        }
                    }

                    if (frames.failed()) break;
                    if (ctx.should_stop() || reel == detail::PondReelOutcome::Stopped) break;
                    if (reel == detail::PondReelOutcome::CaptureFailed) {
                        fail("pond_reel_capture", "等咬或收线时截屏失败");
                        break;
                    }
                    if (aim.stamina_exhausted || reel == detail::PondReelOutcome::Stamina) {
                        if (elapsed(ctx, deadline)) {
                            break;
                        }
                        if (!cfg.fishing.auto_eat || !ctx.food) {
                            const auto stop_r = !cfg.fishing.auto_eat
                                                    ? detail::EatStopReason::Disabled
                                                    : detail::EatStopReason::StateBlocked;
                            fail(detail::eat_stop_reason_code(stop_r),
                                 std::string(detail::eat_stop_reason_cn(stop_r)) + "，鱼塘钓鱼已停止");
                            break;
                        }
                        auto live_frame = ctx.frames->capture();
                        if (ctx.should_stop()) break;
                        if (live_frame.ok() && frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe)) {
                            (void)retract_if_line_still_active(ctx, live_frame.value.view(), 0.15);
                        }
                        AutoEatConfig ecfg{};
                        ecfg.defer_when_slot_hidden = false;
                        bool pre_blocked = false;
                        auto meal = run_safe_eat_guarded(ctx, ecfg, true, 2.6, 0.12, &pre_blocked);
                        out.eat_attempts += meal.attempts;
                        if (pre_blocked && !ctx.should_stop() && ctx.hud_probe != nullptr) {
                            if (auto retry_frame = ctx.frames->capture();
                                retry_frame.ok() && frame_geometry_ok(ctx, retry_frame.value.view(), geometry, safe) &&
                                !ctx.hud_probe->is_rod_equipped(retry_frame.value.view(), *ctx.mapper)) {
                                detail::ensure_rod_equipped(ctx, retry_frame.value.view());
                                pre_blocked = false;
                                meal = run_safe_eat_guarded(ctx, ecfg, true, 2.6, 0.12, &pre_blocked);
                                out.eat_attempts += meal.attempts;
                            }
                        }
                        if (ctx.should_stop() || meal.outcome == EatOutcome::Stopped) {
                            break;
                        }
                        if (pre_blocked ||
                            (meal.outcome != EatOutcome::AteRestored &&
                             meal.outcome != EatOutcome::OvereatDismissed)) {
                            const auto stop_r = detail::classify_eat_stop_reason(
                                meal, pre_blocked, cfg.fishing.auto_eat);
                            const std::string code = detail::eat_stop_reason_code(stop_r);
                            const std::string desc = detail::eat_stop_reason_cn(stop_r);
                            fail(code.empty() ? "pond_stamina" : code,
                                 (desc.empty() ? "补食未确认" : desc) + "，鱼塘钓鱼已停止");
                            break;
                        }
                        // 补食成功后角色仍在原地且正面向鱼影，清除 skip_search_once 并标记原地连钓，
                        // 避免补食完白白放弃眼前的鱼影走开寻路（v62 实测浪费 4s+）。
                        skip_search_once = false;
                        if (cfg.route_material == "white_line") {
                            last_cast_released_here = true;
                            chain_fish_ready = true;
                        }
                    }
                    if (reel == detail::PondReelOutcome::Caught && cfg.fishing.auto_claim_footprints &&
                        !ctx.should_stop() && !elapsed(ctx, deadline) &&
                        (catch_limit <= 0 || out.total_catches < catch_limit)) {
                        if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                            const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
                                ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
                            out.footprints_claimed = fp_state.total_claimed;
                            if (fp_r.triggered && !fp_r.returned_to_hud && !ctx.should_stop()) {
                                fail("pond_footprints_unclosed", "钓获后足迹领奖未能确认返回主世界 HUD，停止鱼塘钓鱼");
                                break;
                            }
                        }
                    }
                    if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline) &&
                        (catch_limit <= 0 || out.total_catches < catch_limit)) {
                        release_sprint_hold(TouchReleaseReason::Interact);
                        // #646 钓鱼停步恢复前清除残留转向/原地锁，防止复用钓前弯向导致原地反转。
                        clear_stale_turn_state();
                        bool skip_pitch_for_chain = false;
                        // 未进入钓获过场（瞄准取消/等咬超时收竿/体力补食）时俯视角通常未被重置，白线极速模式免做 3 轮冗余压视角；
                        // 但若非体力耗尽且全程未见到抛竿圈（final_bobber==0 且非红球拒收），说明右侧触摸可能偏移到了镜头区，必须重压俯视角兜底。
                        const bool stamina_recovered =
                            aim.stamina_exhausted || reel == detail::PondReelOutcome::Stamina;
                        const bool blind_aim_cancel =
                            !aim.cast_released && !aim.cast_rejected && !stamina_recovered &&
                            aim.final_bobber.x == 0 && aim.final_bobber.y == 0;
                        if (cfg.route_material == "white_line" && stamina_recovered) {
                            skip_pitch_for_chain = true;
                            PETIT_DBG_LOG(ctx, "[鱼塘补食连钓] 补食成功跳过重复压视角，原地直连复检眼前鱼影");
                        } else if (cfg.route_material == "white_line" &&
                            (is_v037_or_newer(cfg.fishing.cast_strategy) ||
                             tuning.post_fish_pitch_passes < kPondPostFishPitchPasses) &&
                            (!aim.cast_released || reel != detail::PondReelOutcome::Caught) &&
                            !blind_aim_cancel &&
                            pond_scene_water_valid(confirmed_scene)) {
                            skip_pitch_for_chain = true;
                        } else if (tuning.skip_pitch_after_catch_if_fish &&
                            reel == detail::PondReelOutcome::Caught &&
                            cfg.route_material == "white_line" &&
                            pond_scene_water_valid(confirmed_scene)) {
                            if (auto post_catch = ctx.frames->capture();
                                post_catch.ok() && !post_catch.value.empty() &&
                                frame_geometry_ok(ctx, post_catch.value.view(), geometry, safe)) {
                                const double pc_now_s = ctx.clock->now_s();
                                const double pc_scale = ctx.mapper->scale();
                                fail_skip_zone.prune(pc_now_s);
                                const auto pc_scene_fresh = segment_frame(post_catch.value.view());
                                const detail::PondSceneSegment& pc_scene =
                                    pond_scene_water_valid(pc_scene_fresh) ? pc_scene_fresh : confirmed_scene;
                                const ImageView pc_water = pc_scene.water.mask_small.view();
                                const auto pc_cands = pond_fish_fast_water(
                                    ctx, cfg, post_catch.value.view(), pc_scene,
                                    confirmed_route.feet, confirmed_route.mask.view());
                                bool has_reachable_chain_fish = false;
                                for (const auto& f : pc_cands) {
                                    // 刚收竿残余水花易出低分假鱼影（如 score=40），原地连钓普通鱼需 >=52 分才免回线直连
                                    if (!f.is_gold && fish_score_pct(f) < std::max(tuning.water_watch_min_score, 52.0)) continue;
                                    const bool pc_reach =
                                        wl_fish_reachable_720(f, confirmed_route.feet, pc_scale, cfg, tuning) ||
                                        (distance(center(f), confirmed_route.feet) / std::max(0.25, pc_scale) <=
                                         tuning.wl_max_fish_dist_720 + 25.0);
                                    if (!pc_reach) continue;
                                    if (fail_skip_zone.remaining_s(center(f), f.is_gold, pc_now_s, pc_scale) > 0.0) continue;
                                    const auto dec = evaluate_pond_cast_gate(
                                        f, geometry, confirmed_route.feet, pc_water, pc_scale,
                                        locked_water_side, water_edge_enabled);
                                    if (dec.allowed) {
                                        has_reachable_chain_fish = true;
                                        break;
                                    }
                                }
                                if (has_reachable_chain_fish) {
                                    skip_pitch_for_chain = true;
                                    chain_fish_ready = true;
                                    PETIT_DBG_LOG(ctx, "[鱼塘原地连钓] 钓获后水中已有可达鱼影，跳过重复压视角与回线直连下竿");
                                }
                            }
                        }
                        if (!skip_pitch_for_chain) {
                            const int pitch_passes = (cfg.route_material == "white_line")
                                                         ? tuning.post_fish_pitch_passes
                                                         : kPondPostFishPitchPasses;
                            if (pitch_passes > 0) {
                                (void)lock_top_down_pitch(ctx, stick, pitch_passes);
                            } else {
                                skip_pitch_for_chain = true;
                            }
                        }
                        // 刚钓上鱼或当前画面已有明确池塘水面时，不强制大幅转镜以免把镜头甩离池塘白白寻路 15 秒；
                        // 仅在未上鱼且水域视野丢失时才重新对齐水域。
                        if (reel != detail::PondReelOutcome::Caught && !pond_scene_water_valid(confirmed_scene)) {
                            need_water_cam_realign = true;
                        }
                        water_cam_tracker.reset();
                        clear_motion_anchor();
                        if (!skip_pitch_for_chain) {
                            detail::emit_info(ctx, "钓完鱼已自动恢复俯视角，继续沿白线巡逻");
                        }
                    } else {
                        clear_stale_turn_state();
                        clear_motion_anchor();
                    }
                    pond_find_t0 = ctx.clock->now_s();
                    continue;
                }
                if (early_water_fish_braked) {
                    water_watch_false_brake_until_s = ctx.clock->now_s() + tuning.water_watch_confirm_fail_cooldown_s;
                }
                if (const auto line = skip_audit.observe(
                        PondSkipAuditReason::ConfirmFailed, center(candidates.front()),
                        candidates.front().is_gold, ctx.clock->now_s(), ctx.mapper->scale());
                    line.has_value() && ctx.log) {
                    double min_d = std::numeric_limits<double>::infinity();
                    for (const auto& f : confirmed_fish) {
                        min_d = std::min(min_d, distance(center(f), center(candidates.front())));
                    }
                    const std::string min_d_str =
                        std::isfinite(min_d) ? std::to_string(static_cast<int>(std::lround(min_d))) : "inf";
                    const bool feet_wet =
                        mask_at(confirmed_scene.water.mask_small.view(), confirmed_scene.size, confirmed_route.feet);
                    ctx.log(*line + " moving=" + (was_in_motion ? "1" : "0") +
                            " usable=" + (confirm_route_usable ? "1" : "0") +
                            " feet_wet=" + (feet_wet ? "1" : "0") +
                            " cf_n=" + std::to_string(confirmed_fish.size()) +
                            " cf2_ran=" + (cf2_ran ? "1" : "0") +
                            " cf2_chg=" + (cf2_changed ? "1" : "0") +
                            " cf2_n=" + std::to_string(cf2_fish_n) +
                            " min_d=" + min_d_str);
                }
                // 复用已完成的 confirm 帧场景分割与白线规划结果，消除回落巡逻时的冗余 ONNX 推理。
                cached_after_scene = std::move(confirmed_scene);
                if (confirm_route_direct) {
                    cached_after_route = std::move(confirmed_route);
                }
            }
            after = std::move(confirm);
        }

        const auto after_scene =
            !after.value.empty()
                ? (cached_after_scene.has_value() ? std::move(*cached_after_scene) : segment_frame(after.value.view()))
                : detail::PondSceneSegment{};
        const auto step_route =
            !after.value.empty()
                ? (cached_after_route.has_value() ? std::move(*cached_after_route)
                                                  : observe_pond_route(after.value.view(), heading, after_scene))
                : LineObservation{};
        const auto& step = after.value.empty() ? route : step_route;
        if (step.status != RouteStatus::Follow) {
            release_sprint_hold(TouchReleaseReason::NormalHold);
            continue;
        }
        const auto step_frame = after.value.empty() ? frame : after.value.view();
        if (ctx.should_stop() || elapsed(ctx, deadline)) break;
        if (!after.value.empty() && !is_pre_eat_hud_ready(ctx, step_frame, false)) {
            release_sprint_hold(TouchReleaseReason::Interact);
            continue;
        }
        if (!ctx.hud_probe->is_rod_equipped(step_frame, *ctx.mapper)) {
            release_sprint_hold(TouchReleaseReason::Interact);
            continue;
        }
        if (cfg.fishing.auto_claim_footprints && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            const double fp_now = ctx.clock->now_s();
            if (!pond_startup_fp_checked || (fp_now - last_pond_fp_poll_s) >= 3.0) {
                const FootprintsBoundaryKind boundary =
                    pond_startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
                pond_startup_fp_checked = true;
                last_pond_fp_poll_s = fp_now;
                if (stick.is_camera_held()) {
                    stick.release_camera(TouchReleaseReason::Interact);
                }
                const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, step_frame, fp_state, boundary);
                out.footprints_claimed = fp_state.total_claimed;
                if (fp_r.triggered && !ctx.should_stop()) {
                    release_sprint_hold(TouchReleaseReason::Interact);
                    if (!fp_r.returned_to_hud) {
                        fail("pond_footprints_unclosed", "足迹领奖后未能确认返回主世界 HUD，停止鱼塘钓鱼");
                        break;
                    }
                    clear_motion_anchor();
                    continue;
                }
            }
        }

        const auto& active_scene = after.value.empty() ? scene : after_scene;
        const Image protected_water = build_soil_protected_water_mask(
            active_scene.water.mask_small.view(), active_scene.soil_mask.view(), step.mask.view());
        const ImageView safe_water =
            protected_water.empty() ? active_scene.water.mask_small.view() : protected_water.view();
        LineObservation move_step = step;
        // 水体侧几何不变量校验：每次转镜后 has_prev_route 清零，白线两端可能选到 180° 反向臂；
        // 用近岸水体位于航向左侧还是右侧直接验明真伪，若水体落在 -locked_water_side 则立刻翻转 ±180°，
        // 从根源消灭拐角 +180/-180 乒乓拉扯与掉头逆行。
        if (cfg.route_material == "white_line" && !guiding_back && !bypass_step_active &&
            move_step.status == RouteStatus::Follow && locked_water_side != 0 && !safe_water.empty()) {
            const double step_feet_x_720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
            const double step_feet_y_720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
            bool arm_flipped = false;
            const double fixed_angle = enforce_pond_water_side_angle_720(
                safe_water, geometry, cur_scale, step_feet_x_720, step_feet_y_720,
                move_step.angle, locked_water_side, &arm_flipped);
            if (arm_flipped) {
                constexpr double kRadToDeg = 180.0 / std::numbers::pi;
                const int old_err_deg = static_cast<int>(std::lround(
                    std::remainder(move_step.angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg));
                const int new_err_deg = static_cast<int>(std::lround(
                    std::remainder(fixed_angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg));
                move_step.angle = fixed_angle;
                move_step.heading = std::remainder(move_step.heading + std::numbers::pi, 2.0 * std::numbers::pi);
                detail::emit_info(
                    ctx,
                    std::string("白线航向与固定保水侧反向，已翻转 180° 对齐前进臂（偏角 ") +
                        std::to_string(old_err_deg) + "° -> " + std::to_string(new_err_deg) + "°）");
            }
        }
        bool water_edge_nudged = false;
        // 白线鱼塘岸边有实体碰撞不会落水，严禁在白线巡逻期间触发水缘避让扭偏或降速；
        // 仅非白线铺装/水缘模式保留水缘切线微调。
        if (cfg.route_material != "white_line" && !guiding_back && !(bypass_step_active && stall_bypass_backout_tried) &&
            ray_hits_water(safe_water, geometry, move_step.feet, move_step.angle, ctx.mapper->scale(), false)) {
            if (const auto adj = pick_tangent_water_avoid_angle(
                    safe_water, geometry, move_step.feet, move_step.angle, move_step.heading, ctx.mapper->scale());
                adj.has_value()) {
                move_step.angle = *adj;
                move_step.bend = true;
                water_edge_nudged = true;
                detail::emit_info(ctx, "路线前方贴近水缘，已向干燥侧切线微调避让");
            } else {
                // 三面贴水/岸边空气墙不直接触发致命误停，降速推进并统一交由既有 pond_movement_stalled 兜底。
                move_step.bend = true;
                water_edge_nudged = true;
                detail::emit_info(ctx, "路线前方紧贴水缘，保持低速推进并交由停滞自愈兜底");
            }
        }
        // P0-1 解耦「持续持杆推摇杆」与「副指点击疾跑」：
        // - 多指后端（Shizuku/Root）无论 enable_sprint 开关与否、直道或平缓弯道均经 route_cruise -> drive_cruise
        //   持续按住 contact 0 平滑更新角度与幅值，彻底消除逐帧 release_all + sleep_s(0.10) 的 ~571ms 抬指空窗；
        // - enable_sprint 仅控制是否在直道外圈稳态下通过副指 contact 2 点按 sprint_button；
        // - 单指无障碍后端继续降级至 route_step。
        // 单镜头控制器 · 严禁边跑边转 + 正常巡逻纯前向摇杆 + 拐角停步单次校准转镜到位：
        // 1) 直道行进期间镜头保持绝对静止，且摇杆始终只推正前（仅 ±18° 居中防偏微调，绝不用摇杆在拐角转弯）；
        // 2) 白线前向拐角预瞄（detect_pond_upcoming_corner_720）提前感知 90° 拐点，若当前处于疾跑态则短松摇杆断掉疾跑开关；
        // 3) 仅以白线自身切向偏角 heading_err_deg（不受横向偏心干扰）判定真拐角（>35°），松杆停步后按实测 0.48°/px
        //    单次匀速线性滑镜（<=220px，steps=8, step_s=0.012，~0.10s）一次转正，绝不拆多段、绝不过转来回转；
        // 4) 保留单弯 2 拍/135° 硬上限 + 1.0s 冷却，彻底杜绝原地空转。
        bool upcoming_corner = false;
        if (cfg.auto_lock_pitch && cfg.route_material == "white_line" &&
            !guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow &&
            locked_water_side != 0) {
            constexpr double kRadToDeg = 180.0 / std::numbers::pi;
            const double now_corner_s = ctx.clock->now_s();
            if (now_corner_s - last_corner_turn_s > 4.2) {
                last_corner_turn_sign = 0;
                corner_turn_burst_steps = 0;
                corner_turn_burst_deg = 0.0;
            }
            const double heading_err_deg =
                std::remainder(move_step.heading - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg;
            const double fwd_err_deg =
                std::remainder(move_step.angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg;
            const double corner_trigger_deg = (corner_turn_burst_steps > 0) ? 50.0 : 44.0;
            const bool in_corner_cooldown = (now_corner_s < corner_turn_cooldown_until_s) || (post_turn_forward_steps > 0);
            const bool need_stop_turn = !in_corner_cooldown && std::abs(heading_err_deg) > corner_trigger_deg;
            if (need_stop_turn) {
                if (corner_turn_burst_steps >= 2 || corner_turn_burst_deg >= 135.0) {
                    detail::emit_info(
                        ctx,
                        std::string("拐角停步转镜已达单弯上限（连转 ") +
                            std::to_string(corner_turn_burst_steps) + " 拍/" +
                            std::to_string(static_cast<int>(std::lround(corner_turn_burst_deg))) +
                            "°），立即正前迈步走出拐角");
                    corner_turn_burst_steps = 0;
                    corner_turn_burst_deg = 0.0;
                    last_corner_turn_sign = 0;
                    corner_turn_cooldown_until_s = now_corner_s + 1.0;
                    post_turn_forward_steps = 2;
                    const double escape_err_deg =
                        (std::abs(fwd_err_deg) > 120.0)
                            ? (static_cast<double>(-locked_water_side) * 12.0)
                            : std::clamp(fwd_err_deg, -18.0, 18.0);
                    move_step.angle = kHeadingForward + escape_err_deg * (std::numbers::pi / 180.0);
                } else {
                    ++running_mode_backward_blocks;
                    release_sprint_hold(TouchReleaseReason::Interact);
                    double turn_deg = heading_err_deg;
                    if (std::abs(turn_deg) >= 165.0) {
                        const int locked_turn_sign =
                            (last_corner_turn_sign != 0) ? last_corner_turn_sign : -locked_water_side;
                        turn_deg = static_cast<double>(locked_turn_sign) * 90.0;
                    } else if (std::abs(turn_deg) > 135.0) {
                        turn_deg = (turn_deg >= 0.0 ? 1.0 : -1.0) * 90.0;
                    } else {
                        turn_deg = std::clamp(turn_deg, -95.0, 95.0);
                    }
                    const double yaw_dx = pond_corner_yaw_dx(turn_deg);
                    const int cand_turn_sign = (yaw_dx > 0.0) ? 1 : (yaw_dx < 0.0 ? -1 : 0);
                    const bool bounce_locked =
                        (cand_turn_sign != 0 && last_corner_turn_sign != 0 &&
                         cand_turn_sign == -last_corner_turn_sign &&
                         (now_corner_s - last_corner_turn_s) < 4.0);
                    if (std::abs(yaw_dx) >= 20.0 && !bounce_locked) {
                        last_corner_turn_sign = cand_turn_sign;
                        last_corner_turn_s = now_corner_s;
                        ++corner_turn_burst_steps;
                        corner_turn_burst_deg += std::abs(turn_deg);
                        post_turn_forward_steps = 3;
                        detail::emit_info(
                            ctx,
                            std::string("拐角停步单次校准转镜（切向偏角 ") +
                                std::to_string(static_cast<int>(std::lround(heading_err_deg))) +
                                "°，dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) +
                                "，第 " + std::to_string(corner_turn_burst_steps) +
                                "/2 拍，保水" + (locked_water_side < 0 ? "左侧" : "右侧") + "）");
                        nav::drag_camera_yaw_calibrated(
                            stick, turn_deg, 105.0, 1.89,
                            [&]() { return ctx.should_stop() || elapsed(ctx, deadline); },
                            [&](double s) { ctx.clock->sleep_s(s); });
                        apply_camera_yaw_rotation(turn_deg);
                        if (std::abs(turn_deg) >= 45.0) {
                            fail_skip_zone.clear();
                        }
                        const double post_turn_now_s = ctx.clock->now_s();
                        last_corner_turn_s = post_turn_now_s;
                        corner_turn_cooldown_until_s = post_turn_now_s + 0.90;
                        last_water_cam_align_s = post_turn_now_s;
                        need_water_cam_realign = false;
                        water_cam_tracker.reset();
                        ctx.clock->sleep_s(0.04);
                        continue;
                    }
                }
            } else {
                if (post_turn_forward_steps > 0) {
                    --post_turn_forward_steps;
                } else if (std::abs(heading_err_deg) <= 25.0) {
                    corner_turn_burst_steps = 0;
                    corner_turn_burst_deg = 0.0;
                    if (std::abs(heading_err_deg) <= 18.0) {
                        last_corner_turn_sign = 0;
                    }
                }
                // 正常巡逻摇杆始终保持正前（仅 ±18° 居中防偏微调），严禁用摇杆在拐角转弯。
                const double clamped_err =
                    (std::abs(fwd_err_deg) > 120.0)
                        ? (static_cast<double>(-locked_water_side) * 12.0)
                        : std::clamp(fwd_err_deg, -18.0, 18.0);
                move_step.angle = kHeadingForward + clamped_err * (std::numbers::pi / 180.0);
                const ImageView corner_mask =
                    !move_step.mask.empty() ? move_step.mask.view() : active_scene.white_line_mask.view();
                if (!corner_mask.empty() && std::abs(heading_err_deg) <= 35.0) {
                    const double fx720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
                    const double fy720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
                    upcoming_corner = detect_pond_upcoming_corner_720(
                        corner_mask, geometry, cur_scale, fx720, fy720, move_step.heading);
                }
                if (upcoming_corner && sprint_state.last_visual_sprinting) {
                    release_sprint_hold(TouchReleaseReason::NormalHold);
                }
            }
        }
        const bool continuous_hold = stick.is_multitouch();
        const bool gentle_mode =
            move_step.bend || upcoming_corner || pivot_turn_active || guiding_back || canopy_coasting ||
            bypass_step_active || water_edge_nudged;
        const bool want_sprint = cfg.enable_sprint && continuous_hold && !gentle_mode && dead_end_ticks == 0;
        const bool step_visual_sprinting =
            want_sprint ? detect_is_sprinting(step_frame, *ctx.mapper) : false;
        if (before_step.empty() || bypass_step_active || guiding_back ||
            std::abs(std::remainder(move_step.angle - before_step_move_angle, 2.0 * std::numbers::pi)) > 0.785) {
            set_motion_anchor(step_frame, safe_water, ctx.clock->now_s(), move_step.angle);
        }
        after = {};
        last_move_angle = move_step.angle;
        last_move_mag = gentle_mode ? 0.86 : 1.0;
        bool slewed_camera_this_tick = false;
        auto nav_metric = route_metrics.measure(RoutePhase::Navigation);
        const double pond_nav_t0 = ctx.clock->now_s();
        if (continuous_hold) {
            if (!route_cruise(ctx, stick, move_step, gentle_mode, want_sprint)) {
                release_sprint_hold(TouchReleaseReason::Risk);
                if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                    fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
                }
                break;
            }
            if (want_sprint) {
                const double full_since = stick.move_full_outer_since_s();
                if (full_since >= 0.0) {
                    const double held_s = std::max(0.0, ctx.clock->now_s() - full_since);
                    if (held_s < kPondSprintFullHoldSettleS && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                        ctx.clock->sleep_s(kPondSprintFullHoldSettleS - held_s);
                    }
                }
                const std::uint64_t cur_gen = stick.move_hold_generation();
                if (cur_gen != sprint_state.last_hold_gen) {
                    sprint_state.last_hold_gen = cur_gen;
                    sprint_state.same_gen_dark_taps = 0;
                }
                if (step_visual_sprinting) {
                    sprint_state.last_visual_sprinting = true;
                    sprint_state.same_gen_dark_taps = 0;
                    stick.set_sprinting_state(true);
                } else {
                    sprint_state.last_visual_sprinting = false;
                    stick.set_sprinting_state(false);
                    const double sp_now = ctx.clock->now_s();
                    const double hold_s = (stick.move_full_outer_since_s() >= 0.0)
                                              ? std::max(0.0, sp_now - stick.move_full_outer_since_s())
                                              : 0.0;
                    if (stick.is_move_outer_ring_held() &&
                        hold_s >= kPondSprintFullHoldSettleS - 1e-6 &&
                        (sp_now - sprint_state.last_tap_s) >= kPondSprintTapDebounceS &&
                        sprint_state.same_gen_dark_taps < kPondSprintMaxDarkTapsPerGen) {
                        if (stick.tap_slot("sprint_button", 0.04, /*resume_move=*/true)) {
                            sprint_state.last_tap_s = ctx.clock->now_s();
                            ++sprint_state.same_gen_dark_taps;
                            stick.set_sprinting_state(true);
                        }
                    }
                }
            } else {
                sprint_state.last_visual_sprinting = false;
                stick.set_sprinting_state(false);
            }
            double slew_spent_s = 0.0;
            const bool forbid_moving_slew =
                (cfg.route_material == "white_line" && locked_water_side != 0);
            PondWaterSlewDecision slew_dec{};
            if (!forbid_moving_slew && cfg.auto_lock_pitch && cfg.fishing.use_onnx &&
                (!safe_water.empty() || (inland_ai != nullptr && locked_water_side != 0)) &&
                stall_heal_stage == StallHealStage::None && stall_bypass_remaining == 0) {
                const double deg_per_px = kPondTopDownDegPerPx720;
                const double feet_x_720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
                const double feet_y_720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
                if (!safe_water.empty()) {
                    if (const auto wc = compute_weighted_water_centroid_720(
                            safe_water, geometry, cur_scale, feet_x_720, feet_y_720);
                        wc.has_value()) {
                        const std::optional<double> follow_heading =
                            (cfg.route_material == "white_line" && move_step.status == RouteStatus::Follow)
                                ? std::optional<double>(move_step.heading)
                                : std::nullopt;
                        slew_dec = water_cam_tracker.evaluate_with_heading(
                            wc->x, wc->y, feet_x_720, feet_y_720, follow_heading, deg_per_px, locked_water_side);
                    } else if (locked_water_side != 0) {
                        slew_dec = water_cam_tracker.observe_missing_water(locked_water_side, deg_per_px);
                    } else {
                        slew_dec = water_cam_tracker.observe_skipped();
                    }
                } else if (locked_water_side != 0) {
                    slew_dec = water_cam_tracker.observe_missing_water(locked_water_side, deg_per_px);
                } else {
                    slew_dec = water_cam_tracker.observe_skipped();
                }
            } else {
                slew_dec = water_cam_tracker.observe_skipped();
            }
            if (!forbid_moving_slew && slew_dec.prefer_stop_realign && !slew_dec.should_slew &&
                (ctx.clock->now_s() - last_water_cam_align_s) >= 1.5) {
                need_water_cam_realign = true;
            }
            if (!forbid_moving_slew && slew_dec.should_slew) {
                const double damped_slew_dx = std::clamp(slew_dec.dx_720, -180.0, 180.0);
                const auto sr = stick.slew_camera(damped_slew_dx, 0.0, /*keep_contact_held=*/true);
                const double est_yaw_deg = sr.applied_dx_720 * kPondTopDownDegPerPx720;
                if (sr.ok && std::abs(est_yaw_deg) > 0.5) {
                    apply_camera_yaw_rotation(est_yaw_deg);
                    move_step.heading = rotate_pond_angle_by_camera_yaw(move_step.heading, est_yaw_deg);
                    move_step.angle = rotate_pond_angle_by_camera_yaw(move_step.angle, est_yaw_deg);
                    last_move_angle = move_step.angle;
                    if (std::abs(est_yaw_deg) >= 5.0 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                        (void)route_cruise(ctx, stick, move_step, gentle_mode, want_sprint);
                    }
                    const double slew_now = ctx.clock->now_s();
                    if (std::abs(sr.applied_dx_720) >= 15.0 && (slew_now - last_water_cam_align_s) >= 1.2) {
                        detail::emit_info(
                            ctx,
                            std::string("鱼塘巡逻主动转镜（dx=") +
                                std::to_string(static_cast<int>(std::lround(sr.applied_dx_720))) +
                                "，保水" + (locked_water_side < 0 ? "左侧" : (locked_water_side > 0 ? "右侧" : "前方")) +
                                "）");
                    }
                    last_water_cam_align_s = slew_now;
                    slew_spent_s = std::max(0.0, sr.actual_segment_ms * 0.001);
                    slewed_camera_this_tick = true;
                }
            } else if ((forbid_moving_slew || slew_dec.should_release_camera) && stick.is_camera_held()) {
                stick.release_camera(TouchReleaseReason::NormalHold);
            }
            // 急弯判定应按相对上一步航向的真实转向角（而非相对屏幕正上方 -90°），
            // 否则面向水域后沿水平岸线直行时每步都误判 sharp_steering=true 被锁死在 80ms 龟速步长。
            const double turn_delta_deg =
                moved ? std::abs(std::remainder(move_step.angle - last_move_angle, 2.0 * std::numbers::pi)) *
                            (180.0 / std::numbers::pi)
                      : 0.0;
            const bool sharp_steering = pivot_turn_active || turn_delta_deg >= 40.0;
            const double guide_back_slice_s =
                (last_guide_back_dist >= 55.0 * cur_scale) ? 0.26 : 0.14;
            const double gentle_slice_s =
                (tuning.cruise_step_s > 0.0)
                    ? std::min(kPondBendCruiseStepDurS, tuning.cruise_step_s)
                    : ((cfg.route_material == "white_line" && tuning.water_watch_enabled)
                           ? std::max(kPondBendCruiseStepDurS, 0.28)
                           : kPondBendCruiseStepDurS);
            const double step_slice_s =
                guiding_back
                    ? guide_back_slice_s
                    : (sharp_steering
                           ? kPondSharpBendCruiseStepDurS
                           : (gentle_mode ? gentle_slice_s
                                          : (tuning.cruise_step_s > 0.0 ? tuning.cruise_step_s : kPondSprintStepDurS)));
            const double rem_slice_s = std::max(0.0, step_slice_s - slew_spent_s);
            if (rem_slice_s > 0.005 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                // 持续水体算法检测水中鱼影（替代固定间隔盲目 sleep_s）：
                // 在巡航切片窗口内高频抓帧并运行轻量水体掩膜背景差分算法，一见鱼影即刻松杆刹停。
                const double slice_end_s = ctx.clock->now_s() + rem_slice_s;
                const double watch_slice_s = std::clamp(tuning.water_watch_slice_ms / 1000.0, 0.02, 0.20);
                const bool can_water_watch =
                    !tuning.running_mode && tuning.water_watch_enabled &&
                    (tuning.water_watch_during_guide_back || !guiding_back) &&
                    !bypass_step_active && !skip_search_once && pond_scene_water_valid(active_scene);
                while (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                    const double left_s = slice_end_s - ctx.clock->now_s();
                    if (left_s <= 0.005) break;
                    ctx.clock->sleep_s(std::min(left_s, watch_slice_s));
                    if (!can_water_watch || ctx.should_stop() || elapsed(ctx, deadline)) continue;
                    auto watch_cap = ctx.frames->capture();
                    if (!watch_cap.ok() || !frame_geometry_ok(ctx, watch_cap.value.view(), geometry, safe)) {
                        continue;
                    }
                    if (!route_frame_changed(step_frame, watch_cap.value.view())) {
                        continue;
                    }
                    if (water_watch_sees_fish(watch_cap.value.view(), active_scene, move_step.mask.view(),
                                              move_step.feet)) {
                        release_sprint_hold(TouchReleaseReason::Interact);
                        early_water_fish_braked = true;
                        PETIT_DBG_LOG(ctx, "[水体连续找鱼] 巡航切片中命中水中鱼影，立即松杆刹停");
                        break;
                    }
                }
            }
            // 多指连续持杆下正常弯道（move_step.bend）不再每拍松杆（避免 400ms ONNX 推理期原地刹车），
            // 仅原地 pivot 或水缘避让触发时松杆保安全。
            if ((pivot_turn_active || water_edge_nudged) && stick.is_move_held()) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
            }
        } else {
            release_sprint_hold(TouchReleaseReason::NormalHold);
            if (!route_step(ctx, stick, move_step)) {
                if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                    fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
                }
                break;
            }
        }
        if (!slewed_camera_this_tick) {
            prev_nearest = move_step.nearest;
            prev_heading = move_step.heading;
            has_prev_route = true;
        }
        heading = move_step.heading;
        moved = true;
        if (!guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow) {
            ++running_mode_lap_move_steps;
            maybe_count_running_lap();
        }
        if (!continuous_hold) {
            ctx.clock->sleep_s(0.10);
        }
        pond_nav_step_sum_s += std::max(0.0, ctx.clock->now_s() - pond_nav_t0);
        ++pond_nav_steps;
        last_cast_released_here = false;
    }

    stick.release_all();
    if (frames.failed()) {
        fail("pond_capture_unverified", "画面无法核验或显示区域发生变化，本轮已停止");
    } else if (frames.externally_stopped() && !pond_network_fatal) {
        fail("stopped", "已停止鱼塘钓鱼");
    } else if (elapsed(ctx, deadline) && (out.ok || out.error_code.empty())) {
        out.ok = true;
        out.error_code.clear();
        out.message = cfg.fishing.custom_stop ? "已达自定义最长时长" : "达到鱼塘钓鱼时长上限";
    } else if (out.message.empty()) {
        fail("pond_interrupted", "鱼塘钓鱼提前结束");
    }

    out.footprints_claimed = fp_state.total_claimed;
    out.summary = format_harvest_summary(out.harvest_counts, out.total_catches);
    if (out.radiant_catches > 0) {
        out.summary += "｜焕彩 ×" + std::to_string(out.radiant_catches);
    }
    if (out.footprints_claimed > 0) {
        if (!out.summary.empty()) out.summary += "｜";
        out.summary += "顺手领足迹 " + std::to_string(out.footprints_claimed) + " 项";
    }
    if (funnel.casts() > 0 || funnel.verify_rejects() > 0) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_s));
    }
    if (const std::string wd_summary = stall_watchdog.stats().format_summary_cn(); !wd_summary.empty()) {
        detail::emit_info(ctx, wd_summary);
    }
    if (const std::string audit_summary = skip_audit.format_summary_cn(); !audit_summary.empty()) {
        detail::emit_info(ctx, audit_summary);
    }
    const std::string_view pond_status =
        frames.failed() ? "interrupted"
                        : ((frames.externally_stopped() || ctx.should_stop()) && !pond_network_fatal)
                              ? "stopped"
                              : (out.ok ? "completed" : "interrupted");
    const std::string_view pond_interrupt_reason =
        (pond_status == "interrupted" && pond_network_fatal)
            ? std::string_view("network_fatal")
            : ((pond_status == "interrupted" &&
                detail::parse_eat_stop_reason(out.error_code) != detail::EatStopReason::None)
                   ? std::string_view(out.error_code)
                   : std::string_view{});
    session.finish(pond_status, pond_interrupt_reason);
    return out;
}

} // namespace petit
