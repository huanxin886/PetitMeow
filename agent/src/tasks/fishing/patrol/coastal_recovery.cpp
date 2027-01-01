#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/common/vision/mask_ops.hpp"
#include "petit/json_lite.hpp"
#include "petit/services/dialogue_service.hpp"

namespace petit::patrol_internal {

const char* coastal_side_cn(OceanSide sd) noexcept {
    if (sd == OceanSide::Left) return "左侧";
    if (sd == OceanSide::Right) return "右侧";
    return "探测中";
}

bool verify_coastal_entry_main_world_hud(TaskContext& ctx,
                                         NetworkReconnectGuard& net_guard,
                                         PatrolFishingResult& res) {
    const double hud_deadline = ctx.clock->now_s() + 3.0;
    bool hud_ok = false;
    Image last_entry_frame;
    services::ServiceContext sctx = detail::make_service_context(ctx);
    services::DialogueService dlg_svc{};
    services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
    dlg_policy.pause_on_dialogue_choice = false;
    dlg_policy.tap_while_typing = true;
    for (int i = 0; i < 2 && !hud_ok; ++i) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已手动停止";
            return false;
        }
        auto cap = ctx.frames->capture();
        if (cap.ok() && !cap.value.empty()) {
            last_entry_frame = cap.value.clone();
            const ImageView fv = cap.value.view();
            // 入口先清理角落「跳过」（如沐雪季引导遮罩，右上角 HUD 会透出但触控被遮罩吞掉）与每日播报气泡。
            if (const auto skip_pt = find_corner_skip_button(ctx, fv); skip_pt.has_value()) {
                detail::emit_info(ctx, "入口检测到引导/赛季遮罩「跳过」按钮，先点击跳过 (" +
                                           std::to_string(skip_pt->x) + "," + std::to_string(skip_pt->y) + ")");
                (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                ctx.clock->sleep_s(0.65);
                if (auto post = ctx.frames->capture();
                    post.ok() && !post.value.empty() && detail::is_main_world_hud(ctx, post.value.view())) {
                    hud_ok = true;
                    break;
                }
            } else if (detail::is_main_world_hud(ctx, fv)) {
                hud_ok = true;
                break;
            }
            // 入口兼容每日播报（「鹊可」奶油气泡 / 每日星光播报）：经会话级 DialogueService 统一评估，
            // 命中时先点完再二次校验主世界 HUD。
            perception::FramePerception fp;
            fp.reset_for_frame(fv, static_cast<std::uint64_t>(i + 1));
            const auto dlg_v = dlg_svc.evaluate(fp, sctx, dlg_policy, ctx.clock->now_s());
            if (dlg_v.has_dialogue() || has_broadcast_ocr_keyword(ctx, fv)) {
                detail::emit_info(ctx, "入口检测到每日播报/对话气泡，先自动点完退出后再校验主世界 HUD……");
                (void)recover_from_accidental_dialogue(ctx, nullptr, 15.0, /*relock_pitch_after=*/false, &fv);
                if (auto post = ctx.frames->capture();
                    post.ok() && !post.value.empty() && detail::is_main_world_hud(ctx, post.value.view())) {
                    hud_ok = true;
                    break;
                }
            }
        }
        if (i == 0 && ctx.clock->now_s() < hud_deadline) {
            ctx.clock->sleep_s(std::min(0.35, hud_deadline - ctx.clock->now_s()));
        }
    }
    if (!hud_ok && !last_entry_frame.empty() && !ctx.should_stop()) {
        const auto nr = net_guard.check_and_recover(ctx, last_entry_frame.view(), nullptr, false);
        if (nr.recovered()) {
            hud_ok = true;
        } else if (!nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return false;
        }
    }
    if (!hud_ok) {
        res.ok = false;
        res.message = "未进入主世界，请先运行「启动并进入星布谷地」";
        detail::emit_warn(ctx, res.message);
        return false;
    }
    return true;
}

bool is_loading_transition_frame(const ImageView& fv) {
    return common::sample_splash_frame_stats(fv, /*step_divisor=*/60).is_black_or_white(0.72);
}

void CoastalPatrolSession::stop_cruise_timing(RouteResult outcome) {
    cruise_time.finish(ctx.should_stop() ? RouteResult::Cancelled : outcome);
    cruise_active = false;
}

bool CoastalPatrolSession::observed_cruise(const std::function<bool()>& drive) {
    const double nav_t0 = ctx.clock->now_s();
    auto attempt = !cruise_active ? route_metrics.measure(RoutePhase::Navigation) : RouteMetrics::Span{};
    const bool commanded = drive();
    coastal_nav_sum_s += std::max(0.0, ctx.clock->now_s() - nav_t0);
    ++coastal_nav_steps;
    if (!commanded) {
        attempt.dismiss();
        stop_cruise_timing(RouteResult::Failed);
    } else if (!cruise_active && stick.is_moving()) {
        cruise_time = std::move(attempt);
        cruise_active = true;
    } else if (!cruise_active) {
        attempt.finish(ctx.should_stop() ? RouteResult::Cancelled : RouteResult::Ok);
    } else if (!stick.is_moving()) {
        stop_cruise_timing();
    }
    return commanded;
}

