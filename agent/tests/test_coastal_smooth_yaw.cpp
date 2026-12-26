#include "test_framework.hpp"

#include <cmath>
#include <iostream>

#include "petit/coastal/large_dock_escape.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal_contour.hpp"

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kFwdRad = -kPi * 0.5;

using namespace petit::coastal;
using petit::OceanSide;

PETIT_TEST(cruise_yaw_keeps_pure_forward_and_absorbs_lane_drift_into_yaw) {
    CoastalCruiseYawController ctrl;

    // 偏离水线 145px（目标 75px）：不斜推左摇杆蟹行，改由温和向海偏航拉回。
    CoastalCruiseYawInput in_left{};
    in_left.ocean_side = OceanSide::Left;
    in_left.bearing_deg = 0.0;
    in_left.target_lane_px = 75.0;
    in_left.eff_water_dist_px = 145.0;
    const auto out_left = ctrl.step(in_left);

    EXPECT_TRUE(std::abs(out_left.walk_angle_rad - kFwdRad) < 1e-6);
    EXPECT_TRUE(out_left.dist_bias_deg < -4.0);
    EXPECT_TRUE(out_left.yaw_dx_px < -10.0);
    EXPECT_TRUE(out_left.keep_camera_held);
    EXPECT_FALSE(out_left.hold_release);

    // L/R 严格对称验证。
    ctrl.reset();
    CoastalCruiseYawInput in_right = in_left;
    in_right.ocean_side = OceanSide::Right;
    const auto out_right = ctrl.step(in_right);

    EXPECT_TRUE(std::abs(out_right.walk_angle_rad - kFwdRad) < 1e-6);
    EXPECT_TRUE(std::abs(out_right.dist_bias_deg + out_left.dist_bias_deg) < 1e-6);
    EXPECT_TRUE(std::abs(out_right.yaw_dx_px + out_left.yaw_dx_px) < 1e-6);
}

PETIT_TEST(cruise_yaw_convex_bay_feedforward_and_slew_rate_limiter) {
    CoastalCruiseYawController ctrl;

    CoastalCruiseYawInput in1{};
    in1.ocean_side = OceanSide::Right;
    in1.bearing_deg = 2.0;
    in1.preview_bearing_deg = 2.0;
    in1.target_lane_px = 75.0;
    in1.eff_water_dist_px = 80.0;
    const auto out1 = ctrl.step(in1);

    // 突发向海凸湾：前瞻角 +45° 与近瞻角 +40° 触发前馈并受步间变化率限幅，零阶跃跳镜。
    CoastalCruiseYawInput in2 = in1;
    in2.bearing_deg = 40.0;
    in2.preview_bearing_deg = 45.0;
    const auto out2 = ctrl.step(in2);

    EXPECT_TRUE(out2.urgent);
    EXPECT_TRUE(out2.feedforward_deg > 10.0);
    EXPECT_TRUE(out2.yaw_dx_px > out1.yaw_dx_px);
    EXPECT_TRUE((out2.yaw_dx_px - out1.yaw_dx_px) <= ctrl.config().max_delta_urgent_px + 1e-6);
    EXPECT_TRUE(std::abs(out2.yaw_dx_px) <= ctrl.config().max_step_urgent_px + 1e-6);
    EXPECT_TRUE(std::abs(out2.walk_angle_rad - kFwdRad) < 1e-6);
}

PETIT_TEST(cruise_yaw_water_protection_and_safety_pass_through) {
    CoastalCruiseYawController ctrl;

    // 脚下进水：向陆温和偏航 + 有界向陆避水摇杆角（<= walk_water_escape_rad）。
    CoastalCruiseYawInput wading{};
    wading.ocean_side = OceanSide::Left;
    wading.bearing_deg = 0.0;
    wading.target_lane_px = 75.0;
    wading.eff_water_dist_px = 58.0;
    wading.feet_water_ratio = 0.21;
    const auto out_wade = ctrl.step(wading);

    EXPECT_FALSE(out_wade.safety_pass_through);
    EXPECT_TRUE(out_wade.dist_bias_deg > 0.0);
    EXPECT_TRUE(out_wade.walk_angle_rad > kFwdRad);
    EXPECT_TRUE((out_wade.walk_angle_rad - kFwdRad) <= ctrl.config().walk_water_escape_rad + 1e-6);

    // 绕码头首帧避让：原样透传 safe_walk_angle_rad，绝不被覆盖。
    CoastalCruiseYawInput pier = wading;
    pier.pier_first_tick_evade = true;
    pier.safe_walk_angle_rad = kFwdRad + 0.65;
    const auto out_pier = ctrl.step(pier);
    EXPECT_TRUE(out_pier.safety_pass_through);
    EXPECT_TRUE(std::abs(out_pier.walk_angle_rad - (kFwdRad + 0.65)) < 1e-6);
}

PETIT_TEST(cruise_yaw_camera_finger_keep_alive_six_ticks) {
    CoastalCruiseYawController ctrl;
    CoastalCruiseYawInput flat{};
    flat.ocean_side = OceanSide::Left;
    flat.bearing_deg = 0.0;
    flat.target_lane_px = 75.0;
    flat.eff_water_dist_px = 75.0;

    for (int i = 1; i <= 5; ++i) {
        const auto out = ctrl.step(flat);
        EXPECT_TRUE(out.keep_camera_held);
        EXPECT_FALSE(out.hold_release);
    }
    const auto out6 = ctrl.step(flat);
    EXPECT_FALSE(out6.keep_camera_held);
    EXPECT_TRUE(out6.hold_release);

    // reset() 清零滞后与计数。
    ctrl.reset();
    const auto out_after_reset = ctrl.step(flat);
    EXPECT_TRUE(out_after_reset.keep_camera_held);
    EXPECT_FALSE(out_after_reset.hold_release);
}

PETIT_TEST(false_lost_sea_recheck_and_confirm_gate) {
    // 浅滩绿海（0 草 0 雪）：必须允许轻抬头复核。
    FalseLostSeaRecheckInput shallow{};
    shallow.inland_grass_ratio = 0.02;
    shallow.inland_snow_ratio = 0.0;
    EXPECT_TRUE(should_recheck_false_lost_sea(shallow));
    EXPECT_FALSE(false_lost_sea_confirmed_sea(shallow));

    // 真草地/雪地内陆：直接跳过 0.12s 抬头复核。
    FalseLostSeaRecheckInput deep_grass{};
    deep_grass.inland_grass_ratio = 0.42;
    EXPECT_FALSE(should_recheck_false_lost_sea(deep_grass));

    // 抬头后见到浅海/远海/浅滩：确认假丢海。
    FalseLostSeaRecheckInput saw_sea{};
    saw_sea.horizon_ocean_ratio = 0.05;
    EXPECT_TRUE(false_lost_sea_confirmed_sea(saw_sea));

    FalseLostSeaRecheckInput saw_deep{};
    saw_deep.raw_deep_ocean_ratio = 0.03;
    EXPECT_TRUE(false_lost_sea_confirmed_sea(saw_deep));

    // 2 拍确认门控：单拍不放行，连续 2 拍才放行，见海即清零。
    FalseLostSeaConfirmGate gate;
    EXPECT_FALSE(gate.note(true));
    EXPECT_TRUE(gate.note(true));
    EXPECT_FALSE(gate.note(false));
    EXPECT_FALSE(gate.note(true));
}

