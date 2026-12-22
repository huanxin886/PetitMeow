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
        const bool legacy_white_line = (cfg.patrol_source == "white_line_legacy");
        pivot_lock.maybe_unlock_aligned(
            bearing_deg, legacy_white_line ? kPondPivotUnlockLegacyDeg : kPondPivotUnlockAlignedDeg);
        if (route.bend && std::abs(bearing_deg) >= 35.0) {
            // 白线+自动转镜模式直行摇杆已限幅正前 ±18° 且拐角由停步转镜处理，严禁置位 pivot_turn_active
            // 导致每拍仅按 185ms 后强松杆（直行出现走 185ms/停 505ms 的锯齿卡顿）。
            if (!(cfg.route_material == "white_line" && cfg.auto_lock_pitch)) {
                pivot_turn_active = true;
            }
            const double raw_dx = std::clamp(bearing_deg * 4.5, -240.0, 240.0);
            (void)pivot_lock.resolve_yaw_dx(bearing_deg, raw_dx);
        } else if (pivot_turn_active && std::abs(bearing_deg) <= nav_profile.pivot_exit_deg) {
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
    } else if (!bypass_step_active && chain_fish_ready &&
               (route.status == RouteStatus::Lost || route.status == RouteStatus::End)) {
        // 原地连钓/补食连钓触发帧：眼前已确认有可达鱼影，优先直达找鱼下竿，严禁被拐角转镜或失线回线打断。
        LineObservation chain_obs{};
        chain_obs.status = RouteStatus::Follow;
        chain_obs.feet = cur_feet;
        chain_obs.nearest = cur_feet;
        chain_obs.angle = kHeadingForward;
        chain_obs.heading = kHeadingForward;
        chain_obs.bend = false;
        chain_obs.mask = std::move(route.mask);
        route = std::move(chain_obs);
        dead_end_ticks = 0;
        canopy_missing_ticks = 0;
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
            precomputed_wl = nav::fuse_all_day_white_line_mask(
                frame,
                scene.white_line_mask.view(),
                scene_water_view,
                ctx.mapper,
                scene.soil_mask.view());
        }

        Image cv_reacquire_wl;
        ImageView reacquire_mask = precomputed_wl.view();
        if (cfg.route_material == "white_line" && reacquire_mask.empty()) {
            cv_reacquire_wl = nav::extract_adaptive_white_line_ridge(frame, scene_water_view, ctx.mapper);
            reacquire_mask = cv_reacquire_wl.view();
        }

        // 前方直臂优先 + 拐角顶点防倒退：
        if (cfg.auto_lock_pitch && cfg.route_material == "white_line" && moved &&
            locked_water_side != 0 && !reacquire_mask.empty()) {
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
            } else if (min_wl_dist_720 <= 115.0 && !corner_gate.in_cooldown(now_c)) {
                corner_gate.expire_burst_if_stale(now_c);
                // 保持鱼塘 1.35x 优势选边与弱侧沿用 -locked_water_side 语义（避免退化为通用 60% 阈值）。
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
                ++running_mode_backward_blocks;
                release_sprint_hold(TouchReleaseReason::Interact);
                corner_gate.burst_steps = 0;
                corner_gate.burst_deg = 0.0;
                corner_gate.record_turn(turn_sign, now_c, /*current_step=*/0, 90.0);
                detail::emit_info(
                    ctx,
                    std::string("拐角顶点前方无白线，停步一次性转镜 90°（距线 ") +
                        std::to_string(static_cast<int>(std::lround(min_wl_dist_720))) +
                        "px，前=" + std::to_string(fwd_arm_px) +
                        " 左=" + std::to_string(left_arm_px) +
                        " 右=" + std::to_string(right_arm_px) +
                        "，dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) + "）");
                nav::drag_camera_yaw_calibrated(
                    stick, turn_deg, 105.0, 1.89,
                    [&]() { return ctx.should_stop() || elapsed(ctx, deadline); },
                    [&](double s_wait) { ctx.clock->sleep_s(s_wait); });
                apply_camera_yaw_rotation(turn_deg);
                fail_skip_zone.clear();
                const double post_turn_now_s = ctx.clock->now_s();
                corner_gate.refresh_cooldown(post_turn_now_s, /*override_cooldown_s=*/1.20);
                last_water_cam_align_s = post_turn_now_s;
                need_water_cam_realign = false;
                water_cam_tracker.reset();
                // 停步转镜后等待 1 帧镜头渲染稳定。
                ctx.clock->sleep_s(0.04);
                return PondFlow::ContinueTick;
            }
        }

        // #578 + #646 拐弯冲出草地脱线重获
        const int preferred_turn_sign =
            (pivot_lock.lock_sign != 0)
                ? pivot_lock.lock_sign
                : ((turn_hint_sign != 0) ? turn_hint_sign : locked_water_side);
        if (turn_hint_ttl > 0 && --turn_hint_ttl == 0) {
            turn_hint_sign = 0;
        }
        if (moved && cfg.route_material == "white_line" && reacquire_steps < nav_profile.max_offtrack_reacquire_steps &&
            !reacquire_mask.empty()) {
            if (const auto reacquire = check_offtrack_reacquire(
                    reacquire_mask, cur_feet, cur_scale, heading,
                    preferred_turn_sign, ctx.mapper);
                reacquire.has_value() && reacquire->found &&
                reacquire->dist_to_line_px > 110.0 * cur_scale) {
                const bool reversal =
                    last_reacquire_angle.has_value() &&
                    std::abs(std::remainder(reacquire->angle - *last_reacquire_angle, 2.0 * std::numbers::pi)) >
                        kGuideBackMaxReversalRad;
                if (!reversal) {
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
            if (has_route_context) {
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
                    detail::emit_info(ctx, "树冠短暂遮挡白线，启用前向短惯性滑步穿越遮挡");
                }
            }
        }

        // 上游 PR #517：抛竿退岸或真正远离白线（>110px）时才触发安全回线引导，严禁在拐角近线处往回倒退。
        if (!guiding_back && !canopy_coasting && guide_back_steps < nav_profile.max_guide_back_steps &&
            same_spot_ping_pong < 2 &&
            (route.status == RouteStatus::Lost ||
             (route.status == RouteStatus::End && (!moved || fishing_last_tick || guide_back_steps > 0)))) {
            const GuideBackConfig loose_wl_cfg{420.0, 110.0, 120};
            const GuideBackConfig near_cfg{420.0, 12.0, 120};
            const bool use_loose_wl = (moved && cfg.route_material == "white_line");
            std::string gb_src = "nn";
            auto gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                         cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                         precomputed_wl.view(),
                                         use_loose_wl ? loose_wl_cfg : GuideBackConfig{});
            if (!gb.has_value() && !precomputed_wl.empty() && !use_loose_wl) {
                gb_src = "nn_near";
                gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                        cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                        precomputed_wl.view(), near_cfg);
            }
            if (!gb.has_value() && cfg.route_material == "white_line" && !precomputed_wl.empty()) {
                gb_src = "cv";
                gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                        cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                        ImageView{},
                                        use_loose_wl ? loose_wl_cfg : GuideBackConfig{});
                if (!gb.has_value() && !use_loose_wl) {
                    gb_src = "cv_near";
                    gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                            cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                            ImageView{}, near_cfg);
                }
            }
            if (gb.has_value()) {
                const bool reversal =
                    guide_back_steps > 0 &&
                    last_guide_back_angle.has_value() &&
                    std::abs(std::remainder(gb->angle - *last_guide_back_angle, 2.0 * std::numbers::pi)) >
                        kGuideBackMaxReversalRad;
                const bool backward_pull =
                    use_loose_wl &&
                    std::abs(std::remainder(gb->angle - kHeadingForward, 2.0 * std::numbers::pi)) > 2.00;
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
                const bool stepping_away_from_water =
                    m_back && !m_tgt && gb->dist_px <= 185.0 * cur_scale;
                const bool wet_ahead =
                    (cfg.route_material != "white_line") && (m_tgt || (m27 && !stepping_away_from_water));
                last_gb_diag = gb_src + ":d=" + std::to_string(static_cast<int>(std::lround(gb->dist_px))) +
                               ",tgt=(" + std::to_string(gb->target.x) + "," + std::to_string(gb->target.y) + ")" +
                               ",w14=" + std::to_string(m14 ? 1 : 0) +
                               ",w27=" + std::to_string(m27 ? 1 : 0) +
                               ",wt=" + std::to_string(m_tgt ? 1 : 0) +
                               ",wb=" + std::to_string(m_back ? 1 : 0) +
                               ",rev=" + std::to_string(reversal ? 1 : 0) +
                               ",bk=" + std::to_string(backward_pull ? 1 : 0) +
                               ",ni=" + std::to_string(next_no_improve);
                PETIT_DBG_LOG(ctx, "[鱼塘回线] " + last_gb_diag);
                const bool near_line_stalled =
                    guide_back_steps >= 2 && stalled_dist && gb->dist_px <= 36.0 * cur_scale;
                if (!reversal && !backward_pull && !near_line_stalled && next_no_improve < 4 && !wet_ahead) {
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
                                               std::to_string(nav_profile.max_guide_back_steps) + " 步）");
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
        if (inner_bank_enabled && last_inner_bank_rejoin_dx_720 != 0) {
            if (inner_bank_route.attempts < kInnerBankMaxRejoinAttempts) {
                const double strafe_ang = (last_inner_bank_rejoin_dx_720 > 0) ? 0.0 : std::numbers::pi;
                const double strafe_dur = std::clamp(
                    std::abs(static_cast<double>(last_inner_bank_rejoin_dx_720)) / kInnerBankWalkPxPerSec + 0.05,
                    0.14, 0.45);
                if (stick.step_move(strafe_ang, 0.68, strafe_dur, /*release_after=*/true)) {
                    ++inner_bank_route.attempts;
                    detail::emit_info(
                        ctx, "分段环塘内岸检测到塘间岔路，干地向内横移恢复（第 " +
                                 std::to_string(inner_bank_route.attempts) + "/" +
                                 std::to_string(kInnerBankMaxRejoinAttempts) + " 次，dx=" +
                                 std::to_string(last_inner_bank_rejoin_dx_720) + "px）");
                    if (!ctx.should_stop()) ctx.clock->sleep_s(0.08);
                    route_lost_frames = 0;
                    return PondFlow::ContinueTick;
                }
                if (ctx.should_stop()) return PondFlow::BreakLoop;
            } else {
                emit_stuck_shot(ctx, "pond_inner_bank_junction_stuck", "rejoin_exhausted", nullptr, &shot_throttle);
                fail("pond_inner_bank_junction_stuck",
                     "分段环塘内岸连续 " + std::to_string(kInnerBankMaxRejoinAttempts) +
                         " 次岔路恢复未返回主岸，已安全停机");
                return PondFlow::BreakLoop;
            }
        }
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
        if (++route_lost_frames < nav_profile.max_lost_frames) {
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
                // 画面水面仍清晰可见时，镜头俯角正常：优先直接朝可见白线最近像素跨步回线，
                // 避免角色钓完鱼停在岸边石坎上却沿旧 heading 原地撞墙/撞瀑布隔断连续失线。
                const double rec_scale = ctx.mapper->scale();
                const ImageView rec_water = scene.water.mask_small.view();
                double step_ang = heading;
                bool found_dry = false;
                if (cfg.route_material == "white_line" && !scene.white_line_mask.empty()) {
                    const auto& wl = scene.white_line_mask;
                    const int mw = wl.width();
                    const int mh = wl.height();
                    if (mw > 0 && mh > 0) {
                        const double sx = static_cast<double>(geometry.width) / static_cast<double>(mw);
                        const double sy = static_cast<double>(geometry.height) / static_cast<double>(mh);
                        const double fx = static_cast<double>(route.feet.x);
                        const double fy = static_cast<double>(route.feet.y);
                        double best_d2 = 1e18;
                        double best_x = fx;
                        double best_y = fy;
                        const auto* d = wl.data();
                        for (int y = 0; y < mh; ++y) {
                            const auto* row = d + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
                            for (int x = 0; x < mw; ++x) {
                                if (row[x] == 0) continue;
                                const double gx = (static_cast<double>(x) + 0.5) * sx;
                                const double gy = (static_cast<double>(y) + 0.5) * sy;
                                const double dx = gx - fx;
                                const double dy = gy - fy;
                                const double d2 = dx * dx + dy * dy;
                                if (d2 >= (18.0 * rec_scale) * (18.0 * rec_scale) && d2 < best_d2) {
                                    best_d2 = d2;
                                    best_x = gx;
                                    best_y = gy;
                                }
                            }
                        }
                        if (best_d2 < 1e17) {
                            step_ang = std::atan2(best_y - fy, best_x - fx);
                            if (post_move_lost_recoveries >= 3) {
                                const double jitter = (post_move_lost_recoveries % 2 == 0) ? 0.55 : -0.55;
                                step_ang = std::remainder(step_ang + jitter, 2.0 * std::numbers::pi);
                            }
                            found_dry = true;
                        }
                    }
                }
                if (!found_dry) {
                    const auto wc = compute_weighted_water_centroid_720(
                        rec_water, geometry, rec_scale,
                        static_cast<double>(route.feet.x) / std::max(0.25, rec_scale),
                        static_cast<double>(route.feet.y) / std::max(0.25, rec_scale));
                    if (wc.has_value()) {
                        const double away_water = std::atan2(
                            static_cast<double>(route.feet.y) / std::max(0.25, rec_scale) - wc->y,
                            static_cast<double>(route.feet.x) / std::max(0.25, rec_scale) - wc->x);
                        const double offset = (post_move_lost_recoveries % 3 == 1)
                                                  ? 0.0
                                                  : ((post_move_lost_recoveries % 3 == 2) ? 0.70 : -0.70);
                        step_ang = std::remainder(away_water + offset, 2.0 * std::numbers::pi);
                        found_dry = !ray_hits_water(rec_water, geometry, route.feet, step_ang, rec_scale, false);
                    }
                }
                if (!found_dry) {
                    for (const double delta : {0.0, std::numbers::pi * 0.5, -std::numbers::pi * 0.5, std::numbers::pi}) {
                        const double cand = std::remainder(heading + delta, 2.0 * std::numbers::pi);
                        if (!ray_hits_water(rec_water, geometry, route.feet, cand, rec_scale, false)) {
                            step_ang = cand;
                            found_dry = true;
                            break;
                        }
                    }
                }
                if (found_dry) {
                    const double rec_dur = (post_move_lost_recoveries >= 2) ? 0.42 : 0.34;
                    (void)stick.step_move(step_ang, 0.70, rec_dur, /*release_after=*/true);
                }
                clear_motion_anchor();
                detail::emit_warn(ctx, "巡逻途中短暂失线（第 " + std::to_string(post_move_lost_recoveries) +
                                           "/6 次），水面清晰已朝白线/干侧跨步重锁白线");
            } else {
                (void)lock_top_down_pitch(ctx, stick, nav_profile.post_fish_pitch_passes_cap);
                need_water_cam_realign = true;
                water_cam_tracker.reset();
                clear_motion_anchor();
                detail::emit_warn(ctx, "巡逻途中短暂失线（第 " + std::to_string(post_move_lost_recoveries) +
                                           "/6 次），已重置旧航向并重压俯视角恢复脚下白线");
            }
            return PondFlow::ContinueTick;
        }
        // 对齐 PR #828：宣告白线丢失前绕过冷却复查社交/引导/领奖弹窗，确认 HUD 恢复后重置寻线。
        if (!retried_line_loss_popup && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            retried_line_loss_popup = true;
            auto fresh = ctx.frames->capture();
            if (fresh.ok() && frame_geometry_ok(ctx, fresh.value.view(), geometry, safe)) {
                const auto fv = fresh.value.view();
                services::ServiceContext sctx = detail::make_service_context(ctx);
                services::GuardPolicy policy = services::GuardPolicy::standard();
                policy.release_joystick = [&]() { release_sprint_hold(TouchReleaseReason::Interact); };
                perception::FramePerception fp;
                if (++popup_state.frame_seq == 0u) popup_state.frame_seq = 1u;
                fp.reset_for_frame(fv, popup_state.frame_seq);

                services::OverlayEvalOptions friend_opts{};
                friend_opts.check_network_modal = false;
                friend_opts.check_blocking_overlays = false;
                friend_opts.check_friend_summary = true;
                friend_opts.check_incoming_call = false;
                const auto friend_verdict =
                    overlay_guard.evaluate_overlay(fp, sctx, policy, ctx.clock->now_s(), friend_opts);
                const bool had_popup =
                    friend_verdict.detected() ||
                    detail::has_center_guide_modal_cue(fv, *ctx.mapper) ||
                    !ctx.hud_probe->is_idle_hud(fv, *ctx.mapper) ||
                    detail::is_blurred_rod_occluded(*ctx.hud_probe, fv, *ctx.mapper);
                if (had_popup && try_mobile_safe_overlay_dismiss_with_fp(
                                     ctx, stick, fv, /*allow_corner_skip=*/true, sctx, fp, overlay_guard, policy)) {
                    ctx.clock->sleep_s(0.20);
                    auto v1 = ctx.frames->capture();
                    if (!ctx.should_stop() && v1.ok()) {
                        ctx.clock->sleep_s(0.10);
                    }
                    auto v2 = (!ctx.should_stop() && v1.ok()) ? ctx.frames->capture() : Result<Image>{};
                    const auto hud_restored = [&](const Result<Image>& cap) {
                        if (!cap.ok() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) return false;
                        const auto v = cap.value.view();
                        perception::FramePerception vfp;
                        if (++popup_state.frame_seq == 0u) popup_state.frame_seq = 1u;
                        vfp.reset_for_frame(v, popup_state.frame_seq);
                        const auto fv_ov =
                            overlay_guard.evaluate_overlay(vfp, sctx, policy, ctx.clock->now_s(), friend_opts);
                        return !fv_ov.detected() &&
                               !detail::has_center_guide_modal_cue(v, *ctx.mapper) &&
                               ctx.hud_probe->is_idle_hud(v, *ctx.mapper) &&
                               !detail::is_blurred_rod_occluded(*ctx.hud_probe, v, *ctx.mapper);
                    };
                    if (hud_restored(v1) && hud_restored(v2)) {
                        route_lost_frames = 0;
                        dead_end_ticks = 0;
                        popup_state.reset_after_overlay();
                        detail::emit_info(ctx, "白线丢失前检测到弹窗，已关闭并重新寻找白线");
                        return PondFlow::ContinueTick;
                    }
                    detail::emit_info(ctx, "弹窗处理后尚未确认钓鱼界面恢复，保留丢线保护");
                }
            }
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
    retried_line_loss_popup = false;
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
        if (rod_seen_once) {
            if (++popup_state.frame_seq == 0u) popup_state.frame_seq = 1u;
            if (try_mobile_safe_overlay_dismiss(
                    ctx, stick, frame, /*allow_corner_skip=*/true, overlay_guard, popup_state.frame_seq)) {
                rod_select_attempted = false;
                popup_state.reset_after_overlay();
                return PondFlow::ContinueTick;
            }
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
