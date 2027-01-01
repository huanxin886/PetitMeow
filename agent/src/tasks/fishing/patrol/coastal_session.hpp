#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/large_dock_escape.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/frame_motion_gate.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/route_metrics.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/task_recovery.hpp"
#include "patrol_internal.hpp"

namespace petit::patrol_internal {

enum class TickFlow { NextStep, ContinueTick, BreakLoop };
enum class MapCoastNavOutcome { NotRun, RanNotArrived, RanArrived };
enum class CoastalVisitResetOutcome {
    Unavailable, QuotaExhausted, Stopped, GoalReached,
    RecoveryFailed, CoastNotFoundAfterReset, RecoveredToCoast,
};
enum class NoCatchCheckOutcome { Continue, Recovered, StopGoal, StopAbort };

struct ContinuousSprintState {
    bool needs_rearm = true, last_visual_sprinting = false, fired_in_current_hold = false;
    std::uint64_t last_hold_gen = 0;
    double last_tap_s = -1e9, last_sprint_tap_s = -1e9, blind_reseat_cooldown_until = -1e9;
    int tap_count = 0, same_gen_dark_taps = 0, consecutive_blind_reseats = 0;
};

struct PlaceHistorySample { double walk_time = 0.0, wall_time = 0.0; ShoreFeatures feat; };
struct BeachGuardEvent {
    double wall_time = 0.0, walk_time = 0.0, pre_dist_px = 0.0;
    bool near_boulder = false;
    ShoreFeatures anchor_feat;
};

struct CoastalTickState {
    double iter_start_t = 0.0;
    Image frame;
    ImageView fv;
    // 声明在 frame 之后确保析构先解绑线程局部 ScopedFramePerception 再释放帧内存，杜绝悬空视图。
    std::optional<perception::onnx::ScopedFramePerception> fp_scope;
    double now = 0.0, frame_age_s = 0.0;
    bool walked_prev_tick = false, did_nav_recovery = false, nav_did_discrete_step = false;
    bool commanded_walk = false, frame_vis_sprinting_known = false, frame_vis_sprinting = false;
    double tick_cam_yaw_dx = 0.0, walk_angle = -VirtualJoystick::kPi * 0.5, walk_mag = 0.0;
    bool track_pose = false;
    FrameThumb64x36 thumb{};
    bool reused_seg_this_tick = false;

    CoastalSceneSegment scene{};
    // 稳态巡海双模并行（coastal_seg + fish_det）预检候选；若存在则 run_fish_step 直接过滤复用免去二次推理。
    std::optional<std::vector<FishDetBox>> parallel_fish_boxes;
    Image steer_ocean_mask, steer_mask_hud;
    ImageView steer_mask_view;
    petit::coastal::CoastalPatrolDecision s3_dec{};
    double deep_ahead_water_ratio = 0.0;
    bool out_of_zone = false;

    // Phase 2b / 3 输出（供 Phase 4 / 5 / 6 共享）
    bool frame_sprint_ring_lit = false, pier_early_warning = false, pier_cooldown_penetrate = false;
    bool pier_signal_valid = false, feet_on_real_pier = false, massive_boulder_face = false;
    Close3DBoulderHit b3d{};

