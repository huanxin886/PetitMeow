#include "pond/pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>

#include "petit/dialogue_detector.hpp"
#include "petit/task_recovery.hpp"

namespace petit::pond_internal {

PondPatrolSession::PondPatrolSession(TaskContext& ctx_in,
                                     const PondFishingConfig& cfg_in,
                                     PatrolFishingResult& out_in)
    : ctx(ctx_in),
      cfg(cfg_in),
      out(out_in),
      start_s(ctx_in.clock->now_s()),
      deadline(start_s + cfg_in.fishing.effective_patrol_seconds()),
      session(ctx_in, "PetitInlandLakeFishing", "pond", start_s, [this] {
          detail::FishSessionEndMetric report{};
          report.casts = out.casts_attempted;
          report.catches = out.total_catches;
          report.radiant_catches = out.radiant_catches;
          report.new_catches = out.new_catches;
          report.red_events = out.red_events;
          report.eats = out.eat_attempts;
          report.escaped = escaped;
          report.bite_timeouts = out.bite_timeouts;
          report.reel_timeouts = out.reel_timeouts;
          report.timeouts = std::max(timeouts, out.bite_timeouts + out.reel_timeouts);
          return report;
      }),
      catch_limit(cfg_in.fishing.effective_max_catches()),
      geometry{ctx_in.mapper->frame_width(), ctx_in.mapper->frame_height()},
      safe(ctx_in.mapper->safe_rect()),
      server_minute(cfg_in.now_epoch_sec_override > 0
                        ? static_cast<int>(((cfg_in.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
                        : -1),
      frames(ctx_in, geometry, safe, deadline),
      touch_gate(*ctx_in.touch, [this] { return !ctx.should_stop(); }),
      stick(*ctx_in.touch, *ctx_in.mapper, *ctx_in.clock),
      last_call_check_s(start_s),
      tuning(cfg_in.tuning),
      tuning_file_path(tuning.tuning_file),
      funnel_bind(&funnel, "pond"),
      route_metrics(ctx_in, "PetitInlandLakeFishing"),
      shot_throttle(RuntimeShotThrottle::kDefaultWindowS),
      pond_find_t0(start_s) {
    std::vector<std::string> line_model_warnings;
    inland_ai = resolve_inland_seg_ai(
        ctx, cfg.fishing.use_onnx, cfg.line_model,
        &using_v4_line_model, &line_model_warnings, &active_line_model, &line_model_fell_back);
    for (const auto& warn : line_model_warnings) {
        if (ctx.log) ctx.log("鱼塘白线模型提示: " + warn);
    }
    if (cfg.fishing.use_onnx && ctx.log) {
        if (inland_ai == nullptr) {
            ctx.log("鱼塘白线 AI 模型(" + cfg.line_model + ")不可用，已回退传统视觉 CV");
        } else if (line_model_fell_back) {
            ctx.log("鱼塘白线模型 " + cfg.line_model + " 不可用，已自动回退至 " + active_line_model);
        } else if (using_v4_line_model) {
            ctx.log("鱼塘白线模型已切换至三类轻量经典 v4（320x192 + 经典白线融合）");
        } else if (active_line_model == "v6") {
            ctx.log("鱼塘白线模型已切换至四类 v6（480x288）");
        } else {
            ctx.log("鱼塘白线模型使用多光照四类 v7（480x288）");
        }
    }
    const bool water_edge_requested = (cfg.patrol_source == "water_edge");
    water_edge_enabled = water_edge_requested && (inland_ai != nullptr) && (cfg.route_material == "white_line");
    if (water_edge_requested && !water_edge_enabled && ctx.log) {
        ctx.log("鱼塘贴岸水缘模式未满足条件（需 AI 水面分割且路线材质为白线），已自动回退白线巡逻");
    } else if (water_edge_enabled && ctx.log) {
        ctx.log("鱼塘巡逻路线来源：沿塘水岸（water_edge，丢失时" +
                std::string(cfg.water_edge_fallback ? "允许回退白线" : "不自动回退白线") + "）");
    }
    stick.set_external_stop_probe([this] { return ctx.should_stop() || elapsed(ctx, deadline); });
#if defined(__ANDROID__) && defined(PETIT_DEBUG_LOG)
    if (tuning_file_path.empty()) {
        tuning_file_path = "/sdcard/Android/data/io.github.huanxin886.petitmeow/files/debug/pond_tuning.json";
    }
#endif
    maybe_hot_reload_tuning(/*force=*/true);
    stall_watchdog.init(start_s, 0, 0);
    popup_state.last_call_check_s = start_s;
    fp_state.configure_scheduler(cfg.fishing.footprints_schedule, start_s);
}

void PondPatrolSession::fail(std::string code, std::string message) {
    out.ok = false;
    out.error_code = std::move(code);
    out.message = std::move(message);
}

detail::PondSceneSegment PondPatrolSession::segment_frame(const ImageView& fv) const {
    return detail::segment_pond_scene(fv, *ctx.mapper, inland_ai, cfg.fishing.use_onnx);
}

LineObservation PondPatrolSession::observe_pond_route(const ImageView& fv,
                                                      double cur_heading,
                                                      const detail::PondSceneSegment& sc) {
    if (water_edge_enabled) {
        const ImageView wa_edge = pond_scene_water_valid(sc) ? sc.water.mask_small.view() : ImageView{};
        auto we = observe_water_edge_route(fv, wa_edge, *ctx.mapper, cur_heading, locked_water_side);
        if (we.observation.status == RouteStatus::Follow) {
            last_water_edge_fallback_reason.clear();
            return we.observation;
        }
        if (!cfg.water_edge_fallback) {
            return we.observation;
        }
        if (ctx.log && we.fallback_reason != last_water_edge_fallback_reason) {
            last_water_edge_fallback_reason = we.fallback_reason;
            ctx.log("鱼塘贴岸水缘路线未命中（原因=" + we.fallback_reason + "），本帧回退白线寻路");
        }
    }
    const ImageView nn_wl = (cfg.route_material == "white_line") ? sc.white_line_mask.view() : ImageView{};
    const ImageView wa_m = (cfg.route_material == "white_line" && pond_scene_water_valid(sc))
                               ? sc.water.mask_small.view()
                               : ImageView{};
    const ImageView nn_soil = (cfg.route_material == "white_line") ? sc.soil_mask.view() : ImageView{};
    const bool prefer_nn = (cfg.route_material == "white_line" && !nn_wl.empty() && !using_v4_line_model);
    auto obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                             server_minute, cfg.sunrise, cfg.sunset, false, false,
                             nn_wl, wa_m, nn_soil, prefer_nn);
    if (prefer_nn && obs.status != RouteStatus::Follow) {
        auto fused = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                   server_minute, cfg.sunrise, cfg.sunset, false, false,
                                   nn_wl, wa_m, nn_soil, /*prefer_nn=*/false);
        if (fused.status == RouteStatus::Follow) return fused;
    }
    return obs;
}

void PondPatrolSession::clear_motion_anchor() {
    before_step = {};
    before_step_water_mask = {};
    before_step_s = -1e9;
    before_step_ticks = 0;
    before_step_move_angle = heading;
}

void PondPatrolSession::set_motion_anchor(const ImageView& img, const ImageView& water_m,
                                          double now_s, double move_ang) {
    before_step = img.empty() ? Image{} : Image::from_view(img);
    before_step_water_mask = water_m.empty() ? Image{} : Image::from_view(water_m);
    before_step_s = now_s;
    before_step_ticks = 0;
    before_step_move_angle = move_ang;
}

void PondPatrolSession::maybe_hot_reload_tuning(bool force) {
    if (tuning_file_path.empty()) return;
    const double now_s = ctx.clock->now_s();
    if (!force && now_s < next_tuning_reload_s) return;
    next_tuning_reload_s = now_s + std::clamp(tuning.hot_reload_interval_s, 0.5, 30.0);
    std::error_code ec;
    if (!std::filesystem::exists(tuning_file_path, ec) || ec) return;
    const auto mtime = std::filesystem::last_write_time(tuning_file_path, ec);
    if (ec) return;
    if (has_tuning_mtime && mtime == tuning_last_mtime) return;
    std::ifstream ifs(tuning_file_path, std::ios::binary);
    if (!ifs) return;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    PondTuningConfig next = cfg.tuning;
    if (apply_pond_tuning_json_text(oss.str(), next)) {
        tuning = std::move(next);
        tuning_last_mtime = mtime;
        has_tuning_mtime = true;
        if (ctx.log) {
            ctx.log("[POND][HOT_RELOAD] 已热重载调优配置: " + tuning_file_path +
                    " (ww=" + std::string(tuning.water_watch_enabled ? "1" : "0") +
                    " slice=" + std::to_string(tuning.water_watch_slice_ms) + "ms" +
                    " min_sc=" + std::to_string(static_cast<int>(std::lround(tuning.water_watch_min_score))) +
                    " min_cy=" + std::to_string(static_cast<int>(std::lround(tuning.wl_min_fish_cy_720))) +
                    " max_d=" + std::to_string(static_cast<int>(std::lround(tuning.wl_max_fish_dist_720))) +
                    " closest=" + std::string(tuning.prefer_closest_fish ? "1" : "0") +
                    " bite=" + std::to_string(static_cast<int>(std::lround(tuning.wl_fast_bite_timeout_s))) + "s" +
                    " vis_fb=" + std::string(tuning.allow_visual_toast_catch_fallback ? "1" : "0") + ")");
        }
    }
}

void PondPatrolSession::cache_water_scene(const detail::PondSceneSegment& src_scene, const ImageView& route_m) {
    if (!pond_scene_water_valid(src_scene)) return;
    detail::PondSceneSegment cached{};
    cached.size = src_scene.size;
    cached.water.mask_small = src_scene.water.mask_small.clone();
    cached.water.mode = src_scene.water.mode;
    cached.water.river_area_720 = src_scene.water.river_area_720;
    cached.water.river_ratio = src_scene.water.river_ratio;
    cached.water.med_h = src_scene.water.med_h;
    cached.water.med_v = src_scene.water.med_v;
    cached.hud_valid = src_scene.hud_valid.clone();
    last_valid_water_scene = std::move(cached);
    last_valid_route_mask = route_m.empty() ? Image{} : Image::from_view(route_m);
}

bool PondPatrolSession::water_watch_sees_fish(const ImageView& fv,
                                              const detail::PondSceneSegment& watch_scene,
                                              const ImageView& watch_route_m,
                                              Point watch_feet,
                                              bool bypass_enable_and_cooldown) {
    if (!bypass_enable_and_cooldown && !tuning.water_watch_enabled) return false;
    if (!pond_scene_water_valid(watch_scene) || fv.empty()) return false;
    const double now_s = ctx.clock->now_s();
    if (!bypass_enable_and_cooldown && now_s < water_watch_false_brake_until_s) return false;
    const double w_scale = ctx.mapper->scale();
    fail_skip_zone.prune(now_s);
    const ImageView watch_water = watch_scene.water.mask_small.view();
    if (!bypass_enable_and_cooldown && feet_truly_wet_wl(watch_scene, watch_route_m, watch_feet, w_scale, cfg)) {
        return false;
    }
    auto fast_cands = pond_fish_fast_water(ctx, cfg, fv, watch_scene, watch_feet, watch_route_m);
    for (const auto& fish : fast_cands) {
        if (!fish.is_gold && fish_score_pct(fish) < tuning.water_watch_min_score) continue;
        if (!wl_fish_reachable_720(fish, watch_feet, w_scale, cfg, tuning)) continue;
        const Point fpt = center(fish);
        if (fail_skip_zone.remaining_s(fpt, fish.is_gold, now_s, w_scale) > 0.0) continue;
        const auto dec = evaluate_pond_cast_gate(
            fish, geometry, watch_feet, watch_water, w_scale, locked_water_side, water_edge_enabled);
        if (dec.allowed) return true;
    }
    return false;
}

void PondPatrolSession::clear_stale_turn_state() {
    pivot_turn_active = false;
    turn_hint_sign = 0;
    turn_hint_ttl = 0;
    pivot_lock.reset();
    pivot_escape_guard.reset();
    missing_line_guard.reset();
}

void PondPatrolSession::release_sprint_hold(TouchReleaseReason reason) {
    if (stick.is_move_held() || stick.is_camera_held()) {
        stick.release_all(reason);
    }
    stick.set_sprinting_state(false);
}

void PondPatrolSession::reset_guide_back_memory() {
    guide_back_steps = 0;
    guide_back_no_improve = 0;
    reacquire_steps = 0;
    last_guide_back_angle.reset();
    last_reacquire_angle.reset();
    last_guide_back_dist = std::numeric_limits<double>::infinity();
    returned_from_guide_back = false;
    follow_steps_after_gb = 0;
    follow_progress_after_gb = 0.0;
    recent_gb_angle.reset();
    blocked_heading_hint.reset();
    same_spot_ping_pong = 0;
    ping_pong_bypass_used = false;
}

void PondPatrolSession::reset_stall_heal() {
    stall_heal_stage = StallHealStage::None;
    reseat_guard.reset();
    stall_reseat_count = 0;
    stall_bypass_steps_total = 0;
    stall_bypass_remaining = 0;
    stall_bypass_side = 0;
    stall_bypass_backout_tried = false;
    stall_bypass_narrow_rim = false;
    stall_progress_confirm = 0;
    need_stall_reseat = false;
    need_stall_bypass_plan = false;
}

void PondPatrolSession::apply_camera_yaw_rotation(double yaw_deg) {
    heading = rotate_pond_angle_by_camera_yaw(heading, yaw_deg);
    last_move_angle = rotate_pond_angle_by_camera_yaw(last_move_angle, yaw_deg);
    last_guide_back_angle = rotate_pond_optional_angle_by_camera_yaw(last_guide_back_angle, yaw_deg);
    last_reacquire_angle = rotate_pond_optional_angle_by_camera_yaw(last_reacquire_angle, yaw_deg);
    recent_gb_angle = rotate_pond_optional_angle_by_camera_yaw(recent_gb_angle, yaw_deg);
    blocked_heading_hint = rotate_pond_optional_angle_by_camera_yaw(blocked_heading_hint, yaw_deg);
    stall_bypass_base_angle = rotate_pond_angle_by_camera_yaw(stall_bypass_base_angle, yaw_deg);
    has_prev_route = false;
    clear_motion_anchor();
}

int PondPatrolSession::handle_net_boundary(const ImageView& frame, bool require_visual_hint) {
    const auto nr = require_visual_hint
                        ? net_guard.check_throttled(ctx, frame, &stick, 2.0, true, 8.0)
                        : net_guard.check_and_recover(ctx, frame, &stick, false);
    if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
    if (nr.recovered()) {
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        ui_blocked_frames = 0;
        route_lost_frames = 0;
        dead_end_ticks = 0;
        unchanged_moves = 0;
        reliable_still = 0;
        stable_follow_ticks = 0;
        canopy_missing_ticks = 0;
        reset_stall_heal();
        fail_skip_zone.clear();
        rod_select_attempted = false;
        return 1;
    }
    if (nr.is_fatal()) pond_network_fatal = true;
    fail(nr.error_code.empty() ? "network_fatal" : nr.error_code, nr.message);
    return -1;
}

void PondPatrolSession::emit_startup_route_diag(const detail::PondSceneSegment& scene, std::string_view status_name) {
    int wl_nz = 0;
    if (!scene.white_line_mask.empty()) {
        const auto* d = scene.white_line_mask.data();
        const std::size_t n = static_cast<std::size_t>(scene.white_line_mask.width()) *
                              static_cast<std::size_t>(scene.white_line_mask.height());
        for (std::size_t i = 0; i < n; ++i) {
            if (d[i] != 0) ++wl_nz;
        }
    }
    detail::emit_info(ctx, "[鱼塘开局诊断] status=" + std::string(status_name) +
                               " onnx=" + std::to_string(scene.from_onnx ? 1 : 0) +
                               " wl_px=" + std::to_string(wl_nz) +
                               " soil_px=" + std::to_string(scene.soil_px) +
                               " water_px=" + std::to_string(scene.water_px) +
                               " gb=" + last_gb_diag);
    detail::emit_warn(ctx, "开局未能识别脚下路线（当前材质=" + cfg.route_material +
                               "）：请确认路线材质与地面一致（如柏油路需选城市柏油路），并站上路线对准前方");
}

PondFlow PondPatrolSession::run_preamble_and_watchdog(PondTickState& ts) {
    if (catch_limit > 0 && out.total_catches >= catch_limit) {
        out.message = cfg.fishing.custom_stop ? "已达自定义钓获条数" : "达到鱼塘钓鱼数量上限";
        return PondFlow::BreakLoop;
    }
    const double cap_t0 = ctx.clock->now_s();
    auto cap_metric = route_metrics.measure(RoutePhase::Capture);
    auto cap = after.value.empty() ? ctx.frames->capture() : std::move(after);
    after = {};
    cap_metric.finish(cap.ok() ? RouteResult::Ok : RouteResult::Failed);
    if (ctx.should_stop()) return PondFlow::BreakLoop;
    funnel.record_stage_s(FunnelStage::Capture, std::max(0.0, ctx.clock->now_s() - cap_t0));
    if (!cap.ok() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) {
        fail("pond_capture", "鱼塘截屏失败或显示区域发生变化");
        return PondFlow::BreakLoop;
    }
    if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
    ts.frame_img = std::move(cap.value);
    ts.frame = ts.frame_img.view();
    const auto frame = ts.frame;
    if (cfg.fishing.auto_jump && (ctx.clock->now_s() - last_auto_jump_s) >= 0.55 &&
        JumpPromptDetector::is_visible(frame, *ctx.mapper)) {
        (void)stick.tap_slot("jump_button", 0.04);
        last_auto_jump_s = ctx.clock->now_s();
    }
    if (const int rc = handle_net_boundary(frame, /*require_visual_hint=*/true); rc < 0) {
        return PondFlow::BreakLoop;
    } else if (rc > 0) {
        return PondFlow::ContinueTick;
    }

    ts.pending_low_texture_verify = false;
    bool& pending_low_texture_verify = ts.pending_low_texture_verify;
    if (!before_step.empty()) {
        const auto motion = route_motion_detail(before_step.view(), frame, before_step_water_mask.view());
        if (!motion.frame_changed) {
            release_sprint_hold(TouchReleaseReason::StaleFrame);
            reliable_still = 0;
            if (++unchanged_moves >= kMaxLostFrames) {
                const int rc = handle_net_boundary(frame, /*require_visual_hint=*/false);
                if (rc < 0) return PondFlow::BreakLoop;
                if (rc > 0) return PondFlow::ContinueTick;
                fail("pond_frame_unverified", "移动后未能确认画面更新，已松开摇杆");
                return PondFlow::BreakLoop;
            }
            ctx.clock->sleep_s(0.12);
            return PondFlow::ContinueTick;
        }
        unchanged_moves = 0;
        const double observed_s = ctx.clock->now_s();
        const double anchor_elapsed_s =
            (before_step_s > -1e8) ? std::max(0.0, observed_s - before_step_s) : 0.35;
        if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
            // 画面已刷新但低纹理场景 VO 不可信：先观察路线连续性，避免 3 帧直接误熔断 ([H-05])。
            reliable_still = 0;
            pending_low_texture_verify = true;
            if (++before_step_ticks >= 2 || anchor_elapsed_s >= 0.55) {
                clear_motion_anchor();
            }
        } else if (motion.status == RouteMotionStatus::NoProgress) {
            last_motion_sample = motion;
            stick.set_sprinting_state(false);
            sprint_state.last_visual_sprinting = false;
            low_texture_steps = 0;
            stall_progress_confirm = 0;
            if (reliable_still++ == 0) {
                reliable_still_since = observed_s;
                if (stall_heal_stage == StallHealStage::None) {
                    stall_episode_since = observed_s;
                }
            }
            // 保留 before_step 锚帧跨 2 拍累积微小位移，避免慢走/过弯单拍 <1.2px 被每拍清零误判停滞。
            if (++before_step_ticks >= 2 || anchor_elapsed_s >= 0.35) {
                clear_motion_anchor();
            }
            const double stage_elapsed = observed_s - reliable_still_since;
            const bool stage_stalled = (reliable_still >= 2 && stage_elapsed >= 0.9) || reliable_still >= 3;
            if (stall_heal_stage == StallHealStage::None && stage_stalled) {
                // 停滞自愈阶段 1：先标记待原位 reseat，延后至本帧通过遮挡/HUD/持竿与水体守卫后再执行，绝不在弹窗或临水态盲按。
                need_stall_reseat = true;
            } else if (stall_heal_stage == StallHealStage::Reseated && stage_stalled) {
                // 停滞自愈阶段 2：reseat 后仍无位移，待本帧分割完成即基于 water_mask 规划无水侧正交绕障微步。
                need_stall_bypass_plan = true;
            } else if (stall_heal_stage == StallHealStage::Bypassing) {
                if ((stall_bypass_remaining > 0 && reliable_still >= 2) ||
                    (stall_bypass_remaining == 0 && stage_stalled && !stall_bypass_backout_tried)) {
                    if (!stall_bypass_backout_tried) {
                        // 干燥侧正交绕障仍顶在突起石头/崖壁上时，执行 1 次反向退离并顺岸换向，避免死顶耗尽停机。
                        stall_bypass_backout_tried = true;
                        stall_bypass_base_angle =
                            std::remainder(stall_bypass_base_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                        heading = stall_bypass_base_angle;
                        stall_bypass_side = -stall_bypass_side;
                        stall_bypass_remaining = 2;
                        reliable_still = 0;
                        reliable_still_since = observed_s;
                        release_sprint_hold(TouchReleaseReason::Risk);
                        detail::emit_warn(ctx, "正交绕障侧仍受阻（疑卡石/崖角），反向退离并换向脱困");
                    } else {
                        // 反向退离亦受阻，终止剩余微步并进入耗尽收敛。
                        stall_bypass_remaining = 0;
                        stall_heal_stage = StallHealStage::Exhausted;
                    }
                } else if (stall_bypass_remaining == 0 && stage_stalled) {
                    stall_heal_stage = StallHealStage::Exhausted;
                }
            }
            if (stall_heal_stage == StallHealStage::Exhausted &&
                (reliable_still >= 2 || (observed_s - stall_episode_since) >= 2.5)) {
                stall_watchdog.mark_exhausted_stop();
                release_sprint_hold(TouchReleaseReason::Risk);
                const int elapsed_ms = static_cast<int>(std::lround((observed_s - stall_episode_since) * 1000.0));
                const double vo_norm = std::hypot(last_motion_sample.vo_dx_px, last_motion_sample.vo_dy_px);
                fail("pond_movement_stalled",
                     "连续沿线移动未能造成有效位移，已完成摇杆重按(" + std::to_string(stall_reseat_count) +
                         "次)与无水侧正交绕障(" + std::to_string(stall_bypass_steps_total) +
                         "步)自愈仍受阻，已松开摇杆 [elapsed_ms=" + std::to_string(elapsed_ms) +
                         ", vo_px=" + std::to_string(static_cast<int>(std::lround(vo_norm * 10.0))) + "/10]");
                return PondFlow::BreakLoop;
            }
        } else {
            last_motion_sample = motion;
            const double vo_norm_px = std::hypot(motion.vo_dx_px, motion.vo_dy_px);
            const double vo_norm_720 = vo_norm_px / std::max(0.25, ctx.mapper->scale());
            const bool real_step = reseat_guard.observe_moved(vo_norm_720);
            if (!(stall_heal_stage == StallHealStage::Bypassing && stall_bypass_remaining == 0 && !real_step)) {
                reliable_still = 0;
            }
            low_texture_steps = 0;
            clear_motion_anchor();
            if (returned_from_guide_back) {
                follow_progress_after_gb += vo_norm_px;
            }
            if (stall_heal_stage != StallHealStage::None && stall_bypass_remaining == 0) {
                if (stall_heal_stage == StallHealStage::Reseated) {
                    if (reseat_guard.confirmed_escaped()) {
                        reset_stall_heal();
                    }
                } else if (real_step && ++stall_progress_confirm >= 2) {
                    reset_stall_heal();
                }
            }
        }
    }
    if (stall_heal_stage == StallHealStage::Reseated && !need_stall_bypass_plan &&
        reseat_guard.should_escalate_to_bypass(ctx.clock->now_s())) {
        need_stall_bypass_plan = true;
    }

    // 上游 #727 运动感知 85s 真卡顿看门狗：仅当无抛竿/渔获进展且地面位移持续 < 2.5px 达 85s（跳过 gold_only 与短自愈期）
    // 时执行 1 次无破坏脱困（停步、俯视角复位、短暂后退 0.45s、清转向/水侧锁），绝不强停任务。
    const double wd_now = ctx.clock->now_s();
    const double wd_motion_px = std::hypot(last_motion_sample.vo_dx_px, last_motion_sample.vo_dy_px);
    const bool short_heal_active =
        (stall_heal_stage != StallHealStage::None) || need_stall_reseat || need_stall_bypass_plan;
    if (stall_watchdog.observe(wd_now, wd_motion_px, funnel.casts(), out.total_catches,
                               cfg.fishing.target_quality == "gold_only", short_heal_active) ==
        PondWatchdogAction::LongStallRescue) {
        const int idle_s = static_cast<int>(std::lround(stall_watchdog.idle_seconds(wd_now)));
        stall_watchdog.mark_rescue_executed(wd_now);
        detail::emit_warn(ctx, "防卡看门狗触发脱困：已连续 " + std::to_string(idle_s) +
                                   "s 无有效位移与抛竿进展，执行俯视复位与后退 0.45s 并重置巡逻锁");
        emit_stuck_shot(ctx, "pond_stall_watchdog", "idle_escape", nullptr, &shot_throttle);
        release_sprint_hold(TouchReleaseReason::Risk);
        reset_stall_heal();
        fail_skip_zone.clear();
        locked_water_side = 0;
        pivot_turn_active = false;
        turn_hint_sign = 0;
        turn_hint_ttl = 0;
        clear_motion_anchor();
        last_water_cam_align_s = -1e9;
        if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            (void)lock_top_down_pitch(ctx, stick, kPondPostFishPitchPasses);
            need_water_cam_realign = true;
            water_cam_tracker.reset();
        }
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            const double back_angle = std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
            (void)stick.step_move(back_angle, 0.72, 0.45, true);
            ctx.clock->sleep_s(0.08);
        }
        return PondFlow::ContinueTick;
    }

