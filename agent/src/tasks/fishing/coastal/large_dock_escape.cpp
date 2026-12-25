#include "petit/coastal/large_dock_escape.hpp"

#include <algorithm>
#include <cmath>

#include "petit/fishing_tuning_profile.hpp"

namespace petit::coastal {

namespace {

constexpr double kInlandGrassBonusWeight = 40.0;    // 适度趋陆奖励（封顶 +18 分，用于在陆侧扇区内细化方向）
constexpr double kAheadWoodTieBreakMax = 2.0;       // 同为无海无草方向时的极轻木板平局破除项
constexpr double kAheadWoodTieBreakScale = 250000.0;

constexpr double kOppositeSeaCentroidWeight = 70.0; // 三面环海码头圆周海面质心反方向（正背海陆侧轴）主导加分
constexpr double kOppositeSeaCentroidMinMag = 0.12; // 海面圆周向量模长门槛，低于此值说明未形成清晰海陆轴
constexpr double kTwoPi = 6.28318530717958647692;

constexpr double kDodgeFirstStallRad = 1.42;        // 首次停滞左/右横移滑墙约 81°（沿护栏平行扫找出口开口）
constexpr double kDodgeRepeatedStallRad = 1.65;     // 连续停滞微退+沿栏杆横移约 95°，脱离护栏/建筑凹角扫找阶梯开口

}  // namespace

bool is_trapped_on_large_dock(const LargeDockScanSample& sample) noexcept {
    const double eff_oc = std::max(sample.ocean_ratio, sample.raw_deep_ocean_ratio);
    const double eff_land = std::max(sample.inland_grass_ratio, sample.inland_snow_ratio);
    // 纯内陆草地/广场（零海面且高草地/雪地占比）绝不误判为大码头甲板。
    if (eff_oc < 0.01 && eff_land >= 0.25) {
        return false;
    }
    if (sample.under_feet_px >= kLargeDockEnterUnderFeetPx) {
        return true;
    }
    return sample.near_feet_px >= kLargeDockEnterNearFeetPx &&
           sample.total_px >= kLargeDockEnterTotalPx;
}

bool is_clear_of_large_dock(const LargeDockScanSample& sample) noexcept {
    return sample.under_feet_px < kLargeDockClearUnderFeetPx &&
           sample.near_feet_px < kLargeDockClearNearFeetPx;
}

bool is_direct_large_dock_exit(const LargeDockScanSample& sample, double min_grass) noexcept {
    const double eff_oc = std::max(sample.ocean_ratio, sample.raw_deep_ocean_ratio);
    const double eff_land = std::max(sample.inland_grass_ratio, sample.inland_snow_ratio);
    return eff_land >= min_grass && eff_oc <= kLargeDockDirectExitMaxOcean;
}

double score_large_dock_exit_heading(const LargeDockScanSample& sample) noexcept {
    const auto& ca = petit::active_coastal_avoid_profile();
    const double oc = std::clamp(sample.ocean_ratio, 0.0, 1.0);
    const double deep_oc = std::clamp(sample.raw_deep_ocean_ratio, 0.0, 1.0);
    const double eff_land = std::max(sample.inland_grass_ratio, sample.inland_snow_ratio);
    const double grass = std::min(std::clamp(eff_land, 0.0, 1.0), ca.dock_inland_grass_cap);
    const double clamped_ahead = static_cast<double>(
        std::clamp(sample.ahead_px, 0, static_cast<int>(kAheadWoodTieBreakScale)));
    const double wood_tie_break = (clamped_ahead / kAheadWoodTieBreakScale) * kAheadWoodTieBreakMax;

    // 大码头陆侧出口本身铺有木栈道，不能对 in_no_go_zone 或 ahead_px 做大额负惩罚；
    // 草地占比封顶在 dock_inland_grass_cap，避免绿顶船棚/围栏后灌木 90% 绿像素盖过真正的背海出口轴向。
    return -oc * ca.dock_ocean_penalty_weight - deep_oc * ca.dock_deep_ocean_penalty_weight +
           grass * kInlandGrassBonusWeight - wood_tie_break;
}

LargeDockHeadingChoice select_large_dock_exit_heading(
    const std::vector<LargeDockScanSample>& samples) noexcept {
    LargeDockHeadingChoice choice{};
    if (samples.empty()) {
        return choice;
    }

    const std::size_t n = samples.size();
    choice.min_ocean = 1.0;
    choice.max_ocean = 0.0;

    // 计算全周海面占比的圆周质心向量：三面环海大码头的海面质心反方向即为正背海陆侧斜坡轴线。
    // 严格跳过抓帧失败的无效样本（valid == false），严禁注入伪 100% 海面污染质心。
    const std::size_t ring_n = (n > 4) ? (n - 1) : n;
    double sea_cos = 0.0;
    double sea_sin = 0.0;
    int valid_count = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!samples[i].valid) {
            continue;
        }
        ++valid_count;
        const double eff_oc = std::max(samples[i].ocean_ratio, samples[i].raw_deep_ocean_ratio);
        choice.min_ocean = std::min(choice.min_ocean, eff_oc);
        choice.max_ocean = std::max(choice.max_ocean, eff_oc);
        if (i < ring_n) {
            const double theta = kTwoPi * static_cast<double>(i) / static_cast<double>(ring_n);
            sea_cos += eff_oc * std::cos(theta);
            sea_sin += eff_oc * std::sin(theta);
        }
    }
    if (valid_count == 0) {
        return choice;
    }
    choice.valid = true;

    const double sea_mag = std::hypot(sea_cos, sea_sin);
    const bool has_clear_sea_axis = (valid_count >= 4 && sea_mag >= kOppositeSeaCentroidMinMag);
    const double opp_angle = has_clear_sea_axis ? std::atan2(-sea_sin, -sea_cos) : 0.0;

    choice.best_index = -1;
    choice.best_score = -1e9;
    for (std::size_t i = 0; i < n; ++i) {
        if (!samples[i].valid) {
            continue;
        }
        double sc = score_large_dock_exit_heading(samples[i]);
        if (has_clear_sea_axis) {
            const double theta = kTwoPi * static_cast<double>(i % ring_n) / static_cast<double>(ring_n);
            const double align = std::max(0.0, std::cos(theta - opp_angle));
            sc += align * kOppositeSeaCentroidWeight;
        }
        if (choice.best_index < 0 || sc > choice.best_score) {
            choice.best_score = sc;
            choice.best_index = static_cast<int>(i);
        }
    }
    return choice;
}

