#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>
#include <string>

#include "petit/common/math/angle.hpp"
#include "petit/common/vision/mask_ops.hpp"

namespace petit::pond_internal {

PondFlow PondPatrolSession::run_align_and_stall_step(PondTickState& ts) {
    const ImageView frame = ts.frame;
    const auto& frame_rod_equipped = ts.frame_rod_equipped;
    auto& scene = ts.scene;
    auto& route = ts.route;
    auto& scene_water_view = ts.scene_water_view;
    auto& cur_scale = ts.cur_scale;
    auto& cur_feet = ts.cur_feet;
    auto& bypass_step_active = ts.bypass_step_active;

    // 分割前 ONNX/CV 预刹、钓后同机位零位移缓存复用、白线同帧融合去重观测与水体场景缓存。
    prepare_frame_scene_and_watch(ts);
    ts.cur_scale = ctx.mapper->scale();
    ts.cur_feet = route_feet(*ctx.mapper);
    // #1630：台地跳跃后处于落地接续窗内时，压制抛竿、转向与整点杂项，连续 2 帧对齐前方白线或 2.5s 超时再恢复常规流程。
    if (patrol_jump.enabled && patrol_jump.recovering) {
        constexpr double kRadToDeg = 180.0 / std::numbers::pi;
        const double bearing_deg =
            (route.status == RouteStatus::Follow)
                ? (common::wrap_rad_pi(route.angle - kHeadingForward) * kRadToDeg)
                : 180.0;
        const auto landing = patrol_jump.evaluate_landing(
            route.status == RouteStatus::Follow,
            route.status == RouteStatus::End,
            bearing_deg,
            ctx.clock->now_s());
        if (landing == PondJumpLandingStatus::Waiting) {
            ctx.clock->sleep_s(kPondJumpPollTickS);
            return PondFlow::ContinueTick;
        }
        if (landing == PondJumpLandingStatus::Rejoined) {
            detail::emit_info(ctx, "跳跃后已重新识别前方白线，继续巡逻。");
        } else if (landing == PondJumpLandingStatus::TimedOut) {
            detail::emit_info(ctx, "跳跃后未能接续白线，恢复原有路线处理。");
        }
    }
    const double cur_feet_x_720 = static_cast<double>(cur_feet.x) / std::max(0.25, cur_scale);
    const double cur_feet_y_720 = static_cast<double>(cur_feet.y) / std::max(0.25, cur_scale);
    // 开局首次见到水体时，按水体位于视角左半屏（-1）还是右半屏（+1）永久锁定固定保水侧；
    // 白线模式下若开局 (!moved) 具备自动转镜对齐能力且初始水体在左侧，优先一次性转向右侧固定保水（+1），
    // 使干岸位于左侧 -1132px 畅通拉杆区，普适规避移动端右下角抛竿钮距右屏边仅 +132px 的截断瓶颈。
    if (!inner_bank_enabled && locked_water_side == 0 && cfg.route_material == "white_line" &&
        !scene_water_view.empty()) {
        const int init_side = detect_initial_pond_water_side_720(
            scene_water_view, geometry, cur_scale, cur_feet_x_720, cur_feet_y_720);
        if (init_side != 0) {
            if (!moved && init_side < 0 && cfg.auto_lock_pitch && cfg.fishing.use_onnx &&
                need_water_cam_realign) {
                locked_water_side = 1;
                detail::emit_info(ctx, "初始水体在视角左侧，白线模式优先转向右侧固定保水以规避右屏边摇杆截断");
            } else {
                locked_water_side = init_side;
                detail::emit_info(ctx, locked_water_side < 0
                                           ? "初始水体在视角左侧，锁定左侧固定保水并以此确定巡逻方向"
                                           : "初始水体在视角右侧，锁定右侧固定保水并以此确定巡逻方向");
            }
        }
    }
    // 屏幕视角固定侧边保水对齐（单镜头控制器）：
    // 仅在开局 (!moved)、脱困/钓鱼恢复俯视角、或水体彻底丢失/翻到对侧连续 2 帧 (need_water_cam_realign) 时才介入。
    const bool can_search_missing_water =
        (inland_ai != nullptr) && need_water_cam_realign && (locked_water_side != 0 || !moved);
    const bool want_water_cam_align =
        !inner_bank_enabled &&
        cfg.auto_lock_pitch && cfg.fishing.use_onnx &&
        (!scene_water_view.empty() || can_search_missing_water) &&
        !need_stall_reseat && !need_stall_bypass_plan &&
        stall_bypass_remaining == 0 && stall_heal_stage == StallHealStage::None &&
        need_water_cam_realign;
    if (want_water_cam_align) {
        const int max_passes = !moved ? 7 : 2;
        const double deadband_deg =
            (locked_water_side != 0)
                ? (moved ? 18.0 : 16.0)
                : (moved ? 20.0 : 15.0);
        const double max_step_dx = 260.0;
        const double deg_per_px = nav_profile.top_down_deg_per_px_720;
        bool turned_any = false;
        ImageView align_water = scene_water_view;
        detail::PondSceneSegment align_scene_buf{};
        Image align_frame_buf;
        double align_heading_rad = (route.status == RouteStatus::Follow) ? route.heading : heading;
        for (int pass = 0; pass < max_passes && !ctx.should_stop() && !elapsed(ctx, deadline); ++pass) {
            double yaw_dx = 0.0;
            const auto wc = !align_water.empty()
                                ? compute_weighted_water_centroid_720(
                                      align_water, geometry, cur_scale, cur_feet_x_720, cur_feet_y_720)
                                : std::nullopt;
            if (wc.has_value()) {
                if (locked_water_side == 0 && cfg.route_material == "white_line") {
                    const int init_side = detect_initial_pond_water_side_720(
                        align_water, geometry, cur_scale, cur_feet_x_720, cur_feet_y_720);
                    if (init_side != 0) {
                        if (!moved && init_side < 0) {
                            locked_water_side = 1;
                            detail::emit_info(ctx, "寻水定位在视角左侧，白线模式优先转向右侧固定保水以规避右屏边摇杆截断");
                        } else {
                            locked_water_side = init_side;
                            detail::emit_info(ctx, locked_water_side < 0
                                                       ? "寻水定位在视角左侧，锁定左侧固定保水并以此确定巡逻方向"
                                                       : "寻水定位在视角右侧，锁定右侧固定保水并以此确定巡逻方向");
                        }
                    }
                }
                const double target_bearing_deg =
                    static_cast<double>(locked_water_side) * kPondWaterSideTargetBearingDeg;
                const double w_dx = wc->x - cur_feet_x_720;
                const double w_dy_up = cur_feet_y_720 - wc->y;
                const double w_bearing = std::atan2(w_dx, w_dy_up) * (180.0 / std::numbers::pi);
                const double w_signed = w_bearing * static_cast<double>(locked_water_side);
                const double h_err_deg =
                    std::isfinite(align_heading_rad)
                        ? (common::wrap_rad_pi(align_heading_rad - (-common::kPi * 0.5)) *
                           (180.0 / common::kPi))
                        : 180.0;
                if (moved && locked_water_side != 0 && std::isfinite(align_heading_rad) &&
                    w_signed >= -20.0 && w_signed <= 165.0 && std::abs(h_err_deg) <= 135.0) {
                    if (std::abs(h_err_deg) >= 16.0) {
                        yaw_dx = std::clamp((h_err_deg / deg_per_px) * 0.85, -max_step_dx, max_step_dx);
                    } else {
                        yaw_dx = 0.0;
                    }
                } else {
                    yaw_dx = compute_pond_water_camera_yaw_dx720(
                        wc->x, wc->y, cur_feet_x_720, cur_feet_y_720,
                        deg_per_px, deadband_deg, max_step_dx, target_bearing_deg);
                }
            } else if (locked_water_side != 0) {
                yaw_dx = static_cast<double>(locked_water_side) * 200.0;
            } else if (!moved) {
                yaw_dx = 200.0;
            } else {
                break;
            }
            if (std::abs(yaw_dx) < 24.0) break;
            if (!turned_any) {
                release_sprint_hold(TouchReleaseReason::Interact);
                detail::emit_info(
                    ctx,
                    std::string("鱼塘视角固定") +
                        (locked_water_side < 0 ? "左侧" : (locked_water_side > 0 ? "右侧" : "前方")) +
                        "保水对齐（drag_dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) + "）");
            }
            (void)stick.drag_camera(yaw_dx, 0.0, 6, 0.014, /*resume_move=*/false);
            apply_camera_yaw_rotation(yaw_dx * deg_per_px);
            align_heading_rad = rotate_pond_angle_by_camera_yaw(align_heading_rad, yaw_dx * deg_per_px);
            turned_any = true;
            // 等待相机旋转画面稳定后再复采水面质心。
            ctx.clock->sleep_s(0.10);
            if (pass + 1 < max_passes && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                auto recap = ctx.frames->capture();
                if (!recap.ok() || recap.value.empty()) break;
                align_frame_buf = std::move(recap.value);
                align_scene_buf = segment_frame(align_frame_buf.view());
                align_water = pond_scene_water_valid(align_scene_buf)
                                  ? align_scene_buf.water.mask_small.view()
                                  : ImageView{};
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
    struct CandidateFollowPick {
        std::optional<LineObservation> route;
        bool preserved_water_side = false;
    };
    auto pick_follow_route_from_candidates = [&](const double* candidates,
                                                 std::size_t count,
                                                 bool allow_side_fallback,
                                                 double max_turn_rad = 0.0,
                                                 double max_fallback_fwd_err_deg = 180.0) -> CandidateFollowPick {
        CandidateFollowPick pick{};
        std::optional<LineObservation> fallback_follow;
        double best_fb_fwd_err_deg = max_fallback_fwd_err_deg;
        for (std::size_t i = 0; i < count; ++i) {
            auto resolved = observe_pond_route(frame, candidates[i], scene, &ts.frame_cv_wl_cache);
            if (resolved.status != RouteStatus::Follow) {
                continue;
            }
            if (ray_hits_water(scene_water_view, geometry, cur_feet, resolved.angle, cur_scale, false)) {
                continue;
            }
            if (max_turn_rad > 0.0 &&
                std::abs(std::remainder(resolved.heading - heading, 2.0 * std::numbers::pi)) >= max_turn_rad) {
                continue;
            }
            if (locked_water_side == 0 ||
                heading_preserves_water_side(
                    scene_water_view, geometry, cur_feet, resolved.heading, locked_water_side, cur_scale)) {
                pick.route = std::move(resolved);
                pick.preserved_water_side = true;
                return pick;
            }
            if (allow_side_fallback) {
                if (max_fallback_fwd_err_deg < 179.0) {
                    const double resolved_fwd_err_deg =
                        std::abs(std::remainder(resolved.heading - kHeadingForward, 2.0 * std::numbers::pi) *
                                 (180.0 / std::numbers::pi));
                    if (resolved_fwd_err_deg <= best_fb_fwd_err_deg) {
                        best_fb_fwd_err_deg = resolved_fwd_err_deg;
                        fallback_follow = std::move(resolved);
                    }
                } else if (!fallback_follow.has_value()) {
                    fallback_follow = std::move(resolved);
                }
            }
        }
        if (allow_side_fallback && fallback_follow.has_value()) {
            pick.route = std::move(fallback_follow);
            pick.preserved_water_side = false;
        }
        return pick;
    };

    // 开局尚未建立巡逻方向时，以 locked_water_side（水体在左/右）唯一确定沿白线前进方向。
    const bool startup_side_mismatch =
        !moved && route.status == RouteStatus::Follow && locked_water_side != 0 &&
        cfg.route_material == "white_line" && !scene_water_view.empty() &&
        !heading_preserves_water_side(
            scene_water_view, geometry, cur_feet, route.heading, locked_water_side, cur_scale);
    if (!inner_bank_enabled && !moved && (route.status != RouteStatus::Follow || startup_side_mismatch) &&
        cfg.route_material == "white_line") {
        const double side_d = (locked_water_side != 0) ? static_cast<double>(locked_water_side) : 1.0;
        const double kStartupHeadings[6] = {
            -std::numbers::pi * 0.5,
            std::remainder(-std::numbers::pi * 0.5 + side_d * (std::numbers::pi * 0.25), 2.0 * std::numbers::pi),
            std::remainder(-std::numbers::pi * 0.5 - side_d * (std::numbers::pi * 0.25), 2.0 * std::numbers::pi),
            0.0,
            std::numbers::pi,
            std::numbers::pi * 0.5,
        };
        auto pick = pick_follow_route_from_candidates(
            kStartupHeadings, std::size(kStartupHeadings), route.status != RouteStatus::Follow);
        if (pick.route.has_value()) {
            route = std::move(*pick.route);
            heading = route.heading;
            detail::emit_info(ctx,
                              pick.preserved_water_side ? "开局按固定水体侧自动确定脚下白线巡逻方向"
                                                        : "开局自动对齐脚下白线方向，开始沿线巡逻");
        }
    } else if (!inner_bank_enabled && moved && (fishing_last_tick || just_water_cam_aligned) &&
               cfg.route_material == "white_line") {
        const double resume_fwd_err_deg =
            (route.status == RouteStatus::Follow)
                ? std::abs(std::remainder(route.heading - (-std::numbers::pi * 0.5), 2.0 * std::numbers::pi) *
                           (180.0 / std::numbers::pi))
                : 180.0;
        const bool resume_backward_arm = just_water_cam_aligned && resume_fwd_err_deg > 95.0;
        const bool resume_side_mismatch =
            route.status == RouteStatus::Follow && locked_water_side != 0 && !scene_water_view.empty() &&
            !heading_preserves_water_side(
                scene_water_view, geometry, cur_feet, route.heading, locked_water_side, cur_scale);
        if (route.status != RouteStatus::Follow || resume_backward_arm || resume_side_mismatch) {
            int preferred_sign = (locked_water_side != 0)
                                     ? locked_water_side
                                     : ((pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign);
            if (preferred_sign == 0) {
                preferred_sign =
                    select_dry_orthogonal_side(scene_water_view, geometry, cur_feet, heading, cur_scale);
            }
            const int first_sign = (preferred_sign != 0) ? preferred_sign : -1;
            const double cand_headings[6] = {
                -std::numbers::pi * 0.5,
                std::remainder(-std::numbers::pi * 0.5 + static_cast<double>(first_sign) * (std::numbers::pi * 0.25),
                               2.0 * std::numbers::pi),
                std::remainder(-std::numbers::pi * 0.5 - static_cast<double>(first_sign) * (std::numbers::pi * 0.25),
                               2.0 * std::numbers::pi),
                heading,
                std::remainder(-std::numbers::pi * 0.5 + static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                               2.0 * std::numbers::pi),
                std::remainder(-std::numbers::pi * 0.5 - static_cast<double>(first_sign) * (std::numbers::pi * 0.5),
                               2.0 * std::numbers::pi),
            };
            // Run 33：绝不把 >125° 反向臂（如 +176°）收入 fallback_follow，避免钓后原地错转 90° 触发连转失线。
            auto pick = pick_follow_route_from_candidates(
                cand_headings, std::size(cand_headings), route.status != RouteStatus::Follow, 0.0, 125.0);
            if (pick.route.has_value()) {
                route = std::move(*pick.route);
                heading = route.heading;
                detail::emit_info(ctx,
                                  pick.preserved_water_side ? "钓后/转视角按固定水体侧重锁白线方向，继续沿线巡逻"
                                                            : "钓后/转视角自动重锁脚下白线方向，继续沿线巡逻");
            }
        }
    }
    just_water_cam_aligned = false;
    if (route.status == RouteStatus::Ambiguous &&
        (returned_from_guide_back || pivot_turn_active || turn_hint_sign != 0 ||
         pivot_lock.lock_sign != 0 || locked_water_side != 0)) {
        int preferred_sign = (locked_water_side != 0)
                                 ? locked_water_side
                                 : ((pivot_lock.lock_sign != 0) ? pivot_lock.lock_sign : turn_hint_sign);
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
        // Run 47-A：已锁定保水侧时，严禁兜底采纳偏离正前 >125° 的反向臂（防止反向臂诱发 -90° 面墙转镜大折返）。
        auto pick = pick_follow_route_from_candidates(
            cand_headings, std::size(cand_headings), /*allow_side_fallback=*/true,
            0.0, (locked_water_side != 0) ? 125.0 : 180.0);
        if (pick.route.has_value()) {
            route = std::move(*pick.route);
            heading = route.heading;
            detail::emit_info(ctx,
                              pick.preserved_water_side
                                  ? "回线/入线遇双臂歧义，按固定水体侧选定单向前行航向恢复跟线"
                                  : "回线/入线遇双臂歧义，已沿无水侧有效航向恢复跟线");
        }
    }
    ts.guiding_back = false;
    ts.canopy_coasting = false;
    ts.bypass_step_active = false;

    // P0-3 停滞自愈阶段 1：先作为 preamble -> align_stall 跨调用探针抖动的二次防线，
    // 若探针在本拍刚翻转出强正向活跃垂钓态则优先收杆（受单轮停滞上限与失败退避保护），
    // 确认空闲后再核验持竿且原方向非临水后执行原位 reseat；若原方向已临水则升级至阶段 2 无水侧正交绕障。
    if (need_stall_reseat) {
        if (try_retract_stall_active_line(frame, ctx.clock->now_s(), "摇杆重按自愈")) {
            return PondFlow::ContinueTick;
        }
        need_stall_reseat = false;
        if (cfg.auto_lock_pitch && water_edge_bridge_steps > 0 &&
            !ctx.should_stop() && !elapsed(ctx, deadline)) {
            release_sprint_hold(TouchReleaseReason::Risk);
            (void)lock_top_down_pitch(ctx, stick, nav_profile.post_fish_pitch_passes_cap);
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
                    ctx.clock->sleep_s(nav_profile.sprint_step_dur_s);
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

    // P0-3 停滞自愈阶段 2：作为跨阶段二次防线先排除强正向活跃垂钓滞留（含同拍 wet_for_reseat 升级路径），
    // 再基于当前帧 water_mask 选择无水侧正交绕障微步；若正交两侧均邻水则向背水干燥扇区撤离 1-2 步。
    if (need_stall_bypass_plan) {
        if (try_retract_stall_active_line(frame, ctx.clock->now_s(), "绕障规划自愈")) {
            return PondFlow::ContinueTick;
        }
        need_stall_bypass_plan = false;
        reseat_guard.reset();
        const int dry_side = select_dry_orthogonal_side(
            scene_water_view, geometry, cur_feet, last_move_angle, cur_scale);
        const int remaining_budget = std::max(0, kMaxPondObstacleBypassSteps - stall_bypass_steps_total);
        if (dry_side != 0 && remaining_budget > 0) {
            release_sprint_hold(TouchReleaseReason::Risk);
            stall_heal_stage = StallHealStage::Bypassing;
            stall_bypass_wrap_after_backout = false;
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
            const auto back_candidates = build_pond_backout_candidates(last_move_angle, away_water, pref_nudge);
            for (const double cand : back_candidates) {
                if (!ray_hits_water(scene_water_view, geometry, cur_feet, cand, cur_scale, false)) {
                    backout_ang = cand;
                    break;
                }
            }
            bool narrow_rim_fallback = false;
            if (!backout_ang.has_value() && !scene.white_line_mask.empty()) {
                const int wl_cnt = common::mask_count_nonzero(scene.white_line_mask.view());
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
                stall_bypass_wrap_after_backout = false;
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
        const PondBypassStepMode step_mode = select_pond_bypass_step_mode(
            stall_bypass_backout_tried, stall_bypass_wrap_after_backout, stall_bypass_remaining);
        const bool final_wrap_step = (stall_bypass_remaining == 1) || stall_bypass_backout_tried;
        std::optional<double> chosen_ang;
        if (step_mode == PondBypassStepMode::WrapAroundOriginalAfterBackout) {
            const double orig_forward_ang =
                std::remainder(stall_bypass_base_angle + std::numbers::pi, 2.0 * std::numbers::pi);
            chosen_ang = pick_dry_bypass_angle(
                scene_water_view, geometry, cur_feet, orig_forward_ang,
                stall_bypass_side, /*final_wrap_step=*/true, cur_scale);
            if (!chosen_ang.has_value() &&
                (stall_bypass_narrow_rim ||
                 !ray_hits_water(scene_water_view, geometry, cur_feet, stall_bypass_base_angle, cur_scale, false))) {
                chosen_ang = stall_bypass_base_angle;
            }
        } else if (step_mode == PondBypassStepMode::BackoutDirect &&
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
                    ImageView check_wl_view;
                    Image check_wl_local;
                    if (!scene.white_line_mask.empty() || !scene.soil_mask.empty()) {
                        if (ts.frame_cv_wl_cache.empty()) {
                            ts.frame_cv_wl_cache = nav::fuse_all_day_white_line_mask(
                                frame, scene.white_line_mask.view(), scene_water_view,
                                ctx.mapper, scene.soil_mask.view());
                        }
                        check_wl_view = ts.frame_cv_wl_cache.view();
                    } else {
                        check_wl_local = nav::extract_adaptive_white_line_ridge(frame, scene_water_view, ctx.mapper);
                        check_wl_view = check_wl_local.view();
                    }
                    if (!check_wl_view.empty() &&
                        !has_forward_route_continuation(check_wl_view, route.nearest, route.heading, cur_scale)) {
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
                std::optional<LineObservation> best_alt =
                    pick_follow_route_from_candidates(
                        corner_candidates,
                        std::size(corner_candidates),
                        /*allow_side_fallback=*/false,
                        /*max_turn_rad=*/2.10)
                        .route;
                if (!best_alt.has_value() && same_spot_ping_pong >= 2) {
                    const auto rev_r = observe_pond_route(frame, *recent_gb_angle, scene, &ts.frame_cv_wl_cache);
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