void CoastalPatrolSession::apply_locked_side(OceanSide new_side) {
    side = new_side;
    if (new_side != OceanSide::None) {
        last_known_side = new_side;
    }
    coastal_tracker.reset(side);
}

void CoastalPatrolSession::reset_after_turnaround_common(double now_s) {
    last_turn_t = now_s;
    lost_coast_streak = 0;
    horizon_return_streak = 0;
    horizon_return_cooldown_until = -1e9;
    close_boulder_sec = 0.0;
    boulder_miss_grace = 0;
    last_boulder_pressure_t = -1e9;
    stall_grace_until = now_s + 1.5;
    place_history.clear();
    place_warned = false;
    place_reseated_since_progress = false;
    place_reseat_wall_t = -1e9;
    post_reseat_fwd_count = 0;
    beach_guard_history.clear();
    last_step_had_fwd_scroll = false;
    progress_since_last_bg = false;
    prev_raw_ocean_dist_px.reset();
    last_coastal_seg_raw.reset();
    invalidate_seg_reuse();
    fish_cand_gate.reset_full_detect_timer();
}

void CoastalPatrolSession::reset_stall_motion_counters(double now_s) {
    last_motion_t = now_s;
    walk_yaw_accum_dx = 0.0;
    joy_zero_shift_ticks = 0;
    joy_reseated_since_move = false;
    stall_ticks = 0;
    last_confirmed_fwd_progress_t = now_s;
    place_reseated_since_progress = false;
    place_reseat_wall_t = -1e9;
    post_reseat_fwd_count = 0;
    lowres_anchors.clear();
    lowres_stall_streak = 0;
    last_lowres_sample_t = -1e9;
}

bool CoastalPatrolSession::execute_closed_loop_corner_slide(const char* log_prefix) {
    if (side == OceanSide::None || ctx.should_stop()) {
        return false;
    }
    ++corner_slide_streak;
    last_corner_slide_t = ctx.clock->now_s();
    detail::emit_info(
        ctx, std::string(log_prefix) + "（第 " + std::to_string(corner_slide_streak) +
                 "/3 次，视觉闭环微转滑出，保持原巡海方向且严禁丢海）");
    stick.release_camera(TouchReleaseReason::SharpTurn);
    stick.release_move(TouchReleaseReason::SharpTurn);
    sync_sprint_rearm_on_stick_drop();

    const double step_turn_px = (side == OceanSide::Left) ? 115.0 : -115.0;
    constexpr int kMaxCornerTurnSteps = 3;
    bool on_tidal_after_turn = false;
    for (int t_i = 0; t_i < kMaxCornerTurnSteps && !ctx.should_stop(); ++t_i) {
        if (stick.drag_camera(step_turn_px, 0.0, 4, 0.015, false)) {
            if (nav.active()) nav_trk.pending_cam_dx += step_turn_px;
        }
        ctx.clock->sleep_s(0.05);
        if (ctx.should_stop()) return false;
        auto sc_cap = ctx.frames->capture();
        if (!sc_cap.ok() || sc_cap.value.empty()) break;
        const CoastalSceneSegment sc = seg_frame(sc_cap.value.view());
        on_tidal_after_turn = (sc.tidal_ratio >= 0.25 || sc.on_tidal_flat);
        const Image surf = (sc.ocean.ocean_ratio >= 0.02)
                               ? extend_ocean_with_surf(sc_cap.value.view(), sc.ocean.mask_small.view(),
                                                        sc.pier_mask_small.view())
                               : Image{};
        const ImageView mv = surf.empty() ? sc.ocean.mask_small.view() : surf.view();
        const CoastlineAnalysis ca = analyze_coastline(mv, side, coast_track_offset);
        const double deep_aw =
            sc.raw_deep_mask_small.empty()
                ? ca.ahead_corridor_water_ratio
                : analyze_coastline(sc.raw_deep_mask_small.view(), side, coast_track_offset).ahead_corridor_water_ratio;
        const double min_turn_oc = on_tidal_after_turn ? 0.08 : 0.14;
        // 前方深水/走廊水墙清开 (<22%)、海面视野逼近安全下限（宽浅滩 8%/干沙 14%）或临近草/雪边界即停转，防甩丢海面。
        if ((ca.ahead_corridor_water_ratio < 0.22 && deep_aw < 0.22) ||
            sc.ocean.ocean_ratio < min_turn_oc ||
            sc.inland_grass_ratio >= 0.24 || sc.inland_snow_ratio >= 0.28) {
            break;
        }
    }
    if (ctx.should_stop()) return false;

    // 沿转正后的正前方 (-PI/2) 稳步滑出 1.05s（扣除每拍分割耗时后实迈 ~3-4 步越过海角顶点），
    // 全程开启 stop_if_ocean_lost + stop_on_inland_terrain + stop_on_pier，仅实迈 >=0.40s 且未遇阻/失海方判成功。
    double walked_s = 0.0;
    const double min_walk_oc = on_tidal_after_turn ? 0.05 : 0.08;
    const auto sr = walk_coastal_guarded(
        ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 1.05, side, coast_track_offset,
        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/true,
        min_walk_oc, 0.18, 3, &walked_s, /*stop_on_pier=*/true, seg_ai, false, 0.92, true, false);
    const bool ok =
        sr != GuardWalkStatus::Stopped && sr != GuardWalkStatus::Stalled &&
        sr != GuardWalkStatus::Pier && walked_s >= 0.40;
    if (ok) {
        // 滑出后清空 P/PD 残余墙滞并注入 2.0s 防回弹迟滞，防止下一帧立刻被向海势场拽回原凸角。
        pure_yaw_pd.reset();
        pure_yaw_pd.notify_wall_escape(2.0);
        last_pure_yaw_t = ctx.clock->now_s();
    }
    return ok;
}

