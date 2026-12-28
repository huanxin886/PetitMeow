#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/json_lite.hpp"

namespace petit::patrol_internal {

bool bypass_pier_obstacle(TaskContext& ctx,
                          VirtualJoystick& stick,
                          nav::NavSession& nav,
                          OceanSide side,
                          double desired_offset_px,
                          double deadline,
                          int initial_near_feet_px,
                          const CoastalSegmenterAI* seg_ai,
                          bool continuous_sprint_active,
                          bool* out_hit_inland_boundary,
                          RuntimeShotThrottle* shot_throttle,
                          const PierBypassTuningConfig* tuning_opt) {
    const PierBypassTuningConfig tuning = (tuning_opt != nullptr) ? *tuning_opt : PierBypassTuningConfig{};
    if (out_hit_inland_boundary != nullptr) {
        *out_hit_inland_boundary = false;
    }
    if (side == OceanSide::None || ctx.should_stop() || ctx.clock->now_s() >= deadline) {
        return false;
    }
    // 运行期过桥/绕码头观测点（纯日志发射，受节流窗限频，绝不阻塞或改变绕行控制律）。
    const char* pier_side_tag = (side == OceanSide::Left) ? "left"
                              : ((side == OceanSide::Right) ? "right" : "none");
    (void)emit_pier_bypass_shot(ctx, "bypass_enter", pier_side_tag, initial_near_feet_px, shot_throttle);

    struct StickReleaseGuard {
        VirtualJoystick& stick_ref;
        ~StickReleaseGuard() noexcept { stick_ref.release_move(); }
    } exit_guard{stick};

    if (continuous_sprint_active && !ctx.should_stop()) {
        // 进入木码头绕行前先松杆并等待足够帧间间隔以可靠退出疾跑态，防止高移速斜推冲穿沙滩走廊。
        stick.release_move(TouchReleaseReason::Interact);
        stick.set_sprinting_state(false);
        ctx.clock->sleep_s(0.12);
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    }

    const double fwd_angle = -VirtualJoystick::kPi * 0.5;
    const double fwd_inland_angle = (side == OceanSide::Left)
                                        ? (-VirtualJoystick::kPi * 0.25)
                                        : (-VirtualJoystick::kPi * 0.75);
    const double fwd_seaward_angle = (side == OceanSide::Left)
                                         ? (-VirtualJoystick::kPi * 0.75)
                                         : (-VirtualJoystick::kPi * 0.25);
    const double back_inland_angle = (side == OceanSide::Left)
                                         ? (VirtualJoystick::kPi * 0.25)
                                         : (VirtualJoystick::kPi * 0.75);
    const double back_seaward_angle = (side == OceanSide::Left)
                                          ? (VirtualJoystick::kPi * 0.75)
                                          : (VirtualJoystick::kPi * 0.25);

    constexpr double kA11yStepS = 0.14;
    constexpr double kMultiHoldS = 0.13;
    const double inland_cam_sign = (side == OceanSide::Left) ? 1.0 : -1.0;
    double cam_bias_dx = 0.0;

    // 多指模式下持续推杆不抬指 + 并发轻柔微调镜头朝向绕行方向；单指模式降级短步滑动。
    auto advance_bypass_step = [&](double move_angle, double desired_cam_delta, double move_mag = 1.0) {
        const double mag = std::clamp(move_mag, 0.35, 1.0);
        if (stick.is_multitouch()) {
            (void)stick.push(move_angle, mag);
            double slept_s = 0.0;
            if (std::abs(desired_cam_delta) >= 1.0) {
                const double next_bias = std::clamp(cam_bias_dx + desired_cam_delta, -55.0, 55.0);
                const double actual_dx = next_bias - cam_bias_dx;
                if (std::abs(actual_dx) >= 2.0) {
                    const double ct0 = ctx.clock->now_s();
                    (void)stick.drag_camera(actual_dx, 0.0, 3, 0.010, /*resume_move=*/true);
                    nav::record_cam_drag_yaw(nav, actual_dx);
                    cam_bias_dx = next_bias;
                    slept_s = std::max(0.0, ctx.clock->now_s() - ct0);
                }
            }
            const double rem = std::max(0.02, kMultiHoldS - slept_s);
            if (!ctx.should_stop()) {
                ctx.clock->sleep_s(rem);
            }
            nav::record_kinematic_step(nav, move_angle, mag, kMultiHoldS);
        } else {
            (void)stick.step_move(move_angle, mag, kA11yStepS, /*release_after=*/false);
            nav::record_kinematic_step(nav, move_angle, mag, kA11yStepS);
        }
    };

    // 阶段 0：已踩上木码头坡道/甲板时先斜退下坡直至脚底离开码头，防止在侧沿台阶处卡死。
    if (initial_near_feet_px >= 12000) {
        detail::emit_info(ctx, "检测到已踩上木码头坡道（脚下像素 " +
                                   std::to_string(initial_near_feet_px / 1000) +
                                   "k），先斜退下坡再沿内陆走廊绕行……");
        const double back_deadline = std::min(deadline, ctx.clock->now_s() + 1.4);
        int back_stalls = 0;
        Image prev_b;
        while (!ctx.should_stop() && ctx.clock->now_s() < back_deadline) {
            advance_bypass_step(back_inland_angle, 0.0);
            // 码头甲板到沙滩是台阶落差，超过行走能登上的高度，只会沿墙滑动。
            // 实测从出生点脱困光靠斜退+沿内陆走廊要 4 分钟；边推边跳能直接上岸。
            (void)stick.tap_slot("jump_button", 0.04);
            auto cap_b = ctx.frames->capture();
            if (!cap_b.ok() || cap_b.value.empty()) {
                return false;
            }
            const ImageView bv = cap_b.value.view();
            CoastalSceneSegment sc_b = segment_patrol_frame(ctx, bv, seg_ai);
            filter_pier_mask_by_texture(bv, sc_b, tuning);
            const PierObstacleState pst_b = analyze_pier_obstacle(sc_b.pier_mask_small.view());
            if (pst_b.near_feet_px < 4000 && pst_b.under_feet_px < 2500) {
                break;
            }
            if (!prev_b.empty()) {
                if (symmetric_bypass_scene_motion(prev_b.view(), bv, side, sc_b.ocean.mask_small.view()) < 1.1) {
                    if (++back_stalls >= 3) {
                        break;
                    }
                } else {
                    back_stalls = 0;
                }
            }
            prev_b = std::move(cap_b.value);
        }
        if (!stick.is_multitouch()) {
            stick.release_move();
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    } else if (initial_near_feet_px >= 2500) {
        const double graze_s = std::min(0.28, std::max(0.0, deadline - ctx.clock->now_s()));
        if (graze_s > 0.05) {
            (void)stick.step_move(back_inland_angle, 1.0, graze_s, /*release_after=*/!stick.is_multitouch());
            nav::record_kinematic_step(nav, back_inland_angle, 1.0, graze_s);
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    }

    // R58/R60：常规小码头与宽大码头 Phase 1 预算由热更新 PierBypassTuningConfig 控制。
    const double phase1_start = ctx.clock->now_s();
    double phase1_deadline = std::min(deadline, phase1_start + tuning.phase1_deadline_s);

    bool shifting_inland = false;
    bool prev_shifting_inland = false;
    bool prev_moving_forward = true;
    bool seen_pier_beside = false;
    bool saw_wide_pier = (initial_near_feet_px >= 12000);
    bool saw_giant_dock = (initial_near_feet_px >= 18000);
    double forward_s = 0.0;
    double inland_moved_s = 0.0;
    int stall_cnt = 0;
    double phase1_no_motion_s = 0.0;
    bool phase1_stall_reseated = false;
    int phase1_idle_joy_streak = 0;
    int phase1_idle_joy_reseats = 0;
    ShoreFeatures phase1_anchor_feat{};
    double phase1_anchor_t = -1.0;
    bool cleared_pier = false;
    int clear_pier_streak = 0;
    int phase1_step_count = 0;
    int pure_inland_stall_escape_steps = 0;
    int inland_wall_streak = 0;
    Image prev_f;
    Image handoff_seed_frame;
    std::optional<CoastalSceneSegment> handoff_seed_scene;
    double prev_t = ctx.clock->now_s();
    double last_move_angle = fwd_angle;
    double last_step_mag = 1.0;

    auto abort_backoff = [&](bool hit_inland_boundary, const char* reason_tag = "",
                             double diag_max_blind = 0.0, double diag_oc = -1.0,
                             int diag_pier_px = -1, double diag_grass = -1.0) -> bool {
        if (hit_inland_boundary && out_hit_inland_boundary != nullptr) {
            *out_hit_inland_boundary = true;
        }
        stick.release_move();
        std::string diag;
        if (reason_tag != nullptr && reason_tag[0] != '\0') {
            diag = std::string(" [reason=") + reason_tag +
                   " inl=" + std::to_string(static_cast<int>(inland_moved_s * 10) / 10.0).substr(0, 4) +
                   "/" + std::to_string(static_cast<int>(diag_max_blind * 10) / 10.0).substr(0, 4) +
                   "s oc=" + std::to_string(static_cast<int>(std::lround(std::max(0.0, diag_oc) * 100.0))) +
                   "% pier=" + std::to_string(std::max(0, diag_pier_px) / 1000) +
                   "k grass=" + std::to_string(static_cast<int>(std::lround(std::max(0.0, diag_grass) * 100.0))) +
                   "% stall=" + std::to_string(stall_cnt) +
                   " no_mot=" + std::to_string(static_cast<int>(phase1_no_motion_s * 10) / 10.0).substr(0, 4) +
                   "s giant=" + std::to_string(saw_giant_dock ? 1 : 0) + "]";
        }
        detail::emit_warn(ctx, std::string(hit_inland_boundary
                                               ? "木码头绕行触及内陆草地/雪地边界立即早停，执行带码头保护的斜退归岸……"
                                               : "木码头绕行深入内陆或受阻中止，执行带码头保护的斜退归岸……") +
                                   diag);
        const double ret_dur = std::min(std::clamp(inland_moved_s * 1.15 + 0.30, 0.55, 2.4),
                                        std::max(0.0, deadline - ctx.clock->now_s()));
        if (ret_dur > 0.05 && !ctx.should_stop()) {
            (void)walk_coastal_guarded(ctx, stick, nav, back_seaward_angle, ret_dur, side, desired_offset_px,
                                       /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                       /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                                       /*min_ocean_ratio=*/0.075, /*step_s=*/0.12,
                                       /*stall_confirm_ticks=*/3, /*out_elapsed_s=*/nullptr,
                                       /*stop_on_pier=*/true, seg_ai);
        }
        return false;
    };

    const double base_blind_inland_s = (initial_near_feet_px >= 12000) ? 4.2 : 2.4;

    while (!ctx.should_stop() && ctx.clock->now_s() < phase1_deadline) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        const double dt = std::clamp(now_t - prev_t, 0.0, 0.5);

        CoastalSceneSegment sc = segment_patrol_frame(ctx, fv, seg_ai);
        // R80：已确认进入真实木码头绕行后，不再用严格纹理梯度过滤挖空平滑木斜坡，避免单帧闪丢导致假报清桥。
        const OceanSegmentResult& oc = sc.ocean;
        const PierObstacleState p_st = analyze_pier_obstacle(sc.pier_mask_small.view());

        if (!prev_f.empty()) {
            // 1) 绕码头阶段实时视觉空圈检测：若推杆已发但左摇杆仍呈空心圆盘，2 拍即抬镜头指并重按左摇杆自愈。
            if (ctx.mapper != nullptr && stick.is_multitouch() && stick.is_move_held() &&
                VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center())) {
                if (++phase1_idle_joy_streak >= 2) {
                    phase1_idle_joy_streak = 0;
                    if (phase1_idle_joy_reseats < 2) {
                        detail::emit_warn(ctx, "木码头绕行期间检出左摇杆空圈未推起，立即重按左摇杆自愈……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        (void)stick.reseat(last_move_angle, last_step_mag, 0.06);
                        ++phase1_idle_joy_reseats;
                        prev_f = {};
                        prev_t = ctx.clock->now_s();
                        continue;
                    }
                    return abort_backoff(/*hit_inland_boundary=*/false);
                }
            } else {
                phase1_idle_joy_streak = 0;
            }

            const Image surf_mot = (oc.ocean_ratio >= 0.02)
                                       ? extend_ocean_with_surf(fv, oc.mask_small.view(), sc.pier_mask_small.view())
                                       : Image{};
            const ImageView mot_water_v = surf_mot.empty() ? oc.mask_small.view() : surf_mot.view();
            const double mot = symmetric_bypass_scene_motion(prev_f.view(), fv, side, mot_water_v);
            if (prev_moving_forward && mot >= 1.25) {
                forward_s += dt;
            }
            if (prev_shifting_inland && mot >= 1.35) {
                inland_moved_s += dt * (prev_moving_forward ? 0.7 : 1.0);
            }
            if (mot < 1.25) {
                ++stall_cnt;
                phase1_no_motion_s += dt;
            } else {
                stall_cnt = 0;
                phase1_no_motion_s = std::max(0.0, phase1_no_motion_s - dt * 0.5);
            }

            // 2) 绕桥期间 4-DOF 静态地标驻留锚点复核：即使浪花拉高帧差，只要 >=2.0s 内地标位移 <=28px 立即识别卡滞。
            if (phase1_anchor_t < 0.0) {
                phase1_anchor_feat = extract_shore_features(fv, mot_water_v);
                phase1_anchor_t = now_t;
            } else if ((now_t - phase1_anchor_t) >= 2.0) {
                ShoreFeatures cur_feat = extract_shore_features(fv, mot_water_v);
                const ShoreMatchResult sm = match_shore_progress(phase1_anchor_feat, cur_feat);
                if (sm.matched && std::hypot(sm.dx_1280, sm.dy_1280) <= 28.0) {
                    phase1_no_motion_s = std::max(phase1_no_motion_s, now_t - phase1_anchor_t);
                    stall_cnt = std::max(stall_cnt, 6);
                } else if (sm.matched && std::hypot(sm.dx_1280, sm.dy_1280) >= 48.0) {
                    phase1_anchor_feat = std::move(cur_feat);
                    phase1_anchor_t = now_t;
                    phase1_no_motion_s = 0.0;
                    phase1_stall_reseated = false;
                } else if ((now_t - phase1_anchor_t) >= 3.2) {
                    phase1_anchor_feat = std::move(cur_feat);
                    phase1_anchor_t = now_t;
                }
            }
        }

        if (p_st.total_px >= 3500) {
            if (p_st.total_px >= 18000 || p_st.ahead_px >= 18000 || p_st.near_feet_px >= 10000) {
                saw_wide_pier = true;
                phase1_deadline = std::min(deadline, std::max(phase1_deadline, phase1_start + tuning.phase1_wide_deadline_s));
            }
            if (p_st.total_px >= 55000 || p_st.ahead_px >= 55000) {
                saw_giant_dock = true;
            }
            if (p_st.pier_bottom_y_720.value_or(0.0) >= 290.0) {
                seen_pier_beside = true;
            }
        }

        // 提前评估清桥状态：若码头已彻底清零（<1500px）且已越过码头，即使此时弯道擦及深草边也应直接转入 Phase 2 向海归岸，
        // 禁止在已绕过大码头后因先触发 deep_inland_wall 而作废本次绕行并 180° 掉头撞回码头。
        const PierPhase1MoveDecision p1 = evaluate_pier_phase1_step(
            side, p_st, shifting_inland, seen_pier_beside, forward_s, stall_cnt);
        const bool truly_clear_of_pier = is_pier_phase1_truly_clear(
            p1, p_st, tuning.phase1_clear_side_max_px, tuning.phase1_clear_total_max_px);
        const bool moved_past_pier = has_pier_phase1_moved_past(
            saw_wide_pier, forward_s, inland_moved_s, phase1_step_count,
            p_st.total_px, p1.pier_visibly_behind);

        // R56/R60/r117：实时草地/雪地内陆边界守护。
        // 深度内陆 (>=40%) 立即早停；仅擦边 (<40%) 时禁止继续向内陆偏移，改沿沙滩-草地交界线纯前推绕过木码头，
        // 连续 4 拍受阻或草/雪 >=32% 才安全早停，避免绕桥刚擦草边就 180° 掉头折返。
        const bool deep_inland_wall =
            (sc.inland_grass_ratio >= 0.40 || sc.inland_snow_ratio >= 0.40);
        const bool hard_inland_wall =
            (sc.inland_grass_ratio >= tuning.inland_grass_abort || sc.inland_snow_ratio >= tuning.inland_snow_abort) ||
            (sc.beach_sand_ratio < tuning.inland_sand_floor && !sc.on_tidal_flat &&
             (sc.inland_grass_ratio >= tuning.inland_low_sand_grass_abort ||
              sc.inland_snow_ratio >= tuning.inland_low_sand_snow_abort));
        const bool terrain_edge_hit =
            hard_inland_wall ||
            ((prev_shifting_inland || oc.ocean_ratio < 0.04) &&
             detail::should_abort_inland_bypass_for_terrain(fv, sc, oc.ocean_ratio, /*blind_bridge_mode=*/true));
        bool hug_grass_edge = false;
        if (deep_inland_wall) {
            if (truly_clear_of_pier && moved_past_pier && p_st.total_px < 1500) {
                cleared_pier = true;
                handoff_seed_frame = std::move(cap.value);
                handoff_seed_scene = std::move(sc);
                break;
            }
            return abort_backoff(/*hit_inland_boundary=*/true, "deep_inland", 0.0, oc.ocean_ratio, p_st.total_px, sc.inland_grass_ratio);
        }
        if (terrain_edge_hit) {
            ++inland_wall_streak;
            hug_grass_edge = true;
            if (inland_wall_streak >= 4 &&
                (stall_cnt >= 2 || phase1_no_motion_s >= 1.0 ||
                 sc.inland_grass_ratio >= 0.32 || sc.inland_snow_ratio >= 0.32)) {
                return abort_backoff(/*hit_inland_boundary=*/true, "terrain_edge", 0.0, oc.ocean_ratio, p_st.total_px, sc.inland_grass_ratio);
            }
        } else {
            inland_wall_streak = 0;
        }

        // R58/R60/Wave 11：分层盲区陆移预算——小码头保持严控，宽大码头消除清桥尾部断崖跌落，超大型大码头（>=55k）放宽至 8.0s 一次过桥。
        const double max_blind_inland_s = compute_pier_phase1_max_blind_inland_s(
            saw_wide_pier, saw_giant_dock, base_blind_inland_s, tuning.phase1_wide_blind_s,
            p_st.total_px, sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio);

        // 绕桥原地停滞自愈：先重按左摇杆并尝试沿后内陆斜退脱离斜坡夹角（R74：斜坡向内陆深探时延长斜退滑出，不立刻正横顶回侧壁）。
        if ((stall_cnt >= 4 || phase1_no_motion_s >= 1.2) && !phase1_stall_reseated && stick.is_multitouch()) {
            const double cur_clr =
                (side == OceanSide::Left && p_st.pier_right_x_720.has_value())
                    ? (640.0 - *p_st.pier_right_x_720)
                    : ((side == OceanSide::Right && p_st.pier_left_x_720.has_value())
                           ? (*p_st.pier_left_x_720 - 640.0)
                           : 999.0);
            const bool deep_ramp_pocket = (cur_clr <= -120.0);
            detail::emit_warn(ctx, deep_ramp_pocket
                                       ? "木码头绕行停滞且斜坡深探内陆（V形夹角），重按左摇杆并沿后内陆斜退滑出斜坡尖端……"
                                       : "木码头绕行停滞（1.2s 无有效位移），先原位重按左摇杆并后内陆侧移绕开近岸障碍……");
            stick.release_camera(TouchReleaseReason::Interact);
            (void)stick.reseat(last_move_angle, last_step_mag, 0.06);
            if ((saw_wide_pier || p_st.total_px >= 12000) && (phase1_no_motion_s >= 1.2 || stall_cnt >= 4)) {
                // R104：严禁绕桥停滞自愈把角色推入草地/雪地（之前 blind_bridge_terrain_guard=true 放宽到 85% 导致推入 grass=44% 触发 70s 拜访复位）。
                if (sc.inland_grass_ratio >= 0.16 || sc.inland_snow_ratio >= 0.22) {
                    detail::emit_warn(ctx, "木码头绕行停滞时已邻近草/雪边界，禁止继续内陆侧移，直接安全早停归岸……");
                    if (out_hit_inland_boundary != nullptr) *out_hit_inland_boundary = true;
                    break;
                }
                double dodge_back_s = 0.0;
                const double back_dur = deep_ramp_pocket ? 0.90 : 0.55;
                const auto dodge_back_st = walk_coastal_guarded(
                    ctx, stick, nav, back_inland_angle, back_dur, side, desired_offset_px,
                    /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    /*min_ocean_ratio=*/0.0, /*step_s=*/0.10, /*stall_confirm_ticks=*/3,
                    /*out_elapsed_s=*/&dodge_back_s, /*stop_on_pier=*/false, seg_ai,
                    /*allow_pier_exit=*/false, /*move_mag=*/0.88,
                    /*stop_on_inland_terrain=*/true, /*blind_bridge_terrain_guard=*/false);
                inland_moved_s += dodge_back_s * 0.70;
                if (dodge_back_st == GuardWalkStatus::OceanLost) {
                    if (out_hit_inland_boundary != nullptr) *out_hit_inland_boundary = true;
                    break;
                }
                if (!deep_ramp_pocket && dodge_back_st != GuardWalkStatus::Stalled && !ctx.should_stop()) {
                    const double inland_angle_dodge = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                    double dodge_in_s = 0.0;
                    const auto dodge_in_st = walk_coastal_guarded(
                        ctx, stick, nav, inland_angle_dodge, 0.42, side, desired_offset_px,
                        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        /*min_ocean_ratio=*/0.0, /*step_s=*/0.10, /*stall_confirm_ticks=*/3,
                        /*out_elapsed_s=*/&dodge_in_s, /*stop_on_pier=*/false, seg_ai,
                        /*allow_pier_exit=*/false, /*move_mag=*/0.82,
                        /*stop_on_inland_terrain=*/true, /*blind_bridge_terrain_guard=*/false);
                    inland_moved_s += dodge_in_s * 0.85;
                    if (dodge_in_st == GuardWalkStatus::OceanLost) {
                        if (out_hit_inland_boundary != nullptr) *out_hit_inland_boundary = true;
                        break;
                    }
                    if (dodge_in_s >= 0.25) {
                        phase1_deadline = std::min(deadline, std::max(phase1_deadline, ctx.clock->now_s() + 3.5));
                    }
                } else if (deep_ramp_pocket && dodge_back_s >= 0.35) {
                    phase1_deadline = std::min(deadline, std::max(phase1_deadline, ctx.clock->now_s() + 3.5));
                }
            }
            phase1_stall_reseated = true;
            stall_cnt = 0;
            phase1_no_motion_s = 0.0;
            phase1_anchor_t = -1.0;
            prev_f = {};
            prev_t = ctx.clock->now_s();
            continue;
        }

        // R69b + 一次性绕桥 + Wave 12：前方/侧前/脚下彻底清桥且已有效越过码头时放行进入 Phase 2 归岸。
        if (truly_clear_of_pier && moved_past_pier) {
            ++clear_pier_streak;
            const int need_clear_streak =
                (saw_wide_pier && !(p1.pier_visibly_behind && p_st.total_px < 3500)) ? 3 : 2;
            if (clear_pier_streak >= need_clear_streak) {
                cleared_pier = true;
                handoff_seed_frame = std::move(cap.value);
                handoff_seed_scene = std::move(sc);
                break;
            }
        } else {
            clear_pier_streak = 0;
        }

        // 先校验深入内陆丢海中止，避免 ocean_ratio < 0.03 时木码头分割置空误判为已越过码头。
        if (prev_shifting_inland && inland_moved_s >= max_blind_inland_s && oc.ocean_ratio < 0.03) {
            return abort_backoff(/*hit_inland_boundary=*/false, "prev_blind_cap", max_blind_inland_s, oc.ocean_ratio, p_st.total_px, sc.inland_grass_ratio);
        }
        if (stall_cnt >= 9 || (phase1_stall_reseated && (stall_cnt >= 5 || phase1_no_motion_s >= 1.6)) ||
            phase1_no_motion_s >= 3.2) {
            return abort_backoff(/*hit_inland_boundary=*/false, "stall_cap", max_blind_inland_s, oc.ocean_ratio, p_st.total_px, sc.inland_grass_ratio);
        }

        const bool early_clear_continue_inland =
            !hug_grass_edge &&
            p1.cleared_pier && (p_st.total_px >= 2500 || p_st.near_feet_px >= 1200 || inland_moved_s < 0.35);
        shifting_inland = hug_grass_edge ? false : (p1.cleared_pier ? early_clear_continue_inland : p1.shifting_inland);
        const bool pure_inland_step =
            !hug_grass_edge &&
            !p1.cleared_pier && p1.pure_inland_step &&
            !(stall_cnt >= 2 && p_st.under_feet_px < 1500 && p_st.near_feet_px < 3000 && p1.clearance_px > -120.0);
        // R74：当纯横向推内陆遇到斜坡侧壁顶滞（clearance <= -120 且 stall>=2 / no_motion>=0.75s）时，
        // 顺着斜坡倾角改推 back_inland_angle 4~5 拍滑出 V 形夹角，直到斜坡尖端退出前方。
        if (!hug_grass_edge && pure_inland_step && p1.clearance_px <= -120.0 &&
            (stall_cnt >= 2 || phase1_no_motion_s >= 0.75) &&
            sc.inland_grass_ratio < 0.45 && sc.inland_snow_ratio < 0.20) {
            pure_inland_stall_escape_steps = std::max(pure_inland_stall_escape_steps, 5);
        } else if (hug_grass_edge || p1.clearance_px > -60.0 || sc.inland_grass_ratio >= 0.45 || sc.inland_snow_ratio >= 0.20) {
            pure_inland_stall_escape_steps = 0;
        }
        const bool use_back_inland_escape = !hug_grass_edge && (pure_inland_stall_escape_steps > 0);
        if (use_back_inland_escape) {
            --pure_inland_stall_escape_steps;
        }
        const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
        const bool moving_forward = !pure_inland_step && !use_back_inland_escape;
        const double edge_fwd_angle =
            (hug_grass_edge && p_st.ahead_px < 3500)
                ? (fwd_angle + ((side == OceanSide::Left) ? -0.16 : 0.16))
                : fwd_angle;
        const double move_angle = use_back_inland_escape
                                      ? back_inland_angle
                                      : (pure_inland_step
                                             ? inland_angle
                                             : (shifting_inland ? fwd_inland_angle : edge_fwd_angle));

        if (shifting_inland && inland_moved_s >= max_blind_inland_s && oc.ocean_ratio < 0.03) {
            return abort_backoff(/*hit_inland_boundary=*/false, "next_blind_cap", max_blind_inland_s, oc.ocean_ratio, p_st.total_px, sc.inland_grass_ratio);
        }

        // R58/R60：绕码头步幅受 PierBypassTuningConfig 热更新控制（默认 1.0）。
        const double step_mag = std::clamp(tuning.step_mag, 0.45, 1.0);

        // 参照实录过桥视频：绕木栈道/码头时仅推摇杆斜前绕过桥尖，镜头偏航保持平行于海岸线（禁止向内陆大幅扭镜导致过桥后丢海）。
        last_move_angle = move_angle;
        last_step_mag = step_mag;
        advance_bypass_step(move_angle, 0.0, step_mag);
        ++phase1_step_count;
        prev_shifting_inland = shifting_inland;
        prev_moving_forward = moving_forward;
        prev_t = now_t;
        prev_f = std::move(cap.value);
    }

    if (!cleared_pier || ctx.should_stop()) {
        if (!ctx.should_stop()) {
            detail::emit_info(ctx, "木码头 Phase 1 绕行超时未清桥（fwd=" +
                                       std::to_string(static_cast<int>(forward_s * 10) / 10.0).substr(0, 4) +
                                       "s, inl=" +
                                       std::to_string(static_cast<int>(inland_moved_s * 10) / 10.0).substr(0, 4) +
                                       "s, wide=" + std::to_string(saw_wide_pier ? 1 : 0) +
                                       ", steps=" + std::to_string(phase1_step_count) + "）");
        }
        return false;
    }

    const double phase2_start = ctx.clock->now_s();
    const double phase2_deadline = std::min(
        deadline, phase2_start + (saw_wide_pier ? tuning.phase2_wide_deadline_s : tuning.phase2_deadline_s));
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    int ret_stall = 0;
    int phase2_seaward_steps = 0;
    int phase2_idle_joy_streak = 0;
    bool phase2_idle_joy_reseated = false;
    double last_ocean_ratio = 0.0;
    double last_seg_ocean_ratio = 0.0;
    double last_raw_deep_ocean_ratio = 0.0;
    PierObstacleState last_p_st{};
    bool last_pier_sf = true;
    ShoreFeatures phase2_anchor_feat{};
    double phase2_anchor_t = -1.0;
    std::optional<double> anchor_pier_top_y;
    double anchor_eff_ocean_ratio = -1.0;
    prev_f = {};

    while (!ctx.should_stop() && ctx.clock->now_s() < phase2_deadline) {
        Image cur_frame;
        std::optional<CoastalSceneSegment> seed_sc;
        if (!handoff_seed_frame.empty()) {
            cur_frame = std::move(handoff_seed_frame);
            seed_sc = std::move(handoff_seed_scene);
            handoff_seed_scene.reset();
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            cur_frame = std::move(cap.value);
        }
        const ImageView fv = cur_frame.view();
        const double now_t = ctx.clock->now_s();
        // 复用 Phase 1 刚完成清桥校验的分割结果，免去 Phase 2 首拍对同一交接帧重复跑全图 coastal_seg。
        CoastalSceneSegment sc = seed_sc.has_value()
                                     ? std::move(*seed_sc)
                                     : segment_patrol_frame(ctx, fv, seg_ai);
        // R80：已确认进入真实木码头绕行后，不再用严格纹理梯度过滤挖空平滑木斜坡，避免单帧闪丢导致假报清桥。
        const OceanSegmentResult& oc = sc.ocean;
        const Image& pm = sc.pier_mask_small;
        const PierObstacleState p_st = analyze_pier_obstacle(pm.view());
        const bool pier_sf = is_pier_in_side_front(p_st);
        last_p_st = p_st;
        last_pier_sf = pier_sf;

        Image surf_mask;
        ImageView ret_mask_v = oc.mask_small.view();
        if (pier_phase2_allow_surf_extension(p_st, pier_sf)) {
            surf_mask = extend_ocean_with_surf(fv, oc.mask_small.view(), pm.view());
            if (!surf_mask.empty()) {
                ret_mask_v = surf_mask.view();
            }
        }
        // 绕码头归岸交回主巡海时按残余桥像素分层收紧安全余量：已清桥（<2k）仅留 +32px 立即贴回海面，
        // 仍有残余桥尾时保留 +55px 过桥余量，交回后由等高线平滑收紧，绝不把角色甩进干沙滩盲区。
        const double handoff_margin_px = (p_st.total_px < 2000) ? 32.0 : 55.0;
        const double handoff_offset_px = std::max(desired_offset_px, desired_offset_px + handoff_margin_px);
        const CoastlineAnalysis ca = analyze_coastline(ret_mask_v, side, handoff_offset_px);
        const double eff_ocean_ratio = std::max({ca.ocean_ratio, oc.ocean_ratio, sc.raw_deep_ocean_ratio});
        last_ocean_ratio = ca.ocean_ratio;
        last_seg_ocean_ratio = oc.ocean_ratio;
        last_raw_deep_ocean_ratio = sc.raw_deep_ocean_ratio;

        if (pier_phase2_should_handoff(ca, side, p_st, pier_sf,
                                       sc.raw_deep_ocean_ratio, oc.ocean_ratio, sc.beach_sand_ratio,
                                       /*allow_open_beach_handoff=*/phase2_seaward_steps >= 2)) {
            detail::emit_info(ctx, "木码头绕行完成并重新锁定海岸线，交回巡海");
            return true;
        }

        if (phase2_anchor_t < 0.0) {
            phase2_anchor_feat = extract_shore_features(fv, ret_mask_v);
            phase2_anchor_t = now_t;
            anchor_pier_top_y = p_st.pier_top_y_720;
            anchor_eff_ocean_ratio = eff_ocean_ratio;
        }

        double move_angle = fwd_angle;
        double cam_nudge = 0.0;
        const bool phase2_pier_still_close =
            pier_sf || (p_st.near_feet_px >= 1200) || (p_st.under_feet_px >= 600) ||
            (p_st.ahead_px >= 3000) || (p_st.side_front_px >= tuning.phase1_clear_side_max_px);
        if (phase2_pier_still_close) {
            // R69b：Phase 2 仍有木斜坡/引桥贴近时严禁向海侧切，改为斜前向陆避开斜坡！
            move_angle = fwd_inland_angle;
        } else {
            // R62/R64：前 2 拍（宽大码头若桥尾尚未完全落于脚后则前 4 拍）沿 fwd_seaward_angle 斜前向海推进，
            // 同时拉离坡道口并平滑贴回水线；桥尾已彻底甩在脚后 (top_y>=420) 或清桥满拍且无桥时允许纯向海快归岸。
            const bool ocean_barely_visible = (eff_ocean_ratio < 0.035 && ca.ocean_ratio < 0.035);
            const bool on_grass_or_snow_edge = (sc.inland_grass_ratio >= 0.28 || sc.inland_snow_ratio >= 0.28);
            const bool pier_tail_far_behind = (p_st.pier_top_y_720.value_or(999.0) >= 420.0);
            const int min_pure_seaward_steps =
                (on_grass_or_snow_edge && p_st.total_px < 1500)
                    ? 2
                    : ((saw_wide_pier && !pier_tail_far_behind) ? 4 : 2);
            const int max_pure_seaward_px =
                (on_grass_or_snow_edge ? 1500 : (saw_wide_pier ? 1000 : 2000));
            const bool allow_pure_seaward = phase2_seaward_steps >= min_pure_seaward_steps &&
                                            (ocean_barely_visible || on_grass_or_snow_edge) &&
                                            p_st.total_px < max_pure_seaward_px;
            move_angle = allow_pure_seaward ? seaward_angle : fwd_seaward_angle;
            cam_nudge = (eff_ocean_ratio < 0.025) ? (-inland_cam_sign * 6.0) : 0.0;
        }
        if (ctx.mapper != nullptr && stick.is_multitouch() && stick.is_move_held() &&
            VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center())) {
            if (++phase2_idle_joy_streak >= 2 && !phase2_idle_joy_reseated) {
                phase2_idle_joy_streak = 0;
                phase2_idle_joy_reseated = true;
                stick.release_camera(TouchReleaseReason::Interact);
                (void)stick.reseat(move_angle, 1.0, 0.06);
                ret_stall = 0;
                phase2_anchor_t = -1.0;
                prev_f = {};
                continue;
            }
        } else {
            phase2_idle_joy_streak = 0;
        }
        advance_bypass_step(move_angle, cam_nudge);
        if (!pier_sf) {
            ++phase2_seaward_steps;
        }

        // 平滑淡紫灰沙滩上帧间灰度 MAD 天然偏低：联合 4-DOF 静态地标位移、桥体后退下移及海面扩张判定真实进展；
        // 对开阔平滩采用 8 拍滞回，若停滞确认时前方已无桥且清晰见海，直接交回主巡海而非判失败倒车退回坡道。
        if (!prev_f.empty() && (now_t - phase2_start) >= 0.30) {
            const double mot = symmetric_bypass_scene_motion(prev_f.view(), fv, side, ret_mask_v);
            bool made_progress = (mot >= 1.25);
            bool refresh_anchor = false;
            if (!made_progress && anchor_pier_top_y.has_value() && p_st.pier_top_y_720.has_value() &&
                (*p_st.pier_top_y_720 - *anchor_pier_top_y) >= 14.0) {
                made_progress = true;
                refresh_anchor = true;
            }
            if (!made_progress && anchor_eff_ocean_ratio >= 0.0 &&
                (eff_ocean_ratio - anchor_eff_ocean_ratio) >= 0.015) {
                made_progress = true;
                refresh_anchor = true;
            }
            if ((now_t - phase2_anchor_t) >= 0.65) {
                ShoreFeatures cur_feat = extract_shore_features(fv, ret_mask_v);
                const ShoreMatchResult sm = match_shore_progress(phase2_anchor_feat, cur_feat);
                if (sm.matched && std::hypot(sm.dx_1280, sm.dy_1280) >= 24.0) {
                    made_progress = true;
                    phase2_anchor_feat = std::move(cur_feat);
                    phase2_anchor_t = now_t;
                    anchor_pier_top_y = p_st.pier_top_y_720;
                    anchor_eff_ocean_ratio = eff_ocean_ratio;
                    refresh_anchor = false;
                } else if (refresh_anchor || (now_t - phase2_anchor_t) >= 1.5) {
                    phase2_anchor_feat = std::move(cur_feat);
                    phase2_anchor_t = now_t;
                    anchor_pier_top_y = p_st.pier_top_y_720;
                    anchor_eff_ocean_ratio = eff_ocean_ratio;
                    refresh_anchor = false;
                }
            } else if (refresh_anchor) {
                anchor_pier_top_y = p_st.pier_top_y_720;
                anchor_eff_ocean_ratio = eff_ocean_ratio;
            }

            const bool on_open_smooth_sand =
                (!pier_sf && !p_st.in_no_go_zone && p_st.near_feet_px < 2000 && p_st.under_feet_px < 2500 &&
                 sc.beach_sand_ratio >= 0.35);
            const int stall_limit = (on_open_smooth_sand && p_st.total_px < 1000 && eff_ocean_ratio < 0.03)
                                        ? 16
                                        : (on_open_smooth_sand ? 8 : 5);
            if (!made_progress) {
                if (++ret_stall >= stall_limit) {
                    if (pier_phase2_should_handoff_on_exit(p_st, pier_sf, ca.ocean_ratio, oc.ocean_ratio,
                                                           sc.raw_deep_ocean_ratio)) {
                        detail::emit_info(ctx, "木码头已甩在身后且前方开阔见海，交回主巡海平滑贴岸");
                        return true;
                    }
                    break;
                }
            } else {
                ret_stall = 0;
            }
        }
        prev_f = std::move(cur_frame);
    }

    if (!ctx.should_stop() &&
        pier_phase2_should_handoff_on_exit(last_p_st, last_pier_sf, last_ocean_ratio, last_seg_ocean_ratio,
                                           last_raw_deep_ocean_ratio)) {
        detail::emit_info(ctx, "木码头已清除且视野见海，直接交回主巡海贴岸");
        return true;
    }
    // Phase 2 仅在 cleared_pier == true 后执行：已过桥时严禁执行 back_seaward_angle 倒车退回刚绕过的木码头坡道口！
    // 只有在真正深入内陆完全失海（<3%）且画面无残余码头（total_px < 1500）时，才允许沿纯向海方向谨慎归岸。
    const double final_eff_ocean = std::max({last_ocean_ratio, last_seg_ocean_ratio, last_raw_deep_ocean_ratio});
    if (!ctx.should_stop() && inland_moved_s >= 0.35 &&
        !last_pier_sf && !last_p_st.in_no_go_zone &&
        final_eff_ocean < 0.03 && last_p_st.total_px < 1500) {
        const double max_ret = (saw_wide_pier && last_p_st.total_px < 1000) ? 3.5 : 1.8;
        const double ret_dur = std::min(std::clamp(inland_moved_s * 0.90, 0.45, max_ret),
                                        std::max(0.0, deadline - ctx.clock->now_s()));
        if (ret_dur > 0.05) {
            const auto ret_st = walk_coastal_guarded(ctx, stick, nav, seaward_angle, ret_dur, side, desired_offset_px,
                                                     true, true, true, false, 0.075, 0.12, 3, nullptr,
                                                     /*stop_on_pier=*/true, seg_ai);
            if (ret_st == GuardWalkStatus::Ocean) {
                detail::emit_info(ctx, "木码头绕行后纯向海归岸成功，交回巡海");
                return true;
            }
        }
    }
    return false;
}

// 计算包含连通近岸白浪与青绿浅水带的真实水岸距（仅用于沙滩守护与向海收敛判定，绝不改变 2D 巡逻等高线偏移）：
// - 仅从面积达标的海面主连通域（与 plan_coastal_contour_2d 同门槛）出发做 8-连通扩张，屏蔽孤立噪点；
// - 严格保留冬季雪地防泛洪（远地冷白 >=16% 禁用白浪扩展）、木码头屏蔽、角色剪影屏蔽与 HUD 屏蔽；
// - 青绿浅水带限定冷青偏蓝水色（B-R>=6, G-R>=35, H∈[62..105], V>=115），对内陆草地/雪地/暖干沙滩扩张恒为 0px。

} // namespace petit::patrol_internal
