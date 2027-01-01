#include "pond/pond_session.hpp"

#include "petit/async_catch_settler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

#include "petit/dialogue_detector.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/runtime_file_utils.hpp"
#include "petit/task_recovery.hpp"

namespace petit::pond_internal {

namespace {

void overlay_non_default_pond_tuning(const PondTuningConfig& src, PondTuningConfig& dst) {
    const PondTuningConfig def{};
    auto cp_b = [&](bool PondTuningConfig::*m) {
        if (src.*m != def.*m) dst.*m = src.*m;
    };
    auto cp_i = [&](int PondTuningConfig::*m) {
        if (src.*m != def.*m) dst.*m = src.*m;
    };
    auto cp_d = [&](double PondTuningConfig::*m) {
        if (std::abs(src.*m - def.*m) > 1e-12) dst.*m = src.*m;
    };
    cp_d(&PondTuningConfig::hot_reload_interval_s);
    cp_b(&PondTuningConfig::water_watch_enabled);
    cp_i(&PondTuningConfig::water_watch_slice_ms);
    cp_d(&PondTuningConfig::water_watch_min_score);
    cp_d(&PondTuningConfig::water_watch_false_brake_cooldown_s);
    cp_d(&PondTuningConfig::water_watch_confirm_fail_cooldown_s);
    cp_b(&PondTuningConfig::water_watch_during_guide_back);
    cp_b(&PondTuningConfig::allow_fish_during_turn);
    cp_b(&PondTuningConfig::prefer_closest_fish);
    cp_b(&PondTuningConfig::skip_confirm_when_still);
    cp_b(&PondTuningConfig::direct_turn_to_fish_on_sight);
    cp_d(&PondTuningConfig::confirm_min_score);
    cp_d(&PondTuningConfig::confirm_match_radius_720);
    cp_d(&PondTuningConfig::turn_to_fish_mag);
    cp_i(&PondTuningConfig::corner_red_sidestep_ms);
    cp_d(&PondTuningConfig::wl_min_fish_cy_720);
    cp_d(&PondTuningConfig::wl_max_fish_cy_720);
    cp_d(&PondTuningConfig::wl_max_fish_dist_720);
    cp_d(&PondTuningConfig::confirm_settle_moving_s);
    cp_d(&PondTuningConfig::confirm_settle_still_s);
    cp_i(&PondTuningConfig::post_move_lost_recoveries);
    cp_b(&PondTuningConfig::skip_pitch_after_catch_if_fish);
    cp_i(&PondTuningConfig::post_fish_pitch_passes);
    cp_d(&PondTuningConfig::cruise_step_s);
    cp_d(&PondTuningConfig::wl_fast_bite_timeout_s);
    cp_d(&PondTuningConfig::wl_knock_silence_s);
    cp_b(&PondTuningConfig::fast_bite);
    cp_b(&PondTuningConfig::allow_visual_toast_catch_fallback);
    cp_d(&PondTuningConfig::post_reel_wait_s);
    cp_b(&PondTuningConfig::running_mode);
    cp_i(&PondTuningConfig::running_mode_target_laps);
}

} // namespace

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
          report.escaped = std::max(escaped, out.escaped);
          report.bite_timeouts = out.bite_timeouts;
          report.reel_timeouts = out.reel_timeouts;
          report.timeouts = std::max(timeouts, out.bite_timeouts + out.reel_timeouts);
          return report;
      }),
      catch_limit(cfg_in.fishing.effective_max_catches()),
      geometry{ctx_in.mapper->frame_width(), ctx_in.mapper->frame_height()},
      safe(ctx_in.mapper->safe_rect()),
      server_minute(cfg_in.now_epoch_sec_override > 0
                        ? common::utc8_minute_of_day(cfg_in.now_epoch_sec_override)
                        : -1),
      frames(ctx_in, geometry, safe, deadline),
      touch_gate(*ctx_in.touch, [this] { return !ctx.should_stop(); }),
      stick(*ctx_in.touch, *ctx_in.mapper, *ctx_in.clock),
      last_call_check_s(start_s),
      tuning(cfg_in.tuning),
      line_route_scope(ctx_in.resolver),
      pond_hot_tuning_scope(&hot_tuning),
      tuning_file_path(tuning.tuning_file),
      funnel_bind(&funnel, "pond"),
      route_metrics(ctx_in, "PetitInlandLakeFishing"),
      shot_throttle(RuntimeShotThrottle::kDefaultWindowS),
      pond_find_t0(start_s) {
    // 每次鱼塘会话启动前重置进程级 v037 增益先验，彻底隔离双排六池等其他任务的遗留增益。
    detail::reset_v037_session_gain_prior();
    if (cfg.fishing.cast_strategy == CastStrategy::V040Adaptive &&
        ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready() &&
        !ctx.coastal_ai->fish.lut_config().enabled) {
        v040_lut_guard.ai = const_cast<CoastalAiBundle*>(ctx.coastal_ai);
        v040_lut_guard.prev = ctx.coastal_ai->fish.lut_config();
        v040_lut_guard.ai->fish.set_lut_config(
            make_fish_det_lut_preset(FishDetLutPreset::NightGamma, /*enabled=*/true));
        v040_lut_guard.active = true;
        detail::emit_info(ctx, "4.0 全时段自适应：已启用暗夜/暮光 3x256 水域 LUT 对比度增强（白天自动直通）");
    }
    running_mode_lap_start_s = start_s;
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
    const bool inner_bank_requested = (cfg.patrol_source == "inner_bank");
    inner_bank_enabled = inner_bank_requested && (inland_ai != nullptr);
    const bool water_edge_requested = (cfg.patrol_source == "water_edge");
    water_edge_enabled = water_edge_requested && (inland_ai != nullptr) && (cfg.route_material == "white_line");
    if (inner_bank_requested && !inner_bank_enabled && ctx.log) {
        ctx.log("分段环塘内岸模式需要 AI 水面分割，已自动回退白线巡逻");
    } else if (inner_bank_enabled && ctx.log) {
        ctx.log("鱼塘巡逻路线来源：分段环塘内岸（inner_bank，无需白线，自动凸包修整凹岸与塘间岔路恢复）");
    }
    if (water_edge_requested && !water_edge_enabled && ctx.log) {
        ctx.log("鱼塘贴岸水缘模式未满足条件（需 AI 水面分割且路线材质为白线），已自动回退白线巡逻");
    } else if (water_edge_enabled && ctx.log) {
        ctx.log("鱼塘巡逻路线来源：沿塘水岸（water_edge，丢失时" +
                std::string(cfg.water_edge_fallback ? "连续 3 次丢岸自动回退白线，岸线恢复自动切回" : "不自动回退白线") + "）");
    }
    {
        detail::FishSessionStrategyMeta strategy_meta{};
        strategy_meta.target_quality = cfg.fishing.target_quality;
        strategy_meta.patrol_strategy =
            inner_bank_enabled ? "inner_bank" : (water_edge_enabled ? "water_edge" : "white_line");
        strategy_meta.cast_strategy = detail::cast_strategy_wire_name(cfg.fishing.cast_strategy);
        strategy_meta.line_model = detail::format_effective_line_model(
            cfg.line_model, active_line_model, inland_ai != nullptr, line_model_fell_back);
        session.set_strategy_meta(std::move(strategy_meta));
    }
    stick.set_external_stop_probe([this] { return ctx.should_stop() || elapsed(ctx, deadline); });
#if defined(__ANDROID__) && defined(PETIT_DEBUG_LOG)
    // Release 包严守 TaskProfile 单轨热更零旁路；仅 Debug 诊断构建保留本地覆盖路径兼容。
    if (tuning_file_path.empty()) {
        tuning_file_path = "/sdcard/Android/data/io.github.huanxin886.petitmeow/files/debug/pond_tuning.json";
    }
#endif
    maybe_hot_reload_tuning(/*force=*/true);
    stall_watchdog.init(start_s, 0, 0);
    popup_state.last_call_check_s = start_s;
    visit_whitelist_enabled = cfg.auto_accept_visit && has_visit_whitelist(cfg.visit_whitelist);
    patrol_jump.enabled = is_pond_patrol_jump_enabled(cfg, inner_bank_enabled, water_edge_enabled);
    if (patrol_jump.enabled) {
        detail::emit_info(ctx, "已启用巡逻自动跳跃（实验性，仅白线寻路生效）。");
    }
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
                                                      const detail::PondSceneSegment& sc,
                                                      Image* cv_fused_cache) {
    last_inner_bank_rejoin_dx_720 = 0;
    if (inner_bank_enabled) {
        const ImageView wa_edge = pond_scene_water_valid(sc) ? sc.water.mask_small.view() : ImageView{};
        auto ib = inner_bank_route.plan(
            wa_edge, *ctx.mapper, cur_heading, inner_bank_turns.side_locked());
        if (!moved && ib.observation.status != RouteStatus::Follow &&
            inner_bank_route.inward == 0 && active_line_model == "v7" &&
            !wa_edge.empty() && is_inner_bank_feet_under_water(wa_edge) &&
            !ctx.should_stop()) {
            // #1655 开局脚下疑似雪地树影被误判为水面：必须由独立复核确认同侧干地与近岸方向后才锁存 inward。
            const int cand_inward = initial_bank_inward(wa_edge);
            if (cand_inward != 0) {
                const auto verified = recheck_inner_bank_snow_shore(
                    fv, cand_inward, *ctx.mapper, cur_heading, inner_bank_snow_verifier);
                if (verified.verified) {
                    inner_bank_route.inward = cand_inward;
                    ib = verified.plan;
                    skip_search_once = true;
                    detail::emit_info(ctx, "启动时脚下疑似被识别为水面，已独立复核同侧内岸。");
                }
            }
        }
        last_inner_bank_rejoin_dx_720 = ib.rejoin_dx_720;
        last_inner_bank_plan = ib;
        if (inner_bank_route.inward != 0) {
            locked_water_side = (inner_bank_route.inward > 0) ? -1 : 1;
        }
        return ib.observation;
    }
    if (water_edge_enabled) {
        const ImageView wa_edge = pond_scene_water_valid(sc) ? sc.water.mask_small.view() : ImageView{};
        auto we = observe_water_edge_route(fv, wa_edge, *ctx.mapper, cur_heading, locked_water_side);
        if (we.observation.status == RouteStatus::Follow) {
            if (water_edge_fallback_active && ctx.log) {
                ctx.log("鱼塘水岸线已恢复，自动切回沿塘水岸寻路");
            }
            water_edge_miss_streak = 0;
            water_edge_fallback_active = false;
            last_water_edge_fallback_reason.clear();
            return we.observation;
        }
        ++water_edge_miss_streak;
        if (!cfg.water_edge_fallback) {
            return we.observation;
        }
        if (!water_edge_fallback_active && water_edge_miss_streak < 3) {
            if (ctx.log && we.fallback_reason != last_water_edge_fallback_reason) {
                last_water_edge_fallback_reason = we.fallback_reason;
                ctx.log("鱼塘贴岸水缘路线未命中（连续 " + std::to_string(water_edge_miss_streak) +
                        "/3 次，原因=" + we.fallback_reason + "），暂不切换白线");
            }
            return we.observation;
        }
        if (!water_edge_fallback_active) {
            water_edge_fallback_active = true;
            last_water_edge_fallback_reason = we.fallback_reason;
            if (ctx.log) {
                ctx.log("鱼塘贴岸水缘连续 3 次未锁定岸线（原因=" + we.fallback_reason + "），自动回退白线寻路");
            }
        }
    }
    const ImageView nn_wl = (cfg.route_material == "white_line") ? sc.white_line_mask.view() : ImageView{};
    const ImageView wa_m = (cfg.route_material == "white_line" && pond_scene_water_valid(sc))
                               ? sc.water.mask_small.view()
                               : ImageView{};
    const ImageView nn_soil = (cfg.route_material == "white_line") ? sc.soil_mask.view() : ImageView{};
    const bool prefer_nn = (cfg.route_material == "white_line" && !nn_wl.empty() && !using_v4_line_model);
    Image local_cv_wl_cache;
    Image* fused_cache = (cv_fused_cache != nullptr) ? cv_fused_cache : &local_cv_wl_cache;
    auto resolve_cv_fused_wl = [&]() -> ImageView {
        if (fused_cache->empty()) {
            *fused_cache = nav::fuse_all_day_white_line_mask(fv, nn_wl, wa_m, ctx.mapper, nn_soil);
        }
        return fused_cache->view();
    };
    LineObservation obs{};
    if (prefer_nn) {
        if (active_pond_hot_tuning().nn_white_line_fast_path) {
            // 低配直通模式（nn_white_line_fast_path=true）：直道优先用 4 类纯神经白线直通，
            // 仅当未完整锁定直道前后双环 Follow 且偏角超限时才补算同帧至多 1 次全时段 CV+NN 融合。
            const ImageView fast_wl = !fused_cache->empty() ? fused_cache->view() : nn_wl;
            obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                server_minute, cfg.sunrise, cfg.sunset, false, false,
                                fast_wl, wa_m, nn_soil, /*prefer_nn=*/true, /*pre_fused_white_line=*/true);
            const double fast_h_diff =
                std::abs(std::remainder(obs.heading - cur_heading, 2.0 * std::numbers::pi));
            if (obs.status == RouteStatus::Follow && obs.preview_xy.has_value() &&
                !obs.bend && fast_h_diff <= 0.35) {
                return obs;
            }
            if (fused_cache->empty()) {
                const ImageView cached_wl = resolve_cv_fused_wl();
                if (!cached_wl.empty()) {
                    auto fused_obs = observe_route(
                        fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                        server_minute, cfg.sunrise, cfg.sunset, false, false,
                        cached_wl, wa_m, nn_soil, /*prefer_nn=*/true, /*pre_fused_white_line=*/true);
                    if (fused_obs.status == RouteStatus::Follow || obs.status != RouteStatus::Follow) {
                        obs = std::move(fused_obs);
                    }
                }
            }
        } else {
            // 默认高稳模式（nn_white_line_fast_path=false）：全时段 CV+NN 融合白线掩膜 + 同帧缓存去重 + Lab 查表加速。
            const ImageView cached_wl = resolve_cv_fused_wl();
            const bool use_cached = !cached_wl.empty();
            obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                                server_minute, cfg.sunrise, cfg.sunset, false, false,
                                use_cached ? cached_wl : nn_wl, wa_m, nn_soil,
                                /*prefer_nn=*/true, /*pre_fused_white_line=*/use_cached);
        }
    } else {
        obs = observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                            server_minute, cfg.sunrise, cfg.sunset, false, false,
                            nn_wl, wa_m, nn_soil, prefer_nn);
    }
    // 放宽白线脱线判定：常规 58px 挂线半径未命中时，自动用宽半径（104px）继续跟线，避免轻微贴边或过弯瞬移误判脱线。
    if (cfg.route_material == "white_line" && obs.status != RouteStatus::Follow) {
        const ImageView retry_wl = prefer_nn ? resolve_cv_fused_wl() : nn_wl;
        auto wide_obs = observe_route(
            fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
            server_minute, cfg.sunrise, cfg.sunset, false, /*returning=*/true,
            !retry_wl.empty() ? retry_wl : nn_wl, wa_m, nn_soil,
            prefer_nn, /*pre_fused_white_line=*/prefer_nn && !retry_wl.empty());
        if (wide_obs.status == RouteStatus::Follow) {
            const double s = std::max(0.25, ctx.mapper->scale());
            const double off_px_720 =
                std::hypot(static_cast<double>(wide_obs.nearest.x - wide_obs.feet.x),
                           static_cast<double>(wide_obs.nearest.y - wide_obs.feet.y)) /
                s;
            const double h_diff =
                std::abs(std::remainder(wide_obs.heading - cur_heading, 2.0 * std::numbers::pi));
            if (off_px_720 <= 85.0 && h_diff <= 0.42) {
                wide_obs.bend = false;
            }
            return wide_obs;
        }
    }
    return obs;
}