PETIT_TEST(beach_guard_gate_and_deadlock_threshold) {
    BeachGuardGateConfig cfg{};

    // 基线痛点 127px / 158px 宽滩漂移不得触发沙滩守护急停。
    BeachGuardGateInput mid_drift{};
    mid_drift.guard_ocean_dist_px = 158.0;
    mid_drift.ocean_ratio = 0.12;
    const auto out_mid = evaluate_beach_guard_gate(cfg, mid_drift);
    EXPECT_FALSE(out_mid.shoal_far_drift);
    EXPECT_FALSE(out_mid.trigger);

    // 干沙滩邻接浅滩场景下，170px 超限触发 shoal_far_drift；非邻接浅滩宽沙滩 170px 不触发。
    BeachGuardGateInput far_drift = mid_drift;
    far_drift.guard_ocean_dist_px = 170.0;
    const auto out_far_no_shoal = evaluate_beach_guard_gate(cfg, far_drift);
    EXPECT_FALSE(out_far_no_shoal.shoal_far_drift);
    EXPECT_FALSE(out_far_no_shoal.trigger);

    far_drift.dry_sand_beside_shoal = true;
    const auto out_far = evaluate_beach_guard_gate(cfg, far_drift);
    EXPECT_TRUE(out_far.shoal_far_drift);
    EXPECT_TRUE(out_far.trigger);

    // 140px + 草地越界风险触发 hard_inland_risk。
    BeachGuardGateInput inland{};
    inland.guard_ocean_dist_px = 140.0;
    inland.inland_boundary_risk = true;
    inland.inland_grass_ratio = 0.25;
    const auto out_inland = evaluate_beach_guard_gate(cfg, inland);
    EXPECT_TRUE(out_inland.hard_inland_risk);
    EXPECT_TRUE(out_inland.trigger);

    // 取消 2.8s 抢跑：须 >=6s && >=3 次 && 同点 && 无进展。
    EXPECT_FALSE(beach_guard_deadlock_ready(cfg, 2.8, 3, true, false));
    EXPECT_FALSE(beach_guard_deadlock_ready(cfg, 6.5, 2, true, false));
    EXPECT_FALSE(beach_guard_deadlock_ready(cfg, 6.5, 3, false, false));
    EXPECT_FALSE(beach_guard_deadlock_ready(cfg, 6.5, 3, true, true));
    EXPECT_TRUE(beach_guard_deadlock_ready(cfg, 6.5, 3, true, false));
}

PETIT_TEST(post_pier_water_sign_and_startup_touch_guards) {
    EXPECT_FALSE(post_pier_return_has_water_sign(false, 0.02, 0.01, 0.05));
    EXPECT_TRUE(post_pier_return_has_water_sign(true, 0.0, 0.0, 0.0));
    EXPECT_TRUE(post_pier_return_has_water_sign(false, 0.08, 0.0, 0.0));
    EXPECT_TRUE(post_pier_return_has_water_sign(false, 0.0, 0.12, 0.0));
    EXPECT_TRUE(post_pier_return_has_water_sign(false, 0.0, 0.0, 0.15));

    // drive_cruise 连败 5 拍才耗尽，中途成功即清零。
    CruiseFailGuard fg;
    for (int i = 0; i < 4; ++i) {
        EXPECT_FALSE(fg.note(false));
    }
    EXPECT_FALSE(fg.note(true));
    for (int i = 0; i < 4; ++i) {
        EXPECT_FALSE(fg.note(false));
    }
    EXPECT_TRUE(fg.note(false));
    EXPECT_TRUE(fg.exhausted);

    // 空圈重按与防误掉头门控。
    EXPECT_FALSE(should_reseat_idle_joystick(0.20, true, false));
    EXPECT_FALSE(should_reseat_idle_joystick(0.30, true, true));
    EXPECT_TRUE(should_reseat_idle_joystick(0.25, true, false));

    EXPECT_FALSE(should_skip_stall_turn_after_reseat_fail(1, true));
    EXPECT_FALSE(should_skip_stall_turn_after_reseat_fail(2, false));
    EXPECT_TRUE(should_skip_stall_turn_after_reseat_fail(2, true));
}

PETIT_TEST(inland_grass_and_snow_opposite_escape_vector_and_symmetry) {
    // 草地/雪地在屏幕正上方 (-y)：应向正下方 (+pi/2) 逃离。
    const auto top_grass = compute_inland_away_walk_angle(0.45, 0.0, -0.40, 0.0, 0.0, 0.0);
    EXPECT_TRUE(top_grass.valid);
    EXPECT_TRUE(top_grass.used_inland_opposite);
    EXPECT_TRUE(std::abs(top_grass.walk_angle_rad - (kPi * 0.5)) < 1e-6);

    // 草地/雪地在左侧 (-x) 且右侧 (+x) 为开阔沙滩：应向右侧 (0 rad) 返海；与镜像严格对称。
    const auto left_inland = compute_inland_away_walk_angle(0.50, -0.35, -0.10, 0.30, 0.40, 0.10);
    const auto right_inland = compute_inland_away_walk_angle(0.50, 0.35, -0.10, 0.30, -0.40, 0.10);
    EXPECT_TRUE(left_inland.valid && right_inland.valid);
    EXPECT_TRUE(left_inland.used_inland_opposite && left_inland.used_open_centroid);
    EXPECT_TRUE(std::cos(left_inland.walk_angle_rad) > 0.8);
    EXPECT_TRUE(std::abs(std::cos(left_inland.walk_angle_rad) + std::cos(right_inland.walk_angle_rad)) < 1e-6);
    EXPECT_TRUE(std::abs(std::sin(left_inland.walk_angle_rad) - std::sin(right_inland.walk_angle_rad)) < 1e-6);

    // 整屏均匀雪地（质心接近 0）但下方有开阔区：应走开阔区质心方向。
    const auto uniform_snow = compute_inland_away_walk_angle(0.85, 0.01, -0.01, 0.12, 0.0, 0.50);
    EXPECT_TRUE(uniform_snow.valid);
    EXPECT_FALSE(uniform_snow.used_inland_opposite);
    EXPECT_TRUE(uniform_snow.used_open_centroid);
    EXPECT_TRUE(std::abs(uniform_snow.walk_angle_rad - (kPi * 0.5)) < 1e-6);
}

PETIT_TEST(inland_escape_seaward_bias_prevents_road_hijack_and_keeps_lr_symmetry) {
    // 实机复现场景：左海巡逻甩入右侧草地，草地旁有内陆土路（open_dx = +0.45 向右），
    // 传入 last_known_side=Left 时不得被右侧土路劫持，必须向左侧海边回切；左右严格镜像对称。
    const auto left_sea = compute_inland_away_walk_angle(
        0.35, -0.10, -0.30, 0.45, 0.45, 0.05, -kPi * 0.5, OceanSide::Left);
    const auto right_sea = compute_inland_away_walk_angle(
        0.35, 0.10, -0.30, 0.45, -0.45, 0.05, -kPi * 0.5, OceanSide::Right);
    EXPECT_TRUE(left_sea.valid && right_sea.valid);
    EXPECT_TRUE(left_sea.used_seaward_bias && right_sea.used_seaward_bias);
    EXPECT_TRUE(std::cos(left_sea.walk_angle_rad) < -0.35);
    EXPECT_TRUE(std::cos(right_sea.walk_angle_rad) > 0.35);
    EXPECT_TRUE(std::abs(std::cos(left_sea.walk_angle_rad) + std::cos(right_sea.walk_angle_rad)) < 1e-6);
    EXPECT_TRUE(std::abs(std::sin(left_sea.walk_angle_rad) - std::sin(right_sea.walk_angle_rad)) < 1e-6);

    // 走到土路上（草地占比掉到 5%）但仍未见海：同样不得沿土路背海走，必须切回已知海侧。
    const auto road_left = compute_inland_away_walk_angle(
        0.05, 0.0, 0.0, 0.85, 0.50, 0.10, -kPi * 0.5, OceanSide::Left);
    EXPECT_TRUE(road_left.valid && road_left.used_seaward_bias);
    EXPECT_TRUE(std::cos(road_left.walk_angle_rad) < -0.9);
}

