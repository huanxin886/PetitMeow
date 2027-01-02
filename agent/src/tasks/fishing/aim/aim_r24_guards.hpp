#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include "petit/fishing_tuning_profile.hpp"
#include "petit/image.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/water_vision.hpp"

namespace petit {

// Run 24 瞄准护栏常量（全部以 1280x720 为基准像素）。
inline constexpr double kAimR24FirstSnapWindowPx720 = 360.0;
inline constexpr double kAimR24FirstSnapEdgeMarginPx720 = 32.0;
inline constexpr double kAimR24FirstSnapMaxPredJump720 = 120.0;
inline constexpr double kAimR24FirstSnapCameraShiftMaxPred720 = 260.0;
inline constexpr double kAimR24FirstSnapCameraShiftMaxBob720 = 340.0;
inline constexpr double kAimR24OriginFollowMaxJump720 = 65.0;
inline constexpr double kAimR24BobberNearFishOccl720 = 45.0;
inline constexpr double kAimR24OcclMatchRadiusCap720 = 68.0;
inline constexpr double kAimR24SolidOriginMaxDist720 = 68.0;
inline constexpr double kAimR24SolidOriginMinConf = 0.88;
inline constexpr double kAimR24SolidOriginFreshS = 1.8;
inline constexpr double kAimR24RelocateGuardBobberDist720 = 55.0;
inline constexpr double kAimR24RelocateGuardMinConf = 0.85;
inline constexpr double kAimR24RelocateGuardFarNeighbor720 = 85.0;

// Run 24 红球早退与近鱼内收脱红常量（面积阈值为 720p 归一化像素）。
inline constexpr double kAimR24KnobRescueEarlyCheckS = 0.14;
inline constexpr double kAimR24KnobRescueMinDropPx720 = 60.0;
inline constexpr int kAimR24KnobRescueMinDropPx = 60;
inline constexpr double kAimR24DraggedRedNearFish720 = 35.0;
inline constexpr double kAimR24DraggedRedMinStick720 = 45.0;
inline constexpr double kAimR24DraggedRedPullbackScale = 0.78;
inline constexpr double kAimR24DraggedRedObserveMaxS = 0.18;

// Run 82 取消前拖入红球区强红球豁免阈值（720p 归一化面积像素）。
inline constexpr double kAimR82StrongKnobRedExemptPx720 = 500.0;

// 平稳原锁锚点守卫：
// 记录开瞄初锁鱼心，仅在单拍跳变 <= 65px@720p 的平滑观测下跟随更新，
// 防止白圈压鱼遮挡原鱼时被 53..154px 外的邻鱼单帧跳锁污染锚点。
class AimOriginAnchorGuard {
public:
    AimOriginAnchorGuard() noexcept = default;
    explicit AimOriginAnchorGuard(Point initial_xy) noexcept
        : anchor_xy_(initial_xy), has_anchor_(true) {}

    void reset(Point initial_xy) noexcept {
        anchor_xy_ = initial_xy;
        has_anchor_ = true;
    }

    [[nodiscard]] bool has_anchor() const noexcept { return has_anchor_; }
    [[nodiscard]] Point anchor() const noexcept { return anchor_xy_; }

    // 仅接受与当前锚点距离 <= 65px*s 的连续平滑观测，返回是否采纳更新。
    bool try_follow(Point observed_xy, double scale) noexcept {
        if (!has_anchor_) {
            reset(observed_xy);
            return true;
        }
        const double s = std::max(0.25, scale);
        const double jump_px = std::hypot(
            static_cast<double>(observed_xy.x - anchor_xy_.x),
            static_cast<double>(observed_xy.y - anchor_xy_.y));
        if (jump_px <= kAimR24OriginFollowMaxJump720 * s) {
            anchor_xy_ = observed_xy;
            return true;
        }
        return false;
    }

