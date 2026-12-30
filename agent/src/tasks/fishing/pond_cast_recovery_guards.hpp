#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/pond.hpp"
#include "aim/aim_r24_guards.hpp"
#include "pond_cast_reach.hpp"

namespace petit {

// 仅钓金鱼品质谓词：严格过滤非金鱼（区分「仅金」与「金优先」语义）。
[[nodiscard]] inline bool is_gold_only_quality(std::string_view q) noexcept {
    return q == "gold_only" || q == "golden";
}

// 金鱼优先品质谓词：统一识别界面正式键 "gold_priority"、兼容别名 "gold_first"/"gold" 与仅金键 "gold_only"/"golden"。
[[nodiscard]] inline bool is_gold_priority_quality(std::string_view q) noexcept {
    return q == "gold_priority" || q == "gold_first" || q == "gold" || is_gold_only_quality(q);
}

// Shift Left 多鱼同屏原地换鱼筛选判据：
// 当某条鱼因虚线/红球/限幅取消时，允许原地切换到同屏另一条明显不同的合法可达鱼影，
// 避免在多鱼水域因单鱼失败直接迈步走人、忽略其余可钓鱼影。
// 红球早停后要求候选鱼与刚被阻挡的鱼拉开 >=85px 或方位角偏移 >=22°，确保避开同一石埂阻挡扇区。
[[nodiscard]] inline bool is_distinct_same_spot_alt_fish_720(Point cand,
                                                             Point feet,
                                                             const std::vector<Point>& cancelled_pts,
                                                             double scale,
                                                             bool after_knob_red) noexcept {
    const double s = std::max(0.25, scale);
    const double min_sep = (after_knob_red ? 85.0 : 65.0) * s;
    for (const Point& prev : cancelled_pts) {
        if (prev.x <= 0 && prev.y <= 0) continue;
        const double d = std::hypot(static_cast<double>(cand.x - prev.x),
                                    static_cast<double>(cand.y - prev.y));
        if (d <= min_sep) {
            if (!after_knob_red) return false;
            const double ang_cand = std::atan2(static_cast<double>(cand.y - feet.y),
                                               static_cast<double>(cand.x - feet.x));
            const double ang_prev = std::atan2(static_cast<double>(prev.y - feet.y),
                                               static_cast<double>(prev.x - feet.x));
            const double diff_deg = std::abs(std::remainder(ang_cand - ang_prev, 2.0 * std::numbers::pi)) *
                                    (180.0 / std::numbers::pi);
            if (d <= 65.0 * s || diff_deg < 22.0) return false;
        }
    }
    return true;
}

// Shift Left 坐标系隔离不变量：
// fail_skip_zone 与原地换鱼 alt_pool 均运行在「巡逻视角」坐标系下；
// 进瞄按下抛竿后镜头会平移/缩放 120~240px，live() 刷新后的 tracked 与 aim.final_fish/final_bobber
// 处于「瞄准视角」坐标系，严禁写入巡逻跳过区以免误拉黑 200px 外的无辜真鱼。
[[nodiscard]] inline Point resolve_patrol_skip_zone_point(Point initial_locked_pt,
                                                          Point current_tracked_pt) noexcept {
    if (initial_locked_pt.x > 0 && initial_locked_pt.y > 0) {
        return initial_locked_pt;
    }
    return current_tracked_pt;
}

// 3D 斜俯视地平面归一化脚距（720p 像素）：
// 上半屏远景 (dy < 0) 受俯仰压缩需按 /0.65 还原真实地距；
// 下半屏近景 (dy > 0) 受透视放大，绝不可再 /0.65 虚增地距导致把近岸内盲环鱼误判为远鱼前冲。
[[nodiscard]] inline double estimate_pond_ground_dist_720(double dx_720, double dy_720) noexcept {
    const double eff_dy = (dy_720 < 0.0) ? (dy_720 / 0.65) : (dy_720 * 0.80);
    return std::hypot(dx_720, eff_dy);
}

struct PondPreCastTurnInput {
    double fish_turn_ang = 0.0;
    double heading = 0.0;
    double last_move_angle = 0.0;
    int locked_water_side = 0;
    bool last_cast_released_here = false;
    double fish_ground_dist_720 = 220.0;
    double base_mag = 0.42;
    double min_turn_mag = 0.54;
    double large_turn_dur_s = 0.160;
    double settle_s = 0.040;
    double fish_dy_720 = 0.0;
    double skip_turn_max_deg = 12.0;
};

struct PondPreCastTurnPlan {
    bool should_turn = false;
    bool normal_clamped = false;
    double turn_diff_deg = 0.0;
    double effective_turn_ang = 0.0;
    double turn_mag = 0.0;
    double turn_dur_s = 0.0;
    double settle_s = 0.0;
};

// 普适抛竿前身体转向物理规划器（Shift Left 纯函数）：
// 1) 同位连钓 <=15° 或常规极小偏角 <=12° 严禁无意义前推跨步导致鱼影位移与进瞄失锁；
// 2) 对齐 Run 36/50 稳健原地轻转基准（120/140/160ms @ 0.54/0.56/0.60, settle 40ms），防止跨步过冲；
// 3) 若目标鱼已贴身落入近距内盲环边缘 (<130px，前景近景 dy>35px 时 <170px)，收紧至 <=0.52 / <=135ms 原地微转避免前冲贴脸。
[[nodiscard]] inline PondPreCastTurnPlan plan_pond_pre_cast_turn(const PondPreCastTurnInput& in) noexcept {
    PondPreCastTurnPlan plan{};
    const double diff_rad = std::remainder(in.fish_turn_ang - in.last_move_angle, 2.0 * std::numbers::pi);
    plan.turn_diff_deg = diff_rad * (180.0 / std::numbers::pi);
    const double abs_diff = std::abs(plan.turn_diff_deg);

    const double skip_deg = std::clamp(in.skip_turn_max_deg, 12.0, 50.0);
    if (in.last_cast_released_here && abs_diff <= std::max(15.0, skip_deg)) {
        return plan;
    }
    if (abs_diff <= skip_deg && std::isfinite(in.last_move_angle)) {
        return plan;
    }

    plan.should_turn = true;
    plan.effective_turn_ang = clamp_pond_large_turn_to_water_normal(
        in.fish_turn_ang, in.heading, in.locked_water_side, abs_diff);
    plan.normal_clamped =
        std::abs(std::remainder(plan.effective_turn_ang - in.fish_turn_ang, 2.0 * std::numbers::pi)) > 1e-3;

    const double base_mag = std::clamp(in.base_mag, 0.35, 0.85);
    const double min_mag = std::clamp(in.min_turn_mag, 0.40, 0.85);
    const double large_dur = std::clamp(in.large_turn_dur_s, 0.08, 0.28);
    const double base_settle = std::clamp(in.settle_s, 0.02, 0.16);

    if (abs_diff > 65.0) {
        plan.turn_mag = std::clamp(std::max(base_mag, min_mag + 0.06), 0.45, 0.72);
        plan.turn_dur_s = large_dur;
        plan.settle_s = base_settle;
    } else if (abs_diff > 35.0) {
        plan.turn_mag = std::clamp(std::max(base_mag, min_mag + 0.02), 0.45, 0.68);
        plan.turn_dur_s = std::clamp(large_dur * 0.875, 0.075, large_dur);
        plan.settle_s = std::clamp(base_settle * 0.85, 0.020, 0.12);
    } else {
        plan.turn_mag = std::clamp(std::max(base_mag, min_mag), 0.42, 0.64);
        plan.turn_dur_s = std::clamp(large_dur * 0.75, 0.070, large_dur);
        plan.settle_s = std::clamp(base_settle * 0.75, 0.020, 0.10);
    }

    const double near_feet_cap_dist_720 = (in.fish_dy_720 > 35.0) ? 170.0 : 130.0;
    if (std::isfinite(in.fish_ground_dist_720) && in.fish_ground_dist_720 > 1.0 &&
        in.fish_ground_dist_720 < near_feet_cap_dist_720) {
        plan.turn_mag = std::min(plan.turn_mag, 0.52);
        plan.turn_dur_s = std::min(plan.turn_dur_s, 0.135);
    }
    return plan;
}

enum class PondClampRecoveryAction {
    GiveUpAndSkip = 0,
    RealignBodyAndRetryOnce,
    TangentialSoftStep,
};

struct PondClampRecoveryInput {
    Point pre_aim_feet{};
    Point pre_aim_fish{};
    std::optional<Point> initial_bobber;
    std::optional<Point> initial_fish;
    Point final_fish{};
    double scale = 1.0;
    double heading = 0.0;
    int locked_water_side = 0;
    double min_misalign_deg = 22.0;
    double inner_blind_max_dist_720 = 168.0;
    double max_catchable_dist_720 = 285.0;
    bool enable_realign = true;
    bool already_retried = false;
};

struct PondClampRecoveryPlan {
    PondClampRecoveryAction action = PondClampRecoveryAction::GiveUpAndSkip;
    double measured_angle_err_deg = 0.0;
    double measured_fish_dist_720 = 0.0;
    double realign_angle_rad = 0.0;
    bool cap_realign_gentle_mag = false;
};

// 普适限幅几何诊断与闭环自愈规划器：
// 优先使用零杆首帧同坐标系 (initial_bobber, initial_fish) 还原角色真实朝向与脚距（无 initial_fish 时回退 final_fish）：
// 1) 极贴岸深度内盲环 (<130px，前景近景 <180px)：直接沿岸切向轻挪打开斜距（首次不拉黑）；
// 2) 实测偏角 >= min_misalign_deg 且鱼在可钓区内 -> 单次闭环朝鱼转正重瞄（130~inner_blind 温和限幅防压近）；
// 3) 朝向已对齐但落入近身最小抛距内盲环 (< inner_blind) -> 沿岸切向微步打开斜距且首次不拉黑；
// 4) 真超距或已用尽单次重试额度 -> 立即放弃并移步跳过。
[[nodiscard]] inline PondClampRecoveryPlan assess_pond_clamp_recovery(
    const PondClampRecoveryInput& in) noexcept {
    PondClampRecoveryPlan out{};
    const Point ref_fish =
        (in.initial_fish.has_value() && in.initial_fish->x > 0 && in.initial_fish->y > 0)
            ? *in.initial_fish
            : in.final_fish;
    if (in.already_retried || !in.initial_bobber.has_value() ||
        in.initial_bobber->x <= 0 || in.initial_bobber->y <= 0 ||
        ref_fish.x <= 0 || ref_fish.y <= 0 ||
        in.pre_aim_feet.x <= 0 || in.pre_aim_feet.y <= 0) {
        return out;
    }
    const double s = std::max(0.25, in.scale);
    // 复用统一进瞄坐标系脚位还原（支持 <=240px 平移补偿，超限严禁退回未补偿旧脚位）。
    const auto aim_feet = estimate_aim_camera_feet(in.pre_aim_feet, in.pre_aim_fish, ref_fish, s);
    if (!aim_feet.has_value()) {
        return out;
    }
    const double aim_fx = aim_feet->x;
    const double aim_fy = aim_feet->y;
    const double bob_dx = static_cast<double>(in.initial_bobber->x) - aim_fx;
    const double bob_dy = static_cast<double>(in.initial_bobber->y) - aim_fy;
    const double fish_dx = static_cast<double>(ref_fish.x) - aim_fx;
    const double fish_dy = static_cast<double>(ref_fish.y) - aim_fy;
    if (std::hypot(bob_dx, bob_dy) < 20.0 * s || std::hypot(fish_dx, fish_dy) < 10.0 * s) {
        return out;
    }

    const double face_ang = std::atan2(bob_dy, bob_dx);
    const double fish_ang = std::atan2(fish_dy, fish_dx);
    const double ang_err_deg =
        std::abs(std::remainder(fish_ang - face_ang, 2.0 * std::numbers::pi)) * (180.0 / std::numbers::pi);
    const double fish_dist_720 = std::hypot(fish_dx, fish_dy) / s;
    const double fish_dy_720 = fish_dy / s;

    out.measured_angle_err_deg = ang_err_deg;
    out.measured_fish_dist_720 = fish_dist_720;
    out.realign_angle_rad = clamp_pond_large_turn_to_water_normal(
        fish_ang, in.heading, in.locked_water_side, ang_err_deg);

    const double min_misalign = std::clamp(in.min_misalign_deg, 12.0, 90.0);
    const bool in_foreground_blind_band = (fish_dy_720 > 35.0);
    const double inner_blind = std::clamp(
        in_foreground_blind_band ? std::max(in.inner_blind_max_dist_720, 185.0)
                                 : in.inner_blind_max_dist_720,
        110.0, 210.0);
    const double max_catch = std::clamp(in.max_catchable_dist_720, 180.0, 380.0);
    const double deep_inner_blind = std::min(in_foreground_blind_band ? 180.0 : 130.0, inner_blind);
    const double fish_ground_dist_720 = estimate_pond_ground_dist_720(fish_dx / s, fish_dy_720);

    if (fish_dist_720 < deep_inner_blind) {
        out.action = PondClampRecoveryAction::TangentialSoftStep;
        return out;
    }
    if (in.enable_realign && ang_err_deg >= min_misalign &&
        fish_dist_720 <= max_catch && fish_ground_dist_720 <= max_catch + 15.0) {
        out.action = PondClampRecoveryAction::RealignBodyAndRetryOnce;
        out.cap_realign_gentle_mag = (fish_dist_720 < inner_blind);
        return out;
    }
    if (fish_dist_720 < inner_blind) {
        out.action = PondClampRecoveryAction::TangentialSoftStep;
        return out;
    }
    return out;
}

// 鱼塘单次瞄准尝试的实时视觉与放行状态（Shift Left 原子重置不变量）：
// 主抛、闭环转正重瞄、同屏换鱼与红球强对准重试均统一经 reset_for_new_attempt() 复位。
struct PondAimLiveAttemptState {
    bool release_verified = false;
    bool saw_live_fish = false;
    bool has_live_aim_scene = false;
    bool tried_live_resegment = false;
    bool live_miss_logged = false;
    double last_live_fish_t = -1e9;

