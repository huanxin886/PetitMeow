#include "coastal_pickup_pd_adapter.hpp"

#include <algorithm>
#include <cmath>

#include "petit/nav/nav_types.hpp"

namespace petit::explore {

namespace {

constexpr double kPi = 3.14159265358979323846;

} // namespace

const char* coastal_pickup_state_name(CoastalPickupState s) noexcept {
    switch (s) {
    case CoastalPickupState::CoastCruise: return "CoastCruise";
    case CoastalPickupState::ShoalSweep: return "ShoalSweep";
    case CoastalPickupState::CaptureInteract: return "CaptureInteract";
    case CoastalPickupState::GrassReturn: return "GrassReturn";
    case CoastalPickupState::HazardRecover: return "HazardRecover";
    }
    return "Unknown";
}

double resolve_pickup_beach_offset_px_720(const CoastalPickupPdConfig& cfg) noexcept {
    const double raw = cfg.shell_coral_pickup_enabled
                           ? cfg.beach_inland_offset_px_720
                           : cfg.beach_seaward_offset_px_720;
    return std::clamp(raw, 28.0, 240.0);
}

coastal::PureYawEdgePDConfig make_coastal_pickup_pd_config(const CoastalPickupPdConfig& cfg) noexcept {
    // 基于海钓默认 PureYawEdgePDConfig 构造独立副本，绝不修改海钓模块本身。
    coastal::PureYawEdgePDConfig pd{};
    pd.target_dist_px = resolve_pickup_beach_offset_px_720(cfg);
    // 启捡模式靠内陆侧（默认 135px）须同步放宽舒适带上限，防止刚站上靠内陆车道就被距海 P 项猛拉回海边。
    pd.lane_comfort_hi_px = std::max(85.0, pd.target_dist_px + 45.0);
    pd.dist_deadband_px = cfg.shell_coral_pickup_enabled ? 30.0 : 22.0;
    return pd;
}

CoastalPickupPdAdapter::CoastalPickupPdAdapter(CoastalPickupPdConfig cfg) noexcept
    : cfg_(cfg), pd_(make_coastal_pickup_pd_config(cfg)) {}

void CoastalPickupPdAdapter::set_config(CoastalPickupPdConfig cfg) noexcept {
    cfg_ = cfg;
    pd_ = coastal::PureYawEdgePDController(make_coastal_pickup_pd_config(cfg_));
    ++pd_reset_count_;
}

void CoastalPickupPdAdapter::reset() noexcept {
    pd_.reset();
    ++pd_reset_count_;
    state_ = CoastalPickupState::CoastCruise;
    state_entered_at_s_ = -1e9;
    grass_return_cooldown_until_s_ = -1e9;
    deep_sea_streak_ = 0;
    grass_enter_streak_ = 0;
    grass_exit_streak_ = 0;
}

bool CoastalPickupPdAdapter::transition_to(CoastalPickupState next, double now_s) noexcept {
    if (next == state_) return false;
    const CoastalPickupState prev = state_;
    state_ = next;
    state_entered_at_s_ = now_s;
    // 任何状态切换强制重置 P/PD 滤波记忆与碰撞计数，防止旧态相位滞后污染新态。
    pd_.reset();
    ++pd_reset_count_;
    ++transition_count_;
    deep_sea_streak_ = 0;
    grass_enter_streak_ = 0;
    grass_exit_streak_ = 0;
    if (prev == CoastalPickupState::GrassReturn && next != CoastalPickupState::HazardRecover) {
        grass_return_cooldown_until_s_ = now_s + std::max(0.0, cfg_.grass_return_cooldown_s);
    }
    return true;
}

void CoastalPickupPdAdapter::force_state(CoastalPickupState next, double now_s) noexcept {
    (void)transition_to(next, now_s);
}

bool CoastalPickupPdAdapter::is_deep_sea_streak_sample(const CoastalPickupTickInput& in) const noexcept {
    if (in.deep_ahead_water_ratio >= cfg_.deep_sea_hard_evade_ratio) {
        return true;
    }
    return (in.deep_feet_water_ratio >= cfg_.deep_sea_feet_ahead_feet_ratio &&
            in.deep_ahead_water_ratio >= cfg_.deep_sea_feet_ahead_ahead_ratio);
}

bool CoastalPickupPdAdapter::would_trigger_deep_sea_hazard(const CoastalPickupTickInput& in) const noexcept {
    if (in.has_map_pose && !in.map_in_safe_wade) {
        return true;
    }
    const bool shallow_unlocked = (in.map_in_true_shoal || in.on_tidal_flat);
    if (!shallow_unlocked &&
        in.deep_ahead_water_ratio >= cfg_.deep_sea_emergency_feet_ratio &&
        in.deep_feet_water_ratio >= cfg_.deep_sea_emergency_feet_ratio) {
        return true;
    }
    if (!is_deep_sea_streak_sample(in)) {
        return false;
    }
    return (deep_sea_streak_ + 1) >= std::max(1, cfg_.deep_sea_hard_evade_frames);
}

bool CoastalPickupPdAdapter::evaluate_deep_sea_hazard(const CoastalPickupTickInput& in,
                                                      bool shallow_unlocked) noexcept {
    // 地图已知且已越过外海单侧内缩安全域 S_safe -> 立即硬拦截。
    if (in.has_map_pose && !in.map_in_safe_wade) {
        deep_sea_streak_ = std::max(deep_sea_streak_ + 1, cfg_.deep_sea_hard_evade_frames);
        return true;
    }

    // 极端应急：整屏脚下与前方均为纯深海（且不在浅滩）立即单帧硬拦截，防掉入深海死循环。
    if (!shallow_unlocked &&
        in.deep_ahead_water_ratio >= cfg_.deep_sea_emergency_feet_ratio &&
        in.deep_feet_water_ratio >= cfg_.deep_sea_emergency_feet_ratio) {
        deep_sea_streak_ = std::max(deep_sea_streak_ + 1, cfg_.deep_sea_hard_evade_frames);
        return true;
    }

    // 常规纯深海门控：仅统计纯深海前水占比（含脚下+前方联合高水，不含浅滩/白浪），连续 N 帧达标才硬拦截。
    if (is_deep_sea_streak_sample(in)) {
        ++deep_sea_streak_;
    } else {
        deep_sea_streak_ = 0;
    }
    return deep_sea_streak_ >= std::max(1, cfg_.deep_sea_hard_evade_frames);
}

bool CoastalPickupPdAdapter::is_standing_on_grass_now(const CoastalPickupTickInput& in) const noexcept {
    // 双源判定：有缓存地图与地形分区时以地图 Grass(>1.5格) 为主，叠加极端视觉草地/冬日雪地兜底；无地图走视觉混合占比。
    const double inland_surface = std::min(1.0, in.inland_grass_ratio + in.inland_snow_ratio * 0.90);
    if (in.has_map_pose && in.terrain_zones != nullptr && !in.terrain_zones->empty()) {
        if (is_map_grass_interior(*in.terrain_zones, in.map_pose_xy, cfg_.grass_enter_map_dist_cells)) {
            return true;
        }
        return (!in.map_in_true_shoal && !in.on_tidal_flat &&
                inland_surface >= std::max(0.42, cfg_.grass_enter_visual_ratio + 0.08) &&
                in.beach_sand_ratio < 0.14);
    }
    return (!in.on_tidal_flat &&
            inland_surface >= std::min(0.28, cfg_.grass_enter_visual_ratio) &&
            in.beach_sand_ratio < 0.16 &&
            in.raw_deep_ocean_ratio < 0.12);
}

bool CoastalPickupPdAdapter::is_exited_grass_now(const CoastalPickupTickInput& in) const noexcept {
    const double inland_surface = std::min(1.0, in.inland_grass_ratio + in.inland_snow_ratio * 0.90);
    if (in.has_map_pose && in.terrain_zones != nullptr && !in.terrain_zones->empty()) {
        const int gx = static_cast<int>(std::floor(in.map_pose_xy.x));
        const int gy = static_cast<int>(std::floor(in.map_pose_xy.y));
        if (in.terrain_zones->is_beach(gx, gy) || in.terrain_zones->is_true_shoal(gx, gy)) {
            return true;
        }
        if (!is_map_grass_interior(*in.terrain_zones, in.map_pose_xy, 0.5) &&
            inland_surface <= cfg_.grass_exit_visual_ratio) {
            return true;
        }
        return false;
    }
    return (inland_surface <= cfg_.grass_exit_visual_ratio) &&
           (in.beach_sand_ratio >= 0.16 || in.on_tidal_flat || in.raw_deep_ocean_ratio >= 0.08);
}

CoastalPickupTickOutput CoastalPickupPdAdapter::step(const CoastalPickupTickInput& in) {
    CoastalPickupTickOutput out{};
    out.target_beach_offset_px_720 = resolve_pickup_beach_offset_px_720(cfg_);
    out.shallow_wade_unlocked = (in.map_in_true_shoal || in.on_tidal_flat);

    // 优先级 1：纯深海硬拦截（浅滩内部涉水完全放行，仅纯深海或越过 S_safe 触发 HazardRecover）。
    const bool deep_hazard = evaluate_deep_sea_hazard(in, out.shallow_wade_unlocked);
    if (deep_hazard) {
        out.deep_sea_hard_intercept = true;
        out.state_changed = transition_to(CoastalPickupState::HazardRecover, in.now_s);
        out.should_invalidate_frame_caches = true;
        out.state = state_;
        out.yaw_dx_px_720 = (in.ocean_side == OceanSide::Left) ? 185.0 : -185.0;
        out.walk_angle_rad = (in.ocean_side == OceanSide::Left) ? 0.0 : kPi;
        out.walk_forward = false;
        out.need_pivot = true;
        return out;
    }

    // 优先级 2：钳子抓取 / 拾取 / 警戒停步交互态（独占且切态重置 PD）。
    if (in.capture_or_interact_active) {
        out.state_changed = transition_to(CoastalPickupState::CaptureInteract, in.now_s);
        out.should_invalidate_frame_caches = out.state_changed;
        out.state = state_;
        out.walk_forward = false;
        return out;
    }

    // 优先级 3：双源草地归岸态（带进入/退出双阈值迟滞窗 + 2.5s 退出冷却防震荡）。
    if (state_ == CoastalPickupState::GrassReturn) {
        const bool timed_out =
            (state_entered_at_s_ > -1e8) && ((in.now_s - state_entered_at_s_) >= cfg_.grass_return_max_s);
        if (is_exited_grass_now(in)) {
            ++grass_exit_streak_;
        } else {
            grass_exit_streak_ = 0;
        }
        if (timed_out || grass_exit_streak_ >= std::max(1, cfg_.grass_exit_confirm_frames)) {
            const CoastalPickupState target_after =
                in.shoal_sweep_requested ? CoastalPickupState::ShoalSweep : CoastalPickupState::CoastCruise;
            out.state_changed = transition_to(target_after, in.now_s);
            out.should_invalidate_frame_caches = true;
        }
    } else if (in.now_s >= grass_return_cooldown_until_s_) {
        if (is_standing_on_grass_now(in)) {
            ++grass_enter_streak_;
            if (grass_enter_streak_ >= std::max(1, cfg_.grass_enter_confirm_frames)) {
                out.state_changed = transition_to(CoastalPickupState::GrassReturn, in.now_s);
                out.should_invalidate_frame_caches = true;
            }
        } else {
            grass_enter_streak_ = 0;
        }
    } else {
        grass_enter_streak_ = 0;
    }

    if (state_ == CoastalPickupState::GrassReturn) {
        out.state = state_;
        // 优先用缓存地图 Dijkstra 找最近可达沙滩/待扫真浅滩入口并算平滑偏航角对准回岸。
        if (in.has_map_pose && in.coastal_grid != nullptr && in.terrain_zones != nullptr &&
            !in.coastal_grid->empty() && !in.terrain_zones->empty()) {
            const GrassReturnResult ret = plan_grass_return_target(
                *in.coastal_grid, *in.terrain_zones, in.map_pose_xy, in.pending_shoal_cells);
            if (ret.found) {
                out.grass_return_used_map = true;
                out.grass_return_target_yaw_deg = ret.target_yaw_deg;
                out.grass_return_target_cell = ret.target_cell;
                if (in.map_pose_yaw_known) {
                    const double rel_deg = nav::angle_diff_deg(ret.target_yaw_deg, in.map_pose_yaw_deg);
                    const double deg_per_px = std::max(0.08, cfg_.deg_per_camera_px_720);
                    out.yaw_dx_px_720 = std::clamp(rel_deg / deg_per_px, -110.0, 110.0);
                    out.need_pivot = (std::abs(rel_deg) >= 55.0);
                    out.walk_forward = !out.need_pivot;
                    out.walk_angle_rad = -0.5 * kPi;
                } else {
                    out.walk_forward = true;
                    out.walk_angle_rad = -0.5 * kPi;
                }
                return out;
            }
        }

        // 无缓存地图或地图回岸不可达时，复用海钓纯视觉 compute_inland_away_walk_angle 回岸。
        const double sea_dir = (in.ocean_side == OceanSide::Left) ? -1.0 : 1.0;
        const auto esc = coastal::compute_inland_away_walk_angle(
            std::max(in.inland_grass_ratio, 0.35),
            -sea_dir * 0.45,
            -0.25,
            std::max(in.beach_sand_ratio, 0.15),
            sea_dir * 0.45,
            -0.15,
            -0.5 * kPi,
            in.ocean_side);
        out.walk_angle_rad = esc.valid ? esc.walk_angle_rad : (-0.5 * kPi);
        out.yaw_dx_px_720 = sea_dir * 38.0;
        out.walk_forward = true;
        return out;
    }

    // 优先级 4：真浅滩扫滩态（由上层 ShoalSweepTracker 或视觉宽浅滩调度驱动）vs 沿海巡航态。
    const CoastalPickupState desired =
        in.shoal_sweep_requested ? CoastalPickupState::ShoalSweep : CoastalPickupState::CoastCruise;
    if (state_ != desired) {
        out.state_changed = transition_to(desired, in.now_s) || out.state_changed;
        out.should_invalidate_frame_caches = true;
    }
    out.state = state_;

    if (state_ == CoastalPickupState::ShoalSweep) {
        // 扫滩航点跟踪由 ShoalSweepTracker / NavSession 主导，这里只保留防纯深海轻度偏航护栏。
        out.walk_forward = true;
        out.walk_angle_rad = -0.5 * kPi;
        return out;
    }

    // 优先级 5：CoastCruise —— 零副作用复用海钓 PureYawEdgePDController + L1 plan_coastal_contour_2d：
    // - 仅喂纯深海 deep_ahead_water_ratio / deep_feet_water_ratio（解禁浅滩涉水）；
    // - 喂 inland_grass_ratio = 0.0（解禁草地盲目甩开，草地统一交由 GrassReturn 平滑地图导回）；
    // - 动态 target_dist_px：禁捡贝壳偏海 50px，启捡贝壳偏沙滩内陆侧 135px。
    if (in.ocean_side != OceanSide::None && in.contour_plan.has_value()) {
        coastal::PureYawEdgePDInput pd_in{};
        pd_in.ocean_side = in.ocean_side;
        pd_in.contour_bearing_deg = in.contour_plan->bearing_deg;
        pd_in.preview_bearing_deg = in.contour_plan->preview_bearing_deg;
        pd_in.dist_to_lane_px = in.contour_plan->dist_to_lane_px;
        pd_in.raw_deep_ocean_ratio = in.raw_deep_ocean_ratio;
        pd_in.tidal_ratio = in.tidal_ratio;
        pd_in.raw_ahead_water_ratio = in.deep_ahead_water_ratio;
        pd_in.feet_water_ratio = in.deep_feet_water_ratio;
        pd_in.ctrl_ocean_dist_px = in.contour_plan->player_ocean_dist_px;
        pd_in.line_bearing_deg = in.contour_plan->bearing_deg;
        pd_in.inland_grass_ratio = 0.0; // 解禁草地盲目甩开
        pd_in.inland_snow_ratio = 0.0;
        pd_in.dt_s = in.dt_s;

        const coastal::PureYawEdgePDOutput pd_out = pd_.step(pd_in);
        double yaw_cmd = pd_out.yaw_dx_px;
        // 木码头/栈桥前置预偏：远距(>=3.5%)温和向陆预偏，近距(>=12%)强力向陆绕开斜向引桥与桥墩死角。
        if (in.pier_ahead_ratio >= 0.035) {
            const bool close_pier = (in.pier_ahead_ratio >= 0.12);
            const double min_away = close_pier ? 55.0 : 28.0;
            const double max_away = close_pier ? 85.0 : 52.0;
            if (in.ocean_side == OceanSide::Left) {
                yaw_cmd = std::clamp(std::max(yaw_cmd, min_away), 0.0, max_away);
            } else {
                yaw_cmd = std::clamp(std::min(yaw_cmd, -min_away), -max_away, 0.0);
            }
        }
        out.yaw_dx_px_720 = yaw_cmd;
        out.need_pivot = pd_out.need_pivot;
        out.walk_forward = !pd_out.need_pivot;
        out.walk_angle_rad = -0.5 * kPi;
        return out;
    }

    if (in.has_fallback_steer) {
        const double err = in.fallback_steer_err_x_720;
        out.yaw_dx_px_720 = (std::abs(err) > 40.0) ? std::clamp(err * 0.28, -150.0, 150.0) : 0.0;
        out.walk_forward = true;
        out.walk_angle_rad = -0.5 * kPi;
    }
    return out;
}

bool try_blend_pickup_target_steer(double target_x,
                                   const ImageView& fv,
                                   double mapper_scale,
                                   const CoastlineAnalysis& deep_coast,
                                   OceanSide side,
                                   bool in_shallow_wade,
                                   double& steer_dx) noexcept {
    const double cx_720 = target_x * (1280.0 / std::max(1, fv.width()));
    // 解除浅滩 60px 混水屏障：仅拦截落入纯深海（deep_coast.ahead_edge_x_720 外海侧）的目标，
    // 浅滩涉水态下只留 12px 纯深海边缘余量，干沙滩巡航留 28px 纯深海边缘余量。
    if (deep_coast.ahead_edge_x_720.has_value()) {
        const double margin_px = in_shallow_wade ? 12.0 : 28.0;
        if (side == OceanSide::Left && cx_720 < *deep_coast.ahead_edge_x_720 + margin_px) {
            return false;
        }
        if (side == OceanSide::Right && cx_720 > *deep_coast.ahead_edge_x_720 - margin_px) {
            return false;
        }
    }
    const double cand_dx =
        std::clamp((target_x - fv.width() * 0.5) / std::max(0.25, mapper_scale) * 0.22, -75.0, 75.0);
    steer_dx = (std::abs(steer_dx) > 1.0)
                   ? std::clamp(0.55 * steer_dx + 0.45 * cand_dx, -120.0, 120.0)
                   : cand_dx;
    return true;
}

bool should_engage_coastal_pickup_sprint(const CoastalPickupSprintGateInput& in) noexcept {
    if (!in.auto_sprint_enabled || !in.multitouch_available) return false;
    if (!in.commanded_walk || in.walk_mag < 0.85) return false;
    if (in.now_s < in.suppress_until_s) return false;
    if (in.state != CoastalPickupState::CoastCruise && in.state != CoastalPickupState::ShoalSweep) {
        return false;
    }
    if (in.chase_or_pickup_active || in.reef_avoid_blocked || in.out_of_zone || in.lobster_warning_active) {
        return false;
    }
    if (in.need_pivot || in.abs_yaw_dx_720 > 42.0) return false;
    if (in.deep_ahead_water_ratio >= 0.22 || in.deep_feet_water_ratio >= 0.12 || in.pier_ahead_ratio >= 0.10) {
        return false;
    }
    if (!in.has_coastal_evidence || (in.inland_grass_ratio + in.inland_snow_ratio) >= 0.22) {
        return false;
    }
    if (in.stall_ticks > 0 || in.lost_streak > 0) return false;
    return true;
}

ReturnShoreGoalDecision update_locked_return_shore_goal(
    ReturnShoreGoalLockState& st,
    double now_s,
    nav::Vec2d cur_pos_xy,
    bool on_coast_cell,
    std::optional<Point> candidate_goal) noexcept {
    ReturnShoreGoalDecision out{};
    auto dist_to_cell = [&](Point cell) noexcept -> double {
        return std::hypot((static_cast<double>(cell.x) + 0.5) - cur_pos_xy.x,
                          (static_cast<double>(cell.y) + 0.5) - cur_pos_xy.y);
    };
    auto is_blocked = [&](Point cell) noexcept -> bool {
        for (const Point& b : st.blocked_goals) {
            if (std::hypot(static_cast<double>(cell.x - b.x), static_cast<double>(cell.y - b.y)) <= 6.0) {
                return true;
            }
        }
        return false;
    };

    if (st.last_pose_xy.has_value() &&
        std::hypot(cur_pos_xy.x - st.last_pose_xy->x, cur_pos_xy.y - st.last_pose_xy->y) > 12.0) {
        st.locked_goal.reset();
        st.blocked_goals.clear();
    }
    st.last_pose_xy = cur_pos_xy;

    if (on_coast_cell && (!st.locked_goal.has_value() || dist_to_cell(*st.locked_goal) <= 3.0)) {
        st.locked_goal.reset();
        st.best_dist = 1e9;
        return out;
    }

    if (st.locked_goal.has_value()) {
        const Point cur_g = *st.locked_goal;
        const double d_cur = dist_to_cell(cur_g);
        if (d_cur <= 2.2) {
            st.locked_goal.reset();
            st.best_dist = 1e9;
            return out;
        }
        if (d_cur < st.best_dist - 0.8) {
            st.best_dist = d_cur;
            st.progress_t = now_s;
        }
        if ((now_s - st.progress_t) >= 8.0) {
            st.blocked_goals.push_back(cur_g);
            if (st.blocked_goals.size() > 6u) {
                st.blocked_goals.erase(st.blocked_goals.begin());
            }
            st.locked_goal.reset();
            st.best_dist = 1e9;
            out.stalled_blocked = true;
        } else {
            if (candidate_goal.has_value() && !is_blocked(*candidate_goal)) {
                const double sep = std::hypot(static_cast<double>(candidate_goal->x - cur_g.x),
                                              static_cast<double>(candidate_goal->y - cur_g.y));
                const double d_cand = dist_to_cell(*candidate_goal);
                if (sep > 6.0 && (d_cand + 12.0) <= d_cur && d_cand <= d_cur * 0.55) {
                    st.locked_goal = *candidate_goal;
                    st.lock_set_t = now_s;
                    st.progress_t = now_s;
                    st.best_dist = d_cand;
                    out.active_goal = st.locked_goal;
                    out.switched = true;
                    return out;
                }
            }
            out.active_goal = cur_g;
            return out;
        }
    }

    if (candidate_goal.has_value()) {
        if (is_blocked(*candidate_goal)) {
            if (out.stalled_blocked) {
                return out;
            }
            st.blocked_goals.clear();
        }
        st.locked_goal = *candidate_goal;
        st.lock_set_t = now_s;
        st.progress_t = now_s;
        st.best_dist = dist_to_cell(*candidate_goal);
        out.active_goal = st.locked_goal;
        out.switched = true;
    }
    return out;
}

} // namespace petit::explore
