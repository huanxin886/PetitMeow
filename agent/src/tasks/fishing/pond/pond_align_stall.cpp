#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>

namespace petit::pond_internal {

PondFlow PondPatrolSession::run_align_and_stall_step(PondTickState& ts) {
    const ImageView frame = ts.frame;
    const auto& frame_rod_equipped = ts.frame_rod_equipped;
    auto& scene = ts.scene;
    auto& route = ts.route;
    auto& scene_water_view = ts.scene_water_view;
    auto& cur_scale = ts.cur_scale;
    auto& cur_feet = ts.cur_feet;
    auto& guiding_back = ts.guiding_back;
    auto& canopy_coasting = ts.canopy_coasting;
    auto& bypass_step_active = ts.bypass_step_active;
    (void)guiding_back;
    (void)canopy_coasting;

    // 在执行 ~350-500ms 重型 inland_seg 之前，先用上一帧水体掩膜跑 ~5-15ms 轻量水体鱼影算法：
    // 若正在正常巡航且水面已出现可达鱼影，立刻松杆刹停，避免边跑边分割导致 180-250px 过冲丢鱼；
    // 处于回线恢复中（guide_back_steps > 0）时默认先完成回线，可通过热重载配置调整。
    if (stick.is_move_held() && !skip_search_once &&
        (tuning.water_watch_during_guide_back || guide_back_steps == 0) &&
        last_valid_water_scene.has_value() &&
        water_watch_sees_fish(frame, *last_valid_water_scene, last_valid_route_mask.view(),
                              route_feet(*ctx.mapper))) {
        release_sprint_hold(TouchReleaseReason::Interact);
        early_water_fish_braked = true;
        PETIT_DBG_LOG(ctx, "[水体连续找鱼] 分割前命中水中鱼影，立即松杆刹停");
    }

    // budget == 1 严守串行：每帧先 1 核跑 4 类 inland_seg 拿到白线、水域与耕土，达标后再串行跑 fish_det。
    ts.scene = segment_frame(frame);
    ts.route = observe_pond_route(frame, heading, ts.scene);
    ts.scene_water_view = pond_scene_water_valid(ts.scene) ? ts.scene.water.mask_small.view() : ImageView{};
    cache_water_scene(ts.scene, ts.route.mask.view());
    ts.cur_scale = ctx.mapper->scale();
    ts.cur_feet = route_feet(*ctx.mapper);
    // 屏幕视角对齐水域（路线仍跟随白线）：开局首次或巡逻拐角水面偏离中轴时水平转镜面向池塘，
    // 同步按 -rot_rad 旋转内部 heading 以保持沿白线方向连续性，避免侧身撞向陆地突起石头或鱼影出框。
    const double cam_align_now = ctx.clock->now_s();
    const bool want_water_cam_align =
        cfg.auto_lock_pitch && cfg.fishing.use_onnx && !scene_water_view.empty() &&
        !need_stall_reseat && !need_stall_bypass_plan &&
        stall_bypass_remaining == 0 && stall_heal_stage == StallHealStage::None &&
        (need_water_cam_realign ||
         (!stick.is_multitouch() && (cam_align_now - last_water_cam_align_s) >= 1.5));
    if (want_water_cam_align) {
        const int max_passes = need_water_cam_realign ? 3 : 1;
        const double deadband_deg = moved ? (need_water_cam_realign ? 22.0 : 24.0) : 15.0;
        const double max_step_dx = need_water_cam_realign ? 220.0 : 140.0;
        const double deg_per_px = stick.effective_deg_per_camera_px720();
        const double feet_x_720 = static_cast<double>(cur_feet.x) / std::max(0.25, cur_scale);
        const double feet_y_720 = static_cast<double>(cur_feet.y) / std::max(0.25, cur_scale);
        bool turned_any = false;
        ImageView align_water = scene_water_view;
        detail::PondSceneSegment align_scene_buf{};
        Image align_frame_buf;
        for (int pass = 0; pass < max_passes && !ctx.should_stop() && !elapsed(ctx, deadline); ++pass) {
            const auto wc = compute_weighted_water_centroid_720(
                align_water, geometry, cur_scale, feet_x_720, feet_y_720);
            if (!wc.has_value()) break;
            const double yaw_dx = compute_pond_water_camera_yaw_dx720(
                wc->x, wc->y, feet_x_720, feet_y_720, deg_per_px, deadband_deg, max_step_dx);
            if (std::abs(yaw_dx) < 28.0) break;
            if (!turned_any) {
                release_sprint_hold(TouchReleaseReason::Interact);
                detail::emit_info(ctx, "鱼塘视角对齐水域（drag_dx=" +
                                           std::to_string(static_cast<int>(std::lround(yaw_dx))) + "）");
            }
            (void)stick.drag_camera(yaw_dx, 0.0, 5, 0.016, /*resume_move=*/false);
            apply_camera_yaw_rotation(yaw_dx * deg_per_px);
            turned_any = true;
            ctx.clock->sleep_s(0.12);
            if (pass + 1 < max_passes && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                auto recap = ctx.frames->capture();
                if (!recap.ok() || recap.value.empty()) break;
                align_frame_buf = std::move(recap.value);
                align_scene_buf = segment_frame(align_frame_buf.view());
                if (!pond_scene_water_valid(align_scene_buf)) break;
                align_water = align_scene_buf.water.mask_small.view();
            }
        }
        need_water_cam_realign = false;
        water_cam_tracker.reset();
        last_water_cam_align_s = ctx.clock->now_s();
        if (turned_any) {
            just_water_cam_aligned = true;
            after = {};
            return PondFlow::ContinueTick;
        }
    }
    // 开局尚未建立巡逻方向时（尤其刚完成镜头面向水域对齐后，岸边白线呈横向左右延伸），
    // 若默认朝上 heading 导致白线落在来路剔除区返回 End/Ambiguous，主动探测水平沿岸与正交四向，
    // 择优锁定首条无水 Follow 臂；若四向均无白线仍维持原报错不盲走。
    if (!moved && route.status != RouteStatus::Follow && cfg.route_material == "white_line") {
        static constexpr double kStartupHeadings[4] = {
            0.0,
            std::numbers::pi,
            -std::numbers::pi * 0.5,
            std::numbers::pi * 0.5,
        };
        for (const double cand_h : kStartupHeadings) {
            auto resolved = observe_pond_route(frame, cand_h, scene);
            if (resolved.status == RouteStatus::Follow &&
                !ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) {
                route = std::move(resolved);
                heading = route.heading;
                detail::emit_info(ctx, "开局自动对齐脚下白线方向，开始沿线巡逻");
                break;
            }
        }
    } else if (moved && (fishing_last_tick || just_water_cam_aligned) &&
               route.status != RouteStatus::Follow && cfg.route_material == "white_line") {
        // 钓后恢复俯视角或水域视角对齐（drag_dx）后，角色常停在白线拐角处，旧 heading 可能落入
        // 来路剔除区返回 End/Lost；按与当前航向由近及远探测无水侧正交与反向臂，避免误判脱线中止。
        int preferred_sign = (pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign;
        if (preferred_sign == 0) {
            preferred_sign = select_dry_orthogonal_side(scene_water_view, geometry, cur_feet, heading, cur_scale);
        }
        const int first_sign = (preferred_sign != 0) ? preferred_sign : -1;
        const double cand_headings[3] = {
            std::remainder(heading + static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                           2.0 * std::numbers::pi),
            std::remainder(heading - static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                           2.0 * std::numbers::pi),
            std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi),
        };
        for (const double cand_h : cand_headings) {
            auto resolved = observe_pond_route(frame, cand_h, scene);
            if (resolved.status == RouteStatus::Follow &&
                !ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) {
                route = std::move(resolved);
                heading = route.heading;
                detail::emit_info(ctx, "钓后/转视角自动重锁脚下白线方向，继续沿线巡逻");
                break;
            }
        }
    }
    just_water_cam_aligned = false;
    // 回线或拐弯垂直回到单条横向/纵向白线时，旧航向与左右双臂夹角约 90°（< 110° 来路剔除阈值），
    // observe_route 会因双臂并存返回 Ambiguous 并跳过所有自救通道。按转向记忆或无水侧探测正交航向：
    // 仅当正交航向能消解为唯一 Follow 臂且前方无水时采纳（360° 满载环与真三岔口仍维持 Ambiguous）。
    if (route.status == RouteStatus::Ambiguous &&
        (returned_from_guide_back || pivot_turn_active || turn_hint_sign != 0 || pivot_lock.lock_sign != 0)) {
        int preferred_sign = (pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign;
        if (preferred_sign == 0) {
            preferred_sign = select_dry_orthogonal_side(scene_water_view, geometry, cur_feet, heading, cur_scale);
        }
        const int first_sign = (preferred_sign != 0) ? preferred_sign : -1;
        const double cand_headings[2] = {
            std::remainder(heading + static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                           2.0 * std::numbers::pi),
            std::remainder(heading - static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                           2.0 * std::numbers::pi),
        };
        for (const double cand_h : cand_headings) {
            auto resolved = observe_pond_route(frame, cand_h, scene);
            if (resolved.status == RouteStatus::Follow &&
                !ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) {
                route = std::move(resolved);
                detail::emit_info(ctx, "回线/入线遇双臂歧义，已沿无水侧有效航向恢复跟线");
                break;
            }
        }
    }
    ts.guiding_back = false;
    ts.canopy_coasting = false;
    ts.bypass_step_active = false;

    // P0-3 停滞自愈阶段 1：已通过遮挡守卫与主世界 HUD 校验，再核验持竿且原方向非临水后执行原位 reseat；
    // 若原方向已临水则跳过盲目重按，直接升级至阶段 2 无水侧正交绕障。
    if (need_stall_reseat) {
        need_stall_reseat = false;
        if (cfg.auto_lock_pitch && water_edge_bridge_steps > 0 &&
            !ctx.should_stop() && !elapsed(ctx, deadline)) {
            release_sprint_hold(TouchReleaseReason::Risk);
            (void)lock_top_down_pitch(ctx, stick, kPondPostFishPitchPasses);
            water_edge_bridge_steps = 0;
            fishing_last_tick = true;
            clear_stale_turn_state();
            clear_motion_anchor();
            reliable_still = 0;
            reliable_still_since = ctx.clock->now_s();
            detail::emit_warn(ctx, "鱼塘失线桥接期间停滞，先重压俯视角恢复脚下白线视野");
            return PondFlow::ContinueTick;
        }
        const bool rod_ok_for_reseat = frame_rod_equipped.has_value()
                                           ? *frame_rod_equipped
                                           : ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper);
        const bool wet_for_reseat =
            ray_hits_water(scene_water_view, geometry, cur_feet, last_move_angle, cur_scale, false);
        if (rod_ok_for_reseat && !wet_for_reseat) {
            detail::emit_warn(ctx, "鱼塘沿线移动停滞，先执行原位重按左摇杆 (reseat) 尝试恢复推进");
            const double reseat_mag = std::clamp(last_move_mag, 0.86, 1.0);
            if (stick.is_multitouch()) {
                (void)stick.reseat(last_move_angle, reseat_mag, 0.06);
            } else {
                release_sprint_hold(TouchReleaseReason::Risk);
                ctx.clock->sleep_s(0.06);
            }
            stall_heal_stage = StallHealStage::Reseated;
            reseat_guard.begin(ctx.clock->now_s());
            ++stall_reseat_count;
            stall_watchdog.record_short_reseat();
            reliable_still = 0;
            reliable_still_since = ctx.clock->now_s();
            if (stick.is_multitouch()) {
                set_motion_anchor(frame, scene_water_view, ctx.clock->now_s(), last_move_angle);
                if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                    ctx.clock->sleep_s(kPondSprintStepDurS);
                }
                return PondFlow::ContinueTick;
            }
            clear_motion_anchor();
        } else if (wet_for_reseat) {
            release_sprint_hold(TouchReleaseReason::Risk);
            stall_heal_stage = StallHealStage::Reseated;
            reseat_guard.begin(ctx.clock->now_s());
            need_stall_bypass_plan = true;
        }
    }