    void reset_for_new_attempt() noexcept {
        release_verified = false;
        saw_live_fish = false;
        has_live_aim_scene = false;
        tried_live_resegment = false;
        live_miss_logged = false;
        last_live_fish_t = -1e9;
    }
};

// 普适同屏换鱼预算决策（Shift Left 单一真相源）：
// 红球早停或空水无实时鱼影取消至多换鱼 1 次；明确见过真鱼的限幅/虚线取消保留至多 2 次同屏换鱼。
[[nodiscard]] inline int resolve_pond_alt_retry_budget(bool invalid_knob_early_abort,
                                                       bool saw_live_fish,
                                                       bool clamped,
                                                       bool dashed_aborted) noexcept {
    if (invalid_knob_early_abort) {
        return 1;
    }
    if (!saw_live_fish && !clamped && !dashed_aborted) {
        return 1;
    }
    return 2;
}

// 同屏换鱼失败后的早停判定：若换鱼仍触发红球死锁或全程未见过实时鱼影（非限幅/虚线），立刻终止换鱼改为移步脱困。
[[nodiscard]] inline bool should_stop_pond_alt_retries_after_fail(bool invalid_knob_early_abort,
                                                                  bool saw_live_fish,
                                                                  bool clamped,
                                                                  bool dashed_aborted) noexcept {
    if (invalid_knob_early_abort) {
        return true;
    }
    return !saw_live_fish && !clamped && !dashed_aborted;
}

// 近岸内盲环首次限幅 (wl_soft_near_clamp) 后的原地换鱼过滤：仅放行地平面脚距 >=165px 的同屏邻鱼。
[[nodiscard]] inline bool is_alt_fish_outside_soft_near_clamp_blind_ring(Point cand_pt,
                                                                         Point feet,
                                                                         double scale) noexcept {
    const double s = std::max(0.25, scale);
    const double dx_720 = static_cast<double>(cand_pt.x - feet.x) / s;
    const double dy_720 = static_cast<double>(cand_pt.y - feet.y) / s;
    return estimate_pond_ground_dist_720(dx_720, dy_720) >= 165.0;
}

// 低纹理路段连续未确认推进进展的分级处置（第 3 / 第 6 步优先触发无水侧正交绕障，超 max_steps 时安全停机）。
enum class PondLowTextureStallAction {
    Continue = 0,
    TriggerDryBypass,
    FailUnverified,
};

[[nodiscard]] inline PondLowTextureStallAction evaluate_pond_low_texture_stall(
    int low_texture_steps,
    int max_steps,
    int stall_bypass_remaining,
    int stall_bypass_steps_total,
    int max_bypass_steps) noexcept {
    if (low_texture_steps > max_steps) {
        return PondLowTextureStallAction::FailUnverified;
    }
    if (stall_bypass_remaining == 0 && stall_bypass_steps_total < max_bypass_steps &&
        (low_texture_steps == 3 || low_texture_steps == 6)) {
        return PondLowTextureStallAction::TriggerDryBypass;
    }
    return PondLowTextureStallAction::Continue;
}

// 预对准后原鱼失联切换同帧兜底鱼影的内盲环护栏（常规地距 <130px，前景近景 dy>35px 时 <170px 拒绝切换）。
[[nodiscard]] inline bool is_pond_reacquire_switch_outside_inner_blind(
    Point cand_pt,
    Point feet,
    double scale) noexcept {
    const double s = std::max(0.25, scale);
    const double dx_720 = static_cast<double>(cand_pt.x - feet.x) / s;
    const double dy_720 = static_cast<double>(cand_pt.y - feet.y) / s;
    const double ground_dist_720 = estimate_pond_ground_dist_720(dx_720, dy_720);
    const double min_dist_720 = (dy_720 > 35.0) ? 170.0 : 130.0;
    return ground_dist_720 >= min_dist_720;
}

// 绕障单步策略决策：白线保水侧触发反向退离时启用「先退 1 步 + 再沿原前向角干侧斜绕 1 步」两步闭环。
enum class PondBypassStepMode {
    NormalOrthogonal = 0,
    BackoutDirect,
    WrapAroundOriginalAfterBackout,
};

[[nodiscard]] inline PondBypassStepMode select_pond_bypass_step_mode(
    bool backout_tried,
    bool wrap_after_backout,
    int bypass_remaining) noexcept {
    if (!backout_tried) {
        return PondBypassStepMode::NormalOrthogonal;
    }
    if (wrap_after_backout && bypass_remaining == 1) {
        return PondBypassStepMode::WrapAroundOriginalAfterBackout;
    }
    return PondBypassStepMode::BackoutDirect;
}

// 同停点限幅换鱼局部去重判定：仅在未发生大镜头平移 (<=60px@720p) 且 final_fish 偏离 >=45px 时加入局部去重表。
[[nodiscard]] inline bool should_add_clamped_final_fish_to_same_spot_cancelled(
    bool clamped,
    Point patrol_pt,
    std::optional<Point> initial_fish,
    Point final_fish,
    double scale) noexcept {
    if (!clamped || !initial_fish.has_value() ||
        patrol_pt.x <= 0 || patrol_pt.y <= 0 ||
        initial_fish->x <= 0 || initial_fish->y <= 0 ||
        final_fish.x <= 0 || final_fish.y <= 0) {
        return false;
    }
    const double s = std::max(0.25, scale);
    const double pan_720 = std::hypot(
        static_cast<double>(initial_fish->x - patrol_pt.x),
        static_cast<double>(initial_fish->y - patrol_pt.y)) / s;
    if (pan_720 > 60.0) {
        return false;
    }
    const double shift_720 = std::hypot(
        static_cast<double>(final_fish.x - patrol_pt.x),
        static_cast<double>(final_fish.y - patrol_pt.y)) / s;
    return shift_720 >= 45.0;
}

// 瞄准实时检鱼 (live) 纵向可达包络守卫：保留 [min(wl_min_cy, 210), 580]@720p，拦截上下边界不可达跳锁。
[[nodiscard]] inline bool is_pond_live_aim_fish_cy_plausible(
    int fish_cy,
    double scale,
    double wl_min_fish_cy_720) noexcept {
    if (wl_min_fish_cy_720 <= 0.0) {
        return true;
    }
    const double s = std::max(0.25, scale);
    const double cy_720 = static_cast<double>(fish_cy) / s;
    const double min_cy_720 = std::min(wl_min_fish_cy_720, 210.0);
    constexpr double kMaxLiveCy720 = 580.0;
    return cy_720 >= min_cy_720 && cy_720 <= kMaxLiveCy720;
}

// 钓后原地连钓复用缓存水域场景门控（Shift Left 纯函数）：
// 刚完成单鱼钓获且未移动、未压视角转镜、缓存同尺寸有效时放行预检与复用。
[[nodiscard]] inline bool should_reuse_post_catch_cached_scene(
    bool is_white_line,
    bool chain_fish_ready,
    bool fishing_last_tick,
    bool move_held,
    bool has_valid_cached_scene,
    bool same_frame_size,
    bool need_water_cam_realign) noexcept {
    return is_white_line && chain_fish_ready && fishing_last_tick && !move_held &&
           has_valid_cached_scene && same_frame_size && !need_water_cam_realign;
}

// 瞄准取消后是否允许原地连钓复用缓存场景（Shift Left 纯函数）：
// 若取消阶段已执行移步脱困/绕角/靠岸位移，角色位置与水域掩膜已失效，严禁复用旧场景。
[[nodiscard]] inline bool should_chain_after_aim_cancel(bool recovery_walked) noexcept {
    return !recovery_walked;
}

// 多核设备分割前预刹与钓后复扫 ONNX 鱼影门控（Shift Left 纯函数）：
// 必须以 allow_parallel 为门控，单核低配设备自动回退轻量 CV 兜底。
[[nodiscard]] inline bool should_use_onnx_pre_seg_fish_check(
    bool is_white_line,
    bool use_onnx,
    bool fish_ai_ready,
    bool allow_parallel) noexcept {
    return is_white_line && use_onnx && fish_ai_ready && allow_parallel;
}

struct PondLocalSyncCandidate {
    Point center{};
    bool is_gold = false;
    bool reachable = true;
};

// 局部裁窗检鱼同步主追踪目标守卫（Shift Left 纯函数）：
// - 对齐 detect_live_aim_fish 的纵向包络、品质优先、锚距与脚距约束；
// - 建立 live 后锚距收紧至 <=kAimR24RelocateGuardFarNeighbor720 (85px)，防越过防邻鱼护栏劫持远处邻鱼；
// - 未建立 live 时允许 <=220px 重标定，且调用方不得提前置 saw_live_fish=true。
[[nodiscard]] inline std::optional<std::size_t> select_pond_local_sync_fish_idx(
    const std::vector<PondLocalSyncCandidate>& candidates,
    Point tracked_center,
    bool tracked_is_gold,
    Point feet,
    double scale,
    bool saw_live_fish,
    double wl_min_fish_cy_720,
    std::string_view target_quality) noexcept {
    const double s = std::max(0.25, scale);
    const bool gold_only = is_gold_only_quality(target_quality);
    const bool gold_priority = is_gold_priority_quality(target_quality);
    const double max_anchor_d =
        (saw_live_fish ? kAimR24RelocateGuardFarNeighbor720 : 220.0) * s;
    const double tracked_feet_d = std::hypot(
        static_cast<double>(tracked_center.x - feet.x),
        static_cast<double>(tracked_center.y - feet.y));
    const double max_feet_d = tracked_feet_d + 35.0 * s;

    auto find_best = [&](bool require_same_gold) -> std::optional<std::size_t> {
        std::optional<std::size_t> best_idx;
        double best_d = max_anchor_d;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            if (gold_only && !c.is_gold) continue;
            if (require_same_gold && c.is_gold != tracked_is_gold) continue;
            if (!is_pond_live_aim_fish_cy_plausible(c.center.y, s, wl_min_fish_cy_720)) continue;
            if (saw_live_fish) {
                if (!c.reachable) continue;
                const double cand_feet_d = std::hypot(
                    static_cast<double>(c.center.x - feet.x),
                    static_cast<double>(c.center.y - feet.y));
                if (cand_feet_d > max_feet_d) continue;
            }
            const double d = std::hypot(
                static_cast<double>(c.center.x - tracked_center.x),
                static_cast<double>(c.center.y - tracked_center.y));
            if (d <= best_d) {
                best_d = d;
                best_idx = i;
            }
        }
        return best_idx;
    };