int compute_large_dock_scan_steps(double deg_per_px720) noexcept {
    if (deg_per_px720 <= 1e-4) {
        return kLargeDockScanStepsMax;
    }
    const double step_deg = kLargeDockScanStepDxPx * deg_per_px720;
    const int needed_samples = static_cast<int>(std::ceil(360.0 / step_deg)) + 1;
    return std::clamp(needed_samples, kLargeDockScanStepsMin, kLargeDockScanStepsMax);
}

int compute_shortest_scan_turn_steps(int best_index, int total_steps) noexcept {
    if (total_steps <= 0) {
        return 0;
    }
    const int wrapped = ((best_index % total_steps) + total_steps) % total_steps;
    return (wrapped <= total_steps / 2) ? wrapped : (wrapped - total_steps);
}

int compute_exact_scan_rewind_steps(int best_index, int steps_dragged) noexcept {
    if (steps_dragged <= 0) {
        return 0;
    }
    const int clamped_best = std::clamp(best_index, 0, steps_dragged);
    return -(steps_dragged - clamped_best);
}

double compute_large_dock_stall_dodge_angle(
    double base_fwd_rad,
    int consecutive_stalls,
    int dodge_sign) noexcept {
    const double sign = (dodge_sign < 0) ? -1.0 : 1.0;
    const double offset = (consecutive_stalls >= 2) ? kDodgeRepeatedStallRad : kDodgeFirstStallRad;
    return base_fwd_rad + sign * offset;
}

bool should_rotate_camera_on_large_dock_stall(
    const LargeDockScanSample& sample,
    int consecutive_stalls) noexcept {
    const double eff_oc = std::max(sample.ocean_ratio, sample.raw_deep_ocean_ratio);
    const double eff_land = std::max(sample.inland_grass_ratio, sample.inland_snow_ratio);
    const bool land_exit_ahead =
        (eff_land >= kLargeDockLandLockMinGrass) &&
        (eff_oc < kLargeDockLandLockMaxOcean);
    // 出口草地就在正前方时，首次停滞多为灯柱/护栏边缘剐蹭，仅侧移绕开、不转偏镜头。
    if (land_exit_ahead && consecutive_stalls < 2) {
        return false;
    }
    return true;
}

double compute_large_dock_centerline_bias_rad(
    double left_edge_exposure,
    double right_edge_exposure,
    double max_bias_rad) noexcept {
    const double l = std::isfinite(left_edge_exposure) ? std::clamp(left_edge_exposure, 0.0, 1.0) : 0.0;
    const double r = std::isfinite(right_edge_exposure) ? std::clamp(right_edge_exposure, 0.0, 1.0) : 0.0;
    const double limit = std::isfinite(max_bias_rad) ? std::clamp(max_bias_rad, 0.0, 0.65) : 0.32;
    const double diff = l - r; // 左侧海面/护栏更迫近时 >0 -> 向右（正偏转）回到桥面中心线
    constexpr double kDeadband = 0.06;
    if (std::abs(diff) <= kDeadband) {
        return 0.0;
    }
    const double eff = (diff > 0.0) ? (diff - kDeadband) : (diff + kDeadband);
    return std::clamp(eff * 1.15, -limit, limit);
}

double compute_large_dock_centerline_walk_angle(
    double base_fwd_rad,
    double left_edge_exposure,
    double right_edge_exposure,
    double max_bias_rad) noexcept {
    return base_fwd_rad +
           compute_large_dock_centerline_bias_rad(left_edge_exposure, right_edge_exposure, max_bias_rad);
}

}  // namespace petit::coastal
