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
        strategy == CastStrategy::AdaptiveFlick || strategy == CastStrategy::IndependentReticle) {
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
    auto candidates = allow_fish_search
                          ? pond_fish(ctx, cfg, frame, scene, route.feet, route.mask.view(), /*confirming=*/false)
                          : std::vector<FishShadow>{};
    const double pond_det_s = std::max(0.0, ctx.clock->now_s() - pond_det_t0);
    if (allow_fish_search) {
        funnel.record_stage_s(FunnelStage::Recognition, pond_det_s);
    }
    skip_search_once = false;
    if (early_water_fish_braked) {
        if (candidates.empty()) {
            // 轻量水体提前刹停未在全量找鱼中检出鱼影时，短冷却防止静态水纹/反光引发高频误刹。
            water_watch_false_brake_until_s = ctx.clock->now_s() + tuning.water_watch_false_brake_cooldown_s;
        }
        early_water_fish_braked = false;
    }
    if (!candidates.empty()) {
        const double gate_now_s = ctx.clock->now_s();
        const double gate_scale = ctx.mapper->scale();
        fail_skip_zone.prune(gate_now_s);
        const ImageView gate_water = scene.water.mask_small.view();
        PondCastGateDecision first_reject{};
        bool has_reject = false;
        std::erase_if(candidates, [&](const FishShadow& fish) {
            const Point fpt = center(fish);
            const bool reachable_wl =
                wl_fish_reachable_720(fish, route.feet, gate_scale, cfg, tuning) ||
                (chain_ready_now &&
                 (distance(fpt, route.feet) / std::max(0.25, gate_scale) <= tuning.wl_max_fish_dist_720 + 25.0));
            if (!reachable_wl) {
                cast_gate_stats.record(PondCastGateReason::TooFar);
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
                if (const auto line = skip_audit.observe(
                        PondSkipAuditReason::FilterSkipZone, fpt, fish.is_gold, gate_now_s, gate_scale,
                        "剩余 " + std::to_string(static_cast<int>(std::lround(skip_left))) + "s");
                    line.has_value() && ctx.log) {
                    ctx.log(*line);
                }
                return true;
            }
            const auto dec = evaluate_pond_cast_gate(
                fish, geometry, route.feet, gate_water, gate_scale,
                locked_water_side, water_edge_enabled);
            cast_gate_stats.record(dec.reason);
            if (!dec.allowed) {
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
        if (inner_bank_enabled && inner_bank_route.inward != 0 && pond_scene_water_valid(scene) &&
            candidates.size() > 1) {
            const std::string bank_q =
                (cfg.fishing.target_quality == "gold_first" || cfg.fishing.target_quality == "gold")
                    ? "gold_priority"
                    : cfg.fishing.target_quality;
            candidates = order_fish_along_inner_bank(
                candidates, scene.water.mask_small.view(), geometry,
                inner_bank_route.inward, bank_q, ctx.mapper->scale());
        } else if (tuning.prefer_closest_fish && candidates.size() > 1) {
            const bool gold_priority =
                (cfg.fishing.target_quality == "gold_first" ||
                 cfg.fishing.target_quality == "gold_only" ||
                 cfg.fishing.target_quality == "gold");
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
        if (candidates.empty() && has_reject && ctx.log) {
            if (gate_now_s - last_cast_gate_log_s >= 2.5) {
                last_cast_gate_log_s = gate_now_s;
                ctx.log(std::string("【出杆可达门控】本帧候选鱼影均不可达，继续沿岸推进（原因=") +
                        pond_cast_gate_reason_name(first_reject.reason) +
                        (first_reject.detail.empty() ? "" : ("，" + first_reject.detail)) + "）");
            }
        }
    }
    ts.cached_after_scene.reset();
    ts.cached_after_route.reset();
    if (!candidates.empty()) {
        const bool was_in_motion = stick.is_move_held() || stick.is_camera_held();
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        low_texture_steps = 0;
        const double scan_elapsed_s = std::max(0.0, ctx.clock->now_s() - pond_det_t0);
        const double confirm_wait_s = was_in_motion
                                          ? tuning.confirm_settle_moving_s
                                          : std::min(tuning.confirm_settle_still_s,
                                                     compute_pond_chain_recheck_delay_s(
                                                         scan_elapsed_s, cfg.fishing.cast_strategy));
        ctx.clock->sleep_s(confirm_wait_s);
        if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
        auto confirm = ctx.frames->capture();
        if (ctx.should_stop()) return PondFlow::BreakLoop;
        if (!confirm.ok() || !frame_geometry_ok(ctx, confirm.value.view(), geometry, safe)) {
            fail("pond_capture", "找鱼复核失败或显示区域发生变化");
            return PondFlow::BreakLoop;
        }
        auto cf = confirm.value.view();
        if (route_frame_changed(frame, cf) && ctx.hud_probe->is_rod_equipped(cf, *ctx.mapper)) {
            const bool fast_still_direct =
                cfg.route_material == "white_line" &&
                is_v037_or_newer(cfg.fishing.cast_strategy) &&
                (tuning.direct_turn_to_fish_on_sight ||
                 (!was_in_motion && tuning.skip_confirm_when_still)) &&
                (candidates.front().is_gold ||
                 fish_score_pct(candidates.front()) >= tuning.confirm_min_score);
            detail::PondSceneSegment confirmed_scene{};
            LineObservation confirmed_route{};
            if (fast_still_direct) {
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
            auto confirmed_fish = fast_still_direct
                                      ? candidates
                                      : (confirm_route_usable
                                             ? pond_fish(ctx, cfg, cf, confirmed_scene,
                                                         confirmed_route.feet,
                                                         confirmed_route.mask.view(),
                                                         /*confirming=*/true)
                                             : std::vector<FishShadow>{});
            if (!fast_still_direct && !confirmed_fish.empty()) {
                const double c_scale = ctx.mapper->scale();
                std::erase_if(confirmed_fish, [&](const FishShadow& f) {
                    return !wl_fish_reachable_720(f, confirmed_route.feet, c_scale, cfg, tuning);
                });
            }
            const double base_match_r =
                (cfg.route_material == "white_line")
                    ? std::max(was_in_motion ? 180.0 : nav_profile.lock_radius_720, tuning.confirm_match_radius_720)
                    : (was_in_motion ? 180.0 : nav_profile.lock_radius_720);
            const double first_match_radius = base_match_r * ctx.mapper->scale();
            std::optional<FishShadow> locked;
            if (fast_still_direct) {
                locked = candidates.front();
            } else if (confirm_route_usable) {
                for (const auto& cand : candidates) {
                    locked = match_pond_fish_for_confirm(
                        cand, confirmed_fish, first_match_radius, cfg.fishing.target_quality);
                    if (locked.has_value()) break;
                }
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
                                    std::erase_if(fish2, [&](const FishShadow& f) {
                                        return !wl_fish_reachable_720(f, route2.feet, c2_scale, cfg, tuning);
                                    });
                                }
                                cf2_fish_n = fish2.size();
                                if (!confirmed_fish.empty()) {
                                    const double strict_radius = nav_profile.lock_radius_720 * ctx.mapper->scale();
                                    for (const auto& prev_f : confirmed_fish) {
                                        locked = match_pond_fish_for_confirm(
                                            prev_f, fish2, strict_radius, cfg.fishing.target_quality);
                                        if (locked.has_value()) break;
                                    }
                                } else {
                                    for (const auto& cand : candidates) {
                                        locked = match_pond_fish_for_confirm(
                                            cand, fish2, first_match_radius, cfg.fishing.target_quality);
                                        if (locked.has_value()) break;
                                    }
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
                const ImageView lock_water = confirmed_scene.water.mask_small.view();
                for (const auto& sf : confirmed_fish) {
                    if (cfg.route_material == "white_line" && !sf.is_gold &&
                        fish_score_pct(sf) < tuning.confirm_min_score) {
                        continue;
                    }
                    if (!wl_fish_reachable_720(sf, confirmed_route.feet, lock_scale, cfg, tuning)) {
                        continue;
                    }
                    const Point fpt = center(sf);
                    if (fail_skip_zone.remaining_s(fpt, sf.is_gold, lock_now_s, lock_scale) > 0.0) continue;
                    const auto dec = evaluate_pond_cast_gate(
                        sf, geometry, confirmed_route.feet, lock_water, lock_scale,
                        locked_water_side, water_edge_enabled);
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
                                const ImageView rev_water = rev_scene.water.mask_small.view();
                                for (const auto& rf : rev_fish) {
                                    const Point fpt = center(rf);
                                    if (fail_skip_zone.remaining_s(fpt, rf.is_gold, rev_now_s, rev_scale) > 0.0) continue;
                                    const auto dec = evaluate_pond_cast_gate(
                                        rf, geometry, rev_route.feet, rev_water, rev_scale,
                                        locked_water_side, water_edge_enabled);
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
            if (early_water_fish_braked) {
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
        }
        after = std::move(confirm);
    }
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
