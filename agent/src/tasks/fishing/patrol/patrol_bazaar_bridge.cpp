#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

#include "petit/async_catch_settler.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/network_recovery.hpp"
#include "petit/route_metrics.hpp"
#include "petit/task_recovery.hpp"

namespace petit {

using namespace patrol_internal;

PatrolFishingResult run_bazaar_bridge_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    AsyncCatchSettler::ScopedDrain async_drain(ctx.async_catch_settler);
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    RouteMetrics route_metrics(ctx, "PetitBazaarBridgeFishing");

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    fishing_core::ScopedStickStopProbe stick_stop_probe(stick, ctx);
    VisionHysteresisGuard vision_hysteresis;
    vision_hysteresis.reset(ctx.clock->now_s());
    // 星空街市采用被动接入（allow_initial_map_open=false），绝不误开/污染家园岛缓存地图。
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = (cfg.nav_mode == "map_patrol");
    nav_opt.island_id = cfg.island_id;
    nav_opt.allow_initial_map_open = false;
    if (cfg.nav_mode == "map_patrol") {
        (void)nav.try_attach(ctx, "bazaar_fishing", nav_opt);
    }
    nav::NavIdleGuard nav_idle_guard{&nav};

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    const double start_t = ctx.clock->now_s();
    const bool use_custom_stop = cfg.custom_stop;
    const int eff_max_catches = cfg.effective_max_catches();
    const double eff_patrol_minutes = fishing_core::resolve_patrol_effective_minutes(cfg);
    const double deadline = start_t + std::max(1.0, eff_patrol_minutes * 60.0);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x720 = (static_cast<double>(safe.w) * 0.5) / s;
    const std::string dur_str =
        ((use_custom_stop && cfg.custom_max_duration_minutes <= 0.0) ||
         (!use_custom_stop && cfg.patrol_minutes <= 0.0))
            ? std::string("不限(24h兜底)")
            : (std::to_string(static_cast<int>(std::lround(eff_patrol_minutes))) + "分钟");
    detail::emit_info(ctx, "开始星空街市绕桥钓鱼：时长=" + dur_str +
                               "，目标=" + (eff_max_catches > 0 ? (std::to_string(eff_max_catches) + "条") : std::string("不限")) +
                               "，竞争避让=" + std::string(cfg.avoid_competition ? "开" : "关"));

    fishing_core::PatrolSessionStats session_stats{"bazaar_bridge_fishing", "bazaar_bridge", {}, start_t, 0, 0, 0};
    detail::NoCatchAlertTracker bazaar_no_catch_alert("bazaar_bridge_fishing", "bazaar_bridge");
    bazaar_no_catch_alert.start(start_t, route_metrics.paused_s());
    bool session_interrupted = false;
    bool network_fatal_triggered = false;
    detail::FishSessionMetricGuard session_guard(
        ctx, "bazaar_bridge_fishing", "bazaar_bridge", start_t, [&]() {
            return fishing_core::make_patrol_session_end_metric(res, session_stats);
        });
    session_stats.session_id = session_guard.session_id();