    [[nodiscard]] double dist_720(Point pt, double scale) const noexcept {
        if (!has_anchor_) {
            return 1e9;
        }
        const double s = std::max(0.25, scale);
        return std::hypot(
                   static_cast<double>(pt.x - anchor_xy_.x),
                   static_cast<double>(pt.y - anchor_xy_.y)) /
               s;
    }

private:
    Point anchor_xy_{};
    bool has_anchor_ = false;
};

struct AimMatchRadiusInput {
    bool first_live_snap = false;
    bool fast_damped_first_jump = false;
    bool solid_lock_active = false;
    bool ever_saw_real_fish = false;
    int fish_miss_ticks = 0;
    double d_bob_to_pred_720 = 1e9;
};

// 外层鱼影匹配半径（返回 720p 归一化值）：
// 当白圈已落到原鱼身附近 (<=45px) 进入遮挡高发区时，强制封顶 <=68px，
// 严禁在 fish_miss_ticks>=2 时放大到 165px 抓取百像素外邻鱼。
[[nodiscard]] inline double effective_aim_match_radius_720(const AimMatchRadiusInput& in) noexcept {
    if (in.first_live_snap) {
        return in.fast_damped_first_jump ? 260.0 : 250.0;
    }
    double r_720 = in.solid_lock_active
        ? 75.0
        : ((in.ever_saw_real_fish && in.fish_miss_ticks < 2) ? 88.0 : 165.0);
    if (in.d_bob_to_pred_720 <= kAimR24BobberNearFishOccl720) {
        r_720 = std::min(r_720, kAimR24OcclMatchRadiusCap720);
    }
    return r_720;
}

// 首帧静态重标定最优鱼选择：
// 在沿用原有近浮标偏好打分的同时，施加 d_pred <= first_snap_pred_max_720*s 硬约束，
// 防止刚预对准刷新过的目标被百像素外邻鱼劫持。
[[nodiscard]] inline std::optional<FishShadow> select_first_live_snap_fish(
    const std::vector<FishShadow>& fishes,
    Point pred_pt,
    Point bobber_pt,
    bool bobber_is_hit,
    bool bobber_is_miss,
    double scale) noexcept {
    const double s = std::max(0.25, scale);
    const double max_reach_r = bobber_is_hit ? (85.0 * s) : (215.0 * s);
    const double max_pred_r = active_pond_hot_tuning().first_snap_pred_max_720 * s;
    const FishShadow* best_f = nullptr;
    double best_score = 1e18;
    for (const auto& f : fishes) {
        const double d_bob = std::hypot(
            static_cast<double>(f.cx - bobber_pt.x),
            static_cast<double>(f.cy - bobber_pt.y));
        const double d_pred = std::hypot(
            static_cast<double>(f.cx - pred_pt.x),
            static_cast<double>(f.cy - pred_pt.y));
        if (d_bob <= 18.0 * s && d_pred > 35.0 * s && bobber_is_miss) {
            continue;
        }
        if (d_bob > max_reach_r || d_pred > max_pred_r) {
            continue;
        }
        const double score = bobber_is_hit
            ? d_bob
            : (d_bob + 0.15 * std::min(d_pred, 180.0 * s));
        if (score < best_score) {
            best_score = score;
            best_f = &f;
        }
    }
    if (best_f != nullptr) {
        return *best_f;
    }
    return std::nullopt;
}

// Run 27：首帧镜头拉远平移重标定兜底档。
// 仅在 120px 严格首档未命中、浮标未压住原鱼遮挡区（d_bob_to_pred > 45px，除非已确认空水虚线）且非实线态时，
// 从外层已过单岸可达过滤的 live_fish_detect_fn 候选中采纳平移后的真鱼（d_pred <= 260px 且 d_bob <= 340px），
// 并优先采纳 fishes[0]（外层 task_pond::live 已重锁的 tracked 主鱼），保证内外锚点严格一致。
[[nodiscard]] inline std::optional<FishShadow> select_first_live_snap_camera_shift_fish(
    const std::vector<FishShadow>& fishes,
    Point pred_pt,
    Point bobber_pt,
    bool bobber_is_hit,
    bool bobber_is_miss,
    double scale,
    bool allow_when_near_pred = false) noexcept {
    if (bobber_is_hit || fishes.empty()) {
        return std::nullopt;
    }
    const double s = std::max(0.25, scale);
    const double d_bob_to_pred = std::hypot(
        static_cast<double>(bobber_pt.x - pred_pt.x),
        static_cast<double>(bobber_pt.y - pred_pt.y));
    if (!allow_when_near_pred && d_bob_to_pred <= kAimR24BobberNearFishOccl720 * s) {
        return std::nullopt;
    }
    const auto& hot = active_pond_hot_tuning();
    const double max_pred_r = hot.camera_shift_pred_max_720 * s;
    const double max_bob_r = hot.camera_shift_bob_max_720 * s;
    auto is_valid_candidate = [&](const FishShadow& f, double& out_d_pred) noexcept -> bool {
        const double d_bob = std::hypot(
            static_cast<double>(f.cx - bobber_pt.x),
            static_cast<double>(f.cy - bobber_pt.y));
        const double d_pred = std::hypot(
            static_cast<double>(f.cx - pred_pt.x),
            static_cast<double>(f.cy - pred_pt.y));
        if (d_bob <= 18.0 * s && d_pred > 35.0 * s && bobber_is_miss) {
            return false;
        }
        if (d_pred > max_pred_r || d_bob > max_bob_r) {
            return false;
        }
        out_d_pred = d_pred;
        return true;
    };
    double first_d_pred = 0.0;
    if (is_valid_candidate(fishes.front(), first_d_pred)) {
        return fishes.front();
    }
    const FishShadow* best_f = nullptr;
    double best_d_pred = 1e18;
    for (std::size_t i = 1; i < fishes.size(); ++i) {
        double d_pred = 0.0;
        if (!is_valid_candidate(fishes[i], d_pred)) {
            continue;
        }
        if (d_pred < best_d_pred) {
            best_d_pred = d_pred;
            best_f = &fishes[i];
        }
    }
    if (best_f != nullptr) {
        return *best_f;
    }
    return std::nullopt;
}

[[nodiscard]] inline double compute_solid_anchor_dist_720(
    double d_bob_to_pred_720,
    double d_bob_to_origin_720,
    bool origin_fresh) noexcept {
    if (!origin_fresh) {
        return d_bob_to_pred_720;
    }
    return std::min(d_bob_to_pred_720, d_bob_to_origin_720);
}

struct AimSolidOriginProtectInput {
    bool is_hit_state = false;
    bool is_verified_solid = false;
    bool ai_used = false;
    double ai_confidence = 0.0;
    double drift_720 = 1e9;
    double max_drift_720 = 0.0;
    double d_solid_anchor_720 = 1e9;
    bool origin_fresh = false;
};

// 高置信实线原锚保护：
// 当白圈实线高置信 (>=0.88) 且已停稳、且贴近原锚或预测鱼心 (<=68px) 时放行实线确认，
// 拒绝在空水 (>68px) 或未过新鲜度检查时误放行（外层仍强制 2 帧实线确认及 !nudge_edge_saturated 门控）。
[[nodiscard]] inline bool should_protect_solid_on_origin(
    const AimSolidOriginProtectInput& in) noexcept {
    return in.origin_fresh &&
           in.is_hit_state &&
           in.is_verified_solid &&
           in.ai_used &&
           in.ai_confidence >= kAimR24SolidOriginMinConf &&
           in.drift_720 <= in.max_drift_720 &&
           in.d_solid_anchor_720 <= kAimR24SolidOriginMaxDist720;
}

struct AimClampCheckInput {
    bool is_hit_state = false;
    bool is_verified_solid = false;
    bool ai_used = false;
    double ai_confidence = 0.0;
    double approx_d_720 = 1e9;
    double d_bob_to_origin_720 = 1e9;
    bool origin_fresh = false;
};

// 外层限幅中止门控：
// 沿用原有 <=38px 亮圈精调豁免，并叠加原锚高置信实线 (>=0.88 且距原锚 <=68px) 豁免，
// 避免原鱼被白圈遮挡、tracker 被邻鱼拉偏后把已亮实线的原鱼误判 clamped 中止。
[[nodiscard]] inline bool should_allow_clamp_check(const AimClampCheckInput& in) noexcept {
    if (in.is_hit_state && in.approx_d_720 <= 38.0) {
        return false;
    }
    if (in.origin_fresh &&
        in.is_hit_state &&
        in.is_verified_solid &&
        in.ai_used &&
        in.ai_confidence >= kAimR24SolidOriginMinConf &&
        in.d_bob_to_origin_720 <= kAimR24SolidOriginMaxDist720) {
        return false;
    }
    return true;
}

struct AimRelocateGuardInput {
    bool is_hit_state = false;
    double ai_confidence = 0.0;
    double d_bob_to_origin_720 = 1e9;
    double d_relocated_to_origin_720 = 0.0;
    bool origin_fresh = false;
};

// v037 实线复核防邻鱼覆写 tracker：
// 当白圈已贴近原锚 (<=55px) 且维持高置信实线 (>=0.85) 时，
// 严禁被距原锚 >85px 的 relocated 邻鱼覆写追踪器。
[[nodiscard]] inline bool should_block_relocate_overwrite(
    const AimRelocateGuardInput& in) noexcept {
    return in.origin_fresh &&
           in.is_hit_state &&
           in.ai_confidence >= kAimR24RelocateGuardMinConf &&
           in.d_bob_to_origin_720 <= kAimR24RelocateGuardBobberDist720 &&
           in.d_relocated_to_origin_720 > kAimR24RelocateGuardFarNeighbor720;
}

// Red-1 起手红球砖角无效拉杆早退判据（按 720p 归一化红球面积比对，跨分辨率一致）：
// 拉杆 68px 经过 >=0.14s 后红球归一化面积下降不足 60px@720p，确认贴死砖角不可挽救，立刻提前结束 0.28s 观察窗。
[[nodiscard]] inline bool should_early_abort_knob_red_rescue(
    double elapsed_since_rescue_s,
    double current_red_px_720,
    double initial_red_px_720) noexcept {
    return elapsed_since_rescue_s >= kAimR24KnobRescueEarlyCheckS &&
           current_red_px_720 >= (initial_red_px_720 - kAimR24KnobRescueMinDropPx720);
}

struct DraggedRedPullbackInput {
    bool dragged_into_red = false;
    bool already_tried = false;
    bool reticle_ever_seen = false;
    bool has_prev_bobber = false;
    Point prev_bobber{};
    double pred_fish_x = 0.0;
    double pred_fish_y = 0.0;
    double stick_x = 0.0;
    double stick_y = 0.0;
    Point cast_pt{};
    double scale = 1.0;
    int safe_x0 = 0;
    int safe_y0 = 0;
    int safe_x1 = 0;
    int safe_y1 = 0;
    // 若拖红前刚命中过真实实线安全摇杆位（<=0.85s 内），优先直接回拉至该安全位救回实线鱼。
    bool has_recent_solid_stick = false;
    double recent_solid_sx = 0.0;
    double recent_solid_sy = 0.0;
};

struct DraggedRedPullbackPlan {
    bool should_pullback = false;
    double next_stick_x = 0.0;
    double next_stick_y = 0.0;
    int target_ax = 0;
    int target_ay = 0;
};

// Red-2 直岸 dragged_into_red 近鱼单次内收脱红计划：
// 1) 若最近刚处于实线锁定态（has_recent_solid_stick=true）且当前摇杆已偏离 >=4px，优先直接回拉至最近实线安全摇杆位；
// 2) 否则当上一帧有效浮标紧贴当前目标鱼心 (<=35px*s) 且摇杆外拉较深 (>=45px) 时，
//    计算径向内收至 0.78*stick 的目标触控坐标，救回因外缘过拉数像素触发红球的准命中鱼。
[[nodiscard]] inline DraggedRedPullbackPlan compute_dragged_red_pullback(
    const DraggedRedPullbackInput& in) noexcept {
    DraggedRedPullbackPlan plan{};
    if (!in.dragged_into_red || in.already_tried || !in.reticle_ever_seen || !in.has_prev_bobber) {
        return plan;
    }
    const double s = std::max(0.25, in.scale);
    if (in.has_recent_solid_stick) {
        const double delta_solid = std::hypot(in.stick_x - in.recent_solid_sx, in.stick_y - in.recent_solid_sy);
        if (delta_solid >= 4.0) {
            plan.should_pullback = true;
            plan.next_stick_x = in.recent_solid_sx;
            plan.next_stick_y = in.recent_solid_sy;
            plan.target_ax = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(in.cast_pt.x) + plan.next_stick_x * s)),
                in.safe_x0, in.safe_x1);
            plan.target_ay = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(in.cast_pt.y) + plan.next_stick_y * s)),
                in.safe_y0, in.safe_y1);
            return plan;
        }
    }
    const double d_prev_to_fish = std::hypot(
        static_cast<double>(in.prev_bobber.x) - in.pred_fish_x,
        static_cast<double>(in.prev_bobber.y) - in.pred_fish_y);
    const double stick_r = std::hypot(in.stick_x, in.stick_y);
    if (d_prev_to_fish > kAimR24DraggedRedNearFish720 * s ||
        stick_r < kAimR24DraggedRedMinStick720) {
        return plan;
    }
    plan.should_pullback = true;
    plan.next_stick_x = in.stick_x * kAimR24DraggedRedPullbackScale;
    plan.next_stick_y = in.stick_y * kAimR24DraggedRedPullbackScale;
    plan.target_ax = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(in.cast_pt.x) + plan.next_stick_x * s)),
        in.safe_x0, in.safe_x1);
    plan.target_ay = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(in.cast_pt.y) + plan.next_stick_y * s)),
        in.safe_y0, in.safe_y1);
    return plan;
}