    if (auto same_q = find_best(/*require_same_gold=*/true); same_q.has_value()) {
        return same_q;
    }
    if (gold_only || (gold_priority && tracked_is_gold)) {
        return std::nullopt;
    }
    return find_best(/*require_same_gold=*/false);
}

// 低纹理直道纯陆地帧差推进检验（Shift Left 纯函数）：
// 夜间/雪地纯色砖道上直线疾跑时，白线最近点与航向均不变且 VO 易报 LowTexture；
// 在中景地面带（x∈[18%,82%], y∈[18%,84%]）剔除角色自身框与水体掩膜像素，计算纯陆地 Rec.601 亮度 MAD：
// - 真卡路缘时，即便水波荡漾或角色原地呼吸，纯陆地像素几乎静止（MAD < 1.2），正常累计绕障脱困；
// - 直线推进时，石坎砖缝、草边与光影整体滚动（MAD >= 2.8），确认推进并清零低纹理误绕障计数。
constexpr double kPondLowTextureDryGroundProgressMad = 2.8;

[[nodiscard]] inline double compute_pond_dry_ground_motion_mad(
    const ImageView& prev,
    const ImageView& cur,
    const ImageView& water_mask = {}) noexcept {
    if (prev.empty() || cur.empty() ||
        prev.width() != cur.width() || prev.height() != cur.height() ||
        prev.channels() != cur.channels() || prev.channels() <= 0) {
        return -1.0;
    }
    const int w = prev.width();
    const int h = prev.height();
    const int ch = prev.channels();
    const int x0 = (w * 18) / 100;
    const int x1 = (w * 82) / 100;
    const int y0 = (h * 18) / 100;
    const int y1 = (h * 84) / 100;
    const int ax0 = (w * 42) / 100;
    const int ax1 = (w * 58) / 100;
    const int ay0 = (h * 36) / 100;
    const int ay1 = (h * 64) / 100;
    const bool use_mask = !water_mask.empty() && water_mask.channels() == 1 &&
                          water_mask.width() > 0 && water_mask.height() > 0;
    const int mw = use_mask ? water_mask.width() : 0;
    const int mh = use_mask ? water_mask.height() : 0;
    constexpr int kStep = 4;
    std::int64_t diff_sum = 0;
    std::int64_t sample_cnt = 0;
    for (int y = y0; y < y1; y += kStep) {
        const auto* prow = prev.row(y);
        const auto* crow = cur.row(y);
        const std::uint8_t* mrow = nullptr;
        if (use_mask) {
            const int my = std::clamp((y * mh) / h, 0, mh - 1);
            mrow = water_mask.row(my);
        }
        const bool in_ay = (y >= ay0 && y <= ay1);
        for (int x = x0; x < x1; x += kStep) {
            if (in_ay && x >= ax0 && x <= ax1) {
                continue;
            }
            if (use_mask) {
                const int mx = std::clamp((x * mw) / w, 0, mw - 1);
                if (mrow[mx] > 0u) {
                    continue;
                }
            }
            int yp = 0;
            int yc = 0;
            const int off = x * ch;
            if (ch >= 3) {
                yp = (29 * static_cast<int>(prow[off]) + 150 * static_cast<int>(prow[off + 1]) +
                      77 * static_cast<int>(prow[off + 2])) >> 8;
                yc = (29 * static_cast<int>(crow[off]) + 150 * static_cast<int>(crow[off + 1]) +
                      77 * static_cast<int>(crow[off + 2])) >> 8;
            } else {
                yp = static_cast<int>(prow[off]);
                yc = static_cast<int>(crow[off]);
            }
            diff_sum += std::abs(yc - yp);
            ++sample_cnt;
        }
    }
    if (sample_cnt < 40) {
        return -1.0;
    }
    return static_cast<double>(diff_sum) / static_cast<double>(sample_cnt);
}

