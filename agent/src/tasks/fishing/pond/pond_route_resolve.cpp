#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>

namespace petit::pond_internal {

PondFlow PondPatrolSession::run_route_resolve_step(PondTickState& ts) {
    const ImageView frame = ts.frame;
    const auto& scene = ts.scene;
    auto& route = ts.route;
    const auto& scene_water_view = ts.scene_water_view;
    const double cur_scale = ts.cur_scale;
    const Point cur_feet = ts.cur_feet;
    auto& guiding_back = ts.guiding_back;
    auto& canopy_coasting = ts.canopy_coasting;
    auto& bypass_step_active = ts.bypass_step_active;
    const bool pending_low_texture_verify = ts.pending_low_texture_verify;
    const auto& frame_rod_equipped = ts.frame_rod_equipped;

    if (!bypass_step_active && route.status == RouteStatus::Follow) {
        dead_end_ticks = 0;
        canopy_missing_ticks = 0;
        water_edge_bridge_steps = 0;
        ++stable_follow_ticks;
        if (locked_water_side == 0 && cfg.route_material == "white_line" && !scene_water_view.empty()) {
            const int dry_now = select_dry_orthogonal_side(
                scene_water_view, geometry, cur_feet, route.heading, cur_scale);
            if (dry_now != 0) {
                locked_water_side = -dry_now;
            }
        }
        if (returned_from_guide_back) {
            ++follow_steps_after_gb;
            // 延迟清零回线/振荡守卫：必须持续跟线推进 >=5 步且累计位移 >=60px（或低纹理 >=6 步）才确认已脱离撞障区。
            if ((follow_steps_after_gb >= 5 && follow_progress_after_gb >= 60.0 * cur_scale) ||
                follow_steps_after_gb >= 6) {
                reset_guide_back_memory();
            }
        } else {
            guide_back_steps = 0;
            guide_back_no_improve = 0;
            reacquire_steps = 0;
            last_guide_back_angle.reset();
            last_reacquire_angle.reset();
            last_guide_back_dist = std::numeric_limits<double>::infinity();
        }
        const double bearing_deg =
            std::remainder(route.angle - heading, 2.0 * std::numbers::pi) * 180.0 / std::numbers::pi;
        missing_line_guard.observe_follow(bearing_deg);
        pivot_lock.maybe_unlock_aligned(bearing_deg);
        if (route.bend && std::abs(bearing_deg) >= 35.0) {
            // 移动端鱼塘为 2D 固定俯视摇杆跟线（无 PC 右键视角旋转），此处仅维护单调转向锁 lock_sign 与
            // 累计偏航预算 cum_dx，供拐弯冲出草地 check_offtrack_reacquire 的 preferred_side_sign 决策复用。
            pivot_turn_active = true;
            const double raw_dx = std::clamp(bearing_deg * 4.5, -240.0, 240.0);
            (void)pivot_lock.resolve_yaw_dx(bearing_deg, raw_dx);
        } else if (pivot_turn_active && std::abs(bearing_deg) <= kPondPivotExitDeg) {
            // #646 转正退出门限 PIVOT_EXIT_DEG = 18°：未转正前保持降速跟线，转正后恢复直道巡航。
            pivot_turn_active = false;
        }
        // #737 摇摆死锁破除：连续小角度左右翻转 >=3 次或原地卡转 >=10 帧且偏角可控时，强制退出 pivot 并清锁。
        if (pivot_escape_guard.observe(pivot_turn_active, bearing_deg)) {
            pivot_turn_active = false;
            pivot_lock.reset();
        }
        if (pivot_lock.lock_sign != 0) {
            turn_hint_sign = pivot_lock.lock_sign;
            turn_hint_ttl = kPondTurnHintDecayFrames;
        } else if (std::abs(bearing_deg) >= 22.0) {
            turn_hint_sign = (bearing_deg >= 0.0) ? 1 : -1;
            turn_hint_ttl = kPondTurnHintDecayFrames;
        } else if (turn_hint_ttl > 0 && --turn_hint_ttl == 0) {
            turn_hint_sign = 0;
        }
    } else if (!bypass_step_active && (route.status == RouteStatus::Lost || route.status == RouteStatus::End)) {
        if (missing_line_guard.observe_missing()) {
            pivot_turn_active = false;
            pivot_lock.reset();
        }
        // 若刚从回线回到 Follow 仅推进 <=3 步（或累计位移 <40px）便再次失线，记录同位拉锯计数，阻断撞树死循环。
        if (returned_from_guide_back && follow_steps_after_gb > 0 &&
            (follow_steps_after_gb <= 3 || follow_progress_after_gb < 40.0 * cur_scale)) {
            ++same_spot_ping_pong;
            follow_steps_after_gb = 0;
            follow_progress_after_gb = 0.0;
        }

        Image precomputed_wl;
        if (cfg.route_material == "white_line" &&
            (!scene.white_line_mask.empty() || !scene.soil_mask.empty())) {
            precomputed_wl = fuse_inland_white_line_mask(
                frame,
                scene.white_line_mask.view(),
                scene_water_view,
                ctx.mapper,
                /*include_soil_sandwich=*/true,
                scene.soil_mask.view());
        }

        Image cv_reacquire_wl;
        ImageView reacquire_mask = precomputed_wl.view();
        if (cfg.route_material == "white_line" && reacquire_mask.empty()) {
            cv_reacquire_wl = extract_soil_sandwich_white_line(frame, scene_water_view, ctx.mapper);
            reacquire_mask = cv_reacquire_wl.view();
        }

        // #578 + #646 拐弯冲出草地脱线重获（独立门控 reacquire_steps < kMaxOfftrackReacquireSteps，
        // 仅在已建立有效巡逻移动 moved==true 后允许触发，严禁开局首帧尚未确认路线时盲追远处亮边/路缘）。
        const int preferred_turn_sign = (pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign;
        if (turn_hint_ttl > 0 && --turn_hint_ttl == 0) {
            turn_hint_sign = 0;
        }
        if (moved && cfg.route_material == "white_line" && reacquire_steps < kMaxOfftrackReacquireSteps &&
            !reacquire_mask.empty()) {
            if (const auto reacquire = check_offtrack_reacquire(
                    reacquire_mask, cur_feet, cur_scale, heading,
                    preferred_turn_sign, ctx.mapper);
                reacquire.has_value() && reacquire->found) {
                const bool reversal =
                    last_reacquire_angle.has_value() &&
                    std::abs(std::remainder(reacquire->angle - *last_reacquire_angle, 2.0 * std::numbers::pi)) >
                        kGuideBackMaxReversalRad;
                const bool wet_ahead =
                    ray_hits_water(scene_water_view, geometry, cur_feet, reacquire->angle, cur_scale, false);
                if (!reversal && !wet_ahead) {
                    LineObservation synthetic{};
                    synthetic.status = RouteStatus::Follow;
                    synthetic.feet = cur_feet;
                    synthetic.nearest = reacquire->target_xy;
                    synthetic.angle = reacquire->angle;
                    synthetic.bend = true;
                    synthetic.heading = heading;
                    synthetic.mask = std::move(route.mask);
                    route = std::move(synthetic);
                    guiding_back = true;
                    ++reacquire_steps;
                    dead_end_ticks = 0;
                    canopy_missing_ticks = 0;
                    stable_follow_ticks = 0;
                    last_reacquire_angle = reacquire->angle;
                    (void)pivot_lock.resolve_yaw_dx(
                        reacquire->bearing_deg,
                        std::clamp(reacquire->bearing_deg * 2.5, -240.0, 240.0));
                    detail::emit_info(ctx, "拐弯冲出草地脱线重获（距线约 " +
                                               std::to_string(static_cast<int>(std::lround(reacquire->dist_to_line_px))) +
                                               "px，横向臂 " +
                                               std::to_string(static_cast<int>(std::lround(reacquire->reach_px))) +
                                               "px）");
                }
            }
        }

        // P0-2 树冠短遮挡前向防落水短惯性前冲（对齐上游 missing_ticks <= 6）：
        // 仅在稳定跟线后突发 Lost、未停滞、未发生同位拉锯、无模糊遮挡、全图仍具白线/耕土上下文且前方无水时启用。
        if (!guiding_back && cfg.route_material == "white_line" && route.status == RouteStatus::Lost &&
            (stable_follow_ticks >= 2 || canopy_missing_ticks > 0) &&
            canopy_missing_ticks < kMaxCanopyInertiaTicks &&
            reliable_still == 0 && same_spot_ping_pong == 0 &&
            frame_rod_equipped.value_or(true)) {
            const bool has_route_context =
                (!reacquire_mask.empty() && count_nonzero(reacquire_mask) > 0) ||
                scene.soil_px > 0 ||
                (!route.mask.empty() && count_nonzero(route.mask.view()) > 0);
            const bool wet_ahead =
                ray_hits_water(scene_water_view, geometry, cur_feet, heading, cur_scale, /*include_far_probe=*/true);
            if (has_route_context && !wet_ahead) {
                LineObservation inertia{};
                inertia.status = RouteStatus::Follow;
                inertia.feet = cur_feet;
                inertia.nearest = cur_feet;
                inertia.angle = heading;
                inertia.bend = true;
                inertia.heading = heading;
                inertia.mask = std::move(route.mask);
                route = std::move(inertia);
                canopy_coasting = true;
                ++canopy_missing_ticks;
                dead_end_ticks = 0;
                if (canopy_missing_ticks == 1) {
                    detail::emit_info(ctx, "树冠短暂遮挡白线，启用前向防落水短惯性滑步穿越遮挡");
                }
            }
        }

        // 上游 PR #517：抛竿退岸或开局略偏离白线站在水边时，若距路线超出正常挂线半径，
        // 先尝试朝最近可信路线走回去（含近距 12px 兜底与经典 CV 回退），
        // 仅对 guide_back_to_line 施加 kMaxGuideBackSteps 步数上限与同位拉锯上限。
        if (!guiding_back && !canopy_coasting && guide_back_steps < kMaxGuideBackSteps &&
            same_spot_ping_pong < 2 &&
            (route.status == RouteStatus::Lost ||
             (route.status == RouteStatus::End && (!moved || fishing_last_tick || guide_back_steps > 0)))) {
            const GuideBackConfig near_cfg{420.0, 12.0, 120};
            std::string gb_src = "nn";
            auto gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                         cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                         precomputed_wl.view());
            if (!gb.has_value() && !precomputed_wl.empty()) {
                gb_src = "nn_near";
                gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                        cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                        precomputed_wl.view(), near_cfg);
            }
            if (!gb.has_value() && cfg.route_material == "white_line" && !precomputed_wl.empty()) {
                gb_src = "cv";
                gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                        cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                        ImageView{});
                if (!gb.has_value()) {
                    gb_src = "cv_near";
                    gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                            cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                            ImageView{}, near_cfg);
                }
            }
            if (gb.has_value()) {
                const bool reversal =
                    last_guide_back_angle.has_value() &&
                    std::abs(std::remainder(gb->angle - *last_guide_back_angle, 2.0 * std::numbers::pi)) >
                        kGuideBackMaxReversalRad;
                const bool stalled_dist =
                    guide_back_steps > 0 && gb->dist_px >= last_guide_back_dist - 3.0 * cur_scale;
                const int next_no_improve = stalled_dist ? (guide_back_no_improve + 1) : 0;
                const bool m14 = !scene_water_view.empty() &&
                                 mask_at(scene_water_view, geometry,
                                         offset_point_along(gb->synthetic.feet, gb->angle, 14.0, cur_scale));
                const bool m27 = !scene_water_view.empty() &&
                                 mask_at(scene_water_view, geometry,
                                         offset_point_along(gb->synthetic.feet, gb->angle, 27.0, cur_scale));
                const bool m_tgt = !scene_water_view.empty() &&
                                   mask_at(scene_water_view, geometry, gb->target);
                const bool m_back = !scene_water_view.empty() &&
                                    mask_at(scene_water_view, geometry,
                                            offset_point_along(gb->synthetic.feet, gb->angle + std::numbers::pi,
                                                               27.0, cur_scale));
                // 站在水边石沿上时，14/27px 近探针可能落入冷色石沿的水缘分割溢边；
                // 若脚后反方向 27px 为水域（背水退岸）、目标白线点干燥且距线 <=185px（宽砖道/转角贴岸抛竿后约 135~165px），则放行回线脱岸；
                // 跨池塘对岸回线（脚后干燥或目标涉水或距线过远）仍严格拦截。
                const bool stepping_away_from_water =
                    m_back && !m_tgt && gb->dist_px <= 185.0 * cur_scale;
                const bool wet_ahead = m_tgt || (m27 && !stepping_away_from_water);
                last_gb_diag = gb_src + ":d=" + std::to_string(static_cast<int>(std::lround(gb->dist_px))) +
                               ",tgt=(" + std::to_string(gb->target.x) + "," + std::to_string(gb->target.y) + ")" +
                               ",w14=" + std::to_string(m14 ? 1 : 0) +
                               ",w27=" + std::to_string(m27 ? 1 : 0) +
                               ",wt=" + std::to_string(m_tgt ? 1 : 0) +
                               ",wb=" + std::to_string(m_back ? 1 : 0) +
                               ",rev=" + std::to_string(reversal ? 1 : 0) +
                               ",ni=" + std::to_string(next_no_improve);
                PETIT_DBG_LOG(ctx, "[鱼塘回线] " + last_gb_diag);
                // 连续持杆（multitouch）下首步转身+起步耗时约 0.3~0.5s，容许最多 3 次距离未缩减（< 4），
                // 避免刚转身后尚未产生位移就被 ni=2 永久拒收后续回线；
                // 当连续 >=2 步沿直指目标无位移（如双白边下沉庭院护栏阻挡直行），切沿目标法向切线 ±90° 侧移绕离。
                if (!reversal && next_no_improve < 4 && !wet_ahead) {
                    double exec_gb_angle = gb->angle;
                    if (next_no_improve >= 2) {
                        const double tan_a =
                            std::remainder(gb->angle + std::numbers::pi * 0.5, 2.0 * std::numbers::pi);
                        const double tan_b =
                            std::remainder(gb->angle - std::numbers::pi * 0.5, 2.0 * std::numbers::pi);
                        const bool dry_a = !ray_hits_water(scene_water_view, geometry, cur_feet, tan_a, cur_scale, false);
                        const bool dry_b = !ray_hits_water(scene_water_view, geometry, cur_feet, tan_b, cur_scale, false);
                        const double align_a =
                            std::abs(std::remainder(tan_a - heading, 2.0 * std::numbers::pi));
                        const double align_b =
                            std::abs(std::remainder(tan_b - heading, 2.0 * std::numbers::pi));
                        if (dry_a && !dry_b) {
                            exec_gb_angle = tan_a;
                        } else if (dry_b && !dry_a) {
                            exec_gb_angle = tan_b;
                        } else if (next_no_improve == 2) {
                            exec_gb_angle = (align_a <= align_b) ? tan_a : tan_b;
                        } else {
                            exec_gb_angle = (align_a <= align_b) ? tan_b : tan_a;
                        }
                        gb->synthetic.angle = exec_gb_angle;
                        detail::emit_info(ctx, "回线直行连续受阻（ni=" + std::to_string(next_no_improve) +
                                                   "），改沿护栏切线侧移脱困");
                    }
                    const bool retreating_opposite =
                        std::abs(std::remainder(exec_gb_angle - heading, 2.0 * std::numbers::pi)) > 2.0;
                    route = std::move(gb->synthetic);
                    guiding_back = true;
                    ++guide_back_steps;
                    guide_back_no_improve = next_no_improve;
                    last_guide_back_angle = gb->angle;
                    last_guide_back_dist = gb->dist_px;
                    returned_from_guide_back = true;
                    follow_steps_after_gb = 0;
                    follow_progress_after_gb = 0.0;
                    recent_gb_angle = exec_gb_angle;
                    if (retreating_opposite) {
                        blocked_heading_hint = heading;
                    }
                    stable_follow_ticks = 0;
                    canopy_missing_ticks = 0;
                    detail::emit_info(ctx, "偏离鱼塘路线，启动安全回线引导（来源=" + gb_src + "，距线约 " +
                                               std::to_string(static_cast<int>(std::lround(gb->dist_px))) +
                                               "px，第 " + std::to_string(guide_back_steps) + "/" +
                                               std::to_string(kMaxGuideBackSteps) + " 步）");
                } else {
                    detail::emit_warn(ctx, "[鱼塘回线被拒] " + last_gb_diag);
                }
            } else {
                last_gb_diag = "nullopt";
                PETIT_DBG_LOG(ctx, "[鱼塘回线] nullopt (precomputed_empty=" +
                                       std::to_string(precomputed_wl.empty() ? 1 : 0) + ")");
            }
        }

        // 浓密树冠遮挡白线桥接：已建立巡逻且 ONNX 水面清晰可见，但白线被树冠完全盖住时，
        // 临时借用贴岸水缘寻路（water_edge，上限 12 步且严格防涉水）顺岸穿过树荫并自动重接白线。
        if (!guiding_back && !canopy_coasting && moved && scene.from_onnx &&
            !scene_water_view.empty() && cfg.route_material == "white_line" &&
            (route.status == RouteStatus::Lost || route.status == RouteStatus::End) &&
            water_edge_bridge_steps < 12) {
            auto we = observe_water_edge_route(frame, scene_water_view, *ctx.mapper, heading, locked_water_side);
            if (we.observation.status == RouteStatus::Follow &&
                !ray_hits_water(scene_water_view, geometry, cur_feet, we.observation.angle, cur_scale, false)) {
                route = std::move(we.observation);
                canopy_coasting = true;
                ++water_edge_bridge_steps;
                dead_end_ticks = 0;
                if (water_edge_bridge_steps == 1) {
                    detail::emit_info(ctx, "树冠大面积遮挡白线，临时沿池塘水缘桥接穿越树荫");
                }
            }
        }
    }
    if (route.status != RouteStatus::Follow) {
        release_sprint_hold(TouchReleaseReason::NormalHold);
        clear_motion_anchor();
        reliable_still = 0;
        stable_follow_ticks = 0;
        canopy_missing_ticks = 0;
        if (route.status == RouteStatus::End) {
            route_lost_frames = 0;
            if (++dead_end_ticks < kPondDeadEndConfirmTicks) {
                ctx.clock->sleep_s(0.13);
                return PondFlow::ContinueTick;
            }
            const int rc = handle_net_boundary(frame, /*require_visual_hint=*/false);
            if (rc < 0) return PondFlow::BreakLoop;
            if (rc > 0) return PondFlow::ContinueTick;
            if (moved && !fishing_last_tick) {
                out.message = "白线/铺路尽头，已停步";
            } else {
                if (!moved) {
                    emit_startup_route_diag(scene, "End");
                }
                emit_stuck_shot(ctx, "pond_route_end_lost", moved ? "post_move" : "startup", nullptr, &shot_throttle);
                fail("pond_route_lost", "未能重新确认脚下路线，请站上路线并对准前方后重试");
            }
            return PondFlow::BreakLoop;
        }
        dead_end_ticks = 0;
        if (++route_lost_frames < kMaxLostFrames) {
            ctx.clock->sleep_s(0.13);
            return PondFlow::ContinueTick;
        }
        const int rc = handle_net_boundary(frame, /*require_visual_hint=*/false);
        if (rc < 0) return PondFlow::BreakLoop;
        if (rc > 0) return PondFlow::ContinueTick;
        if (moved && cfg.auto_lock_pitch && post_move_lost_recoveries < tuning.post_move_lost_recoveries &&
            !ctx.should_stop() && !elapsed(ctx, deadline)) {
            ++post_move_lost_recoveries;
            route_lost_frames = 0;
            guide_back_steps = 0;
            guide_back_no_improve = 0;
            last_guide_back_angle.reset();
            // 90° 尖角处旧 heading 常指向拐角外侧水面导致连续失线：置位 fishing_last_tick 触发下一帧
            // 干侧正交白线臂重锁（保持 locked_water_side 单向巡塘），避免站在线上却 3 次失线强停。
            fishing_last_tick = true;
            clear_stale_turn_state();
            release_sprint_hold(TouchReleaseReason::Risk);
            if (pond_scene_water_valid(scene)) {
                // 画面水面仍清晰可见时，镜头俯角正常；跳过重复压视角与甩镜，改沿干侧短步移出双白边盲区。
                const double cur_scale = ctx.mapper->scale();
                const ImageView rec_water = scene.water.mask_small.view();
                double step_ang = heading;
                bool found_dry = !ray_hits_water(rec_water, geometry, route.feet, step_ang, cur_scale, false);
                if (!found_dry) {
                    for (const double delta : {std::numbers::pi * 0.5, -std::numbers::pi * 0.5, std::numbers::pi}) {
                        const double cand = std::remainder(heading + delta, 2.0 * std::numbers::pi);
                        if (!ray_hits_water(rec_water, geometry, route.feet, cand, cur_scale, false)) {
                            step_ang = cand;
                            found_dry = true;
                            break;
                        }
                    }
                }
                if (found_dry) {
                    (void)stick.step_move(step_ang, 0.65, 0.28, /*release_after=*/true);
                }
                clear_motion_anchor();
                detail::emit_warn(ctx, "巡逻途中短暂失线（第 " + std::to_string(post_move_lost_recoveries) +
                                           "/6 次），水面清晰已沿干侧短步脱盲重锁白线");
            } else {
                (void)lock_top_down_pitch(ctx, stick, kPondPostFishPitchPasses);
                need_water_cam_realign = true;
                water_cam_tracker.reset();
                clear_motion_anchor();
                detail::emit_warn(ctx, "巡逻途中短暂失线（第 " + std::to_string(post_move_lost_recoveries) +
                                           "/6 次），已重置旧航向并重压俯视角恢复脚下白线");
            }
            return PondFlow::ContinueTick;
        }
        if (!moved) {
            emit_startup_route_diag(scene, route.status == RouteStatus::Ambiguous ? "Ambiguous" : "Lost");
        }
        emit_stuck_shot(ctx, route.status == RouteStatus::Ambiguous ? "pond_route_ambiguous" : "pond_route_lost",
                        moved ? "post_move" : "startup", nullptr, &shot_throttle);
        fail(route.status == RouteStatus::Ambiguous ? "pond_route_ambiguous" : "pond_route_lost",
             route.status == RouteStatus::Ambiguous
                 ? "脚下白线出现多分支歧义，未能确认唯一前进方向，请对准单一前进路线后重试"
                 : "未能重新确认脚下路线，请站上路线并对准前方后重试");
        return PondFlow::BreakLoop;
    }
    route_lost_frames = 0;
    dead_end_ticks = 0;
    if (!guiding_back) {
        fishing_last_tick = false;
        post_move_lost_recoveries = 0;
    }

    if (pending_low_texture_verify) {
        const double scale = ctx.mapper->scale();
        const bool route_progressed =
            has_prev_route &&
            (distance(route.nearest, prev_nearest) >= 2.0 * scale ||
             std::abs(std::remainder(route.heading - prev_heading, 2.0 * std::numbers::pi)) >= 0.03);
        if (route_progressed) {
            low_texture_steps = 0;
        } else if (++low_texture_steps > kMaxLowTextureFallbackSteps) {
            fail("pond_motion_unverified", "低纹理路段连续推进未确认进展，已停止推进");
            return PondFlow::BreakLoop;
        }
    }

    const bool rod_equipped_now = frame_rod_equipped.has_value()
                                      ? *frame_rod_equipped
                                      : ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper);
    if (!rod_equipped_now) {
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        // #547 半透明/模糊月卡/季卡遮挡复核：曾确认手持钓竿且工具栏仍可见却脱竿时，先尝试移动端安全关闭/跳过钮。
        if (rod_seen_once &&
            try_mobile_safe_overlay_dismiss(ctx, stick, frame, /*allow_corner_skip=*/true)) {
            rod_select_attempted = false;
            popup_state.reset_after_overlay();
            return PondFlow::ContinueTick;
        }
        if (rod_select_attempted) {
            fail("pond_rod_unverified", "无法确认手持钓竿或处于空闲状态");
            return PondFlow::BreakLoop;
        }
        detail::ensure_rod_equipped(ctx, frame);
        rod_select_attempted = true;
        // 修复 [M-07]：切竿后等待 0.35s 结算切竿动画，避免下一帧立刻误报未装备。
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            ctx.clock->sleep_s(0.35);
        }
        return PondFlow::ContinueTick;
    }
    // 修复 [M-07]：确认已装备钓竿后复位尝试标志，后续意外脱竿仍可正常重装。
    rod_select_attempted = false;
    rod_seen_once = true;
    popup_state.blurred_rod_occluded_streak = 0;
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
