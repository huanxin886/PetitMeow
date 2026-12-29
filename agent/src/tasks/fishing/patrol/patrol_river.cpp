#include "patrol_internal.hpp"
#include "../aim/aim_r24_guards.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include "petit/common/vision/motion_observability.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/network_recovery.hpp"
#include "petit/pond.hpp"
#include "petit/route_metrics.hpp"
#include "petit/async_catch_settler.hpp"
#include "petit/task_recovery.hpp"

namespace petit {

using namespace patrol_internal;

PatrolFishingResult run_river_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    AsyncCatchSettler::ScopedDrain async_drain(ctx.async_catch_settler);
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    RouteMetrics route_metrics(ctx, "PetitRiverFishing");

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    fishing_core::ScopedStickStopProbe stick_stop_probe(stick, ctx);
    VisionHysteresisGuard vision_hysteresis;
    vision_hysteresis.reset(ctx.clock->now_s());

    // 统一起步：若启用「地图寻路到开始点」或「初始化导航点」，先标定或导航至河钓开始点后立即停止地图寻路。
    if (cfg.effective_map_nav_to_start() || cfg.init_start_point) {
        nav::StartPointNavConfig sp_cfg{};
        sp_cfg.map_nav_to_start = cfg.effective_map_nav_to_start();
        sp_cfg.init_start_point = cfg.init_start_point;
        sp_cfg.auto_nav_to_coast = false;
        sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
        sp_cfg.timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
        sp_cfg.task_tag = "river_fishing";
        sp_cfg.island_id = cfg.island_id;
        sp_cfg.auto_jump = cfg.auto_jump;
        sp_cfg.seek_white_line_on_arrival = (cfg.nav_mode == "white_line");
        sp_cfg.route_material = cfg.route_material.empty() ? "white_line" : cfg.route_material;
        sp_cfg.custom_hsv = cfg.custom_hsv;
        sp_cfg.use_onnx = cfg.use_onnx;
        sp_cfg.sunrise = cfg.sunrise;
        sp_cfg.sunset = cfg.sunset;
        (void)nav::navigate_to_task_start_point(ctx, stick, sp_cfg);
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已停止河道巡逻钓鱼";
            return res;
        }
    }
    if (cfg.nav_mode == "white_line") {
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
        pond_cfg.enable_sprint = false;
        return run_pond_fishing(ctx, pond_cfg);
    }

    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav::apply_checkpoint_density(nav::parse_map_checkpoint_density(cfg.map_checkpoint_density), nav_opt);
    nav_opt.use_cached_map = (cfg.nav_mode == "map_patrol");
    nav_opt.island_id = cfg.island_id;
    nav_opt.auto_jump_on_prompt = cfg.auto_jump;
    if (cfg.nav_mode == "map_patrol") {
        (void)nav.try_attach(ctx, "river_fishing", nav_opt);
    }
    nav.set_auto_jump_on_prompt(cfg.auto_jump);
    nav::NavIdleGuard nav_idle_guard{&nav};
    (void)lock_top_down_pitch(ctx, stick);

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    TemporalIlluminantEMA ema(0.08, 0.15);
    const double start_t = ctx.clock->now_s();
    detail::HudFootprintsClaimState fp_state{};
    fp_state.configure_scheduler(cfg.footprints_schedule, start_t);
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "river");
    double river_find_t0 = start_t;
    bool river_startup_fp_checked = false;
    double last_river_fp_poll_t = -1e9;
    const bool use_custom_stop = cfg.custom_stop;
    const int eff_max_catches = cfg.effective_max_catches();
    const double eff_patrol_minutes = fishing_core::resolve_patrol_effective_minutes(cfg);
    const double deadline = start_t + std::max(1.0, eff_patrol_minutes * 60.0);
    const bool one_way = (cfg.patrol_mode == "one_way");
    double last_hb_t = start_t;
    PatrolTickGuardState guard_state{};
    NetworkReconnectGuard net_guard{};
    detail::emit_info(ctx, "开始河流巡逻钓鱼（步行禁疾跑）：模式=" + std::string(one_way ? "单程" : "往返") +
                               "，时长=" +
                               (((use_custom_stop && cfg.custom_max_duration_minutes <= 0.0) ||
                                 (!use_custom_stop && cfg.patrol_minutes <= 0.0))
                                    ? std::string("不限(24h兜底)")
                                    : (std::to_string(static_cast<int>(std::lround(eff_patrol_minutes))) + "分钟")) +
                               "，目标=" + (eff_max_catches > 0 ? (std::to_string(eff_max_catches) + "条") : std::string("不限")));

    fishing_core::PatrolSessionStats session_stats{"river_fishing", "river", {}, start_t, 0, 0, 0};
    bool session_interrupted = false;
    bool network_fatal_triggered = false;
    detail::FishSessionMetricGuard session_guard(
        ctx, "river_fishing", "river", start_t, [&]() {
            return fishing_core::make_patrol_session_end_metric(res, session_stats);
        });
    session_stats.session_id = session_guard.session_id();

    OceanSide side = OceanSide::None;
    int lost_streak = 0;
    int beach_streak = 0;
    int stall_ticks = 0;
    int fish_confirm_streak = 0;
    std::optional<Point> river_fish_confirm_pt;
    auto clear_river_fish_confirm = [&]() {
        fish_confirm_streak = 0;
        river_fish_confirm_pt.reset();
    };
    double last_pitch_t = start_t;
    double last_motion_t = start_t;
    double skip_fish_until = 0.0;
    RiverPatrolStallGuard stall_guard{};
    stall_guard.note_progress(start_t);
    Image prev_frame;
    NavMotionTracker nav_trk;
    nav_trk.init(nav, start_t);

    auto reset_after_recovery = [&](bool reset_streaks) {
        (void)lock_top_down_pitch(ctx, stick, 3);
        last_pitch_t = ctx.clock->now_s();
        prev_frame = {};
        if (reset_streaks) {
            lost_streak = 0;
            stall_ticks = 0;
        }
        clear_river_fish_confirm();
        nav_trk.reset(last_pitch_t);
    };

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        if (eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            res.message = (use_custom_stop ? "已达自定义目标上鱼数（" : "已达目标上鱼数（") +
                          std::to_string(res.total_catches) + " 条）";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        bool did_nav_recovery = false;
        bool nav_did_discrete_step = false;
        bool commanded_walk = false;
        double walk_angle = -VirtualJoystick::kPi * 0.5;
        double walk_mag = 0.0;
        nav_trk.begin_tick(cap.value, now);

        bool call_dismissed = false;
        const auto ga = run_patrol_tick_guards(
            ctx, stick, cfg, fv, now, net_guard, guard_state, res,
            session_interrupted, network_fatal_triggered, "河流巡逻",
            /*check_rod_before_stamina=*/true, &call_dismissed);
        if (call_dismissed) clear_river_fish_confirm();
        if (ga == PatrolGuardAction::Abort) break;
        if (ga == PatrolGuardAction::RecoveredNet || ga == PatrolGuardAction::RecoveredOverlay) {
            reset_after_recovery(/*reset_streaks=*/(ga == PatrolGuardAction::RecoveredNet));
            continue;
        }
        if (ga == PatrolGuardAction::Continue) {
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            clear_river_fish_confirm();
            nav_trk.reset(last_pitch_t);
            continue;
        }
        if (ga == PatrolGuardAction::RodEquipped) {
            prev_frame = {};
            clear_river_fish_confirm();
            continue;
        }
        (void)ema.update(fv);
        if (cfg.auto_claim_footprints && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
            (!river_startup_fp_checked || (now - last_river_fp_poll_t) >= 3.0)) {
            const FootprintsBoundaryKind boundary =
                river_startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
            river_startup_fp_checked = true;
            last_river_fp_poll_t = now;
            const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, fv, fp_state, boundary);
            res.footprints_claimed = fp_state.total_claimed;
            if (fp_r.triggered && !ctx.should_stop()) {
                stick.release_move();
                if (!fp_r.returned_to_hud) {
                    res.message = "足迹领奖后未能确认返回主世界 HUD，安全停止河流巡逻";
                    session_interrupted = true;
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                reset_after_recovery(/*reset_streaks=*/false);
                continue;
            }
        }
        if (now - last_hb_t >= 15.0) {
            last_hb_t = now;
            detail::emit_info(ctx, "沿河巡逻中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s）：上鱼 " + std::to_string(res.total_catches) +
                                       " / 抛竿 " + std::to_string(res.casts_attempted) +
                                       " / 鱼影 " + std::to_string(res.fish_sighted) +
                                       " / 掉头 " + std::to_string(res.turnarounds));
        }

        // 0. NavSession 区域护栏（#166）：漂出 river_fishing 允许区时优先 A* 回位。
        bool out_of_zone = false;
        if (nav.active()) {
            const nav::Pose2D pose = nav.pose();
            out_of_zone = nav.has_zone_constraints("river_fishing") &&
                          !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "river_fishing");
            if (out_of_zone && !nav_trk.prev_out_of_zone) {
                nav_trk.recovery_cooldown_until = -1e9;
                nav_trk.recovery_stalls = 0;
            }
            nav_trk.prev_out_of_zone = out_of_zone;
            if (out_of_zone && now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "river_fishing",
                                                nav.is_stalled(), lost_streak >= 6,
                                                /*out_of_zone_only=*/(lost_streak < 6),
                                                nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_streak = 0;
                        stall_ticks = 0;
                    }
                    prev_frame = {};
                    clear_river_fish_confirm();
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
        }

        if (now - last_pitch_t >= 12.0) {
            last_pitch_t = now;
            if (stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true)) {
                clear_river_fish_confirm();
                prev_frame = {};
                continue;
            }
        }

        const Vec3f* ref_ptr = ema.has_ref() ? &ema.ref_bgr() : nullptr;
        const auto rv = segment_river_water(fv, ref_ptr);
        if (rv.rejected_map_overlay) {
            clear_river_fish_confirm();
            ctx.clock->sleep_s(0.4);
            continue;
        }
        if (rv.rejected_coastal_beach) {
            clear_river_fish_confirm();
            if (++beach_streak >= 4) {
                detail::emit_info(ctx, "检测到前方偏向海滩水域，转向回找河岸");
                if (stick.drag_camera(220.0, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, 220.0);
                }
                beach_streak = 0;
            }
            ctx.clock->sleep_s(0.15);
            continue;
        }
        beach_streak = 0;

        if (rv.river_ratio >= 0.025) {
            lost_streak = 0;
            if (side == OceanSide::None) side = detect_ocean_side(rv.mask_small.view());
            if (stall_guard.exploring(now)) {
                // #1534：连续目标尝试失败未产生抛竿时短暂走离原地探索新视野，避免反复锁定同一不可达鱼。
                skip_fish_until = std::max(skip_fish_until, stall_guard.skip_until(now));
            }
            const bool can_scan_fish = !out_of_zone && (now >= skip_fish_until);
            const FishDetectorOnnx* river_fish_ai =
                (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                    ? &ctx.coastal_ai->fish
                    : nullptr;
            auto search_timing = can_scan_fish ? route_metrics.measure(RoutePhase::FishSearch) : RouteMetrics::Span{};
            const double river_det_t0 = ctx.clock->now_s();
            const auto fishes = can_scan_fish
                                    ? detect_river_fish_shadows(fv, *ctx.mapper, &rv,
                                                                ctx.fish_detector, cfg.use_onnx,
                                                                cfg.target_quality, river_fish_ai)
                                    : std::vector<FishShadow>{};
            const double river_det_s = std::max(0.0, ctx.clock->now_s() - river_det_t0);
            if (can_scan_fish) funnel.record_stage_s(FunnelStage::Recognition, river_det_s);
            search_timing.finish();
            if (!fishes.empty()) {
                const auto matched_fish = detail::update_river_fish_confirm_streak(
                    fish_confirm_streak, river_fish_confirm_pt, fishes, ctx.mapper->scale());
                if (!matched_fish.has_value()) {
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    prev_frame = {};
                    ctx.clock->sleep_s(0.08);
                    continue;
                }
                const double river_find_s = std::max(0.0, ctx.clock->now_s() - river_find_t0);
                funnel.record_stage_s(FunnelStage::FindFish, river_find_s);
                PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=river find_ms=" +
                                       std::to_string(static_cast<int>(std::lround(river_find_s * 1000.0))) +
                                       " det_ms=" +
                                       std::to_string(static_cast<int>(std::lround(river_det_s * 1000.0))) +
                                       " xy=(" + std::to_string(matched_fish->cx) + "," +
                                       std::to_string(matched_fish->cy) + ") n=" + std::to_string(fishes.size()));
                res.fish_sighted += static_cast<int>(fishes.size());
                clear_river_fish_confirm();
                stick.release_camera(TouchReleaseReason::Interact);
                stick.release_move(TouchReleaseReason::Interact);
                if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);
                FishShadow river_target = *matched_fish;
                auto reacquire_fn = [&](const ImageView& rf) {
                    return detect_river_fish_shadows(rf, *ctx.mapper, nullptr,
                                                     ctx.fish_detector, cfg.use_onnx, cfg.target_quality,
                                                     river_fish_ai);
                };
                // #1534 (a7d38362) & #1532 (2e2856a8)：移除抛竿前多轮居中转镜等待，避免拖慢锁定与丢鱼。
                double river_aim_cam_dx = 0.0;
                const std::optional<double> river_body_heading = std::nullopt;
                auto river_water_mask_fn = [&](const ImageView& rf) -> Image {
                    return segment_river_water(rf, ref_ptr).mask_small;
                };
                const bool direct_escape = stall_guard.force_direct_cast(ctx.clock->now_s());
                if (direct_escape) {
                    detail::emit_info(ctx, "河流连续靠岸或定位未取得进展，本竿跳过靠岸，在当前站位直接瞄准抛竿");
                } else {
                    const auto ap = approach_fish_in_topdown_view(
                        ctx, stick, river_target, reacquire_fn, river_water_mask_fn,
                        /*trigger_dist_720=*/195.0, /*ideal_dist_720=*/168.0, /*max_steps=*/5, &river_aim_cam_dx);
                    if (!ap.reacquired && ap.steps_taken > 0) {
                        const double now_ap_fail = ctx.clock->now_s();
                        if (stall_guard.note_failure(now_ap_fail)) {
                            skip_fish_until = std::max(skip_fish_until, stall_guard.skip_until(now_ap_fail));
                        }
                        detail::emit_info(ctx, "河岸靠鱼后目标鱼影消失，跳过无效瞄准并计入零抛竿逃生守卫");
                        if (!ctx.should_stop() && std::abs(river_aim_cam_dx) >= 15.0) {
                            (void)stick.drag_camera(-river_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
                        }
                        prev_frame = {};
                        nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                }
                const int est_river_dist = static_cast<int>(std::lround(
                    estimate_topdown_fish_dist_720(*ctx.mapper, {river_target.cx, river_target.cy})));
                detail::emit_info(ctx, "两帧确认 " + std::to_string(fishes.size()) + " 条河鱼影，俯视估距 " +
                                           std::to_string(est_river_dist) + "px，瞄准鱼身 (" +
                                           std::to_string(river_target.cx) + "," +
                                           std::to_string(river_target.cy) + ")……");
                const double river_cycle_t0 = ctx.clock->now_s();
                const int r_casts_before = res.casts_attempted;
                const int r_catches_before = res.total_catches;
                const int r_esc_before = session_stats.escaped;
                const int r_bite_to_before = session_stats.bite_timeouts;
                const int r_reel_to_before = session_stats.reel_timeouts;
                bool timeout_retry_used = false;
                bool any_aim_invoked = false;
                FishAttemptResult f_res = FishAttemptResult::Missed;
                for (;;) {
                    aim_internal::reset_last_aim_diag_snapshot();
                    f_res = [&]() {
                        PETIT_OP_SPAN(common::OpCategory::Action, "fish_attempt");
                        return attempt_fish_with_stamina_retry(
                            ctx, stick, cfg, illum, res, guard_state.last_call_check_t, river_target,
                            /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                            /*cancel_down=*/false, side, reacquire_fn,
                            /*guard_competitor=*/false, {}, 1e18, &river_aim_cam_dx,
                            {}, {}, river_water_mask_fn, &session_stats, river_body_heading);
                    }();
                    const auto last_aim = aim_internal::get_last_aim_diag_snapshot();
                    if (last_aim.invoked) {
                        any_aim_invoked = true;
                    }
                    // #1532 (2e2856a8 + 59fc2a70)：首次纯瞄准超时后优先用最近一次瞄准目标中心重锁同一鱼影再试一次。
                    if (f_res == FishAttemptResult::Missed &&
                        res.casts_attempted == r_casts_before &&
                        should_retry_river_aim_timeout(/*is_missed_no_cast=*/true, timeout_retry_used, last_aim) &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        timeout_retry_used = true;
                        const FishShadow retry_seed = build_timeout_retry_target(river_target, last_aim);
                        detail::emit_info(ctx, "河钓鱼影瞄准超时（timeout），按最近目标位 (" +
                                                   std::to_string(retry_seed.cx) + "," +
                                                   std::to_string(retry_seed.cy) + ") 重新确认同一鱼影后再试一次");
                        const auto refreshed = reacquire_nearby_fish(
                            ctx, retry_seed, reacquire_fn, nullptr, kReacquireFishRadiusPx720,
                            /*max_frames=*/3, /*interval_s=*/0.15);
                        if (refreshed.has_value()) {
                            river_target = refreshed->fish;
                            continue;
                        }
                    }
                    break;
                }
                const double now_attempt_done = ctx.clock->now_s();
                if (res.casts_attempted > r_casts_before || res.total_catches > r_catches_before || any_aim_invoked) {
                    stall_guard.note_progress(now_attempt_done);
                } else if (stall_guard.note_failure(now_attempt_done)) {
                    skip_fish_until = std::max(skip_fish_until, stall_guard.skip_until(now_attempt_done));
                }
                record_patrol_fish_cycle_metrics(
                    ctx, funnel, "river", f_res, std::max(0, res.casts_attempted - r_casts_before),
                    std::max(0, session_stats.escaped - r_esc_before) +
                        std::max(0, session_stats.reel_timeouts - r_reel_to_before),
                    std::max(0, session_stats.bite_timeouts - r_bite_to_before),
                    /*detail_miss_funnel=*/true, river_cycle_t0, start_t, /*emit_periodic=*/true);
                river_find_t0 = ctx.clock->now_s();
                if (f_res == FishAttemptResult::StaminaStop) {
                    res.message = "河钓体力耗尽且无法自动补食，安全停止";
                    session_interrupted = true;
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                if (f_res == FishAttemptResult::Aborted) {
                    if (!ctx.should_stop()) {
                        if (auto ac = ctx.frames->capture(); ac.ok() && !ac.value.empty()) {
                            const auto nr = net_guard.check_and_recover(ctx, ac.value.view(), &stick, false);
                            const auto na = fishing_core::apply_patrol_network_result(
                                nr, res, session_interrupted, network_fatal_triggered);
                            if (na == fishing_core::PatrolNetAction::Recovered) {
                                reset_after_recovery(/*reset_streaks=*/true);
                                continue;
                            }
                        }
                    }
                    if (!res.ok || (!ctx.should_stop() && ctx.clock->now_s() < deadline)) {
                        session_interrupted = true;
                    }
                    break;
                }
                if (f_res == FishAttemptResult::Caught && nav.active()) nav.notify_event_completed();
                if (!ctx.should_stop()) {
                    if (std::abs(river_aim_cam_dx) >= 15.0) {
                        (void)stick.drag_camera(-river_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
                    }
                    (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                    (void)lock_top_down_pitch(ctx, stick, 3);
                    last_pitch_t = ctx.clock->now_s();
                    if (f_res == FishAttemptResult::Caught && cfg.auto_claim_footprints &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                        (eff_max_catches <= 0 || res.total_catches < eff_max_catches)) {
                        bool fp_triggered = false;
                        if (!fishing_core::claim_footprints_after_catch(
                                ctx, fp_state, res.footprints_claimed, &fp_triggered)) {
                            res.message = "钓获后足迹领奖未能确认返回主世界 HUD，安全停止河流巡逻";
                            session_interrupted = true;
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                        if (fp_triggered && !ctx.should_stop()) {
                            (void)lock_top_down_pitch(ctx, stick, 3);
                            last_pitch_t = ctx.clock->now_s();
                        }
                    }
                }
                last_hb_t = ctx.clock->now_s();
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
                continue;
            }
            if (can_scan_fish && fish_confirm_streak > 0) {
                // 两帧确认中途失鱼：记录失败以配合零抛竿逃生守卫。
                if (stall_guard.note_failure(now)) {
                    skip_fish_until = std::max(skip_fish_until, stall_guard.skip_until(now));
                }
            }
            clear_river_fish_confirm();

            if (nav.active()) nav.publish_state("patrol_river", std::nullopt, {}, false);
            const auto bank = analyze_coastline(rv.mask_small.view(), side, cfg.offset_px_720);
            if (bank.steer_err_x_720.has_value()) {
                const double err = *bank.steer_err_x_720;
                const double pivot_thresh = stick.is_multitouch() ? 240.0 : 195.0;
                if (std::abs(err) > pivot_thresh) {
                    stick.release_move();
                    const double dx = std::clamp(err * 0.42, -260.0, 260.0);
                    if (stick.drag_camera(dx, 0.0, 4, 0.015, false) && nav.active()) {
                        nav_trk.pending_cam_dx += dx;
                    }
                } else {
                    if (stick.walk_forward(1.0)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 1.0;
                    }
                    if (std::abs(err) > 34.0) {
                        const double dx = std::clamp(err * 0.28, -145.0, 145.0);
                        if (stick.drag_camera(dx, 0.0, 3, 0.012, true) && nav.active()) {
                            nav_trk.pending_cam_dx += dx;
                        }
                    }
                }
            } else if (stick.walk_forward(1.0)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
            }
        } else {
            clear_river_fish_confirm();
            ++lost_streak;
            if (lost_streak == 6) {
                const auto nr = net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false);
                const auto na = fishing_core::apply_patrol_network_result(
                    nr, res, session_interrupted, network_fatal_triggered);
                if (na == fishing_core::PatrolNetAction::Abort) break;
                if (na == fishing_core::PatrolNetAction::Recovered) {
                    reset_after_recovery(/*reset_streaks=*/true);
                    continue;
                }
            }
            if (nav.active() && !did_nav_recovery && lost_streak >= 6 &&
                now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                nav_trk.flush_yaw();
                bool arrived = false;
                const double river_nav_t0 = ctx.clock->now_s();
                const bool nav_ran = nav::try_nav_shore_recovery(
                    ctx, stick, nav, cap.value, nav_trk.prev_frame, "river_fishing",
                    nav.is_stalled(), /*target_missing=*/true,
                    /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived);
                const double river_nav_s = std::max(0.0, ctx.clock->now_s() - river_nav_t0);
                if (nav_ran) {
                    funnel.record_stage_s(FunnelStage::PatrolNav, river_nav_s);
                    PETIT_DBG_LOG(ctx, "[TELEM][NAV] algo=river mode=shore_recovery ms=" +
                                           std::to_string(static_cast<int>(std::lround(river_nav_s * 1000.0))) +
                                           " arrived=" + std::to_string(arrived ? 1 : 0));
                    if (arrived) {
                        lost_streak = 0;
                        stall_ticks = 0;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
            if (lost_streak >= 10) {
                if (one_way) { res.message = "单程河道结束"; break; }
                stick.release_move();
                if (stick.drag_camera(220.0, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, 220.0);
                }
                ++res.turnarounds;
                detail::emit_info(ctx, "丢失河面视野，掉头寻河（累计 " + std::to_string(res.turnarounds) + " 次）");
                lost_streak = 0;
                nav_did_discrete_step = true;
            } else if (stick.walk_forward(1.0)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
            }
        }

        if (cfg.auto_jump && JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
        }

        if (!prev_frame.empty() && (now - last_motion_t) >= 0.40) {
            common::MotionObservabilityConfig river_mcfg{};
            river_mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
            river_mcfg.enable_far_band = true;
            river_mcfg.stale_max_abs_diff = 0.0f;
            const common::MotionEvidence river_me =
                common::evaluate_motion_evidence(prev_frame.view(), fv, {}, river_mcfg);
            bool freeze_river_anchor = false;
            if (river_me.verdict == common::MotionVerdict::Unobservable ||
                river_me.verdict == common::MotionVerdict::CaptureStale) {
                freeze_river_anchor = ((now - last_motion_t) < 4.0);
            } else if (river_me.verdict == common::MotionVerdict::ConfirmedStationary) {
                if (++stall_ticks >= 5) {
                    if (recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv).was_blocked) {
                        guard_state.last_dlg_check_t = ctx.clock->now_s();
                        last_pitch_t = guard_state.last_dlg_check_t;
                        stall_ticks = 0;
                        prev_frame = {};
                        nav_trk.reset(guard_state.last_dlg_check_t);
                        continue;
                    }
                    if (one_way) { res.message = "单程遇阻结束"; session_interrupted = true; break; }
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.9, 0.65);
                    nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.9, 0.65);
                    const double turn_dx = (side == OceanSide::Left) ? -240.0 : 240.0;
                    (void)stick.drag_camera(turn_dx, 0.0, 4, 0.015, false);
                    nav::record_cam_drag_yaw(nav, turn_dx);
                    side = (side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                    ++res.turnarounds;
                    detail::emit_info(ctx, "河岸遇阻掉头（累计 " + std::to_string(res.turnarounds) + " 次）");
                    stall_ticks = 0;
                    nav_did_discrete_step = true;
                }
            } else {
                stall_ticks = 0;
            }
            if (!freeze_river_anchor) {
                prev_frame = cap.value.clone();
                last_motion_t = now;
            }
        } else if (prev_frame.empty()) {
            prev_frame = cap.value.clone();
            last_motion_t = now;
        }

        nav_trk.end_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                         std::move(cap.value), ctx.clock->now_s());
        ctx.clock->sleep_s(0.12);
    }

    nav_trk.flush_final(ctx.clock->now_s());
    res.footprints_claimed = fp_state.total_claimed;
    const bool emit_funnel = (funnel.casts() > 0 || funnel.verify_rejects() > 0);
    const std::string funnel_summary =
        emit_funnel ? funnel.format_summary_cn(ctx.clock->now_s() - start_t) : std::string{};
    if (emit_funnel) {
        funnel.emit_summary_metric(ctx, "PetitRiverFishing");
    }
    fishing_core::finalize_patrol_session(
        ctx, stick, res, session_guard, session_interrupted, network_fatal_triggered,
        use_custom_stop ? "已达自定义最长时长" : "河流巡逻时长到期", funnel_summary);
    return res;
}

} // namespace petit