PETIT_TEST(top_down_pitch_guard_caps_net_lift_and_periodic_relocks) {
    TopDownPitchGuard guard{};
    // 第 1 次轻抬头：抬 135 基准压 70，保留 65px 净抬升。
    const double p1 = guard.compute_return_press_px(135.0, 70.0, 10.0);
    EXPECT_TRUE(std::abs(p1 - 70.0) < 1e-6);
    EXPECT_TRUE(std::abs(guard.net_lift_px - 65.0) < 1e-6);

    // 第 2 次连续轻抬头：净抬升已达上限 65px，必须全量回压 135px，严禁越抬越平。
    const double p2 = guard.compute_return_press_px(135.0, 70.0, 14.0);
    EXPECT_TRUE(std::abs(p2 - 135.0) < 1e-6);
    EXPECT_TRUE(std::abs(guard.net_lift_px - 65.0) < 1e-6);

    // 未满 18s 或右手仍按住镜头时不得打断补压。
    EXPECT_TRUE(guard.poll_periodic_relock_px(25.0, false, true) == 0.0);
    EXPECT_TRUE(guard.poll_periodic_relock_px(35.0, true, true) == 0.0);

    // 稳态巡航满 18s 且右手松开镜头时自动补压 65px 归零。
    const double relock = guard.poll_periodic_relock_px(35.0, false, true);
    EXPECT_TRUE(std::abs(relock - 65.0) < 1e-6);
    EXPECT_TRUE(guard.net_lift_px == 0.0);
}

PETIT_TEST(collider_slide_mode_no_anti_wading_and_micro_walk_bound) {
    CoastalCruiseYawConfig cfg{};
    cfg.collider_slide_mode = true;
    CoastalCruiseYawController ctrl_r(cfg);
    CoastalCruiseYawController ctrl_l(cfg);

    // 紧贴深海碰撞体踩水（dist=12px, fw=45%, too_close_to_water=true）且前方无水墙：
    // 绝不触发防踩水向陆推，左摇杆保持正前满顶。
    CoastalCruiseYawInput in_r{};
    in_r.ocean_side = OceanSide::Right;
    in_r.bearing_deg = 0.0;
    in_r.eff_water_dist_px = 12.0;
    in_r.feet_water_ratio = 0.45;
    in_r.ahead_corridor_water_ratio = 0.05;
    in_r.ocean_ratio = 0.38;
    in_r.too_close_to_water = true;
    const auto out_r = ctrl_r.step(in_r);
    EXPECT_FALSE(out_r.safety_pass_through);
    EXPECT_TRUE(std::abs(out_r.dist_bias_deg) < 1e-6);
    EXPECT_TRUE(std::abs(out_r.ocean_area_bias_deg) < 1e-6);
    EXPECT_TRUE(std::abs(out_r.walk_angle_rad - (-kPi * 0.5)) < 1e-6);

    // 稍微偏离水线（dist=95px）时，左摇杆仅向海微偏 <= 0.14 rad（约 8°），且左右严格镜像对称。
    in_r.eff_water_dist_px = 95.0;
    in_r.feet_water_ratio = 0.0;
    in_r.too_close_to_water = false;
    auto in_l = in_r;
    in_l.ocean_side = OceanSide::Left;
    const auto graze_r = ctrl_r.step(in_r);
    const auto graze_l = ctrl_l.step(in_l);
    EXPECT_TRUE(graze_r.walk_angle_rad > -kPi * 0.5);
    EXPECT_TRUE(graze_l.walk_angle_rad < -kPi * 0.5);
    EXPECT_TRUE(std::abs(graze_r.walk_angle_rad - (-kPi * 0.5)) <= cfg.slide_grazing_max_rad + 1e-6);
    EXPECT_TRUE(std::abs((graze_r.walk_angle_rad + kPi * 0.5) + (graze_l.walk_angle_rad + kPi * 0.5)) < 1e-6);
    EXPECT_TRUE(graze_r.dist_bias_deg > 0.0 && graze_l.dist_bias_deg < 0.0);
    EXPECT_TRUE(std::abs(graze_r.dist_bias_deg + graze_l.dist_bias_deg) < 1e-6);
}

PETIT_TEST(collider_slide_mode_ocean_ratio_closed_loop_and_inland_guard_lr_symmetry) {
    CoastalCruiseYawConfig cfg{};
    cfg.collider_slide_mode = true;
    cfg.ocean_guard_low_ratio = 0.22;
    cfg.ocean_guard_hard_inland_px = 0.0;
    cfg.ocean_guard_soft_inland_px = 20.0;

    // 视野海面偏低（oc=15%）且等高线噪声大角指向内陆（b=-55°, pb=-60°）时：
    // 1) 向陆前馈必须被抑制（feedforward==0）；
    // 2) ocean_area_bias 必须向海拉回；
    // 3) 即使综合误差仍偏陆，单拍向陆偏航也被硬锁死 <= ocean_guard_hard_inland_px（0px），绝不甩丢海面。
    CoastalCruiseYawController ctrl_r(cfg);
    CoastalCruiseYawController ctrl_l(cfg);
    CoastalCruiseYawInput in_r{};
    in_r.ocean_side = OceanSide::Right;
    in_r.bearing_deg = -55.0;
    in_r.preview_bearing_deg = -60.0;
    in_r.eff_water_dist_px = 40.0;
    in_r.ahead_corridor_water_ratio = 0.05;
    in_r.ocean_ratio = 0.15;

    auto in_l = in_r;
    in_l.ocean_side = OceanSide::Left;
    in_l.bearing_deg = 55.0;
    in_l.preview_bearing_deg = 60.0;

    const auto out_r = ctrl_r.step(in_r);
    const auto out_l = ctrl_l.step(in_l);
    EXPECT_TRUE(std::abs(out_r.feedforward_deg) < 1e-6);
    EXPECT_TRUE(std::abs(out_l.feedforward_deg) < 1e-6);
    EXPECT_TRUE(out_r.ocean_area_bias_deg > 10.0);
    EXPECT_TRUE(out_l.ocean_area_bias_deg < -10.0);
    EXPECT_TRUE(std::abs(out_r.ocean_area_bias_deg + out_l.ocean_area_bias_deg) < 1e-6);
    EXPECT_TRUE(out_r.yaw_dx_px >= -1e-6);
    EXPECT_TRUE(out_l.yaw_dx_px <= 1e-6);
    EXPECT_TRUE(std::abs(out_r.yaw_dx_px + out_l.yaw_dx_px) < 1e-6);

    // 视野海面过满（oc=58%）且前方非高占比水墙：应给温和向陆偏航且受 <=40px 防甩海限幅。
    CoastalCruiseYawController full_r(cfg);
    CoastalCruiseYawInput hi_r{};
    hi_r.ocean_side = OceanSide::Right;
    hi_r.bearing_deg = -40.0;
    hi_r.eff_water_dist_px = 30.0;
    hi_r.ahead_corridor_water_ratio = 0.15;
    hi_r.ocean_ratio = 0.58;
    const auto hi_out = full_r.step(hi_r);
    EXPECT_TRUE(hi_out.ocean_area_bias_deg < 0.0);
    EXPECT_TRUE(hi_out.yaw_dx_px >= -40.0 - 1e-6);
}

PETIT_TEST(collider_slide_mode_corridor_water_wall_relief_prevents_head_on_ram) {
    CoastalCruiseYawConfig cfg{};
    cfg.collider_slide_mode = true;
    CoastalCruiseYawController ctrl_r(cfg);
    CoastalCruiseYawController ctrl_l(cfg);

    CoastalCruiseYawInput in_r{};
    in_r.ocean_side = OceanSide::Right;
    in_r.bearing_deg = 0.0;
    in_r.eff_water_dist_px = 32.0;
    in_r.ahead_corridor_water_ratio = 0.42;
    in_r.ocean_ratio = 0.42;

    auto in_l = in_r;
    in_l.ocean_side = OceanSide::Left;

    const auto out_r = ctrl_r.step(in_r);
    const auto out_l = ctrl_l.step(in_l);
    // 前方水墙逼近：左摇杆向陆微顺开（<= 8°）而非怼墙，右手镜头同步向陆切顺，L/R 严格对称。
    EXPECT_TRUE(out_r.walk_angle_rad < -kPi * 0.5);
    EXPECT_TRUE(out_l.walk_angle_rad > -kPi * 0.5);
    EXPECT_TRUE(std::abs(out_r.walk_angle_rad - (-kPi * 0.5)) <= cfg.slide_inland_relief_max_rad + 1e-6);
    EXPECT_TRUE(std::abs((out_r.walk_angle_rad + kPi * 0.5) + (out_l.walk_angle_rad + kPi * 0.5)) < 1e-6);
    EXPECT_TRUE(out_r.yaw_dx_px < 0.0 && out_l.yaw_dx_px > 0.0);
    EXPECT_TRUE(std::abs(out_r.yaw_dx_px + out_l.yaw_dx_px) < 1e-6);
}

