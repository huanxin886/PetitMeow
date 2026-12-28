#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/async_catch_settler.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/pond.hpp"
#include "petit/runtime_file_utils.hpp"

namespace petit::patrol_internal {
namespace {

// 仅当调试配置显式设置 enable_parallel_dual_model=true 时才允许海岸巡逻走 4 核双模并发；默认强制关闭改走串行门控。
bool resolve_explicit_coastal_parallel_flag(const PierBypassTuningConfig& pier_cfg) {
    bool enabled = false;
    auto read_obj = [&](const JsonValue& obj) {
        if (!obj.is_object()) return;
        const JsonValue* root = &obj;
        if (const auto* nested = obj.find("pier_tuning"); nested && nested->is_object()) {
            root = nested;
        }
        if (const auto* v = root->find("enable_parallel_dual_model"); v && v->is_bool()) {
            enabled = v->as_bool();
        }
    };
    if (!pier_cfg.tuning_file.empty()) {
        std::string text;
        if (common::read_bounded_file(pier_cfg.tuning_file, 256u * 1024u, text) && !text.empty()) {
            if (auto parsed = parse_json(text); parsed.ok()) {
                read_obj(parsed.value);
            }
        }
    }
    if (pier_cfg.has_inline_override && !pier_cfg.inline_override_json.empty()) {
        if (auto parsed = parse_json(pier_cfg.inline_override_json); parsed.ok()) {
            read_obj(parsed.value);
        }
    }
    return enabled;
}

petit::coastal::PatrolTrackerConfig make_coastal_tracker_cfg(bool use_contour_2d, double coast_track_offset) {
    petit::coastal::PatrolTrackerConfig tracker_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    tracker_cfg.use_contour_2d = use_contour_2d;
    tracker_cfg.desired_offset_px_720 = coast_track_offset;
    tracker_cfg.legacy_offset_px_720 = coast_track_offset;
    tracker_cfg.tight_shore_offset_px_720 = coast_track_offset;
    return tracker_cfg;
}

petit::coastal::CoastalCruiseYawConfig make_cruise_yaw_cfg() {
    petit::coastal::CoastalCruiseYawConfig c{};
    c.collider_slide_mode = true;
    c.slide_target_dist_px = 36.0;
    c.slide_grazing_max_rad = 0.14;
    c.slide_inland_relief_max_rad = 0.14;
    c.slide_corridor_relief_thr = 0.40;
    c.ocean_ratio_min_target = 0.36;
    c.ocean_ratio_max_target = 0.50;
    c.ocean_ratio_low_gain = 165.0;
    c.ocean_ratio_low_max_deg = 38.0;
    c.ocean_ratio_high_gain = 42.0;
    c.ocean_ratio_high_max_deg = 10.0;
    c.ocean_guard_low_ratio = 0.28;
    c.ocean_guard_hard_inland_px = 0.0;
    c.ocean_guard_soft_inland_px = 14.0;
    c.dist_yaw_gain = 0.19;
    c.dist_yaw_max_deg = 22.0;
    c.preview_ff_gain = 0.24;
    c.preview_ff_max_deg = 16.0;
    c.corridor_water_threshold = 0.38;
    c.corridor_inland_gain = 34.0;
    c.corridor_inland_max_deg = 12.0;
    c.kp_cruise_px_per_deg = 1.28;
    c.kp_curve_px_per_deg = 1.60;
    c.kp_converge_px_per_deg = 0.95;
    c.max_step_px = 44.0;
    c.max_step_urgent_px = 64.0;
    c.max_delta_px = 22.0;
    c.max_delta_urgent_px = 32.0;
    return c;
}

} // namespace

CoastalPatrolSession::CoastalPatrolSession(TaskContext& ctx_in,
                                           const PatrolFishingConfig& cfg_in,
                                           PatrolFishingResult& res_in,
                                           NetworkReconnectGuard& net_guard_in)
    : ctx(ctx_in),
      cfg(cfg_in),
      res(res_in),
      net_guard(net_guard_in),
      route_metrics(ctx_in, "PetitCoastalFishing"),
      shot_throttle(RuntimeShotThrottle::kDefaultWindowS),
      stick(*ctx_in.touch, *ctx_in.mapper, *ctx_in.clock),
      stick_stop_probe(stick, ctx_in),
      use_map_enabled(cfg_in.effective_use_map()),
      eff_use_cached_map(cfg_in.effective_use_cached_map()),
      eff_auto_nav_to_coast(cfg_in.effective_auto_nav_to_coast()),
      nav_idle_guard{&nav},
      illum(IlluminantCache::kDefaultRefreshIntervalS),
      start_t(ctx_in.clock->now_s()),
      funnel_bind(&funnel, "coastal"),
      coastal_find_t0(start_t),
      use_custom_stop(cfg_in.custom_stop),
      eff_max_catches(cfg_in.effective_max_catches()),
      eff_patrol_minutes(fishing_core::resolve_patrol_effective_minutes(cfg_in)),
      deadline(start_t + std::max(1.0, eff_patrol_minutes * 60.0)),
      one_way(cfg_in.patrol_mode == "one_way"),
      use_contour_2d(cfg_in.shore_mode != "legacy_1d"),
      base_contour_offset(
          (cfg_in.contour_offset_px_720 <= 55.0) ? 38.0 : std::clamp(cfg_in.contour_offset_px_720, 38.0, 220.0)),
      coast_track_offset(
          use_contour_2d ? base_contour_offset : std::min(std::clamp(cfg_in.offset_px_720, 38.0, 220.0), 95.0)),
      coastal_tracker(make_coastal_tracker_cfg(use_contour_2d, coast_track_offset)),
      last_hb_t(start_t),
      last_pitch_t(start_t),
      seg_ai((cfg_in.use_onnx && ctx_in.coastal_ai != nullptr && ctx_in.coastal_ai->segmenter.ready())
                 ? &ctx_in.coastal_ai->segmenter
                 : nullptr),
      fish_ai((cfg_in.use_onnx && ctx_in.coastal_ai != nullptr && ctx_in.coastal_ai->fish.ready())
                  ? &ctx_in.coastal_ai->fish
                  : nullptr),
      has_reticle_ai(cfg_in.use_onnx && ctx_in.coastal_ai != nullptr && ctx_in.coastal_ai->reticle.ready()),
      has_any_onnx(seg_ai != nullptr || fish_ai != nullptr || has_reticle_ai),
      pier_tuning(resolve_effective_pier_tuning(cfg_in.pier_tuning, &pier_tuning_src, ctx_in.resolver)),
      enable_parallel_dual_model(resolve_explicit_coastal_parallel_flag(pier_tuning)),
      coastal_avoid_scope(ctx_in.resolver),
      session_stats{"coastal_fishing", "coastal", {}, start_t, 0, 0, 0},
      eff_no_catch_s(cfg_in.effective_no_catch_stop_seconds()),
      no_catch_alert("coastal_fishing", "coastal"),
      session_guard(ctx_in, "coastal_fishing", "coastal", start_t,
                    [this]() { return fishing_core::make_patrol_session_end_metric(res, session_stats); }),
      last_fp_poll_t(start_t),
      cruise_yaw_ctrl(make_cruise_yaw_cfg()),
      last_boulder_eval_t(start_t),
      shallow_baseline_casts(res_in.casts_attempted),
      last_shallow_eval_t(start_t),
      last_motion_t(start_t),
      last_confirmed_fwd_progress_t(start_t),
      prev_tick_t(start_t),
      stall_grace_until(start_t),
      map_nav_disabled(!use_map_enabled) {
    vision_hysteresis.reset(start_t);
    if (pier_tuning.pure_yaw_steer_enabled && use_contour_2d) {
        // 对齐 pure_yaw 贴海轨（36px 偏移 + 135px 前瞻），使 coastal_contour_step 直接命中 s3_dec.plan_2d 零重复 EDT。
        auto tcfg = coastal_tracker.config();
        tcfg.desired_offset_px_720 = 36.0;
        tcfg.legacy_offset_px_720 = 36.0;
        tcfg.tight_shore_offset_px_720 = 36.0;
        tcfg.lookahead_px_720 = 135.0;
        coastal_tracker.set_config(tcfg);
    }
    nav::apply_checkpoint_density(nav::parse_map_checkpoint_density(cfg.map_checkpoint_density), nav_opt);
    nav_opt.use_cached_map = eff_use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.auto_jump_on_prompt = cfg.auto_jump;
    nav_opt.unstuck.enable_visit_unstuck = cfg.enable_visit_unstuck;
    nav_opt.unstuck.visit_star_code = cfg.visit_star_code;
    // 开局先锁定俯视角（5 遍稳定压至顶俯视），随后若非强制 map_patrol 且单帧 ONNX 探针已明确置身开阔海岸，
    // 直接跳过 27s 手机大地图缩放挂载直入纯视觉极速巡海；若位于码头/内陆或未就绪 ONNX，仍完整挂载大地图保底。
    (void)lock_top_down_pitch(ctx, stick, 5);
    startup_skipped_map_attach = false;
    if (use_map_enabled && cfg.nav_mode != "map_patrol" && ctx.frames != nullptr && seg_ai != nullptr &&
        !ctx.should_stop()) {
        if (auto pcap = ctx.frames->capture(); pcap.ok() && !pcap.value.empty()) {
            const CoastalSceneSegment pscene = seg_frame(pcap.value.view());
            const PierObstacleState ppier = analyze_pier_obstacle(pscene.pier_mask_small.view());
            const bool land_conflict =
                startup_onnx_coast_conflicts_with_land(pcap.value.view(), pscene, ctx.mapper);
            if (is_startup_already_open_coast(pscene, ppier, land_conflict)) {
                startup_skipped_map_attach = true;
                detail::emit_info(ctx, "开局视觉探针已确认置身开阔海岸，跳过手机大地图挂载直入纯视觉极速巡海");
            }
        }
    }
    // 纯海岸视觉模式（use_map=false）或已置身开阔海岸时严禁开图，保证零 27s 开局白耗。
    if (use_map_enabled && !startup_skipped_map_attach) {
        (void)nav.try_attach(ctx, "coastal_fishing", nav_opt);
    }
    nav.set_auto_jump_on_prompt(cfg.auto_jump);
    // 重新读取锁俯视后的起始时刻，与原 run_coastal_fishing 计时口径保持一致。
    start_t = ctx.clock->now_s();
    fp_state.configure_scheduler(cfg.footprints_schedule, start_t);
    coastal_find_t0 = start_t;
    deadline = start_t + std::max(1.0, eff_patrol_minutes * 60.0);
    coast_patrol_use_map_nav = use_map_enabled && nav.active();
    last_hb_t = start_t;
    last_pitch_t = start_t;
    last_fp_poll_t = start_t;
    last_boulder_eval_t = start_t;
    last_shallow_eval_t = start_t;
    last_motion_t = start_t;
    last_confirmed_fwd_progress_t = start_t;
    prev_tick_t = start_t;
    stall_grace_until = start_t;
    session_stats.session_start_s = start_t;
    session_stats.session_id = session_guard.session_id();
    {
        detail::FishSessionStrategyMeta strategy_meta{};
        strategy_meta.target_quality = cfg.target_quality;
        strategy_meta.cast_strategy = detail::cast_strategy_wire_name(cfg.cast_strategy);
        session_guard.set_strategy_meta(std::move(strategy_meta));
    }
    no_catch_timer.start(start_t, static_cast<double>(eff_no_catch_s));
    if (!cfg.patrol_only) {
        no_catch_alert.start(start_t, route_metrics.paused_s());
    }
    nav_trk.init(nav, start_t);

    detail::emit_info(
        ctx, "木码头热更新参数已加载（来源=" + pier_tuning_src +
                 "）：tex=" + std::string(pier_tuning.texture_filter_enabled ? "1" : "0") +
                 "(thr=" + std::to_string(pier_tuning.texture_grad_thr) +
                 ",minRatio=" +
                 std::to_string(static_cast<int>(std::lround(pier_tuning.texture_min_grad_ratio * 100.0))) +
                 "%,minArea=" + std::to_string(pier_tuning.texture_min_comp_area_720) +
                 ")，门限(ahead=" + std::to_string(pier_tuning.ahead_min_px / 1000) +
                 "k,total=" + std::to_string(pier_tuning.total_min_px / 1000) +
                 "k,feet=" + std::to_string(pier_tuning.eff_feet_min_px / 1000) +
                 "k)，绕行(p1=" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase1_deadline_s))) +
                 "s/" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase1_wide_deadline_s))) +
                 "s,p2=" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase2_deadline_s))) +
                 "s/" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase2_wide_deadline_s))) + "s)");

    const std::string dur_note =
        ((use_custom_stop && cfg.custom_max_duration_minutes <= 0.0) ||
         (!use_custom_stop && cfg.patrol_minutes <= 0.0))
            ? std::string("不限")
            : (std::to_string(static_cast<int>(std::lround(eff_patrol_minutes))) + "分钟");
    detail::emit_info(ctx, (cfg.patrol_only ? std::string("开始海岸纯巡逻测试（不钓鱼）：模式=")
                                            : std::string("开始海岸巡海钓鱼：模式=")) +
                               std::string(one_way ? "单程" : "往返") +
                               "，岸线=" + std::string(use_contour_2d ? "2D等高线" : "1D扫描线") +
                               "，时长=" + dur_note +
                               "，目标=" + (cfg.patrol_only
                                                ? std::string("纯巡逻")
                                                : (eff_max_catches > 0 ? (std::to_string(eff_max_catches) + "条")
                                                                       : std::string("不限"))) +
                               "，地图=" + std::string(use_map_enabled ? "开" : "关(纯海岸视觉)") +
                               "，ONNX=" + std::string(has_any_onnx ? "就绪" : "纯视觉") +
                               (has_any_onnx
                                    ? ("(seg=" + std::string(seg_ai ? "1" : "0") +
                                       ",fish=" + std::string(fish_ai ? "1" : "0") +
                                       ",reticle=" + std::string(has_reticle_ai ? "1" : "0") + ")")
                                    : std::string()) +
                               " + 跑步=" +
                               std::string(cfg.effective_sprint_mode() == PatrolSprintMode::Smart
                                               ? "智能疾跑"
                                               : (cfg.effective_sprint_mode() == PatrolSprintMode::Always
                                                      ? "持续疾跑"
                                                      : "不疾跑")) +
                               (cfg.effective_auto_claim_footprints()
                                    ? (" + 自动领足迹=" + fp_state.scheduler.describe_policy_cn())
                                    : " + 自动领足迹=关") +
                               (cfg.effective_no_catch_stop_seconds() > 0
                                    ? (" + 无鱼获停止=" + std::to_string(cfg.no_catch_stop_minutes) + "min")
                                    : std::string()));
}