bool CoastalPatrolSession::refresh_frame_sprint_state(CoastalTickState& ts,
                                                      bool allow_tap,
                                                      bool* out_tapped_sprint) {
    bool vis_spr = false;
    bool fired = false;
    update_continuous_sprint(ts.fv, allow_tap, ts.pier_early_warning, vis_spr, fired);
    ts.frame_vis_sprinting_known = true;
    ts.frame_vis_sprinting = vis_spr;
    if (out_tapped_sprint != nullptr) *out_tapped_sprint = fired;
    return fired;
}

fishing_core::PatrolNetAction CoastalPatrolSession::apply_network_and_sync_pause(const NetworkRecoveryResult& nr) {
    const auto act = fishing_core::apply_patrol_network_result(
        nr, res, session_interrupted, network_fatal_triggered);
    if (act == fishing_core::PatrolNetAction::Recovered) {
        no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
        hud_missing_since = -1.0;
        hud_no_ocean_since = -1.0;
    }
    return act;
}

TickFlow CoastalPatrolSession::apply_network_check_flow(const NetworkRecoveryResult& nr,
                                                        bool reset_lost_streaks) {
    const auto act = apply_network_and_sync_pause(nr);
    if (act == fishing_core::PatrolNetAction::Abort) {
        return TickFlow::BreakLoop;
    }
    if (act == fishing_core::PatrolNetAction::Recovered) {
        if (reset_lost_streaks) {
            lost_coast_streak = 0;
            unknown_side_scan_fails = 0;
        }
        (void)lock_top_down_pitch(ctx, stick, 4);
        last_pitch_t = ctx.clock->now_s();
        prev_frame = {};
        last_coastal_seg_raw.reset();
        place_history.clear();
        stall_grace_until = last_pitch_t + 2.0;
        if (nav.active()) nav_trk.reset(last_pitch_t);
        return TickFlow::ContinueTick;
    }
    return TickFlow::NextStep;
}

bool CoastalPatrolSession::apply_visit_reset_flow(const char* trigger_label,
                                                  const char* recovery_failed_msg,
                                                  double pier_cooldown_s,
                                                  TickFlow& out_flow) {
    const auto vr = try_coastal_visit_reset(trigger_label, /*reset_no_catch_after=*/false);
    if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
        if (pier_cooldown_s > 0.0) {
            pier_bypass_cooldown_until = ctx.clock->now_s() + pier_cooldown_s;
            pier_cooldown_from_failure = false;
        }
        prev_frame = {};
        last_coastal_seg_raw.reset();
        out_flow = TickFlow::ContinueTick;
        return true;
    }
    if (vr == CoastalVisitResetOutcome::Stopped || vr == CoastalVisitResetOutcome::GoalReached) {
        out_flow = TickFlow::BreakLoop;
        return true;
    }
    if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
        res.ok = false;
        session_interrupted = true;
        res.error_code = "VISIT_RECOVERY_FAILED";
        res.interrupt_reason = "visit_recovery_failed";
        res.message = recovery_failed_msg;
        detail::emit_warn(ctx, res.message);
        out_flow = TickFlow::BreakLoop;
        return true;
    }
    return false;
}