PETIT_TEST(large_dock_escape_prefers_landward_wooden_ramp_over_seaside_railing) {
    // 模拟好友家大码头 8 向环扫：
    // k=0/1 面向海侧栏杆（海面 20%-35%，草地 0%）；
    // k=4 面向陆侧出口木坡道（海面 0%，草地 14%，前方木板 240k 且 in_no_go_zone=true）；
    // k=5 面向侧面空栏杆（海面 5%，草地 0%，木板较少）。
    std::vector<LargeDockScanSample> samples(8);
    samples[0] = {.ocean_ratio = 0.25, .raw_deep_ocean_ratio = 0.22, .inland_grass_ratio = 0.0, .ahead_px = 40000};
    samples[1] = {.ocean_ratio = 0.35, .raw_deep_ocean_ratio = 0.30, .inland_grass_ratio = 0.0, .ahead_px = 20000};
    samples[2] = {.ocean_ratio = 0.18, .raw_deep_ocean_ratio = 0.15, .inland_grass_ratio = 0.0, .ahead_px = 80000};
    samples[3] = {.ocean_ratio = 0.02, .raw_deep_ocean_ratio = 0.01, .inland_grass_ratio = 0.03, .ahead_px = 180000, .in_no_go_zone = true};
    samples[4] = {.ocean_ratio = 0.0, .raw_deep_ocean_ratio = 0.0, .inland_grass_ratio = 0.14, .ahead_px = 240000, .in_no_go_zone = true};
    samples[5] = {.ocean_ratio = 0.05, .raw_deep_ocean_ratio = 0.04, .inland_grass_ratio = 0.0, .ahead_px = 30000};
    samples[6] = {.ocean_ratio = 0.12, .raw_deep_ocean_ratio = 0.10, .inland_grass_ratio = 0.0, .ahead_px = 60000};
    samples[7] = {.ocean_ratio = 0.20, .raw_deep_ocean_ratio = 0.18, .inland_grass_ratio = 0.0, .ahead_px = 50000};

    const auto choice = select_large_dock_exit_heading(samples);
    EXPECT_TRUE(choice.valid);
    EXPECT_TRUE(choice.best_index == 4);
    EXPECT_TRUE(choice.min_ocean < 0.01);
    EXPECT_TRUE(choice.max_ocean >= 0.34);
    EXPECT_TRUE(compute_shortest_scan_turn_steps(6, 8) == -2);
    EXPECT_TRUE(compute_shortest_scan_turn_steps(2, 8) == 2);
}

PETIT_TEST(large_dock_escape_trapped_and_clear_gates_prevent_false_success) {
    // 好友家大码头出生点：脚下 60k，属于大码头受困，绝不能判为已离板。
    const LargeDockScanSample on_large_dock{
        .ocean_ratio = 0.21,
        .inland_grass_ratio = 0.0,
        .under_feet_px = 60000,
        .near_feet_px = 60000,
        .ahead_px = 245000,
        .total_px = 310000,
        .in_no_go_zone = true,
    };
    EXPECT_TRUE(is_trapped_on_large_dock(on_large_dock));
    EXPECT_FALSE(is_clear_of_large_dock(on_large_dock));

    // 小码头岸边接近：脚下 0，前方 15k，不属于大码头内部受困（继续走小码头绕行）。
    const LargeDockScanSample approaching_small_pier{
        .ocean_ratio = 0.34,
        .under_feet_px = 0,
        .near_feet_px = 800,
        .ahead_px = 15000,
        .total_px = 22000,
        .in_no_go_zone = true,
    };
    EXPECT_FALSE(is_trapped_on_large_dock(approaching_small_pier));
    EXPECT_TRUE(is_clear_of_large_dock(approaching_small_pier));

    // 停滞滑墙角度随连续卡顿阶梯放大，左右对称。
    const double d1 = compute_large_dock_stall_dodge_angle(kFwdRad, 1, 1);
    const double d2 = compute_large_dock_stall_dodge_angle(kFwdRad, 2, 1);
    const double d2_neg = compute_large_dock_stall_dodge_angle(kFwdRad, 2, -1);
    EXPECT_TRUE(std::abs(d2 - kFwdRad) > std::abs(d1 - kFwdRad));
    EXPECT_TRUE(std::abs((d2 - kFwdRad) + (d2_neg - kFwdRad)) < 1e-6);

    // 正对陆地出口首次剐蹭只侧移不转镜头，连续停滞或无陆地时才转镜头找开口。
    const LargeDockScanSample land_ahead{.ocean_ratio = 0.0, .inland_grass_ratio = 0.25};
    const LargeDockScanSample sea_ahead{.ocean_ratio = 0.35, .inland_grass_ratio = 0.0};
    EXPECT_FALSE(should_rotate_camera_on_large_dock_stall(land_ahead, 1));
    EXPECT_TRUE(should_rotate_camera_on_large_dock_stall(land_ahead, 2));
    EXPECT_TRUE(should_rotate_camera_on_large_dock_stall(sea_ahead, 1));

    // 动态 360° 环扫步数与精确反向回退步数（避免 360° 误差把出口转成反方向海面）。
    EXPECT_EQ(compute_large_dock_scan_steps(0.215), 9);
    EXPECT_EQ(compute_large_dock_scan_steps(0.112), 14);
    EXPECT_EQ(compute_exact_scan_rewind_steps(1, 8), -7);
    EXPECT_EQ(compute_exact_scan_rewind_steps(8, 8), 0);

    // 闭环环扫早停与回退锁定的直出陆地判定：高草地且几乎无海面时直接锁定，避免开环回退漂移。
    const LargeDockScanSample direct_exit{.ocean_ratio = 0.0, .raw_deep_ocean_ratio = 0.0, .inland_grass_ratio = 0.45};
    const LargeDockScanSample rewind_exit{.ocean_ratio = 0.02, .raw_deep_ocean_ratio = 0.01, .inland_grass_ratio = 0.18};
    const LargeDockScanSample sea_contaminated{.ocean_ratio = 0.08, .raw_deep_ocean_ratio = 0.02, .inland_grass_ratio = 0.50};
    EXPECT_TRUE(is_direct_large_dock_exit(direct_exit));
    EXPECT_FALSE(is_direct_large_dock_exit(rewind_exit));
    EXPECT_TRUE(is_direct_large_dock_exit(rewind_exit, kLargeDockRewindLockMinGrass));
    EXPECT_FALSE(is_direct_large_dock_exit(sea_contaminated));

    // 三面环海大码头：即便海侧旁存在 92% 绿顶棚/围栏灌木，圆周海面质心反方向仍应锁定正背海陆侧出口。
    const std::vector<LargeDockScanSample> three_sided_pier{
        {.ocean_ratio = 0.45, .raw_deep_ocean_ratio = 0.40, .inland_grass_ratio = 0.0},  // k=0 海(南偏东)
        {.ocean_ratio = 0.55, .raw_deep_ocean_ratio = 0.50, .inland_grass_ratio = 0.0},  // k=1 正海(南)
        {.ocean_ratio = 0.45, .raw_deep_ocean_ratio = 0.40, .inland_grass_ratio = 0.0},  // k=2 海(南偏西)
        {.ocean_ratio = 0.0, .raw_deep_ocean_ratio = 0.0, .inland_grass_ratio = 0.92},   // k=3 侧边绿顶船棚/围栏灌木
        {.ocean_ratio = 0.0, .raw_deep_ocean_ratio = 0.0, .inland_grass_ratio = 0.10},   // k=4 偏陆
        {.ocean_ratio = 0.0, .raw_deep_ocean_ratio = 0.0, .inland_grass_ratio = 0.15},   // k=5 正背海陆侧斜坡(北)
        {.ocean_ratio = 0.0, .raw_deep_ocean_ratio = 0.0, .inland_grass_ratio = 0.05},   // k=6 偏陆
        {.ocean_ratio = 0.20, .raw_deep_ocean_ratio = 0.15, .inland_grass_ratio = 0.0},  // k=7 海侧边
        {.ocean_ratio = 0.45, .raw_deep_ocean_ratio = 0.40, .inland_grass_ratio = 0.0},  // k=8 闭合回 k=0
    };
    const LargeDockHeadingChoice pier_choice = select_large_dock_exit_heading(three_sided_pier);
    EXPECT_TRUE(pier_choice.valid);
    EXPECT_EQ(pier_choice.best_index, 5);

    // 9 采样闭合环（8 步拖拽，ring_n=8）：k=8 闭合回起点应返回 0，k=5 最短回转 -3 步而非 -4 步。
    EXPECT_EQ(compute_shortest_scan_turn_steps(8, 8), 0);
    EXPECT_EQ(compute_shortest_scan_turn_steps(5, 8), -3);
    EXPECT_EQ(compute_shortest_scan_turn_steps(7, 8), -1);

    // 抓帧失败样本（valid=false）不污染海面极值与圆周质心；全无效或空序列返回 valid=false。
    EXPECT_FALSE(select_large_dock_exit_heading({}).valid);
    std::vector<LargeDockScanSample> with_failed_capture = three_sided_pier;
    with_failed_capture[5] = {.ocean_ratio = 1.0, .raw_deep_ocean_ratio = 1.0, .valid = false};
    const LargeDockHeadingChoice filtered_choice = select_large_dock_exit_heading(with_failed_capture);
    EXPECT_TRUE(filtered_choice.valid);
    EXPECT_TRUE(filtered_choice.max_ocean < 0.60);
    EXPECT_TRUE(filtered_choice.best_index != 5);
}