void CoastalPatrolSession::reset_after_pitch_relock(int pitch_passes,
                                                    double grace_s,
                                                    bool clear_place,
                                                    bool reset_joy) {
    (void)lock_top_down_pitch(ctx, stick, pitch_passes);
    last_pitch_t = ctx.clock->now_s();
    if (reset_joy) {
        joy_zero_shift_ticks = 0;
        joy_reseated_since_move = false;
    }
    prev_frame = {};
    last_coastal_seg_raw.reset();
    invalidate_seg_reuse();
    fish_cand_gate.reset_full_detect_timer();
    if (clear_place) place_history.clear();
    if (grace_s > 0.0) stall_grace_until = last_pitch_t + grace_s;
    if (nav.active()) nav_trk.reset(last_pitch_t);
}

TickFlow CoastalPatrolSession::drive_cruise_tick(CoastalTickState& ts,
                                                 double walk_angle_cmd,
                                                 double throttle_cmd,
                                                 const char* intent,
                                                 bool allow_sprint_now,
                                                 bool pier_blocks_sprint,
                                                 bool reset_false_lost,
                                                 bool* out_sprint_fired,
                                                 bool sprint_disabled_mode) {
    CruiseControlOptions cruise_opts{};
    cruise_opts.enforce_outer_ring = true;
    const bool eff_sprint = !sprint_disabled_mode && cfg.effective_continuous_sprint();
    cruise_opts.min_outer_ratio =
        eff_sprint ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
    cruise_opts.sprint_requested =
        eff_sprint && sprint_state.last_visual_sprinting && !pier_blocks_sprint;
    stick.set_motion_intent(intent);
    if (observed_cruise([&]() { return stick.drive_cruise(walk_angle_cmd, throttle_cmd, cruise_opts); })) {
        (void)cruise_fail_guard.note(true);
        if (reset_false_lost) false_lost_gate.reset();
        ts.commanded_walk = true;
        ts.walk_angle = walk_angle_cmd;
        ts.walk_mag = throttle_cmd;
        (void)refresh_frame_sprint_state(ts, allow_sprint_now, out_sprint_fired);
    } else {
        if (cruise_fail_guard.note(false)) {
            detail::emit_warn(ctx, "连续 5 拍左摇杆触控注入失败（touch_inject_failed），安全停止巡海防止静默假活");
            res.ok = false;
            res.message = "touch_inject_failed";
            return TickFlow::BreakLoop;
        }
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(cruise_fail_guard.cfg.retry_wait_s);
        }
    }
    return TickFlow::NextStep;
}