    // Phase 4 输出（供 Phase 5 / 6 共享）
    double eff_contour_offset = 38.0;
    std::optional<Contour2DPlan> contour_plan;
    BridgeGlideDecision glide{};
    bool contour_or_1d_lost = false;
    VisionTrustState vision_trust = VisionTrustState::Trusted;
};

struct ContourSteerPrecomp {
    double raw_b = 0.0, eff_b = 0.0, abs_b = 0.0, abs_pb = 0.0;
    double seaward_bearing = 0.0, seaward_preview = 0.0;
    double raw_ocean_dist_px = 0.0, guard_ocean_dist_px = 0.0, eff_water_dist = 0.0;
    Contour2DSteerStep st{};
    TidalDeepWallGuardDecision pre_tidal_guard{};
    bool wading_open_tidal = false, sprint_curve_guard = false;
    bool pure_yaw_patrol_active = false, force_pivot = false;
};

// 入口 2 帧主世界 HUD 校验（不在主世界时绝不推摇杆或启动会话计时）。
bool verify_coastal_entry_main_world_hud(TaskContext& ctx, NetworkReconnectGuard& net_guard, PatrolFishingResult& res);
const char* coastal_side_cn(OceanSide sd) noexcept;
bool is_loading_transition_frame(const ImageView& fv);

struct CoastalPatrolSession {
    static constexpr double kSprintMinOuterRatio = 0.96;
    static constexpr double kSprintFullHoldSettleS = 0.10;
    static constexpr double kSprintTapDebounceS = 0.55;
    static constexpr int kSprintMaxDarkTapsPerGen = 4;
    static constexpr int kSprintMaxConsecutiveBlindReseats = 2;
    static constexpr double kSprintBlindReseatCooldownS = 8.0;
    // 上游 #1789：远海地平线返岸防 1s 活锁节流与连次上限。
    static constexpr double kHorizonReturnCooldownS = 8.0;
    static constexpr int kHorizonReturnMaxStreak = 2;
    static constexpr double kHorizonReturnRecoveredOceanRatio = 0.08;

    TaskContext& ctx;
    const PatrolFishingConfig& cfg;
    PatrolFishingResult& res;
    NetworkReconnectGuard& net_guard;

    RouteMetrics route_metrics;
    RuntimeShotThrottle shot_throttle;
    VirtualJoystick stick;
    fishing_core::ScopedStickStopProbe stick_stop_probe;
    VisionHysteresisGuard vision_hysteresis;

    bool use_map_enabled = false, eff_use_cached_map = false, eff_auto_nav_to_coast = false;
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav::NavIdleGuard nav_idle_guard;

    IlluminantCache illum;
    detail::HudFootprintsClaimState fp_state{};
    double start_t = 0.0;
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind;
    double coastal_find_t0 = 0.0, coastal_nav_sum_s = 0.0;
    int coastal_nav_steps = 0;

    bool use_custom_stop = false;
    int eff_max_catches = 0;
    double eff_patrol_minutes = 0.0, deadline = 0.0;
    bool one_way = false, use_contour_2d = true;
    double base_contour_offset = 38.0, coast_track_offset = 38.0;
    petit::coastal::CoastalContourTracker coastal_tracker;
    bool logged_seg_source = false, coast_patrol_use_map_nav = false, auto_map_init_tried = false;
    bool startup_skipped_map_attach = false;

    double last_hb_t = 0.0, last_water_log_t = -1e9, last_call_check_t = -1e9, last_friend_popup_t = -1e9;
    double last_dlg_check_t = -1e9, last_bag_ocr_t = -1e9, last_pitch_t = 0.0, last_lost_scan_t = -1e9, last_raised_scan_t = -1e9;
    int low_raw_ocean_ticks = 0;

    const CoastalSegmenterAI* seg_ai = nullptr;
    const FishDetectorOnnx* fish_ai = nullptr;
    bool has_reticle_ai = false, has_any_onnx = false;
    std::string pier_tuning_src;
    PierBypassTuningConfig pier_tuning{};
    // 默认关闭 4 核双模并发（coastal_seg + fish_det），仅在调试配置显式开启时启用，避免浅滩/越界白跑 fish_det 与 Turbo 升压。
    bool enable_parallel_dual_model = false;
    ScopedCoastalAvoidProfile coastal_avoid_scope;

    fishing_core::PatrolSessionStats session_stats{};
    bool session_interrupted = false, network_fatal_triggered = false, visit_reset_used_since_catch = false;
    int eff_no_catch_s = 0;
    CoastalNoCatchTimer no_catch_timer;
    detail::NoCatchAlertTracker no_catch_alert;
    detail::FishSessionMetricGuard session_guard;