PETIT_TEST(pure_yaw_edge_pd_symmetric_smooth_pull_and_d_term_damping) {
    PureYawEdgePDController ctrl_l;
    PureYawEdgePDController ctrl_r;

    PureYawEdgePDInput in_l{};
    in_l.ocean_side = OceanSide::Left;
    in_l.contour_bearing_deg = -24.0;
    in_l.dist_to_lane_px = 65.0;
    in_l.raw_deep_ocean_ratio = 0.30;
    in_l.dt_s = 0.10;

    PureYawEdgePDInput in_r = in_l;
    in_r.ocean_side = OceanSide::Right;
    in_r.contour_bearing_deg = 24.0;

    const auto out_l1 = ctrl_l.step(in_l);
    const auto out_r1 = ctrl_r.step(in_r);

    // 1) 严格 L/R 镜像对称，单拍不超过 max_step_px。
    EXPECT_TRUE(out_l1.yaw_dx_px < -6.0);
    EXPECT_TRUE(std::abs(out_l1.yaw_dx_px + out_r1.yaw_dx_px) < 1e-6);
    EXPECT_TRUE(std::abs(out_l1.yaw_dx_px) <= ctrl_l.config().max_step_px + 1e-6);

    // 2) 收敛中（-24° -> -16°）：微分 D 项必须与当前转向反号，产生提前刹车防过冲！
    PureYawEdgePDInput conv_l = in_l;
    conv_l.contour_bearing_deg = -16.0;
    const auto out_conv = ctrl_l.step(conv_l);
    EXPECT_TRUE(out_conv.d_term_px > 1.0);
    EXPECT_TRUE(std::abs(out_conv.yaw_dx_px) < std::abs(out_l1.yaw_dx_px));
}

PETIT_TEST(pure_yaw_edge_pd_right_angle_wall_collision_pd_and_pivot) {
    PureYawEdgePDController ctrl;

    // 1) 直道贴边舒适带（|b|<=6.5°, aw<0.18, dist<=85px）：严格 0 滑屏！
    PureYawEdgePDInput steady{};
    steady.ocean_side = OceanSide::Right;
    steady.contour_bearing_deg = 5.0;
    steady.dist_to_lane_px = 45.0;
    steady.ctrl_ocean_dist_px = 42.0;
    steady.raw_deep_ocean_ratio = 0.36;
    steady.raw_ahead_water_ratio = 0.10;
    steady.dt_s = 0.10;
    const auto out0 = ctrl.step(steady);
    EXPECT_TRUE(std::abs(out0.yaw_dx_px) < 1e-6);
    EXPECT_FALSE(out0.need_pivot);

    // 2) 突然逼近 90° 深海碰撞体（aw: 0.10 -> 0.68, b=-58°）：碰撞排斥 P+D 强向陆转出，第 1 拍不立即停步。
    PureYawEdgePDInput wall = steady;
    wall.contour_bearing_deg = -58.0;
    wall.raw_ahead_water_ratio = 0.68;
    wall.feet_water_ratio = 0.28;
    const auto out1 = ctrl.step(wall);
    EXPECT_TRUE(out1.urgent);
    EXPECT_TRUE(out1.yaw_dx_px < -25.0);
    EXPECT_TRUE(out1.d_term_px < -5.0); // 碰撞逼近 D 项产生显著向陆排斥
    EXPECT_FALSE(out1.need_pivot);
    EXPECT_TRUE(std::abs(out1.yaw_dx_px) <= ctrl.config().max_step_px + 1e-6);

    // 3) 连续第 2 拍仍贴脸深海墙 -> 触发 need_pivot 原地转出；脱墙后立刻退出 need_pivot。
    const auto out2 = ctrl.step(wall);
    EXPECT_TRUE(out2.need_pivot);
    EXPECT_TRUE(out2.yaw_dx_px < -30.0);

    PureYawEdgePDInput cleared = wall;
    cleared.contour_bearing_deg = -25.0;
    cleared.raw_ahead_water_ratio = 0.25;
    const auto out3 = ctrl.step(cleared);
    EXPECT_FALSE(out3.need_pivot);
}

PETIT_TEST(pure_yaw_edge_pd_reverse_damping_and_attenuated_grass_potential) {
    PureYawEdgePDController ctrl;

    // 1) 过零反号消振：刚从 +20° 反转到 -20° 时自动降为低增益防 S 形画龙。
    PureYawEdgePDInput p1{};
    p1.ocean_side = OceanSide::Right;
    p1.contour_bearing_deg = 20.0;
    p1.dist_to_lane_px = 45.0;
    p1.ctrl_ocean_dist_px = 42.0;
    p1.raw_deep_ocean_ratio = 0.36;
    p1.dt_s = 0.10;
    const auto o1 = ctrl.step(p1);

    PureYawEdgePDInput p2 = p1;
    p2.contour_bearing_deg = -20.0;
    const auto o2 = ctrl.step(p2);
    EXPECT_TRUE(o2.yaw_dx_px < 0.0);
    EXPECT_TRUE(std::abs(o2.yaw_dx_px) < std::abs(o1.yaw_dx_px));

    // 2) 真偏上草地（grass=0.22, aw=0.04, deep=0.20, b=-10°）：无深海墙，软势场全额拉海 (> +12px)。
    PureYawEdgePDController ctrl_g;
    PureYawEdgePDInput grass = p1;
    grass.contour_bearing_deg = -10.0;
    grass.raw_deep_ocean_ratio = 0.20;
    grass.raw_ahead_water_ratio = 0.04;
    grass.inland_grass_ratio = 0.22;
    const auto o_g = ctrl_g.step(grass);
    EXPECT_TRUE(o_g.urgent);
    EXPECT_TRUE(o_g.yaw_dx_px > 12.0);
}