void CoastalPatrolSession::flip_back_to_side_180(OceanSide target_side, const char* log_prefix) {
    if (target_side == OceanSide::None || side == OceanSide::None || side == target_side || ctx.should_stop()) {
        return;
    }
    const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
    const double half_px = std::clamp(180.0 / std::max(0.10, eff_dpp), 620.0, 960.0);
    const double flip_sign = (side == OceanSide::Left) ? -1.0 : 1.0;
    constexpr int kFlipSegs = 4;
    for (int fi = 0; fi < kFlipSegs && !ctx.should_stop(); ++fi) {
        const double seg_dx = flip_sign * (half_px / static_cast<double>(kFlipSegs));
        if (stick.drag_camera(seg_dx, 0.0, 4, 0.015, false)) {
            nav::record_cam_drag_yaw(nav, seg_dx);
        }
        ctx.clock->sleep_s(0.05);
    }
    if (ctx.should_stop()) {
        return;
    }
    side = target_side;
    last_known_side = target_side;
    invalidate_seg_reuse();
    fish_cand_gate.reset_full_detect_timer();
    detail::emit_info(ctx, std::string(log_prefix) + coastal_side_cn(side));
}

bool CoastalPatrolSession::try_nav_recovery_tick(CoastalTickState& ts,
                                                 bool target_missing,
                                                 bool out_of_zone_only,
                                                 bool flush_yaw_first) {
    ts.did_nav_recovery = true;
    if (flush_yaw_first) nav_trk.flush_yaw();
    bool arrived = false;
    if (nav::try_nav_shore_recovery(ctx, stick, nav, ts.frame, nav_trk.prev_frame, "coastal_fishing",
                                    nav.is_stalled(), target_missing, out_of_zone_only,
                                    nav_trk.recovery_stalls, arrived)) {
        if (arrived) {
            lost_coast_streak = 0;
            bypass_stage = 0;
            stall_ticks = 0;
            glide_until = -1e9;
        }
        prev_frame = {};
        nav_trk.reset(ctx.clock->now_s());
        return true;
    }
    return false;
}

void CoastalPatrolSession::sync_sprint_rearm_on_stick_drop() {
    if (!cfg.effective_continuous_sprint()) {
        sprint_state.needs_rearm = false;
        sprint_state.last_visual_sprinting = false;
        sprint_state.fired_in_current_hold = false;
        stick.set_sprinting_state(false);
        return;
    }
    const bool outer_held = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
    const std::uint64_t cur_gen = stick.move_hold_generation();
    if (!outer_held) {
        sprint_state.needs_rearm = true;
        sprint_state.last_visual_sprinting = false;
        sprint_state.fired_in_current_hold = false;
        sprint_state.same_gen_dark_taps = 0;
        stick.set_sprinting_state(false);
    } else if (cur_gen != sprint_state.last_hold_gen) {
        sprint_state.last_hold_gen = cur_gen;
        sprint_state.needs_rearm = true;
        sprint_state.fired_in_current_hold = false;
        sprint_state.same_gen_dark_taps = 0;
    }
}