    int spot_idx = 0, catches_at_spot = 0, misses_at_spot = 0;
    PatrolTickGuardState guard_state{};
    guard_state.last_dlg_check_t = start_t;
    NetworkReconnectGuard net_guard{};
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "bazaar");
    double bazaar_find_t0 = start_t;

    auto step_and_rec = [&](double angle, double mag, double dur) {
        auto navigation_timing = route_metrics.measure(RoutePhase::Navigation);
        const double nav_t0 = ctx.clock->now_s();
        (void)stick.step_move(angle, mag, dur);
        nav::record_kinematic_step(nav, angle, mag, dur);
        funnel.record_stage_s(FunnelStage::PatrolNav, std::max(0.0, ctx.clock->now_s() - nav_t0));
    };

    auto advance_spot = [&]() {
        stick.release_move();
        if (spot_idx == 0) {
            step_and_rec(0.0, 1.0, 1.8);
        } else if (spot_idx == 1) {
            step_and_rec(VirtualJoystick::kPi, 1.0, 0.9);
            step_and_rec(-VirtualJoystick::kPi * 0.5, 1.0, 2.2);
            (void)stick.drag_camera(360.0, 0.0, 6, 0.015, false);
            nav::record_cam_drag_yaw(nav, 360.0);
            step_and_rec(0.0, 1.0, 0.9);
        } else if (spot_idx == 2) {
            step_and_rec(VirtualJoystick::kPi, 1.0, 1.8);
        } else {
            step_and_rec(0.0, 1.0, 0.9);
            step_and_rec(-VirtualJoystick::kPi * 0.5, 1.0, 2.2);
            (void)stick.drag_camera(360.0, 0.0, 6, 0.015, false);
            nav::record_cam_drag_yaw(nav, 360.0);
            step_and_rec(VirtualJoystick::kPi, 1.0, 0.9);
        }
        spot_idx = (spot_idx + 1) % 4;
        catches_at_spot = 0;
        misses_at_spot = 0;
        ++res.turnarounds;
        if (nav.active()) nav.publish_state("bazaar_fishing", std::nullopt, {}, false);
        detail::emit_info(ctx, "切换至街市桥角点位 " + std::to_string(spot_idx + 1) + "/4（累计换点 " +
                                   std::to_string(res.turnarounds) + " 次）");
    };

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        bazaar_no_catch_alert.sync_paused_total(route_metrics.paused_s());
        bazaar_no_catch_alert.tick(ctx, ctx.clock->now_s());
        if (eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            res.message = (use_custom_stop ? "已达自定义目标上鱼数（" : "已达目标上鱼数（") +
                          std::to_string(res.total_catches) + " 条）";
            break;
        }
        if (nav.active()) {
            nav.poll_overrides();
            nav.publish_state("bazaar_fishing", std::nullopt, {}, false);
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        const auto ga = run_patrol_tick_guards(
            ctx, stick, cfg, fv, now, net_guard, guard_state, res,
            session_interrupted, network_fatal_triggered, "街市钓鱼", /*check_rod_before_stamina=*/false);
        if (ga == PatrolGuardAction::Abort) break;
        if (ga == PatrolGuardAction::RecoveredNet || ga == PatrolGuardAction::RecoveredOverlay) {
            (void)lock_top_down_pitch(ctx, stick, 3);
            if (ga == PatrolGuardAction::RecoveredNet) misses_at_spot = 0;
            continue;
        }
        if (ga == PatrolGuardAction::Continue || ga == PatrolGuardAction::RodEquipped) continue;

        double ratio = 0.0;
        const Image canal = segment_bazaar_canal(fv, &ratio);
        if (ratio < 0.04) {
            const auto nr = net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false);
            const auto na = fishing_core::apply_patrol_network_result(
                nr, res, session_interrupted, network_fatal_triggered);
            if (na == fishing_core::PatrolNetAction::Abort) break;
            if (na == fishing_core::PatrolNetAction::Recovered) {
                (void)lock_top_down_pitch(ctx, stick, 3);
                misses_at_spot = 0;
                continue;
            }
            advance_spot();
            continue;
        }

        if (cfg.avoid_competition && detail::two_frame_competitor_check(ctx, fv, canal.view(), 0.11)) {
            ++res.competitor_switches;
            detail::emit_warn(ctx, "检测到同侧河道有其他玩家下竿，换点避让（累计 " +
                                       std::to_string(res.competitor_switches) + " 次）");
            advance_spot();
            continue;
        }

        const FishDetectorOnnx* bazaar_fish_ai =
            (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                ? &ctx.coastal_ai->fish
                : nullptr;
        auto search_timing = route_metrics.measure(RoutePhase::FishSearch);
        const double bazaar_det_t0 = ctx.clock->now_s();
        const auto fishes = detect_bazaar_canal_fish(fv, *ctx.mapper,
                                                     ctx.fish_detector, cfg.use_onnx, bazaar_fish_ai);
        const double bazaar_det_s = std::max(0.0, ctx.clock->now_s() - bazaar_det_t0);
        funnel.record_stage_s(FunnelStage::Recognition, bazaar_det_s);
        search_timing.finish();
        std::optional<FishShadow> chosen;
        for (const auto& f : fishes) {
            const double x720 = 640.0 + ((f.cx - safe.x) / s - center_x720);
            const double y720 = (f.cy - safe.y) / s;
            if (bazaar_cast_ellipse_ratio(x720, y720) <= 1.12 &&
                std::hypot(x720 - 640.0, y720 - 445.0) <= 540.0) {
                chosen = f;
                break;
            }
        }
        if (!chosen.has_value()) {
            if (++misses_at_spot >= 3) advance_spot();
            else ctx.clock->sleep_s(0.25);
            continue;
        }

        const double bazaar_find_s = std::max(0.0, ctx.clock->now_s() - bazaar_find_t0);
        funnel.record_stage_s(FunnelStage::FindFish, bazaar_find_s);
        PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=bazaar find_ms=" +
                               std::to_string(static_cast<int>(std::lround(bazaar_find_s * 1000.0))) +
                               " det_ms=" +
                               std::to_string(static_cast<int>(std::lround(bazaar_det_s * 1000.0))) +
                               " xy=(" + std::to_string(chosen->cx) + "," + std::to_string(chosen->cy) + ")");
        res.fish_sighted += static_cast<int>(fishes.size());
        const double x720 = 640.0 + ((chosen->cx - safe.x) / s - center_x720);
        const double y720 = (chosen->cy - safe.y) / s;
        if (bazaar_cast_ellipse_ratio(x720, y720) > 0.95 && std::abs(x720 - 640.0) > 165.0) {
            step_and_rec((x720 > 640.0) ? 0.0 : VirtualJoystick::kPi, 0.8, 0.30);
        }
        if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);

        FishShadow bazaar_target = *chosen;
        auto reacquire_fn = [&](const ImageView& rf) {
            return detect_bazaar_canal_fish(rf, *ctx.mapper, ctx.fish_detector, cfg.use_onnx,
                                            bazaar_fish_ai);
        };
        double bazaar_aim_cam_dx = 0.0;
        stick.release_camera(TouchReleaseReason::Interact);
        stick.release_move(TouchReleaseReason::Interact);
        center_camera_on_fish(ctx, stick, bazaar_target, reacquire_fn, bazaar_aim_cam_dx,
                              /*max_total_cam_dx=*/280.0, /*max_iters=*/2, cfg.cast_strategy);
        const double bazaar_cycle_t0 = ctx.clock->now_s();
        const int b_casts_before = res.casts_attempted;
        const auto f_res = [&]() {
            PETIT_OP_SPAN(common::OpCategory::Action, "fish_attempt");
            return attempt_fish_with_stamina_retry(
                ctx, stick, cfg, illum, res, guard_state.last_call_check_t, bazaar_target,
                /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                /*cancel_down=*/true, OceanSide::None, reacquire_fn,
                cfg.avoid_competition, canal.view(), 1e18, &bazaar_aim_cam_dx,
                {}, {}, {}, &session_stats);
        }();
        record_patrol_fish_cycle_metrics(
            ctx, funnel, "bazaar", f_res, std::max(0, res.casts_attempted - b_casts_before),
            0, 0, /*detail_miss_funnel=*/false, bazaar_cycle_t0, start_t, /*emit_periodic=*/false);
        bazaar_find_t0 = ctx.clock->now_s();
        if (!ctx.should_stop() && std::abs(bazaar_aim_cam_dx) >= 15.0) {
            (void)stick.drag_camera(-bazaar_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
        }
        if (f_res == FishAttemptResult::CompetitorAborted) {
            ++res.competitor_switches;
            detail::emit_warn(ctx, "瞄准中检测到竞争玩家浮漂，已取消抛竿并换点（累计 " +
                                       std::to_string(res.competitor_switches) + " 次）");
            advance_spot();
            continue;
        }
        if (f_res == FishAttemptResult::StaminaStop) {
            res.message = "街市钓鱼体力耗尽且无法自动补食，安全停止";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (f_res == FishAttemptResult::Aborted) {
            if (!res.ok || (!ctx.should_stop() && ctx.clock->now_s() < deadline)) {
                session_interrupted = true;
            }
            break;
        }
        if (f_res == FishAttemptResult::Caught) {
            bazaar_no_catch_alert.sync_paused_total(route_metrics.paused_s());
            bazaar_no_catch_alert.on_catch(ctx, ctx.clock->now_s());
            ++catches_at_spot;
            misses_at_spot = 0;
            if (nav.active()) nav.notify_event_completed();
        } else {
            ++misses_at_spot;
        }

        if ((eff_max_catches > 0 && res.total_catches >= eff_max_catches) || ctx.clock->now_s() >= deadline) {
            break;
        }
        if (catches_at_spot >= 8 || misses_at_spot >= 3) {
            advance_spot();
        }
    }

    const bool emit_funnel = (res.casts_attempted > 0 || res.total_catches > 0);
    const std::string funnel_summary =
        emit_funnel ? funnel.format_summary_cn(ctx.clock->now_s() - start_t) : std::string{};
    if (emit_funnel) {
        funnel.emit_summary_metric(ctx, "PetitBazaarBridgeFishing");
    }
    fishing_core::finalize_patrol_session(
        ctx, stick, res, session_guard, session_interrupted, network_fatal_triggered,
        "街市绕桥钓鱼时长到期", funnel_summary);
    return res;
}

} // namespace petit
