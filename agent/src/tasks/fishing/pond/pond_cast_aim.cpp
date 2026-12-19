#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

namespace petit::pond_internal {

PondFlow PondPatrolSession::run_confirmed_fish_cast(PondTickState& ts, PondConfirmedCastCtx& cc) {
    const double pond_det_s = cc.pond_det_s;
    (void)pond_det_s;
    auto& confirm = cc.confirm;
    auto& confirmed_scene = cc.confirmed_scene;
    auto& confirmed_route = cc.confirmed_route;
    auto& confirmed_fish = cc.confirmed_fish;

    auto fishing_metric = route_metrics.measure(RoutePhase::Fishing);
    const double pond_find_s = std::max(0.0, ctx.clock->now_s() - pond_find_t0);
    funnel.record_stage_s(FunnelStage::FindFish, pond_find_s);
    if (pond_nav_steps > 0) {
        funnel.record_stage_s(FunnelStage::PatrolNav, pond_nav_step_sum_s);
    }
    PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=pond find_ms=" +
                           std::to_string(static_cast<int>(std::lround(pond_find_s * 1000.0))) +
                           " nav_ms=" +
                           std::to_string(static_cast<int>(std::lround(pond_nav_step_sum_s * 1000.0))) +
                           " nav_steps=" + std::to_string(pond_nav_steps) +
                           " det_ms=" +
                           std::to_string(static_cast<int>(std::lround(pond_det_s * 1000.0))) +
                           " xy=(" + std::to_string(cc.locked.cx) + "," +
                           std::to_string(cc.locked.cy) + ")");
    pond_nav_step_sum_s = 0.0;
    pond_nav_steps = 0;
    ++out.fish_sighted;
    emit_fish_shot(ctx, "pond_fish_locked", cc.locked.is_gold ? "gold" : "normal", nullptr, &shot_throttle);
    PETIT_DBG_LOG(ctx, "[鱼塘锁鱼] pos=(" + std::to_string(center(cc.locked).x) + "," +
                           std::to_string(center(cc.locked).y) + ") gold=" +
                           std::to_string(cc.locked.is_gold ? 1 : 0) + " score=" +
                           std::to_string(static_cast<int>(std::lround(cc.locked.score * 100.0))));
    bool release_verified = false;
    bool saw_live_fish = false;
    double last_live_fish_t = -1e9;
    double confirmed_fish_t = ctx.clock->now_s();
    FishShadow tracked = cc.locked;
    Image last_live_frame = confirm.value.clone();
    Image pre_aim_frame = confirm.value.clone();
    // 修复 [M-07]：瞄准回调全程透传 confirmed_route.mask.view()，屏蔽路面暗斑；
    // 改用 match_pond_fish_for_confirm（允许 all/gold_priority 跨尺寸抖动）并放宽首帧重锁半径
    // 至 165px/跟踪 95px，避免预对准转身或鱼影游动导致 live 恒空触发“瞄准起始未检出真实鱼影”。
    bool live_miss_logged = false;
    auto live = [&](const ImageView& fv) -> std::vector<FishShadow> {
        if (ctx.should_stop() || elapsed(ctx, deadline) ||
            !frame_geometry_ok(ctx, fv, geometry, safe) ||
            !route_frame_changed(last_live_frame.view(), fv)) {
            return {};
        }
        last_live_frame = Image::from_view(fv);
        const auto fresh_scene = segment_frame(fv);
        const ImageView live_route_mask = fresh_scene.white_line_mask.empty()
                                              ? ImageView{}
                                              : fresh_scene.white_line_mask.view();
        const auto fresh_fish_raw = pond_fish(
            ctx, cfg, fv, fresh_scene, confirmed_route.feet,
            live_route_mask, /*confirming=*/true, /*live_aiming=*/true);
        // 白线模式同步过滤高位不可达远鱼（留 15px 缓冲防临界抖动），防止 live 跟踪切去追 y<175 远鱼撞 clamped。
        std::vector<FishShadow> fresh_fish;
        fresh_fish.reserve(fresh_fish_raw.size());
        const double min_live_cy =
            (cfg.route_material == "white_line" && tuning.wl_min_fish_cy_720 > 0.0)
                ? std::max(0.0, tuning.wl_min_fish_cy_720 - 15.0) * ctx.mapper->scale()
                : 0.0;
        for (const auto& f : fresh_fish_raw) {
            if (min_live_cy > 0.0 && static_cast<double>(f.cy) < min_live_cy) continue;
            fresh_fish.push_back(f);
        }
        const double live_radius = (saw_live_fish ? 95.0 : 165.0) * ctx.mapper->scale();
        auto same = match_pond_fish_for_confirm(
            tracked, fresh_fish, live_radius, cfg.fishing.target_quality);
        if (!same && !fresh_fish.empty()) {
            const FishShadow* nearest = nullptr;
            double best_d = 95.0 * ctx.mapper->scale();
            for (const auto& f : fresh_fish) {
                if (f.is_gold != tracked.is_gold) continue;
                const double d = distance(center(f), center(tracked));
                if (d <= best_d) {
                    best_d = d;
                    nearest = &f;
                }
            }
            // 白线模式：首次 live 尚未建立时（如预对准转身导致鱼影在屏幕上整体平移），放宽至 260px 就近重锁任意可达活鱼，
            // 避免 live 恒空空瞄 3.6s + 4.5s 取消收竿；一旦已锁定 live（saw_live_fish=true），严格维持 110px + 脚距门控防跨塘跳鱼。
            if (!nearest && cfg.route_material == "white_line") {
                const double cur_scale = ctx.mapper->scale();
                double best_alt_d = (saw_live_fish ? 110.0 : 260.0) * cur_scale;
                const double tracked_feet_d = distance(center(tracked), confirmed_route.feet);
                for (const auto& f : fresh_fish) {
                    if (cfg.fishing.target_quality == "gold_only" && !f.is_gold) continue;
                    if (!wl_fish_reachable_720(f, confirmed_route.feet, cur_scale, cfg, tuning)) {
                        continue;
                    }
                    if (saw_live_fish &&
                        distance(center(f), confirmed_route.feet) > tracked_feet_d + 35.0 * cur_scale) {
                        continue;
                    }
                    const double d = distance(center(f), center(tracked));
                    if (d <= best_alt_d) {
                        best_alt_d = d;
                        nearest = &f;
                    }
                }
            }
            if (nearest) same = *nearest;
        }
        if (!same) {
            if (!live_miss_logged) {
                live_miss_logged = true;
                PETIT_DBG_LOG(ctx, "[鱼塘live空] fresh_n=" + std::to_string(fresh_fish.size()) +
                                       " water_ok=" + std::to_string(pond_scene_water_valid(fresh_scene) ? 1 : 0) +
                                       " tracked=(" + std::to_string(tracked.cx) + "," + std::to_string(tracked.cy) + ")");
            }
            // 绝不把未通过距离/可达过滤的远端 fresh_fish 泄漏给 aim_and_cast，否则会直接跳追 200px 外不可达鱼触发 clamped。
            return {};
        }
        tracked = *same;
        saw_live_fish = true;
        last_live_fish_t = ctx.clock->now_s();
        confirmed_fish_t = last_live_fish_t;
        std::vector<FishShadow> ordered;
        ordered.reserve(fresh_fish.size());
        ordered.push_back(*same);
        for (const auto& f : fresh_fish) {
            if (f.cx == same->cx && f.cy == same->cy && f.is_gold == same->is_gold) continue;
            ordered.push_back(f);
        }
        return ordered;
    };
    auto authorize = [&](const ImageView& fv, Point bobber) {
        if (ctx.should_stop() || elapsed(ctx, deadline) ||
            !frame_geometry_ok(ctx, fv, geometry, safe)) {
            return false;
        }
        // 瞄准阶段角色原地未动，confirmed_scene 水面有效时直接复用（省去每次 HitCast 2×400ms 冗余 ONNX 分割），
        // 仅在 confirmed_scene 水面无效时回退现跑分割。
        const detail::PondSceneSegment owned_auth_scene =
            pond_scene_water_valid(confirmed_scene) ? detail::PondSceneSegment{} : segment_frame(fv);
        const detail::PondSceneSegment& fresh_scene =
            pond_scene_water_valid(confirmed_scene) ? confirmed_scene : owned_auth_scene;
        const ImageView auth_route_mask = fresh_scene.white_line_mask.empty()
                                              ? ImageView{}
                                              : fresh_scene.white_line_mask.view();
        const bool bobber_on_live_water =
            pond_scene_water_valid(fresh_scene) &&
            mask_at(fresh_scene.hud_valid.view(), fresh_scene.size, bobber) &&
            mask_at(fresh_scene.water.mask_small.view(), fresh_scene.size, bobber);
        if (!bobber_on_live_water) {
            PETIT_DBG_LOG(ctx, "[鱼塘放行拒收] unsafe_target bob=(" +
                                   std::to_string(bobber.x) + "," + std::to_string(bobber.y) + ")");
            return false;
        }
        // 实线白圈命中鱼头/鱼尾时距中心可达 45~65px，放宽至 72px 避免误取消真实白圈命中。
        const double auth_tol = 72.0 * ctx.mapper->scale();
        const auto fresh_fish = pond_fish(
            ctx, cfg, fv, fresh_scene, confirmed_route.feet,
            auth_route_mask, /*confirming=*/true, /*live_aiming=*/true);
        // 优先就近认领白圈正下方的同品质鱼影，避免多鱼池塘中 tracked 仍指向邻鱼导致误拒。
        std::optional<FishShadow> same;
        if (!fresh_fish.empty()) {
            const FishShadow* hit_any = nullptr;
            double best_bob_d = auth_tol;
            for (const auto& f : fresh_fish) {
                if (cfg.fishing.target_quality == "gold_only" && !f.is_gold) continue;
                const double d = distance(center(f), bobber);
                if (d <= best_bob_d) {
                    best_bob_d = d;
                    hit_any = &f;
                }
            }
            if (hit_any) same = *hit_any;
        }
        if (!same) {
            same = match_pond_fish_for_confirm(
                tracked, fresh_fish, (saw_live_fish ? 95.0 : 140.0) * ctx.mapper->scale(),
                cfg.fishing.target_quality);
        }
        // 首拍与基线帧/最近实采帧比对防冻结帧；首拍已通过后的 60ms 二次复核不再因静止白圈自拒。
        const bool frame_ok = release_verified ||
                              route_frame_changed(pre_aim_frame.view(), fv) ||
                              route_frame_changed(last_live_frame.view(), fv);
        const double now_auth_s = ctx.clock->now_s();
        const double bob_d = same ? distance(center(*same), bobber) : distance(center(tracked), bobber);
        const bool fresh_enough =
            (saw_live_fish && (now_auth_s - last_live_fish_t) <= 2.2) ||
            ((now_auth_s - confirmed_fish_t) <= 3.5);
        if (same && bob_d <= auth_tol) {
            tracked = *same;
            saw_live_fish = true;
            last_live_fish_t = now_auth_s;
            confirmed_fish_t = now_auth_s;
            release_verified = frame_ok;
        } else {
            // 实线白圈正压在暗色鱼影上方时，单帧鱼影检测易被白圈遮挡（多鱼池塘中可能只检出 200px+ 外的邻鱼）；
            // 若 ONNX 实线分类器已确认高亮实线且落点在实时有效水面内、近期有新鲜鱼影观测，允许遮挡放行（非仅钓金鱼时放宽至 260px）。
            const double occluded_tol =
                cfg.fishing.use_onnx
                    ? ((cfg.fishing.target_quality == "gold_only" ? 185.0 : 260.0) * ctx.mapper->scale())
                    : auth_tol;
            release_verified = fresh_enough && bob_d <= occluded_tol && frame_ok;
        }
        if (!release_verified) {
            PETIT_DBG_LOG(ctx, "[鱼塘放行拒收] same=" + std::to_string(same ? 1 : 0) +
                                   " d=" + std::to_string(static_cast<int>(std::lround(bob_d))) +
                                   " frame_ok=" + std::to_string(frame_ok ? 1 : 0) +
                                   " saw_live=" + std::to_string(saw_live_fish ? 1 : 0) +
                                   " age_ms=" + std::to_string(static_cast<int>(std::lround((now_auth_s - confirmed_fish_t) * 1000.0))));
        }
        return release_verified;
    };
    // 预对准短推左摇杆后角色仅原地小幅转向，水面掩膜基本不变：
    // 直接复用已有的 confirmed_scene 跑鱼影检测（省去 1~2 次 400ms inland_seg_v7 推理），
    // 仅当 confirmed_scene 水面无效时才回退重跑分割。
    auto reacquire_after_align = [&](bool force_resegment = false) {
        const bool reuse_scene = !force_resegment && pond_scene_water_valid(confirmed_scene);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (ctx.should_stop() || elapsed(ctx, deadline)) return;
            auto post = frames.capture();
            if (!post.ok() || !frame_geometry_ok(ctx, post.value.view(), geometry, safe)) return;
            const auto post_fv = post.value.view();
            if (!reuse_scene) {
                auto post_scene = segment_frame(post_fv);
                auto post_route = observe_pond_route(post_fv, heading, post_scene);
                const bool post_direct = (post_route.status == RouteStatus::Follow);
                const bool post_usable = post_direct || pond_scene_water_valid(post_scene);
                if (!post_usable) return;
                if (!post_direct) {
                    post_route.feet = confirmed_route.feet;
                    if (post_route.mask.empty() && !confirmed_route.mask.empty()) {
                        post_route.mask = confirmed_route.mask.clone();
                    }
                }
                confirmed_scene = std::move(post_scene);
                confirmed_route = std::move(post_route);
            }
            const auto post_fish_raw = pond_fish(
                ctx, cfg, post_fv, confirmed_scene, confirmed_route.feet,
                confirmed_route.mask.view(), /*confirming=*/true);
            last_live_frame = post.value.clone();
            pre_aim_frame = post.value.clone();
            std::vector<FishShadow> post_fish;
            post_fish.reserve(post_fish_raw.size());
            const double re_scale = ctx.mapper->scale();
            for (const auto& f : post_fish_raw) {
                if (wl_fish_reachable_720(f, confirmed_route.feet, re_scale, cfg, tuning)) {
                    post_fish.push_back(f);
                }
            }
            if (!post_fish.empty()) {
                confirmed_fish = post_fish;
                const double re_r = (cfg.route_material == "white_line" ? 240.0 : 160.0) * re_scale;
                auto rematched = match_pond_fish_for_confirm(
                    tracked, post_fish, re_r, cfg.fishing.target_quality);
                if (!rematched) {
                    const FishShadow* nearest = nullptr;
                    double best_d = re_r;
                    for (const auto& f : post_fish) {
                        const double d = distance(center(f), center(tracked));
                        if (d < best_d) {
                            best_d = d;
                            nearest = &f;
                        }
                    }
                    if (nearest) rematched = *nearest;
                }
                if (rematched) {
                    const Point old_pt = center(tracked);
                    tracked = *rematched;
                    confirmed_fish_t = ctx.clock->now_s();
                    detail::emit_info(
                        ctx, "预对准后刷新鱼影坐标 (" + std::to_string(old_pt.x) + "," +
                                 std::to_string(old_pt.y) + ")->(" + std::to_string(tracked.cx) +
                                 "," + std::to_string(tracked.cy) + ")");
                }
                return;
            }
            if (attempt == 0 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                ctx.clock->sleep_s(0.10);
            }
        }
        detail::emit_info(ctx, "预对准后两帧未复检到鱼影，沿用原坐标继续瞄准");
    };
    // 按下抛竿前检查角色身体朝向与目标鱼影夹角：超过 ±45° 时仅做原地短推转向（禁止后退以免脱离白线），
    // 避免背对水域按下抛竿导致落点圈刷在白砖路面上全程零检出（aim_cancelled）。
    auto angle_rad_to_screen_deg = [](double angle_rad) {
        double deg = (angle_rad + std::numbers::pi * 0.5) * (180.0 / std::numbers::pi);
        while (deg > 180.0) deg -= 360.0;
        while (deg < -180.0) deg += 360.0;
        return deg;
    };
    const double body_heading_deg = angle_rad_to_screen_deg(last_move_angle);
    const double fish_turn_ang = std::atan2(
        static_cast<double>(center(tracked).y - confirmed_route.feet.y),
        static_cast<double>(center(tracked).x - confirmed_route.feet.x));
    double turn_diff_deg = angle_rad_to_screen_deg(fish_turn_ang) - body_heading_deg;
    while (turn_diff_deg > 180.0) turn_diff_deg -= 360.0;
    while (turn_diff_deg < -180.0) turn_diff_deg += 360.0;
    // 鱼塘见鱼面向水体分档转向：仅在偏角 >28° 时原地短推转向面向鱼影；
    // 若因此停在宽砖道中轴触发红球，由红球重试分支的贴岸步（420ms@0.72）精准处理，
    // 避免首竿盲步移动过大把鱼影推出视野（v61 实测 aim_cancelled 暴增）。
    bool aligned_pushed = false;
    if (cfg.route_material == "white_line" && tuning.direct_turn_to_fish_on_sight) {
        const double abs_diff = std::abs(turn_diff_deg);
        if (abs_diff > 28.0) {
            const double base_mag = std::clamp(tuning.turn_to_fish_mag, 0.35, 0.85);
            const double turn_mag = abs_diff > 125.0
                                        ? std::max(base_mag, 0.65)
                                        : (abs_diff > 75.0 ? std::max(base_mag, 0.58)
                                                           : std::clamp(base_mag, 0.42, 0.70));
            const double turn_dur = abs_diff > 125.0 ? 0.220 : (abs_diff > 75.0 ? 0.175 : 0.085);
            const double settle_s = abs_diff > 125.0 ? 0.14 : (abs_diff > 75.0 ? 0.12 : 0.10);
            if (stick.step_move(fish_turn_ang, turn_mag, turn_dur, /*release_after=*/true)) {
                aligned_pushed = true;
                if (!ctx.should_stop()) ctx.clock->sleep_s(settle_s);
                detail::emit_info(
                    ctx, std::string("见鱼摇杆分档转向面向水体（偏角 ") +
                             std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                             "°, " + std::to_string(static_cast<int>(std::lround(turn_dur * 1000.0))) +
                             "ms@" + std::to_string(turn_mag).substr(0, 4) + "）");
            }
        }
    } else if (cfg.route_material == "white_line" && std::abs(turn_diff_deg) > 115.0) {
        if (stick.step_move(fish_turn_ang, 0.65, 0.235, /*release_after=*/true)) {
            aligned_pushed = true;
            if (!ctx.should_stop()) ctx.clock->sleep_s(0.16);
            detail::emit_info(ctx, "按下抛竿前大偏角 " +
                                       std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                                       "° 一步到位转向（235ms@0.65 面向鱼影）");
        }
    } else {
        // 鱼塘巡逻/转视角后 last_move_angle 往往不再等于角色真实朝向，开竿前强制短推左摇杆面向鱼影；
        // 若刚刚在同一站位抛竿上鱼且未移动，角色已面朝鱼塘，仅在偏角超出 ±45° 时补转向。
        const auto pre_align = ensure_body_facing_fish_before_cast(
            ctx, stick, center(tracked), body_heading_deg,
            /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false,
            /*force_align=*/!last_cast_released_here);
        aligned_pushed = pre_align.aligned_pushed;
    }
    if (aligned_pushed) {
        last_move_angle = fish_turn_ang;
        reacquire_after_align();
    }
    // 对齐统一签名 ([H-02])：第 13 参 local_fish_detect_fn 传空，第 14 参传 authorize；
    // 统一主瞄准 / 红球重试 / 同屏次优鱼影重试的瞄准调用、耗时统计与跳过区审计。
    auto invoke_pond_aim = [&](double base_timeout_s, double& out_budget_s) -> AimCastOutcome {
        out_budget_s = std::min(fast_aim_window.timeout_s(tracked, geometry, base_timeout_s),
                                deadline - ctx.clock->now_s());
        return aim_and_cast_reticle_guarded(
            ctx, center(tracked), 0.2, out_budget_s, true, true, OceanSide::None, false, {},
            live, std::nullopt, cfg.fishing.cast_strategy, {}, authorize, cfg.fishing.use_onnx);
    };
    auto reset_live_aim_state = [&]() {
        release_verified = false;
        saw_live_fish = false;
        last_live_fish_t = -1e9;
        confirmed_fish_t = ctx.clock->now_s();
    };
    auto record_aim_cancel_skip = [&](Point cancelled_pt, Point extra_fish_pt,
                                      const char* shot_tag, const char* audit_tag) {
        emit_cast_shot(ctx, "pond_aim_cancelled", shot_tag, nullptr, &shot_throttle);
        const double cancel_now_s = ctx.clock->now_s();
        const double sc = ctx.mapper->scale();
        fail_skip_zone.add(cancelled_pt, tracked.is_gold, cancel_now_s, sc);
        if (extra_fish_pt.x > 0 && extra_fish_pt.y > 0 && distance(extra_fish_pt, cancelled_pt) > 20.0 * sc) {
            fail_skip_zone.add(extra_fish_pt, tracked.is_gold, cancel_now_s, sc);
        }
        if (const auto line = audit_tag
                                  ? skip_audit.observe(PondSkipAuditReason::AimCancelled, cancelled_pt,
                                                       tracked.is_gold, cancel_now_s, sc, audit_tag)
                                  : skip_audit.observe(PondSkipAuditReason::AimCancelled, cancelled_pt,
                                                       tracked.is_gold, cancel_now_s, sc);
            line.has_value() && ctx.log) {
            ctx.log(*line);
        }
    };

    const double aim_t0 = ctx.clock->now_s();
    double aim_budget_s = 0.0;
    auto aim = invoke_pond_aim(5.5, aim_budget_s);
    // 若首轮仍触发红球无效态/拒抛（如站在 90° 砖角或背水转身未到位），
    // 白线模式结合水面掩膜与鱼影投影择优沿白线顺/逆切向侧移脱角，再强扭矩面向鱼影重检并重试。
    if (!aim.cast_released &&
        !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
        (aim.invalid_knob_early_abort || aim.status == AimCastStatus::CastRejected) &&
        deadline - ctx.clock->now_s() >= 1.5) {
        bool is_corner_red = false;
        if (cfg.route_material == "white_line" && tuning.corner_red_sidestep_ms > 0) {
            const double sidestep_s =
                std::clamp(static_cast<double>(tuning.corner_red_sidestep_ms) * 0.001, 0.08, 0.35);
            const double fwd_ang = heading;
            const double bwd_ang = std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
            const bool fwd_wet = ray_hits_water(
                confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                confirmed_route.feet, fwd_ang, ctx.mapper->scale(), /*include_far_probe=*/true);
            const bool bwd_wet = ray_hits_water(
                confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                confirmed_route.feet, bwd_ang, ctx.mapper->scale(), /*include_far_probe=*/true);
            // 仅在真正 90° 砖角（前后仅一侧有水）时沿白线侧移脱角；
            // 直线宽砖道上红球多因角色站位离水缘石坎尚差 1–2 步，侧移无效，应直接大步贴岸。
            if (fwd_wet != bwd_wet) {
                is_corner_red = true;
                const double sidestep_ang = fwd_wet ? bwd_ang : fwd_ang;
                if (stick.step_move(sidestep_ang, 0.62, sidestep_s, /*release_after=*/true)) {
                    if (!ctx.should_stop()) ctx.clock->sleep_s(0.10);
                    detail::emit_info(ctx, std::string("红球早停沿白线") + (fwd_wet ? "退步脱角" : "顺行脱角") +
                                               "侧移 " + std::to_string(tuning.corner_red_sidestep_ms) + "ms");
                }
            }
        }
        const double turn_ang = std::atan2(
            static_cast<double>(center(tracked).y - confirmed_route.feet.y),
            static_cast<double>(center(tracked).x - confirmed_route.feet.x));
        const double retry_mag = cfg.route_material == "white_line"
                                     ? (is_corner_red ? std::max(0.60, std::clamp(tuning.turn_to_fish_mag, 0.45, 0.72)) : 0.72)
                                     : 0.62;
        const double retry_dur_s = (cfg.route_material == "white_line") ? (is_corner_red ? 0.22 : 0.42) : 0.24;
        if (stick.step_move(turn_ang, retry_mag, retry_dur_s, /*release_after=*/true)) {
            if (!ctx.should_stop()) ctx.clock->sleep_s(0.14);
            detail::emit_info(ctx, "红球早停二次强对准，推左摇杆 " +
                                       std::to_string(static_cast<int>(std::lround(retry_dur_s * 1000.0))) + "ms@" +
                                       std::to_string(retry_mag).substr(0, 4) +
                                       (is_corner_red ? " 脱角面向鱼影" : " 贴近水缘石坎面对鱼影"));
            last_move_angle = turn_ang;
            reacquire_after_align(/*force_resegment=*/true);
            reset_live_aim_state();
            double retry_budget_s = 0.0;
            aim = invoke_pond_aim(5.5, retry_budget_s);
        }
    }
    const double aim_elapsed_s = ctx.clock->now_s() - aim_t0;
    fast_aim_window.observe(tracked, geometry, aim.cast_released && aim.hit_fish,
                            !aim.cast_released && aim_elapsed_s >= aim_budget_s * 0.90, aim_elapsed_s);
    if (!aim.cast_released && !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
        aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed) {
        detail::emit_info(
            ctx, "[鱼塘瞄准诊断] status=" + std::to_string(static_cast<int>(aim.status)) +
                     " ms=" + std::to_string(static_cast<int>(std::lround(aim_elapsed_s * 1000.0))) +
                     " knob_red=" + std::to_string(aim.invalid_knob_early_abort ? 1 : 0) +
                     " clamped=" + std::to_string(aim.clamped ? 1 : 0) +
                     " saw_live=" + std::to_string(saw_live_fish ? 1 : 0) +
                     " bob=(" + std::to_string(aim.final_bobber.x) + "," + std::to_string(aim.final_bobber.y) +
                     ") fish=(" + std::to_string(aim.final_fish.x) + "," + std::to_string(aim.final_fish.y) + ")");
        detail::emit_warn(ctx, "[鱼塘瞄准取消] 首次瞄准未抛竿，已加入跳过区");
        record_aim_cancel_skip(center(tracked), aim.final_fish, "primary", nullptr);
    }
    // #578 瞄准取消后原地单次切换另一条安全鱼影（屏蔽原目标 65px 半径，防盲目重瞄死循环）；
    // 若刚因站位红球早停连败两次（invalid_knob_early_abort），说明当前砖角/栏杆站位不可出竿，直接跳过原地换鱼继续巡逻。
    if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
        aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed &&
        !aim.stamina_exhausted && !aim.invalid_knob_early_abort &&
        deadline - ctx.clock->now_s() >= 0.5) {
        const Point cancelled_pt = center(tracked);
        const double alt_scale = ctx.mapper->scale();
        const double skip_r = 65.0 * alt_scale;
        const double alt_now_s = ctx.clock->now_s();
        // 白线模式先抓一帧实时复检次优鱼影，避免复用 5s 前旧列表对已游走鱼影空瞄 6s+。
        std::vector<FishShadow> alt_pool = confirmed_fish;
        if (cfg.route_material == "white_line") {
            alt_pool.clear();
            if (auto alt_cap = ctx.frames->capture();
                alt_cap.ok() && frame_geometry_ok(ctx, alt_cap.value.view(), geometry, safe)) {
                alt_pool = pond_fish(ctx, cfg, alt_cap.value.view(), confirmed_scene,
                                     confirmed_route.feet, confirmed_route.mask.view(), /*confirming=*/true);
            }
        }
        const FishShadow* alt_fish = nullptr;
        for (const auto& cand : alt_pool) {
            if (distance(center(cand), cancelled_pt) <= skip_r ||
                !wl_fish_reachable_720(cand, confirmed_route.feet, alt_scale, cfg, tuning) ||
                fail_skip_zone.contains(center(cand), cand.is_gold, alt_now_s, alt_scale) ||
                !is_safe_target(confirmed_scene, *ctx.mapper, confirmed_route.feet, center(cand),
                                confirmed_route.mask.view())) {
                continue;
            }
            alt_fish = &cand;
            break;
        }
        if (alt_fish != nullptr) {
            tracked = *alt_fish;
            reset_live_aim_state();
            detail::emit_info(ctx, "鱼塘首条鱼瞄准取消，原地切换同屏次优鱼影重试一次");
            const auto alt_align = ensure_body_facing_fish_before_cast(
                ctx, stick, center(tracked), angle_rad_to_screen_deg(last_move_angle),
                /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false, /*force_align=*/true);
            if (alt_align.aligned_pushed) {
                last_move_angle = std::atan2(
                    static_cast<double>(center(tracked).y - confirmed_route.feet.y),
                    static_cast<double>(center(tracked).x - confirmed_route.feet.x));
                reacquire_after_align();
            }
            const double alt_t0 = ctx.clock->now_s();
            double alt_budget_s = 0.0;
            aim = invoke_pond_aim((cfg.route_material == "white_line") ? 3.6 : 5.5, alt_budget_s);
            const double alt_elapsed_s = ctx.clock->now_s() - alt_t0;
            fast_aim_window.observe(tracked, geometry, aim.cast_released && aim.hit_fish,
                                    !aim.cast_released && alt_elapsed_s >= alt_budget_s * 0.90, alt_elapsed_s);
            if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
                aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed) {
                detail::emit_warn(ctx, "[鱼塘瞄准取消] 次优鱼影换鱼重试仍未抛竿，elapsed=" +
                                           std::to_string(static_cast<int>(std::lround(alt_elapsed_s * 1000.0))) +
                                           "ms hit=" + std::to_string(aim.hit_fish ? 1 : 0) +
                                           " clamped=" + std::to_string(aim.clamped ? 1 : 0) +
                                           " bob=(" + std::to_string(aim.final_bobber.x) + "," +
                                           std::to_string(aim.final_bobber.y) + ") fish=(" +
                                           std::to_string(aim.final_fish.x) + "," + std::to_string(aim.final_fish.y) + ")");
                record_aim_cancel_skip(center(tracked), Point{}, "alt_retry", "alt_retry");
            }
        }
    }
    fishing_last_tick = true;
    skip_search_once = !aim.cast_released;
    last_cast_released_here = aim.cast_released;
    has_prev_route = false;
    if (frames.failed()) return PondFlow::BreakLoop;
    if (ctx.should_stop() || aim.status == AimCastStatus::Stopped) return PondFlow::BreakLoop;
    if (aim.status == AimCastStatus::CaptureFailed) {
        fail("pond_aim_capture", "瞄准时截屏失败");
        return PondFlow::BreakLoop;
    }
    if (!aim.cast_released && pond_scene_water_valid(confirmed_scene)) {
        // 安全边界：移动端鱼塘瞄准取消后仅做原地单次换鱼与靠岸方位日志提示，
        // 有意不向水边盲目移动以避免涉水或脱线；choose_pond_shore_approach 仅标注纯横移倾向。
        const auto approach = detail::choose_pond_shore_approach(
            confirmed_route.feet, center(tracked), ctx.mapper->scale());
        if (const auto cancel_hint = detail::infer_pond_cancel_hint(
                confirmed_scene.water.mask_small.view(), geometry, confirmed_route.feet,
                center(tracked));
            cancel_hint.has_value()) {
            const int deg = static_cast<int>(std::lround(*cancel_hint * 180.0 / std::numbers::pi));
            detail::emit_info(
                ctx,
                std::string("鱼塘瞄准取消，记录靠岸水线方位提示 (") + std::to_string(deg) +
                    "°" + ((approach.left || approach.right) && !approach.forward ? "，侧方纯横移" : "") +
                    ")");
        }
    }

    return run_pond_reel_and_post(ts, cc, aim, release_verified, tracked, aim_elapsed_s);
}

} // namespace petit::pond_internal