void CoastalPatrolSession::update_continuous_sprint(const ImageView& frame,
                                                    bool allow_sprint_now,
                                                    bool pier_early_warning_now,
                                                    bool& out_vis_spr,
                                                    bool& out_fired) {
    out_vis_spr = false;
    out_fired = false;
    sync_sprint_rearm_on_stick_drop();
    if (!cfg.effective_continuous_sprint() || !stick.is_move_outer_ring_held(kSprintMinOuterRatio)) {
        return;
    }
    const std::uint64_t cur_gen = stick.move_hold_generation();
    if (!stick.is_multitouch()) {
        stick.set_sprinting_state(false);
        return;
    }

    SprintHoldConfig sprint_cfg{};
    sprint_cfg.mode = SprintControlMode::VisualTap;
    sprint_cfg.full_hold_settle_s = kSprintFullHoldSettleS;
    sprint_cfg.tap_debounce_s = kSprintTapDebounceS;
    sprint_cfg.tap_hold_s = 0.055;
    sprint_cfg.max_dark_taps_per_gen = kSprintMaxDarkTapsPerGen;
    sprint_cfg.resume_move_on_tap = true;

    const bool visual_sprinting = detect_is_sprinting(frame, *ctx.mapper);
    out_vis_spr = visual_sprinting;
    if (visual_sprinting) {
        // 已检测到黄色光波：交由 VirtualJoystick::maintain_sprint_hold 同步视觉疾跑态，绝不再点击 sprint_button 防止双击误关。
        (void)stick.maintain_sprint_hold(true, true, sprint_cfg);
        sprint_state.needs_rearm = false;
        sprint_state.last_visual_sprinting = true;
        sprint_state.fired_in_current_hold = false;
        sprint_state.same_gen_dark_taps = 0;
        sprint_state.consecutive_blind_reseats = 0;
        sprint_state.blind_reseat_cooldown_until = -1e9;
        return;
    }

    if (sprint_state.last_visual_sprinting) {
        // 黄色光波由亮转灭（如碰障停步或游戏退出疾跑），立即标记待重开。
        sprint_state.needs_rearm = true;
    }
    sprint_state.last_visual_sprinting = false;

    // 临桥早警期间严禁触发 blind_tap_recover 重按或补点疾跑，杜绝高速直冲木码头坡道。
    if (pier_early_warning_now) {
        (void)stick.maintain_sprint_hold(false, false, sprint_cfg);
        return;
    }

    const double sprint_now = ctx.clock->now_s();
    const double full_since = stick.move_full_outer_since_s();
    const double full_hold_s = (full_since >= 0.0) ? std::max(0.0, sprint_now - full_since) : 0.0;
    const double since_last_tap =
        (sprint_now >= sprint_state.last_tap_s) ? (sprint_now - sprint_state.last_tap_s) : kSprintTapDebounceS;
    if (!allow_sprint_now || full_hold_s < kSprintFullHoldSettleS) {
        stick.set_sprinting_state(false);
        return;
    }

    if (since_last_tap >= kSprintTapDebounceS && sprint_state.same_gen_dark_taps >= kSprintMaxDarkTapsPerGen) {
        // 同一持杆代次连续点按疾跑 >=4 次仍未见黄光：立即停止继续盲点；
        // 若同时已连续 >=2.0s 未观测到有效前向位移，则高度怀疑游戏侧左摇杆已断触丢失，
        // 主动抬起镜头指与左摇杆（VirtualJoystick::release_move 严格先抬 contact=0 再放 contact=2）并校准重按外圈自愈。
        const double no_fwd_s = std::max(0.0, sprint_now - last_confirmed_fwd_progress_t);
        if (no_fwd_s >= 2.0 && sprint_now >= sprint_state.blind_reseat_cooldown_until) {
            detail::emit_warn(ctx, "同代次连续 " + std::to_string(sprint_state.same_gen_dark_taps) +
                                       " 次点按疾跑仍未亮黄光（gen=" + std::to_string(cur_gen) +
                                       "），停止盲点并主动松杆校准重按左摇杆自愈……");
            const double resume_angle = stick.current_angle_rad();
            stick.release_camera(TouchReleaseReason::Interact);
            stick.release_move(TouchReleaseReason::Interact);
            Image blind_reseat_frame;
            if (ctx.frames && !ctx.should_stop()) {
                if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                    (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                    (void)stick.calibrate_from_frame(rc.value.view());
                    blind_reseat_frame = std::move(rc.value);
                }
            }
            if (!ctx.should_stop()) {
                (void)stick.reseat(resume_angle, 1.0, 0.04);
            }
            stick.reset_sprint_tracking();
            // 02-03: 保存盲点重按后的新鲜基线帧并置本拍跳过标记，防止循环末被旧 cap 覆写或同拍穿入停滞判断。
            prev_frame = blind_reseat_frame.empty() ? Image{} : std::move(blind_reseat_frame);
            last_motion_t = ctx.clock->now_s();
            walk_yaw_accum_dx = 0.0;
            prev_frame_refreshed_this_tick = true;
            sprint_state.last_hold_gen = stick.move_hold_generation();
            sprint_state.same_gen_dark_taps = 0;
            sprint_state.needs_rearm = true;
            sprint_state.fired_in_current_hold = false;
            sprint_state.last_tap_s = ctx.clock->now_s();
            last_confirmed_fwd_progress_t = sprint_state.last_tap_s;
            unconfirmed_walk_s = 0.0;
            unconfirmed_post_reseat_s = 0.0;
            unconfirmed_reseated = false;
            idle_joy_streak = 0;
            ++sprint_state.consecutive_blind_reseats;
            if (sprint_state.consecutive_blind_reseats >= kSprintMaxConsecutiveBlindReseats) {
                sprint_state.blind_reseat_cooldown_until =
                    ctx.clock->now_s() + kSprintBlindReseatCooldownS;
                sprint_state.consecutive_blind_reseats = 0;
            }
            PETIT_DBG_LOG(ctx, "[SPRINT] blind_tap_recover old_gen=" + std::to_string(cur_gen) +
                                   " new_gen=" + std::to_string(sprint_state.last_hold_gen) +
                                   " hold_ms=" +
                                   std::to_string(static_cast<int>(std::lround(full_hold_s * 1000.0))));
            return;
        }
        // 角色正在正常前向移动，说明左摇杆并未断触，只是此前补点被弯道/碰撞吞掉；
        // 静默冷却满 1.4s 后解除本次同代次盲点锁，允许重新点按疾跑，避免整段长巡航一直慢走。
        if (since_last_tap < 1.4) {
            stick.set_sprinting_state(false);
            return;
        }
        sprint_state.same_gen_dark_taps = 0;
        stick.reset_sprint_tracking();
    }

    // 点按防抖、同代次暗点计数与副触点（contact 2）点击统一委托 VirtualJoystick::maintain_sprint_hold(VisualTap)。
    [[maybe_unused]] const bool rearm_before_tap = sprint_state.needs_rearm;
    if (stick.maintain_sprint_hold(true, false, sprint_cfg)) {
        const double tapped_now = ctx.clock->now_s();
        sprint_state.last_tap_s = tapped_now;
        sprint_state.last_sprint_tap_s = tapped_now;
        sprint_state.fired_in_current_hold = true;
        ++sprint_state.tap_count;
        ++sprint_state.same_gen_dark_taps;
        out_fired = true;
        PETIT_DBG_LOG(ctx, "[SPRINT] cfg_spr=1 vis_spr=0 rearm=" +
                               std::to_string(rearm_before_tap ? 1 : 0) +
                               " fired=1 hold_ms=" +
                               std::to_string(static_cast<int>(std::lround(full_hold_s * 1000.0))) +
                               " gen=" + std::to_string(cur_gen) +
                               " dark_taps=" + std::to_string(sprint_state.same_gen_dark_taps) +
                               " taps=" + std::to_string(sprint_state.tap_count));
    }
}

