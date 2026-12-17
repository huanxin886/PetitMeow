#include "test_framework.hpp"

#include <cmath>
#include <iostream>

#include "petit/coastal/smooth_turn_servo.hpp"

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