void CoastalPatrolSession::record_map_nav_outcome(MapCoastNavOutcome outcome) {
    if (outcome == MapCoastNavOutcome::NotRun || ctx.should_stop()) return;
    if (outcome == MapCoastNavOutcome::RanArrived) {
        map_nav_fail_streak = 0;
        return;
    }
    ++map_nav_fail_streak;
    // 阈值原来是 2，但真机上「缓存岛图死算到达岸格但实拍未见海面」很常见：
    // 雪地/沙滩/冬季浅色水都会让 map 包算出一个假岸点，连拉黑两个就凑满 2 次，
    // 于是整轮被当成「游戏重启」终结（实测 21 分钟 13 条就断在这里）。
    // 地图只是辅助手段，它失败不等于游戏掉了：给足 4 次机会，期间继续靠纯视觉巡海。
    if (map_nav_fail_streak < 2) {
        detail::emit_warn(ctx, "地图返海未抵达（第 " + std::to_string(map_nav_fail_streak) +
                                   " 次），保留 20s 冷却后再试一次");
        return;
    }
    // 连续 4 次都给出站人看不到海的岸点，说明这份离线岛图在当前区域不可信
    // （雪地/码头/冬季浅色水反复命中假岸）。继续用只会把时间耗在来回寻路上。
    // 本局停用地图导航降级到纯视觉寻海；真正的掉线另有判据（连续 90s 无 HUD 且视野无深海）。
    map_nav_disabled = true;
    map_nav_fail_streak = 0;
    detail::emit_warn(ctx, "地图返海连续 2 次未见海面，本局停用地图导航，改纯视觉寻海");
}

MapCoastNavOutcome CoastalPatrolSession::run_map_nav_to_coast(const char* reason_msg, bool ignore_cooldown) {
    const double now_nav = ctx.clock->now_s();
    if (!use_map_enabled || map_nav_disabled) return MapCoastNavOutcome::NotRun;
    if (!eff_auto_nav_to_coast || eff_patrol_minutes < 0.10 || ctx.should_stop()) {
        return MapCoastNavOutcome::NotRun;
    }
    if (!ignore_cooldown && (now_nav - last_map_nav_coast_t) < 45.0) {
        return MapCoastNavOutcome::NotRun;
    }
    const double rem_s = std::max(0.0, deadline - now_nav);
    if (rem_s < 8.0) {
        return MapCoastNavOutcome::NotRun;
    }
    last_map_nav_coast_t = now_nav;
    stop_cruise_timing();
    stick.release_move();
    nav_trk.flush_yaw();
    bool touched_world = false;
    if (eff_use_cached_map && !nav.active()) {
        touched_world = true;
        (void)ensure_island_map_ready(
            ctx, nav, "coastal_fishing", nav_opt, /*require_valid_ocean=*/true, &auto_map_init_tried);
    }
    const double coast_timeout_s = std::min(80.0, std::max(8.0, rem_s * 0.55));
    const bool allow_m_fallback = (eff_patrol_minutes >= 0.50);
    if (!nav.active() && !allow_m_fallback) {
        const MapCoastNavOutcome early =
            touched_world ? MapCoastNavOutcome::RanNotArrived : MapCoastNavOutcome::NotRun;
        record_map_nav_outcome(early);
        return early;
    }
    detail::emit_info(ctx, reason_msg);
    auto navigation_timing = route_metrics.measure(RoutePhase::Navigation);
    const double map_nav_t0 = ctx.clock->now_s();
    const auto cn = nav.navigate_to_coast(ctx, stick, coast_timeout_s, allow_m_fallback);
    const double map_nav_s = std::max(0.0, ctx.clock->now_s() - map_nav_t0);
    funnel.record_stage_s(FunnelStage::PatrolNav, map_nav_s);
    PETIT_DBG_LOG(ctx, "[TELEM][NAV] algo=coastal mode=map_nav ms=" +
                           std::to_string(static_cast<int>(std::lround(map_nav_s * 1000.0))) +
                           " arrived=" + std::to_string(cn.arrived ? 1 : 0));
    navigation_timing.finish(ctx.should_stop() ? RouteResult::Cancelled
                                               : (cn.arrived ? RouteResult::Ok : RouteResult::Failed));
    detail::emit_info(ctx, cn.arrived ? "地图寻路已返回海岸，切回纯视觉+ONNX 巡海算法"
                                      : ("地图寻路返海未完全到位：" + cn.message));
    (void)lock_top_down_pitch(ctx, stick, 4);
    const double after_t = ctx.clock->now_s();
    last_pitch_t = after_t;
    last_map_nav_coast_t = after_t;
    prev_frame = {};
    invalidate_seg_reuse();
    fish_cand_gate.reset_full_detect_timer();
    place_history.clear();
    place_warned = false;
    place_reseated_since_progress = false;
    place_reseat_wall_t = -1e9;
    post_reseat_fwd_count = 0;
    lost_coast_streak = 0;
    low_raw_ocean_ticks = 0;
    stall_ticks = 0;
    boulder_streak = 0;
    close_boulder_sec = 0.0;
    boulder_miss_grace = 0;
    last_boulder_pressure_t = -1e9;
    last_step_had_fwd_scroll = false;
    last_orb_real_progress_t = -1e9;
    progress_since_last_bg = false;
    turn_in_place_ticks = 0;
    glide_until = -1e9;
    stall_grace_until = after_t + 2.0;
    prev_ahead_x.reset();
    smoothed_bearing_deg.reset();
    cruise_yaw_ctrl.reset();
    beach_guard_streak = 0;
    beach_guard_history.clear();
    unknown_side_scan_fails = 0;
    side = OceanSide::None;
    if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
        const auto post_sc = seg_frame(post_cap.value.view());
        const ImageView deep_v =
            post_sc.raw_deep_mask_small.empty() ? post_sc.ocean.mask_small.view() : post_sc.raw_deep_mask_small.view();
        const OceanSide post_side = detect_ocean_side(deep_v);
        if (post_sc.raw_deep_ocean_ratio >= 0.05 && post_side != OceanSide::None) {
            side = post_side;
        }
    }
    coastal_tracker.reset(side);
    coast_patrol_use_map_nav = false;
    nav_trk.reset(after_t);
    const MapCoastNavOutcome outcome =
        (cn.arrived || side != OceanSide::None) ? MapCoastNavOutcome::RanArrived
                                                : MapCoastNavOutcome::RanNotArrived;
    record_map_nav_outcome(outcome);
    return outcome;
}