TickFlow CoastalPatrolSession::run_tick_preamble(CoastalTickState& ts) {
    if (map_nav_fatal) return TickFlow::BreakLoop;
    // 纯巡逻模式下绝不按渔获条数或无渔获计时提前终止，只遵循巡逻时长与手动停止。
    if (!cfg.patrol_only && eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
        res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
        detail::emit_info(ctx, "已满足停止条件（" + res.message + "），海岸巡海钓鱼安全收尾");
        return TickFlow::BreakLoop;
    }
    const ImageView last_nc_view = last_tick_frame.empty() ? ImageView{} : last_tick_frame.view();
    if (!cfg.patrol_only) {
        no_catch_alert.sync_paused_total(route_metrics.paused_s());
        no_catch_alert.tick(ctx, ctx.clock->now_s());
    }
    if (const auto nc_rc = check_no_catch_timeout(last_tick_frame.empty() ? nullptr : &last_nc_view);
        nc_rc == NoCatchCheckOutcome::StopGoal || nc_rc == NoCatchCheckOutcome::StopAbort) {
        return TickFlow::BreakLoop;
    } else if (nc_rc == NoCatchCheckOutcome::Recovered) {
        return TickFlow::ContinueTick;
    }

    auto cap = ctx.frames->capture();
    if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; return TickFlow::BreakLoop; }
    ts.frame = std::move(cap.value);
    ts.fv = ts.frame.view();
    // 绑定单帧共享缓存：同帧 coastal_seg 与 beach_seg 复用降采样结果，离拍自动 detach_frame 严防跨拍悬空。
    tick_fp.reset_for_frame(ts.fv, ++tick_fp_seq);
    ts.fp_scope.emplace(tick_fp, /*detach_on_exit=*/true);
    const ImageView fv = ts.fv;
    ts.now = ctx.clock->now_s();
    const double now = ts.now;
    ts.frame_age_s = std::max(0.0, now - prev_tick_t);
    const double frame_age_s = ts.frame_age_s;
    stick.set_frame_age_ms(frame_age_s * 1000.0);
    ts.walked_prev_tick = prev_tick_walked;
    if (ts.walked_prev_tick) {
        walk_time_s += std::clamp(now - prev_tick_t, 0.0, 1.0);
    }
    prev_tick_t = now;
    prev_tick_walked = false;
    prev_frame_refreshed_this_tick = false;
    sync_sprint_rearm_on_stick_drop();
    // Leaving map-guided steering must not freeze the minimap. Passive
    // odometry never opens the map or changes the visual steering policy.
    ts.track_pose = coast_patrol_use_map_nav || nav.has_map_anchor();
    const bool track_pose = ts.track_pose;
    if (track_pose) nav_trk.begin_tick(ts.frame, now, !coast_patrol_use_map_nav);
    if (!startup_joy_calibrated) {
        startup_joy_calibrated = true;
        (void)stick.calibrate_from_frame(fv);
    }

    if (dismiss_photo_mode_if_open(ctx, fv, &stick)) {
        detail::emit_warn(ctx, "检测到误触进入拍照模式，已自动点击右上角退出返回巡海");
        reset_after_pitch_relock(3, 1.5, /*clear_place=*/true, /*reset_joy=*/true);
        return TickFlow::ContinueTick;
    }

    // 提取单帧 64x36 灰度缩略图（<0.02ms、零堆分配），供停帧弹窗监测与直行稳态分割复用共享。
    ts.thumb = FrameMotionGate::extract_thumb_64x36(fv);
    const FrameMotionSample freeze_motion = FrameMotionGate::compare_thumbs(net_freeze_prev_thumb_, ts.thumb);
    net_freeze_prev_thumb_ = ts.thumb;
    const double tick_freeze_mad = freeze_motion.valid ? freeze_motion.mad : 255.0;
    if (tick_freeze_mad < 0.8) {
        if (frozen_frame_since_s < 0.0) frozen_frame_since_s = now;
        ++frozen_frame_streak;
    } else {
        frozen_frame_streak = 0;
        frozen_frame_since_s = -1.0;
    }

    if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5) && !stick.is_multitouch()) {
        stick.release_move();
    }
    // 正常挂机巡海期取消每 8s 无条件 OCR：
    // 平时每 2s 仅运行零 OCR 弹窗视觉线索预检；仅在 HUD 失常或连续停帧（>=3 帧且 >=2.5s）时以 4s 独立冷却触发 OCR 核验。
    const bool frozen_frame_trigger =
        (frozen_frame_streak >= 3) && (frozen_frame_since_s >= 0.0) &&
        ((now - frozen_frame_since_s) >= 2.5);
    const bool hud_lost_trigger =
        (hud_missing_since >= 0.0) && ((now - hud_missing_since) >= 2.5);
    if ((frozen_frame_trigger || hud_lost_trigger) && (now - last_event_net_ocr_t) >= 4.0) {
        last_event_net_ocr_t = now;
        if (const TickFlow net_flow = apply_network_check_flow(
                net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false));
            net_flow != TickFlow::NextStep) {
            return net_flow;
        }
        // 非断线但停帧/失 HUD 时顺手复查一次月卡/季卡每日福利与获得物品弹窗，避免卡满 5 分钟无鱼获停机。
        if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
            no_catch_timer.deduct(std::clamp(ctx.clock->now_s() - now, 0.0, 20.0));
            hud_missing_since = -1.0;
            hud_no_ocean_since = -1.0;
            stick.release_move();
            reset_after_pitch_relock(4);
            return TickFlow::ContinueTick;
        }
    } else if (const TickFlow net_flow = apply_network_check_flow(net_guard.check_throttled(
            ctx, fv, &stick, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/0.0));
        net_flow != TickFlow::NextStep) {
        return net_flow;
    }
    if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
        stick.release_move();
        reset_after_pitch_relock(4);
        return TickFlow::ContinueTick;
    }
    if ((now - last_dlg_check_t) >= 3.0) {
        last_dlg_check_t = now;
        const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
        if (rec.was_blocked) {
            no_catch_timer.deduct(std::clamp(ctx.clock->now_s() - now, 0.0, 20.0));
            hud_missing_since = -1.0;
            hud_no_ocean_since = -1.0;
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            nav_trk.reset(last_pitch_t);
            return TickFlow::ContinueTick;
        }
    }
    // 俯视角净抬升保护：若有轻抬头遗留净抬升且稳态巡航满 18s（且未按住右手镜头），自动补压回俯视；
    // 常规巡海周期补压放宽至 60s 空闲间隙（兜底 90s），消除巡航期无谓压镜卡顿并保持连续疾跑不断触。
    const double guard_press_px = pitch_guard.poll_periodic_relock_px(
        now, stick.is_camera_held(), side != OceanSide::None && lost_coast_streak == 0);
    if (guard_press_px > 0.5) {
        (void)stick.drag_camera(0.0, guard_press_px, 4, 0.014, /*resume_move=*/true);
        last_pitch_t = ctx.clock->now_s();
    } else if ((((now - last_pitch_t) >= 60.0) && !stick.is_camera_held()) ||
               ((now - last_pitch_t) >= 90.0)) {
        (void)stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true);
        last_pitch_t = now;
        pitch_guard.reset();
    }
    if (!cfg.patrol_only && fishing_core::check_bag_full(ctx, fv, &last_bag_ocr_t, 3.5)) {
        res.interrupt_reason = "bag_full";
        res.message = "背包已满或工具损坏，停止海岸巡海钓鱼";
        session_interrupted = true;
        detail::emit_warn(ctx, res.message);
        return TickFlow::BreakLoop;
    }
    // 开局先确保手持钓竿，避免空手态下 is_idle_hud=false 阻断紧随其后的自动补食预检。
    if (!startup_rod_checked) {
        startup_rod_checked = true;
        if (!cfg.patrol_only && ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
            stick.release_move();
            detail::ensure_rod_equipped(ctx, fv);
            prev_frame = {};
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            return TickFlow::ContinueTick;
        }
    }
    bool ate_now = false;
    if (!cfg.patrol_only &&
        !fishing_core::ensure_patrol_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts, &ate_now,
                                                cfg.auto_refill_food_bag)) {
        res.interrupt_reason = "stamina_empty";
        res.message = "体力不足且无法自动补食，停止海岸巡海";
        session_interrupted = true;
        detail::emit_warn(ctx, res.message);
        return TickFlow::BreakLoop;
    }
    // 吃完食物后 fv 还是吃之前的旧帧：鱼影可能已游走、prev_frame 也停在旧画面，
    // 直接往下走会把眼前刚游过来的鱼当噪声跳过。重新取帧并清掉上一帧基线再继续。
    if (ate_now) {
        prev_frame = {};
        place_history.clear();
        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
        detail::emit_info(ctx, "已补食恢复体力，重新取帧继续巡海钓鱼");
        return TickFlow::ContinueTick;
    }
    // 开局独立校验：取消左侧备忘录任务追踪（防挡左侧渔获提示与视野）；右上角「络米足迹」亮起自动领取。
    if (!startup_memo_checked && !ctx.should_stop()) {
        startup_memo_checked = true;
        if (detail::maybe_untrack_left_memo(ctx, fv)) {
            reset_after_pitch_relock(4, 2.0, /*clear_place=*/true);
            return TickFlow::ContinueTick;
        }
    }
    if (is_map_overlay_frame(fv)) {
        stick.release_move();
        detail::emit_warn(ctx, "巡海主循环检测到残留大地图界面，立即关闭返回主世界");
        (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false, &fv);
        prev_frame = {};
        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
        return TickFlow::ContinueTick;
    }
    if (cfg.effective_auto_claim_footprints() && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
        (!startup_fp_checked || (now - last_fp_poll_t) >= 3.0)) {
        const FootprintsBoundaryKind boundary =
            startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
        startup_fp_checked = true;
        last_fp_poll_t = now;
        const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, fv, fp_state, boundary);
        res.footprints_claimed = fp_state.total_claimed;
        if (fp_r.triggered && !ctx.should_stop()) {
            stick.release_move();
            if (!fp_r.returned_to_hud) {
                abort_with_error(nullptr, "FOOTPRINTS_HUD_LOST", "footprints_hud_lost",
                                 "足迹领奖后未能确认返回主世界 HUD，安全停止巡海防界面误操作",
                                 /*try_stow_rod=*/false);
                return TickFlow::BreakLoop;
            }
            reset_after_pitch_relock(4, 2.0, /*clear_place=*/true);
            return TickFlow::ContinueTick;
        }
    }

    const double seg_t0 = ctx.clock->now_s();
    ts.parallel_fish_boxes.reset();
    ts.reused_seg_this_tick = false;
    // 消费拍尾白名单授权并立即清零，确保任何早退/恢复/转向路径绝不误复用旧分割掩膜。
    const bool seg_reuse_authorized = allow_next_seg_reuse_;
    allow_next_seg_reuse_ = false;
    // 默认关闭 4 核双模并发（enable_parallel_dual_model=false），统一先串行跑 coastal_seg，
    // 再由 run_fish_step 在 !out_of_zone && (raw_deep_ocean_ratio>=0.008 || ocean_ratio>=0.06) 时按需跑 fish_det，
    // 消除浅滩/越界白跑 fish_det 与 4 核 Turbo 升压；仅调试配置显式开启时保留并行路径。
    if (enable_parallel_dual_model &&
        !cfg.patrol_only && cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->allow_parallel() &&
        seg_ai != nullptr && seg_ai->ready() && fish_ai != nullptr && fish_ai->ready() &&
        side != OceanSide::None && lost_coast_streak == 0) {
        invalidate_seg_reuse();
        CoastalParallelOptions par_opts{};
        const CoastalSegResult* prev_seg_ptr =
            (last_coastal_seg_raw.has_value() && !last_coastal_seg_raw->ocean_mask.empty())
                ? &*last_coastal_seg_raw
                : nullptr;
        par_opts.use_prev_mask_roi = (prev_seg_ptr != nullptr);
        par_opts.skip_seg_when_cached = false;
        par_opts.roi_opts.max_scale_720 = 0.72;
        const CoastalParallelResult par =
            ctx.coastal_ai->segment_and_detect_fish_parallel(fv, prev_seg_ptr, par_opts);
        if (par.seg.has_value() && !par.seg->ocean_mask.empty() && !par.seg->pier_mask.empty()) {
            last_coastal_seg_raw = *par.seg;
            ts.scene = build_coastal_scene_from_onnx_seg(fv, *par.seg, ctx.mapper, nullptr);
            apply_beach_seg_synergy_if_needed(
                fv, ts.scene, resolve_patrol_beach_seg(ctx, seg_ai, /*allow_onnx=*/true), ctx.mapper, false);
            ts.parallel_fish_boxes = par.fish_boxes;
        } else {
            last_coastal_seg_raw.reset();
            ts.scene = seg_frame(fv);
        }
        filter_pier_mask_by_texture(fv, ts.scene, pier_tuning);
    } else {
        if (lost_coast_streak > 0 || side == OceanSide::None) {
            last_coastal_seg_raw.reset();
        }
        const bool seg_reuse_eligible =
            seg_reuse_authorized && cfg.use_onnx && seg_ai != nullptr && seg_ai->ready() &&
            side != OceanSide::None && lost_coast_streak == 0 && stall_ticks == 0 &&
            boulder_streak == 0 && pier_seen_ticks == 0 && coastal_fish_confirm_streak == 0 &&
            !route_recast.active() && !cached_seg_scene_.ocean.mask_small.empty();
        SegReuseConfig seg_reuse_cfg{};
        // 稳态交错复用：严格限定最多连续复用 1 拍（每 200ms 必然刷新真实 coastal_seg），
        // 运动门限适配疾跑 100ms 正常前进流速（仅拦截剧烈跳变/大甩屏），真正把稳态 coastal_seg 推理砍掉 ~40% 降温降耗。
        seg_reuse_cfg.max_consecutive_reuses = 1;
        seg_reuse_cfg.max_mad = 22.0;
        seg_reuse_cfg.max_shift_thumb_px = 4.5;
        seg_reuse_cfg.max_age_s = 0.24;
        const SegReuseDecision seg_dec =
            seg_motion_gate.evaluate_seg_reuse(ts.thumb, now, seg_reuse_eligible, seg_reuse_cfg);
        if (seg_dec.can_reuse) {
            // 直行稳态命中 L1 帧间运动复用：深拷贝最近已做码头纹理净化的分割场景，跳过 ~120ms coastal_seg。
            ts.scene = cached_seg_scene_;
            ts.reused_seg_this_tick = true;
            seg_motion_gate.record_reused_tick();
        } else {
            ts.scene = seg_frame(fv);
            filter_pier_mask_by_texture(fv, ts.scene, pier_tuning);
            if (cfg.use_onnx && ts.scene.used_coastal_seg_onnx && !ts.scene.ocean.mask_small.empty()) {
                cached_seg_scene_ = ts.scene;
                seg_motion_gate.commit_fresh_seg(ts.thumb, now);
            } else {
                invalidate_seg_reuse();
            }
        }
    }
    CoastalSceneSegment& scene = ts.scene;
    funnel.record_stage_s(FunnelStage::Recognition, std::max(0.0, ctx.clock->now_s() - seg_t0));
    if (!logged_seg_source) {
        logged_seg_source = true;
        detail::emit_info(ctx, std::string("海岸分割后端：coastal_seg=") +
                                   (scene.used_coastal_seg_onnx
                                        ? std::string("onnx")
                                        : (std::string("fallback(") +
                                           coastal_seg_fallback_reason_to_string(scene.fallback_reason) + ")")) +
                                   "，贴岸目标偏移=" +
                                   std::to_string(static_cast<int>(std::lround(coast_track_offset))) + "px");
    }
    // 顶号/断线弹窗仅遮挡屏幕中央、周边海域仍可见，因此 4s 无视觉门控复查必须与 raw_deep_ocean_ratio 解耦；
    // 仅 90s 无 HUD 交回重启队列与加载过场跳过继续要求无深海，避免海面正常巡航误判。
    if (ctx.hud_probe != nullptr && ctx.mapper != nullptr) {
        const bool hud_ready = ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
        const bool loading_frame = !hud_ready && is_loading_transition_frame(fv);
        if (loading_frame) {
            // 过场黑屏/白屏加载期不计入无鱼获时长。
            no_catch_timer.deduct(std::clamp(frame_age_s, 0.0, 10.0));
        }
        if (!hud_ready) {
            if (hud_missing_since < 0.0) hud_missing_since = now;
            if ((now - hud_missing_since) >= 4.0 && (now - last_hud_net_check_t) >= 5.0) {
                last_hud_net_check_t = now;
                if (const TickFlow net_flow = apply_network_check_flow(
                        net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false));
                    net_flow != TickFlow::NextStep) {
                    return net_flow;
                }
            }
            if (scene.raw_deep_ocean_ratio <= 0.0) {
                if (hud_no_ocean_since < 0.0) hud_no_ocean_since = now;
                if ((now - hud_no_ocean_since) >= 90.0) {
                    map_nav_fatal = true;
                    res.ok = false;
                    res.interrupt_reason = "hud_lost";
                    res.message = "游戏重启/掉线（network_relaunch_needed），交回队列重跑 PetitStartApp";
                    detail::emit_warn(ctx, "连续 90s 无主世界 HUD 且视野无深海，判定游戏重启/掉线（network_relaunch_needed），交回队列重跑 PetitStartApp");
                    return TickFlow::BreakLoop;
                }
                if (loading_frame) {
                    // 加载黑/白过场帧严禁执行海岸转向或累计失海计数，松杆短暂等待加载结束并同步基准时间戳防重复扣减。
                    stop_cruise_timing();
                    stick.release_move();
                    prev_frame = {};
                    const double load_sleep_t0 = ctx.clock->now_s();
                    ctx.clock->sleep_s(0.25);
                    const double load_sleep_t1 = ctx.clock->now_s();
                    no_catch_timer.deduct(std::max(0.0, load_sleep_t1 - load_sleep_t0));
                    prev_tick_t = load_sleep_t1;
                    return TickFlow::ContinueTick;
                }
            } else {
                hud_no_ocean_since = -1.0;
            }
        } else {
            hud_missing_since = -1.0;
            hud_no_ocean_since = -1.0;
        }
    }
    return TickFlow::NextStep;
}

