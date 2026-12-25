#include "coastal_session.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace petit::patrol_internal {

coastal::LargeDockEscapeStatus CoastalPatrolSession::try_escape_large_harbor_dock(bool startup_land_veto,
                                                                                   bool require_dock_confirm) {
    if (ctx.should_stop()) {
        return coastal::LargeDockEscapeStatus::Stopped;
    }
    if ((deadline - ctx.clock->now_s()) < 3.0) {
        return coastal::LargeDockEscapeStatus::BudgetExhausted;
    }
    const OceanSide fallback_side = (side != OceanSide::None)
                                        ? side
                                        : ((last_known_side != OceanSide::None) ? last_known_side : OceanSide::Right);
    auto make_sample = [](const CoastalSceneSegment& seg, const PierObstacleState& pst) -> coastal::LargeDockScanSample {
        return coastal::LargeDockScanSample{
            .ocean_ratio = seg.ocean.ocean_ratio,
            .raw_deep_ocean_ratio = seg.raw_deep_ocean_ratio,
            .inland_grass_ratio = seg.inland_grass_ratio,
            .inland_snow_ratio = seg.inland_snow_ratio,
            .under_feet_px = pst.under_feet_px,
            .near_feet_px = pst.near_feet_px,
            .ahead_px = pst.ahead_px,
            .total_px = pst.total_px,
            .in_no_go_zone = pst.in_no_go_zone,
        };
    };

    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok() || init_cap.value.empty()) {
        detail::emit_warn(ctx, "大码头脱困初检抓帧失败，放弃本次脱困尝试");
        return coastal::LargeDockEscapeStatus::Failed;
    }
    const CoastalSceneSegment init_sc = seg_frame(init_cap.value.view());
    const PierObstacleState init_pst = analyze_pier_obstacle(init_sc.pier_mask_small.view());
    const coastal::LargeDockScanSample init_sample = make_sample(init_sc, init_pst);

    const bool pier_mask_trapped =
        coastal::is_trapped_on_large_dock(init_sample) ||
        (init_pst.under_feet_px >= 1200 || init_pst.near_feet_px >= 2500 || init_pst.total_px >= 8000);
    const bool maybe_surrounded_by_sea =
        (init_sc.ocean.ocean_ratio >= 0.04 || init_sc.raw_deep_ocean_ratio >= 0.04 ||
         init_sc.inland_grass_ratio < 0.18);
    if (require_dock_confirm && !(pier_mask_trapped || maybe_surrounded_by_sea)) {
        return coastal::LargeDockEscapeStatus::Failed;
    }
    if (startup_land_veto &&
        startup_onnx_coast_conflicts_with_land(init_cap.value.view(), init_sc, ctx.mapper)) {
        return coastal::LargeDockEscapeStatus::Failed;
    }

    const double local_dock_budget_s =
        cfg.enable_visit_unstuck ? std::min(18.0, coastal::kLargeDockEscapeBudgetS) : coastal::kLargeDockEscapeBudgetS;
    const double escape_deadline = std::min(deadline, ctx.clock->now_s() + local_dock_budget_s);
    stick.release_camera(TouchReleaseReason::SharpTurn);
    stick.release_move(TouchReleaseReason::SharpTurn);

    // 优先通道（离线地图模式）：若导航会话已挂载且完成定位锚定，且当前位于离线码头区域，
    // 直接由桥面中心线 Dijkstra 求解器生成避摊位/避围栏的脱困路径（仅临时豁免本次脱困路径上的 Dock 格），
    // 引导走出干沙滩出口；若离线引导未确认彻底离板或处于纯视觉模式，无缝回退既有 360° 视觉环扫脱困。
    bool off_deck_confirmed = false;
    const double fwd_ang = -VirtualJoystick::kPi * 0.5;
    int dodge_sign = (fallback_side == OceanSide::Left) ? 1 : -1;
    coastal::LargeDockScanSample last_chk = init_sample;
    if (nav.active() && nav.has_map_anchor() && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline) {
        const auto dep = nav.plan_dock_departure();
        if (dep.started_on_dock && dep.found && dep.path.size() >= 2u) {
            std::vector<nav::TileCoord> dep_path;
            dep_path.reserve(dep.path.size());
            for (const auto& pt : dep.path) {
                dep_path.push_back(nav::TileCoord{pt.x, pt.y});
            }
            detail::emit_info(ctx, "离线地图模式命中码头区域，优先执行桥面中心线 Dijkstra 脱困（路径 " +
                                       std::to_string(dep_path.size()) + " 格 -> 干滩出口(" +
                                       std::to_string(dep.exit_cell.x) + "," +
                                       std::to_string(dep.exit_cell.y) + ")）……");
            Image dep_cur_frame;
            const int dep_steps = std::clamp(static_cast<int>(dep_path.size()) + 4, 4, 24);
            (void)nav.step_along_path(ctx, stick, init_cap.value, dep_cur_frame, dep_path,
                                      dep_steps, "dock_departure", /*keep_holding=*/false, escape_deadline);
            if (ctx.should_stop()) {
                return coastal::LargeDockEscapeStatus::Stopped;
            }
            if (dep_cur_frame.empty()) {
                if (auto post_dep_cap = ctx.frames->capture(); post_dep_cap.ok() && !post_dep_cap.value.empty()) {
                    dep_cur_frame = std::move(post_dep_cap.value);
                }
            }
            if (!dep_cur_frame.empty()) {
                const CoastalSceneSegment dep_sc = seg_frame(dep_cur_frame.view());
                const PierObstacleState dep_pst = analyze_pier_obstacle(dep_sc.pier_mask_small.view());
                last_chk = make_sample(dep_sc, dep_pst);
                if (coastal::is_clear_of_large_dock(last_chk)) {
                    off_deck_confirmed = true;
                    detail::emit_info(ctx, "离线地图桥面中心线脱困已确认离开木甲板，转入海岸重锁……");
                }
            }
            if (!off_deck_confirmed && ctx.clock->now_s() >= escape_deadline) {
                prev_frame = {};
                return coastal::LargeDockEscapeStatus::BudgetExhausted;
            }
        }
    }

    if (!off_deck_confirmed) {
    const double pitch_up_seg = coastal::kLargeDockPitchUpDyPx * 0.5;
    int pitch_up_drags = 0;
    auto restore_pitch = [&]() {
        if (pitch_up_drags <= 0) {
            return;
        }
        const int drags_to_restore = pitch_up_drags;
        pitch_up_drags = 0;
        const double pitch_down_seg = coastal::kLargeDockPitchDownDyPx * 0.5;
        bool ok = true;
        for (int p = 0; p < drags_to_restore && ok; ++p) {
            ok = stick.drag_camera(0.0, pitch_down_seg, 4, 0.015, false);
        }
        if (!ok) {
            detail::emit_warn(ctx, "大码头脱困恢复视角俯仰失败");
        }
        ctx.clock->sleep_s(0.12);
    };
    struct PitchRestoreGuard {
        decltype(restore_pitch)& fn;
        ~PitchRestoreGuard() { fn(); }
    } pitch_guard{restore_pitch};

    // 开局 lock_top_down_pitch 会将俯仰压至机械顶死极限（+960px~+1080px），
    // 仅抬 2×-120px=-240px 在 60k 宽甲板内部仍只见木板与顶棚；直接抬满 4×-120px=-480px 看清三面海地平线，
    // 离开阶段 A 时由 pitch_guard 精确下压等量还原。
    constexpr int kStageAPitchUpSteps = 4;
    bool pitch_up_ok = true;
    for (int p = 0; p < kStageAPitchUpSteps && pitch_up_ok; ++p) {
        pitch_up_ok = stick.drag_camera(0.0, pitch_up_seg, 4, 0.015, false);
        if (pitch_up_ok) {
            ++pitch_up_drags;
        }
    }
    if (!pitch_up_ok) {
        detail::emit_warn(ctx, "大码头脱困抬高俯视视角失败，中止本次环扫");
        prev_frame = {};
        return coastal::LargeDockEscapeStatus::Failed;
    }
    ctx.clock->sleep_s(0.14);

    const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
    const int scan_steps = coastal::compute_large_dock_scan_steps(eff_dpp);
    std::vector<coastal::LargeDockScanSample> scan_samples;
    scan_samples.reserve(static_cast<std::size_t>(scan_steps));
    bool scan_drag_failed = false;
    int steps_dragged = 0;
    for (int k = 0; k < scan_steps && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++k) {
        if (auto sc_cap = ctx.frames->capture(); sc_cap.ok() && !sc_cap.value.empty()) {
            const CoastalSceneSegment sc_k = seg_frame(sc_cap.value.view());
            const PierObstacleState pst_k = analyze_pier_obstacle(sc_k.pier_mask_small.view());
            scan_samples.push_back(make_sample(sc_k, pst_k));
        } else {
            detail::emit_warn(ctx, "大码头环扫第 " + std::to_string(k) + " 步抓帧失败，剔除该无效样本");
            scan_samples.push_back(coastal::LargeDockScanSample{.valid = false});
        }
        if (k + 1 < scan_steps) {
            if (stick.drag_camera(coastal::kLargeDockScanStepDxPx, 0.0, 4, 0.015, false)) {
                nav::record_cam_drag_yaw(nav, coastal::kLargeDockScanStepDxPx);
                ++steps_dragged;
            } else {
                scan_drag_failed = true;
                break;
            }
            ctx.clock->sleep_s(0.10);
        }
    }

    if (ctx.should_stop()) {
        restore_pitch();
        return coastal::LargeDockEscapeStatus::Stopped;
    }
    if (ctx.clock->now_s() >= escape_deadline) {
        restore_pitch();
        prev_frame = {};
        return coastal::LargeDockEscapeStatus::BudgetExhausted;
    }
    const coastal::LargeDockHeadingChoice heading = coastal::select_large_dock_exit_heading(scan_samples);
    const bool confirmed_dock =
        pier_mask_trapped || (heading.valid && heading.max_ocean >= 0.06 && heading.min_ocean <= 0.04);
    if (scan_drag_failed || !heading.valid || (require_dock_confirm && !confirmed_dock)) {
        restore_pitch();
        prev_frame = {};
        return coastal::LargeDockEscapeStatus::Failed;
    }

    const int target_idx = heading.best_index;
    const auto& best_sample = scan_samples[static_cast<std::size_t>(target_idx)];
    detail::emit_info(ctx, "检测到身处大码头/木甲板（脚下 " +
                               std::to_string(std::max(init_pst.under_feet_px, init_pst.near_feet_px) / 1000) +
                               "k，环扫" + std::to_string(scan_samples.size()) + "步全周海面 " +
                               std::to_string(static_cast<int>(heading.min_ocean * 100.0)) + "%~" +
                               std::to_string(static_cast<int>(heading.max_ocean * 100.0)) +
                               "%），锁定陆侧出口方向 k=" + std::to_string(target_idx) +
                               "(草=" + std::to_string(static_cast<int>(best_sample.inland_grass_ratio * 100.0)) +
                               "%,雪=" + std::to_string(static_cast<int>(best_sample.inland_snow_ratio * 100.0)) +
                               "%,海=" + std::to_string(static_cast<int>(best_sample.ocean_ratio * 100.0)) +
                               "%) 自动脱困……");

    // 始终沿环扫反方向精确原路回退至 target_idx（<= 0 步），彻底消除 360° 灵敏度误差导致向前跨圈落入 47% 海面的偏差。
    const int rewind_dk = coastal::compute_exact_scan_rewind_steps(target_idx, steps_dragged);
    const int steps_turn = std::abs(rewind_dk);
    const double dir_dx = (rewind_dk >= 0) ? coastal::kLargeDockScanStepDxPx : -coastal::kLargeDockScanStepDxPx;
    const double best_land_ratio = std::max(best_sample.inland_grass_ratio, best_sample.inland_snow_ratio);
    const bool use_peak_rewind_lock = (best_land_ratio >= coastal::kLargeDockRewindLockMinGrass);
    const double peak_lock_grass = std::max(
        coastal::kLargeDockRewindLockMinGrass,
        best_land_ratio * coastal::kLargeDockRewindPeakRatio);
    for (int s = 0; s < steps_turn && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++s) {
        if (stick.drag_camera(dir_dx, 0.0, 4, 0.015, false)) {
            nav::record_cam_drag_yaw(nav, dir_dx);
        } else {
            detail::emit_warn(ctx, "大码头脱困转向出口航向时镜头拖拽失败");
            break;
        }
        ctx.clock->sleep_s(0.10);
        if (use_peak_rewind_lock) {
            if (auto rw_cap = ctx.frames->capture(); rw_cap.ok() && !rw_cap.value.empty()) {
                const CoastalSceneSegment rw_sc = seg_frame(rw_cap.value.view());
                const PierObstacleState rw_pst = analyze_pier_obstacle(rw_sc.pier_mask_small.view());
                if (coastal::is_direct_large_dock_exit(make_sample(rw_sc, rw_pst), peak_lock_grass)) {
                    PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_rewind_peak_lock step=" +
                                           std::to_string(s + 1) + "/" + std::to_string(steps_turn) +
                                           " grass=" + std::to_string(static_cast<int>(rw_sc.inland_grass_ratio * 100.0)));
                    break;
                }
            }
        }
    }
    restore_pitch();

    // 阶段 B：关闭遇海与遇木板早停，沿背海朝陆方向连续推进，结合左右海面/护栏迫近对称度做中心线微纠偏，
    // 顶栏杆/货箱时自适应滑墙绕行。
    int consecutive_stalls = 0;
    int same_side_dodges = 0;
    int wall_flips = 0;
    int stagnant_segs = 0;
    int prev_under_px = init_sample.under_feet_px;
    int prev_near_px = init_sample.near_feet_px;
    double left_edge_exposure = 0.0;
    double right_edge_exposure = 0.0;
    auto update_edge_exposure = [&](const ImageView& ocean_mask) {
        if (ocean_mask.empty() || ocean_mask.width() < 4 || ocean_mask.height() < 4) {
            left_edge_exposure = 0.0;
            right_edge_exposure = 0.0;
            return;
        }
        const int mw = ocean_mask.width();
        const int mh = ocean_mask.height();
        const int y0 = mh / 5;
        const int band_h = std::max(1, (mh * 3) / 5);
        const int half_w = mw / 2;
        const Rect left_roi{0, y0, half_w, band_h};
        const Rect right_roi{half_w, y0, mw - half_w, band_h};
        left_edge_exposure = static_cast<double>(count_nonzero(ocean_mask, left_roi)) /
                             static_cast<double>(std::max(1, left_roi.area()));
        right_edge_exposure = static_cast<double>(count_nonzero(ocean_mask, right_roi)) /
                              static_cast<double>(std::max(1, right_roi.area()));
    };
    update_edge_exposure(init_sc.ocean.mask_small.view());
    constexpr int kFullDeckUnderPx = 34000;
    constexpr int kFullDeckNearPx = 55000;
    constexpr int kStagnantDeltaUnderPx = 1500;
    constexpr int kStagnantDeltaNearPx = 3000;

    for (int seg = 0; seg < coastal::kLargeDockMaxWalkSegments && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++seg) {
        const double seg_walk_ang = coastal::compute_large_dock_centerline_walk_angle(
            fwd_ang, left_edge_exposure, right_edge_exposure);
        const auto st = walk_coastal_guarded(
            ctx, stick, nav, seg_walk_ang, coastal::kLargeDockWalkSegmentS, fallback_side, coast_track_offset,
            /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
            /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
            0.0, 0.18, 4, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.95);
        if (st == GuardWalkStatus::Stopped) {
            return ctx.should_stop() ? coastal::LargeDockEscapeStatus::Stopped
                                     : coastal::LargeDockEscapeStatus::Failed;
        }

        bool wood_plateau_stagnant = false;
        bool chk_cap_ok = false;
        if (auto chk_cap = ctx.frames->capture(); chk_cap.ok() && !chk_cap.value.empty()) {
            chk_cap_ok = true;
            const CoastalSceneSegment chk_sc = seg_frame(chk_cap.value.view());
            const PierObstacleState chk_pst = analyze_pier_obstacle(chk_sc.pier_mask_small.view());
            last_chk = make_sample(chk_sc, chk_pst);
            update_edge_exposure(chk_sc.ocean.mask_small.view());
            const bool flat_wood =
                (last_chk.under_feet_px >= kFullDeckUnderPx && last_chk.near_feet_px >= kFullDeckNearPx) ||
                (std::abs(last_chk.under_feet_px - prev_under_px) < kStagnantDeltaUnderPx &&
                 std::abs(last_chk.near_feet_px - prev_near_px) < kStagnantDeltaNearPx &&
                 last_chk.under_feet_px >= coastal::kLargeDockEnterUnderFeetPx);
            stagnant_segs = flat_wood ? (stagnant_segs + 1) : 0;
            prev_under_px = last_chk.under_feet_px;
            prev_near_px = last_chk.near_feet_px;
            wood_plateau_stagnant = (stagnant_segs >= 2);
            PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_step seg=" + std::to_string(seg + 1) +
                                   " under_px=" + std::to_string(last_chk.under_feet_px) +
                                   " near_px=" + std::to_string(last_chk.near_feet_px) +
                                   " oc=" + std::to_string(static_cast<int>(last_chk.ocean_ratio * 100.0)) +
                                   " grass=" + std::to_string(static_cast<int>(last_chk.inland_grass_ratio * 100.0)) +
                                   " stalled=" + std::to_string(st == GuardWalkStatus::Stalled ? 1 : 0) +
                                   " stag=" + std::to_string(stagnant_segs));
            if (coastal::is_clear_of_large_dock(last_chk)) {
                off_deck_confirmed = true;
                break;
            }
            const double eff_oc = std::max(last_chk.ocean_ratio, last_chk.raw_deep_ocean_ratio);
            // 仅当未直面大片深海护栏（eff_oc < 0.42）且脚下木板显著下降时，才视作接近陆地坡道口；
            // 若直面海护栏（eff_oc >= 0.42，例如 oc=69%~72% 且 near_px=0），绝不可屏蔽避海转镜！
            const bool near_exit_threshold =
                ((last_chk.under_feet_px < coastal::kLargeDockEnterUnderFeetPx) ||
                 (last_chk.near_feet_px < 12000)) &&
                (eff_oc < 0.42);
            const double turn_away_oc_thresh =
                (seg == 0) ? coastal::kLargeDockHeadingGuardMinOcean : coastal::kLargeDockSeaTurnAwayMinOcean;
            bool turned_away_from_sea = false;
            if (!near_exit_threshold && eff_oc >= turn_away_oc_thresh) {
                // 三面环海码头严禁盲目 180° 掉头（否则在东西两侧海护栏间乒乓往返）；
                // 改为按 90° 步进（每次 2×210px=420px，最多 3 次覆盖全部四向），见无海面方向即停锁。
                // 注意：若脚下/近脚木板已显著下降（已走到坡道口即将踏上沙滩），海面出现说明已到海滩边，绝不可转回码头！
                turned_away_from_sea = true;
                const double qtr_step_dx = ((dodge_sign > 0) ? coastal::kLargeDockSeaQuarterTurnDxPx
                                                             : -coastal::kLargeDockSeaQuarterTurnDxPx) * 0.5;
                for (int qtr = 0; qtr < 3 && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++qtr) {
                    bool qtr_drag_ok = true;
                    for (int s2 = 0; s2 < 2 && !ctx.should_stop(); ++s2) {
                        if (stick.drag_camera(qtr_step_dx, 0.0, 4, 0.015, false)) {
                            nav::record_cam_drag_yaw(nav, qtr_step_dx);
                        } else {
                            qtr_drag_ok = false;
                            detail::emit_warn(ctx, "大码头脱困避海 90° 转镜失败");
                            break;
                        }
                        ctx.clock->sleep_s(0.06);
                    }
                    if (!qtr_drag_ok) {
                        break;
                    }
                    if (auto q_cap = ctx.frames->capture(); q_cap.ok() && !q_cap.value.empty()) {
                        const CoastalSceneSegment q_sc = seg_frame(q_cap.value.view());
                        const double q_oc = std::max(q_sc.ocean.ocean_ratio, q_sc.raw_deep_ocean_ratio);
                        if (q_oc < coastal::kLargeDockHeadingGuardMinOcean) {
                            PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_sea_clear qtr=" + std::to_string(qtr + 1) +
                                                   " oc=" + std::to_string(static_cast<int>(q_oc * 100.0)));
                            break;
                        }
                    }
                }
            }
            if (turned_away_from_sea) {
                // 刚把镜头转离海侧栏杆，下一拍直接沿新无海方向前进，不再对旧方向做无效侧滑。
                stagnant_segs = 0;
                continue;
            }
        } else {
            detail::emit_warn(ctx, "大码头推进第 " + std::to_string(seg + 1) + " 段抓帧失败，保持当前状态继续探测");
        }

        const bool effectively_stalled = (st == GuardWalkStatus::Stalled) || wood_plateau_stagnant;
        if (effectively_stalled && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline) {
            ++consecutive_stalls;
            stagnant_segs = 0;
            // 先纯后退脱离护栏/木柱 V 形死角，避免侧滑仍贴死碰撞盒导致双侧连卡。
            const double back_ang = fwd_ang + VirtualJoystick::kPi;
            const auto back_st = walk_coastal_guarded(
                ctx, stick, nav, back_ang, coastal::kLargeDockCornerBackoffS, fallback_side, coast_track_offset,
                /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                0.0, 0.12, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.90);
            if (back_st == GuardWalkStatus::Stopped) {
                return ctx.should_stop() ? coastal::LargeDockEscapeStatus::Stopped
                                         : coastal::LargeDockEscapeStatus::Failed;
            }
            if (!stick.tap_slot("jump_button", 0.04, false)) {
                PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_jump_tap_failed");
            }
            const double stall_eff_oc = std::max(last_chk.ocean_ratio, last_chk.raw_deep_ocean_ratio);
            const double stall_eff_land = std::max(last_chk.inland_grass_ratio, last_chk.inland_snow_ratio);
            const bool facing_clear_land_sector =
                (stall_eff_land >= coastal::kLargeDockDirectExitMinGrass &&
                 stall_eff_oc < coastal::kLargeDockLandLockMaxOcean);
            constexpr int kDescendingRampNearPx = 48000;
            const bool still_on_full_deck =
                (last_chk.under_feet_px >= kFullDeckUnderPx &&
                 last_chk.near_feet_px >= kDescendingRampNearPx);
            const bool allow_plateau_turn90 =
                consecutive_stalls >= 3 &&
                still_on_full_deck &&
                (!facing_clear_land_sector || wall_flips >= 1) &&
                coastal::should_rotate_camera_on_large_dock_stall(last_chk, consecutive_stalls);
            if (allow_plateau_turn90) {
                // 连续 3 拍仍在满甲板停滞（未开始下斜坡 near_px >= 48k），且非首次面对陆侧草地（或已翻转仍撞栏杆死角），
                // 旋转 90° 切换新轴线；正在下出口斜坡（near_px < 48k）时严禁 90° 转回甲板！
                const double qtr_step_dx = ((dodge_sign > 0) ? coastal::kLargeDockSeaQuarterTurnDxPx
                                                             : -coastal::kLargeDockSeaQuarterTurnDxPx) * 0.5;
                bool turn_ok = true;
                for (int s2 = 0; s2 < 2 && !ctx.should_stop(); ++s2) {
                    if (stick.drag_camera(qtr_step_dx, 0.0, 4, 0.015, false)) {
                        nav::record_cam_drag_yaw(nav, qtr_step_dx);
                    } else {
                        turn_ok = false;
                        detail::emit_warn(ctx, "大码头满甲板停滞 90° 换向转镜失败");
                        break;
                    }
                    ctx.clock->sleep_s(0.06);
                }
                if (turn_ok) {
                    PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_plateau_turn90 sign=" + std::to_string(dodge_sign));
                    consecutive_stalls = 0;
                    same_side_dodges = 0;
                    wall_flips = 0;
                    continue;
                }
            }
            // Bug-2 沿栏杆单侧持续横移滑墙（保持镜头锁定陆侧轴线不转偏）：
            // 使用 0.18s×4 拍（0.72s）确认真撞死角；绝不在同拍反滑抵消位移。
            const double dodge_ang =
                coastal::compute_large_dock_stall_dodge_angle(fwd_ang, consecutive_stalls, dodge_sign);
            const double dodge_dur =
                coastal::kLargeDockDodgeSegmentS + ((consecutive_stalls >= 2) ? 0.40 : 0.0);
            const auto dodge_st = walk_coastal_guarded(
                ctx, stick, nav, dodge_ang, dodge_dur, fallback_side, coast_track_offset,
                /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                0.0, 0.18, 4, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.90);
            if (dodge_st == GuardWalkStatus::Stopped) {
                return ctx.should_stop() ? coastal::LargeDockEscapeStatus::Stopped
                                         : coastal::LargeDockEscapeStatus::Failed;
            }
            ++same_side_dodges;
            if (dodge_st == GuardWalkStatus::Stalled || same_side_dodges >= 3) {
                dodge_sign = -dodge_sign;
                same_side_dodges = 0;
                ++wall_flips;
                PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_wall_flip sign=" + std::to_string(dodge_sign) +
                                       " corner_hit=" + std::to_string(dodge_st == GuardWalkStatus::Stalled ? 1 : 0));
                if (cfg.enable_visit_unstuck && wall_flips >= 1) {
                    detail::emit_info(ctx, "大码头滑墙首次换向仍受阻，提前交由回本岛固定出港脱困……");
                    break;
                }
            }
        } else if (chk_cap_ok && last_chk.under_feet_px < coastal::kLargeDockEnterUnderFeetPx) {
            // 仅当新鲜抓帧确认脚下木板像素显著下降（确已走上出口坡道）时才清零累计停滞计数。
            consecutive_stalls = 0;
            same_side_dodges = 0;
            wall_flips = 0;
        }
    }
    } // !off_deck_confirmed

    if (ctx.should_stop()) {
        return coastal::LargeDockEscapeStatus::Stopped;
    }
    if (!off_deck_confirmed) {
        const bool budget_exhausted = (ctx.clock->now_s() >= escape_deadline);
        detail::emit_warn(ctx, budget_exhausted
                                   ? "大码头自动脱困局部预算到期仍未完全离开木甲板（脚下仍剩 " +
                                         std::to_string(std::max(last_chk.under_feet_px, last_chk.near_feet_px) / 1000) +
                                         "k），转交后续复位处理"
                                   : "大码头自动脱困未能在预算内完全离开木甲板（脚下仍剩 " +
                                         std::to_string(std::max(last_chk.under_feet_px, last_chk.near_feet_px) / 1000) +
                                         "k），严禁误报成功");
        prev_frame = {};
        return budget_exhausted ? coastal::LargeDockEscapeStatus::BudgetExhausted
                                : coastal::LargeDockEscapeStatus::Failed;
    }

    // 阶段 C（R50 提速 + P1-33 局部脱困预算收束）：
    // 确认脚下已离板后全程按局部 escape_deadline 限时重锁海岸，禁止误传全局整场 deadline 长时间空转。
    OceanSide probe_side = fallback_side;
    auto rescan_dock = [&](double max_s) {
        const double rem_s = escape_deadline - ctx.clock->now_s();
        if (rem_s <= 0.0) return false;
        return scan_360_in_place(ctx, stick, nav, escape_deadline, /*raised=*/true, probe_side,
                                 coast_track_offset, seg_ai, /*require_turn=*/false,
                                 /*deep_confirm_min=*/0.030, nullptr, std::min(max_s, rem_s),
                                 /*force_scan_sign=*/0.0, startup_land_veto);
    };
    bool locked = rescan_dock(9.5);
    if (!locked && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline) {
        const int max_slide_tries = cfg.enable_visit_unstuck ? 1 : 2;
        for (int slide_try = 0;
             slide_try < max_slide_tries && !locked && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline;
             ++slide_try) {
            const int cur_sign = (slide_try == 0) ? dodge_sign : -dodge_sign;
            const double slide_ang = fwd_ang + ((cur_sign > 0) ? 1.25 : -1.25);
            const double raw_slide_dur =
                (slide_try == 0) ? coastal::kLargeDockPostEscapeSlideS : (coastal::kLargeDockPostEscapeSlideS + 1.0);
            const double slide_dur = std::min(raw_slide_dur, std::max(0.0, escape_deadline - ctx.clock->now_s()));
            if (slide_dur <= 0.05) break;
            const auto slide_st = walk_coastal_guarded(
                ctx, stick, nav, slide_ang, slide_dur, fallback_side, coast_track_offset,
                true, true, false, false, 0.05, 0.12, 3, nullptr, true, seg_ai, true, 0.95);
            if (slide_st == GuardWalkStatus::Stopped) {
                return ctx.should_stop() ? coastal::LargeDockEscapeStatus::Stopped
                                         : coastal::LargeDockEscapeStatus::Failed;
            }
            locked = rescan_dock(8.5);
        }
    }
    if (!locked && !cfg.enable_visit_unstuck && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline) {
        // 离板斜坡直通内陆广场时，海面位于斜后方 ~125°；转角并带码头保护斜向回切开阔沙滩，再扫海重锁。
        const double turn_dx = (dodge_sign > 0) ? 280.0 : -280.0;
        for (int s2 = 0; s2 < 2 && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++s2) {
            if (stick.drag_camera(turn_dx, 0.0, 4, 0.015, false)) nav::record_cam_drag_yaw(nav, turn_dx);
            else { detail::emit_warn(ctx, "大码头离板后斜切归岸转镜失败"); break; }
            ctx.clock->sleep_s(0.06);
        }
        const double shore_dur = std::min(2.6, std::max(0.0, escape_deadline - ctx.clock->now_s()));
        if (shore_dur > 0.05 && !ctx.should_stop()) {
            const auto shore_st = walk_coastal_guarded(
                ctx, stick, nav, fwd_ang, shore_dur, fallback_side, coast_track_offset,
                true, true, false, false, 0.05, 0.12, 3, nullptr, true, seg_ai, true, 0.95);
            if (shore_st == GuardWalkStatus::Stopped) {
                return ctx.should_stop() ? coastal::LargeDockEscapeStatus::Stopped
                                         : coastal::LargeDockEscapeStatus::Failed;
            }
        }
        locked = rescan_dock(8.5);
    }
    if (ctx.should_stop()) {
        return coastal::LargeDockEscapeStatus::Stopped;
    }
    if (!locked || probe_side == OceanSide::None) {
        const bool budget_exhausted = (ctx.clock->now_s() >= escape_deadline);
        detail::emit_warn(ctx, budget_exhausted
                                   ? "大码头已离开木甲板，但局部脱困预算到期未能重锁海岸"
                                   : "大码头已离开木甲板，但重锁海岸未见海面");
        prev_frame = {};
        return budget_exhausted ? coastal::LargeDockEscapeStatus::BudgetExhausted
                                : coastal::LargeDockEscapeStatus::Failed;
    }

    side = probe_side;
    last_known_side = side;
    if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
        const CoastalSceneSegment post_sc = seg_frame(post_cap.value.view());
        if (post_sc.ocean.ocean_ratio < 0.14 && post_sc.raw_deep_ocean_ratio < 0.10) {
            if (!return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.2, seg_ai, 0.0,
                                             /*stop_on_pier=*/true)) {
                PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_return_seaward_partial");
                // R81：刚从大码头向陆侧走下木甲板时，角色正位于码头正后方的干沙滩上，直接向海切回会立刻撞回同一座码头坡道；
                // 先沿海岸前向平移 2.2s 错开码头横向宽度，再向海切回重锁海岸线，彻底避免误触发 VisitUnstuck！
                const double clear_dock_ang =
                    -VirtualJoystick::kPi * 0.5 + ((side == OceanSide::Left) ? 0.18 : -0.18);
                (void)walk_coastal_guarded(ctx, stick, nav, clear_dock_ang, 2.2, side, 50.0,
                                           false, false, false, false, 0.0, 0.10, 3, nullptr,
                                           false, seg_ai, false, 1.0, false, false);
                if (!ctx.should_stop()) {
                    (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 0.0,
                                                      /*stop_on_pier=*/true);
                }
                // R51：若横向错开并二次向海切入后仍被大码头栈道阻隔且视野海面极低（oc<8% 且 deep<6%），
                // 严禁把“背海面桥”的残缺态交回巡海（会立刻 180° 转进干沙滩丢海），再判失败转 VisitUnstuck 固定出港。
                if (auto re_cap = ctx.frames->capture(); re_cap.ok() && !re_cap.value.empty()) {
                    const CoastalSceneSegment re_sc = seg_frame(re_cap.value.view());
                    const PierObstacleState re_pier = analyze_pier_obstacle(re_sc.pier_mask_small.view());
                    if (re_sc.ocean.ocean_ratio < 0.08 && re_sc.raw_deep_ocean_ratio < 0.06 &&
                        (re_pier.ahead_px >= 15000 || re_pier.near_feet_px >= 6000 || re_pier.total_px >= 25000)) {
                        detail::emit_warn(ctx, "大码头离板后仍被栈道阻隔且海面过低（oc=" +
                                                   std::to_string(static_cast<int>(std::lround(re_sc.ocean.ocean_ratio * 100.0))) +
                                                   "%），转交 VisitUnstuck 固定出港");
                        prev_frame = {};
                        return coastal::LargeDockEscapeStatus::Failed;
                    }
                }
            }
        }
    }

    reset_after_coast_relock(side);
    pier_bypass_cooldown_until = ctx.clock->now_s() + coastal::kLargeDockPostEscapeCooldownS;
    pier_cooldown_from_failure = false;
    dock_trap_failures.reset();
    detail::emit_info(ctx, std::string("大码头自动脱困成功（已离开木甲板并重锁海岸）：海面在") + coastal_side_cn(side) +
                               "，恢复海岸巡逻");
    return coastal::LargeDockEscapeStatus::Escaped;
}

} // namespace petit::patrol_internal