void CoastalPatrolSession::safe_stow_rod_for_abort(const ImageView* latest_frame) {
    stop_cruise_timing();
    stick.release_all(TouchReleaseReason::Interact);
    if (cfg.patrol_only || ctx.should_stop()) return;
    if (latest_frame != nullptr && !latest_frame->empty()) {
        (void)detail::stow_rod_if_equipped(ctx, *latest_frame);
        return;
    }
    if (auto c = ctx.frames->capture(); c.ok() && !c.value.empty()) {
        (void)detail::stow_rod_if_equipped(ctx, c.value.view());
    }
}

CoastalVisitResetOutcome CoastalPatrolSession::try_coastal_visit_reset(const char* trigger_label,
                                                                       bool reset_no_catch_after) {
    if (!cfg.patrol_only && eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
        return CoastalVisitResetOutcome::GoalReached;
    }
    if (ctx.clock->now_s() >= deadline) {
        return CoastalVisitResetOutcome::GoalReached;
    }
    if (ctx.should_stop()) {
        return CoastalVisitResetOutcome::Stopped;
    }
    if (!cfg.enable_visit_unstuck) {
        return CoastalVisitResetOutcome::Unavailable;
    }
    if (cfg.patrol_only) {
        if ((ctx.clock->now_s() - last_visit_reset_t) < 90.0) {
            return CoastalVisitResetOutcome::QuotaExhausted;
        }
    } else if (visit_reset_used_since_catch) {
        return CoastalVisitResetOutcome::QuotaExhausted;
    }

    dock_trap_failures.reset();
    auto nc_pause = no_catch_timer.pause_scope(ctx.clock);
    stop_cruise_timing();
    stick.release_all(TouchReleaseReason::Interact);
    nav_trk.flush_yaw();
    detail::emit_warn(ctx, std::string("海岸巡逻触发深度脱卡拜访回家复位（原因：") + trigger_label +
                               "），本段共享 1 次复位额度，上鱼后恢复……");

    nav::UnstuckConfig vcfg{};
    vcfg.enable_visit_unstuck = true;
    vcfg.visit_star_code = cfg.visit_star_code;
    vcfg.max_attempts = 1;
    vcfg.cooldown_s = 0.0;
    nav::UnstuckState vstate{};
    const UnstuckResult ur =
        try_unstuck_recovery(ctx, &stick, nav.active() ? &nav : nullptr, vcfg, vstate);

    if (ctx.should_stop()) {
        return CoastalVisitResetOutcome::Stopped;
    }
    if (ctx.clock->now_s() >= deadline) {
        return CoastalVisitResetOutcome::GoalReached;
    }
    if (!ur.recovered) {
        // 拜访失败时仅施加 30s 短退避，不永久烧毁单段额度，避免偶发 UI 漏点导致永远无法回家。
        last_visit_reset_t = ctx.clock->now_s() - 60.0;
        detail::emit_warn(ctx, "拜访回家复位未能完成：" + ur.message);
        return CoastalVisitResetOutcome::RecoveryFailed;
    }
    visit_reset_used_since_catch = true;
    last_visit_reset_t = ctx.clock->now_s();

    // 一次性出码头直承快路径：若拜访回家内部已完成标准大码头出港并锁定海侧（ur.exited_dock_to_coast），
    // 直接复用已对齐的背离码头朝向与俯视角，严禁重跑 360° 扫海把朝向转回码头，并同步施加码头脱离冷却。
    const bool direct_dock_handoff =
        ur.exited_dock_to_coast && (ur.dock_exit_side != OceanSide::None);
    if (!direct_dock_handoff) {
        (void)lock_top_down_pitch(ctx, stick, 4);
    }
    side = direct_dock_handoff ? ur.dock_exit_side : OceanSide::None;
    unknown_side_scan_fails = 0;
    unknown_side_first_lost_t = -1e9;
    lost_coast_streak = 0;
    horizon_return_streak = 0;
    horizon_return_cooldown_until = -1e9;
    map_nav_disabled = !use_map_enabled;
    map_nav_fail_streak = 0;
    hud_missing_since = -1.0;
    hud_no_ocean_since = -1.0;
    prev_frame = {};
    invalidate_seg_reuse();
    fish_cand_gate.reset_full_detect_timer();
    place_history.clear();
    beach_guard_history.clear();
    prev_ahead_x.reset();
    smoothed_bearing_deg.reset();
    cruise_yaw_ctrl.reset();
    pure_yaw_pd.reset();
    last_pure_yaw_t = -1e9;

    if (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
        if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
            const ImageView pfv = pc.value.view();
            if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(pfv, *ctx.mapper)) {
                (void)detail::ensure_rod_equipped(ctx, pfv);
            }
            if (!direct_dock_handoff) {
                const CoastalSceneSegment psc = seg_frame(pfv);
                const ImageView p_deep = psc.raw_deep_mask_small.empty()
                                             ? psc.ocean.mask_small.view()
                                             : psc.raw_deep_mask_small.view();
                if (psc.ocean.ocean_ratio >= 0.06 || psc.raw_deep_ocean_ratio >= 0.045) {
                    side = detect_ocean_side(p_deep);
                    if (side == OceanSide::None) {
                        side = detect_ocean_side(psc.ocean.mask_small.view());
                    }
                }
            }
        }
    }
    if (side == OceanSide::None && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
        OceanSide scanned = OceanSide::None;
        if (scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/false, scanned, coast_track_offset, seg_ai) ||
            (!ctx.should_stop() && ctx.clock->now_s() < deadline &&
             scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned, coast_track_offset, seg_ai))) {
            side = scanned;
        }
    }
    if (side == OceanSide::None && use_map_enabled && eff_auto_nav_to_coast &&
        !ctx.should_stop() && ctx.clock->now_s() < deadline) {
        (void)run_map_nav_to_coast("拜访回家复位后使用地图寻路返回海岸……", /*ignore_cooldown=*/true);
        if (side == OceanSide::None && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            OceanSide scanned = OceanSide::None;
            if (scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned, coast_track_offset, seg_ai)) {
                side = scanned;
            }
        }
    }

    if (ctx.should_stop()) {
        return CoastalVisitResetOutcome::Stopped;
    }
    if (ctx.clock->now_s() >= deadline) {
        return CoastalVisitResetOutcome::GoalReached;
    }
    if (side == OceanSide::None) {
        detail::emit_warn(ctx, "拜访回家复位后仍未重新定位到海岸");
        return CoastalVisitResetOutcome::CoastNotFoundAfterReset;
    }

    const double recovered_t = ctx.clock->now_s();
    last_known_side = side;
    coastal_tracker.reset(side);
    coast_patrol_use_map_nav = false;
    last_pitch_t = recovered_t;
    stall_grace_until = recovered_t + 2.0;
    if (ur.exited_dock_to_coast) {
        // 刚完成一次性出码头，同步施加 10s 绕桥冷却与 6s 桥尾保护期（对齐开局直出港契约），防回头再被大码头吸回。
        pier_bypass_cooldown_until = std::max(pier_bypass_cooldown_until, recovered_t + 10.0);
        pier_post_uturn_grace_until = std::max(pier_post_uturn_grace_until, recovered_t + 6.0);
        pier_cooldown_from_failure = false;
    }
    if (nav.active()) nav_trk.reset(recovered_t);
    // 必须先在 pause_depth_>0 期间吸收内部 try_unstuck_recovery 累加的 route_metrics.paused_s()，
    // 再结束本地暂停作用域，防止脱卡时长被双重扣减。
    no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
    nc_pause.resume(recovered_t);
    if (reset_no_catch_after || no_catch_timer.expired(recovered_t)) {
        no_catch_timer.reset(recovered_t);
        detail::emit_info(ctx, std::string("拜访回家复位并重新锁定海岸（海面在") + coastal_side_cn(side) +
                                   "），无鱼获计时已重置，继续巡海钓鱼");
    } else {
        detail::emit_info(ctx, std::string("拜访回家复位并重新锁定海岸（海面在") + coastal_side_cn(side) +
                                   "），继续巡海钓鱼");
    }
    return CoastalVisitResetOutcome::RecoveredToCoast;
}