    OceanSide side = OceanSide::None, last_known_side = OceanSide::None;
    bool startup_joy_calibrated = false, startup_coast_checked = false, startup_rod_checked = false;
    bool startup_memo_checked = false, startup_fp_checked = false, lost_coast_stop_retry_used = false;
    double last_fp_poll_t = 0.0, last_rod_equip_t = -1e9, last_side_scan_t = -1e9, unknown_side_first_lost_t = -1e9;
    int rod_equip_fail_streak = 0, unknown_side_scan_fails = 0;
    std::optional<double> prev_ahead_x, smoothed_bearing_deg, prev_raw_bearing_deg, prev_raw_ocean_dist_px;
    double last_smart_slowdown_t = -1e9, last_pier_brake_t = -1e9, last_inland_uturn_t = -1e9;

    petit::coastal::CoastalCruiseYawController cruise_yaw_ctrl;
    petit::coastal::FalseLostSeaConfirmGate false_lost_gate;
    petit::coastal::TopDownPitchGuard pitch_guard;
    petit::coastal::CruiseFailGuard cruise_fail_guard;
    int consecutive_idle_reseat_fails = 0;
    PETIT_IF_DEBUG(double last_patrol_telemetry_log_t = -1e9;)
    petit::coastal::PureYawEdgePDController pure_yaw_pd;
    double last_pure_yaw_t = -1e9, last_steer_input = 0.0;
    bool last_step_had_fwd_scroll = false, progress_since_last_bg = false;
    int corner_slide_streak = 0, beach_guard_streak = 0, lost_coast_streak = 0, inland_grass_visit_streak = 0;
    int horizon_return_streak = 0;
    double horizon_return_cooldown_until = -1e9;
    double last_corner_slide_t = -1e9, contour_bump_boost_until = -1e9, glide_until = -1e9, last_real_ocean_t = -1e9;
    int boulder_streak = 0, boulder_miss_grace = 0, tidal_coral_dodge_streak = 0, pier_bypass_fail_streak = 0;
    double close_boulder_sec = 0.0, last_tidal_coral_dodge_t = -1e9, last_pier_bypass_fail_t = -1e9;
    double last_boulder_eval_t = 0.0, last_boulder_pressure_t = -1e9, last_orb_real_progress_t = -1e9;
    int shallow_reject_streak = 0, shallow_baseline_casts = 0, turn_in_place_ticks = 0, pivot_sign_flips = 0;
    int last_pivot_sign = 0, wall_stick_ticks = 0;
    double shallow_patrol_sec = 0.0, beach_guard_cooldown_until = -1e9, last_shallow_eval_t = 0.0;
    double turn_in_place_yaw_accum_dx = 0.0, last_pivot_t = -1e9;
    ContinuousSprintState sprint_state{};

    int pier_seen_ticks = 0, small_dock_hit_count = 0, pier_under_feet_streak = 0, coastal_fish_confirm_streak = 0;
    std::optional<Point> coastal_fish_confirm_pt;
    double small_dock_window_start_t = -1e9, pier_bypass_cooldown_until = -1e9, pier_post_uturn_grace_until = -1e9;
    double post_pier_return_until = -1e9;
    bool pier_cooldown_from_failure = false;
    detail::DockTrapFailureWindow dock_trap_failures;