[[nodiscard]] inline bool pond_low_texture_dry_ground_progressed(double dry_mad) noexcept {
    return std::isfinite(dry_mad) && dry_mad >= kPondLowTextureDryGroundProgressMad;
}

// 白线鱼塘 v037/v040 全天普适高吞吐运行态默认优化（Shift Left 单一真相源，对齐 R16/R21 跨昼夜实测 Champion）：
// 保持 PondHotTuningProfile{} 全局契约供海钓/河钓与通用单测不变，
// 仅在白线鱼塘运行期对仍等于全局默认值的字段套用经跨昼夜实机验证的全天普适参数；
// 任何在 fishing.json / pond_tuning.json / inline_override 中显式定制的字段均严格保留不被覆盖。
inline void apply_white_line_v040_runtime_defaults(PondHotTuningProfile& hot,
                                                   bool use_v7_fast_route) noexcept {
    const PondHotTuningProfile def{};
    auto upgrade_d = [&](double PondHotTuningProfile::*m, double fast_val) {
        if (std::abs(hot.*m - def.*m) <= 1e-9) {
            hot.*m = fast_val;
        }
    };
    upgrade_d(&PondHotTuningProfile::cast_hold_before_drag_s, 0.11);
    upgrade_d(&PondHotTuningProfile::first_jump_glide_guard_s, 0.28);
    // 白线 KPI 跨 10 分钟实证甜点：配合线性区增益校准与透视冷启动，0.94 首跳 + 24Hz(42ms) + 0.08s 在途窗，
    // 既显著压低 AIM hit 均值/p95 与 verify2 重定位，又杜绝 0.98/外圈过激补偿引发的 dragged_into_red 过冲撞岸。
    upgrade_d(&PondHotTuningProfile::first_jump_frac_override, 0.94);
    upgrade_d(&PondHotTuningProfile::v040_inflight_fresh_s, 0.08);
    // 解除默认 14Hz (71.4ms) 瞄准主循环节拍下限，统一至经实机验证的 24Hz (42ms) 高响应节拍。
    upgrade_d(&PondHotTuningProfile::aim_min_loop_period_ms, 42.0);
    upgrade_d(&PondHotTuningProfile::max_stick_radius_720, 430.0);
    // 严格保留 Run 128/129/R21 实证最优零微调直放半径 50px。
    upgrade_d(&PondHotTuningProfile::solid_zero_nudge_max_dist_720, 50.0);
    upgrade_d(&PondHotTuningProfile::solid_zero_nudge_max_dy_720, 32.0);
    upgrade_d(&PondHotTuningProfile::solid_one_nudge_max_dist_720, 56.0);
    upgrade_d(&PondHotTuningProfile::solid_wide_max_dist_720, 56.0);
    upgrade_d(&PondHotTuningProfile::solid_edge_saturated_max_dist_720, 58.0);
    // R11/R13/R16/R21 跨昼夜空间门禁固化：过滤反侧跨砖(opp<=10)、极高远墙(upper>=215)、极右(dx_wl<=330)与底缘未入水(lower<=490)。
    upgrade_d(&PondHotTuningProfile::side_level_max_dx_wl_720, 330.0);
    upgrade_d(&PondHotTuningProfile::upper_bank_min_cy_720, 215.0);
    upgrade_d(&PondHotTuningProfile::lower_bank_max_cy_720, 490.0);
    upgrade_d(&PondHotTuningProfile::opposite_side_max_dx_720, 10.0);
    // 留出 15° 安全裕度位于 ±55° 抛竿扇区内，预对准转身耗时较 R0 降 30%+。
    upgrade_d(&PondHotTuningProfile::pre_cast_turn_skip_deg, 40.0);
    upgrade_d(&PondHotTuningProfile::pre_cast_turn_settle_s, 0.020);
    // R8-R21 跨 14 轮实证：关闭 52.6% 低命中走离白线贴坎（shore=0），FailAIM 腰斩且全程零额外移步。
    upgrade_d(&PondHotTuningProfile::shore_approach_trigger_px_720, 0.0);
    upgrade_d(&PondHotTuningProfile::reel_confirm_min_s, 0.07);
    upgrade_d(&PondHotTuningProfile::reel_confirm_fallback_s, 0.09);
    upgrade_d(&PondHotTuningProfile::reel_pulse_hold_ms, 38.0);
    upgrade_d(&PondHotTuningProfile::reel_pulse_gap_ms, 22.0);
    if (use_v7_fast_route && hot.nn_white_line_fast_path == def.nn_white_line_fast_path) {
        hot.nn_white_line_fast_path = true;
    }
}