PETIT_TEST(pure_yaw_edge_pd_comfort_band_zero_swipe_and_low_deep_no_inland_kick) {
    PureYawEdgePDController ctrl;

    // 低深海无水墙时，即使 bearing 偶发向陆也绝不把角色踢上沙滩（被低海回归或软门控压住，不会向陆 < 0）。
    PureYawEdgePDInput low_sea{};
    low_sea.ocean_side = OceanSide::Right;
    low_sea.contour_bearing_deg = -22.0;
    low_sea.dist_to_lane_px = 50.0;
    low_sea.ctrl_ocean_dist_px = 50.0;
    low_sea.raw_deep_ocean_ratio = 0.12;
    low_sea.raw_ahead_water_ratio = 0.05;
    low_sea.feet_water_ratio = 0.40;
    low_sea.dt_s = 0.10;
    const auto out = ctrl.step(low_sea);
    EXPECT_TRUE(out.yaw_dx_px >= 0.0);

    // R132 回归：高 aw 帧后紧接低深海帧 (side=L, deep=10%, aw=8%, b=+104°)，严禁向陆猛甩，应受低海防甩海约束 (>=0 被阻断或拉海 <=0)。
    PureYawEdgePDController ctrl2;
    PureYawEdgePDInput prev_hi{};
    prev_hi.ocean_side = OceanSide::Left;
    prev_hi.contour_bearing_deg = 45.0;
    prev_hi.raw_deep_ocean_ratio = 0.40;
    prev_hi.raw_ahead_water_ratio = 0.60;
    prev_hi.dt_s = 0.10;
    (void)ctrl2.step(prev_hi);

    PureYawEdgePDInput drop_lo{};
    drop_lo.ocean_side = OceanSide::Left;
    drop_lo.contour_bearing_deg = 104.0;
    drop_lo.raw_deep_ocean_ratio = 0.10;
    drop_lo.raw_ahead_water_ratio = 0.08;
    drop_lo.feet_water_ratio = 0.0;
    drop_lo.dt_s = 0.10;
    const auto o_drop = ctrl2.step(drop_lo);
    EXPECT_TRUE(o_drop.yaw_dx_px <= 0.0);
}

PETIT_TEST(pure_yaw_edge_pd_r142_closed_loop_regressions_and_narrow_grass_corner) {
    // 1) 低深海无水墙不甩上干沙滩：deep=20%, aw=15%, b=-60° (side=R) -> 不向陆猛甩 (>= 0)。
    PureYawEdgePDController ctrl;
    PureYawEdgePDInput bay_in{};
    bay_in.ocean_side = OceanSide::Right;
    bay_in.contour_bearing_deg = -60.0;
    bay_in.dist_to_lane_px = 42.0;
    bay_in.ctrl_ocean_dist_px = 45.0;
    bay_in.raw_deep_ocean_ratio = 0.20;
    bay_in.raw_ahead_water_ratio = 0.15;
    bay_in.feet_water_ratio = 0.10;
    bay_in.dt_s = 0.10;
    const auto o_bay = ctrl.step(bay_in);
    EXPECT_TRUE(o_bay.yaw_dx_px >= 0.0);

    // 2) 白浪贴边零误甩：常态踩浪 (feet=0.35, aw=0.12, deep=0.45, dist=36px, b=0°) 保持舒适带 0 滑屏。
    PureYawEdgePDController ctrl_surf;
    PureYawEdgePDInput surf_in{};
    surf_in.ocean_side = OceanSide::Right;
    surf_in.contour_bearing_deg = 0.0;
    surf_in.dist_to_lane_px = 36.0;
    surf_in.ctrl_ocean_dist_px = 36.0;
    surf_in.raw_deep_ocean_ratio = 0.45;
    surf_in.raw_ahead_water_ratio = 0.12;
    surf_in.feet_water_ratio = 0.35;
    surf_in.dt_s = 0.10;
    const auto o_surf = ctrl_surf.step(surf_in);
    EXPECT_TRUE(std::abs(o_surf.yaw_dx_px) < 1e-6);

    // 3) 真干沙外漂主动拉回：干沙 (tidal=0) 离真深海 86px、b=4° 时温和向海拉回。
    PureYawEdgePDInput sand_in = surf_in;
    sand_in.contour_bearing_deg = 4.0;
    sand_in.ctrl_ocean_dist_px = 86.0;
    sand_in.tidal_ratio = 0.0;
    sand_in.raw_deep_ocean_ratio = 0.30;
    sand_in.feet_water_ratio = 0.0;
    const auto o_sand = ctrl_surf.step(sand_in);
    EXPECT_TRUE(o_sand.yaw_dx_px > 6.0);

    // 4) R140 粉蘑菇浅滩 90° 弯角防死锁回归（RMX3888 t=186s：tidal=34%, deep=38%, dist=130px, b=-39°, aw=31%）：
    //    必须平滑向左转出弯角 (< -12px)。
    PureYawEdgePDController ctrl_tidal;
    PureYawEdgePDInput tidal_corner{};
    tidal_corner.ocean_side = OceanSide::Right;
    tidal_corner.contour_bearing_deg = -39.0;
    tidal_corner.dist_to_lane_px = 97.0;
    tidal_corner.ctrl_ocean_dist_px = 130.0;
    tidal_corner.tidal_ratio = 0.34;
    tidal_corner.raw_deep_ocean_ratio = 0.38;
    tidal_corner.raw_ahead_water_ratio = 0.31;
    tidal_corner.feet_water_ratio = 0.0;
    tidal_corner.dt_s = 0.10;
    const auto o_tc = ctrl_tidal.step(tidal_corner);
    EXPECT_TRUE(o_tc.yaw_dx_px < -12.0);

    // 5) 远距预瞄提前入弯：前方 90° 内弯 (pb=-62°, b=-14°, deep=40%, aw=26%) 提前给出平滑左转 (< -12px)。
    PureYawEdgePDController ctrl_prev;
    PureYawEdgePDInput prev_in{};
    prev_in.ocean_side = OceanSide::Right;
    prev_in.contour_bearing_deg = -14.0;
    prev_in.preview_bearing_deg = -62.0;
    prev_in.dist_to_lane_px = 50.0;
    prev_in.ctrl_ocean_dist_px = 60.0;
    prev_in.tidal_ratio = 0.25;
    prev_in.raw_deep_ocean_ratio = 0.40;
    prev_in.raw_ahead_water_ratio = 0.26;
    prev_in.dt_s = 0.10;
    const auto o_prev = ctrl_prev.step(prev_in);
    EXPECT_TRUE(o_prev.yaw_dx_px < -12.0);

    // 6) R140 实机卡死序列闭环仿真（RMX3888 t=309s..441s 窄滩草角：side=L, deep=48~54%, aw=56~78%, grass=8~15%）：
    //    每一拍都必须坚决向右转出直角 (> +20px)，绝不能再出现一帧反拉向左 (< 0) 把角色按进深海碰撞体！
    PureYawEdgePDController ctrl_r140;
    struct Sample { double deep, aw, b, pb, grass; };
    const Sample seq[] = {
        {0.48, 0.71,  97.0,  92.0, 0.08},
        {0.54, 0.70,  86.0,  85.0, 0.10},
        {0.44, 0.78, 106.0,  83.0, 0.12},
        {0.54, 0.72, 112.0, 107.0, 0.15},
        {0.36, 0.56,  32.0,  45.0, 0.08},
    };
    for (int i = 0; i < 5; ++i) {
        PureYawEdgePDInput s_in{};
        s_in.ocean_side = OceanSide::Left;
        s_in.raw_deep_ocean_ratio = seq[i].deep;
        s_in.raw_ahead_water_ratio = seq[i].aw;
        s_in.contour_bearing_deg = seq[i].b;
        s_in.preview_bearing_deg = seq[i].pb;
        s_in.inland_grass_ratio = seq[i].grass;
        s_in.ctrl_ocean_dist_px = 48.0;
        s_in.dist_to_lane_px = 16.0;
        s_in.dt_s = 0.10;
        const auto so = ctrl_r140.step(s_in);
        EXPECT_TRUE(so.yaw_dx_px > 20.0);
        if (i >= 1 && i <= 3) {
            EXPECT_TRUE(so.need_pivot);
        }
    }
}