NoCatchCheckOutcome CoastalPatrolSession::check_no_catch_timeout(const ImageView* latest_frame) {
    no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
    if (cfg.patrol_only || !no_catch_timer.enabled()) {
        return NoCatchCheckOutcome::Continue;
    }
    // 目标优先原则：达到目标上鱼数或总时长时优先按正常完成收尾，绝不误判为无鱼获异常失败。
    if (eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
        res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
        detail::emit_info(ctx, "已满足停止条件（" + res.message + "），海岸巡海钓鱼安全收尾");
        return NoCatchCheckOutcome::StopGoal;
    }
    const double now_nc = ctx.clock->now_s();
    if (now_nc >= deadline) {
        return NoCatchCheckOutcome::StopGoal;
    }
    if (!no_catch_timer.expired(now_nc)) {
        return NoCatchCheckOutcome::Continue;
    }

    const auto vr = try_coastal_visit_reset("连续无鱼获超时", /*reset_no_catch_after=*/true);
    if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
        return NoCatchCheckOutcome::Recovered;
    }
    if (vr == CoastalVisitResetOutcome::GoalReached) {
        return NoCatchCheckOutcome::StopGoal;
    }
    if (vr == CoastalVisitResetOutcome::Stopped) {
        return NoCatchCheckOutcome::StopAbort;
    }

    if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
        abort_with_error(latest_frame, "VISIT_RECOVERY_FAILED", "visit_recovery_failed",
                         "海岸巡逻自动钓鱼异常停止：连续 " + std::to_string(cfg.no_catch_stop_minutes) +
                             " 分钟未有鱼获且拜访回家复位失败");
    } else if (vr == CoastalVisitResetOutcome::CoastNotFoundAfterReset) {
        abort_with_error(latest_frame, "COAST_SEARCH_FAILED", "coast_search_failed",
                         "海岸巡逻自动钓鱼异常停止：连续 " + std::to_string(cfg.no_catch_stop_minutes) +
                             " 分钟未有鱼获，拜访回家复位后未找到海岸");
    } else {
        abort_with_error(latest_frame, "NO_CATCH_TIMEOUT", "no_catch_timeout",
                         "海岸巡逻自动钓鱼异常停止：连续 " + std::to_string(cfg.no_catch_stop_minutes) +
                             " 分钟未有鱼获" + (visit_reset_used_since_catch ? "（已复位一次）" : ""));
    }
    return NoCatchCheckOutcome::StopAbort;
}