void PondPatrolSession::clear_motion_anchor(bool reset_stall_guard) {
    before_step = {};
    before_step_water_mask = {};
    before_step_s = -1e9;
    before_step_ticks = 0;
    before_step_move_angle = heading;
    last_motion_sample = {};
    if (reset_stall_guard) {
        pond_all_day_stall_guard.mark_non_cruise_event();
    }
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
    const double now_s = ctx.clock->now_s();
    if (!force && now_s < next_tuning_reload_s) return;
    next_tuning_reload_s = now_s + std::clamp(tuning.hot_reload_interval_s, 0.5, 30.0);

    bool profile_changed = false;
    std::string cur_profile_fp;
    if (ctx.resolver != nullptr) {
        cur_profile_fp = common::TaskProfile::layer_fingerprint(ctx.resolver, "task_profiles/fishing.json");
        profile_changed = force || !has_profile_fp || (cur_profile_fp != profile_last_fp);
    }

    bool file_exists = false;
    bool file_changed = false;
    std::filesystem::file_time_type file_mtime{};
    if (!tuning_file_path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(tuning_file_path, ec) && !ec) {
            const auto mt = std::filesystem::last_write_time(tuning_file_path, ec);
            if (!ec) {
                file_exists = true;
                file_mtime = mt;
                file_changed = !has_tuning_mtime || (mt != tuning_last_mtime);
            }
        }
    }

    if (!profile_changed && !file_changed) return;

    // 优先级：C++ 默认值 < task_profiles/fishing.json < UI inline 参数 < 白线 4.0 运行时升级 < 外部调试文件 pond_tuning.json。
    // 注：interface.json 默认透传 "fast_bite": false / "nn_white_line_fast_path": false；
    // 将白线 4.0 升级置于 inline 之后、外部 debug/pond_tuning.json 置于最高优先级，
    // 既保证默认运行自动开启 fast_bite=true 消除全屏模板扫描卡顿，也保证热更新调试文件不被 UI 默认值覆写。
    PondTuningConfig next{};
    PondHotTuningProfile next_hot{};
    PondTuningParseReport parse_report{};
    if (ctx.resolver != nullptr) {
        line_route_scope.refresh(ctx.resolver);
        const auto prof = load_fishing_tuning_profile(ctx.resolver);
        if (prof != nullptr) {
            nav_profile = prof->pond_nav;
            if (prof->has_data) {
                next = prof->pond_tuning;
                next_hot = prof->pond_hot_tuning;
                parse_report = prof->pond_parse_report;
            }
        }
        profile_last_fp = std::move(cur_profile_fp);
        has_profile_fp = true;
    }

    const bool use_wl_v040_runtime =
        (cfg.route_material == "white_line" && is_v037_or_newer(cfg.fishing.cast_strategy));
    const bool use_v7_fast =
        (inland_ai != nullptr && !using_v4_line_model && active_line_model == "v7");
    if (use_wl_v040_runtime) {
        apply_white_line_v040_runtime_defaults(next_hot, use_v7_fast);
        apply_white_line_v040_pond_tuning_defaults(next);
    }

    overlay_non_default_pond_tuning(cfg.tuning, next);
    if (cfg.nn_white_line_fast_path) {
        next_hot.nn_white_line_fast_path = true;
    }
    if (cfg.tuning.has_inline_override && !cfg.tuning.inline_override_json.empty()) {
        (void)apply_pond_tuning_inline_json_text(cfg.tuning.inline_override_json, next, &next_hot, &parse_report);
    }
    // 防止 interface.json 默认透传的 "fast_bite": false / "nn_white_line_fast_path": false 关闭白线 4.0 快速路径；
    // 如需显式 A/B 关闭，可通过外部 debug/pond_tuning.json 覆盖。
    if (use_wl_v040_runtime) {
        if (use_v7_fast) {
            next_hot.nn_white_line_fast_path = true;
        }
        next.fast_bite = true;
    }

    bool loaded_file = false;
    if (file_exists) {
        constexpr std::size_t kMaxPondTuningFileBytes = 256u * 1024u;
        std::string file_text;
        if (common::read_bounded_file(tuning_file_path, kMaxPondTuningFileBytes, file_text) &&
            apply_pond_tuning_json_text(file_text, next, &next_hot, &parse_report)) {
            tuning_last_mtime = file_mtime;
            has_tuning_mtime = true;
            loaded_file = true;
        }
    }
    next.tuning_file = tuning_file_path;
    next.has_inline_override = cfg.tuning.has_inline_override;
    next.inline_override_json = cfg.tuning.inline_override_json;
    tuning = std::move(next);
    hot_tuning = next_hot;
    (void)pond_hot_tuning_scope.update(&hot_tuning);

    if (parse_report.has_clamps()) {
        detail::emit_warn(ctx, parse_report.format_clamp_warnings());
    }

    if (ctx.log && (loaded_file || profile_changed)) {
        ctx.log("[POND][HOT_RELOAD] 已热重载调优配置: " +
                (loaded_file ? tuning_file_path : std::string("task_profiles/fishing.json")) +
                " (ww=" + std::string(tuning.water_watch_enabled ? "1" : "0") +
                " slice=" + std::to_string(tuning.water_watch_slice_ms) + "ms" +
                " cruise=" + std::to_string(static_cast<int>(std::lround(tuning.cruise_step_s * 1000.0))) + "ms" +
                " hold=" + std::to_string(static_cast<int>(std::lround(hot_tuning.cast_hold_before_drag_s * 1000.0))) + "ms" +
                " jump=" + std::to_string(static_cast<int>(std::lround(hot_tuning.first_jump_frac_override * 100.0))) + "%" +
                " min_sc=" + std::to_string(static_cast<int>(std::lround(tuning.water_watch_min_score))) +
                " conf=" + std::to_string(static_cast<int>(std::lround(tuning.confirm_min_score))) +
                " shore=" + std::to_string(static_cast<int>(std::lround(hot_tuning.shore_approach_trigger_px_720))) +
                " min_cy=" + std::to_string(static_cast<int>(std::lround(tuning.wl_min_fish_cy_720))) +
                " max_cy=" + std::to_string(static_cast<int>(std::lround(tuning.wl_max_fish_cy_720))) +
                " max_d=" + std::to_string(static_cast<int>(std::lround(tuning.wl_max_fish_dist_720))) +
                " opp_dx=" + std::to_string(static_cast<int>(std::lround(hot_tuning.opposite_side_max_dx_720))) +
                " nn_fast=" + std::string(hot_tuning.nn_white_line_fast_path ? "1" : "0") +
                " fast_bite=" + std::string(tuning.fast_bite ? "1" : "0") +
                " edge_sat=" + std::to_string(static_cast<int>(std::lround(hot_tuning.solid_edge_saturated_max_dist_720))) +
                " zero_r=" + std::to_string(static_cast<int>(std::lround(hot_tuning.solid_zero_nudge_max_dist_720))) +
                " zero_dy=" + std::to_string(static_cast<int>(std::lround(hot_tuning.solid_zero_nudge_max_dy_720))) +
                " turn_skip=" + std::to_string(static_cast<int>(std::lround(hot_tuning.pre_cast_turn_skip_deg))) +
                " up_cy=" + std::to_string(static_cast<int>(std::lround(hot_tuning.upper_bank_min_cy_720))) +
                " low_cy=" + std::to_string(static_cast<int>(std::lround(hot_tuning.lower_bank_max_cy_720))) +
                " sil=" + std::to_string(static_cast<int>(std::lround(tuning.wl_knock_silence_s * 10.0))) +
                " dx_wl=" + std::to_string(static_cast<int>(std::lround(hot_tuning.side_level_max_dx_wl_720))) + ")");
    }
}