PETIT_TEST(pure_yaw_edge_pd_outer_convex_preview_soft_deadzone_and_slow_frame_memory) {
    // 1) 外弯凸角前瞻（pb 向海 +56°, b=0°, aw=0.08）：高速巡航提前向海跟弯防飘上干沙，L/R 严格对称。
    PureYawEdgePDController ctrl_r;
    PureYawEdgePDController ctrl_l;
    PureYawEdgePDInput out_r{};
    out_r.ocean_side = OceanSide::Right;
    out_r.contour_bearing_deg = 0.0;
    out_r.preview_bearing_deg = 56.0;
    out_r.dist_to_lane_px = 40.0;
    out_r.ctrl_ocean_dist_px = 40.0;
    out_r.raw_deep_ocean_ratio = 0.36;
    out_r.raw_ahead_water_ratio = 0.08;
    out_r.dt_s = 0.10;

    PureYawEdgePDInput out_l = out_r;
    out_l.ocean_side = OceanSide::Left;
    out_l.preview_bearing_deg = -56.0;

    const auto res_r = ctrl_r.step(out_r);
    const auto res_l = ctrl_l.step(out_l);
    EXPECT_TRUE(res_r.yaw_dx_px > 5.0);
    EXPECT_TRUE(res_l.yaw_dx_px < -5.0);
    EXPECT_TRUE(std::abs(res_r.yaw_dx_px + res_l.yaw_dx_px) < 1e-6);

    // 2) C0 软死区防 ±6.5° 边界阶跃跳变：7.0° 仅微小平滑过渡，绝不突跳 >= 4px。
    PureYawEdgePDController ctrl_dz;
    PureYawEdgePDInput dz = out_r;
    dz.preview_bearing_deg = 0.0;
    dz.contour_bearing_deg = 6.5;
    EXPECT_TRUE(std::abs(ctrl_dz.step(dz).yaw_dx_px) < 1e-6);
    dz.contour_bearing_deg = 7.2;
    const auto dz_edge = ctrl_dz.step(dz);
    EXPECT_TRUE(std::abs(dz_edge.yaw_dx_px) < 3.1);

    // 3) 慢帧记忆保持（dt_s = 0.45s < fresh_window_s=0.65s）：第 2 拍贴墙仍累积 wall_pivot_streak_。
    PureYawEdgePDController ctrl_slow;
    PureYawEdgePDInput w = out_r;
    w.contour_bearing_deg = -60.0;
    w.preview_bearing_deg = -60.0;
    w.raw_ahead_water_ratio = 0.66;
    w.dt_s = 0.10;
    EXPECT_FALSE(ctrl_slow.step(w).need_pivot);
    w.dt_s = 0.45;
    EXPECT_TRUE(ctrl_slow.step(w).need_pivot);

    // 4) 窄湾低深海凹角防顶墙（deep=0.18, aw=0.30, b=-55°, side=R）：必须触发平滑向陆滑边排斥 (< -12px)。
    PureYawEdgePDController ctrl_cove;
    PureYawEdgePDInput cove{};
    cove.ocean_side = OceanSide::Right;
    cove.contour_bearing_deg = -55.0;
    cove.dist_to_lane_px = 45.0;
    cove.ctrl_ocean_dist_px = 45.0;
    cove.raw_deep_ocean_ratio = 0.18;
    cove.raw_ahead_water_ratio = 0.30;
    cove.dt_s = 0.10;
    EXPECT_TRUE(ctrl_cove.step(cove).yaw_dx_px < -12.0);
}

PETIT_TEST(pure_yaw_edge_pd_convex_cape_hysteresis_and_tidal_flat_no_pingpong) {
    // 1) 宽浅滩凸角 Point A -> Point B 复现（side=L/R 严格镜像）：
    //    Point A 顶深海墙 (deep=0.38, tidal=0.53, aw=0.55) 排斥转出后，下一帧落到 Point B
    //    (deep=0.186, tidal=0.58, aw=0.06, grass=0.148, b=+8°/-8°)：绝不得被 u_ocean+u_grass 反拉回原海墙！
    PureYawEdgePDController ctrl_l;
    PureYawEdgePDController ctrl_r;
    PureYawEdgePDInput wall_l{};
    wall_l.ocean_side = OceanSide::Left;
    wall_l.contour_bearing_deg = 65.0;
    wall_l.raw_deep_ocean_ratio = 0.38;
    wall_l.tidal_ratio = 0.53;
    wall_l.raw_ahead_water_ratio = 0.55;
    wall_l.ctrl_ocean_dist_px = 40.0;
    wall_l.dist_to_lane_px = 20.0;
    wall_l.dt_s = 0.10;

    PureYawEdgePDInput wall_r = wall_l;
    wall_r.ocean_side = OceanSide::Right;
    wall_r.contour_bearing_deg = -65.0;

    const auto a_l = ctrl_l.step(wall_l);
    const auto a_r = ctrl_r.step(wall_r);
    EXPECT_TRUE(a_l.yaw_dx_px > 20.0);
    EXPECT_TRUE(a_r.yaw_dx_px < -20.0);
    EXPECT_TRUE(std::abs(a_l.yaw_dx_px + a_r.yaw_dx_px) < 1e-6);

    PureYawEdgePDInput ptb_l{};
    ptb_l.ocean_side = OceanSide::Left;
    ptb_l.contour_bearing_deg = 8.0;
    ptb_l.raw_deep_ocean_ratio = 0.186;
    ptb_l.tidal_ratio = 0.58;
    ptb_l.raw_ahead_water_ratio = 0.06;
    ptb_l.inland_grass_ratio = 0.148;
    ptb_l.ctrl_ocean_dist_px = 50.0;
    ptb_l.dist_to_lane_px = 25.0;
    ptb_l.dt_s = 0.10;

    PureYawEdgePDInput ptb_r = ptb_l;
    ptb_r.ocean_side = OceanSide::Right;
    ptb_r.contour_bearing_deg = -8.0;

    const auto b_l = ctrl_l.step(ptb_l);
    const auto b_r = ctrl_r.step(ptb_r);
    EXPECT_TRUE(b_l.yaw_dx_px >= 0.0);
    EXPECT_TRUE(b_r.yaw_dx_px <= 0.0);
    EXPECT_TRUE(std::abs(b_l.yaw_dx_px + b_r.yaw_dx_px) < 1e-6);

    // 2) 干沙滩凸角（tidal=0）过墙防回弹迟滞：排斥海墙后刚转清 (deep=0.20, grass=0.14, aw=0.06)
    //    首段向海反拉必须温和限幅 (<= 8px)，避免 0.4s 内猛拉回原墙；迟滞窗过期后恢复全额贴海 (> 12px)。
    PureYawEdgePDController ctrl_dry;
    PureYawEdgePDInput dry_wall = wall_l;
    dry_wall.tidal_ratio = 0.0;
    EXPECT_TRUE(ctrl_dry.step(dry_wall).yaw_dx_px > 20.0);

    PureYawEdgePDInput dry_post{};
    dry_post.ocean_side = OceanSide::Left;
    dry_post.contour_bearing_deg = 0.0;
    dry_post.raw_deep_ocean_ratio = 0.20;
    dry_post.tidal_ratio = 0.0;
    dry_post.raw_ahead_water_ratio = 0.06;
    dry_post.inland_grass_ratio = 0.14;
    dry_post.ctrl_ocean_dist_px = 50.0;
    dry_post.dist_to_lane_px = 30.0;
    dry_post.dt_s = 0.10;
    const auto dry_hold_out = ctrl_dry.step(dry_post);
    EXPECT_TRUE(dry_hold_out.yaw_dx_px >= -8.0 - 1e-6);

    // 迟滞窗口（1.6s）自然衰减结束后，恢复完整贴海回归拉力防漂上内陆。
    PureYawEdgePDOutput dry_after{};
    for (int k = 0; k < 20; ++k) {
        dry_after = ctrl_dry.step(dry_post);
    }
    EXPECT_TRUE(dry_after.yaw_dx_px < -12.0);

    // 3) reset() + notify_wall_escape(2.0) 在首次绑定海侧时必须保留迟滞窗，
    //    但一旦真逼近失海 (deep=0.10) 或高草 (grass=0.26) 必须立即解除迟滞、强力回海。
    PureYawEdgePDController ctrl_post_slide;
    ctrl_post_slide.reset();
    ctrl_post_slide.notify_wall_escape(2.0);
    const auto post_slide_out = ctrl_post_slide.step(dry_post);
    EXPECT_TRUE(post_slide_out.yaw_dx_px >= -8.0 - 1e-6);

    PureYawEdgePDController ctrl_safe;
    ctrl_safe.reset();
    ctrl_safe.notify_wall_escape(2.0);
    PureYawEdgePDInput danger = dry_post;
    danger.raw_deep_ocean_ratio = 0.10;
    danger.inland_grass_ratio = 0.26;
    const auto danger_out = ctrl_safe.step(danger);
    EXPECT_TRUE(danger_out.yaw_dx_px < -18.0);
}