void CoastalPatrolSession::run() {
    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        const double iter_start_t = ctx.clock->now_s();
        CoastalTickState ts{};
        ts.iter_start_t = iter_start_t;
        auto step_or_finish = [&](TickFlow f) -> int {
            if (f == TickFlow::BreakLoop) return 2;
            if (f == TickFlow::ContinueTick) return 1;
            return 0;
        };
        if (const int rc = step_or_finish(run_tick_preamble(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_startup_and_side_lock(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_fish_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_obstacle_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_contour_and_lost_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_steer_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_stall_step(ts)); rc == 2) break; else if (rc == 1) continue;

        prev_tick_walked = ts.commanded_walk;
        // 拍尾白名单授权：健康开阔直行/缓弯（|yaw_dx|<=18px，约 ~3°）且无障碍/贴水/失海/卡滞时，
        // 放行下一拍按 L1 运动门控交错复用 1 拍分割（奇拍 Seg、偶拍高召回 Fish），净降总 NCNN 推理与发热。
        const bool steady_straight_for_seg_reuse =
            !enable_parallel_dual_model && cfg.use_onnx && ts.scene.used_coastal_seg_onnx &&
            side != OceanSide::None && !ts.out_of_zone && !ts.did_nav_recovery && !ts.nav_did_discrete_step &&
            std::abs(ts.tick_cam_yaw_dx) <= 18.0 &&
            !ts.pier_early_warning && !ts.feet_on_real_pier && !ts.massive_boulder_face &&
            !ts.contour_or_1d_lost && ts.vision_trust == VisionTrustState::Trusted &&
            ts.s3_dec.coast.ahead_corridor_water_ratio < 0.20 &&
            ts.s3_dec.coast.feet_water_ratio < 0.14 &&
            lost_coast_streak == 0 && stall_ticks == 0 && boulder_streak == 0 &&
            pier_seen_ticks == 0 && coastal_fish_confirm_streak == 0 && !route_recast.active() &&
            hud_missing_since < 0.0;
        if (steady_straight_for_seg_reuse) {
            allow_next_seg_reuse_ = true;
        } else {
            invalidate_seg_reuse();
        }
        if (coast_patrol_use_map_nav || nav.has_map_anchor()) {
            const bool sprinting =
                stick.is_multitouch() && ts.commanded_walk &&
                (ts.frame_vis_sprinting_known ? ts.frame_vis_sprinting : detect_is_sprinting(ts.fv, *ctx.mapper));
            // For a held stick, account for inference and camera gesture time
            // between captures. Never count that time before the first push.
            const double since = ts.walked_prev_tick && ts.commanded_walk ? ts.now : ctx.clock->now_s();
            ts.fp_scope.reset();
            nav_trk.end_tick(stick, ts.nav_did_discrete_step, ts.commanded_walk, ts.walk_angle, ts.walk_mag,
                             std::move(ts.frame), since, sprinting);
        }
        // 基于拍首的定周期控频（ONNX 100ms / CV 120ms），消除 20ms 固定 sleep 死刷与推理加速后的杰文斯悖论。
        const double target_period_s = ts.scene.from_onnx ? 0.10 : 0.12;
        detail::sleep_until_deadline(ctx.clock, iter_start_t + target_period_s);
    }

    stop_cruise_timing();
    if (coast_patrol_use_map_nav) {
        nav_trk.flush_final(ctx.clock->now_s());
    }
    res.footprints_claimed = fp_state.total_claimed;
    const bool emit_funnel = (!cfg.patrol_only && (funnel.casts() > 0 || funnel.verify_rejects() > 0));
    const std::string funnel_summary =
        emit_funnel ? funnel.format_summary_cn(ctx.clock->now_s() - start_t) : std::string{};
    if (emit_funnel) {
        funnel.emit_summary_metric(ctx, "PetitCoastalFishing");
    }
    fishing_core::finalize_patrol_session(
        ctx, stick, res, session_guard, session_interrupted, network_fatal_triggered,
        use_custom_stop ? "已达自定义最长时长" : "巡海时长到期", funnel_summary);
}

} // namespace petit::patrol_internal