void PondPatrolSession::cache_water_scene(const detail::PondSceneSegment& src_scene, const ImageView& route_m) {
    if (!pond_scene_water_valid(src_scene)) return;
    detail::PondSceneSegment cached{};
    cached.size = src_scene.size;
    cached.white_line_mask = src_scene.white_line_mask.empty() ? Image{} : src_scene.white_line_mask.clone();
    cached.soil_mask = src_scene.soil_mask.empty() ? Image{} : src_scene.soil_mask.clone();
    cached.water.mask_small = src_scene.water.mask_small.clone();
    cached.water.mode = src_scene.water.mode;
    cached.water.river_area_720 = src_scene.water.river_area_720;
    cached.water.river_ratio = src_scene.water.river_ratio;
    cached.water.med_h = src_scene.water.med_h;
    cached.water.med_v = src_scene.water.med_v;
    cached.hud_valid = src_scene.hud_valid.clone();
    cached.from_onnx = src_scene.from_onnx;
    cached.water_px = src_scene.water_px;
    cached.soil_px = src_scene.soil_px;
    last_valid_water_scene = std::move(cached);
    last_valid_route_mask = route_m.empty() ? Image{} : Image::from_view(route_m);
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
    stall_bypass_wrap_after_backout = false;
    stall_bypass_narrow_rim = false;
    stall_progress_confirm = 0;
    stall_retract_attempts_in_episode = 0;
    need_stall_reseat = false;
    need_stall_bypass_plan = false;
}