PETIT_TEST(pier_phase1_truly_clear_allows_tail_behind_feet_and_blocks_front_or_side) {
    petit::PierObstacleState tail_behind{};
    tail_behind.total_px = 9500;
    tail_behind.ahead_px = 800;
    tail_behind.side_front_px = 400;
    tail_behind.near_feet_px = 300;
    tail_behind.under_feet_px = 0;
    tail_behind.pier_top_y_720 = 460.0;
    tail_behind.pier_bottom_y_720 = 660.0;
    tail_behind.pier_right_x_720 = 420.0;

    const auto d_ok = petit::evaluate_pier_phase1_step(
        OceanSide::Left, tail_behind, /*prev_shifting_inland=*/false, /*seen_pier_beside=*/true, 1.2, 0);
    EXPECT_TRUE(d_ok.pier_visibly_behind);
    EXPECT_TRUE(petit::is_pier_phase1_truly_clear(d_ok, tail_behind, 1500, 5000));

    // 侧前仍有木斜坡残留时严禁提前放行。
    auto side_blocked = tail_behind;
    side_blocked.side_front_px = 1800;
    EXPECT_FALSE(petit::is_pier_phase1_truly_clear(d_ok, side_blocked, 1500, 5000));

    // 脚底仍踩板时严禁提前放行。
    auto feet_blocked = tail_behind;
    feet_blocked.under_feet_px = 900;
    EXPECT_FALSE(petit::is_pier_phase1_truly_clear(d_ok, feet_blocked, 1500, 5000));

    // 桥体仍高悬屏幕上半部（top_y < 420）且 total_px 超 5k 时严禁提前放行。
    auto still_high = tail_behind;
    still_high.pier_top_y_720 = 360.0;
    EXPECT_FALSE(petit::is_pier_phase1_truly_clear(d_ok, still_high, 1500, 5000));
}

PETIT_TEST(PierPhase1MaxBlindInlandBudgetNoCliffCollapseAndGiantDock) {
    // 1. 幻歆岛 180k 超大码头仍在主体且开阔零草/零雪沙滩时给足 12.0s 防止贴护栏横移后在 8.2s 被腰斩；
    //    常规 25k/8k 大码头仍保持 8.0s，防止 6.4s 断崖跌落。
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/true, /*saw_giant_dock=*/true, 2.4, 5.5, 180000, 0.40, 0.0, 0.0),
                12.0, 1e-6);
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/true, /*saw_giant_dock=*/true, 2.4, 5.5, 25000, 0.15, 0.05, 0.0),
                8.0, 1e-6);
    // 2. 大码头清桥尾部（pier 跌至 8k < 12k 且沙滩占比暂低至 0.05），只要草/雪安全绝不断崖跌回 2.8s。
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/true, /*saw_giant_dock=*/true, 2.4, 5.5, 8000, 0.05, 0.10, 0.0),
                8.0, 1e-6);
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/true, /*saw_giant_dock=*/false, 2.4, 5.5, 8000, 0.05, 0.10, 0.0),
                5.5, 1e-6);
    // 3. 一旦草/雪占比达到 >=25%，立刻收紧保护，禁止放宽盲区深入内陆。
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/true, /*saw_giant_dock=*/true, 2.4, 5.5, 8000, 0.05, 0.28, 0.0),
                2.8, 1e-6);
    // 4. 常规小码头与极小残余维持严格 2.8s / 2.2s 预算。
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/false, /*saw_giant_dock=*/false, 2.4, 5.5, 6000, 0.30, 0.0, 0.0),
                2.8, 1e-6);
    EXPECT_NEAR(petit::compute_pier_phase1_max_blind_inland_s(
                    /*saw_wide_pier=*/false, /*saw_giant_dock=*/false, 2.4, 5.5, 1000, 0.30, 0.0, 0.0),
                2.2, 1e-6);
}

PETIT_TEST(PierPhase1MovedPastUnlocksGrassEdgeWideDockWithoutInlandDeadlock) {
    // 复现幻歆岛 v2 Round 2 t=95.85s 现场：hug_grass_edge 将 inland_moved_s 冻结在 0.40s (<0.60s)，
    // 但已前推 >=1.60s 且码头像素清零 (pier=0k) -> 必须立即放行转入 Phase 2 归岸，绝不死锁冲进草坪！
    EXPECT_TRUE(petit::has_pier_phase1_moved_past(
        /*saw_wide_pier=*/true, /*forward_s=*/2.0, /*inland_moved_s=*/0.40,
        /*phase1_step_count=*/6, /*pier_total_px=*/0, /*pier_visibly_behind=*/false));
    // 桥体已完整甩在脚后且 <3500px 时同样解锁。
    EXPECT_TRUE(petit::has_pier_phase1_moved_past(
        /*saw_wide_pier=*/true, /*forward_s=*/1.8, /*inland_moved_s=*/0.35,
        /*phase1_step_count=*/5, /*pier_total_px=*/2400, /*pier_visibly_behind=*/true));
    // 码头仍大量残留且未甩在脚后时，绝不因前推提前放行。
    EXPECT_FALSE(petit::has_pier_phase1_moved_past(
        /*saw_wide_pier=*/true, /*forward_s=*/2.5, /*inland_moved_s=*/0.40,
        /*phase1_step_count=*/8, /*pier_total_px=*/6000, /*pier_visibly_behind=*/false));
    // 前推不足 1.60s 且陆移不足 0.60s 时仍继续绕行，防单帧漏检闪清。
    EXPECT_FALSE(petit::has_pier_phase1_moved_past(
        /*saw_wide_pier=*/true, /*forward_s=*/1.2, /*inland_moved_s=*/0.40,
        /*phase1_step_count=*/4, /*pier_total_px=*/0, /*pier_visibly_behind=*/false));
    // 经典宽码头路径（前推 >=1.10s 且陆移 >=0.60s）保持放行。
    EXPECT_TRUE(petit::has_pier_phase1_moved_past(
        /*saw_wide_pier=*/true, /*forward_s=*/1.15, /*inland_moved_s=*/0.65,
        /*phase1_step_count=*/4, /*pier_total_px=*/4000, /*pier_visibly_behind=*/false));
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_coastal_smooth_yaw] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