void CoastalPatrolSession::abort_with_error(const ImageView* latest_frame,
                                            const char* err_code,
                                            const char* interrupt_reason,
                                            std::string msg,
                                            bool try_stow_rod) {
    if (try_stow_rod) {
        safe_stow_rod_for_abort(latest_frame);
    } else {
        stop_cruise_timing();
        stick.release_all(TouchReleaseReason::Interact);
    }
    res.ok = false;
    session_interrupted = true;
    res.error_code = err_code;
    res.interrupt_reason = interrupt_reason;
    res.message = std::move(msg);
    detail::emit_warn(ctx, res.message);
}

void CoastalPatrolSession::reset_after_coast_relock(OceanSide new_side, double grace_s) {
    side = new_side;
    last_known_side = side;
    coast_patrol_use_map_nav = false;
    unknown_side_scan_fails = 0;
    unknown_side_first_lost_t = -1e9;
    lost_coast_streak = 0;
    horizon_return_streak = 0;
    horizon_return_cooldown_until = -1e9;
    stall_ticks = 0;
    quick_stall_streak = 0;
    place_history.clear();
    place_warned = false;
    prev_frame = {};
    route_recast.reset();
    coastal_tracker.reset(side);
    invalidate_seg_reuse();
    fish_cand_gate.reset_full_detect_timer();
    if (grace_s > 0.0) stall_grace_until = ctx.clock->now_s() + grace_s;
    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
}