void PondPatrolSession::maybe_count_running_lap() {
    if (!tuning.running_mode) return;
    // 诚实计圈：必须同时满足本圈净转角 >= 340° 且真实前向巡航步数 >= 12，杜绝原地打转刷假圈。
    if (std::abs(running_mode_lap_yaw_deg) >= 340.0 && running_mode_lap_move_steps >= 12) {
        const double now_lap_s = ctx.clock->now_s();
        const double lap_dt = std::max(0.0, now_lap_s - running_mode_lap_start_s);
        ++running_mode_laps;
        running_mode_lap_yaw_deg = 0.0;
        running_mode_lap_move_steps = 0;
        running_mode_lap_start_s = now_lap_s;
        detail::emit_info(
            ctx,
            "[跑步模式] 完成第 " + std::to_string(running_mode_laps) + " 圈（本圈 " +
                std::to_string(static_cast<int>(std::lround(lap_dt))) + "s，累计转角 " +
                std::to_string(static_cast<int>(std::lround(std::abs(running_mode_cum_yaw_deg)))) +
                "°，主动转镜 " + std::to_string(running_mode_slew_count) +
                " 次，拦截倒退 " + std::to_string(running_mode_backward_blocks) + " 次）");
    }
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
    invalidate_pond_seg_reuse();
    pond_fish_gate.reset_full_detect_timer();
    if (moved && std::isfinite(yaw_deg) && std::abs(yaw_deg) >= 1.0) {
        ++running_mode_slew_count;
        running_mode_cum_yaw_deg += yaw_deg;
        running_mode_lap_yaw_deg += yaw_deg;
        maybe_count_running_lap();
    }
}