struct V040DashedNearSampleInput {
    bool is_miss_state = false;
    bool reticle_solid_verified = false;
    bool ever_saw_real_fish = false;
    bool jump_settling = false;
    bool ai_used = false;
    bool ai_label_is_miss = false;
    double eff_p_solid = 0.0;
    double d_body_720 = 1e9;
    double elapsed_since_reticle_s = 0.0;
};

// 4.0 准星持续虚线计数门禁（Shift Left 不变量）：
// 1) 尚未在实时帧完成平移锁鱼（!ever_saw_real_fish）时，严禁依据平移前旧坐标把空水虚线判死磕秒撤；
// 2) 首跳滑行稳定期内或起手 <0.70s 内不计入虚线死磕，保证准星完成落地与近距微扫触鱼；
// 3) 仅当准星已紧贴真实鱼心 (<=28px) 且 AI 确认纯虚线 (p_solid < 0.25) 才累计计数。
[[nodiscard]] inline bool is_v040_dashed_near_sample(const V040DashedNearSampleInput& in) noexcept {
    if (!in.is_miss_state || in.reticle_solid_verified) return false;
    if (!in.ever_saw_real_fish || in.jump_settling) return false;
    if (in.elapsed_since_reticle_s < 0.70) return false;
    if (in.d_body_720 > 28.0) return false;
    return !in.ai_used || (in.ai_label_is_miss && in.eff_p_solid < 0.25);
}

// 进瞄前后同目标鱼镜头平移上限（720p 归一化像素，下前方水域进瞄平移可达 160~234px）。
inline constexpr double kMaxAimCameraPanPx720 = 240.0;

struct AimCameraFeetEstimate {
    double x = 0.0;
    double y = 0.0;
};

// 统一进瞄坐标系角色脚位还原（Run 78 Shift Left 单一真相源）：
// 用同目标鱼在进瞄前后两帧的位移 (aim_fish - pre_aim_fish) 补偿镜头缩放/平移；
// 严禁在平移超限 (>240px@720p) 时静默退回未补偿旧脚位，杜绝跨坐标系减法把远鱼误判为近脚鱼或算错扇区偏角。
[[nodiscard]] inline std::optional<AimCameraFeetEstimate> estimate_aim_camera_feet(
    Point pre_aim_feet,
    Point pre_aim_fish,
    Point aim_fish,
    double scale) noexcept {
    if (pre_aim_feet.x <= 0 || pre_aim_feet.y <= 0 || aim_fish.x <= 0 || aim_fish.y <= 0) {
        return std::nullopt;
    }
    const double s = std::max(0.25, scale);
    double fx = static_cast<double>(pre_aim_feet.x);
    double fy = static_cast<double>(pre_aim_feet.y);
    if (pre_aim_fish.x > 0 && pre_aim_fish.y > 0) {
        const double sx = static_cast<double>(aim_fish.x - pre_aim_fish.x);
        const double sy = static_cast<double>(aim_fish.y - pre_aim_fish.y);
        if (std::hypot(sx, sy) > kMaxAimCameraPanPx720 * s) {
            return std::nullopt;
        }
        fx += sx;
        fy += sy;
    }
    return AimCameraFeetEstimate{fx, fy};
}

struct FirstLiveSnapCloseInput {
    bool fast_damped_first_jump = false;
    bool matched_this_frame = false;
    bool bobber_is_hit = false;
    bool ever_saw_real_fish = false;
    double d_bob_to_pred_720 = 1e9;
    double elapsed_since_reticle_s = 0.0;
    double retry_window_s = 0.55;
};

// 首帧平移重标定窗口收口判据（Shift Left 单一真相源，消除前后两处重复判断分叉）：
// 1) 必须自首次见到有效抛竿圈 (first_reticle_seen_t) 起算 retry_window_s，绝不可自按下前 started 起算导致举竿耗时耗尽 0.55s 重试窗；
// 2) 未曾见过实时鱼影且当前准星非实线 Hit 时，白圈落在旧巡逻坐标 <=45px 空水上绝不可当成“遮挡已知鱼”提前收口。
[[nodiscard]] inline bool should_close_first_live_snap(const FirstLiveSnapCloseInput& in) noexcept {
    if (!in.fast_damped_first_jump || in.matched_this_frame) {
        return true;
    }
    const bool bobber_occluding_known_fish =
        (in.bobber_is_hit || in.ever_saw_real_fish) &&
        (in.d_bob_to_pred_720 <= kAimR24BobberNearFishOccl720);
    if (bobber_occluding_known_fish) {
        return true;
    }
    return in.elapsed_since_reticle_s > in.retry_window_s;
}

