#include "patrol_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

#include "petit/route_metrics.hpp"
#include "petit/task_recovery.hpp"

namespace petit::patrol_internal {

double patrol_band_ocean_ratio(const ImageView& mask_small) noexcept {
    if (mask_small.empty() || mask_small.channels() != 1) {
        return 0.0;
    }
    const int w = mask_small.width();
    const int h = mask_small.height();
    const int y0 = std::clamp(h * 110 / 720, 0, h);
    const int y1 = std::clamp(h * 600 / 720, y0, h);
    if (w <= 0 || y1 <= y0) {
        return 0.0;
    }
    const Rect band{0, y0, w, y1 - y0};
    return static_cast<double>(count_nonzero(mask_small, band)) / static_cast<double>(band.area());
}

GuardWalkStatus walk_coastal_guarded(TaskContext& ctx,
                                     VirtualJoystick& stick,
                                     nav::NavSession& nav,
                                     double angle_rad,
                                     double duration_s,
                                     OceanSide side,
                                     double desired_offset_px,
                                     bool stop_on_ocean,
                                     bool stop_on_front_ocean,
                                     bool stop_on_shore_lane,
                                     bool stop_if_ocean_lost,
                                     double min_ocean_ratio,
                                     // 巡航采样步长。每拍都要做一次 320x192 ONNX 分割 + 白浪扩张，
                                     // 推理耗时实际压在行进速度上：0.12s 一拍时“走一步停一下”，
                                     // 实测鱼影发现率只有 1 个/82 秒。放到 0.18s 后相同距离下
                                     // 分割次数少 1/3，而停步保护最多晚 0.18s（远小于碰撞容错）。
                                     double step_s,
                                     int stall_confirm_ticks,
                                     double* out_elapsed_s,
                                     bool stop_on_pier,
                                     const CoastalSegmenterAI* seg_ai,
                                     bool require_deep_ocean_stop,
                                     double move_mag,
                                     bool stop_on_inland_terrain,
                                     bool blind_bridge_terrain_guard,
                                     bool* out_hit_inland_terrain,
                                     bool stop_on_patrol_ocean) {
    if (out_hit_inland_terrain != nullptr) {
        *out_hit_inland_terrain = false;
    }
    struct StickGuard {
        VirtualJoystick& stick_ref;
        ~StickGuard() noexcept { stick_ref.release_move(); }
    } stick_guard{stick};

    const double clamped_mag = std::clamp(move_mag, 0.25, 1.0);
    const double t0 = ctx.clock->now_s();
    double elapsed = 0.0;
    double last_jump_s = -1e9;
    int stall_cnt = 0;
    int idle_joy_streak = 0;
    bool idle_joy_reseated = false;
    Image prev_f;
    while ((duration_s - elapsed) > 1e-4 && !ctx.should_stop()) {
        const double seg = std::min(step_s, duration_s - elapsed);
        (void)stick.step_move(angle_rad, clamped_mag, seg, /*release_after=*/false);
        nav::record_kinematic_step(nav, angle_rad, clamped_mag, seg);
        elapsed = ctx.clock->now_s() - t0;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            if (out_elapsed_s) *out_elapsed_s = elapsed;
            return GuardWalkStatus::Stopped;
        }
        const ImageView fv = cap.value.view();
        if (ctx.mapper != nullptr && stick.is_multitouch() && stick.is_move_held() &&
            VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center())) {
            if (++idle_joy_streak >= 2 && !idle_joy_reseated) {
                idle_joy_streak = 0;
                idle_joy_reseated = true;
                stick.release_camera(TouchReleaseReason::Interact);
                (void)stick.reseat(angle_rad, clamped_mag, 0.06);
                stall_cnt = 0;
                prev_f = {};
                continue;
            }
        } else {
            idle_joy_streak = 0;
        }
        if (nav.auto_jump_on_prompt() &&
            ctx.mapper != nullptr && (ctx.clock->now_s() - last_jump_s) >= 0.55 &&
            JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.05, /*resume_move=*/true);
            last_jump_s = ctx.clock->now_s();
            stall_cnt = 0;
        }
        Image motion_water_mask;
        if (stop_on_ocean || stop_on_patrol_ocean || stop_on_front_ocean || stop_on_shore_lane ||
            stop_if_ocean_lost || stop_on_pier || stop_on_inland_terrain) {
            const CoastalSceneSegment scene = segment_patrol_frame(ctx, fv, seg_ai);
            const OceanSegmentResult& oc = scene.ocean;
            motion_water_mask = oc.mask_small.clone();
            const Image& pier_mask = scene.pier_mask_small;
            if (stop_on_pier) {
                const PierObstacleState pst = analyze_pier_obstacle(pier_mask.view());
                if (is_pier_guarded_walk_blocked(pst)) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Pier;
                }
            }
            Image surf_mask;
            ImageView mask_v = (require_deep_ocean_stop && !scene.raw_deep_mask_small.empty())
                                   ? scene.raw_deep_mask_small.view()
                                   : oc.mask_small.view();
            if (!require_deep_ocean_stop && oc.ocean_ratio >= 0.02) {
                surf_mask = extend_ocean_with_surf(fv, oc.mask_small.view(), pier_mask.view());
                if (!surf_mask.empty()) mask_v = surf_mask.view();
            }
            const auto ca = analyze_coastline(mask_v, side, desired_offset_px);
            const double stop_oc_ratio = require_deep_ocean_stop ? scene.raw_deep_ocean_ratio : ca.ocean_ratio;
            if (stop_on_front_ocean && ca.ahead_corridor_water_ratio >= 0.22 &&
                (!require_deep_ocean_stop || scene.raw_deep_ocean_ratio >= 0.065)) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_on_shore_lane && side != OceanSide::None && stop_oc_ratio >= 0.14 &&
                ca.steer_err_x_720.has_value()) {
                const bool on_lane = (side == OceanSide::Left && *ca.steer_err_x_720 >= -85.0) ||
                                     (side == OceanSide::Right && *ca.steer_err_x_720 <= 85.0);
                if (on_lane) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Ocean;
                }
            }
            if (stop_on_patrol_ocean && patrol_band_ocean_ratio(mask_v) >= kPatrolOceanMinRatio) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_on_ocean && stop_oc_ratio >= 0.10) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_on_inland_terrain &&
                detail::should_abort_inland_bypass_for_terrain(fv, scene, ca.ocean_ratio, blind_bridge_terrain_guard)) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                if (out_hit_inland_terrain != nullptr) *out_hit_inland_terrain = true;
                return GuardWalkStatus::OceanLost;
            }
            if (stop_if_ocean_lost &&
                (ca.ocean_ratio < min_ocean_ratio ||
                 petit::coastal::is_inland_boundary_exceeded(scene, ca.ocean_ratio, min_ocean_ratio))) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::OceanLost;
            }
        }
        if (!prev_f.empty()) {
            if (symmetric_bypass_scene_motion(prev_f.view(), fv, side, motion_water_mask.view()) < 1.25) {
                if (++stall_cnt >= stall_confirm_ticks) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Stalled;
                }
            } else {
                stall_cnt = 0;
            }
        }
        prev_f = std::move(cap.value);
    }
    if (out_elapsed_s) *out_elapsed_s = elapsed;
    return ctx.should_stop() ? GuardWalkStatus::Stopped : GuardWalkStatus::Done;
}

