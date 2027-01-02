#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "../aim/aim_r24_guards.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/stamina_resupply.hpp"

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::run_fish_step(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const OceanSegmentResult& ocean = ts.scene.ocean;
    const Image& pier_mask = ts.scene.pier_mask_small;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const bool out_of_zone = ts.out_of_zone;
    (void)ocean;

    // 0b. 浅滩滞留守卫前置到鱼影检测之前：防止在 3%~6% 浅滩边缘因反复瞄准失手/取消 `continue` 永远跳过浅滩脱困。
    //
    // 但「深海占比低」不等于「钓不到鱼」：鱼影门控实测 0.6% 深海就能工作，
    // 旧的 0.06 门槛会把整条可钓浅滩判成死水，每 14s 赶一次人，
    // 表现为「明明能沿着浅滩钓，却一直在莫名其妙掉头」。
    if (!cfg.patrol_only) {
        const double dt_shallow = std::clamp(now - last_shallow_eval_t, 0.0, 1.5);
        last_shallow_eval_t = now;
        // 当日间焦散青绿浅海 (scene.ocean.ocean_ratio >= 0.08 且非纯潮滩补洞) 清晰可见时属于正常可钓浅湾，
        // 绝不计入死水浅滩滞留或强行掉头，彻底修复青绿浅滩凸角莫名转头。
        const bool has_fishable_cyan_ocean = (scene.ocean.ocean_ratio >= 0.08 && !scene.used_tidal_fallback);
        const bool shallow_zone =
            !out_of_zone && !has_fishable_cyan_ocean && scene.raw_deep_ocean_ratio < 0.015 &&
            (coast.ocean_ratio >= 0.03 || scene.used_tidal_fallback);
        if (shallow_zone) {
            shallow_patrol_sec += dt_shallow;
            if (res.casts_attempted > shallow_baseline_casts) {
                shallow_baseline_casts = res.casts_attempted;
                shallow_patrol_sec = 0.0;
            }
            const double stay_limit = scene.raw_deep_ocean_ratio < 0.005 ? 25.0 : 50.0;
            if (shallow_patrol_sec >= stay_limit && (deadline - ctx.clock->now_s()) >= 6.0) {
                shallow_patrol_sec = 0.0;
                low_raw_ocean_ticks = 0;
                const auto esc_nav = run_map_nav_to_coast(
                    "持续滞留不可钓浅滩区域（纯深海占比偏低），切换地图寻路前往开阔深海海岸……");
                if (esc_nav != MapCoastNavOutcome::NotRun) {
                    return TickFlow::ContinueTick;
                }
                if (!one_way) {
                    detail::emit_info(ctx, "持续滞留不可钓浅滩且无地图可用，执行 S-curve 掉头驶离浅滩");
                    do_turn_around();
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
            }
        } else if (has_fishable_cyan_ocean || scene.raw_deep_ocean_ratio >= 0.015) {
            shallow_patrol_sec = 0.0;
            shallow_baseline_casts = res.casts_attempted;
        }
    }

    // 1. 鱼影检测 + 2 帧确认（防浅滩单帧浪花/礁石误报）+ 俯视角估距靠岸 + 瞄准抛竿。
    //    当 coastal_seg.onnx 在宽浅滩触发 Branch 7b 补洞时，鱼影水域门控严格使用纯深海 raw_deep_mask_small，
    //    严禁在不可抛竿的浅滩涉水区把海草/水纹误当鱼影反复抛竿。
    if (!cfg.patrol_only && !out_of_zone &&
        (scene.raw_deep_ocean_ratio >= 0.008 || scene.ocean.ocean_ratio >= 0.06)) {
        const CastStrategyProfile cast_prof = resolve_effective_cast_strategy_profile(cfg.cast_strategy, ctx.resolver);
        const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(scene);
        const Image fish_excl = build_coastal_non_fish_exclusion_mask(scene, fv, ctx.mapper);
        auto search_timing = route_metrics.measure(RoutePhase::FishSearch);
        auto infer_timing = route_metrics.measure(RoutePhase::Inference);
        const double fish_det_t0 = ctx.clock->now_s();
        std::vector<FishShadow> fishes;
        const bool use_parallel_fish_boxes =
            ts.parallel_fish_boxes.has_value() && cfg.use_onnx && fish_ai != nullptr && fish_ai->ready();
        if (use_parallel_fish_boxes) {
            fishes = filter_onnx_fish_boxes(
                fv, *ctx.mapper, *ts.parallel_fish_boxes, fish_ocean.mask_small.view(),
                pier_mask.view(), exclude_xy, cfg.target_quality,
                /*min_y_720=*/55.0, /*max_y_720=*/585.0, /*water_tol_px_720=*/6.0,
                /*strict_water_inside=*/false, /*bazaar_layout=*/false, /*player_y_720=*/410.0,
                fish_excl.view());
            fish_cand_gate.mark_full_detect_ran(now);
        } else {
            // L1 节拍交错 + 经典 CV 级联鱼影初筛 + 周期兜底：
            // 纯巡海空窗期维持 >=0.18s (~5Hz) 节拍交错（奇拍 coastal_seg、偶拍 fish_det），消除 10Hz 双模型堆叠与发热；
            // 一旦出现候选进入 2 帧确认或越界补抛 (can_try_cv_prefilter=false) 立即解除节流全速确认，零漏鱼、零确认延迟。
            const bool can_try_cv_prefilter =
                cfg.use_onnx && fish_ai != nullptr && fish_ai->ready() &&
                coastal_fish_confirm_streak == 0 && !route_recast.active();
            const double full_det_due_s = ts.reused_seg_this_tick ? 0.90 : 1.20;
            constexpr double kMinCruiseFishDetIntervalS = 0.18;
            const bool min_interval_due =
                !can_try_cv_prefilter || fish_cand_gate.is_full_detect_due(now, kMinCruiseFishDetIntervalS);
            const bool full_fallback_due =
                !can_try_cv_prefilter || fish_cand_gate.is_full_detect_due(now, full_det_due_s);
            bool cv_has_candidate = true;
            if (can_try_cv_prefilter && min_interval_due && !full_fallback_due) {
                const ImageView prev_v = prev_frame.empty() ? ImageView{} : prev_frame.view();
                cv_has_candidate = FrameMotionGate::has_water_fish_candidate(
                    fv, fish_ocean.mask_small.view(), prev_v.empty() ? nullptr : &prev_v);
            }
            const bool run_fish_det_this_tick = should_run_coastal_cruise_fish_det(
                can_try_cv_prefilter, min_interval_due, full_fallback_due, cv_has_candidate);
            if (run_fish_det_this_tick) {
                fishes = detect_fish_shadows(fv, *ctx.mapper, &fish_ocean,
                                             ctx.fish_detector, cfg.use_onnx,
                                             exclude_xy, cfg.target_quality,
                                             fish_ai, pier_mask.view(), fish_excl.view());
                if (cfg.use_onnx && fish_ai != nullptr && fish_ai->ready()) {
                    fish_cand_gate.mark_full_detect_ran(now);
                }
            }
        }
        ts.parallel_fish_boxes.reset();
        const double fish_det_s = std::max(0.0, ctx.clock->now_s() - fish_det_t0);
        funnel.record_stage_s(FunnelStage::Recognition, fish_det_s);
        infer_timing.finish();
        search_timing.finish();
        PETIT_IF_DEBUG(const std::size_t dbg_raw_fish_n = fishes.size(););
        const bool has_bobber_tpl = (ctx.vision != nullptr && ctx.vision->bobber.has_templates());
        const double s_cf_pre = std::max(0.25, ctx.mapper->scale());
        const Rect safe_pre = ctx.mapper->safe_rect();
        const double cx_mid_pre = static_cast<double>(safe_pre.x) + static_cast<double>(safe_pre.w) * 0.5;
        // 仅剔除角色脚后跟正后方 (|dx_720|<140 && cy_720>465) 或底边 UI 区 (>555) 的鱼影；
        // 位于左右侧海面 (|dx_720|>=140, cy_720<=555) 的近岸鱼影转屏后即落入正前方抛竿区。
        if (has_bobber_tpl) {
            fishes.erase(std::remove_if(fishes.begin(), fishes.end(), [&](const FishShadow& f) {
                const double cy_720 = static_cast<double>(f.cy - safe_pre.y) / s_cf_pre;
                // 以实际安全区中心 cx_mid_pre 折算 720p 横向偏移，避免 20:9 等宽屏以 640 错判中线。
                const bool side_ocean_fish =
                    std::abs(static_cast<double>(f.cx) - cx_mid_pre) / s_cf_pre >= 140.0;
                return cy_720 > (side_ocean_fish ? 555.0 : 465.0);
            }), fishes.end());
        }
        bool retrying_route_recast = false;
        if (route_recast.active()) {
            if (route_recast.expired(walk_time_s, now)) {
                detail::emit_info(ctx, "沿岸小步接近后未能靠近原超距鱼影，结束本次越界补抛追踪");
                exclude_xy = Point{route_recast.target().cx, route_recast.target().cy};
                route_recast.reset();
                coastal_fish_confirm_streak = 0;
                coastal_fish_confirm_pt.reset();
                fishes.clear();
            } else {
                const auto closer = route_recast.observe(
                    fishes, s_cf_pre, walk_time_s,
                    [&](const FishShadow& f) { return estimate_topdown_fish_dist_720(*ctx.mapper, {f.cx, f.cy}); });
                if (closer.has_value()) {
                    fishes = {*closer};
                    retrying_route_recast = true;
                } else {
                    fishes.clear();
                }
            }
        }
        const double cand_dist_pre = fishes.empty()
            ? 0.0
            : estimate_topdown_fish_dist_720(*ctx.mapper, {fishes.front().cx, fishes.front().cy});
        const double cand_cy_720 = fishes.empty()
            ? 0.0
            : (static_cast<double>(fishes.front().cy - safe_pre.y) / s_cf_pre);
        const double cand_abs_dx_720 = fishes.empty()
            ? 0.0
            : (std::abs(static_cast<double>(fishes.front().cx) - cx_mid_pre) / s_cf_pre);
        // 正前方过远鱼影、顶边即将被进瞄缩放顶出画面的鱼影 (cy<155 & dist>265 & |dx|<260) 或不可达深海远侧鱼影 (>310px)
        // 继续沿海岸疾跑靠近再停步瞄准，消除 340–365px 停步转镜撞水线空气墙后鱼影暂隐的 100% 失败空跑。
        const bool fish_still_far_ahead =
            !retrying_route_recast && has_bobber_tpl && !fishes.empty() &&
            ((cand_dist_pre > cast_prof.far_ahead_dist_720 && cand_cy_720 < cast_prof.far_ahead_cy_720) ||
             should_defer_top_edge_ahead_fish(retrying_route_recast, has_bobber_tpl, cand_dist_pre,
                                              cand_abs_dx_720, cand_cy_720) ||
             (cast_prof.fast_damped_first_jump && cand_dist_pre > 310.0));
        PETIT_IF_DEBUG(
            if (dbg_raw_fish_n > 0) {
                if (fishes.empty()) {
                    PETIT_DBG_LOG(ctx, "[CAND] raw=" + std::to_string(dbg_raw_fish_n) + " -> all_filtered_behind");
                } else if (fish_still_far_ahead) {
                    PETIT_DBG_LOG(ctx, "[CAND] raw=" + std::to_string(dbg_raw_fish_n) +
                                           " defer_far_ahead xy=(" + std::to_string(fishes.front().cx) + "," +
                                           std::to_string(fishes.front().cy) + ") dist=" +
                                           std::to_string(static_cast<int>(std::lround(cand_dist_pre))) +
                                           "px cy720=" + std::to_string(static_cast<int>(std::lround(cand_cy_720))) +
                                           " score=" + std::to_string(static_cast<int>(std::lround(fishes.front().score * 100.0))) + "%");
                }
            }
        );
        if (!fishes.empty() && !fish_still_far_ahead) {
            const FishShadow& cand = fishes.front();
            const double s_cf = s_cf_pre;
            const double cand_dx_720 = (static_cast<double>(cand.cx) - cx_mid_pre) / s_cf;
            const double cand_dy_up_720 =
                std::max(32.0, (static_cast<double>(safe_pre.y) + 420.0 * s_cf - static_cast<double>(cand.cy)) / s_cf);
            const double cand_abs_bearing_deg =
                std::abs(std::atan2(cand_dx_720, cand_dy_up_720) * (180.0 / VirtualJoystick::kPi));
            const bool far_or_side_cand = should_require_moving_2frame_fish_confirm(
                cand.from_onnx, retrying_route_recast, cand_dist_pre, cand_abs_bearing_deg);
            const bool high_conf_instant =
                (!cand.from_onnx) || (!far_or_side_cand && cand.score >= cast_prof.high_conf_instant_score);
            bool confirmed_fish = high_conf_instant;
            if (!confirmed_fish) {
                const double confirm_match_r = (far_or_side_cand ? 210.0 : 160.0) * s_cf;
                if (coastal_fish_confirm_pt.has_value() &&
                    std::hypot(static_cast<double>(cand.cx - coastal_fish_confirm_pt->x),
                               static_cast<double>(cand.cy - coastal_fish_confirm_pt->y)) <= confirm_match_r) {
                    ++coastal_fish_confirm_streak;
                } else {
                    coastal_fish_confirm_streak = 1;
                }
                coastal_fish_confirm_pt = Point{cand.cx, cand.cy};
                confirmed_fish = (coastal_fish_confirm_streak >= 2);
                if (!confirmed_fish) {
                    if (far_or_side_cand) {
                        // 远缘/大偏角首帧候选保持原摇杆与疾跑不断触，交由正常巡航进入下一 220ms 拍做移动 2 帧复核，
                        // 1 帧浪花/积雪假影零停步直接穿透，真实海鱼下一拍更近即锁定。
                        return TickFlow::NextStep;
                    }
                    // P0 必保修复：首帧候选停步前成对释放常驻镜头指与移动指，杜绝 contact 1 残留。
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    prev_frame = {};
                    ctx.clock->sleep_s(0.08);
                    return TickFlow::ContinueTick;
                }
            }
            if (confirmed_fish) {
                invalidate_seg_reuse();
                fish_cand_gate.reset_full_detect_timer();
                const double coastal_find_s = std::max(0.0, ctx.clock->now_s() - coastal_find_t0);
                funnel.record_stage_s(FunnelStage::FindFish, coastal_find_s);
                if (coastal_nav_steps > 0) {
                    funnel.record_stage_s(FunnelStage::PatrolNav, coastal_nav_sum_s);
                }
                PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=coastal find_ms=" +
                                       std::to_string(static_cast<int>(std::lround(coastal_find_s * 1000.0))) +
                                       " nav_ms=" +
                                       std::to_string(static_cast<int>(std::lround(coastal_nav_sum_s * 1000.0))) +
                                       " nav_steps=" + std::to_string(coastal_nav_steps) +
                                       " det_ms=" +
                                       std::to_string(static_cast<int>(std::lround(fish_det_s * 1000.0))) +
                                       " xy=(" + std::to_string(cand.cx) + "," + std::to_string(cand.cy) + ")" +
                                       " score=" + std::to_string(static_cast<int>(std::lround(cand.score * 100.0))) +
                                       "% onnx=" + std::to_string(cand.from_onnx ? 1 : 0) +
                                       " dist=" + std::to_string(static_cast<int>(std::lround(cand_dist_pre))) + "px");
                coastal_nav_sum_s = 0.0;
                coastal_nav_steps = 0;
                PETIT_IF_DEBUG([[maybe_unused]] const double dbg_cycle_t0 = ctx.clock->now_s(););
                coastal_fish_confirm_streak = 0;
                coastal_fish_confirm_pt.reset();
                if (retrying_route_recast) {
                    detail::emit_info(ctx, "沿岸巡逻已靠近原越界鱼影，补抛一次……");
                    route_recast.reset();
                }
                res.fish_sighted += static_cast<int>(fishes.size());
                pier_seen_ticks = 0;
                // P0 必保修复：确认遇鱼停步掏竿前必须同步释放 contact 1 镜头指与移动指。
                stick.release_camera(TouchReleaseReason::Interact);
                stick.release_move(TouchReleaseReason::Interact);
                if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                    // 二次短确认：优先用常驻 HUD 分类器核验是否已持竿（<0.3ms 免 0.22s 睡眠），否则改 2×0.08s 轮询早退。
                    bool rod_confirmed_missing =
                        !HudIconTinyClassifier::probe_fishing_hud(fv, *ctx.mapper).is_idle_rod_equipped(0.85f);
                    if (rod_confirmed_missing && ctx.frames && ctx.clock && !ctx.should_stop()) {
                        for (int rchk = 0; rchk < 2 && rod_confirmed_missing && !ctx.should_stop(); ++rchk) {
                            ctx.clock->sleep_s(0.08);
                            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                if (ctx.hud_probe->is_rod_equipped(rc.value.view(), *ctx.mapper)) {
                                    rod_confirmed_missing = false;
                                }
                            }
                        }
                    }
                    if (rod_confirmed_missing) {
                        // 先排查是否因上一次抛竿未收线导致右侧工具栏隐藏，再补掏钓竿。
                        const RetractLineOutcome retract_rc = retract_line_if_active_detailed(ctx, fv, 0.12);
                        if (retract_rc == RetractLineOutcome::RetractedToIdle) {
                            prev_frame = {};
                            nav_trk.reset(ctx.clock->now_s());
                            return TickFlow::ContinueTick;
                        }
                        if (retract_rc == RetractLineOutcome::RetractFailed) {
                            detail::emit_warn(ctx, "海岸见鱼前置自动收杆未能在上限内恢复空闲HUD，跳过旧帧切竿并下一拍复核");
                            prev_frame = {};
                            nav_trk.reset(ctx.clock->now_s());
                            return TickFlow::ContinueTick;
                        }
                        if (retract_rc == RetractLineOutcome::Aborted) {
                            if (ctx.should_stop()) {
                                return TickFlow::BreakLoop;
                            }
                            prev_frame = {};
                            nav_trk.reset(ctx.clock->now_s());
                            return TickFlow::ContinueTick;
                        }
                        if ((ctx.clock->now_s() - last_rod_equip_t) < 15.0) {
                            // 仅在上一次掏竿失败后的 15s 冷却期内跳过，严禁空手落入抛竿流程。
                            exclude_xy = Point{cand.cx, cand.cy};
                            prev_frame = {};
                            nav_trk.reset(ctx.clock->now_s());
                            return TickFlow::ContinueTick;
                        }
                        detail::ensure_rod_equipped(ctx, fv);
                        bool equipped_ok = false;
                        if (ctx.frames && !ctx.should_stop()) {
                            if (auto eq = ctx.frames->capture(); eq.ok() && !eq.value.empty()) {
                                equipped_ok = ctx.hud_probe->is_rod_equipped(eq.value.view(), *ctx.mapper);
                            }
                        }
                        if (!equipped_ok) {
                            ++rod_equip_fail_streak;
                            if (rod_equip_fail_streak >= 2) {
                                detail::emit_warn(ctx, "连续 2 次掏竿未生效，疑似残留界面/拍照态遮挡，执行通用界面恢复……");
                                (void)recover_from_accidental_dialogue(
                                    ctx, &stick, 8.0, /*relock_pitch_after=*/true);
                                rod_equip_fail_streak = 0;
                                last_rod_equip_t = -1e9;
                            } else {
                                last_rod_equip_t = ctx.clock->now_s();
                            }
                            prev_frame = {};
                            nav_trk.reset(ctx.clock->now_s());
                            return TickFlow::ContinueTick;
                        }
                        rod_equip_fail_streak = 0;
                        last_rod_equip_t = -1e9;
                    }
                } else {
                    rod_equip_fail_streak = 0;
                }
                if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);
                // R35：钓鱼前锁定巡逻海侧方向，钓完强制按原锁定方向快速复位，绝不瞎猜往左还是往右走。
                const OceanSide pre_fish_locked_side =
                    (side != OceanSide::None) ? side : last_known_side;
                FishShadow target = cand;
                // 09-L: 单帧作用域像素摘要缓存（消除裸指针地址复用悬垂隐患）并严格透传 cfg.use_onnx；
                // 预置当前巡海帧 fv 摘要与分割结果，正前直抛鱼零转镜时直接复用，省去入口 1 次抓帧 + 1 次 coastal_seg.onnx。
                CoastalSceneSegment shared_scene = scene;
                bool shared_scene_computed = !fv.empty();
                std::uint64_t shared_scene_hash =
                    shared_scene_computed ? detail::compute_frame_scene_cache_hash(fv) : 0u;
                int shared_scene_w = shared_scene_computed ? fv.width() : 0;
                int shared_scene_h = shared_scene_computed ? fv.height() : 0;
                auto get_scene_for = [&](const ImageView& rf) -> const CoastalSceneSegment& {
                    const std::uint64_t frame_hash = detail::compute_frame_scene_cache_hash(rf);
                    if (!shared_scene_computed || frame_hash != shared_scene_hash ||
                        rf.width() != shared_scene_w || rf.height() != shared_scene_h) {
                        shared_scene = seg_frame(rf);
                        shared_scene_computed = true;
                        shared_scene_hash = frame_hash;
                        shared_scene_w = rf.width();
                        shared_scene_h = rf.height();
                    }
                    return shared_scene;
                };
                auto reacquire_fn = [&](const ImageView& rf) {
                    const CoastalSceneSegment& rsc = get_scene_for(rf);
                    const OceanSegmentResult rfo = build_fish_shadow_ocean_mask(rsc);
                    const Image rexcl = build_coastal_non_fish_exclusion_mask(rsc, rf, ctx.mapper);
                    return detect_fish_shadows(rf, *ctx.mapper, &rfo,
                                               ctx.fish_detector, cfg.use_onnx,
                                               std::nullopt, cfg.target_quality,
                                               fish_ai, rsc.pier_mask_small.view(), rexcl.view());
                };
                // 转镜对准鱼影专用高分 ROI 轻量复检（零 coastal_seg）：
                // 绕开裸全图 1280x720 缩放导致的远/中距海鱼影漏检（R4 实测 4 次落回合成坐标 (640,y) 触发空瞄取消），
                // 直接裁剪覆盖上半海面主视野与预测点的宽 ROI 以 0.72 缩放比 + 0.18 门限复检，与 detect_with_ocean_mask 等效分辨率。
                auto cam_reacquire_fn = [&](const ImageView& rf) -> std::vector<FishShadow> {
                    if (!(cfg.use_onnx && fish_ai != nullptr && fish_ai->ready() && ctx.mapper != nullptr)) {
                        return reacquire_fn(rf);
                    }
                    const double s_c = std::max(0.25, ctx.mapper->scale());
                    const Rect safe_c = ctx.mapper->safe_rect();
                    const int roi_x0 = std::clamp(
                        std::min(static_cast<int>(std::floor(safe_c.x + safe_c.w * 0.12)),
                                 static_cast<int>(std::floor(target.cx - 260.0 * s_c))),
                        safe_c.x, std::max(safe_c.x, safe_c.right() - 16));
                    const int roi_x1 = std::clamp(
                        std::max(static_cast<int>(std::ceil(safe_c.right() - safe_c.w * 0.12)),
                                 static_cast<int>(std::ceil(target.cx + 260.0 * s_c))),
                        roi_x0 + 16, safe_c.right());
                    const int roi_y0 = std::clamp(
                        std::min(static_cast<int>(std::floor(safe_c.y + safe_c.h * 0.03)),
                                 static_cast<int>(std::floor(target.cy - 180.0 * s_c))),
                        safe_c.y, std::max(safe_c.y, safe_c.bottom() - 16));
                    const int roi_y1 = std::clamp(
                        std::max(static_cast<int>(std::ceil(safe_c.y + safe_c.h * 0.72)),
                                 static_cast<int>(std::ceil(target.cy + 180.0 * s_c))),
                        roi_y0 + 16, safe_c.bottom());
                    FishRoiPreprocessOptions cam_roi_opts{};
                    cam_roi_opts.suppress_non_water = false;
                    cam_roi_opts.max_scale_720 = 0.72;
                    const Rect cam_roi{roi_x0, roi_y0, roi_x1 - roi_x0, roi_y1 - roi_y0};
                    const auto boxes = fish_ai->detect_in_roi(
                        rf, cam_roi, /*conf_fish=*/0.18, /*conf_gold=*/0.24, /*nms_iou=*/0.45,
                        ImageView{}, ImageView{}, cam_roi_opts);
                    if (boxes.empty()) return {};
                    const double cx_mid_c = static_cast<double>(safe_c.x) + static_cast<double>(safe_c.w) * 0.5;
                    const double player_y_c = static_cast<double>(safe_c.y) + 420.0 * s_c;
                    const double min_y_c = static_cast<double>(safe_c.y) + 40.0 * s_c;
                    const double max_y_c = static_cast<double>(safe_c.y) + 605.0 * s_c;
                    const double min_x_c = static_cast<double>(safe_c.x) + 12.0 * s_c;
                    const double max_x_c = static_cast<double>(safe_c.right()) - 12.0 * s_c;
                    std::vector<FishShadow> out;
                    out.reserve(boxes.size());
                    for (const auto& b : boxes) {
                        const double bw = b.x2 - b.x1;
                        const double bh = b.y2 - b.y1;
                        if (bw <= 1.0 || bh <= 1.0) continue;
                        if (cfg.target_quality == "gold" && !b.is_gold) continue;
                        const double fcx = 0.5 * (b.x1 + b.x2);
                        const double fcy = 0.5 * (b.y1 + b.y2);
                        if (fcx < min_x_c || fcx > max_x_c || fcy < min_y_c || fcy > max_y_c) continue;
                        // 剔除角色头身正中误检框
                        if (std::abs(fcx - cx_mid_c) <= 28.0 * s_c &&
                            fcy >= (player_y_c - 72.0 * s_c) && fcy <= (player_y_c + 24.0 * s_c)) {
                            continue;
                        }
                        FishShadow fs{};
                        fs.cx = static_cast<int>(std::lround(fcx));
                        fs.cy = static_cast<int>(std::lround(fcy));
                        fs.box = Rect{
                            static_cast<int>(std::floor(b.x1)),
                            static_cast<int>(std::floor(b.y1)),
                            std::max(1, static_cast<int>(std::ceil(bw))),
                            std::max(1, static_cast<int>(std::ceil(bh))),
                        };
                        fs.area_px_720 = static_cast<int>(std::lround((bw * bh) / (s_c * s_c)));
                        fs.score = b.score;
                        fs.is_gold = b.is_gold;
                        fs.from_onnx = true;
                        fs.branch = "onnx_cam_fast";
                        out.push_back(std::move(fs));
                    }
                    return out;
                };
                // 按所选抛竿策略执行对心转屏与靠岸走近，钓完原路回正。
                double pre_aim_cam_dx = 0.0;
                double pre_aim_body_heading_deg = 0.0;
                bool has_pre_aim_body_heading = false;
                bool cam_reacquired_after_turn = true;
                const auto nav_dpp = nav.calibrated_deg_per_camera_px();
                double aligned_deg = 9999.0;
                center_camera_on_fish(ctx, stick, target, cam_reacquire_fn, pre_aim_cam_dx,
                                      cast_prof.cam_max_total_dx, cast_prof.cam_max_iters, cfg.cast_strategy,
                                      nav_dpp, &aligned_deg, &cam_reacquired_after_turn);
                if (std::abs(pre_aim_cam_dx) >= 1.0) {
                    // 镜头发生水平旋转后，停步前的 shared_scene 水体掩膜已不再对齐当前视角，
                    // 标记失效以便后续靠岸或进瞄按需最多刷新 1 次（省去转镜中每步重复分割）。
                    shared_scene_computed = false;
                }
                if (aligned_deg < 9000.0) {
                    pre_aim_body_heading_deg = aligned_deg;
                    has_pre_aim_body_heading = true;
                }
                auto coast_water_mask_fn = [&](const ImageView& rf) -> Image {
                    const CoastalSceneSegment& rsc = get_scene_for(rf);
                    return (rsc.used_tidal_fallback && !rsc.raw_deep_mask_small.empty())
                               ? rsc.raw_deep_mask_small
                               : rsc.ocean.mask_small;
                };
                // 海岸开阔滩面（配合 420px 全屏抛竿拖拽与 Wave 3 紧实线收心）：275px 以内海鱼直接原地秒抛，
                // 超过 275px 的远距海鱼（Run 9 实测 289~302px 顶边易进瞄出画取消）先一步贴岸至 225px 舒适区。
                const double kApproachTriggerDist720 = std::min(cast_prof.approach_trigger_dist_720, 275.0);
                const double kApproachIdealDist720 = std::min(cast_prof.approach_ideal_dist_720, 225.0);
                const double kRejectDist720 = cast_prof.reject_dist_720;
                const ImageView* approach_seed_frame =
                    (std::abs(pre_aim_cam_dx) < 1.0 && !fv.empty()) ? &fv : nullptr;
                const ApproachFishResult ap = has_bobber_tpl
                    ? approach_fish_in_topdown_view(
                          ctx, stick, target, reacquire_fn, coast_water_mask_fn,
                          /*trigger_dist_720=*/kApproachTriggerDist720,
                          /*ideal_dist_720=*/kApproachIdealDist720,
                          /*max_steps=*/3, &pre_aim_cam_dx, approach_seed_frame)
                    : ApproachFishResult{};
                if (cast_prof.recenter_after_approach && ap.reacquired && !ctx.should_stop()) {
                    const double post_dx_720 = (static_cast<double>(target.cx) - cx_mid_pre) / s_cf_pre;
                    if (std::abs(post_dx_720) > cast_prof.recenter_post_dx_thresh) {
                        const double cam_before_recenter = pre_aim_cam_dx;
                        double re_aligned_deg = 9999.0;
                        center_camera_on_fish(ctx, stick, target, cam_reacquire_fn, pre_aim_cam_dx,
                                              cast_prof.recenter_max_total_dx, cast_prof.recenter_max_iters,
                                              cfg.cast_strategy, nav_dpp, &re_aligned_deg, &cam_reacquired_after_turn);
                        if (std::abs(pre_aim_cam_dx - cam_before_recenter) >= 1.0) {
                            shared_scene_computed = false;
                        }
                        if (re_aligned_deg < 9000.0) {
                            pre_aim_body_heading_deg = re_aligned_deg;
                            has_pre_aim_body_heading = true;
                        }
                    }
                }
                if (coast_patrol_use_map_nav && std::abs(pre_aim_cam_dx) >= 1.0) {
                    nav::record_cam_drag_yaw(nav, pre_aim_cam_dx);
                }
                auto restore_and_skip_fish = [&]() -> TickFlow {
                    if (!ctx.should_stop() && std::abs(pre_aim_cam_dx) >= 15.0) {
                        const int restore_steps = cast_prof.fast_damped_first_jump ? 3 : 5;
                        const double restore_step_s = cast_prof.fast_damped_first_jump ? 0.011 : 0.018;
                        (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, restore_steps, restore_step_s, /*resume_move=*/false);
                        if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                    }
                    last_hb_t = ctx.clock->now_s();
                    place_history.clear();
                    place_warned = false;
                    stall_grace_until = last_hb_t + 2.2;
                    prev_frame = {};
                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                    return TickFlow::ContinueTick;
                };
                // ONNX + 抛竿圈瞄准路径下，转屏对准后若高分 ROI 未复检到真鱼且未触发靠岸步（ap.steps_taken==0），
                // 用完整海洋掩膜 reacquire_fn 终审 1 帧（同时顺手刷新 shared_scene 供进瞄复用，零额外 coastal_seg）：
                // 若仍无真实鱼影，直接 0.3s 回镜续巡，彻底杜绝拿着合成预测坐标 (640,y) 闯进抛竿瞄准镜浪费 3.5s。
                const bool onnx_reticle_aim_active =
                    has_bobber_tpl && cfg.use_onnx && fish_ai != nullptr && fish_ai->ready();
                if (onnx_reticle_aim_active && !cam_reacquired_after_turn && ap.steps_taken == 0 &&
                    ctx.frames && !ctx.should_stop()) {
                    if (auto vcap = ctx.frames->capture(); vcap.ok() && !vcap.value.empty()) {
                        const auto verified = reacquire_fn(vcap.value.view());
                        if (const FishShadow* vf = find_nearest_fish_shadow(
                                verified, target.cx, target.cy, 360.0 * s_cf_pre)) {
                            target = *vf;
                            cam_reacquired_after_turn = true;
                        } else if (!verified.empty()) {
                            target = verified.front();
                            cam_reacquired_after_turn = true;
                        }
                    }
                    if (!cam_reacquired_after_turn) {
                        detail::emit_info(ctx, "转屏对准后未复检到真实鱼影，快速回正继续巡海");
                        return restore_and_skip_fish();
                    }
                }
                const int est_dist_720 = static_cast<int>(std::lround(
                    estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy})));
                const double final_dx_720 = std::abs(static_cast<double>(target.cx) - cx_mid_pre) / s_cf_pre;
                const double final_dy_up_720 = (static_cast<double>(safe_pre.y) + 420.0 * s_cf_pre - static_cast<double>(target.cy)) / s_cf_pre;
                // 高置信 ONNX 鱼影在俯视角靠岸走近 1..2 步后若仅被浅水浪花瞬时遮挡 1 步 (!ap.reacquired && ap.lost_steps <= 1)，
                // 只要几何投影估距已落入 95..325px 舒适射程，直接切入抛竿瞄准镜由 strict_hit 二次复核；
                // 若连续 >=2 步追近均未再见鱼影 (lost_steps >= 2)，说明鱼已游离/出画，直接跳过避免对空水盲瞄。
                const bool allow_projected_aim_verify =
                    (!ap.reacquired && ap.lost_steps <= 1 && has_bobber_tpl && cand.from_onnx && cand.score >= 0.45 &&
                     ap.steps_taken >= 1 && est_dist_720 >= 95 && est_dist_720 <= 325 &&
                     final_dx_720 <= 165.0 && final_dy_up_720 >= -10.0);
                if (!ap.reacquired && !allow_projected_aim_verify) {
                    PETIT_IF_DEBUG(
                        ++dbg_fish_skipped_lost;
                        dbg_total_fish_s += (ctx.clock->now_s() - dbg_cycle_t0);
                        PETIT_DBG_LOG(ctx, "[CYCLE] SKIP_LOST ms=" +
                                               std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - dbg_cycle_t0) * 1000.0))) +
                                               " steps=" + std::to_string(ap.steps_taken) +
                                               " est_dist=" + std::to_string(est_dist_720) +
                                               " skip_lost_tot=" + std::to_string(dbg_fish_skipped_lost));
                    );
                    detail::emit_info(ctx, "沿鱼影方向跟进寻觅后未再发现鱼影，恢复原方向继续巡海");
                    return restore_and_skip_fish();
                }
                const bool reject_by_sector =
                    cast_prof.strict_sector_gate && (final_dx_720 > 190.0 || final_dy_up_720 < -15.0);
                if (ctx.vision && ctx.vision->bobber.has_templates() &&
                    (est_dist_720 > kRejectDist720 || reject_by_sector)) {
                    PETIT_IF_DEBUG(
                        ++dbg_fish_skipped_sector;
                        dbg_total_fish_s += (ctx.clock->now_s() - dbg_cycle_t0);
                        PETIT_DBG_LOG(ctx, "[CYCLE] SKIP_SECTOR ms=" +
                                               std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - dbg_cycle_t0) * 1000.0))) +
                                               " est_dist=" + std::to_string(est_dist_720) +
                                               " dx=" + std::to_string(static_cast<int>(std::lround(final_dx_720))) +
                                               " dy_up=" + std::to_string(static_cast<int>(std::lround(final_dy_up_720))) +
                                               " skip_sec_tot=" + std::to_string(dbg_fish_skipped_sector));
                    );
                    detail::emit_info(ctx, reject_by_sector
                                               ? ("鱼影仍过于偏侧（横向偏移 " +
                                                  std::to_string(static_cast<int>(std::lround(final_dx_720))) +
                                                  "px 超出抛竿扇区），跳过并继续沿海岸巡海")
                                               : (ap.hit_waterline
                                                      ? ("俯视估距 " + std::to_string(est_dist_720) +
                                                         "px 已抵水岸仍超抛竿门限（" +
                                                         std::to_string(static_cast<int>(kRejectDist720)) +
                                                         "px），跳过继续巡海")
                                                      : ("靠岸后俯视估距 " + std::to_string(est_dist_720) +
                                                         "px 仍超抛竿门限，恢复原方向继续巡海")));
                    exclude_xy = Point{target.cx, target.cy};
                    return restore_and_skip_fish();
                }
                // 镜头与角色已静止：直接复用靠岸末帧已算好的 shared_scene，零冗余 coastal_seg.onnx 推理；
                // 进瞄镜头缩放/平移 40–80px 或移步导致静态掩膜首次漏鱼时，按需触发实时重分割（对齐鱼塘 pond_cast_aim.cpp:106），
                // 并放宽瞄准期岸边水体容差至 24px + 接入局部裁剪检测器，根治 Run 10 静态灰幕涂黑误杀 7 条近岸真鱼。
                CoastalSceneSegment cached_scene = shared_scene;
                int live_aim_reseg_count = 0;
                double last_live_aim_reseg_t = -1e9;
                auto refresh_cached_scene = [&]() {
                    if (ctx.frames && !ctx.should_stop()) {
                        if (auto sc_cap = ctx.frames->capture(); sc_cap.ok() && !sc_cap.value.empty()) {
                            cached_scene = seg_frame(sc_cap.value.view());
                            live_aim_reseg_count = 0;
                            last_live_aim_reseg_t = -1e9;
                        }
                    }
                };
                if (!shared_scene_computed) {
                    refresh_cached_scene();
                }
                // #47 海岸左下鱼影切镜后下界放宽至 y<=665@720p（仅海岸模式且目标位于角色左下方时激活）。
                auto compute_coastal_live_aim_max_y_720 = [&](const FishShadow& t) noexcept -> double {
                    const double tx_720 = static_cast<double>(t.cx - safe_pre.x) / s_cf_pre;
                    const double ty_720 = static_cast<double>(t.cy - safe_pre.y) / s_cf_pre;
                    const double mid_x_720 = (static_cast<double>(safe_pre.w) * 0.5) / s_cf_pre;
                    const bool ll_guard = should_enable_coastal_lower_left_guard(
                        /*coastal_patrol=*/true, has_bobber_tpl, tx_720, ty_720, mid_x_720);
                    return resolve_coastal_aim_max_y_720(ll_guard);
                };
                double live_aim_max_y_720 = compute_coastal_live_aim_max_y_720(target);
                auto run_live_aim_full = [&](const CoastalSceneSegment& sc, const ImageView& rf) -> std::vector<FishShadow> {
                    const OceanSegmentResult cfo = build_fish_shadow_ocean_mask(sc);
                    if (cfg.use_onnx && fish_ai != nullptr && fish_ai->ready() && !cfo.mask_small.empty()) {
                        FishRoiPreprocessOptions roi_opts{};
                        roi_opts.suppress_non_water = true;
                        roi_opts.mask_dilate_small_px = 5;
                        roi_opts.suppress_blend = 0.35;
                        roi_opts.pad_px_720 = 48;
                        roi_opts.min_ocean_ratio = 0.015;
                        roi_opts.max_scale_720 = 0.72;
                        const auto boxes = fish_ai->detect_with_ocean_mask(
                            rf, cfo.mask_small.view(), sc.pier_mask_small.view(),
                            /*conf_fish=*/0.18, /*conf_gold=*/0.24, /*nms_iou=*/0.45,
                            /*fallback_full_frame=*/true, roi_opts);
                        if (boxes.empty()) return {};
                        return filter_onnx_fish_boxes(
                            rf, *ctx.mapper, boxes, cfo.mask_small.view(), sc.pier_mask_small.view(),
                            std::nullopt, cfg.target_quality,
                            /*min_y_720=*/35.0, /*max_y_720=*/live_aim_max_y_720,
                            /*water_tol_px_720=*/24.0, /*strict_water_inside=*/false,
                            /*bazaar_layout=*/false, /*player_y_720=*/410.0);
                    }
                    const Image cexcl = build_coastal_non_fish_exclusion_mask(sc, rf, ctx.mapper);
                    return detect_fish_shadows(rf, *ctx.mapper, &cfo,
                                               ctx.fish_detector, cfg.use_onnx,
                                               std::nullopt, cfg.target_quality,
                                               fish_ai, sc.pier_mask_small.view(), cexcl.view());
                };
                auto aim_detect_fn = [&](const ImageView& rf) -> std::vector<FishShadow> {
                    auto found = run_live_aim_full(cached_scene, rf);
                    const double now_aim = ctx.clock ? ctx.clock->now_s() : 0.0;
                    if (should_trigger_coastal_live_aim_resegment(
                            found.empty(), live_aim_reseg_count, now_aim, last_live_aim_reseg_t)) {
                        ++live_aim_reseg_count;
                        last_live_aim_reseg_t = now_aim;
                        cached_scene = seg_frame(rf);
                        found = run_live_aim_full(cached_scene, rf);
                    }
                    return found;
                };
                LocalFishDetectFn aim_local_detect_fn;
                if (cfg.use_onnx && fish_ai != nullptr && fish_ai->ready()) {
                    aim_local_detect_fn = [&](const ImageView& rf, const Rect& crop_roi) -> std::vector<FishShadow> {
                        const OceanSegmentResult cfo = build_fish_shadow_ocean_mask(cached_scene);
                        if (cfo.mask_small.empty()) return {};
                        LocalFishCropFilterOptions fopts{};
                        fopts.min_y_720 = 35.0;
                        fopts.max_y_720 = live_aim_max_y_720;
                        fopts.bypass_ocean_cyan_fallback = true;
                        return detect_fish_shadows_in_local_crop(
                            rf, *ctx.mapper, crop_roi, cfo, *fish_ai,
                            cached_scene.pier_mask_small.view(),
                            std::nullopt, cfg.target_quality, /*water_tol_px_720=*/24.0, &fopts);
                    };
                }
                detail::emit_info(ctx, "发现 " + std::to_string(fishes.size()) + " 条海鱼影，俯视估距 " +
                                           std::to_string(est_dist_720) + "px，停步瞄准鱼身 (" +
                                           std::to_string(target.cx) + "," + std::to_string(target.cy) + ")……");
                // 每条鱼影落盘一张带元数据的截图：抛竿转化率、距离分布、周旋耗时
                // 这些只能从真机画面反推，光看计数日志调不动参数。
                {
                    JsonValue fm = JsonValue::object();
                    fm.set("fish_count", static_cast<int>(fishes.size()));
                    fm.set("est_dist_720", est_dist_720);
                    fm.set("target_cx", target.cx);
                    fm.set("target_cy", target.cy);
                    fm.set("ocean_ratio", coast.ocean_ratio);
                    fm.set("raw_deep_ratio", scene.raw_deep_ocean_ratio);
                    fm.set("side", std::string(side == OceanSide::Left ? "left" : (side == OceanSide::Right ? "right" : "none")));
                    detail::emit_shot(ctx, "fish", "approach", "fish_approach", &fm);
                }
                constexpr int kMaxCoastalChainCatches = 3;
                FishAttemptResult f_res = FishAttemptResult::Missed;
                int delta_casts = 0;
                bool post_idle_ok = false;
                Image reusable_post_frame;
                bool post_fp_triggered = false;
                for (int chain_idx = 0; chain_idx < kMaxCoastalChainCatches; ++chain_idx) {
                    const double cam_before_attempt = pre_aim_cam_dx;
                    PatrolFishingConfig eff_fish_cfg = cfg;
                    if (cast_prof.cap_coastal_onnx_bite_timeout && scene.from_onnx) {
                        // R1-R4 实机 32/32 条真实海鱼最慢在 8.47s 咬钩；设 9.0s 保留安全裕度并压低空竿白等耗时。
                        eff_fish_cfg.bite_timeout_s = std::min(cfg.bite_timeout_s, 9.0);
                    }
                    const double coastal_cycle_t0 = ctx.clock->now_s();
                    const int casts_before = res.casts_attempted;
                    const int escaped_before = session_stats.escaped;
                    const int bite_to_before = session_stats.bite_timeouts;
                    const int reel_to_before = session_stats.reel_timeouts;
                    // 独立克隆水体掩膜副本，避免 attempt 内 refresh_cached_scene() 重建 cached_scene 时悬空 ImageView。
                    const Image cancel_water_mask = cached_scene.ocean.mask_small.clone();
                    live_aim_max_y_720 = compute_coastal_live_aim_max_y_720(target);
                    f_res = attempt_fish_with_stamina_retry(
                        ctx, stick, eff_fish_cfg, illum, res, last_call_check_t, target,
                        /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                        /*cancel_down=*/false, side, reacquire_fn,
                        /*guard_competitor=*/false, cancel_water_mask.view(), deadline, &pre_aim_cam_dx,
                        aim_detect_fn, refresh_cached_scene, coast_water_mask_fn, &session_stats,
                        has_pre_aim_body_heading ? std::optional<double>(pre_aim_body_heading_deg) : std::nullopt,
                        aim_local_detect_fn, /*coastal_patrol=*/true);
                    delta_casts = std::max(0, res.casts_attempted - casts_before);
                    record_patrol_fish_cycle_metrics(
                        ctx, funnel, "coastal", f_res, delta_casts,
                        std::max(0, session_stats.escaped - escaped_before) +
                            std::max(0, session_stats.reel_timeouts - reel_to_before),
                        std::max(0, session_stats.bite_timeouts - bite_to_before),
                        /*detail_miss_funnel=*/true, coastal_cycle_t0, start_t, /*emit_periodic=*/true);
                    coastal_find_t0 = ctx.clock->now_s();
                    if (coast_patrol_use_map_nav && std::abs(pre_aim_cam_dx - cam_before_attempt) >= 1.0) {
                        nav::record_cam_drag_yaw(nav, pre_aim_cam_dx - cam_before_attempt);
                    }
                    if (f_res == FishAttemptResult::StaminaStop) {
                        if (cfg.auto_resupply_food && resupplies_done < cfg.max_resupplies && !ctx.should_stop()) {
                            stick.release_all();
                            detail::emit_info(
                                ctx, "抛竿中体力耗尽，触发自动体力食物补给（第 " +
                                         std::to_string(resupplies_done + 1) + "/" +
                                         std::to_string(cfg.max_resupplies) + " 次）");
                            StaminaResupplyConfig rcfg{};
                            rcfg.recipe = cfg.resupply_recipe;
                            rcfg.has_explicit_recipe = cfg.has_explicit_resupply_recipe;
                            rcfg.shop_loops = cfg.resupply_shop_loops;
                            rcfg.max_quality = cfg.resupply_max_quality;
                            rcfg.quick_eat_after = true;
                            rcfg.return_to_coast = true;
                            auto pause = route_metrics.pause_scope();
                            const auto resupply_res = run_stamina_resupply(ctx, rcfg);
                            pause.resume();
                            no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                            if (resupply_res.ok && resupply_res.ate_food &&
                                resupply_res.returned_to_coast && !ctx.should_stop()) {
                                ++resupplies_done;
                                detail::emit_info(
                                    ctx, "自动体力食物补给完成（烹饪 " +
                                             std::to_string(resupply_res.cooked_rounds) +
                                             " 轮），恢复海岸巡海");
                                hud_missing_since = -1.0;
                                hud_no_ocean_since = -1.0;
                                prev_frame = {};
                                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                                return TickFlow::ContinueTick;
                            }
                            detail::emit_warn(
                                ctx, "自动体力食物补给未完成（" + resupply_res.stop_reason +
                                         "）：" + resupply_res.message);
                        }
                        res.interrupt_reason = "stamina_empty";
                        res.message = (cfg.auto_resupply_food && resupplies_done >= cfg.max_resupplies)
                                          ? ("抛竿中体力耗尽且自动补给已达上限（" +
                                             std::to_string(cfg.max_resupplies) +
                                             " 次），停止海岸巡海")
                                          : "抛竿中体力耗尽且无法自动补食，停止海岸巡海";
                        session_interrupted = true;
                        detail::emit_warn(ctx, res.message);
                        return TickFlow::BreakLoop;
                    }
                    if (f_res == FishAttemptResult::Aborted) {
                        if (!ctx.should_stop()) {
                            if (auto ac = ctx.frames->capture(); ac.ok() && !ac.value.empty()) {
                                const TickFlow nf = apply_network_check_flow(
                                    net_guard.check_and_recover(ctx, ac.value.view(), &stick, false),
                                    /*reset_lost_streaks=*/false);
                                if (nf == TickFlow::ContinueTick) return TickFlow::ContinueTick;
                            }
                        }
                        if (!res.ok) {
                            session_interrupted = true;
                        } else if (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            abort_with_error(
                                nullptr, "FISH_ATTEMPT_ABORTED", "fish_attempt_aborted",
                                res.message.empty() ? std::string("海岸钓鱼单次抛竿/收竿异常中止，安全停止巡海")
                                                    : res.message);
                        }
                        return TickFlow::BreakLoop;
                    }
                    if (f_res == FishAttemptResult::Caught) {
                        // 仅真正成功钓获上鱼才重置有效无鱼获计时器并恢复本段 VisitUnstuck 复位额度。
                        no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                        no_catch_timer.reset(ctx.clock->now_s());
                        no_catch_alert.sync_paused_total(route_metrics.paused_s());
                        no_catch_alert.on_catch(ctx, ctx.clock->now_s());
                        visit_reset_used_since_catch = false;
                        exclude_xy.reset();
                        route_recast.reset();
                        shallow_reject_streak = 0;
                        shallow_patrol_sec = 0.0;
                        if (coast_patrol_use_map_nav && nav.active()) nav.notify_event_completed();
                    } else if (f_res == FishAttemptResult::OutOfRange && !retrying_route_recast) {
                        // #603 首次超距取消不立即拉黑原鱼影，沿当前海岸巡逻路线小步接近后补抛 1 次。
                        exclude_xy.reset();
                        route_recast.arm(cand, cand_dist_pre, walk_time_s, ctx.clock->now_s());
                        shallow_reject_streak = 0;
                        detail::emit_info(ctx, "抛竿超距限位，继续沿海岸小步接近原鱼影后补抛一次");
                    } else if (f_res == FishAttemptResult::CastRejected) {
                        exclude_xy = Point{target.cx, target.cy};
                        route_recast.reset();
                        ++shallow_reject_streak;
                    } else {
                        exclude_xy = Point{target.cx, target.cy};
                        route_recast.reset();
                        shallow_reject_streak = 0;
                    }
                    post_idle_ok = false;
                    reusable_post_frame = {};
                    // 同位连钓探测：仅在持竿巡海、成功钓获、未触发足迹领奖、未到配额/时长且未达连钓上限时，
                    // 先抓 1 帧空闲确认帧并复用当前 cached_scene 水体掩膜（0 额外 coastal_seg）探测同视野下一条可达海鱼；
                    // 命中后直接就地连钓，省去「转镜回正 -> R35 重分割 -> 重启巡航 -> 二次转镜」2–4s 损耗。
                    const bool can_probe_chain_fish =
                        !cast_prof.stow_rod_after_coastal_attempt &&
                        f_res == FishAttemptResult::Caught &&
                        !cfg.effective_auto_claim_footprints() &&
                        (chain_idx + 1 < kMaxCoastalChainCatches) &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                        (eff_max_catches <= 0 || res.total_catches < eff_max_catches) &&
                        ctx.frames != nullptr && ctx.hud_probe != nullptr && ctx.mapper != nullptr &&
                        cfg.use_onnx && fish_ai != nullptr && fish_ai->ready() &&
                        !cached_scene.ocean.mask_small.empty();
                    if (can_probe_chain_fish) {
                        if (auto post = ctx.frames->capture(); post.ok() && !post.value.empty()) {
                            Image latest_post = std::move(post.value);
                            post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                            if (!post_idle_ok) {
                                for (int w = 0; w < 6 && !post_idle_ok && !ctx.should_stop(); ++w) {
                                    ctx.clock->sleep_s(0.05);
                                    if (auto wcap = ctx.frames->capture(); wcap.ok() && !wcap.value.empty()) {
                                        latest_post = std::move(wcap.value);
                                        post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                                    }
                                }
                            }
                            if (post_idle_ok) {
                                reusable_post_frame = std::move(latest_post);
                                const auto chain_fishes = run_live_aim_full(cached_scene, reusable_post_frame.view());
                                const auto next_fish = select_coastal_chain_fish_candidate(
                                    chain_fishes, *ctx.mapper,
                                    std::max(0.42, cast_prof.high_conf_instant_score),
                                    /*max_dist_720=*/265.0, /*max_abs_dx_720=*/165.0, /*min_dy_up_720=*/15.0);
                                if (next_fish.has_value()) {
                                    const int next_d = static_cast<int>(std::lround(
                                        estimate_topdown_fish_dist_720(*ctx.mapper, {next_fish->cx, next_fish->cy})));
                                    target = *next_fish;
                                    ++res.fish_sighted;
                                    reusable_post_frame = {};
                                    has_pre_aim_body_heading = false;
                                    detail::emit_info(
                                        ctx, "钓获同屏发现可达海鱼影 (" + std::to_string(target.cx) + "," +
                                                 std::to_string(target.cy) + "，估距 " + std::to_string(next_d) +
                                                 "px)，就地连钓免回正重寻（第 " + std::to_string(chain_idx + 2) + "/" +
                                                 std::to_string(kMaxCoastalChainCatches) + " 条）……");
                                    continue;
                                }
                            }
                        }
                    }
                    break;
                }
                const bool post_rotated_cam = (std::abs(pre_aim_cam_dx) >= 15.0);
                if (!ctx.should_stop()) {
                    if (cast_prof.stow_rod_after_coastal_attempt) {
                        // v034_classic / center_recheck / flick_cast：钓后主动收竿回空手并清零掏竿冷却，
                        // 避免举竿限制移动并确保 15s 内遇到下一条鱼可立即重掏。
                        if (ctx.frames != nullptr && ctx.hud_probe != nullptr && ctx.mapper != nullptr) {
                            auto post = ctx.frames->capture();
                            if (post.ok() && !post.value.empty()) {
                                post_idle_ok = ctx.hud_probe->is_idle_hud(post.value.view(), *ctx.mapper);
                                if (!post_idle_ok) {
                                    (void)retract_if_line_still_active(ctx, post.value.view(), 0.12);
                                }
                                auto after = ctx.frames->capture();
                                const ImageView rv = (after.ok() && !after.value.empty())
                                                         ? after.value.view()
                                                         : post.value.view();
                                if (!detail::stow_rod_if_equipped(ctx, rv)) {
                                    detail::emit_warn(ctx, "抛竿后未能确认收起钓竿，移动可能受限");
                                } else {
                                    last_rod_equip_t = -1e9;
                                    if (f_res != FishAttemptResult::Caught) {
                                        detail::emit_info(ctx, "已收起钓竿与浮标，恢复空手巡海");
                                    }
                                }
                            }
                        }
                        if (post_rotated_cam) {
                            (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, 6, 0.025, /*resume_move=*/false);
                            if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                        }
                        (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                        (void)lock_top_down_pitch(ctx, stick, cast_prof.post_cast_pitch_passes);
                    } else {
                        // 保持持竿巡海：若上方同位连钓探测已确认空闲 HUD，直接复用 reusable_post_frame 省去重复抓帧。
                        if (!post_idle_ok && ctx.frames != nullptr && ctx.hud_probe != nullptr && ctx.mapper != nullptr) {
                            auto post = ctx.frames->capture();
                            if (post.ok() && !post.value.empty()) {
                                Image latest_post = std::move(post.value);
                                post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                                if (!post_idle_ok) {
                                    // 高频短步长轮询（0.05s）保持同样总等待预算，HUD 淡入完成立即早退不白睡至 0.14s。
                                    const int wait_iters = (delta_casts == 0) ? 8 : ((f_res == FishAttemptResult::Caught) ? 8 : 6);
                                    const double wait_step_s = 0.05;
                                    for (int w = 0; w < wait_iters && !post_idle_ok && !ctx.should_stop(); ++w) {
                                        ctx.clock->sleep_s(wait_step_s);
                                        if (auto wcap = ctx.frames->capture(); wcap.ok() && !wcap.value.empty()) {
                                            latest_post = std::move(wcap.value);
                                            post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                                        }
                                    }
                                }
                                if (!post_idle_ok) {
                                    (void)retract_if_line_still_active(ctx, latest_post.view(), 0.12);
                                    if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
                                        latest_post = std::move(after.value);
                                        post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                                    }
                                }
                                if (post_idle_ok) {
                                    reusable_post_frame = std::move(latest_post);
                                }
                            }
                        }
                        if (post_rotated_cam) {
                            const int restore_steps = cast_prof.fast_damped_first_jump ? 3 : 5;
                            const double restore_step_s = cast_prof.fast_damped_first_jump ? 0.011 : 0.020;
                            (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, restore_steps, restore_step_s, /*resume_move=*/false);
                            if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                            reusable_post_frame = {};
                        }
                        if (!post_idle_ok) {
                            (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                            reusable_post_frame = {};
                        }
                        // 水平转镜与正常抛竿/取消绝不改变相机俯仰角；正常回空闲 HUD 且距上次压俯视 < 120s 时，
                        // 跳过冗余 lock_top_down_pitch（每次省 0.55–2.5s 并无缝恢复疾跑；异常/非空闲仍保底压俯视）。
                        const bool skip_redundant_pitch = should_skip_post_attempt_pitch_relock(
                            f_res, post_idle_ok, ctx.clock->now_s(), last_pitch_t);
                        if (!skip_redundant_pitch) {
                            (void)lock_top_down_pitch(
                                ctx, stick,
                                (f_res == FishAttemptResult::Caught && post_idle_ok)
                                    ? 1
                                    : std::clamp(cast_prof.post_cast_pitch_passes, 1, 4));
                            reusable_post_frame = {};
                            last_pitch_t = ctx.clock->now_s();
                        }
                    }
                    pure_yaw_pd.reset();
                    last_pure_yaw_t = -1e9;
                    if (cast_prof.stow_rod_after_coastal_attempt) {
                        last_pitch_t = ctx.clock->now_s();
                    }
                    PETIT_IF_DEBUG(
                        const double dbg_now_end = ctx.clock->now_s();
                        const double dbg_cycle_s = dbg_now_end - dbg_cycle_t0;
                        dbg_total_fish_s += dbg_cycle_s;
                        const double dbg_sess_s = std::max(1.0, dbg_now_end - start_t);
                        const int dbg_rate_fph = static_cast<int>(std::lround(res.total_catches * 3600.0 / dbg_sess_s));
                        PETIT_DBG_LOG(ctx, "[CYCLE] res=" + std::to_string(static_cast<int>(f_res)) +
                                               " cycle_ms=" + std::to_string(static_cast<int>(std::lround(dbg_cycle_s * 1000.0))) +
                                               " | catches=" + std::to_string(res.total_catches) +
                                               "/" + std::to_string(res.casts_attempted) +
                                               " sighted=" + std::to_string(res.fish_sighted) +
                                               " skip(lost=" + std::to_string(dbg_fish_skipped_lost) +
                                               ",sec=" + std::to_string(dbg_fish_skipped_sector) +
                                               ") sess_s=" + std::to_string(static_cast<int>(std::lround(dbg_sess_s))) +
                                               " fish_s=" + std::to_string(static_cast<int>(std::lround(dbg_total_fish_s))) +
                                               " cruise_s=" + std::to_string(static_cast<int>(std::lround(std::max(0.0, dbg_sess_s - dbg_total_fish_s)))) +
                                               " => rate=" + std::to_string(dbg_rate_fph) + " 条/h");
                    );
                    // 成功收竿回到主界面后交由 FootprintsScheduler 按用户细分化策略评估是否顺手领奖。
                    if (f_res == FishAttemptResult::Caught && cfg.effective_auto_claim_footprints() &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                        (eff_max_catches <= 0 || res.total_catches < eff_max_catches)) {
                        bool fp_triggered = false;
                        if (!fishing_core::claim_footprints_after_catch(
                                ctx, fp_state, res.footprints_claimed, &fp_triggered)) {
                            abort_with_error(nullptr, "FOOTPRINTS_HUD_LOST", "footprints_hud_lost",
                                             "钓获后足迹领奖未能确认返回主世界 HUD，安全停止巡海",
                                             /*try_stow_rod=*/false);
                            return TickFlow::BreakLoop;
                        }
                        if (fp_triggered && !ctx.should_stop()) {
                            post_fp_triggered = true;
                            reusable_post_frame = {};
                            (void)lock_top_down_pitch(ctx, stick, 4);
                            last_pitch_t = ctx.clock->now_s();
                        }
                    }
                    if (f_res != FishAttemptResult::Caught && !ctx.should_stop()) {
                        const auto nc_rc = check_no_catch_timeout(nullptr);
                        if (nc_rc == NoCatchCheckOutcome::StopGoal || nc_rc == NoCatchCheckOutcome::StopAbort) {
                            return TickFlow::BreakLoop;
                        }
                        if (nc_rc == NoCatchCheckOutcome::Recovered) {
                            return TickFlow::ContinueTick;
                        }
                    }
                }
                if (shallow_reject_streak >= 2 && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    shallow_reject_streak = 0;
                    shallow_patrol_sec = 0.0;
                    const auto esc_nav = run_map_nav_to_coast(
                        "浅滩区域连续无法抛竿（红圈/离水面近一点），切换地图寻路前往深海海岸……",
                        /*ignore_cooldown=*/true);
                    if (esc_nav == MapCoastNavOutcome::NotRun || esc_nav == MapCoastNavOutcome::RanNotArrived) {
                        if (one_way) {
                            res.message = "单程浅滩区域持续无法抛竿结束";
                            return TickFlow::BreakLoop;
                        }
                        detail::emit_info(ctx, "浅滩连续拒抛且无地图直达，执行 S-curve 掉头驶离浅滩区");
                        do_turn_around();
                    }
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
                // 钓获/收竿刚回到主界面时，先彻底释放镜头指与左摇杆并等待主世界 HUD 淡入稳态后再校准圆心，
                // 防止首次 walk_forward 的 ACTION_DOWN 被渔获横幅淡出动画吞掉造成后续只发 ACTION_MOVE 断触。
                stick.release_camera(TouchReleaseReason::Interact);
                stick.release_move(TouchReleaseReason::Interact);
                if (ctx.frames && ctx.clock && !ctx.should_stop()) {
                    if (!reusable_post_frame.empty() && post_idle_ok) {
                        // 复用已验证为主世界空闲 HUD 的钓后末帧直接校准圆心，省去 1 次冗余抓帧。
                        (void)stick.calibrate_from_frame(reusable_post_frame.view());
                    } else {
                        const int max_h_tries = post_idle_ok ? 1 : 3;
                        for (int h_try = 0; h_try < max_h_tries && !ctx.should_stop(); ++h_try) {
                            auto hc = ctx.frames->capture();
                            if (hc.ok() && !hc.value.empty()) {
                                const bool idle_ok =
                                    post_idle_ok || (ctx.hud_probe == nullptr) ||
                                    ctx.hud_probe->is_idle_hud(hc.value.view(), *ctx.mapper);
                                if (idle_ok) {
                                    (void)stick.calibrate_from_frame(hc.value.view());
                                    reusable_post_frame = std::move(hc.value);
                                    break;
                                }
                            }
                            if (h_try + 1 < max_h_tries) {
                                ctx.clock->sleep_s(0.06);
                            }
                        }
                    }
                    // R35：钓完方向快速锁定复位——严格以钓鱼前锁定的 pre_fish_locked_side 为准，
                    // 全程未转镜且未切足迹页且正常起鱼回到空闲 HUD 时，朝向与停步前一致直接跳过冗余全图分割；
                    // 若执行了 R35 且首帧姿态即健康未转镜，直接回填 cached_seg_scene_ 供下拍巡航零推理复用。
                    if (should_run_post_fish_r35_reset(pre_fish_locked_side, post_rotated_cam,
                                                       post_fp_triggered, post_idle_ok, f_res) &&
                        !ctx.should_stop()) {
                        for (int r_try = 0; r_try < 2 && !ctx.should_stop(); ++r_try) {
                            Image r_frame;
                            if (r_try == 0 && !reusable_post_frame.empty() && !post_fp_triggered) {
                                // reusable_post_frame 在水平回正后已被清空并于上方空闲校验处重新抓取，此处可直接复用免重复抓帧。
                                r_frame = std::move(reusable_post_frame);
                            } else {
                                auto rc = ctx.frames->capture();
                                if (!rc.ok() || rc.value.empty()) break;
                                r_frame = std::move(rc.value);
                            }
                            CoastalSceneSegment rsc = seg_frame(r_frame.view());
                            Image rsurf;
                            if (rsc.ocean.ocean_ratio >= 0.025) {
                                rsurf = extend_ocean_with_surf(
                                    r_frame.view(), rsc.ocean.mask_small.view(), rsc.pier_mask_small.view());
                            }
                            const ImageView rmask_raw =
                                rsurf.empty() ? rsc.ocean.mask_small.view() : rsurf.view();
                            const Image rmask_hud =
                                petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(rmask_raw, ctx.mapper);
                            const OceanSide cur_s = detect_ocean_side(rmask_hud.view());
                            const auto rca = analyze_coastline(rmask_hud.view(), pre_fish_locked_side, coast_track_offset);
                            const bool facing_sea = (rca.ahead_corridor_water_ratio >= 0.35);
                            const bool wrong_side = (cur_s != OceanSide::None && cur_s != pre_fish_locked_side);
                            const bool sea_missing = (rsc.ocean.ocean_ratio < 0.06 && rsc.raw_deep_ocean_ratio < 0.04);
                            if (!facing_sea && !wrong_side && !sea_missing) {
                                if (cfg.use_onnx && rsc.used_coastal_seg_onnx && !rsc.ocean.mask_small.empty() &&
                                    !enable_parallel_dual_model) {
                                    filter_pier_mask_by_texture(r_frame.view(), rsc, pier_tuning);
                                    cached_seg_scene_ = std::move(rsc);
                                    seg_motion_gate.commit_fresh_seg(
                                        FrameMotionGate::extract_thumb_64x36(r_frame.view()), ctx.clock->now_s());
                                    allow_next_seg_reuse_ = true;
                                }
                                break;
                            }
                            double reset_dx = 0.0;
                            if (sea_missing) {
                                reset_dx = (pre_fish_locked_side == OceanSide::Left) ? -260.0 : 260.0;
                            } else {
                                // 原海在左(Left)而当前正对海/海在右：向右转(+dx)把海放回左侧；原海在右同理向左转(-dx)。
                                const double step_px = wrong_side ? 360.0 : 240.0;
                                reset_dx = (pre_fish_locked_side == OceanSide::Left) ? step_px : -step_px;
                            }
                            if (stick.drag_camera(reset_dx, 0.0, 5, 0.014, /*resume_move=*/false)) {
                                if (nav.active()) nav::record_cam_drag_yaw(nav, reset_dx);
                                ctx.clock->sleep_s(0.05);
                            } else {
                                break;
                            }
                        }
                        apply_locked_side(pre_fish_locked_side);
                    } else if (pre_fish_locked_side != OceanSide::None && !ctx.should_stop()) {
                        apply_locked_side(pre_fish_locked_side);
                        if (cfg.use_onnx && !enable_parallel_dual_model &&
                            !reusable_post_frame.empty() && cached_scene.used_coastal_seg_onnx &&
                            !cached_scene.ocean.mask_small.empty()) {
                            cached_seg_scene_ = cached_scene;
                            seg_motion_gate.commit_fresh_seg(
                                FrameMotionGate::extract_thumb_64x36(reusable_post_frame.view()), ctx.clock->now_s());
                            allow_next_seg_reuse_ = true;
                        }
                    }
                }
                last_hb_t = ctx.clock->now_s();
                place_history.clear();
                place_warned = false;
                joy_zero_shift_ticks = 0;
                joy_reseated_since_move = false;
                stall_grace_until = last_hb_t + 2.2;
                prev_frame = {};
                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                return TickFlow::ContinueTick;
            }
        } else {
            coastal_fish_confirm_streak = 0;
            coastal_fish_confirm_pt.reset();
        }
    } else {
        coastal_fish_confirm_streak = 0;
        coastal_fish_confirm_pt.reset();
    }

    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