    int stall_ticks = 0, joy_zero_shift_ticks = 0, post_reseat_fwd_count = 0, idle_joy_streak = 0;
    int idle_joy_reseat_streak = 0, bypass_stage = 0, quick_stall_streak = 0, short_turns = 0;
    bool joy_reseated_since_move = false, place_reseated_since_progress = false, unconfirmed_reseated = false;
    bool last_land_ok = false, prev_frame_refreshed_this_tick = false, prev_tick_walked = false, place_warned = false;
    double place_reseat_wall_t = -1e9, idle_joy_cooldown_until = -1e9, unconfirmed_walk_s = 0.0;
    double unconfirmed_post_reseat_s = 0.0, last_scene_motion = 99.0, last_land_shift = 99.0, last_land_mad = 99.0;
    double last_motion_t = 0.0, last_confirmed_fwd_progress_t = 0.0, last_turn_t = -1e9, walk_yaw_accum_dx = 0.0;
    double walk_time_s = 0.0, last_inland_nudge_walk_s = -1e9, last_stall_walk_s = -1e9, prev_tick_t = 0.0;
    double last_place_sample_walk = -1e9, stall_grace_until = 0.0;
    std::vector<PlaceHistorySample> place_history;
    std::vector<LowresSceneAnchor> lowres_anchors;
    int lowres_stall_streak = 0;
    double last_lowres_sample_t = -1e9;
    std::vector<BeachGuardEvent> beach_guard_history;
    Image prev_frame, last_tick_frame;
    NavMotionTracker nav_trk;
    std::optional<Point> exclude_xy;
    RouteRecastTracker route_recast;
    double last_map_nav_coast_t = -1e9, hud_missing_since = -1.0, hud_no_ocean_since = -1.0;
    double last_hud_net_check_t = -1e9, last_visit_reset_t = -1e9, last_stall_retract_t = -1e9, dbg_total_fish_s = 0.0;
    // 连续停帧检测（复用 FrameMotionGate 64x36 缩略图，零堆分配）：供 net_guard 在正常挂机零无条件 OCR 时捕获暗色停帧弹窗。
    FrameThumb64x36 net_freeze_prev_thumb_{};
    int frozen_frame_streak = 0;
    double frozen_frame_since_s = -1.0;
    double last_event_net_ocr_t = -1e9;
    // L1 帧间运动分割复用门控与经典 CV 鱼影初筛兜底计时器（仅直行稳态白名单授权，转向/脱困/抛竿立即失效）。
    FrameMotionGate seg_motion_gate;
    FrameMotionGate fish_cand_gate;
    CoastalSceneSegment cached_seg_scene_{};
    bool allow_next_seg_reuse_ = false;
    int map_nav_fail_streak = 0, dbg_fish_skipped_sector = 0, dbg_fish_skipped_lost = 0;
    int resupplies_done = 0;
    bool map_nav_disabled = false, map_nav_fatal = false, cruise_active = false;
    RouteMetrics::Span cruise_time;
    perception::FramePerception tick_fp{};
    std::uint64_t tick_fp_seq = 0u;
    // 上一稳态海钓帧原始分割结果，供双模并行 fish_det 复刻海面 ROI + 非水域抑制契约（转镜/折返/重置立即清空）。
    std::optional<CoastalSegResult> last_coastal_seg_raw;

    CoastalPatrolSession(TaskContext& ctx_in, const PatrolFishingConfig& cfg_in,
                         PatrolFishingResult& res_in, NetworkReconnectGuard& net_guard_in);

