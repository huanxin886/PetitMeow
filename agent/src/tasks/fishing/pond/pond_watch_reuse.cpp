#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

namespace petit::pond_internal {
namespace {

detail::PondSceneSegment clone_pond_scene_segment(const detail::PondSceneSegment& src) {
    detail::PondSceneSegment dst{};
    dst.size = src.size;
    dst.white_line_mask = src.white_line_mask.empty() ? Image{} : src.white_line_mask.clone();
    dst.soil_mask = src.soil_mask.empty() ? Image{} : src.soil_mask.clone();
    dst.water.mask_small = src.water.mask_small.empty() ? Image{} : src.water.mask_small.clone();
    dst.water.mode = src.water.mode;
    dst.water.river_area_720 = src.water.river_area_720;
    dst.water.river_ratio = src.water.river_ratio;
    dst.water.med_h = src.water.med_h;
    dst.water.med_v = src.water.med_v;
    dst.water.rejected_map_overlay = src.water.rejected_map_overlay;
    dst.water.rejected_coastal_beach = src.water.rejected_coastal_beach;
    dst.hud_valid = src.hud_valid.empty() ? Image{} : src.hud_valid.clone();
    dst.from_onnx = src.from_onnx;
    dst.water_px = src.water_px;
    dst.soil_px = src.soil_px;
    return dst;
}

} // namespace

bool PondPatrolSession::wl_fish_reachable_effective(const FishShadow& fish,
                                                    Point feet,
                                                    double scale,
                                                    const detail::PondSceneSegment& seg,
                                                    const ImageView& route_m) const {
    if (wl_fish_reachable_720(fish, feet, scale, cfg, tuning)) {
        return true;
    }
    if (cfg.route_material != "white_line" || !is_v037_or_newer(cfg.fishing.cast_strategy) ||
        locked_water_side == 0 || !pond_scene_water_valid(seg)) {
        return false;
    }
    const Point fpt = center(fish);
    const ImageView wl_m = !route_m.empty() ? route_m : seg.white_line_mask.view();
    const bool single_shore_ok = pond_has_single_shore_from_dry_bank(
        seg.water.mask_small.view(), wl_m, seg.size, feet, fpt, scale);
    if (!single_shore_ok) return false;
    return is_wl_side_level_band_reachable_720(
               fpt, feet, scale, tuning.wl_max_fish_dist_720, locked_water_side,
               single_shore_ok, wl_m, seg.size) ||
           is_wl_near_upper_bank_reachable_720(
               fpt, feet, scale, tuning.wl_min_fish_cy_720, locked_water_side,
               single_shore_ok, wl_m, seg.size) ||
           is_wl_near_lower_bank_reachable_720(
               fpt, feet, scale, tuning.wl_max_fish_cy_720, locked_water_side,
               single_shore_ok, wl_m, seg.size);
}

PondCastGateDecision PondPatrolSession::evaluate_pond_cast_gate_dry(const FishShadow& fish,
                                                                    Point feet,
                                                                    const detail::PondSceneSegment& seg,
                                                                    const ImageView& route_m,
                                                                    double scale) const {
    const ImageView w_m = seg.water.mask_small.view();
    const ImageView wl_m = !route_m.empty() ? route_m : seg.white_line_mask.view();
    const Point gate_feet =
        resolve_dry_bank_single_shore_feet(w_m, wl_m, seg.size, feet, center(fish), scale).value_or(feet);
    return evaluate_pond_cast_gate(
        fish, geometry, gate_feet, w_m, scale, locked_water_side, water_edge_enabled);
}

bool PondPatrolSession::water_watch_sees_fish(const ImageView& fv,
                                              const detail::PondSceneSegment& watch_scene,
                                              const ImageView& watch_route_m,
                                              Point watch_feet,
                                              bool* out_ahead_warn,
                                              bool bypass_enable_and_cooldown) {
    if (out_ahead_warn != nullptr) *out_ahead_warn = false;
    if (tuning.running_mode || (!bypass_enable_and_cooldown && !tuning.water_watch_enabled)) return false;
    if (!pond_scene_water_valid(watch_scene) || fv.empty()) return false;
    const double now_s = ctx.clock->now_s();
    if (!bypass_enable_and_cooldown && now_s < water_watch_false_brake_until_s) return false;
    const double w_scale = ctx.mapper->scale();
    const double s_safe = std::max(0.25, w_scale);
    // 保持 PondTuningConfig::water_watch_min_score 默认值 38.0 兼容既有单测；白线模式运行时对齐 confirm_min_score 取 <=32.0。
    const double eff_watch_min_score =
        (cfg.route_material == "white_line")
            ? std::min(tuning.water_watch_min_score, 32.0)
            : tuning.water_watch_min_score;
    fail_skip_zone.prune(now_s);
    const ImageView watch_water = watch_scene.water.mask_small.view();
    const ImageView watch_wl_m =
        !watch_route_m.empty() ? watch_route_m : watch_scene.white_line_mask.view();
    if (!bypass_enable_and_cooldown && feet_truly_wet_wl(watch_scene, watch_route_m, watch_feet, w_scale, cfg)) {
        return false;
    }
    auto fast_cands = pond_fish_fast_water(ctx, cfg, fv, watch_scene, watch_feet, watch_route_m);
    const double watch_heading_err_deg =
        std::isfinite(heading)
            ? std::abs(std::remainder(heading - (-std::numbers::pi * 0.5), 2.0 * std::numbers::pi) *
                       (180.0 / std::numbers::pi))
            : 0.0;
    const bool use_onnx_verify =
        cfg.fishing.use_onnx && ctx.coastal_ai && ctx.coastal_ai->fish.ready();
    int onnx_checks_used = 0;
    for (const auto& fish : fast_cands) {
        if (!fish.is_gold && fish_score_pct(fish) < eff_watch_min_score) continue;
        const Point fpt = center(fish);
        if (cfg.route_material == "white_line" && cfg.auto_lock_pitch && locked_water_side != 0) {
            const double opp_dx_720 =
                -static_cast<double>(fpt.x - watch_feet.x) * static_cast<double>(locked_water_side) / s_safe;
            const bool unturned_wrong =
                (opp_dx_720 > 15.0) &&
                (watch_heading_err_deg > hot_tuning.corner_wrong_side_block_heading_deg);
            const bool extreme_wrong = (opp_dx_720 > hot_tuning.opposite_side_max_dx_720);
            if (unturned_wrong || extreme_wrong) continue;
        }
        if (!wl_fish_reachable_effective(fish, watch_feet, w_scale, watch_scene, watch_wl_m)) {
            if (out_ahead_warn != nullptr && !(*out_ahead_warn) &&
                cfg.route_material == "white_line") {
                const double fcy_720 = static_cast<double>(fpt.y) / s_safe;
                if (fcy_720 >= 140.0 && fcy_720 <= 340.0) {
                    const bool single_shore_ok = pond_has_single_shore_from_dry_bank(
                        watch_water, watch_wl_m, watch_scene.size, watch_feet, fpt, w_scale);
                    if (is_ahead_near_bank_fish_720(
                            fpt, watch_feet, w_scale, tuning.wl_min_fish_cy_720,
                            locked_water_side, single_shore_ok, watch_wl_m,
                            watch_scene.size, tuning.wl_max_fish_dist_720)) {
                        *out_ahead_warn = true;
                    }
                }
            }
            continue;
        }
        if (fail_skip_zone.remaining_s(fpt, fish.is_gold, now_s, w_scale) > 0.0) continue;
        const auto dec = evaluate_pond_cast_gate_dry(fish, watch_feet, watch_scene, watch_wl_m, w_scale);
        if (!dec.allowed) continue;
        if (!use_onnx_verify) return true;
        // Shift Left 防误刹：仅在纯 CV 水体块命中且通过可达门控时，用 ~20ms 局部 ONNX 复验鱼影真实性，
        // 避免瀑布白沫/水波/位移后过期水体掩膜阴影频繁打断疾跑并误诱发 reseat/绕障。
        if (onnx_checks_used >= 2) continue;
        ++onnx_checks_used;
        LocalFishCropFilterOptions w_fopts{};
        w_fopts.min_y_720 = 0.0;
        w_fopts.max_y_720 = 720.0;
        w_fopts.conf_fish = 0.25;
        w_fopts.conf_gold = 0.25;
        w_fopts.pond_circular_joystick = true;
        const auto local_w_fn = make_water_mask_local_fish_detect_fn(
            *ctx.mapper, watch_water, &ctx.coastal_ai->fish,
            cfg.fishing.target_quality, {}, 28.0, w_fopts);
        const int half_crop = std::max(120, static_cast<int>(std::lround(150.0 * s_safe)));
        const int wx0 = std::clamp(fpt.x - half_crop, 0, std::max(0, fv.width() - 1));
        const int wy0 = std::clamp(fpt.y - half_crop, 0, std::max(0, fv.height() - 1));
        const int wx1 = std::clamp(fpt.x + half_crop, wx0 + 1, fv.width());
        const int wy1 = std::clamp(fpt.y + half_crop, wy0 + 1, fv.height());
        const auto onnx_hits = local_w_fn(fv, Rect{wx0, wy0, wx1 - wx0, wy1 - wy0});
        for (const auto& oh : onnx_hits) {
            if (!oh.is_gold && fish_score_pct(oh) < eff_watch_min_score) continue;
            const Point opt = center(oh);
            if (cfg.route_material == "white_line" && cfg.auto_lock_pitch && locked_water_side != 0) {
                const double o_opp_dx =
                    -static_cast<double>(opt.x - watch_feet.x) * static_cast<double>(locked_water_side) / s_safe;
                if (o_opp_dx > hot_tuning.opposite_side_max_dx_720) continue;
                if (o_opp_dx > 15.0 && watch_heading_err_deg > hot_tuning.corner_wrong_side_block_heading_deg) {
                    continue;
                }
            }
            if (!wl_fish_reachable_effective(oh, watch_feet, w_scale, watch_scene, watch_wl_m)) continue;
            if (fail_skip_zone.remaining_s(opt, oh.is_gold, now_s, w_scale) > 0.0) continue;
            if (evaluate_pond_cast_gate_dry(oh, watch_feet, watch_scene, watch_wl_m, w_scale).allowed) {
                return true;
            }
        }
    }
    return false;
}

bool PondPatrolSession::onnx_watch_sees_reachable_fish(const ImageView& fv,
                                                       const detail::PondSceneSegment& watch_scene,
                                                       const ImageView& watch_route_m,
                                                       Point watch_feet,
                                                       bool chain_relaxed,
                                                       std::vector<FishShadow>* out_candidates,
                                                       std::vector<FishDetBox>* out_raw_boxes,
                                                       bool* out_ahead_warn,
                                                       bool* out_raw_inferred) {
    if (out_candidates != nullptr) out_candidates->clear();
    if (out_raw_boxes != nullptr) out_raw_boxes->clear();
    if (out_ahead_warn != nullptr) *out_ahead_warn = false;
    if (out_raw_inferred != nullptr) *out_raw_inferred = false;
    if (tuning.running_mode || !pond_scene_water_valid(watch_scene) || fv.empty()) return false;
    const double now_s = ctx.clock->now_s();
    if (!chain_relaxed && now_s < water_watch_false_brake_until_s) return false;
    const double w_scale = ctx.mapper->scale();
    const double s_safe = std::max(0.25, w_scale);
    const ImageView watch_water = watch_scene.water.mask_small.view();
    const ImageView watch_wl_m =
        !watch_route_m.empty() ? watch_route_m : watch_scene.white_line_mask.view();
    if (!chain_relaxed && feet_truly_wet_wl(watch_scene, watch_route_m, watch_feet, w_scale, cfg)) {
        return false;
    }
    std::vector<FishDetBox> raw_full_boxes;
    bool have_raw_full = false;
    std::vector<FishShadow> det_cands;
    const FishDetectorOnnx* fish_ai =
        (cfg.fishing.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
            ? &ctx.coastal_ai->fish
            : nullptr;
    // 巡航/分割前轻量 ONNX 预检一律走单遍 fish_ai->detect，杜绝夜间/黄昏空水帧触发双遍 720p 归一化；
    // 静止钓后连钓（chain_relaxed=true）若首遍无鱼，补跑一次 pond_fish 保住夜间暗鱼 200ms 极速连钓召回率。
    if (fish_ai != nullptr) {
        const double conf_fish = (cfg.route_material == "white_line") ? 0.24 : 0.18;
        const double conf_gold = (cfg.route_material == "white_line") ? 0.25 : 0.24;
        bool infer_ok = false;
        raw_full_boxes = fish_ai->detect(fv, conf_fish, conf_gold, 0.45, &infer_ok);
        have_raw_full = infer_ok;
        if (have_raw_full) {
            if (out_raw_inferred != nullptr) *out_raw_inferred = true;
            if (out_raw_boxes != nullptr) *out_raw_boxes = raw_full_boxes;
        }
        if (infer_ok) {
            det_cands = filter_pond_raw_fish_boxes(ctx, cfg, fv, watch_scene, watch_feet, watch_route_m, raw_full_boxes);
        }
        if (chain_relaxed && det_cands.empty()) {
            det_cands = pond_fish(ctx, cfg, fv, watch_scene, watch_feet, watch_route_m, /*confirming=*/false);
        }
    } else {
        det_cands = pond_fish(ctx, cfg, fv, watch_scene, watch_feet, watch_route_m, /*confirming=*/false);
    }
    if (det_cands.empty()) return false;
    fail_skip_zone.prune(now_s);
    const double watch_heading_err_deg =
        std::isfinite(heading)
            ? std::abs(std::remainder(heading - (-std::numbers::pi * 0.5), 2.0 * std::numbers::pi) *
                       (180.0 / std::numbers::pi))
            : 0.0;
    bool found_reachable = false;
    for (const auto& fish : det_cands) {
        if (!fish.is_gold && fish_score_pct(fish) < tuning.confirm_min_score) continue;
        const Point fpt = center(fish);
        const double fcy_720 = static_cast<double>(fpt.y) / s_safe;
        const double fdist_720 = distance(fpt, watch_feet) / s_safe;
        if (cfg.route_material == "white_line" && cfg.auto_lock_pitch && locked_water_side != 0) {
            const double opp_dx_720 =
                -static_cast<double>(fpt.x - watch_feet.x) * static_cast<double>(locked_water_side) / s_safe;
            const bool unturned_wrong =
                !chain_relaxed &&
                (opp_dx_720 > 45.0) &&
                (watch_heading_err_deg > hot_tuning.corner_wrong_side_block_heading_deg);
            const bool extreme_wrong = (opp_dx_720 > hot_tuning.opposite_side_max_dx_720);
            if (unturned_wrong || extreme_wrong) continue;
        }
        const bool cy_in_bounds = (fcy_720 >= tuning.wl_min_fish_cy_720 && fcy_720 <= tuning.wl_max_fish_cy_720);
        const bool chain_same_side_ok =
            chain_relaxed &&
            (locked_water_side == 0 ||
             static_cast<double>(fpt.x - watch_feet.x) * static_cast<double>(locked_water_side) >= -45.0 * s_safe) &&
            (fcy_720 >= 210.0 && fcy_720 <= std::min(625.0, tuning.wl_max_fish_cy_720)) &&
            (fdist_720 <= tuning.wl_max_fish_dist_720 + 25.0) &&
            pond_has_single_shore_from_dry_bank(watch_water, watch_wl_m, watch_scene.size, watch_feet, fpt, w_scale);
        const bool reachable_ok =
            wl_fish_reachable_effective(fish, watch_feet, w_scale, watch_scene, watch_wl_m) ||
            (chain_relaxed && cy_in_bounds && (fdist_720 <= tuning.wl_max_fish_dist_720 + 20.0)) ||
            chain_same_side_ok;
        if (!reachable_ok) {
            if (out_ahead_warn != nullptr && !(*out_ahead_warn) &&
                cfg.route_material == "white_line" && fcy_720 >= 140.0 && fcy_720 <= 340.0) {
                const bool single_shore_ok = pond_has_single_shore_from_dry_bank(
                    watch_water, watch_wl_m, watch_scene.size, watch_feet, fpt, w_scale);
                if (is_ahead_near_bank_fish_720(
                        fpt, watch_feet, w_scale, tuning.wl_min_fish_cy_720,
                        locked_water_side, single_shore_ok, watch_wl_m,
                        watch_scene.size, tuning.wl_max_fish_dist_720)) {
                    *out_ahead_warn = true;
                }
            }
            continue;
        }
        if (fail_skip_zone.remaining_s(fpt, fish.is_gold, now_s, w_scale) > 0.0) continue;
        if (evaluate_pond_cast_gate_dry(fish, watch_feet, watch_scene, watch_wl_m, w_scale).allowed) {
            found_reachable = true;
            break;
        }
    }
    if (found_reachable && out_candidates != nullptr) {
        *out_candidates = std::move(det_cands);
    }
    return found_reachable;
}

void PondPatrolSession::prepare_frame_scene_and_watch(PondTickState& ts) {
    const ImageView frame = ts.frame;
    // 在执行 ~350-500ms 重型 inland_seg 之前，先用上一帧水体掩膜预检水中可达鱼影：
    // 多核设备直接跑 ~25ms ONNX fish_det 消除传统 CV 漏检导致的 200px 冲刺过冲丢鱼；单核低配机保持轻量 CV。
    const bool use_onnx_pre_seg_check = should_use_onnx_pre_seg_fish_check(
        cfg.route_material == "white_line",
        cfg.fishing.use_onnx,
        ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready(),
        ctx.coastal_ai != nullptr && ctx.coastal_ai->allow_parallel());
    ts.pre_seg_raw_fish_boxes.reset();
    if (stick.is_move_held() && !skip_search_once &&
        (tuning.water_watch_during_guide_back || guide_back_steps == 0) &&
        last_valid_water_scene.has_value()) {
        bool pre_seg_hit = false;
        if (use_onnx_pre_seg_check) {
            std::vector<FishDetBox> raw_boxes;
            bool pre_seg_inferred = false;
            if (onnx_watch_sees_reachable_fish(
                    frame, *last_valid_water_scene, last_valid_route_mask.view(),
                    route_feet(*ctx.mapper), /*chain_relaxed=*/false, nullptr, &raw_boxes, nullptr,
                    &pre_seg_inferred)) {
                pre_seg_hit = true;
            }
            // 只要同帧全图 fish_det 已成功推理（无论命中可达鱼、仅见远鱼或空水），均透传给确认步按新鲜 scene/route 过滤复用，
            // 彻底消除每拍对同一 frame 跑 2 次 ONNX fish_det 的冗余开销。
            if (pre_seg_inferred) {
                ts.pre_seg_raw_fish_boxes = std::move(raw_boxes);
            }
        } else {
            pre_seg_hit = water_watch_sees_fish(
                frame, *last_valid_water_scene, last_valid_route_mask.view(),
                route_feet(*ctx.mapper));
        }
        if (pre_seg_hit) {
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            early_water_fish_braked = true;
            PETIT_DBG_LOG(ctx, "[水体连续找鱼] 分割前命中水中鱼影，立即松杆刹停");
        }
    }

    // 钓后原地同机位连钓快通道：若同池已有可达后续鱼影，直接复用缓存水域掩膜跳过 ~400ms 冗余分割与重复鱼检；
    // 无鱼需继续沿白线巡逻时仍运行新鲜分割，保证导航掩膜零偏差，且与 ScopedFramePerception 零生命周期冲突。
    const bool try_post_catch_reuse = should_reuse_post_catch_cached_scene(
        cfg.route_material == "white_line",
        chain_fish_ready,
        fishing_last_tick,
        stick.is_move_held(),
        last_valid_water_scene.has_value() && pond_scene_water_valid(*last_valid_water_scene),
        last_valid_water_scene.has_value() &&
            last_valid_water_scene->size.width == frame.width() &&
            last_valid_water_scene->size.height == frame.height(),
        need_water_cam_realign);
    ts.post_catch_pre_candidates.reset();
    bool post_catch_chain_hit = false;
    if (try_post_catch_reuse) {
        if (use_onnx_pre_seg_check) {
            std::vector<FishShadow> pre_cands;
            if (onnx_watch_sees_reachable_fish(frame, *last_valid_water_scene, last_valid_route_mask.view(),
                                               route_feet(*ctx.mapper), /*chain_relaxed=*/true, &pre_cands)) {
                post_catch_chain_hit = true;
                ts.post_catch_pre_candidates = std::move(pre_cands);
            }
        } else if (water_watch_sees_fish(frame, *last_valid_water_scene, last_valid_route_mask.view(),
                                         route_feet(*ctx.mapper))) {
            post_catch_chain_hit = true;
        }
    }
    ts.reused_seg_this_tick = false;
    // 消费拍尾直行白名单授权并立即清零，杜绝转镜/回线/脱困/抛竿后误复用旧分割掩膜。
    const bool seg_reuse_authorized = allow_next_pond_seg_reuse_;
    allow_next_pond_seg_reuse_ = false;
    if (post_catch_chain_hit) {
        ts.scene = clone_pond_scene_segment(*last_valid_water_scene);
        ts.reused_seg_this_tick = true;
        invalidate_pond_seg_reuse();
        detail::emit_info(ctx, "钓后同机位命中同池后续鱼影，复用缓存场景极速连钓");
    } else {
        const double seg_now_s = ctx.clock->now_s();
        const bool seg_reuse_eligible =
            seg_reuse_authorized && cfg.fishing.use_onnx && inland_ai != nullptr && inland_ai->ready() &&
            !tuning.running_mode && !early_water_fish_braked && !chain_fish_ready && !fishing_last_tick &&
            !need_water_cam_realign && !need_stall_reseat && !need_stall_bypass_plan &&
            guide_back_steps == 0 && reacquire_steps == 0 && route_lost_frames == 0 &&
            dead_end_ticks == 0 && reliable_still == 0 && stall_heal_stage == StallHealStage::None &&
            !pivot_turn_active && pond_scene_water_valid(cached_pond_seg_scene_) &&
            cached_pond_seg_scene_.size.width == frame.width() &&
            cached_pond_seg_scene_.size.height == frame.height();
        SegReuseConfig seg_cfg{};
        seg_cfg.max_consecutive_reuses = 3;
        seg_cfg.max_mad = 4.5;
        seg_cfg.max_shift_thumb_px = 1.1;
        seg_cfg.max_age_s = 0.36;
        const SegReuseDecision seg_dec =
            pond_seg_gate.evaluate_seg_reuse(ts.thumb, seg_now_s, seg_reuse_eligible, seg_cfg);
        if (seg_dec.can_reuse) {
            ts.scene = clone_pond_scene_segment(cached_pond_seg_scene_);
            ts.reused_seg_this_tick = true;
            pond_seg_gate.record_reused_tick();
        } else {
            ts.scene = segment_frame(frame);
            if (cfg.fishing.use_onnx && ts.scene.from_onnx && pond_scene_water_valid(ts.scene)) {
                cached_pond_seg_scene_ = clone_pond_scene_segment(ts.scene);
                pond_seg_gate.commit_fresh_seg(ts.thumb, seg_now_s);
            } else {
                invalidate_pond_seg_reuse();
            }
        }
    }
    ts.frame_cv_wl_cache = {};
    ts.route = observe_pond_route(frame, heading, ts.scene, &ts.frame_cv_wl_cache);
    ts.scene_water_view = pond_scene_water_valid(ts.scene) ? ts.scene.water.mask_small.view() : ImageView{};
    cache_water_scene(ts.scene, ts.route.mask.view());
}

PondFlow PondPatrolSession::try_resolve_wl_corner_vertex(PondTickState& ts,
                                                         const ImageView& reacquire_mask) {
    if (!cfg.auto_lock_pitch || cfg.route_material != "white_line" || !moved ||
        locked_water_side == 0 || reacquire_mask.empty()) {
        return PondFlow::NextStep;
    }
    const ImageView frame = ts.frame;
    const auto& scene = ts.scene;
    auto& route = ts.route;
    const auto& scene_water_view = ts.scene_water_view;
    const double cur_scale = ts.cur_scale;
    const Point cur_feet = ts.cur_feet;

    const int rw = reacquire_mask.width();
    const int rh = reacquire_mask.height();
    const int scan_r = std::max(60, static_cast<int>(std::lround(185.0 * cur_scale)));
    const int x0 = std::max(0, cur_feet.x - scan_r);
    const int x1 = std::min(rw - 1, cur_feet.x + scan_r);
    const int y0 = std::max(0, cur_feet.y - scan_r);
    const int y1 = std::min(rh - 1, cur_feet.y + scan_r);
    const double fwd_y_near = -35.0 * cur_scale;
    const double fwd_x_half = 135.0 * cur_scale;
    const double arm_x_min = 60.0 * cur_scale;
    const double arm_y_max = 90.0 * cur_scale;
    double min_d2 = 1e18;
    int fwd_arm_px = 0;
    double fwd_sum_x = 0.0;
    double fwd_sum_y = 0.0;
    int left_arm_px = 0;
    int right_arm_px = 0;
    for (int yy = y0; yy <= y1; yy += 3) {
        const std::uint8_t* mrow = reacquire_mask.row(yy);
        const double dy = static_cast<double>(yy - cur_feet.y);
        const bool in_fwd_y = (dy <= fwd_y_near);
        const bool in_arm_y = (std::abs(dy) <= arm_y_max);
        for (int xx = x0; xx <= x1; xx += 3) {
            if (mrow[xx] == 0) continue;
            const double dx = static_cast<double>(xx - cur_feet.x);
            const double d2 = dx * dx + dy * dy;
            if (d2 < min_d2) min_d2 = d2;
            if (in_fwd_y && std::abs(dx) <= fwd_x_half) {
                ++fwd_arm_px;
                fwd_sum_x += static_cast<double>(xx);
                fwd_sum_y += static_cast<double>(yy);
            }
            if (in_arm_y) {
                if (dx <= -arm_x_min) ++left_arm_px;
                else if (dx >= arm_x_min) ++right_arm_px;
            }
        }
    }
    const double min_wl_dist_720 = std::sqrt(min_d2) / std::max(0.25, cur_scale);
    const double now_c = ctx.clock->now_s();
    if (fwd_arm_px >= 15 || (corner_gate.post_turn_forward_steps > 0 && min_wl_dist_720 <= 160.0)) {
        double steer_ang = kHeadingForward;
        Point tgt_pt = cur_feet;
        if (fwd_arm_px >= 15) {
            tgt_pt = Point{static_cast<int>(std::lround(fwd_sum_x / fwd_arm_px)),
                           static_cast<int>(std::lround(fwd_sum_y / fwd_arm_px))};
            const double raw_ang = std::atan2(
                static_cast<double>(tgt_pt.y - cur_feet.y),
                static_cast<double>(tgt_pt.x - cur_feet.x));
            const double err_deg = std::clamp(
                std::remainder(raw_ang - kHeadingForward, 2.0 * std::numbers::pi) *
                    (180.0 / std::numbers::pi),
                -18.0, 18.0);
            steer_ang = kHeadingForward + err_deg * (std::numbers::pi / 180.0);
        }
        LineObservation fwd_obs{};
        fwd_obs.status = RouteStatus::Follow;
        fwd_obs.feet = cur_feet;
        fwd_obs.nearest = tgt_pt;
        fwd_obs.angle = steer_ang;
        fwd_obs.heading = kHeadingForward;
        fwd_obs.bend = false;
        fwd_obs.mask = std::move(route.mask);
        route = std::move(fwd_obs);
        dead_end_ticks = 0;
        canopy_missing_ticks = 0;
        return PondFlow::NextStep;
    }
    if (min_wl_dist_720 <= 115.0 && !corner_gate.in_cooldown(now_c) &&
        (now_c - corner_gate.last_turn_s) >= 2.0) {
        // 保持鱼塘 1.35x 优势选边与弱侧沿用 -locked_water_side 语义。
        int turn_sign = -locked_water_side;
        if (left_arm_px >= 10 &&
            static_cast<double>(left_arm_px) >= static_cast<double>(right_arm_px) * 1.35) {
            turn_sign = -1;
        } else if (right_arm_px >= 10 &&
                   static_cast<double>(right_arm_px) >= static_cast<double>(left_arm_px) * 1.35) {
            turn_sign = 1;
        }
        const double turn_deg = static_cast<double>(turn_sign) * 90.0;
        const double yaw_dx = nav::compute_linear_yaw_dx_720(turn_deg, 105.0, 1.89);
        const auto block_r = corner_turn_guard.evaluate_with_recovery(
            now_c, turn_sign, locked_water_side, /*dead_end_or_severe_overshoot=*/true);
        if (block_r != PondCornerTurnBlockReason::Allowed) {
            const char* vblock_cn =
                (block_r == PondCornerTurnBlockReason::BounceReversed)
                    ? "7.5s内反向回转"
                    : ((block_r == PondCornerTurnBlockReason::BurstWindowLimit)
                           ? "12s内连转达上限"
                           : "180°翻转后冷却");
            detail::emit_info(
                ctx, std::string("拐角顶点转镜触发防震荡冷却（") + vblock_cn + "，12s内已转 " +
                         std::to_string(corner_turn_guard.recent_count(now_c)) +
                         " 次），跳过转镜并微偏干侧迈步脱离拐角");
            corner_gate.cooldown_until_s = std::max(corner_gate.cooldown_until_s, now_c + 1.5);
            corner_gate.post_turn_forward_steps = std::max(corner_gate.post_turn_forward_steps, 2);
            const bool fwd_wet_vertex = ray_hits_water(
                scene_water_view, geometry, cur_feet, kHeadingForward, cur_scale, false);
            const double dry_bias_rad =
                fwd_wet_vertex
                    ? (static_cast<double>(-locked_water_side) * 25.0 * (std::numbers::pi / 180.0))
                    : 0.0;
            LineObservation esc_obs{};
            esc_obs.status = RouteStatus::Follow;
            esc_obs.feet = cur_feet;
            esc_obs.nearest = cur_feet;
            esc_obs.angle = std::remainder(kHeadingForward + dry_bias_rad, 2.0 * std::numbers::pi);
            esc_obs.heading = kHeadingForward;
            esc_obs.bend = true;
            esc_obs.mask = !route.mask.empty() ? std::move(route.mask) : Image::from_view(reacquire_mask);
            route = std::move(esc_obs);
            dead_end_ticks = 0;
            canopy_missing_ticks = 0;
            return PondFlow::NextStep;
        }
        // Run 24 Walk-3：拐角顶点执行 90° 转镜前先扫一次鱼影，仅当命中合法可抛竿鱼影（dec.allowed）时暂缓转镜（最多 2 拍）。
        bool deferred_vertex_turn = false;
        if (!tuning.running_mode && !skip_search_once && pond_scene_water_valid(scene) &&
            corner_turn_defer_ticks < 2 &&
            !feet_truly_wet_wl(scene, reacquire_mask, cur_feet, cur_scale, cfg)) {
            std::vector<FishShadow> pre_fish;
            if (ts.pre_seg_raw_fish_boxes.has_value()) {
                pre_fish = filter_pond_raw_fish_boxes(
                    ctx, cfg, frame, scene, cur_feet, reacquire_mask, *ts.pre_seg_raw_fish_boxes);
                ts.pre_seg_raw_fish_boxes.reset();
            } else {
                pre_fish = pond_fish(
                    ctx, cfg, frame, scene, cur_feet, reacquire_mask, /*confirming=*/false);
            }
            if (!pre_fish.empty()) {
                const double scan_now_s = ctx.clock->now_s();
                fail_skip_zone.prune(scan_now_s);
                for (const auto& f : pre_fish) {
                    const Point fpt = center(f);
                    if (fail_skip_zone.remaining_s(fpt, f.is_gold, scan_now_s, cur_scale) > 0.0) {
                        continue;
                    }
                    if (cfg.route_material == "white_line" && cfg.auto_lock_pitch &&
                        locked_water_side != 0) {
                        const double opp_dx_720 =
                            -static_cast<double>(fpt.x - cur_feet.x) *
                            static_cast<double>(locked_water_side) / std::max(0.25, cur_scale);
                        if (opp_dx_720 > hot_tuning.opposite_side_max_dx_720) {
                            continue;
                        }
                    }
                    if (wl_fish_reachable_effective(f, cur_feet, cur_scale, scene, reacquire_mask)) {
                        const auto dec =
                            evaluate_pond_cast_gate_dry(f, cur_feet, scene, reacquire_mask, cur_scale);
                        if (dec.allowed) {
                            deferred_vertex_turn = true;
                            break;
                        }
                    }
                }
                if (deferred_vertex_turn) {
                    ts.pre_turn_scanned_fish = std::move(pre_fish);
                }
            }
        }
        if (deferred_vertex_turn) {
            LineObservation defer_obs{};
            defer_obs.status = RouteStatus::Follow;
            defer_obs.feet = cur_feet;
            defer_obs.nearest = cur_feet;
            defer_obs.angle = kHeadingForward;
            defer_obs.heading = kHeadingForward;
            defer_obs.bend = true;
            defer_obs.mask = !route.mask.empty() ? std::move(route.mask) : Image::from_view(reacquire_mask);
            route = std::move(defer_obs);
            dead_end_ticks = 0;
            canopy_missing_ticks = 0;
            ++corner_turn_defer_ticks;
            ts.vertex_deferred_this_tick = true;
            detail::emit_info(
                ctx, "拐角顶点先扫命中可抛竿鱼影，暂缓 90° 转镜（" +
                         std::to_string(corner_turn_defer_ticks) + "/2 拍）优先开竿");
            return PondFlow::NextStep;
        }
        corner_turn_defer_ticks = 0;
        water_side_flip_guard.reset_streak();
        ++running_mode_backward_blocks;
        release_sprint_hold(TouchReleaseReason::Interact);
        // 8.5s 内并入单弯累计转角（与 Run 70/72 一致），超时则由 expire_burst_if_stale 清零后重计。
        corner_gate.expire_burst_if_stale(now_c);
        corner_gate.record_turn(turn_sign, now_c, /*current_step=*/0, 90.0);
        corner_gate.post_turn_forward_steps = 3;
        detail::emit_info(
            ctx,
            std::string("拐角顶点前方无白线，停步一次性转镜 90°（距线 ") +
                std::to_string(static_cast<int>(std::lround(min_wl_dist_720))) +
                "px，前=" + std::to_string(fwd_arm_px) +
                " 左=" + std::to_string(left_arm_px) +
                " 右=" + std::to_string(right_arm_px) +
                "，dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) + "）");
        // 拐角顶点 90° 大转镜后必须保留完整 80ms+40ms 渲染稳定窗（Run 132 实证：压至 40ms 会致镜头未停稳误取旧线，180° 翻转与失线翻三倍）。
        nav::drag_camera_yaw_calibrated(
            stick, turn_deg, 105.0, 1.89,
            [&]() { return ctx.should_stop() || elapsed(ctx, deadline); },
            [&](double s_wait) { ctx.clock->sleep_s(s_wait); });
        apply_camera_yaw_rotation(turn_deg);
        fail_skip_zone.clear();
        skip_zone_walk_steps = 0;
        const double post_turn_now_s = ctx.clock->now_s();
        corner_turn_guard.record_turn(post_turn_now_s, turn_sign);
        corner_gate.refresh_cooldown(post_turn_now_s, /*override_cooldown_s=*/1.20);
        last_water_cam_align_s = post_turn_now_s;
        need_water_cam_realign = false;
        water_cam_tracker.reset();
        early_water_fish_braked = false;
        ctx.clock->sleep_s(0.04);
        return PondFlow::ContinueTick;
    }
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