// 白线鱼塘 PondTuningConfig 运行态全天普适默认值固化（与上方 PondHotTuningProfile 同源守卫，不覆盖显式定制字段）：
// 保留全局 wl_min_fish_cy_720=220 与 wl_knock_silence_s=6.8，直道巡航步长提至 0.30s（弯道仍锁 0.16s 且切片内每 115ms ONNX 刹停）。
inline void apply_white_line_v040_pond_tuning_defaults(PondTuningConfig& tuning) noexcept {
    const PondTuningConfig def{};
    auto upgrade_d = [&](double PondTuningConfig::*m, double fast_val) {
        if (std::abs(tuning.*m - def.*m) <= 1e-6) {
            tuning.*m = fast_val;
        }
    };
    tuning.fast_bite = true;
    upgrade_d(&PondTuningConfig::cruise_step_s, 0.30);
    upgrade_d(&PondTuningConfig::wl_max_fish_cy_720, 490.0);
    upgrade_d(&PondTuningConfig::wl_max_fish_dist_720, 355.0);
    upgrade_d(&PondTuningConfig::confirm_settle_moving_s, 0.04);
    upgrade_d(&PondTuningConfig::confirm_settle_still_s, 0.02);
}

// 沿线巡航短暂触控未确认（如 StaleFrameGuard 单帧黑/白屏 500ms 宽限窗内拦截 touchDown）的有界重试守卫：
// 最多重试 3 次（每次退避 220ms，共 660ms 覆盖完整 500ms 帧健康刷新周期）；第 4 次仍失败说明通道真异常，立即停机。
inline constexpr int kPondMaxTransientTouchRetries = 3;
inline constexpr double kPondTransientTouchRetryBackoffS = 0.22;