// 抬头平视主海面扫描占比：复用既有天空过滤，剔除 ONNX 平视域外绿草假阳性（实机 t0288s/t0342s）
// 与草地仰视触顶纯深蓝天（无暖沙滩支撑）误判。

bool scan_360_in_place(TaskContext& ctx,
                       VirtualJoystick& stick,
                       nav::NavSession& nav,
                       double deadline,
                       bool raised,
                       OceanSide& out_side,
                       double desired_offset_px,
                       const CoastalSegmenterAI* seg_ai,
                       bool require_turn,
                       // 扫完圈后要求超视内仍有这么多深海才算“找到海岸”。
                       // 宽视角参考值 0.065 偏高，手机窄视角下扫到 1.5%~4% 的
                       // 远海带是常态，6.5% 会把前面的扫圈与行走全部作废，
                       // 然后直接掉进地图寻路→连续 2 次失败→整轮重启。
                       double deep_confirm_min,
                       double* out_net_yaw_dx,
                       double max_sweep_s,
                       double force_scan_sign,
                       bool startup_land_veto) {
    if (out_net_yaw_dx != nullptr) {
        *out_net_yaw_dx = 0.0;
    }
    if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
        return false;
    }
    stick.release_move();
    const double scan_start_t = ctx.clock->now_s();

    double raised_dy_total = 0.0;
    double net_yaw_dx = 0.0;
    struct ScanExitGuard {
        TaskContext& ctx_ref;
        VirtualJoystick& stick_ref;
        double& raised_ref;
        double& yaw_ref;
        double* out_yaw_ptr;

        void restore_pitch_now() noexcept {
            if (raised_ref <= 1e-3) return;
            // 下压等量 +dy 后再补压 +90.0 确保稳回顶部全俯视。
            const double to_restore = raised_ref + 90.0;
            raised_ref = 0.0;
            if (ctx_ref.should_stop()) return;
            try {
                double rem = to_restore;
                while (rem > 1e-3 && !ctx_ref.should_stop()) {
                    const double seg = std::min(130.0, rem);
                    (void)stick_ref.drag_camera(0.0, seg, 4, 0.015, false);
                    rem -= seg;
                }
                if (!ctx_ref.should_stop()) {
                    ctx_ref.clock->sleep_s(0.06);
                }
            } catch (const std::exception& ex) {
                detail::emit_warn(ctx_ref, std::string("扫海退出恢复俯角异常: ") + ex.what());
            } catch (...) {
                detail::emit_warn(ctx_ref, "扫海退出恢复俯角发生未知异常");
            }
        }

        ~ScanExitGuard() noexcept {
            if (out_yaw_ptr != nullptr) {
                *out_yaw_ptr = yaw_ref;
            }
            restore_pitch_now();
            stick_ref.release_move();
        }
    } exit_guard{ctx, stick, raised_dy_total, net_yaw_dx, out_net_yaw_dx};

    constexpr double kStepDx = 220.0;
    const double step_dx_used = kStepDx;
    // 统一消费在线标定或 DPI 补偿默认水平转镜灵敏度（720P@240dpi 0.215°/px -> 10 步满一圈 360°，
    // 1080P@280dpi 0.264°/px -> 9 步满一圈；220px 单段不触发分段停顿），消除旧 0.112°/px 硬编码导致的双倍空转。
    const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
    const int total_steps = std::clamp(
        static_cast<int>(std::ceil(360.0 / (step_dx_used * eff_dpp))) + 2, 9, 18);
    const double scan_sign =
        (std::abs(force_scan_sign) > 1e-6)
            ? ((force_scan_sign > 0.0) ? 1.0 : -1.0)
            : ((out_side == OceanSide::Left) ? -1.0 : 1.0);

    struct PitchStage {
        double raise_dy = 0.0;
        double exclude_top = 0.0;
    };
    std::vector<PitchStage> stage_specs;
    double immediate_min = 0.05;
    constexpr double kSliverMin = 0.015;
    if (raised) {
        // 先抬到平视（180px）转一圈；仍看不到再抬 90px（总计 -270px，绝不仰天看星空）。
        // 常规主扫描维持 0.30/0.38 顶部天空过滤红线，顶部 y∈[0%,43%] 地平线远海统一交由带暖沙滩结构校验的
        // evaluate_horizon_coast_candidate 接管，兼顾纯蓝天 0 误报与草地望海精准锁定。
        stage_specs = {{180.0, 0.30}, {90.0, 0.38}};
        immediate_min = 0.08;
    } else {
        stage_specs = {{0.0, 0.0}};
        immediate_min = 0.05;
    }

    bool found = false;
    bool locked_early = false;
    bool locked_via_horizon = false;
    bool locked_via_open_beach = false;
    int horizontal_steps_done = 0;
    double best_ratio = 0.0;
    double locked_raw_ratio = 0.0;
    double locked_horizon_cx = 0.5;
    Image locked_ext_mask;
    Image locked_raw_mask;

    auto eval_scan_ratio = [&](const ImageView& fv, const ImageView& ext_v, double exclude_top,
                               const CoastalSceneSegment& sc_ref) -> double {
        return raised ? compute_raised_ocean_scan_ratio(fv, ext_v, exclude_top, sc_ref)
                      : compute_ocean_scan_ratio(fv, ext_v, exclude_top, false);
    };

    bool logged_startup_land_conflict = false;
    auto rejects_as_startup_land = [&](const ImageView& frame, const CoastalSceneSegment& scene) {
        if (!startup_land_veto || !startup_onnx_coast_conflicts_with_land(frame, scene, ctx.mapper)) {
            return false;
        }
        if (!logged_startup_land_conflict) {
            detail::emit_info(ctx, "开局扫海：模型海面与同帧草地证据冲突，继续寻找海岸");
            logged_startup_land_conflict = true;
        }
        return true;
    };

    for (std::size_t stage_idx = 0; stage_idx < stage_specs.size(); ++stage_idx) {
        const auto& stage = stage_specs[stage_idx];
        const bool is_last_stage = (stage_idx + 1u == stage_specs.size());
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
        if (max_sweep_s > 0.0 && (ctx.clock->now_s() - scan_start_t) >= max_sweep_s) {
            break;
        }
        double stage_best_horizon_score = 0.0;
        int stage_best_horizon_step = 0;
        double stage_best_horizon_cx = 0.5;
        double stage_best_beach_cols = 0.0;
        int stage_best_beach_step = 0;
        double stage_best_beach_cx = 0.5;

        if (stage.raise_dy > 1e-3) {
            double rem = stage.raise_dy;
            while (rem > 1e-3 && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                const double seg = std::min(120.0, rem);
                (void)stick.drag_camera(0.0, -seg, 4, 0.015, false);
                raised_dy_total += seg;
                rem -= seg;
            }
            if (ctx.should_stop() || ctx.clock->now_s() >= deadline) return false;
            ctx.clock->sleep_s(0.06);
        }
        if (stage.raise_dy > 0.0 || (!raised && !require_turn)) {
            auto pre = ctx.frames->capture();
            if (!pre.ok() || pre.value.empty()) {
                if (stage.raise_dy > 0.0) return false;
            } else {
                const ImageView pfv = pre.value.view();
                const CoastalSceneSegment psc = segment_patrol_frame(ctx, pfv, seg_ai);
                const OceanSegmentResult& poc = psc.ocean;
                const ImageView p_deep_v =
                    psc.raw_deep_mask_small.empty() ? poc.mask_small.view() : psc.raw_deep_mask_small.view();
                const bool p_strong_tidal = psc.on_tidal_flat || (psc.tidal_ratio >= 0.35);
                Image pext = extend_ocean_with_surf(pfv, poc.mask_small.view(), psc.pier_mask_small.view());
                const ImageView p_scan_v = (stage.raise_dy > 0.0 && raised && p_strong_tidal) ? p_deep_v : pext.view();
                const double pr = eval_scan_ratio(pfv, p_scan_v, stage.exclude_top, psc);
                if (!require_turn && pr >= immediate_min &&
                    (!p_strong_tidal || psc.raw_deep_ocean_ratio >= 0.08) &&
                    !rejects_as_startup_land(pfv, psc)) {
                    found = true;
                    locked_early = true;
                    best_ratio = pr;
                    locked_raw_ratio = poc.ocean_ratio;
                    locked_ext_mask = std::move(pext);
                    locked_raw_mask = poc.mask_small;
                    break;
                }
                if (stage.raise_dy > 0.0 && raised && !require_turn) {
                    const detail::HorizonCoastCandidate phc =
                        detail::evaluate_horizon_coast_candidate(pfv, psc, ctx.mapper);
                    if (phc.has_horizon_ocean && phc.supported_ocean_cols >= 0.65 && phc.score >= 0.45) {
                        found = true;
                        locked_early = true;
                        locked_via_horizon = true;
                        best_ratio = std::max(pr, phc.horizon_ocean_ratio);
                        locked_horizon_cx = phc.ocean_center_x_norm;
                        locked_raw_ratio = poc.ocean_ratio;
                        locked_ext_mask = std::move(pext);
                        locked_raw_mask = poc.mask_small;
                        break;
                    }
                }
            }
        }

        double stage_best_ratio = 0.0;
        int stage_best_step = 0;
        int steps_done = 0;
        for (int step = 1; step <= total_steps; ++step) {
            if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
                break;
            }
            if (max_sweep_s > 0.0 && (ctx.clock->now_s() - scan_start_t) >= max_sweep_s) {
                break;
            }
            if (!stick.drag_camera(scan_sign * step_dx_used, 0.0, 4, 0.015, false)) {
                break;
            }
            net_yaw_dx += scan_sign * step_dx_used;
            nav::record_cam_drag_yaw(nav, scan_sign * step_dx_used);
            steps_done = step;
            ++horizontal_steps_done;
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) {
                return false;
            }
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            const ImageView fv = cap.value.view();
            const CoastalSceneSegment sc = segment_patrol_frame(ctx, fv, seg_ai);
            const OceanSegmentResult& oc = sc.ocean;
            const ImageView step_deep_v =
                sc.raw_deep_mask_small.empty() ? oc.mask_small.view() : sc.raw_deep_mask_small.view();
            const bool step_strong_tidal = sc.on_tidal_flat || (sc.tidal_ratio >= 0.35);
            Image ext = extend_ocean_with_surf(fv, oc.mask_small.view(), sc.pier_mask_small.view());
            const ImageView step_scan_v = (raised && step_strong_tidal) ? step_deep_v : ext.view();
            double oc_r = eval_scan_ratio(fv, step_scan_v, stage.exclude_top, sc);
            const bool step_allowed = (!require_turn || horizontal_steps_done >= 3);
            if (step_allowed && oc_r >= kSliverMin && rejects_as_startup_land(fv, sc)) {
                oc_r = 0.0;
            }
            if (step_allowed && oc_r > stage_best_ratio) {
                stage_best_ratio = oc_r;
                stage_best_step = step;
                locked_raw_ratio = oc.ocean_ratio;
                locked_ext_mask = std::move(ext);
                locked_raw_mask = oc.mask_small;
            }
            if (detail::scan_ocean_hit_allowed(require_turn, horizontal_steps_done, oc_r, immediate_min) &&
                (!step_strong_tidal || sc.raw_deep_ocean_ratio >= 0.08)) {
                locked_early = true;
                best_ratio = oc_r;
                locked_raw_ratio = oc.ocean_ratio;
                found = true;
                break;
            }
            if (raised && step_allowed) {
                const detail::HorizonCoastCandidate hc =
                    detail::evaluate_horizon_coast_candidate(fv, sc, ctx.mapper);
                if (hc.has_horizon_ocean && hc.score > stage_best_horizon_score) {
                    stage_best_horizon_score = hc.score;
                    stage_best_horizon_step = step;
                    stage_best_horizon_cx = hc.ocean_center_x_norm;
                }
                if (sc.inland_grass_ratio >= 0.35 && hc.has_open_beach_band &&
                    hc.open_beach_cols > stage_best_beach_cols) {
                    stage_best_beach_cols = hc.open_beach_cols;
                    stage_best_beach_step = step;
                    stage_best_beach_cx = hc.ocean_center_x_norm;
                }
                if (hc.has_horizon_ocean && hc.supported_ocean_cols >= 0.70 && hc.score >= 0.50) {
                    locked_early = true;
                    locked_via_horizon = true;
                    best_ratio = std::max(oc_r, hc.horizon_ocean_ratio);
                    locked_horizon_cx = hc.ocean_center_x_norm;
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            break;
        }
        if (ctx.should_stop()) {
            return false;
        }
        auto rewind_to_step = [&](int target_step) -> bool {
            const int rewind_steps = compute_rewind_scan_steps(target_step, steps_done);
            for (int r = 0; r < rewind_steps && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++r) {
                if (!stick.drag_camera(-scan_sign * step_dx_used, 0.0, 4, 0.015, false)) {
                    return false;
                }
                net_yaw_dx += -scan_sign * step_dx_used;
                nav::record_cam_drag_yaw(nav, -scan_sign * step_dx_used);
                ctx.clock->sleep_s(0.05);
            }
            return !ctx.should_stop();
        };
        if (stage_best_ratio >= kSliverMin && stage_best_step > 0 && steps_done > 0 &&
            (!require_turn || horizontal_steps_done >= 3)) {
            if (!rewind_to_step(stage_best_step)) {
                return false;
            }
            best_ratio = stage_best_ratio;
            found = true;
            break;
        }
        if (raised && stage_best_horizon_score > 0.0 && stage_best_horizon_step > 0 && steps_done > 0 &&
            (!require_turn || horizontal_steps_done >= 3)) {
            if (!rewind_to_step(stage_best_horizon_step)) {
                return false;
            }
            best_ratio = std::max(stage_best_ratio, stage_best_horizon_score * 0.10);
            locked_via_horizon = true;
            locked_horizon_cx = stage_best_horizon_cx;
            found = true;
            break;
        }
        if (raised && is_last_stage && stage_best_beach_cols >= 0.42 && stage_best_beach_step > 0 &&
            steps_done > 0 && (!require_turn || horizontal_steps_done >= 3)) {
            if (!rewind_to_step(stage_best_beach_step)) {
                return false;
            }
            locked_via_open_beach = true;
            locked_horizon_cx = stage_best_beach_cx;
            found = true;
            break;
        }
    }

    if (!found || ctx.should_stop()) {
        return false;
    }

    auto lock_side_from_masks = [&](const ImageView& ext_v, const ImageView& raw_v) {
        const OceanSide det_ext = detect_ocean_side(ext_v);
        if (det_ext != OceanSide::None) {
            out_side = det_ext;
            return;
        }
        const OceanSide det_raw = detect_ocean_side(raw_v);
        if (det_raw != OceanSide::None) {
            out_side = det_raw;
            return;
        }
        if (out_side == OceanSide::None) {
            out_side = (scan_sign > 0.0) ? OceanSide::Left : OceanSide::Right;
        }
    };

    if (raised) {
        // 地平线远海/宽沙滩方向若重心偏离中线（例如正前方有果树遮挡，海滩在偏左/偏右），压回俯视前轻拨居中避树。
        if ((locked_via_horizon || locked_via_open_beach) && std::abs(locked_horizon_cx - 0.5) >= 0.14 &&
            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            const double center_dx = std::clamp((locked_horizon_cx - 0.5) * 320.0, -90.0, 90.0);
            if (stick.drag_camera(center_dx, 0.0, 3, 0.014, false)) {
                net_yaw_dx += center_dx;
                nav::record_cam_drag_yaw(nav, center_dx);
            }
            ctx.clock->sleep_s(0.05);
        }
        // 平视锁定远海后先压回俯视，再守卫直行走出草地/浅沙滩贴近真深海并锁侧向；
        // 直行早停与到位校验严格采用纯深海 raw_deep_ocean_ratio（禁用白浪/浅滩补洞假锁），
        // 避免站在浅滩原地 0.1s 假成功并跳过后续地图返海。
        exit_guard.restore_pitch_now();
        if (ctx.should_stop()) {
            return false;
        }
        if (locked_via_horizon || locked_via_open_beach) {
            // 草地纵深锁定远海/大片沙滩后需要穿越草地与宽沙滩，分段直行（总上限 12s，带码头防踩与遇树绕避），
            // 仅在持续看到向海进展（草地下降或进入宽沙滩）时续走，避免无进展盲冲或撞树立刻掉头。
            const double horizon_walk_cap = (max_sweep_s > 0.0) ? 2.4 : 12.0;
            const double total_lim = std::min(horizon_walk_cap, std::max(0.0, deadline - ctx.clock->now_s()));
            const double walk_deadline = ctx.clock->now_s() + total_lim;
            double prev_grass = 1.0;
            if (auto pre_w = ctx.frames->capture(); pre_w.ok() && !pre_w.value.empty()) {
                prev_grass = segment_patrol_frame(ctx, pre_w.value.view(), seg_ai).inland_grass_ratio;
            }
            int tree_dodges = 0;
            double dodge_side_sign = (locked_horizon_cx < 0.5) ? -1.0 : 1.0;
            for (int seg_idx = 0; seg_idx < 3 && !ctx.should_stop(); ++seg_idx) {
                const double rem = std::max(0.0, walk_deadline - ctx.clock->now_s());
                if (rem <= 0.10) break;
                const double seg_lim = std::min(4.2, rem);
                const auto wr = walk_coastal_guarded(
                    ctx, stick, nav, -VirtualJoystick::kPi * 0.5, seg_lim,
                    OceanSide::None, desired_offset_px,
                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai, /*require_deep_ocean_stop=*/true);
                if (wr == GuardWalkStatus::Stopped) {
                    return false;
                }
                if (wr == GuardWalkStatus::Ocean) {
                    break;
                }
                if (wr == GuardWalkStatus::Pier) {
                    // 返海直行边缘碰见木码头禁区：小幅横移避开码头但不踩上甲板，立刻复检海面。
                    const double avoid_ang = (dodge_side_sign < 0.0) ? VirtualJoystick::kPi : 0.0;
                    const double avoid_rem = std::min(0.40, std::max(0.0, walk_deadline - ctx.clock->now_s()));
                    if (avoid_rem > 0.05) {
                        (void)walk_coastal_guarded(ctx, stick, nav, avoid_ang, avoid_rem,
                                                   OceanSide::None, desired_offset_px,
                                                   true, true, false, false, 0.075, 0.10, 3, nullptr,
                                                   /*stop_on_pier=*/true, seg_ai, true, 0.72);
                    }
                    break;
                }
                if (wr == GuardWalkStatus::Stalled && tree_dodges < 2 && !ctx.should_stop()) {
                    ++tree_dodges;
                    const double dodge_ang = (dodge_side_sign < 0.0) ? VirtualJoystick::kPi : 0.0;
                    dodge_side_sign = -dodge_side_sign;
                    const double dodge_rem = std::min(0.45, std::max(0.0, walk_deadline - ctx.clock->now_s()));
                    if (dodge_rem > 0.05) {
                        (void)walk_coastal_guarded(ctx, stick, nav, dodge_ang, dodge_rem,
                                                   OceanSide::None, desired_offset_px,
                                                   true, true, false, false, 0.075, 0.10, 3, nullptr,
                                                   /*stop_on_pier=*/true, seg_ai, true, 0.75);
                    }
                    if (!ctx.should_stop()) {
                        (void)stick.tap_slot("jump_button", 0.04, /*resume_move=*/false);
                    }
                    continue;
                }
                auto chk = ctx.frames->capture();
                if (!chk.ok() || chk.value.empty()) {
                    return false;
                }
                const CoastalSceneSegment chk_sc = segment_patrol_frame(ctx, chk.value.view(), seg_ai);
                if (chk_sc.raw_deep_ocean_ratio >= deep_confirm_min ||
                    chk_sc.ocean.ocean_ratio >= std::max(deep_confirm_min, 0.035)) {
                    break;
                }
                const bool on_sand_now = (chk_sc.beach_sand_ratio >= 0.35 && chk_sc.inland_grass_ratio < 0.35);
                const bool grass_dropped = (chk_sc.inland_grass_ratio + 0.08 <= prev_grass);
                prev_grass = std::min(prev_grass, chk_sc.inland_grass_ratio);
                if (!on_sand_now && !grass_dropped) {
                    break;
                }
            }
        } else {
            const double plain_walk_cap = (max_sweep_s > 0.0) ? 2.2 : 3.0;
            const double walk_lim = std::min(plain_walk_cap, std::max(0.0, deadline - ctx.clock->now_s()));
            bool abort_on_inland = true;
            if (auto pre_p = ctx.frames->capture(); pre_p.ok() && !pre_p.value.empty()) {
                const CoastalSceneSegment pre_psc = segment_patrol_frame(ctx, pre_p.value.view(), seg_ai);
                if (pre_psc.inland_grass_ratio >= 0.22 || pre_psc.inland_snow_ratio >= 0.22) {
                    abort_on_inland = false;
                }
            }
            if ((!require_turn || horizontal_steps_done > 0) && walk_lim > 0.05) {
                const auto wr = walk_coastal_guarded(
                    ctx, stick, nav, -VirtualJoystick::kPi * 0.5, walk_lim,
                    OceanSide::None, desired_offset_px,
                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                    /*require_deep_ocean_stop=*/true, 1.0, /*stop_on_inland_terrain=*/abort_on_inland);
                if (wr == GuardWalkStatus::Stopped) {
                    return false;
                }
            }
        }
        auto post = ctx.frames->capture();
        if (!post.ok() || post.value.empty()) {
            return false;
        }
        const ImageView pfv = post.value.view();
        const CoastalSceneSegment post_sc = segment_patrol_frame(ctx, pfv, seg_ai);
        const OceanSegmentResult& post_oc = post_sc.ocean;
        const ImageView deep_v =
            post_sc.raw_deep_mask_small.empty() ? post_oc.mask_small.view() : post_sc.raw_deep_mask_small.view();
        const Image post_ext = extend_ocean_with_surf(pfv, deep_v, post_sc.pier_mask_small.view());
        const Image deep_hud =
            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(deep_v, ctx.mapper);
        const Image ext_hud =
            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(post_ext.view(), ctx.mapper);
        const bool allow_seg_boost = (best_ratio >= 0.06 || locked_via_horizon || locked_via_open_beach);
        const ScanLockOceanValidity lock_val = evaluate_scan_lock_ocean_validity(
            deep_hud.view(), ext_hud.view(),
            post_sc.raw_deep_ocean_ratio, post_sc.ocean.ocean_ratio,
            post_sc.on_tidal_flat, post_sc.tidal_ratio,
            post_sc.beach_sand_ratio, post_sc.inland_grass_ratio, post_sc.inland_snow_ratio,
            deep_confirm_min, allow_seg_boost);
        if (!lock_val.valid || rejects_as_startup_land(pfv, post_sc)) {
            return false;
        }
        if (lock_val.confirmed_side != OceanSide::None) {
            out_side = lock_val.confirmed_side;
        } else {
            lock_side_from_masks(ext_hud.view(), deep_hud.view());
        }
        return true;
    }

    // 俯视模式下必须同时见到真实深海占比 (>=0.05) 才免走直接锁定，防止浅滩边角薄浪假锁导致反复原地空转。
    if (locked_early && best_ratio >= 0.14 && locked_raw_ratio >= 0.05) {
        lock_side_from_masks(locked_ext_mask.view(), locked_raw_mask.view());
        return true;
    }

    const double approach_s = std::min(locked_early ? 2.4 : 3.0, std::max(0.0, deadline - ctx.clock->now_s()));
    if (approach_s > 0.05) {
        bool abort_on_inland = true;
        if (auto pre_a = ctx.frames->capture(); pre_a.ok() && !pre_a.value.empty()) {
            const CoastalSceneSegment pre_asc = segment_patrol_frame(ctx, pre_a.value.view(), seg_ai);
            if (pre_asc.inland_grass_ratio >= 0.22 || pre_asc.inland_snow_ratio >= 0.22) {
                abort_on_inland = false;
            }
        }
        const auto wr = walk_coastal_guarded(
            ctx, stick, nav, -VirtualJoystick::kPi * 0.5, approach_s,
            OceanSide::None, desired_offset_px,
            /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
            /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
            0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
            /*require_deep_ocean_stop=*/false, 1.0, /*stop_on_inland_terrain=*/abort_on_inland);
        if (wr == GuardWalkStatus::Stopped) {
            return false;
        }
    }
    if (auto post = ctx.frames->capture(); post.ok() && !post.value.empty()) {
        const ImageView pfv = post.value.view();
        const CoastalSceneSegment post_sc = segment_patrol_frame(ctx, pfv, seg_ai);
        const OceanSegmentResult& post_oc = post_sc.ocean;
        const Image post_ext = extend_ocean_with_surf(pfv, post_oc.mask_small.view(), post_sc.pier_mask_small.view());
        const double post_r = compute_ocean_scan_ratio(pfv, post_ext.view(), 0.0, false);
        if ((post_oc.ocean_ratio >= 0.035 || (post_oc.ocean_ratio >= 0.02 && post_r >= 0.08)) &&
            !rejects_as_startup_land(pfv, post_sc)) {
            lock_side_from_masks(post_ext.view(), post_oc.mask_small.view());
            return true;
        }
    }
    // 俯视前走后仍未见真实深海，返回 false 交由外层立刻切至「平视 360° 扫海」脱困，禁止假锁死循环。
    return false;
}