    // #547 移动端安全遮挡守卫（来电/滞留地图/拍照/对话误判逃生/模糊月卡季卡 3 帧恢复/12 帧收敛）；
    // 传入 rod_seen_once 启用模糊遮挡追踪，同时透出 frame_rod_equipped 供下方复用，零冗余持竿探测。
    ts.frame_rod_equipped.reset();
    auto& frame_rod_equipped = ts.frame_rod_equipped;
    const auto overlay_guard = detail::guard_pond_patrol_overlay(
        ctx, stick, frame, popup_state, /*allow_blurred_rod_hint=*/rod_seen_once, &frame_rod_equipped);
    if (overlay_guard == detail::PondPopupGuardOutcome::Stopped) {
        return PondFlow::BreakLoop;
    }
    if (overlay_guard == detail::PondPopupGuardOutcome::OverlayBlocked) {
        release_sprint_hold(TouchReleaseReason::Risk);
        fail("pond_overlay_blocked", "主世界界面被遮挡且安全恢复失败，已停止触控");
        return PondFlow::BreakLoop;
    }
    if (overlay_guard == detail::PondPopupGuardOutcome::Continue) {
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        need_stall_reseat = false;
        need_stall_bypass_plan = false;
        route_lost_frames = 0;
        dead_end_ticks = 0;
        return PondFlow::ContinueTick;
    }