namespace petit {

PatrolFishingResult run_coastal_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    AsyncCatchSettler::ScopedDrain async_drain(ctx.async_catch_settler);
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    if (custom_stop_is_unbounded(cfg.custom_stop, cfg.custom_target_catches, cfg.custom_max_duration_minutes)) {
        // 两项都填 0 是 UI 明确支持的「不限」，只提示不拒绝
        detail::emit_warn(ctx, "已启用自定义停止条件但未设置阈值，按不限执行（最长 1440 分钟）");
    }
    NetworkReconnectGuard net_guard{};
    if (!patrol_internal::verify_coastal_entry_main_world_hud(ctx, net_guard, res)) {
        return res;
    }
    if (cfg.nav_mode == "white_line") {
        if (cfg.effective_map_nav_to_start() || cfg.init_start_point) {
            VirtualJoystick nav_joy(*ctx.touch, *ctx.mapper, *ctx.clock);
            nav::StartPointNavConfig sp_cfg{};
            sp_cfg.map_nav_to_start = cfg.effective_map_nav_to_start();
            sp_cfg.init_start_point = cfg.init_start_point;
            sp_cfg.auto_nav_to_coast = cfg.effective_auto_nav_to_coast();
            sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
            sp_cfg.timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
            sp_cfg.task_tag = "coastal_fishing";
            sp_cfg.island_id = cfg.island_id;
            sp_cfg.auto_jump = cfg.auto_jump;
            sp_cfg.seek_white_line_on_arrival = true;
            sp_cfg.route_material = cfg.route_material.empty() ? "white_line" : cfg.route_material;
            sp_cfg.custom_hsv = cfg.custom_hsv;
            sp_cfg.use_onnx = cfg.use_onnx;
            sp_cfg.sunrise = cfg.sunrise;
            sp_cfg.sunset = cfg.sunset;
            sp_cfg.unstuck.enable_visit_unstuck = cfg.enable_visit_unstuck;
            sp_cfg.unstuck.visit_star_code = cfg.visit_star_code;
            (void)nav::navigate_to_task_start_point(ctx, nav_joy, sp_cfg);
            if (ctx.should_stop()) {
                res.ok = false;
                res.message = "已停止海岸白线钓鱼";
                return res;
            }
        }
        PondFishingConfig pond_cfg{};
        pond_cfg.fishing = cfg;
        pond_cfg.fishing.use_map = false;
        pond_cfg.fishing.map_nav_to_start = false;
        pond_cfg.fishing.init_start_point = false;
        pond_cfg.fishing.auto_nav_to_coast = false;
        pond_cfg.nav_mode = "white_line";
        pond_cfg.map_nav_to_start = false;
        pond_cfg.init_start_point = false;
        pond_cfg.route_material = cfg.route_material.empty() ? "white_line" : cfg.route_material;
        pond_cfg.custom_hsv = cfg.custom_hsv;
        pond_cfg.sunrise = cfg.sunrise;
        pond_cfg.sunset = cfg.sunset;
        pond_cfg.enable_sprint = cfg.effective_continuous_sprint();
        return run_pond_fishing(ctx, pond_cfg);
    }

    PatrolFishingConfig eff_cfg = cfg;
    if (eff_cfg.init_start_point) {
        nav::StartPointNavConfig sp_cfg{};
        sp_cfg.map_nav_to_start = true;
        sp_cfg.init_start_point = true;
        sp_cfg.task_tag = "coastal_fishing";
        sp_cfg.island_id = eff_cfg.island_id;
        sp_cfg.auto_jump = eff_cfg.auto_jump;
        (void)nav::calibrate_task_start_point(ctx, sp_cfg);
        eff_cfg.init_start_point = false;
        eff_cfg.map_nav_to_start = false;
        if (eff_cfg.nav_mode != "map_patrol") {
            eff_cfg.use_map = false;
        }
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已停止海岸巡逻海钓";
            return res;
        }
    }
    patrol_internal::CoastalPatrolSession session(ctx, eff_cfg, res, net_guard);
    session.run();
    return res;
}

} // namespace petit