    // P0-3 停滞自愈阶段 2：在 reseat 无效后，基于当前帧 water_mask 选择无水侧正交绕障微步；
    // 若正交两侧均邻水（如贴弯岸/半岛石沿），优先向背水/反向干燥扇区撤离 1-2 步，而非 1.8s 立刻强停。
    if (need_stall_bypass_plan) {
        need_stall_bypass_plan = false;
        reseat_guard.reset();
        const int dry_side = select_dry_orthogonal_side(
            scene_water_view, geometry, cur_feet, last_move_angle, cur_scale);
        const int remaining_budget = std::max(0, kMaxPondObstacleBypassSteps - stall_bypass_steps_total);
        if (dry_side != 0 && remaining_budget > 0) {
            release_sprint_hold(TouchReleaseReason::Risk);
            stall_heal_stage = StallHealStage::Bypassing;
            stall_bypass_side = dry_side;
            stall_bypass_base_angle = last_move_angle;
            stall_bypass_remaining = remaining_budget;
            reliable_still = 0;
            reliable_still_since = ctx.clock->now_s();
            detail::emit_warn(ctx, "鱼塘移动重按后仍停滞，向无水侧正交绕障微步脱困（上限 " +
                                       std::to_string(remaining_budget) + " 步）");
        } else if (remaining_budget > 0 && !stall_bypass_backout_tried) {
            std::optional<double> backout_ang;
            const auto wc = water_mask_centroid_720(scene_water_view, geometry, cur_scale);
            const double feet_x_720 = static_cast<double>(cur_feet.x) / std::max(0.25, cur_scale);
            const double feet_y_720 = static_cast<double>(cur_feet.y) / std::max(0.25, cur_scale);
            const double away_water = wc.has_value()
                                          ? std::atan2(feet_y_720 - wc->y, feet_x_720 - wc->x)
                                          : std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
            const double pref_nudge = (locked_water_side != 0) ? static_cast<double>(locked_water_side) : 1.0;
            const double back_candidates[7] = {
                std::remainder(last_move_angle + pref_nudge * 0.61, 2.0 * std::numbers::pi),
                std::remainder(last_move_angle - pref_nudge * 0.61, 2.0 * std::numbers::pi),
                away_water,
                std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi),
                std::remainder(away_water + 0.55, 2.0 * std::numbers::pi),
                std::remainder(away_water - 0.55, 2.0 * std::numbers::pi),
                std::remainder(last_move_angle + 2.35, 2.0 * std::numbers::pi),
            };
            for (const double cand : back_candidates) {
                if (!ray_hits_water(scene_water_view, geometry, cur_feet, cand, cur_scale, false)) {
                    backout_ang = cand;
                    break;
                }
            }
            bool narrow_rim_fallback = false;
            if (!backout_ang.has_value() && !scene.white_line_mask.empty()) {
                int wl_cnt = 0;
                for (int y = 0; y < scene.white_line_mask.height(); ++y) {
                    const auto* r = scene.white_line_mask.row(y);
                    for (int x = 0; x < scene.white_line_mask.width(); ++x) wl_cnt += (r[x] > 0);
                }
                if (wl_cnt >= 400) {
                    // 窄白线石沿（如池塘与蓝砖下沉庭院夹缝）双侧均被分割判为邻水时，允许沿原路反向撤离 2 步脱困。
                    backout_ang = std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                    narrow_rim_fallback = true;
                }
            }
            if (backout_ang.has_value()) {
                release_sprint_hold(TouchReleaseReason::Risk);
                stall_heal_stage = StallHealStage::Bypassing;
                stall_bypass_backout_tried = true;
                stall_bypass_narrow_rim = narrow_rim_fallback;
                stall_bypass_side = 1;
                stall_bypass_base_angle = *backout_ang;
                heading = *backout_ang;
                stall_bypass_remaining = std::min(2, remaining_budget);
                reliable_still = 0;
                reliable_still_since = ctx.clock->now_s();
                detail::emit_warn(ctx, "正交两侧均邻水，改为背水干燥方向撤离脱困（上限 " +
                                           std::to_string(stall_bypass_remaining) + " 步）");
            } else {
                release_sprint_hold(TouchReleaseReason::Risk);
                const int elapsed_ms =
                    static_cast<int>(std::lround((ctx.clock->now_s() - stall_episode_since) * 1000.0));
                fail("pond_movement_stalled",
                     "连续沿线移动未能造成有效位移，摇杆重按(" + std::to_string(stall_reseat_count) +
                         "次)无效且周边均邻水无法安全绕障，已松开摇杆 [elapsed_ms=" +
                         std::to_string(elapsed_ms) + "]");
                return PondFlow::BreakLoop;
            }
        } else {
            release_sprint_hold(TouchReleaseReason::Risk);
            const int elapsed_ms =
                static_cast<int>(std::lround((ctx.clock->now_s() - stall_episode_since) * 1000.0));
            fail("pond_movement_stalled",
                 "连续沿线移动未能造成有效位移，摇杆重按(" + std::to_string(stall_reseat_count) +
                     "次)无效且正交两侧均邻水无法安全绕障，已松开摇杆 [elapsed_ms=" +
                     std::to_string(elapsed_ms) + "]");
            return PondFlow::BreakLoop;
        }
    }

    // 执行有界无水侧正交绕障微步（全部候选角逐一过严格涉水校验，完成后自然回归路线/回线重获）。
    if (stall_bypass_remaining > 0) {
        const bool final_wrap_step = (stall_bypass_remaining == 1) || stall_bypass_backout_tried;
        std::optional<double> chosen_ang;
        if (stall_bypass_backout_tried &&
            (stall_bypass_narrow_rim ||
             !ray_hits_water(scene_water_view, geometry, cur_feet, stall_bypass_base_angle, cur_scale, false))) {
            chosen_ang = stall_bypass_base_angle;
        } else {
            chosen_ang = pick_dry_bypass_angle(
                scene_water_view, geometry, cur_feet, stall_bypass_base_angle,
                stall_bypass_side, final_wrap_step, cur_scale);
        }
        if (chosen_ang.has_value()) {
            LineObservation bypass_obs{};
            bypass_obs.status = RouteStatus::Follow;
            bypass_obs.feet = cur_feet;
            bypass_obs.nearest = cur_feet;
            bypass_obs.angle = *chosen_ang;
            bypass_obs.bend = true;
            bypass_obs.heading = heading;
            bypass_obs.mask = std::move(route.mask);
            route = std::move(bypass_obs);
            bypass_step_active = true;
            --stall_bypass_remaining;
            ++stall_bypass_steps_total;
            stall_watchdog.record_short_bypass_step();
            dead_end_ticks = 0;
            canopy_missing_ticks = 0;
            guide_back_steps = 0;
            guide_back_no_improve = 0;
            last_guide_back_angle.reset();
        } else {
            stall_bypass_remaining = 0;
            stall_heal_stage = StallHealStage::Exhausted;
        }
    }

    if (!bypass_step_active && route.status == RouteStatus::Follow) {
        // P0-2 同位 guide_back -> Follow -> 再撞树 180° 拉锯振荡阻断：
        // 1) 若已发生同位往返（same_spot_ping_pong >= 1）且仍朝向曾受阻旧航向，重估有效航向或进入单次有界绕障；
        // 2) 若 same_spot_ping_pong == 0 仅因一次反向回线回到 Follow，绝不把正常 90° 拐角（已转向或前向存在连续弯臂）
        //    误判成受阻倒车，仅当仍直指受阻旧航向且前方明确涉水或 88..165px 前向白线截断时才重估航向。
        if (returned_from_guide_back && recent_gb_angle.has_value()) {
            const bool retreated_opposite =
                std::abs(std::remainder(*recent_gb_angle - heading, 2.0 * std::numbers::pi)) > 2.0;
            const bool heading_matches_blocked =
                blocked_heading_hint.has_value() &&
                std::abs(std::remainder(route.heading - *blocked_heading_hint, 2.0 * std::numbers::pi)) < 0.70;
            bool forward_blocked_now = false;
            if (retreated_opposite && heading_matches_blocked) {
                if (ray_hits_water(scene_water_view, geometry, cur_feet, route.angle, cur_scale, false)) {
                    forward_blocked_now = true;
                } else if (route.bend && cfg.route_material == "white_line") {
                    Image check_wl;
                    if (!scene.white_line_mask.empty() || !scene.soil_mask.empty()) {
                        check_wl = fuse_inland_white_line_mask(
                            frame, scene.white_line_mask.view(), scene_water_view,
                            ctx.mapper, /*include_soil_sandwich=*/true, scene.soil_mask.view());
                    } else {
                        check_wl = extract_soil_sandwich_white_line(frame, scene_water_view, ctx.mapper);
                    }
                    if (!check_wl.empty() &&
                        !has_forward_route_continuation(check_wl.view(), route.nearest, route.heading, cur_scale)) {
                        forward_blocked_now = true;
                    }
                }
            }
            const bool should_reevaluate =
                (same_spot_ping_pong >= 1 && heading_matches_blocked) || forward_blocked_now;
            if (should_reevaluate) {
                // 单向绕塘不变量：绝不盲目把反向回拉向量 *recent_gb_angle 当作新航向（否则拐角回线后立刻错误 180° 掉头）。
                // 优先尝试保持水面仍在 locked_water_side 一侧的前向/90° 拐角臂（转角 < 120°）；
                // 仅在同位往返 >= 2 次（确认为物理死胡同）且无前向拐角臂时，才允许采用反向臂。
                const int pref_turn =
                    (locked_water_side != 0)
                        ? locked_water_side
                        : ((pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : 1);
                const double corner_candidates[2] = {
                    std::remainder(heading + static_cast<double>(pref_turn) * (std::numbers::pi * 0.5),
                                   2.0 * std::numbers::pi),
                    std::remainder(heading - static_cast<double>(pref_turn) * (std::numbers::pi * 0.5),
                                   2.0 * std::numbers::pi),
                };
                std::optional<LineObservation> best_alt;
                for (const double cand_h : corner_candidates) {
                    const auto cand_r = observe_pond_route(frame, cand_h, scene);
                    if (cand_r.status != RouteStatus::Follow) continue;
                    if (ray_hits_water(scene_water_view, geometry, cur_feet, cand_r.angle, cur_scale, false)) continue;
                    const double turn_rad =
                        std::abs(std::remainder(cand_r.heading - heading, 2.0 * std::numbers::pi));
                    if (turn_rad >= 2.10) continue; // 严禁 120° 以上误掉头
                    if (!heading_preserves_water_side(scene_water_view, geometry, cur_feet, cand_r.heading,
                                                      locked_water_side, cur_scale)) {
                        continue;
                    }
                    best_alt = cand_r;
                    break;
                }
                if (!best_alt.has_value() && same_spot_ping_pong >= 2) {
                    const auto rev_r = observe_pond_route(frame, *recent_gb_angle, scene);
                    if (rev_r.status == RouteStatus::Follow &&
                        !ray_hits_water(scene_water_view, geometry, cur_feet, rev_r.angle, cur_scale, false)) {
                        best_alt = rev_r;
                    }
                }
                if (best_alt.has_value() && (!best_alt->bend || same_spot_ping_pong >= 1)) {
                    route = std::move(*best_alt);
                    reset_guide_back_memory();
                    detail::emit_info(ctx, "回线恢复 Follow 沿单向绕塘不变量重选有效拐角航向");
                } else if (same_spot_ping_pong >= 1 && heading_matches_blocked) {
                    const int remaining_budget =
                        std::max(0, kMaxPondObstacleBypassSteps - stall_bypass_steps_total);
                    if (same_spot_ping_pong == 1 && !ping_pong_bypass_used && remaining_budget > 0) {
                        const int dry_side = select_dry_orthogonal_side(
                            scene_water_view, geometry, cur_feet, route.heading, cur_scale);
                        const auto chosen =
                            (dry_side != 0)
                                ? pick_dry_bypass_angle(scene_water_view, geometry, cur_feet,
                                                        route.heading, dry_side, /*final_wrap_step=*/false, cur_scale)
                                : std::nullopt;
                        if (chosen.has_value()) {
                            ping_pong_bypass_used = true;
                            ++same_spot_ping_pong;
                            stall_heal_stage = StallHealStage::Bypassing;
                            stall_bypass_side = dry_side;
                            stall_bypass_base_angle = route.heading;
                            const int planned = std::min(2, remaining_budget);
                            stall_bypass_remaining = planned - 1;
                            route.angle = *chosen;
                            route.bend = true;
                            bypass_step_active = true;
                            ++stall_bypass_steps_total;
                            stall_watchdog.record_short_bypass_step();
                            dead_end_ticks = 0;
                            canopy_missing_ticks = 0;
                            stable_follow_ticks = 0;
                            detail::emit_warn(ctx, "同位回线后旧航向仍受阻，切入无水侧正交绕障避免 180° 拉锯");
                        } else {
                            route.status = RouteStatus::Lost;
                        }
                    } else {
                        route.status = RouteStatus::Lost;
                    }
                }
            }
        }
    }
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