    if (!is_pre_eat_hud_ready(ctx, frame, false)) {
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        need_stall_reseat = false;
        need_stall_bypass_plan = false;
        if (++ui_blocked_frames >= kMaxLostFrames) {
            const int rc = handle_net_boundary(frame, /*require_visual_hint=*/false);
            if (rc < 0) return PondFlow::BreakLoop;
            if (rc > 0) return PondFlow::ContinueTick;
            fail("pond_ui_blocked", "主世界界面被遮挡或有活动鱼线，停止沿线移动");
            return PondFlow::BreakLoop;
        }
        ctx.clock->sleep_s(0.13);
        return PondFlow::ContinueTick;
    }
    ui_blocked_frames = 0;
    if (rod_seen_once && ctx.hud_probe != nullptr && !ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
        if (++non_idle_hud_ticks >= 2) {
            non_idle_hud_ticks = 0;
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            reliable_still = 0;
            detail::emit_warn(ctx, "鱼塘巡逻检测到非空闲HUD（疑似残留鱼线），执行自动收竿恢复");
            (void)retract_if_line_still_active(ctx, frame, 0.12);
            return PondFlow::ContinueTick;
        }
    } else {
        non_idle_hud_ticks = 0;
    }
    maybe_hot_reload_tuning(/*force=*/false);
    return PondFlow::NextStep;
}