int PondPatrolSession::handle_net_boundary(const ImageView& frame, bool require_visual_hint) {
    // 对齐海岸巡逻零冗余 OCR 架构：正常活动期仅每 2s 跑零 OCR 弹窗视觉线索预检（unconditional=0.0），
    // 消除每竿钓获后与后台异步渔获 OCR 线程撞锁阻塞 ~110ms；停帧 >=2.5s / HUD 丢失 / 丢线时仍触发无条件 OCR。
    const auto nr = require_visual_hint
                        ? net_guard.check_throttled(ctx, frame, &stick, 2.0, true, 0.0)
                        : net_guard.check_and_recover(ctx, frame, &stick, false);
    if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
    if (nr.recovered()) {
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        invalidate_pond_seg_reuse();
        pond_fish_gate.reset_full_detect_timer();
        if (patrol_jump.enabled) {
            ++patrol_jump_gen;
            patrol_jump.interrupt();
        }
        if (inner_bank_enabled) {
            inner_bank_turns.reset();
            inner_bank_snow_rechecks = 0;
        }
        ui_blocked_frames = 0;
        non_idle_hud_ticks = 0;
        active_line_patrol_ticks = 0;
        active_line_since_s = -1.0;
        active_line_retract_fail_streak = 0;
        last_active_retract_fail_s = -1e9;
        aim_recovery_verified_idle_this_tick = false;
        route_lost_frames = 0;
        dead_end_ticks = 0;
        unchanged_moves = 0;
        reliable_still = 0;
        stable_follow_ticks = 0;
        canopy_missing_ticks = 0;
        reset_stall_heal();
        fail_skip_zone.clear();
        rod_select_attempts = 0;
        return 1;
    }
    if (nr.is_fatal()) pond_network_fatal = true;
    fail(nr.error_code.empty() ? "network_fatal" : nr.error_code, nr.message);
    return -1;
}