// 首帧及全程未见实时鱼影期间的镜头平移重锁通路判定（Shift Left 单一真相源）：
// 1) 快跳策略下，即使 0.55s 首窗已收口，只要全程尚未见过实时鱼影 (!ever_saw_real_fish) 且当前准星为虚线 Miss，
//    仍走 select_first_live_snap_camera_shift_fish 重锁通路，杜绝跌入 <=45px 遮挡 68px 封顶后连续拒收真鱼；
// 2) 第 1 拍 (fish_calls==0 且 <0.15s) 保留 <=45px 遮挡保护，自第 2 拍或 >=0.15s / 微扫后即放行平移兜底。
[[nodiscard]] inline bool should_use_first_snap_camera_shift_path(bool fast_damped_first_jump,
                                                                  bool was_first_live_snap,
                                                                  bool ever_saw_real_fish,
                                                                  bool bobber_is_miss) noexcept {
    if (!fast_damped_first_jump) {
        return false;
    }
    return was_first_live_snap || (!ever_saw_real_fish && bobber_is_miss);
}

[[nodiscard]] inline bool should_allow_camera_shift_near_pred(bool ever_saw_real_fish,
                                                              bool bobber_is_miss,
                                                              int occluded_sweep_steps,
                                                              int fish_calls,
                                                              double elapsed_since_reticle_s) noexcept {
    return !ever_saw_real_fish && bobber_is_miss &&
           (occluded_sweep_steps >= 1 || fish_calls >= 1 || elapsed_since_reticle_s >= 0.15);
}

// 顶边饱和高置信实线放行半径（遵循 3D 俯视 123x90 水平椭圆几何 rx≈61.5, ry≈45）：
// 1) 当 AI 实线置信 >= 0.95 且纵向偏心贴近长轴（|dy| <= 32px）时，基于可热调基准 base 增加 +14px（默认 62->76px）；
// 2) 当 AI 实线置信极高（>= 0.97）且纵向偏心仍在椭圆半短轴内（|dy| <= 45px）时，给予 +8px 对角余量（默认 62->70px）；
// 3) 超出椭圆短轴（|dy| > 45px）或中低置信一律严格守住 base 基准，杜绝空竿。
[[nodiscard]] inline double resolve_edge_saturated_solid_max_dist_720(double base_max_dist_720,
                                                                      double ai_confidence,
                                                                      double abs_dy_720) noexcept {
    if (ai_confidence >= 0.95 && abs_dy_720 <= 32.0) {
        return base_max_dist_720 + 14.0;
    }
    if (ai_confidence >= 0.97 && abs_dy_720 <= 45.0) {
        return base_max_dist_720 + 8.0;
    }
    return base_max_dist_720;
}

// 零微调实线直放预测距校验门控（Run 122 Shift Left）：
// 仅对真实游动鱼（55 <= v_sp <= 145 px/s）启用预测距拦截防尾后空钩；
// 单帧 YOLO 检测框微抖产生的伪速度（>145 px/s，与 pseudo_speed 口径一致）不得否决已实心锁中的零微调放竿。
[[nodiscard]] inline bool should_apply_zero_nudge_lead_check(bool valid_lead_speed,
                                                             double v_sp_720) noexcept {
    return valid_lead_speed && std::isfinite(v_sp_720) && v_sp_720 >= 55.0 && v_sp_720 <= 145.0;
}

struct FirstJumpGlideGuardInput {
    bool fast_jump_done = false;
    bool first_jump_was_clipped = false;
    double elapsed_since_first_jump_s = 1e9;
    double glide_guard_s = 0.50;
    double last_bobber_step_720 = 0.0;
};

// 普适首跳物理滑行护栏：
// 满幅裁剪直达首跳在 Unity 触控管线与弹簧阻尼下通常需 0.48~0.56s 才真正停稳；
// 在滑行窗口内（或 +0.16s 内浮标仍在显著滑移 >8px/帧）禁止可达性预判或顶边连击提前误杀可达鱼。
[[nodiscard]] inline bool should_guard_first_jump_glide(const FirstJumpGlideGuardInput& in) noexcept {
    if (!in.fast_jump_done || !in.first_jump_was_clipped || in.elapsed_since_first_jump_s < 0.0) {
        return false;
    }
    const double guard_s = std::clamp(in.glide_guard_s, 0.25, 0.80);
    if (in.elapsed_since_first_jump_s < guard_s) {
        return true;
    }
    return (in.elapsed_since_first_jump_s < guard_s + 0.16) && (in.last_bobber_step_720 > 8.0);
}

// 实线二阶段收心在途等待判定（Shift Left 纯函数）：
// 当已用满本轮微调配额 (nudges_done > 0) 但刚发出的收心指令仍在途或浮标尚在滑行 (drift_720 > max_drift_720) 时，
// 必须先让浮标落地停稳再评估 nearby_d 与放行/拒收，杜绝半空误计 far_release_rejects 导致亮实线误取消。
[[nodiscard]] inline bool should_wait_verify2_nudge_settle(
    int nudges_done,
    bool inflight_settled,
    double drift_720,
    double max_drift_720,
    int verify_pass,
    int verify_max_passes,
    double remain_s,
    int settle_waits_used) noexcept {
    return nudges_done > 0 &&
           (!inflight_settled || drift_720 > max_drift_720) &&
           settle_waits_used < 4 &&
           verify_pass < (verify_max_passes - 1) &&
           remain_s > 0.20;
}

// 实线二阶段远距拒收早停判定（Shift Left 纯函数）：
// 1) 余时 <= 0.25s 时一律收口防超时；
// 2) 摇杆已顶死物理边界 (nudge_edge_saturated=true) 时，连续 2 次远距拒收立即早停防死磕不可达鱼；
// 3) 摇杆未顶边 (!nudge_edge_saturated) 且余时充裕时，允许至多 4 次重锚回到外层闭环继续向鱼心贴近再放竿。
[[nodiscard]] inline bool should_abort_verify2_far_release(
    int far_release_rejects,
    bool nudge_edge_saturated,
    double remain_s) noexcept {
    if (remain_s <= 0.25) {
        return true;
    }
    const int max_rejects = nudge_edge_saturated ? 2 : 4;
    return far_release_rejects >= max_rejects;
}

// 顶边饱和高置信实线滑行等待判定（Shift Left 纯函数）：
// 当摇杆已顶边且几何与置信度已满足顶边实线放行条件，仅因首跳余滑导致 drift_720 > max_drift_720 时，
// 必须先等浮标停稳再放竿，严禁在滑行瞬间误计为 far_release_rejects 撤竿。
[[nodiscard]] inline bool should_wait_verify2_edge_solid_settle(
    double drift_720,
    double max_drift_720,
    int verify_pass,
    int verify_max_passes,
    double remain_s,
    int settle_waits_used) noexcept {
    return drift_720 > max_drift_720 &&
           settle_waits_used < 4 &&
           verify_pass < (verify_max_passes - 1) &&
           remain_s > 0.20;
}

// ---- #1533 内河瞄准停滞提前止损与过期目标有界微扫 ----