[[nodiscard]] inline bool should_retry_pond_cruise_touch_failure(
    int consecutive_failures,
    int max_retries = kPondMaxTransientTouchRetries) noexcept {
    return consecutive_failures > 0 && consecutive_failures <= max_retries;
}

// 停滞自愈绕障微步的最小有效持杆时长（秒）：
// 正交 ±90° 或背水 180° 绕障步的 turn_delta_deg 恒 >=40°，若不优先于 sharp_steering 分支，
// 会被压扁至 sharp_bend_dur_s (0.08s，含斜坡仅 ~180ms 原地转体、零位移 vo_px=0) 导致 2.3s 内耗尽绕障预算误停。
inline constexpr double kPondObstacleBypassStepSliceS = 0.28;

[[nodiscard]] inline double resolve_pond_cruise_step_slice_s(bool guiding_back,
                                                             bool bypass_step_active,
                                                             bool sharp_steering,
                                                             bool gentle_mode,
                                                             double guide_back_slice_s,
                                                             double sharp_bend_dur_s,
                                                             double gentle_slice_s,
                                                             double cruise_step_s,
                                                             double sprint_dur_s) noexcept {
    if (guiding_back) {
        return guide_back_slice_s;
    }
    if (bypass_step_active) {
        return std::max(kPondObstacleBypassStepSliceS, gentle_slice_s);
    }
    if (sharp_steering) {
        return sharp_bend_dur_s;
    }
    if (gentle_mode) {
        return gentle_slice_s;
    }
    return (cruise_step_s > 0.0) ? cruise_step_s : sprint_dur_s;
}