bool PondPatrolSession::poll_visit_request_passive(const ImageView& fv) {
    if (!visit_whitelist_enabled || fv.empty() || ctx.should_stop()) {
        return false;
    }
    return detail::handle_pond_visit_request(
               ctx, fv, popup_state.visit_request,
               cfg.auto_accept_visit, cfg.visit_whitelist) == detail::PondVisitRequestStatus::Clicked;
}

bool PondPatrolSession::execute_patrol_jump_step() {
    if (!patrol_jump.execute_jump_forward(ctx, stick, kHeadingForward)) {
        return false;
    }
    route_lost_frames = 0;
    dead_end_ticks = 0;
    canopy_missing_ticks = 0;
    clear_stale_turn_state();
    corner_gate.burst_steps = 0;
    corner_gate.burst_deg = 0.0;
    corner_turn_defer_ticks = 0;
    fail_skip_zone.clear();
    skip_zone_walk_steps = 0;
    clear_motion_anchor();
    invalidate_pond_seg_reuse();
    pond_fish_gate.reset_full_detect_timer();
    last_seen_straight = false;
    return true;
}

PondFlow PondPatrolSession::execute_inner_bank_turn(double raw_dx_720, bool is_missing) {
    release_sprint_hold(TouchReleaseReason::Interact);
    const double now_s = ctx.clock->now_s();
    const bool after_pause =
        !moved || ((last_patrol_step_s > -1e8) && ((now_s - last_patrol_step_s) > 3.0));
    const InnerBankTurnDecision dec =
        inner_bank_turns.record_turn(raw_dx_720, inner_bank_route.inward, after_pause);
    if (dec.newly_locked && inner_bank_route.inward != 0) {
        detail::emit_info(
            ctx,
            std::string("沿内岸连续反向转动，暂时固定向") +
                (inner_bank_route.inward > 0 ? "左" : "右") + "侧找岸。");
    }
    if (dec.action == InnerBankTurnAction::BankLost) {
        emit_stuck_shot(ctx, "pond_inner_bank_lost", "turn_budget_exhausted", nullptr, &shot_throttle);
        fail("pond_inner_bank_lost", "分段环塘内岸连续转向未重新找到岸线，已安全停机");
        return PondFlow::BreakLoop;
    }
    if (dec.action == InnerBankTurnAction::Repitch) {
        clear_stale_turn_state();
        route_lost_frames = 0;
        dead_end_ticks = 0;
        detail::emit_info(ctx, "沿内岸连续转向仍未前进，重新压低镜头寻找岸线。");
        if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            (void)lock_top_down_pitch(ctx, stick, nav_profile.startup_pitch_passes);
        }
        clear_motion_anchor();
        return PondFlow::ContinueTick;
    }
    if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
        (void)stick.drag_camera(dec.effective_dx_720, 0.0, 6, 0.014, /*resume_move=*/false);
        apply_camera_yaw_rotation(dec.effective_dx_720 * nav_profile.top_down_deg_per_px_720);
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            ctx.clock->sleep_s(is_missing ? 0.07 : 0.055);
        }
    }
    route_lost_frames = 0;
    dead_end_ticks = 0;
    clear_motion_anchor();
    return PondFlow::ContinueTick;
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