inline constexpr double kAimStaleTargetAbortAgeS = 4.0;
inline constexpr double kAimStaleTargetMicroProbeAgeS = 2.5;
inline constexpr double kAimOffsetStagnationLimitS = 4.5;
inline constexpr double kAimOffsetStagnationMinPx720 = 40.0;
inline constexpr double kAimOffsetStagnationProgressPx720 = 10.0;
inline constexpr int kAimClampTimeoutEventLimit = 2;
inline constexpr int kAimStaleMicroProbeMaxSteps = 6;

enum class AimEarlyStopReason {
    None = 0,
    TargetLost,
    OutOfRange,
};

[[nodiscard]] inline constexpr const char* aim_early_stop_reason_str(AimEarlyStopReason r) noexcept {
    switch (r) {
    case AimEarlyStopReason::None: return "";
    case AimEarlyStopReason::TargetLost: return "target_lost";
    case AimEarlyStopReason::OutOfRange: return "out_of_range";
    }
    return "";
}

[[nodiscard]] inline bool is_target_stale_for_micro_probe(
    double target_age_s,
    double stale_threshold_s = kAimStaleTargetMicroProbeAgeS) noexcept {
    return std::isfinite(target_age_s) && target_age_s >= stale_threshold_s;
}

// #1533 过期目标放行有界六向微扫：
// 速度样本过期后不再因自适应提前量/速度等待抑制微扫，而是直接对最近位置做有界六向微扫；
// 新鲜目标仍保持原有提前量与速度等待门控。
[[nodiscard]] inline bool should_suppress_micro_probe_for_adaptive_lead(
    bool target_stale,
    bool adaptive_lead_active,
    bool speed_wait_blocked) noexcept {
    return (adaptive_lead_active || speed_wait_blocked) && !target_stale;
}

// #1533 瞄准停滞提前止损守卫（基于有限收敛证据提前撤竿，绝不干扰实线命中与六向微扫自闭环）：
// 1) 目标超过 stale_abort_age_s (4.0s) 未重新检出 -> TargetLost；
// 2) 落点距目标 > 40px 且连续 4.5s 未拉近 >= 10px -> OutOfRange；
// 3) 同一目标累计 2 次独立限幅超时事件（且中间无 Hit 复位）-> OutOfRange。
class AimEarlyStopGuard {
public:
    double stale_abort_age_s = kAimStaleTargetAbortAgeS;
    double stagnation_limit_s = kAimOffsetStagnationLimitS;
    double stagnation_min_px = kAimOffsetStagnationMinPx720;
    double stagnation_progress_px = kAimOffsetStagnationProgressPx720;
    int clamp_event_limit = kAimClampTimeoutEventLimit;

    void reset() noexcept {
        has_target_ = false;
        target_id_ = 0u;
        reset_progress();
        clamp_timeout_events_ = 0;
    }

    [[nodiscard]] AimEarlyStopReason observe(std::uint64_t target_id,
                                             bool reticle_is_hit,
                                             bool in_micro_probe,
                                             bool track_stale_age,
                                             double target_last_seen_s,
                                             double offset_720,
                                             double now_s) noexcept {
        bind_target(target_id);
        if (reticle_is_hit) {
            reset_progress();
            clamp_timeout_events_ = 0;
            return AimEarlyStopReason::None;
        }
        if (in_micro_probe) {
            // 有界六向微扫拥有独立自退出闭环，期间不计入偏移停滞。
            reset_progress();
            return AimEarlyStopReason::None;
        }
        if (track_stale_age && stale_abort_age_s > 0.0 &&
            std::isfinite(now_s) && std::isfinite(target_last_seen_s) &&
            (now_s - target_last_seen_s) > stale_abort_age_s) {
            return AimEarlyStopReason::TargetLost;
        }
        if (!std::isfinite(offset_720) || offset_720 <= stagnation_min_px) {
            reset_progress();
            return AimEarlyStopReason::None;
        }
        if (!has_stagnation_anchor_ || offset_720 <= (stagnation_anchor_px_ - stagnation_progress_px)) {
            has_stagnation_anchor_ = true;
            stagnation_anchor_px_ = offset_720;
            stagnation_anchor_at_s_ = now_s;
            return AimEarlyStopReason::None;
        }
        if (std::isfinite(now_s) && (now_s - stagnation_anchor_at_s_) >= stagnation_limit_s) {
            return AimEarlyStopReason::OutOfRange;
        }
        return AimEarlyStopReason::None;
    }

    [[nodiscard]] AimEarlyStopReason note_clamp_timeout(std::uint64_t target_id) noexcept {
        bind_target(target_id);
        ++clamp_timeout_events_;
        if (clamp_timeout_events_ >= std::max(1, clamp_event_limit)) {
            return AimEarlyStopReason::OutOfRange;
        }
        return AimEarlyStopReason::None;
    }

    [[nodiscard]] int clamp_timeout_events() const noexcept { return clamp_timeout_events_; }

private:
    void reset_progress() noexcept {
        has_stagnation_anchor_ = false;
        stagnation_anchor_px_ = 0.0;
        stagnation_anchor_at_s_ = 0.0;
    }

    void bind_target(std::uint64_t target_id) noexcept {
        if (has_target_ && target_id_ == target_id) {
            return;
        }
        has_target_ = true;
        target_id_ = target_id;
        reset_progress();
        clamp_timeout_events_ = 0;
    }

    bool has_target_ = false;
    std::uint64_t target_id_ = 0u;
    bool has_stagnation_anchor_ = false;
    double stagnation_anchor_px_ = 0.0;
    double stagnation_anchor_at_s_ = 0.0;
    int clamp_timeout_events_ = 0;
};

// ---- #1534 内河零抛竿停滞逃生守卫（对齐上游 PatrolStallGuard） ----

// 连续 trigger_failures (2) 次目标尝试未产生抛竿/瞄准进展，或超过 no_cast_escape_s (60s) 无抛竿进展时：
// - 连续失败触发 explore_s (8s) 脱离原地行走探索窗口，避免死磕同一不可达鱼；
// - 同时装备 force_direct_cast：下一条确认鱼跳过靠岸在当前站位直接瞄准抛竿；
// - 任何真实抛竿或瞄准尝试均调用 note_progress 重置逃生状态，绝不永久关闭靠岸。
class RiverPatrolStallGuard {
public:
    int trigger_failures = 2;
    double fail_window_s = 20.0;
    double explore_s = 8.0;
    double no_cast_escape_s = 60.0;

    bool note_failure(double now_s) {
        const double win = std::max(0.0, fail_window_s);
        const double cutoff = now_s - win;
        while (!failures_.empty() && failures_.front() < cutoff) {
            failures_.pop_front();
        }
        failures_.push_back(now_s);
        if (static_cast<int>(failures_.size()) >= std::max(1, trigger_failures)) {
            failures_.clear();
            explore_until_s_ = std::max(explore_until_s_, now_s + std::max(0.0, explore_s));
            force_direct_ = true;
        }
        return now_s < explore_until_s_;
    }

    void note_progress(double now_s) noexcept {
        failures_.clear();
        explore_until_s_ = 0.0;
        force_direct_ = false;
        progress_at_s_ = now_s;
        has_progress_ = true;
    }

    [[nodiscard]] bool exploring(double now_s) const noexcept {
        return now_s < explore_until_s_;
    }

    [[nodiscard]] double skip_until(double now_s) const noexcept {
        return (now_s < explore_until_s_) ? explore_until_s_ : 0.0;
    }