    // 共享小工具（消除多阶段重复分割/状态重置/巡航疾跑更新/断网处理）
    void invalidate_seg_reuse() noexcept {
        seg_motion_gate.invalidate();
        allow_next_seg_reuse_ = false;
    }
    CoastalSceneSegment seg_frame(const ImageView& fv, bool force_beach = false) const {
        return segment_patrol_frame(ctx, fv, seg_ai, cfg.use_onnx, force_beach);
    }
    void stop_cruise_timing(RouteResult outcome = RouteResult::Ok);
    bool observed_cruise(const std::function<bool()>& drive);
    void apply_locked_side(OceanSide new_side);
    void reset_after_turnaround_common(double now_s);
    void reset_stall_motion_counters(double now_s);
    // 视觉闭环海角滑出（3 处海角防卡死共用）：按 115px (~24°) 步进向陆转角，前方水墙清开或海面降至安全底线即停转，
    // 随后正前稳迈 1.05s（实步 >=0.40s 方算脱困成功，开启草/雪与低海防线），并向 P/PD 注入 2.0s 过墙防回弹迟滞。
    bool can_try_corner_slide(double now_s) noexcept {
        if ((now_s - last_corner_slide_t) > 35.0) {
            corner_slide_streak = 0;
        }
        return corner_slide_streak < 3;
    }
    bool execute_closed_loop_corner_slide(const char* log_prefix);
    void reset_after_pitch_relock(int pitch_passes, double grace_s = 0.0,
                                  bool clear_place = false, bool reset_joy = false);
    bool refresh_frame_sprint_state(CoastalTickState& ts, bool allow_tap, bool* out_tapped_sprint = nullptr);
    TickFlow drive_cruise_tick(CoastalTickState& ts, double walk_angle_cmd, double throttle_cmd,
                               const char* intent, bool allow_sprint_now, bool pier_blocks_sprint,
                               bool reset_false_lost = false, bool* out_sprint_fired = nullptr,
                               bool sprint_disabled_mode = false);
    // R127/R128: 平视扫海若锁到相反海侧，立即经海面分段回正 180° 保持原巡逻方向，杜绝隐蔽折返。
    void flip_back_to_side_180(OceanSide target_side, const char* log_prefix);
    fishing_core::PatrolNetAction apply_network_and_sync_pause(const NetworkRecoveryResult& nr);
    TickFlow apply_network_check_flow(const NetworkRecoveryResult& nr, bool reset_lost_streaks = true);
    bool apply_visit_reset_flow(const char* trigger_label, const char* recovery_failed_msg,
                                double pier_cooldown_s, TickFlow& out_flow);
    bool try_nav_recovery_tick(CoastalTickState& ts, bool target_missing,
                               bool out_of_zone_only, bool flush_yaw_first);
    void abort_with_error(const ImageView* latest_frame, const char* err_code,
                          const char* interrupt_reason, std::string msg,
                          bool try_stow_rod = true);
    void reset_after_coast_relock(OceanSide new_side, double grace_s = 0.0);

    // 恢复与控制子模块（coastal_recovery / coastal_dock_escape / coastal_turnaround）
    void record_map_nav_outcome(MapCoastNavOutcome outcome);
    MapCoastNavOutcome run_map_nav_to_coast(const char* reason_msg, bool ignore_cooldown = false);
    void safe_stow_rod_for_abort(const ImageView* latest_frame = nullptr);
    CoastalVisitResetOutcome try_coastal_visit_reset(const char* trigger_label, bool reset_no_catch_after = false);
    NoCatchCheckOutcome check_no_catch_timeout(const ImageView* latest_frame = nullptr);
    coastal::LargeDockEscapeStatus try_escape_large_harbor_dock(bool startup_land_veto, bool require_dock_confirm);
    bool try_lost_coast_backoff_rescan(bool startup_land_veto = false);
    int try_escape_trapped_on_dock();
    bool do_turn_around(bool force_inland_180 = false);
    void sync_sprint_rearm_on_stick_drop();
    void update_continuous_sprint(const ImageView& frame, bool allow_sprint_now, bool pier_early_warning_now,
                                  bool& out_vis_spr, bool& out_fired);

    // 主循环各阶段（coastal_*_step）
    TickFlow run_tick_preamble(CoastalTickState& ts);
    TickFlow run_startup_and_side_lock(CoastalTickState& ts);
    TickFlow run_fish_step(CoastalTickState& ts);
    TickFlow run_obstacle_step(CoastalTickState& ts);
    TickFlow run_contour_and_lost_step(CoastalTickState& ts);
    TickFlow handle_lost_coast_escape(CoastalTickState& ts);
    TickFlow run_steer_step(CoastalTickState& ts);
    TickFlow run_contour_pivot_step(CoastalTickState& ts, const ContourSteerPrecomp& p);
    TickFlow run_contour_cruise_step(CoastalTickState& ts, const ContourSteerPrecomp& p);
    TickFlow run_legacy_1d_and_fallback_drive(CoastalTickState& ts);
    TickFlow run_stall_step(CoastalTickState& ts);
    TickFlow detect_stall_and_self_heal(CoastalTickState& ts, bool& out_trigger_stall);
    TickFlow recover_from_stall(CoastalTickState& ts);
    void run();
};

} // namespace petit::patrol_internal