void PondPatrolSession::run() {
    detail::emit_info(ctx, cfg.enable_sprint
                               ? "鱼塘沿线视觉钓鱼：不开地图、直道可选疾跑；丢失路线或鱼影时停止触控"
                               : "鱼塘沿线视觉钓鱼：不开地图、不疾跑；丢失路线或鱼影时停止触控");
    if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        (void)lock_top_down_pitch(ctx, stick, kPondStartupPitchPasses);
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            detail::emit_info(ctx, "鱼塘沿线钓鱼开局已自动压至俯视角");
        }
    }

    while (!ctx.should_stop() && !elapsed(ctx, deadline)) {
        PondTickState ts{};
        auto step_or_finish = [](PondFlow f) -> int {
            if (f == PondFlow::BreakLoop) return 2;
            if (f == PondFlow::ContinueTick) return 1;
            return 0;
        };
        if (const int rc = step_or_finish(run_preamble_and_watchdog(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_align_and_stall_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_route_resolve_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_fish_search_and_confirm_step(ts)); rc == 2) break; else if (rc == 1) continue;
        if (const int rc = step_or_finish(run_cruise_step(ts)); rc == 2) break;
    }

    stick.release_all();
    if (frames.failed()) {
        fail("pond_capture_unverified", "画面无法核验或显示区域发生变化，本轮已停止");
    } else if (frames.externally_stopped() && !pond_network_fatal) {
        fail("stopped", "已停止鱼塘钓鱼");
    } else if (elapsed(ctx, deadline) && (out.ok || out.error_code.empty())) {
        out.ok = true;
        out.error_code.clear();
        out.message = cfg.fishing.custom_stop ? "已达自定义最长时长" : "达到鱼塘钓鱼时长上限";
    } else if (out.message.empty()) {
        fail("pond_interrupted", "鱼塘钓鱼提前结束");
    }

    out.footprints_claimed = fp_state.total_claimed;
    fishing_core::append_patrol_result_summary(out, "焕彩 ×");
    if (funnel.casts() > 0 || funnel.verify_rejects() > 0) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_s));
    }
    if (const std::string wd_summary = stall_watchdog.stats().format_summary_cn(); !wd_summary.empty()) {
        detail::emit_info(ctx, wd_summary);
    }
    if (const std::string audit_summary = skip_audit.format_summary_cn(); !audit_summary.empty()) {
        detail::emit_info(ctx, audit_summary);
    }
    const std::string_view pond_status =
        frames.failed() ? "interrupted"
                        : ((frames.externally_stopped() || ctx.should_stop()) && !pond_network_fatal)
                              ? "stopped"
                              : (out.ok ? "completed" : "interrupted");
    const std::string_view pond_interrupt_reason =
        (pond_status == "interrupted" && pond_network_fatal)
            ? std::string_view("network_fatal")
            : ((pond_status == "interrupted" &&
                detail::parse_eat_stop_reason(out.error_code) != detail::EatStopReason::None)
                   ? std::string_view(out.error_code)
                   : std::string_view{});
    session.finish(pond_status, pond_interrupt_reason);
}

} // namespace petit::pond_internal

namespace petit {

PatrolFishingResult run_pond_fishing(TaskContext& ctx, const PondFishingConfig& cfg) {
    PatrolFishingResult out;
    auto fail = [&](std::string code, std::string message) {
        out.ok = false;
        out.error_code = std::move(code);
        out.message = std::move(message);
    };
    if (!cfg.error.empty()) fail(cfg.error, "鱼塘路线配置无效");
    if (ctx.should_stop()) fail("stopped", "已停止鱼塘钓鱼");
    if (!out.ok) return out;
    if (!ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch || !ctx.hud_probe ||
        !ctx.bite || !ctx.bite->ready() || !ctx.vision || !ctx.vision->bobber.has_templates()) {
        fail("pond_missing_vision", "缺少鱼塘所需的画面、钓竿、咬钩或瞄准识别，未执行触控");
        return out;
    }
    pond_internal::PondPatrolSession session(ctx, cfg, out);
    session.run();
    return out;
}

} // namespace petit