    [[nodiscard]] bool force_direct_cast(std::optional<double> now_s = std::nullopt) const noexcept {
        if (force_direct_) {
            return true;
        }
        if (!now_s.has_value() || !has_progress_ || no_cast_escape_s <= 0.0) {
            return false;
        }
        return (*now_s - progress_at_s_) >= no_cast_escape_s;
    }

    void reset() noexcept {
        failures_.clear();
        explore_until_s_ = 0.0;
        force_direct_ = false;
        progress_at_s_ = 0.0;
        has_progress_ = false;
    }

private:
    std::deque<double> failures_;
    double explore_until_s_ = 0.0;
    bool force_direct_ = false;
    double progress_at_s_ = 0.0;
    bool has_progress_ = false;
};

// ---- #1532 同鱼瞄准超时单次重试与重目标诊断快照 ----

namespace aim_internal {

struct LastAimDiagSnapshot {
    bool invoked = false;
    AimCastStatus status = AimCastStatus::Cancelled;
    bool timed_out = false;
    bool early_stopped = false;
    bool dashed_aborted = false;
    bool cast_released = false;
    Point final_fish{};
    std::string cancel_reason;
};

inline LastAimDiagSnapshot& last_aim_diag_storage() noexcept {
    thread_local LastAimDiagSnapshot snap{};
    return snap;
}

inline void reset_last_aim_diag_snapshot() noexcept {
    last_aim_diag_storage() = LastAimDiagSnapshot{};
}

inline void record_last_aim_diag_snapshot(const LastAimDiagSnapshot& snap) {
    last_aim_diag_storage() = snap;
}

[[nodiscard]] inline LastAimDiagSnapshot get_last_aim_diag_snapshot() {
    return last_aim_diag_storage();
}

} // namespace aim_internal

// #1532：仅当首次瞄准因纯超时取消（未放竿、非提前止损、非虚线误报）时允许对同一鱼影重锁重试一次。
[[nodiscard]] inline bool should_retry_river_aim_timeout(
    bool is_missed_no_cast,
    bool timeout_retry_used,
    const aim_internal::LastAimDiagSnapshot& diag) noexcept {
    return is_missed_no_cast &&
           !timeout_retry_used &&
           diag.invoked &&
           diag.timed_out &&
           !diag.cast_released &&
           !diag.early_stopped &&
           !diag.dashed_aborted &&
           diag.status == AimCastStatus::Cancelled;
}

// #1532 (59fc2a70)：超时重试优先采用最近一次瞄准观测到的最新目标位置（final_fish），避免沿用旧坐标失锁。
[[nodiscard]] inline FishShadow build_timeout_retry_target(
    const FishShadow& cur_target,
    const aim_internal::LastAimDiagSnapshot& diag) noexcept {
    FishShadow retry = cur_target;
    if (diag.final_fish.x > 0 && diag.final_fish.y > 0) {
        retry.cx = diag.final_fish.x;
        retry.cy = diag.final_fish.y;
    }
    return retry;
}

// 起手零点红球拉杆入水挽救半径（720p）：Run 127/128 实机对照验证固定 68px 可越死区脱红救回 33%，
// 拉大至 115..170px 会拖入外圈红球区导致 red_px 飙升 561->903 (0/6 挽救)，严守 68px 最优包络。
[[nodiscard]] inline double compute_knob_red_rescue_radius_720(double /*dist_to_fish_720*/) noexcept {
    return 68.0;
}

// 超高置信（>=0.95）实线零微调放行守卫：实线已稳亮在鱼身核心（<=max_dist_720）且纵向偏差在安全窗内时直接进入 2 帧确认；
// 严守 3/4 俯视下偏红线（Run 88 / Run 137 r=152）：浮漂在鱼上方（signed_dy<=0）可放宽至 42px，浮漂在鱼下方（signed_dy>0）不得越过 max_below_dy_720。
[[nodiscard]] inline bool should_fast_release_ultra_solid_zero_nudge(
    double ai_confidence,
    double check_dist_720,
    double signed_dy_720,
    double max_dist_720,
    double max_below_dy_720) noexcept {
    return ai_confidence >= 0.95 &&
           check_dist_720 <= max_dist_720 &&
           std::abs(signed_dy_720) <= 42.0 &&
           signed_dy_720 <= max_below_dy_720;
}

// 取消抛竿抬指后的空闲 HUD 快检预算（Shift Left 纯函数）：
// - red_knob_no_cast（红球原地取消未入水）：保持 1.15s / 24 轮纯空闲轮询；
// - cancel_red_confirmed（干岸 3 帧红球已确认未入水）：放宽至 1.05s / 22 轮等待游戏 HUD 渐显，
//   避免 0.72–0.95s 渐显尾抖落入 retract_if_line_still_active 误点抛竿键白烧 +2.2s（Run 134 r=169）；
// - 未确认变红（可能意外落水）：维持 0.70s / 14 轮快速收竿止损。
struct CancelIdlePollBudget {
    int max_polls = 14;
    double budget_s = 0.70;
};

[[nodiscard]] inline CancelIdlePollBudget resolve_cancel_idle_poll_budget(
    bool red_knob_no_cast,
    bool cancel_red_confirmed) noexcept {
    if (red_knob_no_cast) {
        return CancelIdlePollBudget{24, 1.15};
    }
    if (cancel_red_confirmed) {
        return CancelIdlePollBudget{22, 1.05};
    }
    return CancelIdlePollBudget{14, 0.70};
}

// 抛竿起手 touchDown 短暂被单帧黑屏容忍窗（SINGLE_SOLID_TOLERATED）拦截时的有界重试守卫（Run 135 实证）：
// 最多重试 2 次（每次等待 120ms 并补抓 1 帧刷新 StaleFrameGuard 健康态），避免 0ms 瞬败并误将好鱼拉入 8s 跳过区。
inline constexpr int kAimTransientTouchDownMaxRetries = 2;
inline constexpr double kAimTransientTouchDownBackoffS = 0.12;

[[nodiscard]] inline bool should_retry_transient_aim_touch_down(
    int failed_attempts,
    bool should_stop,
    int max_retries = kAimTransientTouchDownMaxRetries) noexcept {
    return !should_stop && failed_attempts > 0 && failed_attempts <= max_retries;
}

// 2 次微调后宽距实线放行的下偏红线守卫（Shift Left 纯函数，Run 137 r=152 实证）：
// 非顶边饱和且余时充裕（>=0.65s）时，仍须遵守 3/4 透视下偏门禁 below_dy_ok（<=32px），
// 防止 v037_nudges>=2 绕过 below_dy_ok 在鱼身下方 +35px 放空竿白烧 9.5s。
[[nodiscard]] inline bool should_allow_full_wide_solid_below_dy(
    bool below_dy_ok,
    bool nudge_edge_saturated,
    double remain_s) noexcept {
    return below_dy_ok || nudge_edge_saturated || (remain_s < 0.65);
}

// 取消抛竿抬指后完整空闲轮询超时且仍非空闲态时的安全收竿守卫（Shift Left 纯函数，Run 138 r=67 实证）：
// - 普通取消（!red_knob_no_cast）：按既有逻辑走 0.90s 后兜底收竿；
// - 红球原地取消（red_knob_no_cast）：0..1.15s/24 轮仍严格纯空闲轮询（严守 Run 112 零误点不变量），
//   仅当起手红球挽救曾把摇杆拉离圆心（stick_displaced=true）或完整 1.15s 后末帧明确确认活跃垂钓态
//   （confirmed_active_fishing_hud=true，含顶角双图标+无工具轮特征或咬钩图标），
//   说明松手时已意外落水抛竿，必须允许执行一次安全收竿，防止滞留垂钓态泄漏到巡逻或触发未知遮挡早停。
[[nodiscard]] inline bool should_retract_after_cancel_idle_timeout(
    bool idle_restored,
    bool red_knob_no_cast,
    bool stick_displaced,
    bool confirmed_active_fishing_hud = false) noexcept {
    return !idle_restored && (!red_knob_no_cast || stick_displaced || confirmed_active_fishing_hud);
}

