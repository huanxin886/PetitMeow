#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/common/math/angle.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/nav/camera_control.hpp"

namespace petit::patrol_internal {
namespace {

double wrap_turn_yaw(double dx, double full_turn_px) noexcept {
    if (!std::isfinite(dx) || !std::isfinite(full_turn_px) || full_turn_px <= 1e-6) {
        return 0.0;
    }
    return common::wrap_rad_pi(dx * (common::kTwoPi / full_turn_px)) * (full_turn_px / common::kTwoPi);
}

} // namespace

bool CoastalPatrolSession::do_turn_around(bool force_inland_180) {
    stop_cruise_timing();
    route_recast.reset();
    // 运行期掉头观测点（纯日志发射，受节流窗限频，绝不阻塞或改变掉头控制律）。
    const char* turn_side_tag = (side == OceanSide::Left) ? "left"
                              : ((side == OceanSide::Right) ? "right" : "none");
    (void)emit_turnaround_shot(ctx, force_inland_180 ? "inland_180" : "coast_turnaround",
                               turn_side_tag, force_inland_180, &shot_throttle);
    stick.release_camera(TouchReleaseReason::SharpTurn);
    stick.release_move(TouchReleaseReason::SharpTurn);
    nav_trk.flush_yaw();
    const double now = ctx.clock->now_s();
    const OceanSide pre_turn_side = side;
    OceanSide locked = OceanSide::None;
    double sent_yaw_dx = 0.0;
    const int recovery_level = (now - last_turn_t < 14.0) ? ++short_turns : (short_turns = 0);
    const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
    const double back_inland_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
    // R71：按运行模式与热更新配置统一标定 180° 半圈像素量（MuMu 720p 多指约 800~820px≈180°，避免硬编码 1600px 转成 360°）。
    const double half_turn_px = stick.is_multitouch()
                                    ? std::clamp(pier_tuning.uturn_fallback_yaw_px, 400.0, 2000.0)
                                    : 1600.0;
    // 移动端多指严格限制最大净偏航至 1.18x 半圈 (≈212°)，防止掉头过冲 242°~266° 面向内陆雪/草循环回撞原礁石。
    const double max_turn_net_px = half_turn_px * (stick.is_multitouch() ? 1.18 : 1.26);
    const double full_turn_px = half_turn_px * 2.0;
    const double max_uturn_accept_px = half_turn_px * (stick.is_multitouch() ? 1.22 : 1.40);
    const double deg_per_px = 180.0 / std::max(300.0, half_turn_px);
    auto cap_projected_yaw = [&](double dx, double max_net) noexcept -> double {
        const double projected = sent_yaw_dx + dx;
        if (std::abs(projected) > max_net && std::abs(projected) > std::abs(sent_yaw_dx)) {
            return std::copysign(max_net, projected) - sent_yaw_dx;
        }
        return dx;
    };
    auto drag_yaw_segmented = [&](double total_dx, int steps = 5, double step_s = 0.012) {
        nav::SegmentedYawConfig cfg{};
        cfg.max_seg_px = 215.0;
        cfg.min_rem_px = 12.0;
        cfg.steps = steps;
        cfg.step_dt_s = step_s;
        cfg.inter_seg_wait_s = 0.03;
        cfg.stop_on_drag_fail = true;
        (void)nav::drag_yaw_segmented(
            stick,
            total_dx,
            cfg,
            [&]() { return ctx.should_stop(); },
            [&](double s) { ctx.clock->sleep_s(s); },
            [&](double seg, bool ok) {
                if (!ok) return;
                nav::record_cam_drag_yaw(nav, seg);
                sent_yaw_dx += seg;
            });
    };

    if (recovery_level >= 2) {
        // recovery_level>=2 凹角/巨石死角脱困：斜退 -> 向内陆反侧转足 ~180° -> 视觉验海+星草角对准 -> 仅开阔滩线才短步起步。
        detail::emit_warn(ctx, "连续短距遇阻（礁石/崖壁死角），执行阶梯退让脱困并掉头……");
        // 仅沿来路纯后退 0.50s 离墙，禁止斜向内陆倒退以免退入草地坡道。
        if (!stick.is_multitouch()) {
            (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, 0.50, side, coast_track_offset,
                                       false, false, false, true, 0.08, 0.10, 3, nullptr, false, seg_ai);
        }
        const OceanSide expected_stepped_side =
            (pre_turn_side == OceanSide::Left)
                ? OceanSide::Right
                : ((pre_turn_side == OceanSide::Right) ? OceanSide::Left : OceanSide::Right);
        if (!ctx.should_stop()) {
            const double yaw_dx = (side == OceanSide::Left) ? -half_turn_px : half_turn_px;
            drag_yaw_segmented(yaw_dx, 5, 0.012);
        }
        bool front_clear_coast = false;
        if (!ctx.should_stop()) {
            const double kSteppedMaxNetYawPx = max_turn_net_px;
            const double kSteppedMinNetYawPx = half_turn_px * 0.92;
            const double base_turn_sign = (sent_yaw_dx >= 0.0) ? 1.0 : -1.0;
            ctx.clock->sleep_s(0.05);
            for (int align_step = 0; align_step < 3 && !ctx.should_stop(); ++align_step) {
                auto fc = ctx.frames->capture();
                if (!fc.ok() || fc.value.empty()) {
                    break;
                }
                const ImageView ffv = fc.value.view();
                const CoastalSceneSegment sc_s =
                    seg_frame(ffv);
                Image s_surf;
                if (sc_s.ocean.ocean_ratio >= 0.02) {
                    s_surf = extend_ocean_with_surf(
                        ffv, sc_s.ocean.mask_small.view(), sc_s.pier_mask_small.view());
                }
                const ImageView raw_sm =
                    s_surf.empty() ? sc_s.ocean.mask_small.view() : s_surf.view();
                const Image sm_hud =
                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(raw_sm, ctx.mapper);
                const ImageView sm_v = sm_hud.view();
                OceanSide cur_side = detect_ocean_side(sm_v);
                if (cur_side == OceanSide::None) {
                    cur_side = detect_ocean_side(sc_s.ocean.mask_small.view());
                }
                const auto sm_centroid =
                    (sm_v.width() > 2 && sm_v.height() > 2)
                        ? common::mask_centroid_norm(sm_v, /*thresh=*/127, /*roi=*/{}, 0.5, 1.0)
                        : common::MaskCentroid{false, 0, 0.0, 0.0, 0.5, 1.0};
                const double ocean_cx_norm = sm_centroid.cx_norm;
                const double ocean_cy_norm = sm_centroid.cy_norm;
                const double cur_oc = std::max(sc_s.ocean.ocean_ratio, sc_s.raw_deep_ocean_ratio);
                const auto ca_s = analyze_coastline(sm_v, expected_stepped_side, coast_track_offset);
                const double front_star_grass = detail::detect_front_star_grass_ratio(
                    ffv, sm_v, sc_s.pier_mask_small.view(), sc_s.tidal_mask_small.view());
                const double eff_grass = std::max(sc_s.inland_grass_ratio, front_star_grass);
                const Close3DBoulderHit b3d_s =
                    detect_close_3d_boulder_block(ffv, sm_v, sc_s.pier_mask_small.view());

                const bool ocean_on_expected =
                    (cur_side == expected_stepped_side) && (cur_oc >= 0.06) && (ocean_cy_norm <= 0.68);
                const bool ocean_too_bottom_or_centered =
                    (ocean_cy_norm > 0.68) ||
                    (expected_stepped_side == OceanSide::Left && ocean_cx_norm >= 0.38) ||
                    (expected_stepped_side == OceanSide::Right && ocean_cx_norm <= 0.62);
                const bool star_grass_ahead = (eff_grass >= 0.14);
                front_clear_coast =
                    ocean_on_expected && !ocean_too_bottom_or_centered && !star_grass_ahead &&
                    !b3d_s.detected && ca_s.has_ahead_coast && (ca_s.ahead_corridor_water_ratio < 0.24) &&
                    (!ca_s.steer_err_x_720.has_value() || std::abs(*ca_s.steer_err_x_720) <= 135.0);
                if (front_clear_coast) {
                    locked = expected_stepped_side;
                    break;
                }
                double adj_dx = 0.0;
                if (!ocean_on_expected || ocean_too_bottom_or_centered || star_grass_ahead ||
                    b3d_s.detected || !ca_s.has_ahead_coast) {
                    // 海面落在底侧/未翻至预期新侧，或前方紧贴黄星草窄角/巨石：沿原半圈转向微幅补转摆正滩线。
                    adj_dx = base_turn_sign * 180.0;
                } else if (ca_s.steer_err_x_720.has_value() && std::abs(*ca_s.steer_err_x_720) > 135.0) {
                    adj_dx = std::clamp((*ca_s.steer_err_x_720) * 0.75, -180.0, 180.0);
                } else {
                    break;
                }
                // 严格保底 >=1480px（防反向倒扣清零）并硬封顶总净偏航 <=2020px (<=226°)。
                double projected = sent_yaw_dx + adj_dx;
                if ((sent_yaw_dx * adj_dx) < 0.0 && std::abs(projected) < kSteppedMinNetYawPx) {
                    const double max_trim = std::max(0.0, std::abs(sent_yaw_dx) - kSteppedMinNetYawPx);
                    adj_dx = std::copysign(std::min(std::abs(adj_dx), max_trim), adj_dx);
                    projected = sent_yaw_dx + adj_dx;
                }
                if (std::abs(projected) > kSteppedMaxNetYawPx &&
                    std::abs(projected) > std::abs(sent_yaw_dx)) {
                    adj_dx = std::copysign(kSteppedMaxNetYawPx, projected) - sent_yaw_dx;
                }
                if (std::abs(adj_dx) < 20.0) {
                    break;
                }
                if (!stick.drag_camera(adj_dx, 0.0, 5, 0.014, false)) {
                    break;
                }
                nav::record_cam_drag_yaw(nav, adj_dx);
                sent_yaw_dx += adj_dx;
                ctx.clock->sleep_s(0.045);
            }
        }
        // 严禁在海面未摆回期望侧或前方紧贴星草窄角时盲走 0.90s；仅开阔滩线已对准后短步带地形守卫起步。
        if (front_clear_coast && !ctx.should_stop()) {
            (void)walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 0.45,
                                       expected_stepped_side, coast_track_offset,
                                       false, true, false, true, 0.06, 0.12, 3, nullptr, false, seg_ai,
                                       /*require_deep_ocean_stop=*/false, /*move_mag=*/1.0,
                                       /*stop_on_inland_terrain=*/true);
        }
        short_turns = 0;
    } else if (side == OceanSide::None) {
        // 方向未知时按推测侧的反面转足 half_turn_px (≈180°)；完全没有历史则按右侧反面走。
        const OceanSide guess_side =
            (pre_turn_side != OceanSide::None) ? pre_turn_side : OceanSide::Right;
        detail::emit_info(ctx, std::string("侧别未知（") + coastal_side_cn(pre_turn_side) +
                                   "），按推测侧 " + coastal_side_cn(guess_side) + " 的反方向掉头……");
        // 仅单指桌面模式倒退，多指模式直接原地转视角 180° 避免倒退跑进草地。
        if (!stick.is_multitouch()) {
            (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, 0.95, guess_side,
                                       coast_track_offset, false, false, false, false, 0.06, 0.12, 3, nullptr,
                                       false, seg_ai);
        }
        if (!ctx.should_stop()) {
            const double yaw_dx = (guess_side == OceanSide::Left) ? -half_turn_px : half_turn_px;
            drag_yaw_segmented(yaw_dx, 5, 0.012);
        }
        short_turns = 0;
    } else if (side != OceanSide::None) {
        // R69：多指模式掉头严禁先倒退乱跑进草地！直接松开摇杆原地转视角 180°；
        // 单指桌面模式保留原倒退脱困。
        stick.release_move(TouchReleaseReason::SharpTurn);
        stick.release_camera(TouchReleaseReason::SharpTurn);
        if (!stick.is_multitouch()) {
            const double back_s = (recovery_level == 0) ? 0.80 : 0.95;
            (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, back_s, side,
                                       coast_track_offset, false, false, false, false, 0.05, 0.10, 3, nullptr,
                                       false, seg_ai);
        }
        if (!ctx.should_stop() && !stick.is_multitouch()) {
            if (recovery_level == 0) {
                (void)walk_coastal_guarded(ctx, stick, nav, inland_angle, 0.18, side, coast_track_offset,
                                           false, false, false, true, 0.12, 0.10, 3, nullptr, false, seg_ai);
            } else {
                (void)walk_coastal_guarded(ctx, stick, nav, back_inland_angle, 0.36, side, coast_track_offset,
                                           false, false, false, true, 0.10, 0.10, 3, nullptr, false, seg_ai);
            }
        }

        // R35/R69：真掉头前锁定方向信息（pre_turn_side -> expected_post_side），
        // 多指模式使用热更新 uturn_min_turn_px 并在下方用独立 drag_camera 转满 180°（杜绝 slew_camera 撞边界卡在 181px）。
        const int min_turn_cfg_px = stick.is_multitouch()
                                        ? static_cast<int>(std::lround(pier_tuning.uturn_min_turn_px))
                                        : 1200;
        SmoothTurnConfig tcfg{};
        tcfg.ramp_end_dx = 220;
        tcfg.ramp_min_dx = 110;
        tcfg.ramp_max_dx = 150;
        tcfg.cruise_end_dx = std::max(520, min_turn_cfg_px);
        tcfg.cruise_dx = stick.is_multitouch() ? 195 : 180;
        tcfg.late_search_dx = stick.is_multitouch() ? 140 : 120;
        tcfg.converge_start_dx = std::max(480, min_turn_cfg_px - 60);
        tcfg.min_turn_dx = min_turn_cfg_px;
        tcfg.max_total_dx = static_cast<int>(
            std::lround(half_turn_px * (stick.is_multitouch() ? 1.15 : 1.25)));
        tcfg.fine_min_dx = 45;
        tcfg.fine_max_dx = 95;
        tcfg.fine_kp = 0.48;
        tcfg.max_duration_s = 4.5;
        tcfg.max_ahead_water = 0.28;
        // 前方已执行守卫倒退，close_to_rock=false 避免重复二次盲退。
        SmoothTurnServo servo(side, tcfg, /*close_to_rock=*/false);
        int consecutive_drag_fails = 0;
        const int blind_turn_skip_dx = std::min(tcfg.min_turn_dx, tcfg.converge_start_dx);
        for (int iter = 0; iter < 28 && !ctx.should_stop(); ++iter) {
            // 09-H: 包括首轮 iter==0 在内每轮先采新鲜帧，采帧失败/空帧直接退出，禁止以空观测盲驱伺服。
            auto c = ctx.frames->capture();
            if (!c.ok() || c.value.empty()) {
                break;
            }
            // SmoothTurnServo 在未进入收敛起点（prog < min(min_turn_dx, converge_start_dx)）前仅按 S-curve 盲推，
            // 完全不消费岸线观测；iter > 0 且处于盲推段时跳过冗余 ONNX 分割与水线解析，省 0.4–1.0s/次掉头。
            const bool skip_blind_seg = (iter > 0) && (std::abs(sent_yaw_dx) < blind_turn_skip_dx);
            OceanSide obs_side = OceanSide::None;
            double oc_ratio = 0.0;
            bool has_ahead = false;
            std::optional<double> steer_err;
            double ahead_w = 0.0;
            if (!skip_blind_seg) {
                const ImageView cfv = c.value.view();
                const CoastalSceneSegment sc_t = seg_frame(cfv);
                const OceanSegmentResult& oc = sc_t.ocean;
                const Image surf_oc = (oc.ocean_ratio >= 0.02)
                    ? extend_ocean_with_surf(cfv, oc.mask_small.view(), sc_t.pier_mask_small.view())
                    : Image{};
                const ImageView turn_mask = surf_oc.empty() ? oc.mask_small.view() : surf_oc.view();
                obs_side = detect_ocean_side(turn_mask);
                const auto ca = analyze_coastline(turn_mask, servo.target_side(), coast_track_offset);
                oc_ratio = ca.ocean_ratio;
                // 计算目标内陆半区海面占比，>=0.18 时禁止提前假锁，确保转足 180°。
                double inland_ocean_ratio = 0.0;
                if (!turn_mask.empty() && turn_mask.width() > 4 && turn_mask.height() > 4) {
                    const int tw = turn_mask.width();
                    const int th = turn_mask.height();
                    const int y0 = th / 5;
                    const int y1 = (th * 4) / 5;
                    const int x0 = (servo.target_side() == OceanSide::Left) ? (tw / 2) : 0;
                    const int x1 = (servo.target_side() == OceanSide::Left) ? tw : (tw / 2);
                    int hits = 0;
                    int tot = 0;
                    for (int yy = y0; yy < y1; ++yy) {
                        const std::uint8_t* r = turn_mask.ptr(0, yy);
                        for (int xx = x0; xx < x1; ++xx) {
                            ++tot;
                            if (r[xx] > 127) ++hits;
                        }
                    }
                    if (tot > 0) inland_ocean_ratio = static_cast<double>(hits) / static_cast<double>(tot);
                }
                has_ahead = ca.has_ahead_coast && (inland_ocean_ratio < 0.18);
                steer_err = ca.steer_err_x_720;
                ahead_w = ca.ahead_corridor_water_ratio;
            }
            const auto step = servo.step(ctx.clock->now_s(), obs_side, oc_ratio, has_ahead, steer_err, ahead_w);
            if (step.action == SmoothTurnAction::Backoff) {
                (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, step.backoff_s);
                if (nav.active()) {
                    nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, step.backoff_s);
                }
                continue;
            }
            if (step.action == SmoothTurnAction::Yaw || step.action == SmoothTurnAction::Rollback) {
                if (force_inland_180 && step.action == SmoothTurnAction::Rollback &&
                    std::abs(sent_yaw_dx + static_cast<double>(step.yaw_dx)) < std::abs(sent_yaw_dx)) {
                    // 误入内陆 180° 折返严禁 SmoothTurnAction::Rollback 倒扣已转偏航。
                    break;
                }
                if (step.yaw_dx != 0) {
                    // R69：原地 180° 掉头统一使用独立 drag_camera（每次重新落指，绝不撞右滑窗边界卡死在 181px≈20°）。
                    if (stick.drag_camera(static_cast<double>(step.yaw_dx), 0.0, 5, 0.012, false)) {
                        consecutive_drag_fails = 0;
                        sent_yaw_dx += static_cast<double>(step.yaw_dx);
                        if (nav.active()) {
                            nav::record_cam_drag_yaw(nav, static_cast<double>(step.yaw_dx));
                        }
                    } else {
                        // 02-02: 触控失败时立即回撤伺服预提交的偏航记账，严禁凭空推进进角。
                        servo.revert_unapplied_yaw(step.yaw_dx);
                        if (++consecutive_drag_fails >= 2) {
                            break;
                        }
                    }
                }
                ctx.clock->sleep_s(0.045);
                continue;
            }
            if (step.action == SmoothTurnAction::Locked) {
                locked = step.target_side;
            }
            break;
        }
        if (stick.is_camera_held()) {
            stick.release_camera(TouchReleaseReason::SharpTurn);
        }
        const double servo_complete_ratio = stick.is_multitouch() ? 0.72 : 0.90;
        if (locked == OceanSide::None && pre_turn_side != OceanSide::None &&
            std::abs(sent_yaw_dx) >= half_turn_px * servo_complete_ratio && !ctx.should_stop()) {
            // R37/R71：已转过足够半圈（多指 >=72%≈130°，单指 >=90%），跳过 220px 大步 scan_360_in_place 防止叠加过冲至 242°~266°，
            // 直接精准补齐/修回 ±half_turn_px (≈180°) 并切换对侧。
            if (std::abs(sent_yaw_dx) < half_turn_px * 0.94 || std::abs(sent_yaw_dx) > half_turn_px * 1.08) {
                const double target_180 = std::copysign(half_turn_px, sent_yaw_dx);
                drag_yaw_segmented(target_180 - sent_yaw_dx, 4, 0.012);
            }
            locked = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
        } else if (locked != OceanSide::None && std::abs(sent_yaw_dx) > max_turn_net_px && !ctx.should_stop()) {
            const double target_trim = std::copysign(half_turn_px * 1.04, sent_yaw_dx);
            drag_yaw_segmented(target_trim - sent_yaw_dx, 4, 0.012);
        }
        if (locked == OceanSide::None && !ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 3.5) {
            // 若 SmoothTurnServo 已旋转 >=58% 半圈（>100°），禁止强制 require_turn 再补转把镜头转回 360° 原侧石头；
            // 扫描方向始终与已转偏航同向（绝不反向扫海抵消已完成的 ~180° 偏航）。
            const double kTargetHalfTurnPx = half_turn_px;
            const double kMaxTurnNetYawPx = max_turn_net_px;
            const double kFullTurnPx = full_turn_px;
            const double pre_scan_yaw_dx = sent_yaw_dx;
            const bool need_extra_turn = (std::abs(sent_yaw_dx) < half_turn_px * 0.58);
            const double turn_dir_hint = (pre_turn_side == OceanSide::Left) ? -1.0 : 1.0;
            const double scan_dir_override =
                (std::abs(sent_yaw_dx) >= 12.0)
                    ? ((sent_yaw_dx > 0.0) ? 1.0 : -1.0)
                    : turn_dir_hint;
            OceanSide scanned_side = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
            bool via_map_nav = false;
            double scan_net_yaw_dx = 0.0;
            const double inland_scan_sweep_s =
                (force_inland_180 && std::abs(pre_scan_yaw_dx) >= half_turn_px * 0.90) ? 0.65 : 2.8;
            bool found_coast = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned_side,
                                                 coast_track_offset, seg_ai, /*require_turn=*/need_extra_turn,
                                                 /*deep_confirm_min=*/0.040, &scan_net_yaw_dx,
                                                 /*max_sweep_s=*/inland_scan_sweep_s,
                                                 /*force_scan_sign=*/scan_dir_override);
            if (found_coast) {
                sent_yaw_dx += scan_net_yaw_dx;
                // 严防 scan_360_in_place 的 220px 步进叠加到 SmoothTurnServo 后突破 max_turn_net_px 引发 242°~266° 过转。
                if (!via_map_nav && std::abs(sent_yaw_dx) > kMaxTurnNetYawPx && !ctx.should_stop()) {
                    const double target_trim = std::copysign(kTargetHalfTurnPx * 1.04, sent_yaw_dx);
                    drag_yaw_segmented(target_trim - sent_yaw_dx, 4, 0.012);
                }
            } else if (force_inland_180 && std::abs(pre_scan_yaw_dx) >= half_turn_px * 0.90 && !ctx.should_stop()) {
                // 误入内陆已由伺服转足 ~180° 且局部平视扫海未见海时，按最短角归正至精确 ±1600px (≈180°)，
                // 彻底杜绝失败残余扫视抵消已转偏航并引发后续 0px 回滚清零。
                const double target_180 = std::copysign(kTargetHalfTurnPx, pre_scan_yaw_dx);
                const double delta_180 = wrap_turn_yaw(target_180 - (pre_scan_yaw_dx + scan_net_yaw_dx), kFullTurnPx);
                double rem = delta_180;
                double applied_delta = 0.0;
                bool align_drag_ok = true;
                while (std::abs(rem) >= 12.0 && !ctx.should_stop()) {
                    const double seg = std::clamp(rem, -215.0, 215.0);
                    if (!stick.drag_camera(seg, 0.0, 4, 0.012, false)) {
                        align_drag_ok = false;
                        break;
                    }
                    nav::record_cam_drag_yaw(nav, seg);
                    applied_delta += seg;
                    rem -= seg;
                    ctx.clock->sleep_s(0.03);
                }
                sent_yaw_dx = (align_drag_ok && std::abs(rem) < 12.0)
                                  ? target_180
                                  : (pre_scan_yaw_dx + scan_net_yaw_dx + applied_delta);
            } else if (std::abs(scan_net_yaw_dx) >= 12.0) {
                // 未扫到海时的多圈扫视按整圈折算等效残余偏航，避免多圈累加污染净偏航判定。
                sent_yaw_dx += wrap_turn_yaw(scan_net_yaw_dx, kFullTurnPx);
            }
            if (!found_coast && run_map_nav_to_coast("掉头后周围未见海面，启用地图寻路返回海边……") == MapCoastNavOutcome::RanArrived) {
                found_coast = true;
                via_map_nav = true;
            }
            if (found_coast) {
                if (!via_map_nav && pre_turn_side != OceanSide::None && scanned_side == pre_turn_side &&
                    !ctx.should_stop()) {
                    // 严格追踪累计净偏航 sent_yaw_dx：
                    // 若已转 >=1200px（接近或超过半圈，如 1980px≈222°），严禁再同向硬补 +1600px 越过 226° 绕回 360°；
                    // 改为按同侧半圈基准 (±1600px≈180°) 做剩余安全额度内微补或反向回调，总净偏航严格封顶 <=2020px(≈226°)。
                    const double turn_dir = (pre_turn_side == OceanSide::Left) ? -1.0 : 1.0;
                    double adjust_dx = 0.0;
                    if (std::abs(sent_yaw_dx) >= half_turn_px * 0.75) {
                        adjust_dx = std::copysign(kTargetHalfTurnPx, sent_yaw_dx) - sent_yaw_dx;
                    } else {
                        const double target_yaw =
                            (std::abs(sent_yaw_dx) >= half_turn_px * 0.25)
                                ? std::copysign(kTargetHalfTurnPx, sent_yaw_dx)
                                : (turn_dir * kTargetHalfTurnPx);
                        adjust_dx = std::clamp(target_yaw - sent_yaw_dx, -kTargetHalfTurnPx, kTargetHalfTurnPx);
                    }
                    adjust_dx = cap_projected_yaw(adjust_dx, kMaxTurnNetYawPx);
                    if (std::abs(adjust_dx) >= 12.0) {
                        drag_yaw_segmented(adjust_dx, 5, 0.014);
                        scanned_side = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                    } else {
                        scanned_side = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                    }
                }
                locked = scanned_side;
            }
        }
    }
    // 掉头成功与否只看画面：重新分割一次，海面真的换到另一侧才算过。
    const double kDegPerPx = deg_per_px;
    const double need_px = half_turn_px;
    bool uturn_ok = false;
    if (!ctx.should_stop()) {
        // 水平 180° 掉头不改变俯仰角，省去多余俯视下压动作以提速并保持视角连贯。
        if (auto vc = ctx.frames->capture(); vc.ok()) {
            CoastalSceneSegment vs = seg_frame(vc.value.view());
            Image turn_steer_mask;
            if (vs.ocean.ocean_ratio >= 0.03) {
                turn_steer_mask =
                    extend_ocean_with_surf(vc.value.view(), vs.ocean.mask_small.view(), vs.pier_mask_small.view());
            }
            ImageView turn_mask_view =
                turn_steer_mask.empty() ? vs.ocean.mask_small.view() : turn_steer_mask.view();
            OceanSide now_side = detect_ocean_side(turn_mask_view);
            const Close3DBoulderHit post_b3d =
                detect_close_3d_boulder_block(vc.value.view(), turn_mask_view, vs.pier_mask_small.view());
            // 若掉头后正前方仍被另一侧海岸礁石封死，在总偏航硬封顶 <=2020px(≈226°) 额度内补转脱出两石夹角；
            // 严禁反向倒扣已完成近 180° 的净偏航（否则会把 |sent_yaw_dx| 压低到 need_px*0.9 以下误触发 0px 全量回正）。
            if (post_b3d.detected && !ctx.should_stop()) {
                const double min_half_turn_px = need_px * 0.9;
                const double esc_mag = std::min(380.0, half_turn_px * 0.25);
                double esc_dx = (now_side == OceanSide::Left)
                                    ? -esc_mag
                                    : ((now_side == OceanSide::Right)
                                           ? esc_mag
                                           : ((std::abs(sent_yaw_dx) >= 12.0)
                                                  ? std::copysign(esc_mag, sent_yaw_dx)
                                                  : ((pre_turn_side == OceanSide::Left) ? -esc_mag : esc_mag)));
                if (std::abs(sent_yaw_dx) >= min_half_turn_px && (sent_yaw_dx * esc_dx) < 0.0) {
                    if (now_side == OceanSide::None || now_side == pre_turn_side) {
                        esc_dx = std::copysign(esc_mag, sent_yaw_dx);
                    } else {
                        const double max_trim = std::max(0.0, std::abs(sent_yaw_dx) - min_half_turn_px);
                        esc_dx = std::copysign(std::min(std::abs(esc_dx), max_trim), esc_dx);
                    }
                }
                esc_dx = cap_projected_yaw(esc_dx, max_turn_net_px);
                if (std::abs(esc_dx) >= 12.0) {
                    if (stick.drag_camera(esc_dx, 0.0, 5, 0.015, false)) {
                        sent_yaw_dx += esc_dx;
                        nav::record_cam_drag_yaw(nav, esc_dx);
                        // 09-D: 避石补转后必须重采新鲜画面重算掩膜与侧别，严禁复用避石前旧 turn_mask_view 计算修剪量。
                        ctx.clock->sleep_s(0.045);
                        if (!ctx.should_stop()) {
                            if (auto vc_post = ctx.frames->capture(); vc_post.ok() && !vc_post.value.empty()) {
                                vs = seg_frame(vc_post.value.view());
                                turn_steer_mask = (vs.ocean.ocean_ratio >= 0.03)
                                                      ? extend_ocean_with_surf(vc_post.value.view(),
                                                                               vs.ocean.mask_small.view(),
                                                                               vs.pier_mask_small.view())
                                                      : Image{};
                                turn_mask_view = turn_steer_mask.empty() ? vs.ocean.mask_small.view()
                                                                         : turn_steer_mask.view();
                                now_side = detect_ocean_side(turn_mask_view);
                            } else {
                                now_side = OceanSide::None;
                            }
                        } else {
                            now_side = OceanSide::None;
                        }
                    }
                }
            }
            if (now_side != OceanSide::None && now_side != pre_turn_side) {
                if (std::abs(sent_yaw_dx) > max_turn_net_px && !ctx.should_stop()) {
                    const double target_trim = std::copysign(half_turn_px * 1.05, sent_yaw_dx);
                    drag_yaw_segmented(target_trim - sent_yaw_dx, 4, 0.012);
                }
                const auto post_ca = analyze_coastline(turn_mask_view, now_side, coast_track_offset);
                // 压俯角复核：若掉头略过冲使车头斜指内陆 (|steer_err|>135px)，向新海侧微修拉平岸线，同时硬封顶总偏航 <=2020px(≈226°)。
                if (post_ca.steer_err_x_720.has_value() && std::abs(*post_ca.steer_err_x_720) > 135.0 &&
                    !ctx.should_stop()) {
                    double trim_dx =
                        cap_projected_yaw(std::clamp((*post_ca.steer_err_x_720) * 0.78, -215.0, 215.0), max_turn_net_px);
                    if (std::abs(trim_dx) >= 12.0) {
                        if (stick.drag_camera(trim_dx, 0.0, 4, 0.014, false)) {
                            sent_yaw_dx += trim_dx;
                            nav::record_cam_drag_yaw(nav, trim_dx);
                        }
                    }
                }
                side = now_side;
                if (locked == OceanSide::None) locked = side;
                uturn_ok = true;
            }
        }
    }
    // 画面看不到海或轻微受阻时，若已转够 65% 且扫海锁定了反侧，或净偏航位于有效半圈区间 [90%, max_uturn_accept_px]，
    // 或阶梯退让脱困 (recovery_level>=2) 已转足 >=80% 半圈，直接判掉头成功并严格翻到对侧！
    const bool completed_stepped_half_turn =
        (recovery_level >= 2) &&
        (std::abs(sent_yaw_dx) >= need_px * 0.80 && std::abs(sent_yaw_dx) <= max_uturn_accept_px);
    if (!uturn_ok &&
        ((locked != OceanSide::None && locked != pre_turn_side &&
          std::abs(sent_yaw_dx) >= need_px * 0.65 && std::abs(sent_yaw_dx) <= max_uturn_accept_px) ||
         (std::abs(sent_yaw_dx) >= need_px * 0.9 && std::abs(sent_yaw_dx) <= max_uturn_accept_px) ||
         completed_stepped_half_turn)) {
        uturn_ok = true;
        side = (locked != OceanSide::None && locked != pre_turn_side)
                   ? locked
                   : ((pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left);
        if (locked == OceanSide::None) locked = side;
    }
    auto format_yaw_note = [&](OceanSide target_side_for_log) {
        const double yaw_deg_now = std::abs(sent_yaw_dx) * kDegPerPx;
        return "净偏航 " + std::to_string(static_cast<int>(std::lround(std::abs(sent_yaw_dx)))) +
               "px≈" + std::to_string(static_cast<int>(std::lround(yaw_deg_now))) + "°，锁定=" +
               coastal_side_cn(locked) + "，海面 " + coastal_side_cn(pre_turn_side) + " -> " + coastal_side_cn(target_side_for_log);
    };
    // 180° 掉头完成后严禁设置 contour_bump_boost_until (+65px 内陆偏移)，
    // 避免掉头后连续 6 秒把角色往干沙滩/内陆草坡硬推！（仅在内陆轻绕障碍成功后才短暂开启 3.5s）。
    if (!uturn_ok) {
        struct OceanFallbackSnap {
            bool valid = false;
            bool still_sees_ocean = false;
            OceanSide cur_side = OceanSide::None;
            double ocean_cx_norm = 0.5;
            bool has_ahead_coast = false;
            std::optional<double> steer_err_x;
            double ahead_water = 0.0;
            bool b3d_detected = false;
            double grass_ratio = 0.0;
        };
        const OceanSide opp_side =
            (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
        const double turn_dir = (pre_turn_side == OceanSide::Left) ? -1.0 : 1.0;

        auto probe_ocean_snap = [&]() -> OceanFallbackSnap {
            OceanFallbackSnap sn{};
            if (ctx.should_stop()) return sn;
            auto fc = ctx.frames->capture();
            if (!fc.ok() || fc.value.empty()) return sn;
            sn.valid = true;
            const ImageView ffv = fc.value.view();
            const CoastalSceneSegment fsc = seg_frame(ffv);
            sn.grass_ratio = fsc.inland_grass_ratio;
            if (fsc.ocean.ocean_ratio >= 0.025 || fsc.raw_deep_ocean_ratio >= 0.018 || fsc.on_tidal_flat) {
                sn.still_sees_ocean = true;
                Image fsurf = (fsc.ocean.ocean_ratio >= 0.02)
                                  ? extend_ocean_with_surf(ffv, fsc.ocean.mask_small.view(), fsc.pier_mask_small.view())
                                  : Image{};
                const ImageView fmask = fsurf.empty() ? fsc.ocean.mask_small.view() : fsurf.view();
                sn.cur_side = detect_ocean_side(fmask);
                if (sn.cur_side == OceanSide::None) {
                    sn.cur_side = detect_ocean_side(fsc.ocean.mask_small.view());
                }
                // 计算海面质心横向归一化位置，区分角落微露海面与已摆正至期望侧的完整岸线。
                sn.ocean_cx_norm =
                    (fmask.width() > 2 && fmask.height() > 2)
                        ? common::mask_centroid_norm(fmask, /*thresh=*/127, /*roi=*/{}, 0.5, 1.0).cx_norm
                        : 0.5;
                const auto fca = analyze_coastline(fmask, opp_side, coast_track_offset);
                sn.has_ahead_coast = fca.has_ahead_coast;
                sn.steer_err_x = fca.steer_err_x_720;
                sn.ahead_water = fca.ahead_corridor_water_ratio;
                const auto fb3d = detect_close_3d_boulder_block(ffv, fmask, fsc.pier_mask_small.view());
                sn.b3d_detected = fb3d.detected;
            }
            return sn;
        };

        // 先观测当前画面是否仍可见海面：多指模式严禁在掉头未完成时倒退跑进草地！
        // 若无海面或角度不足，直接原地用 drag_camera 补齐至热更新 uturn_fallback_yaw_px (≈180°) 并翻侧。
        OceanFallbackSnap snap = probe_ocean_snap();
        if (!snap.still_sees_ocean) {
            if (snap.valid && stick.is_multitouch() && pre_turn_side != OceanSide::None && !ctx.should_stop()) {
                const double target_180 = std::copysign(pier_tuning.uturn_fallback_yaw_px,
                                                        (std::abs(sent_yaw_dx) >= 80.0) ? sent_yaw_dx : turn_dir);
                drag_yaw_segmented(target_180 - sent_yaw_dx, 5, 0.012);
                if (!ctx.should_stop() && std::abs(sent_yaw_dx) >= need_px * 0.85) {
                    apply_locked_side(opp_side);
                    ++res.turnarounds;
                    // 当由内陆彻底无海触发（force_inland_180）在多指原地补转完成 180° 折返时，
                    // 日志同步保留内陆强折返与原地直接补转语义，避免下游观测器漏判首轮折返。
                    detail::emit_info(
                        ctx, std::string(force_inland_180
                                             ? "内陆彻底无海强制完成 180° 折返（原地直接补转完成 180° 掉头，累计 "
                                             : "原地直接补转完成 180° 掉头（累计 ") +
                                 std::to_string(res.turnarounds) + " 次，" + format_yaw_note(side) +
                                 (force_inland_180 ? std::string("），沿新正前方试探返岸……")
                                                   : (std::string("），当前海面在") + coastal_side_cn(side))));
                    reset_after_turnaround_common(ctx.clock->now_s());
                    stall_ticks = 0;
                    bypass_stage = 0;
                    boulder_streak = 0;
                    return true;
                }
            }
            if (std::abs(sent_yaw_dx) >= 20.0 && std::abs(sent_yaw_dx) < need_px * 0.80 && !ctx.should_stop()) {
                if (stick.drag_camera(-sent_yaw_dx, 0.0, 6, 0.014, false)) {
                    nav::record_cam_drag_yaw(nav, -sent_yaw_dx);
                    sent_yaw_dx = 0.0;
                }
            }
            (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, 0.50, pre_turn_side,
                                       coast_track_offset, false, false, false, false, 0.06, 0.12, 3,
                                       nullptr, false, seg_ai);
            side = OceanSide::None;
            coastal_tracker.reset(side);
            snap = probe_ocean_snap();
        } else {
            side = OceanSide::None;
            coastal_tracker.reset(side);
        }

        if (snap.still_sees_ocean && !ctx.should_stop()) {
            const double kMaxTurnNetYawPx = max_turn_net_px;
            const double kMinEffectiveTurnPx = std::min(480.0, half_turn_px * 0.45);
            const double min_under_turn_px = need_px * 0.75;
            double recovery_yaw_sent_abs = 0.0;

            // 闭环视觉补转（最多 5 步，总净偏航硬封顶 <=max_turn_net_px）：
            // 若 sent_yaw_dx 已归零或未转足 75% 半圈，严禁 0px 不调用 drag_camera 即修改 ocean_side 宣称翻侧！
            for (int adj = 0; adj < 5 && !ctx.should_stop(); ++adj) {
                const bool under_turned = (std::abs(sent_yaw_dx) < min_under_turn_px);
                const bool need_min_real_drag =
                    under_turned && (std::abs(sent_yaw_dx) < kMinEffectiveTurnPx || recovery_yaw_sent_abs < 200.0);
                const bool on_wrong_or_center_side =
                    (pre_turn_side != OceanSide::None) &&
                    (snap.cur_side == pre_turn_side || snap.cur_side == OceanSide::None);
                const bool ocean_too_centered_for_opp =
                    (snap.cur_side == opp_side) &&
                    ((opp_side == OceanSide::Left && snap.ocean_cx_norm >= 0.30) ||
                     (opp_side == OceanSide::Right && snap.ocean_cx_norm <= 0.70));
                const bool coast_aligned_cleanly =
                    (snap.cur_side == opp_side) && snap.has_ahead_coast &&
                    (snap.ahead_water < 0.24) && !snap.b3d_detected &&
                    (snap.grass_ratio < 0.22) && !ocean_too_centered_for_opp &&
                    (!snap.steer_err_x.has_value() || std::abs(*snap.steer_err_x) <= 135.0);

                if (!need_min_real_drag && !on_wrong_or_center_side && coast_aligned_cleanly) {
                    break;
                }

                double step_dx = 0.0;
                if (on_wrong_or_center_side) {
                    // 海面仍在原侧或正中：沿目标反侧方向稳步补转，直到海面翻到新期望侧。
                    step_dx = turn_dir * std::min(380.0, half_turn_px * 0.30);
                } else if (need_min_real_drag || ocean_too_centered_for_opp ||
                           snap.b3d_detected || snap.grass_ratio >= 0.22 || !snap.has_ahead_coast) {
                    // 海面虽已落在对侧边角（如星草角左上角露海）但镜头尚未完成真实掉头旋转或仍斜对崖壁/巨石：
                    // 必须沿 turn_dir 实发有效 drag_camera 把海面摆正到新期望侧并将开阔海岸转入正前方。
                    double mag = std::min(320.0, half_turn_px * 0.28);
                    if (snap.steer_err_x.has_value() && (*snap.steer_err_x * turn_dir) > 0.0) {
                        mag = std::clamp(std::abs(*snap.steer_err_x) * 1.05, 180.0, std::min(360.0, half_turn_px * 0.32));
                    }
                    step_dx = turn_dir * mag;
                } else if (snap.steer_err_x.has_value() && std::abs(*snap.steer_err_x) > 135.0) {
                    step_dx = std::clamp((*snap.steer_err_x) * 0.78, -215.0, 215.0);
                } else {
                    break;
                }

                const double projected = sent_yaw_dx + step_dx;
                if (std::abs(projected) > kMaxTurnNetYawPx && std::abs(projected) > std::abs(sent_yaw_dx)) {
                    step_dx = std::copysign(kMaxTurnNetYawPx, projected) - sent_yaw_dx;
                }
                if (std::abs(step_dx) < 20.0) {
                    break;
                }
                if (!stick.drag_camera(step_dx, 0.0, 5, 0.014, false)) {
                    break;
                }
                sent_yaw_dx += step_dx;
                recovery_yaw_sent_abs += std::abs(step_dx);
                nav::record_cam_drag_yaw(nav, step_dx);
                ctx.clock->sleep_s(0.045);

                const OceanFallbackSnap next_snap = probe_ocean_snap();
                if (next_snap.valid) {
                    snap = next_snap;
                }
                if (!snap.still_sees_ocean) {
                    break;
                }
            }

            // 仅当确实执行了有效视角旋转（杜绝 0px 伪补转）且画面仍可见海面（且未明确停在原旧侧）时才允许锁定新侧交回巡海。
            const bool visible_still_old_side =
                (pre_turn_side != OceanSide::None && snap.cur_side == pre_turn_side);
            const bool effective_turn_done =
                snap.still_sees_ocean && !visible_still_old_side &&
                (std::abs(sent_yaw_dx) >= kMinEffectiveTurnPx) &&
                (recovery_yaw_sent_abs >= 240.0 || std::abs(sent_yaw_dx) >= min_under_turn_px);
            if (effective_turn_done) {
                side = (snap.cur_side != OceanSide::None && snap.cur_side != pre_turn_side)
                           ? snap.cur_side
                           : ((locked != OceanSide::None && locked != pre_turn_side) ? locked : opp_side);
                coastal_tracker.reset(side);
                detail::emit_info(ctx, "掉头角度偏小（" + format_yaw_note(side) +
                                           "），但当前画面仍可见海面，跳过地图寻路直接补转并锁" +
                                           coastal_side_cn(side) + "继续巡海");
                reset_after_turnaround_common(ctx.clock->now_s());
                return true;
            }
        }
        if (snap.valid && !snap.still_sees_ocean && force_inland_180 && !ctx.should_stop()) {
            // 误入内陆草地且彻底无海面（即便伺服超时回正后仍无海）：严禁停在 0px 清空 side 继续往内陆走！
            // 强制按对称方向实打实转足 half_turn_px (≈180°) 翻侧，交由上层沿新正前方试探走出内陆。
            const double kInlandRetreatYawPx = half_turn_px;
            const double target_yaw = (std::abs(sent_yaw_dx) >= half_turn_px * 0.25)
                                          ? std::copysign(kInlandRetreatYawPx, sent_yaw_dx)
                                          : (turn_dir * kInlandRetreatYawPx);
            drag_yaw_segmented(target_yaw - sent_yaw_dx, 4, 0.012);
            if (!ctx.should_stop() && std::abs(sent_yaw_dx) >= half_turn_px * 0.92) {
                side = opp_side;
                coastal_tracker.reset(side);
                ++res.turnarounds;
                detail::emit_info(ctx, "内陆彻底无海强制完成 180° 折返（累计 " +
                                           std::to_string(res.turnarounds) + " 次，" + format_yaw_note(side) +
                                           "），沿新正前方试探返岸……");
                reset_after_turnaround_common(ctx.clock->now_s());
                stall_ticks = 0;
                bypass_stage = 0;
                boulder_streak = 0;
                return true;
            }
        }
        detail::emit_warn(ctx, "掉头未完成（" + format_yaw_note(side) + "），转退让/地图");
        last_turn_t = ctx.clock->now_s();
        // 失败后不再连续重试同一个无效掉头；优先地图返海，再尝试 #468 有界 1.5s 后退重扫自救，防木码头遮挡误停。
        if (!ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 8.0 &&
            run_map_nav_to_coast("掉头未完成，启用地图寻路返回海边……", /*ignore_cooldown=*/true) !=
                MapCoastNavOutcome::NotRun) {
            return false;
        }
        if (try_lost_coast_backoff_rescan()) {
            return true;
        }
        if (pre_turn_side != OceanSide::None && side == OceanSide::None) {
            side = (std::abs(sent_yaw_dx) >= need_px * 0.65)
                       ? ((pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left)
                       : pre_turn_side;
            last_known_side = side;
            coastal_tracker.reset(side);
        }
        stall_grace_until = ctx.clock->now_s() + 0.8;
        return false;
    }
    coastal_tracker.reset(side);
    ++res.turnarounds;
    detail::emit_info(ctx, "海岸掉头完成（累计 " + std::to_string(res.turnarounds) + " 次，" +
                               format_yaw_note(side) + "），当前海面在" + coastal_side_cn(side));
    reset_after_turnaround_common(ctx.clock->now_s());
    pier_bypass_cooldown_until = -1e9;
    pier_cooldown_from_failure = false;
    stall_ticks = 0;
    bypass_stage = 0;
    boulder_streak = 0;
    last_orb_real_progress_t = -1e9;
    beach_guard_streak = 0;
    turn_in_place_ticks = 0;
    pier_seen_ticks = 0;
    pier_under_feet_streak = 0;
    walk_yaw_accum_dx = 0.0;
    quick_stall_streak = 0;
    last_stall_walk_s = -1e9;
    nav_trk.recovery_stalls = 0;
    nav_trk.recovery_cooldown_until = -1e9;
    last_place_sample_walk = walk_time_s;
    // 09-D: 掉头仅改变朝向并非前向推进，严禁无条件刷新 last_confirmed_fwd_progress_t（由 stall_grace_until 提供掉头后起步宽限）。
    idle_joy_streak = 0;
    idle_joy_reseat_streak = 0;
    unconfirmed_walk_s = 0.0;
    unconfirmed_post_reseat_s = 0.0;
    unconfirmed_reseated = false;
    prev_ahead_x.reset();
    prev_raw_ocean_dist_px.reset();
    nav_trk.reset(ctx.clock->now_s());
    return true;
}

} // namespace petit::patrol_internal
