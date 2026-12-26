#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::handle_lost_coast_escape(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const OceanSegmentResult& ocean = ts.scene.ocean;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    (void)fv;
    (void)now;
    (void)ocean;
    (void)pier_state;

    if (lost_coast_streak >= 6 && (deadline - ctx.clock->now_s() >= 3.5)) {
        stick.release_move();
        nav_trk.flush_yaw();
        // 综合 S3 内陆草地/雪地/全天候沙滩与浪花浅滩护栏：
        // 0 草/0 雪的浅滩、浪花水线或湿暗沙滩严禁误判内陆触发无端中段 180° 折返（转交下方平视扫海重锁）；
        // 真正进入绿草/星草/雪地无水区立即 180° 折返。
        auto relock_sea_side_clean = [&](OceanSide s_new) {
        apply_locked_side(s_new);
        smoothed_bearing_deg.reset();
        cruise_yaw_ctrl.reset();
        prev_raw_bearing_deg.reset();
        lost_coast_streak = 0;
        prev_frame = {};
    };
    const bool completely_inland = should_trigger_completely_inland_uturn(
            s3_dec.ocean_lost_reason == petit::coastal::CoastalOceanLostReason::InlandNoWater,
            scene.raw_deep_ocean_ratio,
            scene.ocean.ocean_ratio,
            coast.horizon_ocean_ratio,
            scene.beach_sand_ratio,
            scene.inland_grass_ratio,
            scene.inland_snow_ratio,
            scene.on_tidal_flat,
            scene.tidal_ratio);
        // 视野里彻底没海：已经走进内陆了。先 180° 掉头沿来路折返，再按需复核找海。
        if (completely_inland) {
            const OceanSide pre_inland_side = side;
            auto eval_hud_scan_valid = [&](const ImageView& rfv, const CoastalSceneSegment& rsc,
                                           double deep_min, Image* out_ext_hud = nullptr) -> ScanLockOceanValidity {
                const ImageView r_deep = rsc.raw_deep_mask_small.empty()
                                             ? rsc.ocean.mask_small.view()
                                             : rsc.raw_deep_mask_small.view();
                const Image r_ext = extend_ocean_with_surf(rfv, r_deep, rsc.pier_mask_small.view());
                const Image r_deep_hud =
                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(r_deep, ctx.mapper);
                Image r_ext_hud =
                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(r_ext.view(), ctx.mapper);
                const ScanLockOceanValidity rv = evaluate_scan_lock_ocean_validity(
                    r_deep_hud.view(), r_ext_hud.view(), rsc.raw_deep_ocean_ratio, rsc.ocean.ocean_ratio,
                    rsc.on_tidal_flat, rsc.tidal_ratio, rsc.beach_sand_ratio,
                    rsc.inland_grass_ratio, rsc.inland_snow_ratio, deep_min, /*allow_seg_ratio_boost=*/true);
                if (out_ext_hud) *out_ext_hud = std::move(r_ext_hud);
                return rv;
            };
            bool turn_done = false;
            bool turn_flipped_side = false;
            OceanSide expected_new_side = side;
            if (now < post_pier_return_until) {
                if (petit::coastal::post_pier_return_has_water_sign(
                        scene.on_tidal_flat, scene.tidal_ratio, coast.feet_water_ratio,
                        coast.ahead_corridor_water_ratio)) {
                    detail::emit_info(ctx, "刚绕过木码头附近已有水线迹象，轻偏视角重锁海岸（禁止纯横切或 180° 折返）……");
                    const double peek_dx = (side == OceanSide::Left) ? -120.0 : 120.0;
                    if (stick.drag_camera(peek_dx, 0.0, 4, 0.014, false)) {
                        nav::record_cam_drag_yaw(nav, peek_dx);
                    }
                    smoothed_bearing_deg.reset();
                    cruise_yaw_ctrl.reset();
                    prev_frame = {};
                    ctx.clock->sleep_s(0.05);
                    return TickFlow::ContinueTick;
                }
                detail::emit_info(ctx, "刚绕过木码头仍偏干沙滩，沿原海侧归岸（保护距 75px，禁止 180° 折返撞回码头）……");
                return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 75.0,
                                            /*stop_on_pier=*/true);
            } else {
                petit::coastal::FalseLostSeaRecheckInput pre_recheck{};
                pre_recheck.raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio;
                pre_recheck.ocean_ratio = scene.ocean.ocean_ratio;
                pre_recheck.on_tidal_flat = scene.on_tidal_flat;
                pre_recheck.horizon_ocean_ratio = coast.horizon_ocean_ratio;
                pre_recheck.inland_grass_ratio = scene.inland_grass_ratio;
                pre_recheck.inland_snow_ratio = scene.inland_snow_ratio;
                if (petit::coastal::should_recheck_false_lost_sea(pre_recheck) &&
                    !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    const bool up_ok = stick.drag_camera(0.0, -135.0, 5, 0.014, false);
                    bool recheck_saw_sea = false;
                    if (up_ok) {
                        ctx.clock->sleep_s(0.12);
                    }
                    if (up_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        if (auto rcap = ctx.frames->capture(); rcap.ok() && !rcap.value.empty()) {
                            const ImageView rfv = rcap.value.view();
                            const CoastalSceneSegment rsc = seg_frame(rfv);
                            petit::coastal::FalseLostSeaRecheckInput post_recheck{};
                            post_recheck.raw_deep_ocean_ratio = rsc.raw_deep_ocean_ratio;
                            post_recheck.ocean_ratio = rsc.ocean.ocean_ratio;
                            post_recheck.on_tidal_flat = rsc.on_tidal_flat;
                            post_recheck.inland_grass_ratio = rsc.inland_grass_ratio;
                            post_recheck.inland_snow_ratio = rsc.inland_snow_ratio;
                            if (!rsc.ocean.mask_small.empty()) {
                                post_recheck.horizon_ocean_ratio =
                                    ahead_horizon_ocean_ratio(rsc.ocean.mask_small.view());
                                const CoastlineAnalysis rca = analyze_coastline(
                                    rsc.ocean.mask_small.view(), side, coast_track_offset);
                                post_recheck.horizon_ocean_ratio =
                                    std::max(post_recheck.horizon_ocean_ratio, rca.horizon_ocean_ratio);
                                post_recheck.ocean_ratio = std::max(post_recheck.ocean_ratio, rca.ocean_ratio);
                            }
                            recheck_saw_sea = petit::coastal::false_lost_sea_confirmed_sea(post_recheck);
                        }
                    }
                    if (recheck_saw_sea) {
                        const double return_press =
                            pitch_guard.compute_return_press_px(135.0, 70.0, ctx.clock->now_s());
                        (void)stick.drag_camera(0.0, return_press, 4, 0.014, false);
                        lost_coast_streak = 0;
                        false_lost_gate.reset();
                        smoothed_bearing_deg.reset();
                        cruise_yaw_ctrl.reset();
                        prev_raw_bearing_deg.reset();
                        prev_frame = {};
                        detail::emit_info(ctx, "轻抬头复核确认前方仍有浅海/白浪（假丢海），保留安全俯角跳过 180° 掉头");
                        return TickFlow::ContinueTick;
                    }
                    if (up_ok) {
                        (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                    }
                    if (!false_lost_gate.note(true)) {
                        detail::emit_info(ctx, "轻抬头复核仍未见海面，等待第 2 拍确认后再决定是否 180° 掉头……");
                        prev_frame = {};
                        return TickFlow::ContinueTick;
                    }
                }
                false_lost_gate.reset();
                // 草地/雪地反向自修复：仅在真正误入内陆草地/雪地（且非开阔浅滩）时执行；
                // 先向已知海侧轻转视角并即时复采，若已见真海直接重锁；否则按短步（1.0s）分段逃离，
                // 一旦回到低草沙滩（<10%）或浅滩（tr>=20%）立即停步找海，若草/雪占比反增则立刻中断防止越走越深。
                bool self_healed_to_sea = false;
                bool returned_to_beach = false;
                // r107：若当前视野已有明显浅滩/浪花（tidal_ratio >= 20%），说明角色仍在窄滩海边（并非深入内陆），
                // 严禁落入下方 force_inland_180 强制 180° 掉头把角色拧回刚离开的码头/草坡，
                // 先向已知海侧轻偏视角重锁海面；若仍未见深海则置 returned_to_beach 走就地平视找海。
                if (scene.tidal_ratio >= 0.20 &&
                    scene.raw_deep_ocean_ratio < 0.06 && coast.ocean_ratio < 0.10 &&
                    !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    const OceanSide esc_side = (side != OceanSide::None) ? side : last_known_side;
                    if (esc_side != OceanSide::None) {
                        const double sea_look_dx = (esc_side == OceanSide::Left) ? -125.0 : 125.0;
                        if (stick.drag_camera(sea_look_dx, 0.0, 4, 0.014, false)) {
                            nav::record_cam_drag_yaw(nav, sea_look_dx);
                        }
                        if (auto rc_tr = ctx.frames->capture(); rc_tr.ok() && !rc_tr.value.empty()) {
                            const CoastalSceneSegment rsc_tr = seg_frame(rc_tr.value.view());
                            if (rsc_tr.raw_deep_ocean_ratio >= 0.035 || rsc_tr.ocean.ocean_ratio >= 0.06) {
                                relock_sea_side_clean(esc_side);
                                self_healed_to_sea = true;
                                PETIT_DBG_LOG(
                                    ctx, "[PATROL_EVT] tidal_beach_peek_ok side=" +
                                             std::string(side == OceanSide::Left ? "L" : "R") +
                                             " tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                             "% oc=" + std::to_string(static_cast<int>(std::lround(rsc_tr.ocean.ocean_ratio * 100.0))) +
                                             "% deep=" + std::to_string(static_cast<int>(std::lround(rsc_tr.raw_deep_ocean_ratio * 100.0))) +
                                             "%（浅滩视野存在，向海侧偏镜重锁，禁止误判内陆掉头）");
                            }
                        }
                    }
                    if (!self_healed_to_sea) {
                        returned_to_beach = true;
                        PETIT_DBG_LOG(
                            ctx, "[PATROL_EVT] tidal_beach_hold tr=" +
                                     std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                     "%（浅滩仍在视野内，跳过 180° 内陆折返转就地扫海）");
                    }
                }
                if (!self_healed_to_sea && !returned_to_beach &&
                    (scene.inland_grass_ratio >= 0.16 || scene.inland_snow_ratio >= 0.18) &&
                    scene.raw_deep_ocean_ratio < 0.06 && coast.ocean_ratio < 0.10 &&
                    scene.tidal_ratio < 0.20 &&
                    !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    const OceanSide esc_side = (side != OceanSide::None) ? side : last_known_side;
                    Image cur_esc_frame;
                    Image cur_esc_pier;
                    bool has_cur_esc = false;
                    double prev_inland_ratio = std::max(scene.inland_grass_ratio, scene.inland_snow_ratio);
                    if (esc_side != OceanSide::None) {
                        const double sea_look_dx = (esc_side == OceanSide::Left) ? -135.0 : 135.0;
                        if (stick.drag_camera(sea_look_dx, 0.0, 4, 0.014, false)) {
                            nav::record_cam_drag_yaw(nav, sea_look_dx);
                        }
                        if (auto rc0 = ctx.frames->capture(); rc0.ok() && !rc0.value.empty()) {
                            cur_esc_frame = std::move(rc0.value);
                            const CoastalSceneSegment rsc0 = seg_frame(cur_esc_frame.view());
                            cur_esc_pier = rsc0.pier_mask_small.clone();
                            has_cur_esc = true;
                            prev_inland_ratio = std::max(rsc0.inland_grass_ratio, rsc0.inland_snow_ratio);
                            if (rsc0.raw_deep_ocean_ratio >= 0.05 || rsc0.ocean.ocean_ratio >= 0.10) {
                                relock_sea_side_clean(esc_side);
                                self_healed_to_sea = true;
                                PETIT_DBG_LOG(
                                    ctx, "[PATROL_EVT] inland_escape_peek_ok side=" +
                                             std::string(side == OceanSide::Left ? "L" : "R") +
                                             " oc=" + std::to_string(static_cast<int>(std::lround(rsc0.ocean.ocean_ratio * 100.0))) +
                                             "% deep=" + std::to_string(static_cast<int>(std::lround(rsc0.raw_deep_ocean_ratio * 100.0))) +
                                             "%（向海侧转镜即见真海，免掉头直接重锁）");
                            }
                        }
                    }
                    double last_valid_escape_angle =
                        (esc_side == OceanSide::Left)
                            ? VirtualJoystick::kPi
                            : ((esc_side == OceanSide::Right) ? 0.0 : (-VirtualJoystick::kPi * 0.5));
                    double deflect_rad = 0.0;
                    for (int seg_i = 0; !self_healed_to_sea && seg_i < 4 && !ctx.should_stop(); ++seg_i) {
                        const double seg_s = std::min(1.0, std::max(0.0, deadline - ctx.clock->now_s()));
                        if (seg_s <= 0.15) break;
                        const ImageView esc_fv = has_cur_esc ? cur_esc_frame.view() : fv;
                        const ImageView esc_pm = has_cur_esc ? cur_esc_pier.view() : scene.pier_mask_small.view();
                        const auto esc = detail::detect_inland_escape_vector(
                            esc_fv, esc_pm, last_valid_escape_angle, esc_side,
                            /*include_night_teal_turf=*/true);
                        if (!esc.decision.valid && seg_i == 0) {
                            break;
                        }
                        if (esc.decision.valid) {
                            last_valid_escape_angle = esc.decision.walk_angle_rad;
                        }
                        const double walk_a = esc.decision.walk_angle_rad + deflect_rad;
                        PETIT_IF_DEBUG(
                            const int walk_deg = static_cast<int>(std::lround(walk_a * 180.0 / VirtualJoystick::kPi));
                            PETIT_DBG_LOG(
                                ctx, "[PATROL_EVT] inland_escape seg=" + std::to_string(seg_i + 1) +
                                         " side=" + (esc_side == OceanSide::Left ? "L" : (esc_side == OceanSide::Right ? "R" : "?")) +
                                         " grass=" + std::to_string(static_cast<int>(std::lround(esc.grass_ratio * 100.0))) +
                                         "% snow=" + std::to_string(static_cast<int>(std::lround(esc.snow_ratio * 100.0))) +
                                         "% walk=" + std::to_string(walk_deg) + "°");
                        );
                        const auto wr = walk_coastal_guarded(
                            ctx, stick, nav, walk_a, seg_s,
                            OceanSide::None, coast_track_offset,
                            /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                            /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                            0.06, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                            /*require_deep_ocean_stop=*/true);
                        if (wr == GuardWalkStatus::Stopped) break;
                        if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                            cur_esc_frame = std::move(rc.value);
                            const ImageView rfv = cur_esc_frame.view();
                            const CoastalSceneSegment rsc = seg_frame(rfv);
                            cur_esc_pier = rsc.pier_mask_small.clone();
                            has_cur_esc = true;
                            const ScanLockOceanValidity rv = eval_hud_scan_valid(rfv, rsc, 0.035);
                            const double cur_inland = std::max(rsc.inland_grass_ratio, rsc.inland_snow_ratio);
                            if (rv.valid && rv.confirmed_side != OceanSide::None && cur_inland < 0.25) {
                                apply_locked_side(rv.confirmed_side);
                                prev_raw_bearing_deg.reset();
                                lost_coast_streak = 0;
                                prev_frame = {};
                                self_healed_to_sea = true;
                                PETIT_DBG_LOG(
                                    ctx, "[PATROL_EVT] inland_escape_ok seg=" + std::to_string(seg_i + 1) +
                                             " side=" + (side == OceanSide::Left ? "L" : "R") +
                                             "（草地/雪地反向自修复已返回海边）");
                                break;
                            }
                            // 已回到低草沙滩或浅滩：立刻停止盲走，交由下方平视扫海就地重锁海面，防止冲过窄滩再次钻进草地。
                            // R126: 仅在草/雪占比本身已降到 <22% 时才信任 tidal_ratio>=20%，防止假浅滩在 50% 草地上提前中止逃离。
                            if (cur_inland < 0.10 || (rsc.tidal_ratio >= 0.20 && cur_inland < 0.22)) {
                                returned_to_beach = true;
                                PETIT_DBG_LOG(
                                    ctx, "[PATROL_EVT] inland_escape_beach seg=" + std::to_string(seg_i + 1) +
                                             " inland=" + std::to_string(static_cast<int>(std::lround(cur_inland * 100.0))) +
                                             "% tr=" + std::to_string(static_cast<int>(std::lround(rsc.tidal_ratio * 100.0))) +
                                             "%（已回到滩面，停止盲走转扫海重锁）");
                                break;
                            }
                            // 若本段逃离反而让草/雪占比显著上升（>=+15% 且 >=40%），说明该方向越走越深，立刻终止并转掉头/扫海。
                            if (cur_inland >= prev_inland_ratio + 0.15 && cur_inland >= 0.40) {
                                PETIT_DBG_LOG(
                                    ctx, "[PATROL_EVT] inland_escape_abort seg=" + std::to_string(seg_i + 1) +
                                             " inland=" + std::to_string(static_cast<int>(std::lround(cur_inland * 100.0))) +
                                             "%（草/雪反增，中止逃离防深入内陆）");
                                break;
                            }
                            prev_inland_ratio = cur_inland;
                            if (wr == GuardWalkStatus::Stalled || wr == GuardWalkStatus::Pier) {
                                deflect_rad = (seg_i % 2 == 0) ? 0.96 : -0.96; // ±55° 绕开障碍继续背离草/雪
                            } else {
                                deflect_rad = 0.0;
                            }
                        } else {
                            break;
                        }
                    }
                }
                if (self_healed_to_sea) {
                    return TickFlow::ContinueTick;
                }
                // R54：若草/雪逃离已确认回到低草沙滩或浅滩（returned_to_beach），禁止落入下方 180° 强制掉头
                // 又把角色拧回内陆草坡，直接交由下方即时复核与平视扫海就地重锁海岸。
                if (!returned_to_beach) {
                    detail::emit_info(
                        ctx, "视野内彻底无海面（确认误入内陆 oc=" +
                                 std::to_string(static_cast<int>(std::lround(scene.ocean.ocean_ratio * 100.0))) +
                                 "% deep=" +
                                 std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                                 "% tr=" +
                                 std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                 "% grass=" +
                                 std::to_string(static_cast<int>(std::lround(scene.inland_grass_ratio * 100.0))) +
                                 "% snow=" +
                                 std::to_string(static_cast<int>(std::lround(scene.inland_snow_ratio * 100.0))) +
                                 "%），先 180° 掉头折返再平视找海……");
                    turn_done = do_turn_around(/*force_inland_180=*/true);
                    turn_flipped_side =
                        turn_done && (side != OceanSide::None) &&
                        (pre_inland_side == OceanSide::None || side != pre_inland_side);
                    expected_new_side = side;
                }
            }
            if (ctx.should_stop()) return TickFlow::BreakLoop;
            // 复核口径与主循环完全一致（同 cfg.use_onnx + extend_ocean_with_surf + HUD 遮罩）：
            // 一旦 do_turn_around() 已完成有效 180° 翻侧并锁定新侧，严禁后置复核或无约束 scan_360 将 side 静默回弹回原侧。
            bool found = false;
            bool post_turn_cap_ok = false;
            bool post_turn_deep_inland = false;
            double retreat_prev_grass = -1.0;
            double post_turn_snow_ratio = 0.0;
            double post_turn_tidal_ratio = 0.0;
            if (auto post_turn_cap = ctx.frames->capture();
                post_turn_cap.ok() && !post_turn_cap.value.empty()) {
                post_turn_cap_ok = true;
                const ImageView pfv = post_turn_cap.value.view();
                const CoastalSceneSegment post_turn_sc =
                    seg_frame(pfv);
                post_turn_snow_ratio = post_turn_sc.inland_snow_ratio;
                post_turn_tidal_ratio = post_turn_sc.tidal_ratio;
                Image post_surf;
                if (post_turn_sc.ocean.ocean_ratio >= 0.025) {
                    post_surf = extend_ocean_with_surf(
                        pfv, post_turn_sc.ocean.mask_small.view(), post_turn_sc.pier_mask_small.view());
                }
                const ImageView post_raw_v =
                    post_surf.empty() ? post_turn_sc.ocean.mask_small.view() : post_surf.view();
                const Image post_hud =
                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(post_raw_v, ctx.mapper);
                const double post_star_grass = detail::detect_front_star_grass_ratio(
                    pfv, post_hud.view(), post_turn_sc.pier_mask_small.view(),
                    post_turn_sc.tidal_mask_small.view());
                retreat_prev_grass = std::max(post_turn_sc.inland_grass_ratio, post_star_grass);
                const bool post_has_ocean =
                    (post_turn_sc.raw_deep_ocean_ratio >= 0.025 ||
                     post_turn_sc.ocean.ocean_ratio >= 0.04 ||
                     post_turn_sc.on_tidal_flat) &&
                    retreat_prev_grass < 0.25;
                post_turn_deep_inland =
                    (retreat_prev_grass >= 0.18 || post_turn_sc.inland_snow_ratio >= 0.25);
                if (post_has_ocean) {
                    const OceanSide post_side = detect_ocean_side(post_hud.view());
                    if (turn_flipped_side) {
                        // 保持目标新侧稳定，禁止将刚完成 180° 翻侧的 side 覆写回掉头前原侧。
                        if (post_side != OceanSide::None && post_side != pre_inland_side) {
                            side = post_side;
                        } else {
                            side = expected_new_side;
                        }
                    } else if (post_side != OceanSide::None &&
                               (pre_inland_side == OceanSide::None || post_side == pre_inland_side)) {
                        side = post_side;
                    }
                    found = true;
                    if (turn_flipped_side) {
                        detail::emit_info(ctx, std::string("掉头翻侧复核保持新海侧锁定：海面在") + coastal_side_cn(side));
                    }
                }
            }
            if (!found && turn_done && post_turn_deep_inland && !ctx.should_stop()) {
                // 已完成实打实 180° 掉头且仍身处内陆草地：沿新正前方分段试探折返走出星草/干沙滩
                //（配碰撞停步与草地递减监控，见真海立即重锁海岸线）。
                detail::emit_info(ctx, "180° 折返后沿新正前方试探走出内陆草地返岸……");
                for (int seg_i = 0; seg_i < 2 && !ctx.should_stop(); ++seg_i) {
                    const double seg_s = std::min(1.8, std::max(0.0, deadline - ctx.clock->now_s()));
                    if (seg_s <= 0.15) break;
                    const auto wr = walk_coastal_guarded(
                        ctx, stick, nav, -VirtualJoystick::kPi * 0.5, seg_s,
                        OceanSide::None, coast_track_offset,
                        /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                        /*require_deep_ocean_stop=*/true);
                    if (wr == GuardWalkStatus::Stopped) break;
                    if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                        const ImageView rfv = rc.value.view();
                        const CoastalSceneSegment rsc =
                            seg_frame(rfv);
                        Image r_ext_hud;
                        const ScanLockOceanValidity rv = eval_hud_scan_valid(rfv, rsc, 0.040, &r_ext_hud);
                        if (rv.valid && rv.confirmed_side != OceanSide::None) {
                            side = (turn_flipped_side && pre_inland_side != OceanSide::None &&
                                    rv.confirmed_side == pre_inland_side)
                                       ? expected_new_side
                                       : rv.confirmed_side;
                            found = true;
                            detail::emit_info(ctx, std::string("180° 折返走出内陆重锁海岸：海面在") + coastal_side_cn(side));
                            break;
                        }
                        if (wr == GuardWalkStatus::Stalled || wr == GuardWalkStatus::Pier) {
                            break;
                        }
                        const double cur_star_g = detail::detect_front_star_grass_ratio(
                            rfv, r_ext_hud.view(), rsc.pier_mask_small.view(), rsc.tidal_mask_small.view());
                        const double cur_g = std::max(rsc.inland_grass_ratio, cur_star_g);
                        const bool grass_dropped = (retreat_prev_grass >= 0.0) && (cur_g + 0.06 <= retreat_prev_grass);
                        const bool reached_sand = (rsc.beach_sand_ratio >= 0.35 && cur_g < 0.30);
                        retreat_prev_grass =
                            (retreat_prev_grass < 0.0) ? cur_g : std::min(retreat_prev_grass, cur_g);
                        if (!grass_dropped && !reached_sand) {
                            break;
                        }
                    } else {
                        break;
                    }
                }
            }
            const double inland_now_t = ctx.clock->now_s();
            const bool recent_inland_uturn = (inland_now_t - last_inland_uturn_t) <= 25.0;
            last_inland_uturn_t = inland_now_t;
            // R105 + P1-31：严禁在抓帧失败（无草地证据）、仍见浅滩 (tidal>=12%) 或草/雪未深陷 (<48%) 时误触发耗时 70s 的拜访回家复位！
            // 仅当新鲜抓帧确认深陷内陆草/雪 (>=48%) 且完全无浅滩时才执行拜访复位；否则交由下方直接扫海重锁（2s 恢复）。
            if (!found && post_turn_cap_ok && post_turn_tidal_ratio < 0.12 &&
                (retreat_prev_grass >= 0.48 || post_turn_snow_ratio >= 0.48)) {
                const auto vr = try_coastal_visit_reset("误入内陆草地自动回码头复位", /*reset_no_catch_after=*/false);
                if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                    lost_coast_streak = 0;
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
                if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                    return TickFlow::BreakLoop;
                }
            }
            if (!found && turn_flipped_side && !post_turn_deep_inland && !recent_inland_uturn) {
                // 首次 180° 翻侧且未深陷草/雪内陆：先沿新正前方试探走出盲区 1.2s（见海即停），再交回主循环，
                // 彻底杜绝站在同一沙丘盲区里反复 180° 原地打转。
                side = expected_new_side;
                const double step_s = std::min(1.2, std::max(0.0, deadline - ctx.clock->now_s()));
                if (step_s > 0.15 && !ctx.should_stop()) {
                    (void)walk_coastal_guarded(
                        ctx, stick, nav, -VirtualJoystick::kPi * 0.5, step_s,
                        side, coast_track_offset,
                        /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        0.06, 0.10, 3, nullptr, /*stop_on_pier=*/true, seg_ai);
                }
                found = true;
                detail::emit_info(ctx, std::string("掉头翻侧后沿新方向探步 1.2s 脱出盲区并信任新海侧锁定：海面在") + coastal_side_cn(side));
            }
            if (!found) {
                const OceanSide pre_beach_rescan_side =
                    turn_flipped_side ? expected_new_side
                                      : ((side != OceanSide::None) ? side : last_known_side);
                OceanSide scan_side = pre_beach_rescan_side;
                const double scan_dir_hint =
                    (pre_beach_rescan_side == OceanSide::Left)
                        ? -1.0
                        : ((pre_beach_rescan_side == OceanSide::Right) ? 1.0 : 0.0);
                found = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scan_side,
                                          coast_track_offset, seg_ai, /*require_turn=*/false,
                                          /*deep_confirm_min=*/0.025, nullptr, /*max_sweep_s=*/4.2,
                                          /*force_scan_sign=*/scan_dir_hint);
                if (found) {
                    if (turn_flipped_side && pre_inland_side != OceanSide::None &&
                        scan_side == pre_inland_side) {
                        side = expected_new_side;
                    } else if (!turn_flipped_side && pre_beach_rescan_side != OceanSide::None &&
                               scan_side != OceanSide::None && scan_side != pre_beach_rescan_side &&
                               !ctx.should_stop()) {
                        // R128: 未触发 180° 掉头（如 inland_escape_beach 退回滩面就地扫海）时，
                        // 若扫海锁到相反海侧，立即经海面回正 180° 保持原巡逻方向，杜绝隐蔽反向折返。
                        side = scan_side;
                        flip_back_to_side_180(pre_beach_rescan_side,
                                              "滩面就地扫海方向与原巡逻侧相反，经海面回正 180° 保持原方向：海面在");
                    } else if (scan_side != OceanSide::None) {
                        side = scan_side;
                    }
                }
            }
            if (ctx.should_stop()) return TickFlow::BreakLoop;
            if (found) coastal_tracker.reset(side);
            // 回头 + 平视扫海都没找到海岸，才交地图（use_map=false 或抵达后已停用地图寻路时严禁开图）。
            if (!found && use_map_enabled && eff_auto_nav_to_coast && eff_patrol_minutes >= 0.50 &&
                run_map_nav_to_coast("掉头折返与平视扫海仍未见海，切换地图寻路返回海边……") !=
                    MapCoastNavOutcome::NotRun) {
                return TickFlow::ContinueTick;
            }
            last_lost_scan_t = ctx.clock->now_s();
            lost_coast_streak = 0;
            low_raw_ocean_ticks = 0;
            stall_ticks = 0;
            boulder_streak = 0;
            prev_frame = {};
            place_history.clear();
            place_warned = false;
            stall_grace_until = ctx.clock->now_s() + 0.8;
            prev_ahead_x.reset();
            return TickFlow::ContinueTick;
        }
        if (completely_inland && use_map_enabled && eff_auto_nav_to_coast && eff_patrol_minutes >= 0.50 &&
            run_map_nav_to_coast("周围视野找不到海面，切换地图寻路直接返回海边……") != MapCoastNavOutcome::NotRun) {
            return TickFlow::ContinueTick;
        }
        const bool repeat_shallow_loss = (now - last_lost_scan_t) <= 35.0;
        const bool on_open_dry_sand =
            !scene.on_tidal_flat && scene.beach_sand_ratio >= 0.30 &&
            scene.inland_grass_ratio < 0.08 && scene.inland_snow_ratio < 0.12;
        // 宽浅滩内缘抬头扫海时远海带常呈 4%~9%（黄昏/宽浅滩场景），过高的 0.10 门限会反复拒锁真海导致 40s 空扫；
        // 统一放宽至 0.045，锁海后若深海仍偏薄 (<12%) 则主动向海侧轻迈贴回大海洋视野。
        const double scan_deep_min =
            (scene.on_tidal_flat || scene.tidal_ratio >= 0.35)
                ? 0.045
                : (on_open_dry_sand ? 0.025 : 0.045);
        const OceanSide pre_scan_side = (side != OceanSide::None) ? side : last_known_side;
        bool locked = false;
        if (repeat_shallow_loss) {
            detail::emit_info(ctx, "短时再次丢海（疑似困在绿色浅沙滩），切平视视角左右扫海寻找真海面……");
            locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side,
                                       coast_track_offset, seg_ai, /*require_turn=*/false,
                                       scan_deep_min);
            last_raised_scan_t = ctx.clock->now_s();
        } else {
            detail::emit_info(ctx, "连续 3 拍视野无海面，切平视视角快速扫海重新寻海……");
            locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side,
                                       coast_track_offset, seg_ai, /*require_turn=*/false,
                                       scan_deep_min);
            last_raised_scan_t = ctx.clock->now_s();
        }
        last_lost_scan_t = ctx.clock->now_s();
        if (ctx.should_stop()) return TickFlow::BreakLoop;
        if (locked) {
            // R127: 丢海平视扫海若把海侧翻成与原巡逻方向相反（等价隐蔽错误掉头），
            // 立即经海面回正 180° 恢复原巡逻方向，防止在同一段海岸线来回折返。
            flip_back_to_side_180(pre_scan_side, "平视扫海方向与原巡逻侧相反，经海面回正 180° 保持原方向：海面在");
            coastal_tracker.reset(side);
            if (side != OceanSide::None && !ctx.should_stop()) {
                if (!scene.on_tidal_flat) {
                    (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 3.8, seg_ai,
                                                      /*target_max_ocean_dist_px=*/70.0);
                } else if (scene.raw_deep_ocean_ratio < 0.12) {
                    (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.0, seg_ai,
                                                      /*target_max_ocean_dist_px=*/85.0);
                }
            }
            lost_coast_streak = 0;
            low_raw_ocean_ticks = 0;
            glide_until = -1e9;
            stall_ticks = 0;
            boulder_streak = 0;
            place_history.clear();
            place_warned = false;
            stall_grace_until = ctx.clock->now_s() + 2.0;
            prev_ahead_x.reset();
            prev_frame = {};
            detail::emit_info(ctx, std::string("丢海平视扫海重新锁定海岸并切入浅滩/水线：海面在") + coastal_side_cn(side));
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            return TickFlow::ContinueTick;
        }
        // 局部平视扫海仍未找到海面 -> 立即调用地图寻路返海！无论是否完全抵岸，只要执行过地图寻路就立刻重抓新帧。
        if (run_map_nav_to_coast("原地平视扫海未见海面，启用地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
            return TickFlow::ContinueTick;
        }
        prev_frame = {};
        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
    }
    if (lost_coast_streak >= 8 &&
        run_map_nav_to_coast("持续丢失海岸线，启用地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
        return TickFlow::ContinueTick;
    }
    if (lost_coast_streak >= 14) {
        if (one_way) { res.message = "单程海岸线结束"; return TickFlow::BreakLoop; }
        detail::emit_info(ctx, "连续 14 拍丢失海岸线，执行 S-curve 掉头返回海岸");
        do_turn_around();
        prev_frame = {};
        return TickFlow::ContinueTick;
    }
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