// 零检出盲抬手/重按自愈前置门控（Shift Left 纯函数，Run 139 r=92 实证）：
// 仅当全程从未检出浮标（!reticle_ever_seen && !has_v037_origin && !has_prev_bobber）时才允许进入零检出盲抬手路径；
// 起手红球拉杆挽救成功后虽因 hypot(stick)>=1 未写 v037_origin_bobber，但 reticle_ever_seen 已为真，
// 严禁在 5 帧遮挡后盲目 touchUp 把鱼漂直接抛入水中白烧 4.1s。
[[nodiscard]] inline bool should_allow_zero_detect_recovery(
    bool reticle_ever_seen,
    bool has_v037_origin,
    bool has_prev_bobber) noexcept {
    return !reticle_ever_seen && !has_v037_origin && !has_prev_bobber;
}

// 干岸取消包络扫红右缘去重守卫（Shift Left 纯函数，Run 141/142 实证）：
// 保水左侧时右缘仅剩 +131px 行程，若前序主拖与备选拖已连续 >=2 次顶在右缘 (drag_x1) 仍未变红，
// 包络扫红 (0.65x/1.35x) 再次被截断到同一右缘毫无收益，直接跳过避免白烧 600ms+ 额外失败轮询。
[[nodiscard]] inline bool should_skip_redundant_right_edge_cancel_bracket(
    int bracket_x,
    int drag_x1,
    double scale,
    int right_edge_fail_count) noexcept {
    const int margin = static_cast<int>(std::lround(12.0 * std::max(0.25, scale)));
    return right_edge_fail_count >= 2 && bracket_x >= drag_x1 - margin;
}

// 起手红球挽救失败后抬指前归心守卫（Shift Left 纯函数，Run 141 r=87,184 + Run 142 r=186 + Run 144 r=178 实证）：
// - 仅当全程从未见到过合法抛竿圈（!reticle_ever_seen，即起手圆心本为红球无效态）且挽救斜坡把摇杆拉偏至水面方向时，
//   抬指前 2 步 (24ms) 归回 cast_pt 圆心红球态再松手，消除 r=87/184/178 误抛落水（3.05s -> 0.58s）；
// - 若 reticle_ever_seen==true（如 r=186 dragged_into_red，圆心本为有效水面、拉偏处才是红球），严格禁止归心防拖回水面误抛！
[[nodiscard]] inline bool should_recenter_initial_red_rescue_before_up(
    bool already_invalid,
    bool skip_drag_to_cancel,
    bool reticle_ever_seen,
    bool had_stick_displaced,
    bool should_stop,
    bool knob_red_rescue_tried = false) noexcept {
    return already_invalid && skip_drag_to_cancel &&
           (!reticle_ever_seen || knob_red_rescue_tried) &&
           had_stick_displaced && !should_stop;
}

// 复核冷却绕过守卫（Shift Left 纯函数，Run 145 L21476/L25754/L29555/L25472 实证）：
// v037_verify_cooldown_frames 仅用于阻断远距实线反复重入复核；若外层已观测到核心区实线（<=36px 且满足下偏红线），
// 继续跳过复核会把已套牢的鱼重新拖偏诱发二次重跳甚至 6.5s 超时取消。
inline constexpr double kVerifyRelocFastJumpMinDist720 = 115.0;

[[nodiscard]] inline bool should_bypass_v037_verify_cooldown(
    bool ai_used,
    bool is_solid,
    double ai_conf,
    double d_body_720,
    double signed_dy_720,
    double max_dy_720) noexcept {
    if (ai_used && (!is_solid || !std::isfinite(ai_conf) || ai_conf < 0.72)) {
        return false;
    }
    return std::isfinite(d_body_720) && d_body_720 <= 36.0 &&
           std::isfinite(signed_dy_720) && signed_dy_720 <= max_dy_720;
}

// 干岸取消摇杆饱和判定（Shift Left 纯函数，R16 L21197 / R17 L550 / R19 L12086 实证）：
// 游戏蓄力摇杆圆盘物理半径约 156px@720p；直达首跳常把触点推到 270–395px 且未顶死屏幕四边，
// 此时 orig_ax/orig_ay 已累积 140–220px 饱和死区误差，若仍以 orig_ax/orig_ay 反推脚底或窄堤落点，
// 所有取消点与 {0.65, 1.35} 包络都会滞留在深水区引发 fb_drag=5 red_ok=0 意外抛竿；
// 触发任一饱和判据时必须切换为以 cast_pt 与 initial_bobber 为原点的绝对不变量。
inline constexpr double kAimCancelStickSaturatedRadius720 = 180.0;
inline constexpr double kAimCancelStickBobberDrift720 = 60.0;

[[nodiscard]] inline bool is_aim_cancel_stick_saturated_from_origin(
    bool stick_pinned_at_edge,
    bool has_valid_init_bob,
    double orig_stick_r_720,
    double actual_bob_move_720,
    double k_est) noexcept {
    if (stick_pinned_at_edge) {
        return true;
    }
    if (!has_valid_init_bob) {
        return false;
    }
    if (!std::isfinite(orig_stick_r_720) || !std::isfinite(actual_bob_move_720) || !std::isfinite(k_est)) {
        return false;
    }
    return orig_stick_r_720 >= kAimCancelStickSaturatedRadius720 ||
           (orig_stick_r_720 * k_est - actual_bob_move_720) >= kAimCancelStickBobberDrift720;
}

// 干岸取消抬指后空闲帧采信门控（Shift Left 纯函数，R20 L7075 实证）：
// - 已确认红球取消（cancel_red_confirmed）或起手红球原地取消（red_knob_no_cast）或非动态干岸取消：
//   首帧 is_idle_hud() 即刻采信（零额外延迟）；
// - 未确认红球就抬指（!cancel_red_confirmed，极高概率意外抛竿入水）：
//   在抬指后 0.35s 抛竿挥杆过渡窗内严禁采信单帧瞬时 is_idle_hud()，须在 >=0.35s 后连续 2 帧确认空闲，
//   杜绝把刚抛入水中的鱼线误判为 idle=1 遗留在水中锁死后续巡逻。
inline constexpr double kAimCancelUnconfirmedRedIdleMinS = 0.35;

[[nodiscard]] inline bool should_accept_cancel_idle_frame(
    bool dynamic_dry_shore_cancel,
    bool red_knob_no_cast,
    bool cancel_red_confirmed,
    double elapsed_since_up_s,
    int consecutive_idle_after_window) noexcept {
    if (!dynamic_dry_shore_cancel || red_knob_no_cast || cancel_red_confirmed) {
        return consecutive_idle_after_window >= 1;
    }
    return elapsed_since_up_s >= kAimCancelUnconfirmedRedIdleMinS &&
           consecutive_idle_after_window >= 2;
}

