#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

namespace petit::pond_internal {

namespace {

// 计算 PR #805/#884/#887 鱼塘原地连抛二次复核等待时长：
// CenterRecheck/FlickCast/AdaptiveFlick/IndependentReticle 按扫描耗时动态压缩至 [0.036s, 0.075s]，其余策略维持 0.120s。
double compute_pond_chain_recheck_delay_s(double scan_elapsed_s, CastStrategy strategy) noexcept {
    if (strategy == CastStrategy::CenterRecheck || strategy == CastStrategy::FlickCast ||
        strategy == CastStrategy::AdaptiveFlick || strategy == CastStrategy::IndependentReticle ||
        is_v037_or_newer(strategy)) {
        const double clamped_scan = std::max(0.0, scan_elapsed_s);
        return std::clamp(0.075 - clamped_scan, 0.036, 0.075);
    }
    return 0.120;
}

} // namespace

PondFlow PondPatrolSession::run_fish_search_and_confirm_step(PondTickState& ts) {
    const ImageView frame = ts.frame;
    const auto& scene = ts.scene;
    const auto& route = ts.route;
    const bool guiding_back = ts.guiding_back;
    const bool canopy_coasting = ts.canopy_coasting;
    const bool bypass_step_active = ts.bypass_step_active;
    const double cur_scale = ts.cur_scale;
    auto& cached_after_scene = ts.cached_after_scene;
    auto& cached_after_route = ts.cached_after_route;

    const double pond_det_t0 = ctx.clock->now_s();
    const bool chain_ready_now = chain_fish_ready;
    chain_fish_ready = false;
    const ImageView feet_route_mask =
        !route.mask.empty() ? route.mask.view() : scene.white_line_mask.view();
    const bool feet_wet_for_fish =
        feet_truly_wet_wl(scene, feet_route_mask, route.feet, ctx.mapper->scale(), cfg);
    // 解除 guiding_back / pivot_turn_active / canopy_coasting 对找鱼的屏蔽（可由热重载配置切换），避免弯道或回线时路过满塘鱼影视而不见。
    // 原地连钓触发帧角色仍站在刚上鱼的干燥岸位，放行本帧直接找鱼，避免先被回线步走离池塘背对水面。
    const bool allow_fish_search =
        !tuning.running_mode &&
        (!feet_wet_for_fish || chain_ready_now) && !bypass_step_active && !skip_search_once &&
        pond_scene_water_valid(scene) &&
        (chain_ready_now || tuning.allow_fish_during_turn ||
         (!guiding_back && !pivot_turn_active && !canopy_coasting));
    auto resolve_candidates = [&]() -> std::vector<FishShadow> {
        if (!allow_fish_search) {
            const double ns_now_s = ctx.clock->now_s();
            if (!tuning.running_mode && pond_scene_water_valid(scene) &&
                (ns_now_s - last_diag_no_search_log_s) >= 1.2) {
                last_diag_no_search_log_s = ns_now_s;
                PETIT_DBG_LOG(ctx, "[POND_DIAG][NO_SEARCH] bypass=" + std::to_string(bypass_step_active ? 1 : 0) +
                                       " feet_wet=" + std::to_string(feet_wet_for_fish ? 1 : 0) +
                                       " skip_once=" + std::to_string(skip_search_once ? 1 : 0) +
                                       " guiding=" + std::to_string(guiding_back ? 1 : 0) +
                                       " pivot=" + std::to_string(pivot_turn_active ? 1 : 0) +
                                       " canopy=" + std::to_string(canopy_coasting ? 1 : 0) +
                                       " allow_turn=" + std::to_string(tuning.allow_fish_during_turn ? 1 : 0));
            }
            return {};
        }
        if (ts.pre_turn_scanned_fish.has_value()) {
            pond_fish_gate.mark_full_detect_ran(ctx.clock->now_s());
            return std::move(*ts.pre_turn_scanned_fish);
        }
        if (ts.post_catch_pre_candidates.has_value()) {
            pond_fish_gate.mark_full_detect_ran(ctx.clock->now_s());
            return std::move(*ts.post_catch_pre_candidates);
        }
        if (ts.pre_seg_raw_fish_boxes.has_value()) {
            // 分割前已在同帧全图跑出原始 fish_det 框（无旧掩膜偏置）；此处按新鲜 ts.scene / ts.route 完整过滤复用：
            // - 非空直接返回；
            // - 4.0 运行态已内建暗夜/暮光 LUT（v040_lut_guard.active），空结果同样直接复用免对同一帧二次推理；
            // - 非 4.0 路径若为空仍回退 pond_fish 以保留经典夕阳/暗夜二次通道。
            std::vector<FishDetBox> raw_boxes = std::move(*ts.pre_seg_raw_fish_boxes);
            ts.pre_seg_raw_fish_boxes.reset();
            auto reused = filter_pond_raw_fish_boxes(ctx, cfg, frame, scene, route.feet, route.mask.view(), raw_boxes);
            if (!raw_boxes.empty() && reused.empty()) {
                const double rf_now_s = ctx.clock->now_s();
                if ((rf_now_s - last_diag_reject_log_s) >= 1.2) {
                    last_diag_reject_log_s = rf_now_s;
                    const auto& b0 = raw_boxes.front();
                    const int b0_cx = static_cast<int>(std::lround(0.5 * (b0.x1 + b0.x2)));
                    const int b0_cy = static_cast<int>(std::lround(0.5 * (b0.y1 + b0.y2)));
                    PETIT_DBG_LOG(ctx, "[POND_DIAG][RAW_FILTER] pre_seg raw=" + std::to_string(raw_boxes.size()) +
                                           "->0 sample=(" + std::to_string(b0_cx) + "," + std::to_string(b0_cy) +
                                           " c=" + std::to_string(static_cast<int>(std::lround(b0.score * 100.0))) +
                                           "% g=" + std::to_string(b0.is_gold ? 1 : 0) + ")");
                }
            }
            const bool lut_enabled =
                v040_lut_guard.active ||
                (ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.lut_config().enabled);
            if (!reused.empty() || lut_enabled) {
                pond_fish_gate.mark_full_detect_ran(ctx.clock->now_s());
                return reused;
            }
        }
        // L1 经典 CV 级联鱼影初筛（140 张真实游戏截图 100% 召回率标定）+ <=1.2s 周期全量 fish_det 强制兜底：
        // 仅在常态巡塘（非连钓、非提前刹停）且 ONNX fish_det 就绪时，对确定空水帧跳过本次推理。
        const bool onnx_fish_ready =
            cfg.fishing.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready();
        const double det_now_s = ctx.clock->now_s();
        // 白线模式巡航走路时 fish_det 仅 ~20ms，将运动门控最长跳过周期从 1.2s 收紧至 0.25s，防止疾跑漏过整池近岸鱼。
        const double max_gate_skip_s = (cfg.route_material == "white_line") ? 0.25 : 1.2;
        if (onnx_fish_ready && !chain_ready_now && !early_water_fish_braked &&
            !pond_fish_gate.is_full_detect_due(det_now_s, max_gate_skip_s)) {
            const ImageView prev_v =
                ts.prev_frame_for_motion.empty() ? ImageView{} : ts.prev_frame_for_motion.view();
            if (!FrameMotionGate::has_water_fish_candidate(
                    frame, scene.water.mask_small.view(), prev_v.empty() ? nullptr : &prev_v)) {
                if ((det_now_s - last_diag_gate_skip_log_s) >= 2.0) {
                    last_diag_gate_skip_log_s = det_now_s;
                    PETIT_DBG_LOG(ctx, "[POND_DIAG][GATE_SKIP] water_motion_gate=0");
                }
                return {};
            }
        }
        auto det = pond_fish(ctx, cfg, frame, scene, route.feet, route.mask.view(), /*confirming=*/false);
        if (onnx_fish_ready) {
            pond_fish_gate.mark_full_detect_ran(det_now_s);
        }
        return det;
    };
    auto candidates = resolve_candidates();
    const double pond_det_s = std::max(0.0, ctx.clock->now_s() - pond_det_t0);
    if (allow_fish_search) {
        funnel.record_stage_s(FunnelStage::Recognition, pond_det_s);
    }
    skip_search_once = false;
    const bool braked_by_water_watch = early_water_fish_braked;
    early_water_fish_braked = false;
    if (braked_by_water_watch && candidates.empty()) {
        // 轻量水体提前刹停未在全量找鱼中检出鱼影时，短冷却防止静态水纹/反光引发高频误刹。
        water_watch_false_brake_until_s = ctx.clock->now_s() + tuning.water_watch_false_brake_cooldown_s;
    }
    if (!candidates.empty()) {
        const double gate_now_s = ctx.clock->now_s();
        const double gate_scale = ctx.mapper->scale();
        fail_skip_zone.prune(gate_now_s);
        const ImageView gate_water = scene.water.mask_small.view();
        const ImageView gate_wl_mask =
            !route.mask.empty() ? route.mask.view() : scene.white_line_mask.view();
        PondCastGateDecision first_reject{};
        bool has_reject = false;
        bool ahead_near_bank_fish = false;
        Point ahead_warn_pt{};
        double ahead_warn_dist_720 = 1e9;
        Point nearest_too_far_pt{};
        double nearest_too_far_dist_720 = 1e9;
        double nearest_too_far_cy_720 = 0.0;
        const char* nearest_too_far_subreason = "";
        const std::size_t raw_cand_n = candidates.size();
        const FishShadow first_raw_fish = candidates.front();
        int drop_low_sc = 0;
        int drop_wrong_side = 0;
        int drop_too_far = 0;
        int drop_skip_zone = 0;
        int drop_gate = 0;
        const double route_heading_err_for_fish_deg =
            (route.status == RouteStatus::Follow)
                ? std::abs(std::remainder(route.heading - kHeadingForward, 2.0 * std::numbers::pi) *
                           (180.0 / std::numbers::pi))
                : 0.0;
        std::erase_if(candidates, [&](const FishShadow& fish) {
            // 白线高吞吐模式统一按 confirm_min_score 滤除极低置信假影（如 score=21/34/35），避免浪费 2–3.5s 预转向与空水瞄准。
            if (cfg.route_material == "white_line" && !fish.is_gold &&
                fish_score_pct(fish) < tuning.confirm_min_score) {
                ++drop_low_sc;
                return true;
            }
            const Point fpt = center(fish);
            const double s_safe = std::max(0.25, gate_scale);
            const double fcy_720 = static_cast<double>(fpt.y) / s_safe;
            const double fdist_720 = distance(fpt, route.feet) / s_safe;
            // Run 31 拐角异侧与极端反侧防红球守卫：
            // 1) 未转正拐角时屏蔽保水反侧鱼（opp_dx > 45px），让主循环先转正对准新直道再抛；
            // 2) 直道同样拦截极端反侧跨堤鱼（opp_dx > opposite_side_max_dx_720）。
            if (cfg.route_material == "white_line" && cfg.auto_lock_pitch && locked_water_side != 0) {
                const double opp_dx_720 =
                    -static_cast<double>(fpt.x - route.feet.x) * static_cast<double>(locked_water_side) / s_safe;
                const bool unturned_wrong_side =
                    !chain_ready_now &&
                    (opp_dx_720 > 45.0) &&
                    (route_heading_err_for_fish_deg > hot_tuning.corner_wrong_side_block_heading_deg);
                const bool extreme_wrong_side =
                    (opp_dx_720 > hot_tuning.opposite_side_max_dx_720);
                if (unturned_wrong_side || extreme_wrong_side) {
                    ++drop_wrong_side;
                    cast_gate_stats.record(PondCastGateReason::AngleOutOfRange);
                    (void)skip_audit.observe(
                        PondSkipAuditReason::GateAngle, fpt, fish.is_gold, gate_now_s, gate_scale,
                        unturned_wrong_side ? "corner_wrong_side" : "extreme_wrong_side");
                    if (!has_reject) {
                        first_reject = PondCastGateDecision{};
                        first_reject.allowed = false;
                        first_reject.reason = PondCastGateReason::AngleOutOfRange;
                        first_reject.detail = unturned_wrong_side ? "拐角未转正暂避反侧鱼" : "极端反侧跨堤鱼";
                        has_reject = true;
                    }
                    return true;
                }
            }
            const bool cy_in_bounds = (fcy_720 >= tuning.wl_min_fish_cy_720 && fcy_720 <= tuning.wl_max_fish_cy_720);
            const bool chain_same_side_ok =
                chain_ready_now &&
                (locked_water_side == 0 ||
                 static_cast<double>(fpt.x - route.feet.x) * static_cast<double>(locked_water_side) >= -45.0 * s_safe) &&
                (fcy_720 >= 210.0 && fcy_720 <= std::min(625.0, tuning.wl_max_fish_cy_720)) &&
                (fdist_720 <= tuning.wl_max_fish_dist_720 + 25.0) &&
                pond_has_single_shore_from_dry_bank(gate_water, gate_wl_mask, scene.size, route.feet, fpt, gate_scale);
            const bool reachable_wl =
                wl_fish_reachable_effective(fish, route.feet, gate_scale, scene, gate_wl_mask) ||
                (chain_ready_now && cy_in_bounds &&
                 (fdist_720 <= tuning.wl_max_fish_dist_720 + 20.0)) ||
                chain_same_side_ok;
            if (!reachable_wl) {
                ++drop_too_far;
                const char* subreason =
                    (fcy_720 < tuning.wl_min_fish_cy_720)
                        ? "cy_too_high"
                        : ((fcy_720 > tuning.wl_max_fish_cy_720) ? "cy_too_low" : "dist_too_far");
                if (cfg.route_material == "white_line" && fcy_720 >= 140.0 && fcy_720 <= 340.0) {
                    const bool single_shore_ok = pond_has_single_shore_from_dry_bank(
                        gate_water, gate_wl_mask, scene.size, route.feet, fpt, gate_scale);
                    if (is_ahead_near_bank_fish_720(fpt, route.feet, gate_scale, tuning.wl_min_fish_cy_720,
                                                    locked_water_side, single_shore_ok, gate_wl_mask,
                                                    scene.size, tuning.wl_max_fish_dist_720)) {
                        ahead_near_bank_fish = true;
                        if (fdist_720 < ahead_warn_dist_720) {
                            ahead_warn_dist_720 = fdist_720;
                            ahead_warn_pt = fpt;
                        }
                    }
                }
                cast_gate_stats.record(PondCastGateReason::TooFar);
                (void)skip_audit.observe(
                    PondSkipAuditReason::GateTooFar, fpt, fish.is_gold, gate_now_s, gate_scale, subreason);
                if (fdist_720 < nearest_too_far_dist_720) {
                    nearest_too_far_dist_720 = fdist_720;
                    nearest_too_far_pt = fpt;
                    nearest_too_far_cy_720 = fcy_720;
                    nearest_too_far_subreason = subreason;
                }
                if (!has_reject) {
                    first_reject = PondCastGateDecision{};
                    first_reject.allowed = false;
                    first_reject.reason = PondCastGateReason::TooFar;
                    first_reject.detail = "白线可达包络过滤(远距/高位鱼影)";
                    has_reject = true;
                }
                return true;
            }
            const double skip_left = fail_skip_zone.remaining_s(fpt, fish.is_gold, gate_now_s, gate_scale);
            if (skip_left > 0.0) {
                ++drop_skip_zone;
                if (const auto line = skip_audit.observe(
                        PondSkipAuditReason::FilterSkipZone, fpt, fish.is_gold, gate_now_s, gate_scale,
                        "剩余 " + std::to_string(static_cast<int>(std::lround(skip_left))) + "s");
                    line.has_value() && ctx.log) {
                    ctx.log(*line);
                }
                return true;
            }
            const auto dec =
                evaluate_pond_cast_gate_dry(fish, route.feet, scene, gate_wl_mask, gate_scale);
            cast_gate_stats.record(dec.reason);
            if (!dec.allowed) {
                ++drop_gate;
                if (const auto line = skip_audit.observe(
                        pond_skip_audit_reason_from_gate(dec.reason), fpt, fish.is_gold,
                        gate_now_s, gate_scale, dec.detail);
                    line.has_value() && ctx.log) {
                    ctx.log(*line);
                }
                if (!has_reject) {
                    first_reject = dec;
                    has_reject = true;
                }
            }
            return !dec.allowed;
        });
        if (candidates.empty() && (gate_now_s - last_diag_reject_log_s) >= 1.2) {
            last_diag_reject_log_s = gate_now_s;
            const double s_safe = std::max(0.25, gate_scale);
            const Point f0 = center(first_raw_fish);
            PETIT_DBG_LOG(ctx, "[POND_DIAG][REJECT] raw=" + std::to_string(raw_cand_n) +
                                   " low_sc=" + std::to_string(drop_low_sc) +
                                   " wrong_side=" + std::to_string(drop_wrong_side) +
                                   " too_far=" + std::to_string(drop_too_far) +
                                   " skip_zone=" + std::to_string(drop_skip_zone) +
                                   " gate=" + std::to_string(drop_gate) +
                                   " locked_side=" + std::to_string(locked_water_side) +
                                   " h_err=" + std::to_string(static_cast<int>(std::lround(route_heading_err_for_fish_deg))) +
                                   " sample=(" + std::to_string(f0.x) + "," + std::to_string(f0.y) +
                                   " sc=" + std::to_string(static_cast<int>(std::lround(fish_score_pct(first_raw_fish)))) +
                                   " d=" + std::to_string(static_cast<int>(std::lround(distance(f0, route.feet) / s_safe))) +
                                   " cy=" + std::to_string(static_cast<int>(std::lround(static_cast<double>(f0.y) / s_safe))) + ")");
        }
        if (inner_bank_enabled && inner_bank_route.inward != 0 && pond_scene_water_valid(scene) &&
            candidates.size() > 1) {
            const std::string bank_q =
                is_gold_priority_quality(cfg.fishing.target_quality)
                    ? (is_gold_only_quality(cfg.fishing.target_quality) ? "gold_only" : "gold_priority")
                    : cfg.fishing.target_quality;
            candidates = order_fish_along_inner_bank(
                candidates, scene.water.mask_small.view(), geometry,
                inner_bank_route.inward, bank_q, ctx.mapper->scale());
        } else if (tuning.prefer_closest_fish && candidates.size() > 1) {
            const bool gold_priority = is_gold_priority_quality(cfg.fishing.target_quality);
            std::stable_sort(candidates.begin(), candidates.end(), [&](const FishShadow& a, const FishShadow& b) {
                if (gold_priority && a.is_gold != b.is_gold) return a.is_gold;
                const Point pa = center(a);
                const Point pb = center(b);
                const double da = std::hypot(static_cast<double>(pa.x - route.feet.x),
                                             static_cast<double>(pa.y - route.feet.y));
                const double db = std::hypot(static_cast<double>(pb.x - route.feet.x),
                                             static_cast<double>(pb.y - route.feet.y));
                return da < db;
            });
        }
        if (ahead_near_bank_fish && nearest_too_far_dist_720 <= 290.0) {
            recent_too_far_no_sprint_until_s = std::max(recent_too_far_no_sprint_until_s, gate_now_s + 0.6);
        }
        if (candidates.empty() && ahead_near_bank_fish) {
            ahead_fish_slowdown_ticks = (nearest_too_far_dist_720 <= 290.0) ? 2 : 1;
            if (nearest_too_far_dist_720 <= 290.0 && stick.last_visual_sprinting()) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
            }
            if (gate_now_s - last_ahead_slowdown_log_s >= 2.5) {
                last_ahead_slowdown_log_s = gate_now_s;
                detail::emit_info(
                    ctx, "[近岸预制动] 本侧前方发现近岸预警鱼 fish=(" +
                             std::to_string(ahead_warn_pt.x) + "," + std::to_string(ahead_warn_pt.y) +
                             ") dist=" + std::to_string(static_cast<int>(std::lround(ahead_warn_dist_720))) +
                             "px，切入缓步接鱼");
            }
        }
        if (candidates.empty() && braked_by_water_watch) {
            // Run 33：水体快检刹停后若全部候选被门控滤除，给 0.70s 短冷却防连续卡顿。
            water_watch_false_brake_until_s = std::max(
                water_watch_false_brake_until_s,
                gate_now_s + std::min(tuning.water_watch_false_brake_cooldown_s, 0.70));
        }
        if (candidates.empty() && has_reject && ctx.log) {
            if (gate_now_s - last_cast_gate_log_s >= 2.5) {
                last_cast_gate_log_s = gate_now_s;
                std::string extra_diag;
                if (first_reject.reason == PondCastGateReason::TooFar && nearest_too_far_dist_720 < 1e8) {
                    extra_diag = " fish=(" + std::to_string(nearest_too_far_pt.x) + "," +
                                 std::to_string(nearest_too_far_pt.y) + ") feet=(" +
                                 std::to_string(route.feet.x) + "," + std::to_string(route.feet.y) +
                                 ") dist=" + std::to_string(static_cast<int>(std::lround(nearest_too_far_dist_720))) +
                                 "px cy720=" + std::to_string(static_cast<int>(std::lround(nearest_too_far_cy_720))) +
                                 " sub=" + nearest_too_far_subreason +
                                 " min_cy=" + std::to_string(static_cast<int>(std::lround(tuning.wl_min_fish_cy_720))) +
                                 " max_d=" + std::to_string(static_cast<int>(std::lround(tuning.wl_max_fish_dist_720)));
                }
                ctx.log(std::string("【出杆可达门控】本帧候选鱼影均不可达，继续沿岸推进（原因=") +
                        pond_cast_gate_reason_name(first_reject.reason) +
                        (first_reject.detail.empty() ? "" : ("，" + first_reject.detail)) +
                        extra_diag + "）");
            }
        }
    }
    ts.cached_after_scene.reset();
    ts.cached_after_route.reset();
    if (!candidates.empty()) {
        invalidate_pond_seg_reuse();
        pond_fish_gate.reset_full_detect_timer();
        const bool was_in_motion = stick.is_move_held() || stick.is_camera_held();
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        low_texture_steps = 0;
        const double scan_elapsed_s = std::max(0.0, ctx.clock->now_s() - pond_det_t0);
        const bool rod_equipped_main =
            ts.frame_rod_equipped.has_value()
                ? *ts.frame_rod_equipped
                : (ctx.hud_probe != nullptr && ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper));
        const bool fast_still_direct_pre =
            cfg.route_material == "white_line" &&
            is_v037_or_newer(cfg.fishing.cast_strategy) &&
            !was_in_motion && tuning.skip_confirm_when_still &&
            ts.main_frame_fresh && rod_equipped_main && !ts.frame_img.empty() &&
            (candidates.front().is_gold ||
             fish_score_pct(candidates.front()) >= tuning.confirm_min_score);
        Result<Image> confirm{};
        bool cf_changed = false;
        bool rod_equipped_cf = false;
        if (fast_still_direct_pre) {
            // 静止高分白线直通：主帧已新鲜且确认持竿，跳过 45ms+50ms 冗余复核抓帧与丢弃路径，仅保留拜访申请检查。
            (void)poll_visit_request_passive(frame);
            if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
            confirm = Result<Image>::success(ts.frame_img.clone());
            cf_changed = true;
            rod_equipped_cf = true;
        } else {
            // Run 24 Walk-1：静止态复核等待不低于 0.045s（跨过 30fps 的 33.3ms 帧周期），防 20ms 抓到同帧被判重吞鱼。
            const double still_wait_s = std::max(
                0.045,
                std::min(tuning.confirm_settle_still_s,
                         compute_pond_chain_recheck_delay_s(scan_elapsed_s, cfg.fishing.cast_strategy)));
            const double confirm_wait_s = was_in_motion ? tuning.confirm_settle_moving_s : still_wait_s;
            ctx.clock->sleep_s(confirm_wait_s);
            if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
            confirm = ctx.frames->capture();
            if (ctx.should_stop()) return PondFlow::BreakLoop;
            if (!confirm.ok() || !frame_geometry_ok(ctx, confirm.value.view(), geometry, safe)) {
                fail("pond_capture", "找鱼复核失败或显示区域发生变化");
                return PondFlow::BreakLoop;
            }
            cf_changed = route_frame_changed(frame, confirm.value.view());
            if (!cf_changed && !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.15) {
                ctx.clock->sleep_s(0.050);
                if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
                auto confirm_retry = ctx.frames->capture();
                if (ctx.should_stop()) return PondFlow::BreakLoop;
                if (!confirm_retry.ok() || !frame_geometry_ok(ctx, confirm_retry.value.view(), geometry, safe)) {
                    fail("pond_capture", "找鱼复核失败或显示区域发生变化");
                    return PondFlow::BreakLoop;
                }
                confirm = std::move(confirm_retry);
                cf_changed = route_frame_changed(frame, confirm.value.view());
            }
            // #1518 安全抓帧点（摇杆已松开且尚未长按抛竿）：检查右上角白名单好友拜访星球申请。
            (void)poll_visit_request_passive(confirm.value.view());
            if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
            rod_equipped_cf = ctx.hud_probe->is_rod_equipped(confirm.value.view(), *ctx.mapper);
        }
        auto cf = confirm.value.view();
        const bool fast_still_direct =
            fast_still_direct_pre ||
            (cfg.route_material == "white_line" &&
             is_v037_or_newer(cfg.fishing.cast_strategy) &&
             (tuning.direct_turn_to_fish_on_sight ||
              (!was_in_motion && tuning.skip_confirm_when_still)) &&
             (candidates.front().is_gold ||
              fish_score_pct(candidates.front()) >= tuning.confirm_min_score));
        const bool still_direct_pass =
            !cf_changed && !was_in_motion && fast_still_direct && ts.main_frame_fresh && rod_equipped_cf;
        if ((cf_changed || still_direct_pass) && rod_equipped_cf) {
            if (still_direct_pass) {
                PETIT_DBG_LOG(ctx, "[鱼塘复核直通] 静止水面二次采帧仍无像素变化但主帧新鲜且持竿高分命中，直接放行锁鱼");
            }
            detail::PondSceneSegment confirmed_scene{};
            LineObservation confirmed_route{};
            auto copy_cached_scene_and_route = [&]() {
                confirmed_scene.white_line_mask = scene.white_line_mask.empty() ? Image{} : scene.white_line_mask.clone();
                confirmed_scene.soil_mask = scene.soil_mask.empty() ? Image{} : scene.soil_mask.clone();
                confirmed_scene.water.mask_small = scene.water.mask_small.empty() ? Image{} : scene.water.mask_small.clone();
                confirmed_scene.water.mode = scene.water.mode;
                confirmed_scene.water.river_area_720 = scene.water.river_area_720;
                confirmed_scene.water.river_ratio = scene.water.river_ratio;
                confirmed_scene.water.med_h = scene.water.med_h;
                confirmed_scene.water.med_v = scene.water.med_v;
                confirmed_scene.hud_valid = scene.hud_valid.empty() ? Image{} : scene.hud_valid.clone();
                confirmed_scene.size = scene.size;
                confirmed_scene.from_onnx = scene.from_onnx;
                confirmed_scene.water_px = scene.water_px;
                confirmed_scene.soil_px = scene.soil_px;
                confirmed_route = route;
                if (!route.mask.empty()) confirmed_route.mask = route.mask.clone();
            };
            // 走路刹停后先复用现有场景跑 ~20ms 轻量 fish_det 复核，仅在未检出可达鱼时才回退完整 segment_frame(cf)，
            // 既省 ~400ms 冗余分割耗时，又防止分割等待期间鱼影游离造成 confirm_failed。
            bool reused_scene_on_motion_stop = false;
            if (fast_still_direct) {
                copy_cached_scene_and_route();
            } else if (was_in_motion && cfg.route_material == "white_line" &&
                       pond_scene_water_valid(scene) && route.status == RouteStatus::Follow) {
                copy_cached_scene_and_route();
                reused_scene_on_motion_stop = true;
            } else {
                confirmed_scene = segment_frame(cf);
                confirmed_route = observe_pond_route(cf, heading, confirmed_scene);
            }
            const bool confirm_feet_dry =
                pond_scene_water_valid(confirmed_scene) &&
                !feet_truly_wet_wl(confirmed_scene,
                                   confirmed_route.mask.empty() ? route.mask.view() : confirmed_route.mask.view(),
                                   confirmed_route.feet, ctx.mapper->scale(), cfg);
            bool confirm_route_direct = (confirmed_route.status == RouteStatus::Follow);
            bool confirm_route_usable =
                confirm_route_direct ||
                (route.status == RouteStatus::Follow && pond_scene_water_valid(confirmed_scene)) ||
                (tuning.allow_fish_during_turn && confirm_feet_dry);
            if (!confirm_route_direct && confirm_route_usable) {
                // 停步复核帧仅因夜间/边缘单帧路线抖动丢线或预对准微偏离线时，沿用已确认脚位与路面掩膜完成鱼影核验，
                // 仍由 pond_fish / is_safe_target 严格校验水域与防跨陆桥门控。
                confirmed_route.feet = route.feet;
                if (confirmed_route.mask.empty() && !route.mask.empty()) {
                    confirmed_route.mask = route.mask.clone();
                }
            }
            auto filter_confirmed_wl = [&](std::vector<FishShadow>& list,
                                           const detail::PondSceneSegment& sc,
                                           const LineObservation& rt) {
                if (list.empty()) return;
                const double c_scale = ctx.mapper->scale();
                const double c_s_safe = std::max(0.25, c_scale);
                std::erase_if(list, [&](const FishShadow& f) {
                    if (cfg.route_material == "white_line" && cfg.auto_lock_pitch && locked_water_side != 0) {
                        const double opp_dx_720 =
                            -static_cast<double>(f.cx - rt.feet.x) *
                            static_cast<double>(locked_water_side) / c_s_safe;
                        if (opp_dx_720 > hot_tuning.opposite_side_max_dx_720) return true;
                    }
                    return !wl_fish_reachable_effective(f, rt.feet, c_scale, sc, rt.mask.view());
                });
            };
            auto confirmed_fish = fast_still_direct
                                      ? candidates
                                      : (confirm_route_usable
                                             ? pond_fish(ctx, cfg, cf, confirmed_scene,
                                                         confirmed_route.feet,
                                                         confirmed_route.mask.view(),
                                                         /*confirming=*/true)
                                             : std::vector<FishShadow>{});
            if (!fast_still_direct) {
                filter_confirmed_wl(confirmed_fish, confirmed_scene, confirmed_route);
            }
            // 若复用旧场景未检出可达鱼，回退一次新鲜 segment_frame(cf) 防制动滑行后掩膜偏移误漏。
            if (reused_scene_on_motion_stop && confirmed_fish.empty()) {
                confirmed_scene = segment_frame(cf);
                confirmed_route = observe_pond_route(cf, heading, confirmed_scene);
                confirm_route_direct = (confirmed_route.status == RouteStatus::Follow);
                confirm_route_usable =
                    confirm_route_direct ||
                    (route.status == RouteStatus::Follow && pond_scene_water_valid(confirmed_scene)) ||
                    (tuning.allow_fish_during_turn && pond_scene_water_valid(confirmed_scene));
                if (!confirm_route_direct && confirm_route_usable) {
                    confirmed_route.feet = route.feet;
                    if (confirmed_route.mask.empty() && !route.mask.empty()) {
                        confirmed_route.mask = route.mask.clone();
                    }
                }
                if (confirm_route_usable) {
                    confirmed_fish = pond_fish(ctx, cfg, cf, confirmed_scene,
                                               confirmed_route.feet, confirmed_route.mask.view(),
                                               /*confirming=*/true);
                    filter_confirmed_wl(confirmed_fish, confirmed_scene, confirmed_route);
                }
            }
            const double base_match_r =
                (cfg.route_material == "white_line")
                    ? std::max(was_in_motion ? 180.0 : nav_profile.lock_radius_720, tuning.confirm_match_radius_720)
                    : (was_in_motion ? 180.0 : nav_profile.lock_radius_720);
            const double first_match_radius = base_match_r * ctx.mapper->scale();
            auto match_with_cluster_fallback = [&](const std::vector<FishShadow>& prev_list,
                                                   const std::vector<FishShadow>& cur_list,
                                                   double match_r) -> std::optional<FishShadow> {
                for (const auto& cand : prev_list) {
                    if (auto m = match_pond_fish_for_confirm(cand, cur_list, match_r, cfg.fishing.target_quality);
                        m.has_value()) {
                        return m;
                    }
                }
                // 多鱼扎堆时 match_pond_fish_impl 的 0.25*radius 歧义门控可能全返空：
                // 此时在同品质合法可达候选中选距原目标最近者，避免因鱼多反而 confirm_failed 丢鱼。
                const FishShadow* nearest = nullptr;
                double best_d = match_r;
                for (const auto& cand : prev_list) {
                    for (const auto& f : cur_list) {
                        if (f.is_gold != cand.is_gold) continue;
                        if (is_gold_only_quality(cfg.fishing.target_quality) && !f.is_gold) continue;
                        const double d = distance(center(f), center(cand));
                        if (d <= best_d) {
                            best_d = d;
                            nearest = &f;
                        }
                    }
                    if (nearest != nullptr) return *nearest;
                }
                return std::nullopt;
            };
            std::optional<FishShadow> locked;
            if (fast_still_direct) {
                locked = candidates.front();
            } else if (confirm_route_usable) {
                locked = match_with_cluster_fallback(candidates, confirmed_fish, first_match_radius);
            }
            // 动转静惯性偏大导致首帧未匹配，或停稳首帧单帧漏检时：
            // 保持静止 0.14s 再抓 cf2（白线模式下静止态 cf_n=0 也允许补抓 1 帧，杜绝单帧水纹遮挡误判 confirm_failed）。
            bool cf2_ran = false;
            bool cf2_changed = false;
            std::size_t cf2_fish_n = 0;
            const bool allow_cf2 =
                (!confirmed_fish.empty() || was_in_motion || cfg.route_material == "white_line");
            if (!locked && confirm_route_usable && allow_cf2 &&
                !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.45) {
                ctx.clock->sleep_s(0.14);
                if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                    auto confirm2 = ctx.frames->capture();
                    if (confirm2.ok() && frame_geometry_ok(ctx, confirm2.value.view(), geometry, safe) &&
                        !route_frame_changed(cf, confirm2.value.view()) &&
                        !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.30) {
                        ctx.clock->sleep_s(0.14);
                        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                            confirm2 = ctx.frames->capture();
                        }
                    }
                    if (confirm2.ok() && frame_geometry_ok(ctx, confirm2.value.view(), geometry, safe)) {
                        const auto cf2 = confirm2.value.view();
                        (void)poll_visit_request_passive(cf2);
                        if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
                        cf2_changed = route_frame_changed(cf, cf2);
                        if (cf2_changed && ctx.hud_probe->is_rod_equipped(cf2, *ctx.mapper)) {
                            cf2_ran = true;
                            auto scene2 = segment_frame(cf2);
                            auto route2 = observe_pond_route(cf2, heading, scene2);
                            const bool route2_direct = (route2.status == RouteStatus::Follow);
                            const bool route2_usable =
                                route2_direct || pond_scene_water_valid(scene2);
                            if (!route2_direct && route2_usable) {
                                route2.feet = confirmed_route.feet;
                                if (route2.mask.empty() && !confirmed_route.mask.empty()) {
                                    route2.mask = confirmed_route.mask.clone();
                                }
                            }
                            if (route2_usable) {
                                auto fish2 = pond_fish(
                                    ctx, cfg, cf2, scene2, route2.feet, route2.mask.view(),
                                    /*confirming=*/true);
                                if (!fish2.empty()) {
                                    const double c2_scale = ctx.mapper->scale();
                                    const double c2_s_safe = std::max(0.25, c2_scale);
                                    std::erase_if(fish2, [&](const FishShadow& f) {
                                        if (cfg.route_material == "white_line" && cfg.auto_lock_pitch &&
                                            locked_water_side != 0) {
                                            const double opp_dx_720 =
                                                -static_cast<double>(f.cx - route2.feet.x) *
                                                static_cast<double>(locked_water_side) / c2_s_safe;
                                            if (opp_dx_720 > hot_tuning.opposite_side_max_dx_720) return true;
                                        }
                                        return !wl_fish_reachable_effective(
                                            f, route2.feet, c2_scale, scene2, route2.mask.view());
                                    });
                                }
                                cf2_fish_n = fish2.size();
                                if (!confirmed_fish.empty()) {
                                    const double strict_radius = nav_profile.lock_radius_720 * ctx.mapper->scale();
                                    locked = match_with_cluster_fallback(confirmed_fish, fish2, strict_radius);
                                } else {
                                    locked = match_with_cluster_fallback(candidates, fish2, first_match_radius);
                                }
                                if (locked.has_value() || (confirmed_fish.empty() && !fish2.empty())) {
                                    confirm = std::move(confirm2);
                                    cf = confirm.value.view();
                                    confirmed_scene = std::move(scene2);
                                    confirmed_route = std::move(route2);
                                    confirm_route_direct = route2_direct;
                                    confirm_route_usable = route2_usable;
                                    confirmed_fish = fish2;
                                }
                            }
                        }
                    }
                }
            }
            // 停稳帧直接锁鱼兜底：当停稳帧仍存在合法可达鱼影，仅因制动惯性位移、鱼影微游或虚拟屏 cf2 未刷新导致
            // 旧框匹配失败时，直接锁定静止帧中最高分的合法鱼影，不再白白触发 confirm_failed 丢鱼。
            const bool allow_direct_fallback =
                was_in_motion || (cfg.route_material == "white_line" && tuning.direct_turn_to_fish_on_sight);
            if (!locked && allow_direct_fallback && confirm_route_usable && !confirmed_fish.empty()) {
                const double lock_now_s = ctx.clock->now_s();
                const double lock_scale = ctx.mapper->scale();
                fail_skip_zone.prune(lock_now_s);
                for (const auto& sf : confirmed_fish) {
                    if (cfg.route_material == "white_line" && !sf.is_gold &&
                        fish_score_pct(sf) < tuning.confirm_min_score) {
                        continue;
                    }
                    if (!wl_fish_reachable_effective(
                            sf, confirmed_route.feet, lock_scale, confirmed_scene, confirmed_route.mask.view())) {
                        continue;
                    }
                    const Point fpt = center(sf);
                    if (fail_skip_zone.remaining_s(fpt, sf.is_gold, lock_now_s, lock_scale) > 0.0) continue;
                    const auto dec = evaluate_pond_cast_gate_dry(
                        sf, confirmed_route.feet, confirmed_scene, confirmed_route.mask.view(), lock_scale);
                    if (dec.allowed) {
                        locked = sf;
                        PETIT_DBG_LOG(ctx, "[见鱼即停] 停稳帧直接锁定合法鱼影，避免偏移/静止误丢");
                        break;
                    }
                }
            }
            // 若动转静停稳后鱼影刚好因惯性滑出视野，沿反方向安全短回退 0.16s 补查一帧。
            if (!locked && was_in_motion && confirm_route_usable && confirmed_fish.empty() &&
                !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.60) {
                const double rev_ang = std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                if (!ray_hits_water(confirmed_scene.water.mask_small.view(), geometry, confirmed_route.feet,
                                    rev_ang, cur_scale, false) &&
                    stick.step_move(rev_ang, 0.72, 0.16, /*release_after=*/true)) {
                    if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                        ctx.clock->sleep_s(0.12);
                    }
                    if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                        auto rev_cap = ctx.frames->capture();
                        if (rev_cap.ok() && frame_geometry_ok(ctx, rev_cap.value.view(), geometry, safe) &&
                            ctx.hud_probe->is_rod_equipped(rev_cap.value.view(), *ctx.mapper)) {
                            auto rev_scene = segment_frame(rev_cap.value.view());
                            auto rev_route = observe_pond_route(rev_cap.value.view(), heading, rev_scene);
                            const bool rev_direct = (rev_route.status == RouteStatus::Follow);
                            const bool rev_usable = rev_direct || pond_scene_water_valid(rev_scene);
                            if (!rev_direct && rev_usable) {
                                rev_route.feet = confirmed_route.feet;
                                if (rev_route.mask.empty() && !confirmed_route.mask.empty()) {
                                    rev_route.mask = confirmed_route.mask.clone();
                                }
                            }
                            if (rev_usable) {
                                auto rev_fish = pond_fish(ctx, cfg, rev_cap.value.view(), rev_scene,
                                                          rev_route.feet, rev_route.mask.view(),
                                                          /*confirming=*/true);
                                const double rev_now_s = ctx.clock->now_s();
                                const double rev_scale = ctx.mapper->scale();
                                fail_skip_zone.prune(rev_now_s);
                                for (const auto& rf : rev_fish) {
                                    const Point fpt = center(rf);
                                    if (fail_skip_zone.remaining_s(fpt, rf.is_gold, rev_now_s, rev_scale) > 0.0) continue;
                                    const auto dec = evaluate_pond_cast_gate_dry(
                                        rf, rev_route.feet, rev_scene, rev_route.mask.view(), rev_scale);
                                    if (dec.allowed) {
                                        locked = rf;
                                        confirm = std::move(rev_cap);
                                        cf = confirm.value.view();
                                        confirmed_scene = std::move(rev_scene);
                                        confirmed_route = std::move(rev_route);
                                        confirm_route_direct = rev_direct;
                                        confirm_route_usable = rev_usable;
                                        confirmed_fish = std::move(rev_fish);
                                        PETIT_DBG_LOG(ctx, "[见鱼即停] 惯性滑出后短回退补查命中鱼影");
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
                if (locked && !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.3) {
                    PondConfirmedCastCtx cc{};
                    cc.locked = *locked;
                    cc.pond_det_s = pond_det_s;
                    cc.confirm = std::move(confirm);
                    cc.cf = cc.confirm.value.view();
                    cc.confirmed_scene = std::move(confirmed_scene);
                    cc.confirmed_route = std::move(confirmed_route);
                    cc.confirmed_fish = std::move(confirmed_fish);
                    cc.confirm_route_direct = confirm_route_direct;
                    cc.confirm_route_usable = confirm_route_usable;
                    return run_confirmed_fish_cast(ts, cc);
                }
            if (braked_by_water_watch) {
                water_watch_false_brake_until_s = ctx.clock->now_s() + tuning.water_watch_confirm_fail_cooldown_s;
            }
            if (const auto line = skip_audit.observe(
                    PondSkipAuditReason::ConfirmFailed, center(candidates.front()),
                    candidates.front().is_gold, ctx.clock->now_s(), ctx.mapper->scale());
                line.has_value() && ctx.log) {
                double min_d = std::numeric_limits<double>::infinity();
                for (const auto& f : confirmed_fish) {
                    min_d = std::min(min_d, distance(center(f), center(candidates.front())));
                }
                const std::string min_d_str =
                    std::isfinite(min_d) ? std::to_string(static_cast<int>(std::lround(min_d))) : "inf";
                const bool feet_wet =
                    mask_at(confirmed_scene.water.mask_small.view(), confirmed_scene.size, confirmed_route.feet);
                ctx.log(*line + " moving=" + (was_in_motion ? "1" : "0") +
                        " usable=" + (confirm_route_usable ? "1" : "0") +
                        " feet_wet=" + (feet_wet ? "1" : "0") +
                        " cf_n=" + std::to_string(confirmed_fish.size()) +
                        " cf2_ran=" + (cf2_ran ? "1" : "0") +
                        " cf2_chg=" + (cf2_changed ? "1" : "0") +
                        " cf2_n=" + std::to_string(cf2_fish_n) +
                        " min_d=" + min_d_str);
            }
            // 复用已完成的 confirm 帧场景分割与白线规划结果，消除回落巡逻时的冗余 ONNX 推理。
            cached_after_scene = std::move(confirmed_scene);
            if (confirm_route_direct) {
                cached_after_route = std::move(confirmed_route);
            }
        } else {
            if (!rod_equipped_cf) {
                ++confirm_drop_stats.rod_off;
            } else {
                ++confirm_drop_stats.unchanged;
            }
            {
                const Point c0 = center(candidates.front());
                PETIT_DBG_LOG(ctx, "[POND_DIAG][CONFIRM_DROP] reason=" +
                                       std::string(!rod_equipped_cf ? "rod_off" : "unchanged") +
                                       " moving=" + std::to_string(was_in_motion ? 1 : 0) +
                                       " cf_chg=" + std::to_string(cf_changed ? 1 : 0) +
                                       " rod_cf=" + std::to_string(rod_equipped_cf ? 1 : 0) +
                                       " cand=(" + std::to_string(c0.x) + "," + std::to_string(c0.y) +
                                       " sc=" + std::to_string(static_cast<int>(std::lround(fish_score_pct(candidates.front())))) + ")");
            }
        }
        after = std::move(confirm);
    }
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
