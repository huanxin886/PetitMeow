#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/nav/camera_control.hpp"

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::run_obstacle_step(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const auto& steer_mask_view = ts.steer_mask_view;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const bool walked_prev_tick = ts.walked_prev_tick;
    auto& frame_sprint_ring_lit = ts.frame_sprint_ring_lit;
    auto& feet_on_real_pier = ts.feet_on_real_pier;
    auto& pier_cooldown_penetrate = ts.pier_cooldown_penetrate;
    auto& pier_signal_valid = ts.pier_signal_valid;
    auto& b3d = ts.b3d;
    auto& massive_boulder_face = ts.massive_boulder_face;

    // 2. 跳跃提示即时响应（仅开启自动跳跃开关时生效）。
    if (cfg.auto_jump && JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
        (void)stick.tap_slot("jump_button", 0.04);
    }

    // 2b. 木码头禁区主动斜前绕障与浅水安全移交：
    // - 步行态保持连续 2 帧去抖（近脚/脚底 >=2.5k、脚底触板 >0 或前方 >=48k 立即触发并硬穿透绕桥冷却）；
    // - 疾跑态（含点按后 2.0s 黄光未亮前加速盲窗）移速约步行 2x，收紧单帧触发门槛至
    //   detected || ahead>=24k || (side_front>=14k && ahead>=6k)（L/R 严格对称，并防端点边角 ahead=0..1k 空触发）；
    // - 前方初露端倪 (total>=12k || ahead>=12k || side_front>=8k) 时同步输出预警，主巡海即刻禁向海斜切并减速退跑。
    ts.frame_sprint_ring_lit =
        cfg.effective_continuous_sprint() && stick.is_multitouch() &&
        ctx.mapper != nullptr && detect_is_sprinting(fv, *ctx.mapper);
    const bool move_outer_held_for_pier = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
    const bool vis_sprinting_now_pier = frame_sprint_ring_lit && move_outer_held_for_pier;
    const bool recent_sprint_tap_for_pier =
        (sprint_state.fired_in_current_hold && move_outer_held_for_pier) ||
        (sprint_state.last_sprint_tap_s > -1e8 && (now - sprint_state.last_sprint_tap_s) <= 2.0);
    const bool sprint_active_for_pier =
        cfg.effective_continuous_sprint() &&
        (vis_sprinting_now_pier || sprint_state.last_visual_sprinting || recent_sprint_tap_for_pier);
    const int eff_feet_px = std::max(pier_state.near_feet_px, pier_state.under_feet_px);
    const bool pier_y_near = (pier_state.pier_bottom_y_720.value_or(0.0) >= 240.0);
    // R57/R60：浅滩保护与木码头触发门限均受热更新 PierBypassTuningConfig 控制。
    const bool on_coral_tidal_flat = (scene.on_tidal_flat || scene.tidal_ratio >= pier_tuning.tidal_ratio_guard);
    ts.feet_on_real_pier =
        stick.is_multitouch()
            ? (on_coral_tidal_flat
                   ? ((eff_feet_px >= pier_tuning.tidal_feet_min_px) ||
                      (eff_feet_px >= 4000 && pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px + 2000))
                   : ((pier_state.under_feet_px >= pier_tuning.under_feet_min_px) ||
                      (eff_feet_px >= pier_tuning.eff_feet_min_px &&
                       (pier_state.ahead_px >= pier_tuning.eff_feet_front_min_px ||
                        pier_state.side_front_px >= pier_tuning.eff_feet_front_min_px)) ||
                      (eff_feet_px >= 2000 &&
                       (pier_state.ahead_px >= std::max(6000, pier_tuning.ahead_min_px - 4000) ||
                        pier_state.side_front_px >= std::max(14000, pier_tuning.ahead_min_px - 6000)))))
            : ((eff_feet_px >= 10000) ||
               (eff_feet_px >= 1500 &&
                (pier_state.ahead_px >= 8000 || pier_state.side_front_px >= 7000)));
    ts.pier_early_warning =
        (!on_coral_tidal_flat && pier_y_near &&
         ((pier_state.ahead_px >= std::max(8000, pier_tuning.ahead_min_px - 4000)) ||
          (pier_state.side_front_px >= 8500 && pier_state.ahead_px >= 5000))) ||
        feet_on_real_pier;
    const bool pier_sprint_urgent =
        stick.is_multitouch()
            ? (sprint_active_for_pier &&
               (feet_on_real_pier ||
                (on_coral_tidal_flat
                     ? (pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px + 2000)
                     : (pier_y_near &&
                        (pier_state.ahead_px >= pier_tuning.ahead_min_px ||
                         (pier_state.total_px >= pier_tuning.total_min_px &&
                          pier_state.ahead_px >= pier_tuning.total_ahead_min_px))))))
            : (sprint_active_for_pier &&
               (pier_state.detected || pier_state.ahead_px >= 11000 ||
                (pier_state.side_front_px >= 7000 && pier_state.ahead_px >= 3000) ||
                feet_on_real_pier));
    if (pier_state.under_feet_px > 0) ++pier_under_feet_streak;
    else pier_under_feet_streak = 0;
    // R31/R38：绕桥失败或贴海掉头后的脱离保护期内，严禁因脚下仍沾原码头边缘 (ahead_px 仅 3k~7k、已背对码头)
    // 立即二次穿透冷却导致原地往返掉头重新扎回码头；仅当正前方也确实被木板重度阻挡 (ahead_px>=24k) 且脚底连续踩板 (>=6k)
    // 时才允许在保护期内穿透；常规冷却期保持原有保护策略。
    const bool in_post_uturn_pier_grace = (now < pier_post_uturn_grace_until);
    ts.pier_cooldown_penetrate =
        in_post_uturn_pier_grace
            ? (pier_under_feet_streak >= 2 && pier_state.under_feet_px >= 6000 &&
               pier_state.ahead_px >= 24000)
            : ((pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px) ||
               (pier_cooldown_from_failure && feet_on_real_pier) ||
               (!on_coral_tidal_flat && pier_under_feet_streak >= 2 &&
                (pier_state.under_feet_px >= pier_tuning.under_feet_min_px ||
                 (pier_state.under_feet_px >= 2000 &&
                  pier_state.ahead_px >= std::max(6000, pier_tuning.ahead_min_px - 4000)))));
    // R59/R60：移动端非浅滩木码头触发门限受 PierBypassTuningConfig 热更新控制。
    ts.pier_signal_valid =
        stick.is_multitouch()
            ? (feet_on_real_pier ||
               (on_coral_tidal_flat
                    ? (pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px)
                    : (pier_y_near &&
                       ((pier_state.ahead_px >= pier_tuning.ahead_min_px) ||
                        (pier_state.total_px >= pier_tuning.total_min_px &&
                         pier_state.ahead_px >= pier_tuning.total_ahead_min_px)))))
            : (feet_on_real_pier ||
               (pier_state.ahead_px >= 8500) ||
               (pier_state.side_front_px >= 7000 && pier_state.ahead_px >= 3000) ||
               (pier_state.total_px >= 14000 && pier_state.ahead_px >= 4000));
    // R69：巨石/岩崖否决木桥误报（coastal_seg_int8.onnx 会把海滩尽头棕色巨石误吐出 24k~32k pier 像素）：
    // 检测时传空 pier_mask，避免被误报的木桥掩膜把真实巨石挖空；命中巨石墙时严禁进入木桥绕行，直接原地 180° 掉头！
    const bool pier_candidate_raw =
        pier_signal_valid &&
        (s3_dec.pier_in_no_go_zone || pier_state.detected || pier_sprint_urgent || pier_cooldown_penetrate) &&
        side != OceanSide::None;
    bool pier_vetoed_by_boulder = false;
    // ONNX 已确认大型木码头主体（total>=32k 且 ahead>=12k）时，禁止被单帧巨石/1D 启发式误否决触发原地 180° 掉头。
    const bool onnx_confirmed_large_pier =
        scene.used_coastal_seg_onnx && pier_state.total_px >= 32000 && pier_state.ahead_px >= 12000;
    if (pier_candidate_raw && !feet_on_real_pier && pier_state.under_feet_px < 4000 &&
        pier_state.ahead_px < 38000 && !onnx_confirmed_large_pier) {
        // R72：传入真实 pier_mask_small，避免夜晚冷蓝灰小码头木板被 b3d 误判成 171k 巨石反杀木桥绕行；
        // 真巨石外围未被 pier_mask 覆盖的岩体及 has_ahead_boulder_wall 仍可正常否决假木桥。
        const Close3DBoulderHit b3d_veto = detect_close_3d_boulder_block(fv, steer_mask_view, scene.pier_mask_small.view());
        const bool wall_veto =
            !(scene.used_coastal_seg_onnx && pier_state.total_px >= 20000) &&
            has_ahead_boulder_wall(fv, steer_mask_view);
        if (b3d_veto.detected || wall_veto) {
            pier_vetoed_by_boulder = true;
            pier_seen_ticks = 0;
            if (now >= stall_grace_until && (now - last_turn_t) >= 3.5) {
                if (one_way) { res.message = "单程到达巨石崖壁尽头"; return TickFlow::BreakLoop; }
                stick.release_camera(TouchReleaseReason::SharpTurn);
                stick.release_move(TouchReleaseReason::SharpTurn);
                sync_sprint_rearm_on_stick_drop();
                nav_trk.flush_yaw();
                stop_cruise_timing();
                detail::emit_info(ctx, "检测到前方巨石/岩崖（否决木桥误报，ahead=" +
                                           std::to_string(pier_state.ahead_px / 1000) +
                                           "k），停脚原地直接 180° 转视角掉头……");
                (void)do_turn_around();
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
        }
    }
    auto pause_for_pier_action = [&]() {
        stick.release_camera(TouchReleaseReason::Interact);
        stick.release_move(TouchReleaseReason::Interact);
        sync_sprint_rearm_on_stick_drop();
        nav_trk.flush_yaw();
        stop_cruise_timing();
    };
    if (pier_candidate_raw && !pier_vetoed_by_boulder &&
        (now >= pier_bypass_cooldown_until || pier_cooldown_penetrate)) {
        const bool urgent_pier =
            feet_on_real_pier || (pier_state.ahead_px >= 20000) || pier_sprint_urgent;
        pier_seen_ticks = urgent_pier ? std::max(2, pier_seen_ticks + 1) : (pier_seen_ticks + 1);
        if (pier_seen_ticks >= 2) {
            pier_seen_ticks = 0;
            pier_under_feet_streak = 0;
            pause_for_pier_action();
            const coastal::LargeDockScanSample cur_dock_sample{
                .ocean_ratio = scene.ocean.ocean_ratio,
                .raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio,
                .inland_grass_ratio = scene.inland_grass_ratio,
                .inland_snow_ratio = scene.inland_snow_ratio,
                .under_feet_px = pier_state.under_feet_px,
                .near_feet_px = pier_state.near_feet_px,
                .ahead_px = pier_state.ahead_px,
                .total_px = pier_state.total_px,
                .in_no_go_zone = pier_state.in_no_go_zone,
            };
            // R86：只有脚下真踩上宽大木甲板 (under_feet_px >= kLargeDockEnterUnderFeetPx) 才触发大码头脱困；
            // 若人仍在沙滩/浅水旁擦过码头边（under_feet_px 很低但 near_feet/total 高），禁止误判大码头受困触发传送回家，
            // 直接落入正常绕码头逻辑从陆侧一次性优雅绕过。
            if (pier_state.under_feet_px >= coastal::kLargeDockEnterUnderFeetPx &&
                coastal::is_trapped_on_large_dock(cur_dock_sample)) {
                ++res.obstacle_bypass_attempts;
                const auto large_dock_rc =
                    try_escape_large_harbor_dock(/*startup_land_veto=*/false, /*require_dock_confirm=*/false);
                if (large_dock_rc == coastal::LargeDockEscapeStatus::Stopped) {
                    return TickFlow::BreakLoop;
                }
                if (large_dock_rc == coastal::LargeDockEscapeStatus::Escaped) {
                    ++res.obstacle_bypasses;
                    return TickFlow::ContinueTick;
                }
                if (ctx.clock->now_s() >= deadline) {
                    return TickFlow::BreakLoop;
                }
                // BudgetExhausted 与 Failed 均按脱困失败转交既有拜访复位 / 困港恢复，绝不误杀整场巡海。
                // R49 大码头固定脱困衔接：滑墙/扫陆未能一次离甲板时，禁止依赖 try_escape_trapped_on_dock 累满 2 次
                // 导致重入大码头脱困空转，直接触发拜访回家固定出港（回本岛固定刷点 + 固定步长离港上岸）。
                if (cfg.enable_visit_unstuck) {
                    TickFlow vr_flow = TickFlow::NextStep;
                    if (apply_visit_reset_flow("大码头受困回本岛固定出港",
                                               "大码头受困且拜访回家复位未能完成，海岸巡逻安全停止",
                                               10.0, vr_flow)) {
                        if (vr_flow == TickFlow::ContinueTick) ++res.obstacle_bypasses;
                        return vr_flow;
                    }
                }
                const int trap_rc = try_escape_trapped_on_dock();
                if (trap_rc == 1) return TickFlow::ContinueTick;
                if (trap_rc == 2) return TickFlow::BreakLoop;
                // 仍身处宽大木甲板内部时严禁落入小码头斜退绕桥（小桥逻辑在 60k 宽甲板上无效且空耗 30s），
                // 直接进入下一轮大码头脱困或重扫。
                return TickFlow::ContinueTick;
            }
            auto finish_pier_bypass_success = [&](double cooldown_s, double post_return_s,
                                                  double seaward_dur_s, const std::string& ok_msg) {
                dock_trap_failures.reset();
                ++res.obstacle_bypasses;
                const double ok_now = ctx.clock->now_s();
                pier_bypass_cooldown_until = ok_now + cooldown_s;
                // 绕桥成功后同步施加 4s 桥尾脱离保护窗，防止刚斜切回岸时脚后桥尾余影经 cooldown_penetrate 二次抓回绕桥。
                pier_post_uturn_grace_until = std::max(pier_post_uturn_grace_until, ok_now + 4.0);
                pier_cooldown_from_failure = false;
                post_pier_return_until = ok_now + post_return_s;
                if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                    const CoastalSceneSegment post_sc = seg_frame(post_cap.value.view());
                    if (post_sc.raw_deep_ocean_ratio < 0.05) {
                        return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, seaward_dur_s,
                                                    seg_ai, 0.0, /*stop_on_pier=*/true);
                    }
                }
                if (use_contour_2d) {
                    contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                }
                if (!ok_msg.empty()) {
                    detail::emit_info(ctx, ok_msg);
                }
                stall_ticks = 0;
                boulder_streak = 0;
                lost_coast_streak = 0;
                pier_seen_ticks = 0;
                pier_bypass_fail_streak = 0;
                glide_until = -1e9;
                prev_ahead_x.reset();
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
            };
            auto finish_pier_uturn_cooldown = [&](bool turned_ok, double ok_cd_s, double grace_s) {
                const double post_turn_now = ctx.clock->now_s();
                pier_bypass_cooldown_until = post_turn_now + (turned_ok ? ok_cd_s : 1.5);
                pier_post_uturn_grace_until = turned_ok ? (post_turn_now + grace_s) : -1e9;
                pier_cooldown_from_failure = !turned_ok;
                stall_ticks = 0;
                pier_seen_ticks = 0;
                prev_frame = {};
            };
            if (stick.is_multitouch()) {
                // R53/R55：45s 内连续 3 次撞击码头/栈桥死角，立即升级触发拜访回家固定出港，避免夹角空耗；
                // 正常遇桥时优先调用 bypass_pier_obstacle 从陆侧（左/右）一次性绕过木桥继续巡航，
                // 仅当陆侧确实被草坡/崖壁/宽大码头封死无法绕过时，才退回固定后退+180°掉头兜底。
                const double dock_hit_now = ctx.clock->now_s();
                if (dock_hit_now - small_dock_window_start_t > 45.0) {
                    small_dock_hit_count = 0;
                    small_dock_window_start_t = dock_hit_now;
                }
                ++small_dock_hit_count;
                if (cfg.enable_visit_unstuck && small_dock_hit_count >= 3) {
                    small_dock_hit_count = 0;
                    detail::emit_warn(ctx, "45s 内连续 3 次撞击码头/栈桥死角，触发拜访回家固定出港脱困……");
                    TickFlow vr_flow = TickFlow::NextStep;
                    if (apply_visit_reset_flow("连续撞击码头死角回本岛固定出港",
                                               "连续撞击码头死角且拜访回家复位未能完成，海岸巡逻安全停止",
                                               10.0, vr_flow)) {
                        if (vr_flow == TickFlow::ContinueTick) ++res.obstacle_bypasses;
                        return vr_flow;
                    }
                }
                const char* bypass_dir_cn = (side == OceanSide::Left) ? "右侧(陆侧)" : "左侧(陆侧)";
                detail::emit_info(ctx, std::string("检测到前方木桥/码头（前方 ") +
                                           std::to_string(pier_state.ahead_px / 1000) + "k，脚下 " +
                                           std::to_string(eff_feet_px / 1000) + "k），优先尝试从" +
                                           bypass_dir_cn + "一次性绕过……");
                ++res.obstacle_bypass_attempts;
                bool pier_hit_inland_boundary = false;
                const bool bypassed = bypass_pier_obstacle(
                    ctx, stick, nav, side, coast_track_offset, deadline, eff_feet_px, seg_ai,
                    cfg.effective_continuous_sprint(), &pier_hit_inland_boundary, &shot_throttle, &pier_tuning);
                if (ctx.should_stop()) return TickFlow::BreakLoop;
                if (bypassed) {
                    small_dock_hit_count = 0;
                    finish_pier_bypass_success(14.0, 10.0, 2.2,
                                               std::string("已从") + bypass_dir_cn + "一次性绕过木桥/码头，继续沿海岸巡航");
                    return TickFlow::ContinueTick;
                }
                // R77/r110：正常遇木桥绕行受阻时允许同向短退微调再绕一次；
                // 但若陆侧已直接撞到内陆草地/雪地边界（pier_hit_inland_boundary，典型为沙滩尽头褐岩崖壁贴草坪），
                // 说明陆侧彻底封死无路可绕，直接执行 180° 掉头并清零 small_dock_hit_count，
                // 避免在崖壁尽头反复重试 3 次误触发 60s 拜访回家复位。
                if ((ctx.clock->now_s() - last_pier_bypass_fail_t) > 35.0) {
                    pier_bypass_fail_streak = 0;
                }
                ++pier_bypass_fail_streak;
                last_pier_bypass_fail_t = ctx.clock->now_s();
                if (!pier_hit_inland_boundary && pier_bypass_fail_streak < 2 && side != OceanSide::None &&
                    !ctx.should_stop() &&
                    ctx.clock->now_s() < deadline) {
                    detail::emit_info(ctx, "木码头绕行受阻（不执行错误掉头），先沿后内陆斜退脱离夹角再同向绕过……");
                    const double esc_back_in = (side == OceanSide::Left)
                                                   ? (VirtualJoystick::kPi * 0.25)
                                                   : (VirtualJoystick::kPi * 0.75);
                    const double esc_inland = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                    const double esc_fwd_in = (side == OceanSide::Left)
                                                  ? (-VirtualJoystick::kPi * 0.25)
                                                  : (-VirtualJoystick::kPi * 0.75);
                    const auto eb = walk_coastal_guarded(ctx, stick, nav, esc_back_in, 0.85, side, coast_track_offset,
                                               false, false, false, false, 0.0, 0.10, 3, nullptr,
                                               false, seg_ai, false, 0.90, true, false);
                    if (eb != GuardWalkStatus::OceanLost &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        (void)walk_coastal_guarded(ctx, stick, nav, esc_inland, 0.65, side, coast_track_offset,
                                                   false, false, false, false, 0.0, 0.10, 3, nullptr,
                                                   false, seg_ai, false, 0.90, true, false);
                    }
                    if (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        (void)walk_coastal_guarded(ctx, stick, nav, esc_fwd_in, 0.80, side, coast_track_offset,
                                                   false, true, false, false, 0.0, 0.10, 3, nullptr,
                                                   true, seg_ai, false, 0.92, true, false);
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    return TickFlow::ContinueTick;
                }
                detail::emit_info(ctx, "陆侧绕桥受阻（" +
                                           std::string(pier_hit_inland_boundary ? "触及草/雪边界" : "通道连续受阻") +
                                           "），先向海侧退回沙滩再执行 180° 掉头……");
                pier_bypass_fail_streak = 0;
                small_dock_hit_count = 0;
                // r111：若绕桥时已踩上草/雪边界（典型为崖壁尽头贴草坪），先沿后海侧退回沙滩见到海面再掉头，
                // 防止在草坪上原地 180° 掉头后 oc=0%/grass=50% 误触发 70s 拜访回家复位。
                if (pier_hit_inland_boundary && side != OceanSide::None &&
                    !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    const double sea_back_rad = (side == OceanSide::Left)
                                                    ? (VirtualJoystick::kPi * 0.80)
                                                    : (VirtualJoystick::kPi * 0.20);
                    (void)walk_coastal_guarded(ctx, stick, nav, sea_back_rad, 1.25,
                                               OceanSide::None, coast_track_offset,
                                               /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                               /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                               0.06, 0.12, 3, nullptr, /*stop_on_pier=*/false, seg_ai,
                                               /*require_deep_ocean_stop=*/true);
                }
                stick.release_move(TouchReleaseReason::SharpTurn);
                stick.release_camera(TouchReleaseReason::SharpTurn);
                if (ctx.should_stop()) return TickFlow::BreakLoop;
                if (one_way) {
                    res.message = "单程遇木码头结束";
                    return TickFlow::BreakLoop;
                }
                const OceanSide pre_dock_side = side;
                bool turned_ok = do_turn_around();
                if (!turned_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                    pre_dock_side != OceanSide::None) {
                    const double rem_dir = (pre_dock_side == OceanSide::Left) ? -1.0 : 1.0;
                    const double step_px = std::clamp(pier_tuning.uturn_fallback_yaw_px / 4.0, 150.0, 220.0);
                    detail::emit_info(ctx, "原地补齐 180° 转向以彻底背离码头……");
                    nav::SegmentedYawConfig yaw_cfg{};
                    yaw_cfg.max_seg_px = step_px;
                    yaw_cfg.steps = 5;
                    yaw_cfg.step_dt_s = 0.012;
                    yaw_cfg.inter_seg_wait_s = 0.05;
                    yaw_cfg.wait_after_last = true;
                    yaw_cfg.release_before = false;
                    yaw_cfg.resume_move = false;
                    yaw_cfg.stop_on_drag_fail = false;
                    yaw_cfg.even_split = true;
                    yaw_cfg.min_segments = 4;
                    yaw_cfg.max_segments = 4;
                    const auto yaw_res = nav::drag_yaw_segmented(
                        stick, rem_dir * step_px * 4.0, yaw_cfg,
                        [&]() { return ctx.should_stop(); },
                        [&](double w) { ctx.clock->sleep_s(w); },
                        [&](double seg_dx, bool ok) {
                            if (ok && nav.active()) nav_trk.pending_cam_dx += seg_dx;
                        });
                    if (yaw_res.completed && yaw_res.segments_succeeded == 4) {
                        apply_locked_side((pre_dock_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left);
                        turned_ok = true;
                    } else {
                        detail::emit_warn(ctx, "原地补齐 180° 转向拖拽未全部完成（成功 " +
                                                   std::to_string(yaw_res.segments_succeeded) +
                                                   "/4 段），保持原锁定海侧并跳过前推");
                    }
                }
                if (turned_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    (void)walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 0.55, side,
                                               coast_track_offset, false, false, false, false, 0.0, 0.12, 3,
                                               nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.85,
                                               /*stop_on_inland_terrain=*/true,
                                               /*blind_bridge_terrain_guard=*/true);
                }
                finish_pier_uturn_cooldown(turned_ok, 5.0, 3.0);
                return TickFlow::ContinueTick;
            }
            detail::emit_info(ctx, "连续 2 帧检测到前方木码头禁区（前方 " +
                                       std::to_string(pier_state.ahead_px / 1000) + "k，脚下 " +
                                       std::to_string(eff_feet_px / 1000) +
                                       "k），启动斜前绕码头状态机……");
            bool pier_hit_inland_boundary = false;
            const bool bypassed = bypass_pier_obstacle(
                ctx, stick, nav, side, coast_track_offset, deadline, eff_feet_px, seg_ai,
                cfg.effective_continuous_sprint(), &pier_hit_inland_boundary, &shot_throttle, &pier_tuning);
            pier_bypass_cooldown_until = ctx.clock->now_s() + 3.0;
            pier_cooldown_from_failure = !bypassed;
            if (ctx.should_stop()) return TickFlow::BreakLoop;
            if (bypassed) {
                finish_pier_bypass_success(18.0, 14.0, 2.4, {});
                return TickFlow::ContinueTick;
            }
            if (ctx.clock->now_s() >= deadline) return TickFlow::BreakLoop;
            if (one_way) {
                res.message = "单程遇木码头绕行受阻结束";
                return TickFlow::BreakLoop;
            }
            // 进入深内陆绕桥前先核验是否已触内陆草地/雪地边界；一旦触界严禁再向内陆盲推，直接回岸后掉头。
            bool already_at_inland_edge = pier_hit_inland_boundary;
            if (!already_at_inland_edge) {
                if (auto edge_cap = ctx.frames->capture(); edge_cap.ok() && !edge_cap.value.empty()) {
                    const CoastalSceneSegment edge_sc =
                        seg_frame(edge_cap.value.view());
                    already_at_inland_edge = detail::should_abort_inland_bypass_for_terrain(
                        edge_cap.value.view(), edge_sc, edge_sc.ocean.ocean_ratio, /*blind_bridge_mode=*/true);
                }
            }
            // 绕桥受阻后掉头前/后的坡道防贴脸护栏：严禁紧贴坡口原地 180° 掉头把脸直接转成正对上坡。
            auto pull_away_from_close_pier_before_turn = [&]() {
                if (ctx.should_stop() || side == OceanSide::None) return;
                auto pre_tcap = ctx.frames->capture();
                if (!pre_tcap.ok() || pre_tcap.value.empty()) return;
                const CoastalSceneSegment pre_tsc =
                    seg_frame(pre_tcap.value.view());
                const PierObstacleState pre_tpst = analyze_pier_obstacle(pre_tsc.pier_mask_small.view());
                if (!is_pier_close_before_uturn(pre_tpst)) return;

                const int pre_eff_feet_px = std::max(pre_tpst.near_feet_px, pre_tpst.under_feet_px);
                detail::emit_warn(ctx, "绕桥受阻且仍紧贴木码头坡道口（前方 " +
                                           std::to_string(pre_tpst.ahead_px / 1000) + "k，脚下 " +
                                           std::to_string(pre_eff_feet_px / 1000) +
                                           "k），先沿内陆/后方拉离安全距离再掉头……");
                const double pull_inland_ang = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                const double pull_back_inland_ang =
                    (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
                const double pull_back_ang = VirtualJoystick::kPi * 0.5;
                bool hit_inland_edge =
                    (pre_tsc.inland_grass_ratio >= 0.06 || pre_tsc.inland_snow_ratio >= 0.08);
                if (!hit_inland_edge && (pre_eff_feet_px >= 1500 || pre_tpst.in_no_go_zone)) {
                    (void)walk_coastal_guarded(ctx, stick, nav, pull_back_inland_ang, 0.45, side,
                                               coast_track_offset, false, false, false, false, 0.0, 0.10, 3,
                                               nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.78,
                                               /*stop_on_inland_terrain=*/true,
                                               /*blind_bridge_terrain_guard=*/true, &hit_inland_edge);
                    if (pre_eff_feet_px >= 2000 && !ctx.should_stop()) {
                        (void)stick.tap_slot("jump_button", 0.04);
                    }
                }
                if (!ctx.should_stop() && !hit_inland_edge) {
                    (void)walk_coastal_guarded(ctx, stick, nav, pull_inland_ang, 0.45, side,
                                               coast_track_offset, false, false, false, false, 0.0, 0.10, 3,
                                               nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.75,
                                               /*stop_on_inland_terrain=*/true,
                                               /*blind_bridge_terrain_guard=*/true, &hit_inland_edge);
                }
                if (!ctx.should_stop() && hit_inland_edge) {
                    // R30：内陆侧已近草地/雪地边界时，改沿来路纯后退拉离坡道口，严禁硬顶进草地。
                    (void)walk_coastal_guarded(ctx, stick, nav, pull_back_ang, 0.55, side,
                                               coast_track_offset, false, false, false, false, 0.0, 0.10, 3,
                                               nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.75,
                                               /*stop_on_inland_terrain=*/true,
                                               /*blind_bridge_terrain_guard=*/true);
                }
            };
            auto ensure_post_turn_not_facing_pier_ramp = [&](OceanSide fallback_side) {
                const OceanSide guard_side = (side != OceanSide::None) ? side : fallback_side;
                if (ctx.should_stop() || guard_side == OceanSide::None) return;
                auto post_tcap = ctx.frames->capture();
                if (!post_tcap.ok() || post_tcap.value.empty()) return;
                const CoastalSceneSegment post_tsc =
                    seg_frame(post_tcap.value.view());
                const PierObstacleState post_tpst = analyze_pier_obstacle(post_tsc.pier_mask_small.view());
                const int post_eff_feet_px = std::max(post_tpst.near_feet_px, post_tpst.under_feet_px);
                if (!post_tpst.in_no_go_zone && post_tpst.ahead_px < 12000 &&
                    post_eff_feet_px < 1500 && !post_tpst.blocking_center) {
                    return;
                }
                // R30：掉头后若已见内陆草地/雪地，严禁再向内陆横移或把镜头 +220px 甩向草地；仅沿纯后方短退拉开坡口。
                const bool post_inland_near =
                    (post_tsc.inland_grass_ratio >= 0.06 || post_tsc.inland_snow_ratio >= 0.08);
                detail::emit_warn(ctx, "掉头后正前方仍对准木码头坡道（前方 " +
                                           std::to_string(post_tpst.ahead_px / 1000) +
                                           (post_inland_near ? "k），内陆草地临近，纯后退拉离坡口……"
                                                             : "k），短距拉离坡口避开上坡……"));
                const double post_inland_ang = (guard_side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                const double post_back_ang = VirtualJoystick::kPi * 0.5;
                const double escape_ang = post_inland_near ? post_back_ang : post_inland_ang;
                (void)walk_coastal_guarded(ctx, stick, nav, escape_ang, 0.40, guard_side, coast_track_offset,
                                           false, false, false, false, 0.0, 0.12, 3, nullptr,
                                           /*stop_on_pier=*/false, seg_ai, false, 0.78,
                                           /*stop_on_inland_terrain=*/true,
                                           /*blind_bridge_terrain_guard=*/true);
            };
            {
                const int trap_rc = try_escape_trapped_on_dock();
                if (trap_rc == 1) return TickFlow::ContinueTick;
                if (trap_rc == 2) return TickFlow::BreakLoop;
            }
            // R27: 严禁木码头直绕失败后再钻 2 阶深内陆绕桥走廊（易把角色推入港口内陆草坪/广场），
            // 若当前已偏离海面且出现草地/雪地则先回岸，再直接执行 S-curve 掉头沿开放海岸继续巡海。
            bool need_seaward_return = already_at_inland_edge;
            if (!need_seaward_return) {
                if (auto post_cap = ctx.frames->capture(); post_cap.ok()) {
                    const CoastalSceneSegment post_sc =
                        seg_frame(post_cap.value.view());
                    if (post_sc.raw_deep_ocean_ratio < 0.05 &&
                        (post_sc.inland_grass_ratio >= 0.06 || post_sc.inland_snow_ratio >= 0.08)) {
                        need_seaward_return = true;
                    }
                }
            }
            if (need_seaward_return) {
                detail::emit_warn(ctx, "木码头绕行触及内陆边缘，先回岸再执行 S-curve 掉头（禁止深内陆绕桥）");
                (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 1.8, seg_ai, 0.0,
                                                  /*stop_on_pier=*/true);
            } else {
                pull_away_from_close_pier_before_turn();
                detail::emit_warn(ctx, "木码头直绕未通过，禁止深内陆钻行，直接执行 S-curve 掉头沿海岸巡海");
            }
            const OceanSide pre_turn_side = side;
            const bool turned_ok = do_turn_around();
            ensure_post_turn_not_facing_pier_ramp(pre_turn_side);
            if (turned_ok && !ctx.should_stop() && side != OceanSide::None) {
                // R31：掉头后沿新方向贴海推进 1.2s 彻底甩开码头侧壁，避免下一帧仍看到旧码头侧壁再次触发掉头循环。
                const double fwd_ang = -VirtualJoystick::kPi * 0.5;
                const double clear_ang =
                    (side == OceanSide::Left) ? (fwd_ang - 0.14) : (fwd_ang + 0.14);
                (void)walk_coastal_guarded(ctx, stick, nav, clear_ang, 1.20, side, coast_track_offset,
                                           false, false, false, false, 0.0, 0.12, 3, nullptr,
                                           /*stop_on_pier=*/false, seg_ai, false, 0.85,
                                           /*stop_on_inland_terrain=*/true,
                                           /*blind_bridge_terrain_guard=*/true);
            }
            finish_pier_uturn_cooldown(turned_ok, 10.0, 5.5);
            return TickFlow::ContinueTick;
        }
    } else {
        pier_seen_ticks = 0;
    }

    // 3. 全模式前方大面积近距离立体巨石/岩崖死角阻挡判定（严格排除沙滩/白雪/低矮礁石/木码头，
    //    且要求左右两侧均无可通行干沙滩走廊；不在原地转镜拍 walked_prev_tick=false 时跳过检测或清空计时，
    //    彻底杜绝海岸尽头巨石急弯处因间歇 force_pivot 把 close_boulder_sec 清零与误放行沙滩守护回切）：
    const double dt_boulder = std::clamp(now - last_boulder_eval_t, 0.0, 1.10);
    last_boulder_eval_t = now;
    ts.b3d = Close3DBoulderHit{};
    ts.massive_boulder_face = false;
    if (!feet_on_real_pier && pier_state.ahead_px < pier_tuning.ahead_min_px &&
        pier_state.total_px < pier_tuning.total_min_px && now >= stall_grace_until) {
        b3d = detect_close_3d_boulder_block(fv, steer_mask_view, scene.pier_mask_small.view());
        // 复用当前水域掩膜（含 ONNX 海岸分割）复核左右近前走廊的真实海面封堵，
        // 避免黄昏纯 HSV 蓝绿水色失效时将海侧浪花/暖红浅水误计成可绕行干滩。
        const double left_corridor_water = compute_corridor_water_ratio(steer_mask_view, 440, 640, 160, 372);
        const double right_corridor_water = compute_corridor_water_ratio(steer_mask_view, 640, 840, 160, 372);
        const bool both_corridors_blocked = (b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18);
        const bool sea_side_sealed_corridor =
            ((side == OceanSide::Right) && (b3d.left_walkable < 0.18) &&
             (b3d.right_walkable < 0.26) && (right_corridor_water >= 0.10 || b3d.center_rock >= 0.42)) ||
            ((side == OceanSide::Left) && (b3d.right_walkable < 0.18) &&
             (b3d.left_walkable < 0.26) && (left_corridor_water >= 0.10 || b3d.center_rock >= 0.42));
        // 跨光照/黄昏大立体巨石端壁补判：黄昏暗光下整块大岩面 V<=132 使 dark_share 达 0.95~1.00，
        // 依靠立体亮度跨度 v_span>=24、大面积高遮挡居中走廊与两侧无绕行干滩识别端壁，严防光滑低纹理沙滩误判。
        const bool dusk_or_large_boulder =
            (b3d.area_px_720 >= 55000) &&
            (b3d.bbox_w_720 >= 320) &&
            (b3d.bbox_h_720 >= 165) &&
            (b3d.center_rock >= 0.28) &&
            (b3d.v_span >= 24.0) &&
            (b3d.dark_share >= 0.15) &&
            (both_corridors_blocked || sea_side_sealed_corridor);
        // 夜间蓝灰高立体对比度近距巨石补判：
        // 视觉层已基于局部 3D 棱面梯度彻底排除光滑夜间平滩，贴脸蓝灰真岩壁因暗缝切割或斜顶岩鼻偶发在 22k/20% 边缘抖动，
        // 要求两侧走廊全封 (<18%) 且立体亮度跨度 v_span>=36，确保真礁 L/R 双侧稳定命中且平滑滩 0 误判。
        const bool high_contrast_close_rock =
            both_corridors_blocked &&
            (b3d.area_px_720 >= 22000) &&
            (b3d.bbox_w_720 >= 210) &&
            (b3d.bbox_h_720 >= 135) &&
            (b3d.center_rock >= 0.20) &&
            (b3d.v_span >= 36.0) &&
            (b3d.dark_share >= 0.15 && b3d.dark_share <= 0.94);
        // 端点 A 斜顶岩鼻压境识别（一侧大块立体礁石 + 海侧走廊全海无干滩通路）：
        // 仅刷新巨石压力窗与抖动宽限，避免在斜顶岩鼻期间误重按清零 place_history 或令 close_boulder_sec 瞬间跌零，
        // 不单独驱动巨石掉头，确保开阔平滩与木码头绕行 0 误报。
        const bool oblique_rock_nose_pressure =
            both_corridors_blocked &&
            (b3d.area_px_720 >= 28000) &&
            (b3d.v_span >= 36.0) &&
            (((side == OceanSide::Right) && (right_corridor_water >= 0.35)) ||
             ((side == OceanSide::Left) && (left_corridor_water >= 0.35)));
        const bool boulder_wall_hit = b3d.detected || dusk_or_large_boulder || high_contrast_close_rock;
        massive_boulder_face =
            dusk_or_large_boulder &&
            (b3d.area_px_720 >= 85000) &&
            (b3d.center_rock >= 0.45) &&
            (b3d.bbox_w_720 >= 360) &&
            (b3d.bbox_h_720 >= 200);
        const bool center_rock_pressure =
            (b3d.area_px_720 >= 22000) && (b3d.center_rock >= 0.20) &&
            (b3d.bbox_w_720 >= 160) &&
            (b3d.left_walkable < 0.65 && b3d.right_walkable < 0.65);
        if (boulder_wall_hit || oblique_rock_nose_pressure || center_rock_pressure) {
            last_boulder_pressure_t = now;
        }
        std::erase_if(beach_guard_history, [&](const BeachGuardEvent& ev) {
            return (now - ev.wall_time) > 32.0;
        });
        const bool recent_bg_ping_pong = !beach_guard_history.empty();

        const bool boulder_active_tick = (walked_prev_tick || turn_in_place_ticks > 0 || close_boulder_sec > 0.0);
        // 物理真实沿海岸持续前向推进双保险：
        // 1) 当无沙滩守护压力、无 ORB 地标停滞预警、非原地转镜，且最近 2.8s 内经 ORB 实测确认真实前向位移 (>=34px/s)
        //    同时当前陆地仍在持续推进（光流前滚，或高速疾跑超 ±48px 块匹配量程致 shift=0 但 land_mad>=3.0 & mot>=6.0）时，
        //    抑制 massive_boulder_face / front_3d_boulder_press 瞬时打断飞奔角色；
        // 2) 若仅光流持续前滚但尚未拿到 ORB 确认（盲区窗口），将巨石掉头驻留门槛从 1.25s 抬升至 2.20s，
        //    杜绝 1.2s 内误杀疾跑，同时确保真撞上端点 A/B 巨石（光流停滞/地标预警/斜滑回切）仍稳定在 <8.0s 内脱困。
        const bool active_ground_advance =
            (last_step_had_fwd_scroll && (last_land_shift >= 10.0)) ||
            (last_land_mad >= 3.0 && last_scene_motion >= 6.0);
        const bool clean_fwd_flow =
            !recent_bg_ping_pong && !place_warned && (turn_in_place_ticks == 0) &&
            last_step_had_fwd_scroll &&
            ((last_scene_motion >= 4.5 && last_land_shift >= 10.0) ||
             (last_scene_motion >= 2.8 && last_land_shift >= 24.0));
        const bool confirmed_real_coast_cruise =
            !recent_bg_ping_pong && !place_warned && (turn_in_place_ticks == 0) &&
            ((now - last_orb_real_progress_t) <= 2.8) &&
            active_ground_advance;
        const bool front_3d_boulder_press =
            (b3d.detected && b3d.center_rock >= 0.25 && b3d.area_px_720 >= 22000) ||
            high_contrast_close_rock;
        const bool boulder_sliding_pinned =
            boulder_active_tick && !confirmed_real_coast_cruise &&
            (massive_boulder_face ||
             (!clean_fwd_flow && front_3d_boulder_press) ||
             (dusk_or_large_boulder &&
              (!last_step_had_fwd_scroll || recent_bg_ping_pong || close_boulder_sec >= 0.40)));
        const bool boulder_pinned =
            boulder_active_tick &&
            (((last_scene_motion < 4.5 && last_land_shift < 10.0) || place_warned ||
              (turn_in_place_ticks >= 2)) ||
             boulder_sliding_pinned);
        const bool boulder_near_shadow =
            oblique_rock_nose_pressure ||
            (both_corridors_blocked &&
             (b3d.area_px_720 >= 22000) &&
             (b3d.center_rock >= 0.18) &&
             (b3d.v_span >= 24.0));
        if (boulder_wall_hit && boulder_pinned) {
            // 按真实帧间隔累进（限幅 [0.05, 0.45]s），严禁把 10fps 下 3 帧 (0.22s) 虚增 4.5 倍成 1.35s 瞬间误掉头。
            close_boulder_sec += std::clamp(dt_boulder, 0.05, 0.45);
            boulder_miss_grace = 0;
        } else if (close_boulder_sec > 0.0 && boulder_active_tick && !confirmed_real_coast_cruise &&
                   ((boulder_near_shadow && boulder_miss_grace < 3) ||
                    (!boulder_near_shadow && boulder_miss_grace < 1 && !last_step_had_fwd_scroll))) {
            // 边界抖动宽限（1~3 帧）：避免端点 A 斜顶岩鼻期间仅因短时 det=0/center 边缘波动即把已累计计时跌零。
            ++boulder_miss_grace;
            close_boulder_sec = std::max(0.0, close_boulder_sec - dt_boulder * 0.08);
        } else {
            boulder_miss_grace = 0;
            const double decay_rate = boulder_near_shadow ? 0.25 : 0.65;
            close_boulder_sec = std::max(0.0, close_boulder_sec - dt_boulder * decay_rate);
        }
        PETIT_IF_DEBUG(
            if (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.18) {
                PETIT_DBG_LOG(ctx, "[BOULDER] det=" + std::to_string(b3d.detected ? 1 : 0) +
                                       " hit=" + std::to_string(boulder_wall_hit ? 1 : 0) +
                                       " mass=" + std::to_string(massive_boulder_face ? 1 : 0) +
                                       " cruise=" + std::to_string(confirmed_real_coast_cruise ? 1 : 0) +
                                       " area=" + std::to_string(b3d.area_px_720 / 1000) +
                                       "k center=" + std::to_string(static_cast<int>(std::lround(b3d.center_rock * 100.0))) +
                                       "% lw=" + std::to_string(static_cast<int>(std::lround(b3d.left_walkable * 100.0))) +
                                       "% rw=" + std::to_string(static_cast<int>(std::lround(b3d.right_walkable * 100.0))) +
                                       "% lwc=" + std::to_string(static_cast<int>(std::lround(left_corridor_water * 100.0))) +
                                       "% rwc=" + std::to_string(static_cast<int>(std::lround(right_corridor_water * 100.0))) +
                                       "% dark=" + std::to_string(static_cast<int>(std::lround(b3d.dark_share * 100.0))) +
                                       "% mot=" + std::to_string(static_cast<int>(std::lround(last_scene_motion * 10.0))) +
                                       " shift=" + std::to_string(static_cast<int>(std::lround(last_land_shift))) +
                                       " pa=" + std::to_string(pier_state.ahead_px / 1000) +
                                       "k pt=" + std::to_string(pier_state.total_px / 1000) +
                                       "k pf=" + std::to_string(pier_state.under_feet_px / 1000) +
                                       "k bg=" + std::to_string(beach_guard_history.size()) +
                                       " sec=" + std::to_string(static_cast<int>(std::lround(close_boulder_sec * 100.0))) + "cs");
            }
        );
        if ((!scene.on_tidal_flat && scene.tidal_ratio < 0.25) ||
            (now - last_tidal_coral_dodge_t) >= 8.0) {
            tidal_coral_dodge_streak = 0;
        }
        const double required_boulder_sec = clean_fwd_flow ? 2.20 : 1.25;
        if (boulder_wall_hit && boulder_pinned && close_boulder_sec >= required_boulder_sec) {
            close_boulder_sec = 0.0;
            boulder_miss_grace = 0;
            // R79：码头保护盾——若前方/侧前已存在明显木码头/木斜坡像素（且非赶海珊瑚浅滩），
            // 严禁把码头木墙/阴影误判为巨石岩崖触发 180° 掉头，改为直接从陆侧（左/右对称）绕过码头！
            const bool pier_present_guard =
                !on_coral_tidal_flat && side != OceanSide::None &&
                (pier_state.ahead_px >= 8000 || pier_state.total_px >= 14000 ||
                 pier_state.side_front_px >= 9000 || pier_state.under_feet_px >= 2000);
            if (pier_present_guard) {
                const std::string bypass_dir_label =
                    (side == OceanSide::Left) ? "右侧(陆侧)" : "左侧(陆侧)";
                detail::emit_info(ctx, "前方为木码头/木斜坡结构（pa=" +
                                           std::to_string(pier_state.ahead_px / 1000) + "k pt=" +
                                           std::to_string(pier_state.total_px / 1000) +
                                           "k），禁止巨石误掉头，改从" + bypass_dir_label + "绕过……");
                pause_for_pier_action();
                ++res.obstacle_bypass_attempts;
                bool pier_hit_inland_boundary = false;
                const bool bp_ok = bypass_pier_obstacle(
                    ctx, stick, nav, side, coast_track_offset, deadline, eff_feet_px, seg_ai,
                    cfg.effective_continuous_sprint(), &pier_hit_inland_boundary, &shot_throttle, &pier_tuning);
                if (ctx.should_stop()) return TickFlow::BreakLoop;
                pier_bypass_cooldown_until = ctx.clock->now_s() + (bp_ok ? 10.0 : 1.5);
                if (bp_ok) {
                    pier_bypass_fail_streak = 0;
                    pier_cooldown_from_failure = false;
                    ++res.obstacle_bypasses;
                    detail::emit_info(ctx, "已从" + bypass_dir_label + "一次性绕过木桥/码头，继续沿海岸巡航");
                } else {
                    ++pier_bypass_fail_streak;
                    pier_cooldown_from_failure = true;
                    detail::emit_warn(
                        ctx, pier_hit_inland_boundary
                                 ? "巨石护盾下木码头绕行触及内陆边缘失败，拒绝 1.8s 内陆盲步并回岸重检"
                                 : "巨石护盾下木码头绕行失败，拒绝执行 1.8s 无护栏盲步，转交困港恢复");
                    if (pier_hit_inland_boundary && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 1.4, seg_ai,
                                                          0.0, /*stop_on_pier=*/true);
                    }
                    const int trap_rc = try_escape_trapped_on_dock();
                    if (trap_rc == 1) {
                        prev_frame = {};
                        return TickFlow::ContinueTick;
                    }
                    if (trap_rc == 2) return TickFlow::BreakLoop;
                }
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
            // R75：赶海浅滩海葵区内的孤立褐色珊瑚礁石（<140k）不在深海边上；
            // 优先向海侧（深海边方向）短步贴回并越过礁石，既避免在礁石间 180° 打乒乓球，又把角色拉回无礁石的深海边。
            if ((scene.on_tidal_flat || scene.tidal_ratio >= 0.25) &&
                b3d.area_px_720 < 140000 && side != OceanSide::None &&
                tidal_coral_dodge_streak < 2) {
                ++tidal_coral_dodge_streak;
                last_tidal_coral_dodge_t = now;
                detail::emit_info(ctx, "浅滩遇到独立珊瑚礁石（面积 " +
                                           std::to_string(b3d.area_px_720 / 1000) +
                                           "k），向深海边侧移绕开并贴回深海线（不触发 180° 掉头）……");
                const double coral_back_sea = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.75) : (VirtualJoystick::kPi * 0.25);
                const double coral_seaward = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
                const double coral_fwd_sea = (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.65) : (-VirtualJoystick::kPi * 0.35);
                auto coral_step = [&](double ang, double dur, bool stop_lane, bool stop_pier, double mag) {
                    (void)walk_coastal_guarded(ctx, stick, nav, ang, dur, side, 50.0,
                                               false, true, stop_lane, false, 0.0, 0.10, 3, nullptr,
                                               stop_pier, seg_ai, false, mag, false, false);
                };
                coral_step(coral_back_sea, 0.40, false, false, 0.90);
                if (!ctx.should_stop()) coral_step(coral_seaward, 0.85, true, false, 0.95);
                if (!ctx.should_stop()) coral_step(coral_fwd_sea, 0.80, false, true, 0.95);
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
            if (one_way) { res.message = "单程到达巨石崖壁尽头"; return TickFlow::BreakLoop; }
            // 离线地图模式且锚定可信时，向会话动态障碍层上报单次碰撞观察（二次确认后仅持久化单格中心，且受 3x3 豁免区保护）。
            if (nav.active() && nav.has_map_anchor()) {
                const auto cur_pose = nav.pose();
                if (cur_pose.yaw_known && std::isfinite(cur_pose.sigma_xy) && cur_pose.sigma_xy <= 1.2) {
                    const double rad = cur_pose.yaw_deg * nav::kDegToRad;
                    const int obs_gx = static_cast<int>(std::floor(cur_pose.x + std::sin(rad)));
                    const int obs_gy = static_cast<int>(std::floor(cur_pose.y - std::cos(rad)));
                    (void)nav.record_dynamic_obstacle_hit(
                        ctx, obs_gx, obs_gy, /*radius=*/1,
                        nav::ObstacleBlockScope::Session, "coastal_boulder_hit");
                }
            }
            JsonValue shot_meta = JsonValue::object();
            shot_meta.set("area_px_720", b3d.area_px_720);
            shot_meta.set("center_rock", b3d.center_rock);
            shot_meta.set("scene_motion", last_scene_motion);
            detail::emit_shot(ctx, "stuck", "boulder_3d", "boulder_3d", &shot_meta);
            detail::emit_info(ctx, "前方持续受阻于近距离大面积立体巨石/岩崖（面积 " +
                                       std::to_string(b3d.area_px_720 / 1000) + "k，居中遮挡 " +
                                       std::to_string(static_cast<int>(std::lround(b3d.center_rock * 100.0))) +
                                       "%），自动退步转视角优雅掉头……");
            do_turn_around();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
    } else {
        close_boulder_sec = 0.0;
        boulder_miss_grace = 0;
    }
    // 旧版纯 1D 无 ONNX 启发式仅作兼容回退。
    if (!use_contour_2d && !scene.from_onnx && pier_state.total_px < 2500 &&
        has_ahead_boulder_wall(fv, steer_mask_view)) {
        if (++boulder_streak >= 4) {
            if (one_way) { res.message = "单程到达礁石尽头"; return TickFlow::BreakLoop; }
            detail::emit_info(ctx, "1D 兼容模式连续 4 拍检测到前方礁石墙，执行 S-curve 掉头");
            do_turn_around();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
    } else {
        boulder_streak = 0;
    }
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