// 窄桥/隔堤取消点经过屏幕安全拖拽区 [drag_x0..x1, drag_y0..y1] clamp 后，计算沿射线 (ux, uy) 的真实可用 720p 摇杆行程：
// 摇杆饱和分支使用 cast_pt + initial_bobber 绝对坐标还原真实预期浮漂位置，严禁在点位已被屏边截断时仍按理论 bridge_mid_720/k_est 虚报可达。
[[nodiscard]] inline double compute_clamped_bridge_ach_delta_720(
    bool stick_saturated_from_origin,
    bool has_valid_init_bob,
    Point cast_pt,
    Point initial_bobber,
    Point final_bobber,
    int cur_ax,
    int cur_ay,
    int clamped_tx,
    int clamped_ty,
    double ux,
    double uy,
    double scale,
    double k_est) noexcept {
    const double s = std::max(0.25, scale);
    const double k = std::max(0.25, k_est);
    if (stick_saturated_from_origin && has_valid_init_bob) {
        const double est_bx = static_cast<double>(initial_bobber.x) +
                              static_cast<double>(clamped_tx - cast_pt.x) * k;
        const double est_by = static_cast<double>(initial_bobber.y) +
                              static_cast<double>(clamped_ty - cast_pt.y) * k;
        return ((est_bx - static_cast<double>(final_bobber.x)) * ux +
                (est_by - static_cast<double>(final_bobber.y)) * uy) /
               (s * k);
    }
    return (static_cast<double>(clamped_tx - cur_ax) * ux +
            static_cast<double>(clamped_ty - cur_ay) * uy) /
           s;
}

// 顶边停滞 / 边界限幅连续帧数按瞄准拍频等比墙钟换算（Shift Left 纯函数）：
// 14Hz（71.4ms/帧）默认 2 帧 ≈ 143ms；开启 24Hz（42ms/帧）等高频拍频时若仍硬编码 2 帧仅 84ms，
// 不足一次安卓触控+30FPS渲染往返即提前误杀刚首跳触边的可钓鱼影（R7 10m 6/7 次 clamped 均为 2 帧误退）；
// 按 142ms 墙钟窗口等比折算（14Hz 严格保持 2 帧零漂移，24Hz 折算为 4 帧 ≈ 168ms）。
[[nodiscard]] inline int resolve_aim_edge_clamp_streak_frames(
    double aim_min_loop_period_ms) noexcept {
    if (!std::isfinite(aim_min_loop_period_ms) || aim_min_loop_period_ms < 20.0) {
        return 2;
    }
    const double eff_ms = std::clamp(aim_min_loop_period_ms, 20.0, 71.4);
    return std::max(2, static_cast<int>(std::ceil(142.0 / eff_ms)));
}

// ---- #47 海岸左下鱼影瞄准护栏（严格隔离在海岸模式 coastal_patrol=true） ----

inline constexpr double kCoastalLowerLeftAimMaxY720 = 665.0;
inline constexpr double kCoastalLowerLeftDefaultMaxY720 = 610.0;
inline constexpr double kCoastalLowerLeftPlayerY720 = 420.0;
inline constexpr double kCoastalLowerLeftSnapRadius720 = 145.0;
inline constexpr double kCoastalLowerLeftHitRadius720 = 95.0;
inline constexpr int kCoastalLowerLeftMissRetries = 1;
inline constexpr double kCoastalLowerLeftMissSleepS = 0.065;

enum class CoastalLowerLeftMissAction {
    RetryInPlace = 0,
    Cancel,
};

// 仅在海岸巡逻严格命中模式且目标位于角色左下方（x < mid_x 且 y > 420@720p）时启用左下护栏，
// 定点/内河/集市/白线鱼塘/六池一律返回 false，保证零跨模式副作用。
[[nodiscard]] inline bool should_enable_coastal_lower_left_guard(
    bool coastal_patrol,
    bool strict_hit,
    double target_x_720,
    double target_y_720,
    double screen_mid_x_720 = 640.0) noexcept {
    return coastal_patrol && strict_hit &&
           std::isfinite(target_x_720) && std::isfinite(target_y_720) &&
           std::isfinite(screen_mid_x_720) &&
           target_x_720 < screen_mid_x_720 &&
           target_y_720 > kCoastalLowerLeftPlayerY720;
}

// 海岸左下切镜后鱼影搜索下界放宽至 y<=665@720p，避免进瞄缩放下拉后左下目标被 610px 下界误裁。
[[nodiscard]] inline double resolve_coastal_aim_max_y_720(bool guard_lower_left) noexcept {
    return guard_lower_left ? kCoastalLowerLeftAimMaxY720 : kCoastalLowerLeftDefaultMaxY720;
}

// 首帧重标定后连续跟踪半径随帧间隔放宽但严格封顶 145px@720p，防止跳锁邻鱼。
[[nodiscard]] inline double coastal_lower_left_tracking_radius_720(double dt_s) noexcept {
    if (!std::isfinite(dt_s) || dt_s < 0.0) {
        return 75.0;
    }
    return std::clamp(55.0 + 180.0 * dt_s, 75.0, kCoastalLowerLeftSnapRadius720);
}

// 海岸左下命中半径上限门控：失锁或浮标距锁定目标 > 95px@720p 时一律禁止判实线/松手，防错锁邻鱼。
[[nodiscard]] inline bool coastal_lower_left_hit_allowed(
    bool guard_lower_left,
    double reticle_to_target_dist_720,
    int lower_left_lost_frames) noexcept {
    if (!guard_lower_left) {
        return true;
    }
    return lower_left_lost_frames == 0 &&
           std::isfinite(reticle_to_target_dist_720) &&
           reticle_to_target_dist_720 <= kCoastalLowerLeftHitRadius720;
}

// 海岸左下护栏激活期间禁止任何实线居中微调，避免切镜边界反向微调拖偏或甩向邻鱼。
[[nodiscard]] inline bool coastal_lower_left_allow_center_nudge(
    bool guard_lower_left,
    int lower_left_lost_frames = 0) noexcept {
    return !guard_lower_left && lower_left_lost_frames == 0;
}

// 海岸左下护栏失锁状态转移：第 1 帧原地重看 1 帧（禁移动摇杆），第 2 帧起立即取消撤竿。
[[nodiscard]] inline CoastalLowerLeftMissAction evaluate_coastal_lower_left_miss(
    int& io_lost_frames) noexcept {
    ++io_lost_frames;
    return (io_lost_frames > kCoastalLowerLeftMissRetries)
               ? CoastalLowerLeftMissAction::Cancel
               : CoastalLowerLeftMissAction::RetryInPlace;
}

// 海岸左下护栏专属目标关联：仅在半径上限内选取距预测目标最近的鱼影，拒绝远距跳锁邻鱼。
[[nodiscard]] inline std::optional<FishShadow> select_coastal_lower_left_fish(
    const std::vector<FishShadow>& fishes,
    Point pred_pt,
    double max_radius_720,
    double scale) noexcept {
    const double s = std::max(0.25, scale);
    const double max_r_px = std::max(0.0, max_radius_720) * s;
    const FishShadow* best = nullptr;
    double best_d = max_r_px + 1.0;
    for (const auto& f : fishes) {
        const double d = std::hypot(
            static_cast<double>(f.cx - pred_pt.x),
            static_cast<double>(f.cy - pred_pt.y));
        if (d <= max_r_px && d < best_d) {
            best_d = d;
            best = &f;
        }
    }
    if (best != nullptr) {
        return *best;
    }
    return std::nullopt;
}

} // namespace petit