// 首竿限幅取消已重度耗时（如 red_ok=0 落水收竿烧掉 >=3.2s）时，跳过原地转正复钓止损（Shift Left 纯函数，Run 139 r=170 实证）：
// 避免在首竿已耗 4.82s 后继续复钓同一受阻鱼再烧 3.93s（单鱼 9.08s）。
inline constexpr double kPondHeavyClampCancelSkipRetryS = 3.2;

[[nodiscard]] inline bool should_skip_clamp_retry_after_heavy_cancel(
    double first_aim_elapsed_s,
    double threshold_s = kPondHeavyClampCancelSkipRetryS) noexcept {
    return std::isfinite(first_aim_elapsed_s) && first_aim_elapsed_s >= threshold_s;
}

// 红球早停后是否允许执行垂直贴岸补钓（Shift Left 纯函数，Run 140 r=56/117/137/224/246 实证）：
// 若首竿前已执行过 shore_step_pushed 贴岸步进却仍触发红球，说明前方存在凸起石墩/堰坝转角/NPC 物理阻挡，
// 再次贴岸只会在原地二次撞墙（5/5 失败并诱发绕障停滞），必须直接跳过贴岸补钓改为沿巡逻方向绕离。
[[nodiscard]] inline bool should_allow_post_red_shore_retry(
    bool is_corner_red,
    bool shore_step_pushed) noexcept {
    return !is_corner_red && !shore_step_pushed;
}