void PondPatrolSession::run() {
    if (tuning.running_mode && cfg.route_material == "white_line") {
        const bool completed = run_white_line_running_mode();
        stick.release_all();
        if (!completed && out.error_code.empty()) {
            out.error_code = ctx.should_stop() ? "stopped" : "pond_running_interrupted";
        }
        session.finish(ctx.should_stop() ? "stopped" : (completed ? "completed" : "interrupted"));
        return;
    }
    if (tuning.running_mode) {
        detail::emit_info(
            ctx,
            std::string("已开启跑步模式（只巡逻不钓鱼，强制纯左/右侧锁水 + 强转镜 + 单向前进，目标 ") +
                (tuning.running_mode_target_laps > 0
                     ? (std::to_string(tuning.running_mode_target_laps) + " 圈")
                     : std::string("持续绕塘")) +
                "）");
    } else {
        detail::emit_info(ctx, cfg.enable_sprint
                                   ? "鱼塘沿线视觉钓鱼：不开地图、直道可选疾跑；丢失路线或鱼影时停止触控"
                                   : "鱼塘沿线视觉钓鱼：不开地图、不疾跑；丢失路线或鱼影时停止触控");
    }
    if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        (void)lock_top_down_pitch(ctx, stick, nav_profile.startup_pitch_passes);
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            detail::emit_info(ctx, "鱼塘沿线钓鱼开局已自动压至俯视角");
        }
    }
    if (!tuning.running_mode && cfg.no_catch_notify) {
        pond_no_catch_alert.start(start_s, route_metrics.paused_s());
    }

    while (!ctx.should_stop() && !elapsed(ctx, deadline)) {
        PETIT_OP_ROUND(ctx);
        // ts.fp_scope 在 run_preamble_and_watchdog 截屏后绑定 tick_fp，并在本拍作用域结束时先于 frame_img 解绑。
        PondTickState ts{};
        ts.iter_start_s = ctx.clock->now_s();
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
    // 在格式化最终鱼获汇总与结束指标前强制排空异步结算队列，保证末条鱼名写入 out.harvest_counts 且不残留悬空回调。
    if (ctx.async_catch_settler != nullptr) {
        ctx.async_catch_settler->drain();
    }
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
        funnel.emit_summary_metric(ctx, "PetitInlandLakeFishing");
    }
    {
        const double wall_s = std::max(0.001, ctx.clock->now_s() - start_s);
        const double fish_h = static_cast<double>(out.total_catches) * 3600.0 / wall_s;
        PETIT_DBG_LOG(
            ctx,
            "[TELEM][POND_KPI] wall_ms=" + std::to_string(static_cast<int>(std::lround(wall_s * 1000.0))) +
                " catches=" + std::to_string(out.total_catches) +
                " casts=" + std::to_string(out.casts_attempted) +
                " fish_h=" + std::to_string(static_cast<int>(std::lround(fish_h * 10.0))) + "/10" +
                " nav_ms=" + std::to_string(static_cast<int>(std::lround(kpi.nav_ms))) +
                " nav_steps=" + std::to_string(kpi.nav_steps) +
                " pre_aim_ms=" + std::to_string(static_cast<int>(std::lround(kpi.pre_aim_ms))) +
                " reacq_ms=" + std::to_string(static_cast<int>(std::lround(kpi.pre_aim_reacq_ms))) +
                " pre_turns=" + std::to_string(kpi.pre_aim_turns) +
                " empty_skips=" + std::to_string(kpi.pre_aim_empty_skips) +
                " aim_hit_ms=" + std::to_string(static_cast<int>(std::lround(kpi.aim_hit_ms))) +
                " aim_hits=" + std::to_string(kpi.aim_hits) +
                " aim_fail_ms=" + std::to_string(static_cast<int>(std::lround(kpi.aim_fail_ms))) +
                " aim_fails=" + std::to_string(kpi.aim_fails) +
                " float_ms=" + std::to_string(static_cast<int>(std::lround(kpi.float_ms))) +
                " float_src=" + std::to_string(kpi.float_early) + "/" +
                std::to_string(kpi.float_hud) + "/" + std::to_string(kpi.float_non_idle) + "/" +
                std::to_string(kpi.float_cv) + "/" + std::to_string(kpi.float_unverified) +
                " reel_phase_ms=" + std::to_string(static_cast<int>(std::lround(kpi.reel_phase_ms))) +
                " post_ms=" + std::to_string(static_cast<int>(std::lround(kpi.post_ms))) +
                " eat_ms=" + std::to_string(static_cast<int>(std::lround(kpi.post_eat_ms))) +
                " pitch_ms=" + std::to_string(static_cast<int>(std::lround(kpi.post_pitch_ms))) +
                " chain_ms=" + std::to_string(static_cast<int>(std::lround(kpi.post_chain_ms))) +
                " chain_hits=" + std::to_string(kpi.post_chain_hits) +
                " vo_saved=" + std::to_string(kpi.vo_saved_moving) + "+" + std::to_string(kpi.vo_saved_unobs) +
                " reseats=" + std::to_string(stall_reseat_count) +
                " bypasses=" + std::to_string(stall_bypass_steps_total));
    }
    if (const std::string wd_summary = stall_watchdog.stats().format_summary_cn(); !wd_summary.empty()) {
        detail::emit_info(ctx, wd_summary);
    }
    if (const std::string audit_summary = skip_audit.format_summary_cn(); !audit_summary.empty()) {
        detail::emit_info(ctx, audit_summary);
    }
    if (const std::string drop_summary = confirm_drop_stats.format_summary_cn(); !drop_summary.empty()) {
        detail::emit_info(ctx, drop_summary);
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
    AsyncCatchSettler::ScopedDrain async_drain(ctx.async_catch_settler);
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
    // 统一起步：启用「地图寻路到开始点」或「初始化导航点」时，先标定或导航到鱼塘起点并自动走上白线/地砖，
    // 返回后 NavSession 自动销毁，彻底停用地图寻路，交由下方所选模式执行！
    if (cfg.map_nav_to_start || cfg.init_start_point) {
        VirtualJoystick nav_joy(*ctx.touch, *ctx.mapper, *ctx.clock);
        nav::StartPointNavConfig sp_cfg{};
        sp_cfg.map_nav_to_start = cfg.map_nav_to_start;
        sp_cfg.init_start_point = cfg.init_start_point;
        sp_cfg.auto_nav_to_coast = false;
        sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
        sp_cfg.timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
        sp_cfg.task_tag = "pond_fishing";
        sp_cfg.island_id = cfg.island_id;
        sp_cfg.auto_jump = cfg.fishing.auto_jump;
        sp_cfg.seek_white_line_on_arrival = (cfg.nav_mode != "map_patrol");
        sp_cfg.route_material = cfg.route_material;
        sp_cfg.custom_hsv = cfg.custom_hsv;
        sp_cfg.use_onnx = cfg.fishing.use_onnx;
        sp_cfg.sunrise = cfg.sunrise;
        sp_cfg.sunset = cfg.sunset;
        sp_cfg.now_epoch_sec_override = cfg.now_epoch_sec_override;
        (void)nav::navigate_to_task_start_point(ctx, nav_joy, sp_cfg);
        if (ctx.should_stop()) {
            fail("stopped", "已停止鱼塘钓鱼");
            return out;
        }
    }
    if (cfg.nav_mode == "map_patrol") {
        PatrolFishingConfig map_cfg = cfg.fishing;
        map_cfg.nav_mode = "map_patrol";
        map_cfg.use_map = true;
        map_cfg.map_nav_to_start = false;
        map_cfg.init_start_point = false;
        map_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
        map_cfg.map_nav_timeout_s = cfg.map_nav_timeout_s;
        map_cfg.use_cached_map = true;
        map_cfg.island_id = cfg.island_id;
        return run_river_fishing(ctx, map_cfg);
    }
    pond_internal::PondPatrolSession session(ctx, cfg, out);
    session.run();
    return out;
}

} // namespace petit