// 斜前绕木码头状态机：
// - 阶段 0（下坡脱困）：若进入时脚下（含 y=396..540 脚底中线区）已踩上木坡道（initial_near_feet_px >= 12000），
//   先沿「后+内陆」斜退下坡至脚前 < 4000 且脚底中线 < 2500 再绕行。
// - 阶段 1（绕障）：严禁因距离近而停前；侧隙 < 70px（或内陆偏行中 < 79px）走「前+内陆」斜向预留伞边安全裕量，
//   仅在真实移动（mot >= 1.35）且内陆侧行时按 dt * (0.7 if forward else 1.0) 累计 inland_moved_s；
//   仅当仍在内陆侧行、inland_moved_s >= max_blind_inland_s 且 ocean_ratio < 0.03 时中止并带 stop_on_pier 斜退归岸。
// - 阶段 2（归岸移交）：只要 is_pier_in_side_front(p_st) 为真强制纯直行禁止过早切海；一旦清离脚侧前方立即斜前向海贴岸，
//   码头退出视野或甩至屏底后方（top_y >= 380）时即叠加 extend_ocean_with_surf，满足交回条件即返回主巡海；
//   已过桥后严禁倒车（back_seaward_angle）退回刚绕过的木码头坡道口。
// R77：直接从纯深海二值掩膜（raw_deep_mask_small）提取靠近角色一侧的实时深海分界线切向角（度）。
// 返回值 > 0 表示深海线在前方往右弯（镜头需右转），< 0 表示往左弯（镜头需左转）；彻底脱离白浪/浅水干扰。

} // namespace petit::patrol_internal