bool CoastalPatrolSession::try_lost_coast_backoff_rescan(bool startup_land_veto) {
    if (lost_coast_stop_retry_used || ctx.should_stop() || (deadline - ctx.clock->now_s()) < 3.0) {
        return false;
    }
    const OceanSide fallback_side = (side != OceanSide::None)
                                        ? side
                                        : ((last_known_side != OceanSide::None) ? last_known_side : OceanSide::Right);

    const auto dock_status = try_escape_large_harbor_dock(startup_land_veto, /*require_dock_confirm=*/true);
    if (dock_status == coastal::LargeDockEscapeStatus::Escaped) {
        lost_coast_stop_retry_used = true;
        return true;
    }
    if (dock_status == coastal::LargeDockEscapeStatus::Stopped) {
        return false;
    }

    detail::emit_info(ctx, "安全停止前先后退 1.5s 并原地重扫海面，排查是否被木码头/岩石遮挡视野……");
    const auto retry = run_lost_coast_stop_retry(
        lost_coast_stop_retry_used,
        [&]() { return ctx.should_stop() || ctx.clock->now_s() >= deadline; },
        [&](double backoff_s) {
            stick.release_camera(TouchReleaseReason::SharpTurn);
            stick.release_move(TouchReleaseReason::SharpTurn);
            const double rem_s = std::max(0.0, deadline - ctx.clock->now_s());
            const double dur_s = std::min(backoff_s, rem_s);
            if (dur_s > 0.05) {
                (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, dur_s, fallback_side,
                                           coast_track_offset, false, false, false, false, 0.06, 0.12, 3,
                                           nullptr, false, seg_ai);
            }
            return !ctx.should_stop() && ctx.clock->now_s() < deadline;
        },
        [&](bool raised) -> OceanSide {
            OceanSide probe_side = fallback_side;
            const bool locked = scan_360_in_place(ctx, stick, nav, deadline, raised, probe_side,
                                                  coast_track_offset, seg_ai, /*require_turn=*/false,
                                                  /*deep_confirm_min=*/0.040, nullptr, /*max_sweep_s=*/6.0,
                                                  /*force_scan_sign=*/0.0, startup_land_veto);
            return (locked && probe_side != OceanSide::None) ? probe_side : OceanSide::None;
        },
        kLostCoastStopRetryBackoffS);
    if (!retry.recovered || retry.side == OceanSide::None) {
        return false;
    }
    reset_after_coast_relock(retry.side, 2.0);
    detail::emit_info(ctx, std::string("后退 1.5s 重扫成功重新锁定海岸（海面在") + coastal_side_cn(side) + "），继续巡逻");
    return true;
}

int CoastalPatrolSession::try_escape_trapped_on_dock() {
    // 返回: 0=未触发/未脱困, 1=已脱困应continue, 2=任务停止应break
    if (ctx.should_stop() || ctx.clock->now_s() >= deadline) return 2;
    // 绕行/斜退已改变位置：只用结束后的抓帧，禁止复用入绕时的甲板数据。
    const auto trap_cap = ctx.frames->capture();
    const double observed_s = ctx.clock->now_s();
    std::optional<PierObstacleState> post_failure;
    double trap_grass_ratio = 0.0;
    double trap_snow_ratio = 0.0;
    if (trap_cap.ok() && !trap_cap.value.empty()) {
        const CoastalSceneSegment trap_sc =
            seg_frame(trap_cap.value.view());
        post_failure = analyze_pier_obstacle(trap_sc.pier_mask_small.view());
        trap_grass_ratio = trap_sc.inland_grass_ratio;
        trap_snow_ratio = trap_sc.inland_snow_ratio;
    }
    if (ctx.should_stop() || ctx.clock->now_s() >= deadline) return 2;
    if (!dock_trap_failures.record_failed_bypass(
            post_failure ? &*post_failure : nullptr, observed_s)) return 0;
    const bool trapped_on_large_dock_deck =
        post_failure && (post_failure->under_feet_px >= coastal::kLargeDockEnterUnderFeetPx ||
                         post_failure->near_feet_px >= coastal::kLargeDockEnterNearFeetPx);
    if (trap_grass_ratio >= 0.24 || trap_snow_ratio >= 0.24 || trapped_on_large_dock_deck) {
        const auto v_out =
            try_coastal_visit_reset(trapped_on_large_dock_deck ? "大码头受困回本岛固定出港" : "木码头连续受困脱困",
                                    /*reset_no_catch_after=*/false);
        if (v_out == CoastalVisitResetOutcome::RecoveredToCoast) {
            pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
            pier_cooldown_from_failure = false;
            prev_frame = {};
            return 1;
        }
        if (v_out == CoastalVisitResetOutcome::Stopped ||
            v_out == CoastalVisitResetOutcome::GoalReached) {
            return 2;
        }
        if (v_out == CoastalVisitResetOutcome::RecoveryFailed) {
            // 返航未实证时仍可能在好友星球，禁止继续后退扫海、掉头或抛竿。
            res.ok = false;
            session_interrupted = true;
            res.error_code = "VISIT_RECOVERY_FAILED";
            res.interrupt_reason = "visit_recovery_failed";
            res.message = "木码头受困且拜访回家复位未能完成，海岸巡逻安全停止";
            detail::emit_warn(ctx, res.message);
            return 2;
        }
    }
    lost_coast_stop_retry_used = false;
    if (try_lost_coast_backoff_rescan()) {
        pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
        pier_cooldown_from_failure = false;
        prev_frame = {};
        return 1;
    }
    return 0;
}

} // namespace petit::patrol_internal