// 贴岸补钓移步后是否应立即按当前锁鱼坐标发起补瞄（Shift Left 纯函数）：
// 垂直贴近水缘（最高 440ms）会显著改变鱼影屏幕位置；若 reacquire_fish_after_align 未能复检到可达鱼影，
// 严禁拿移步前的陈旧坐标盲目按杆起瞄（否则会诱发起手空鱼或 280px 过冲并触发 3.5s 深水兜底取消），
// 应直接交由下个巡逻帧按新站位重新扫鱼。
[[nodiscard]] inline bool should_run_post_red_shore_retry_aim(bool rematched) noexcept {
    return rematched;
}

// 抛竿前垂直贴岸步进守卫（Shift Left 纯函数，Run 145 L32982->L33003 实证）：
// 若刚刚在同一站位成功出竿连钓（last_cast_released_here==true），说明当前站位已证实可直接顺畅入水，
// 跳过多余 470-570ms 贴岸步进避免重复浪费耗时或顶进石坎触发起手红球。
[[nodiscard]] inline bool should_run_pre_cast_shore_approach(
    bool aligned_pushed,
    bool is_white_line,
    bool water_valid,
    double trigger_px_720,
    bool last_cast_released_here) noexcept {
    return !aligned_pushed && is_white_line && water_valid &&
           (trigger_px_720 > 0.0) && !last_cast_released_here;
}

// 窄堤双侧邻水撤离候选角排序（Shift Left 纯函数）：
// 先尝试真正远离水体/远离受阻角方向（away_water、180° 纯反向、±135° 后侧斜撤），
// 最后才尝试 ±35° 轻偏前向角，杜绝顶死 90° 窄堤石角时候选 #0 继续斜顶同一石坎致 1 步即 Exhausted 误停。
[[nodiscard]] inline std::array<double, 8> build_pond_backout_candidates(
    double last_move_angle,
    double away_water,
    double pref_nudge) noexcept {
    const double sign = (pref_nudge < 0.0) ? -1.0 : 1.0;
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    return {
        away_water,
        std::remainder(last_move_angle + std::numbers::pi, kTwoPi),
        std::remainder(last_move_angle + sign * 2.35, kTwoPi),
        std::remainder(last_move_angle - sign * 2.35, kTwoPi),
        std::remainder(away_water + 0.55, kTwoPi),
        std::remainder(away_water - 0.55, kTwoPi),
        std::remainder(last_move_angle + sign * 0.61, kTwoPi),
        std::remainder(last_move_angle - sign * 0.61, kTwoPi),
    };
}

// 鱼塘实线遮挡放行复核距离解析器（Shift Left 纯函数，严守 Run 78 缩放坐标系隔离）：
// 当浮漂正压鱼身遮挡致 auth_tol 内无直出鱼影时，若兜底 match_pond_fish_for_confirm 误匹配到远处邻鱼（如 d=216px），
// 且本轮已进入缩放实瞄并新鲜观测到目标鱼（saw_live_fish=true，tracked 为实瞄坐标系），应取 min(fallback_same_dist, tracked_dist)，
// 避免把 16px 正中实线强行拒放白烧 3.4s（Run 134 r=236）。
[[nodiscard]] inline double resolve_pond_occluded_auth_dist(
    bool same_within_auth_tol,
    bool has_fallback_same,
    double fallback_same_dist,
    bool saw_live_fish,
    double tracked_dist) noexcept {
    if (same_within_auth_tol) {
        return fallback_same_dist;
    }
    if (saw_live_fish) {
        return has_fallback_same ? std::min(fallback_same_dist, tracked_dist) : tracked_dist;
    }
    return has_fallback_same ? fallback_same_dist : tracked_dist;
}

}  // namespace petit
