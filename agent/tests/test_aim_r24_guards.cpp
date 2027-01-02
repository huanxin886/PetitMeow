#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "tasks/fishing/aim/aim_r24_guards.hpp"

namespace {

using namespace petit;

PETIT_TEST(R24_OriginAnchorGuard_SmoothFollowAndRejectFarJump) {
    AimOriginAnchorGuard guard(Point{600, 320});
    EXPECT_TRUE(guard.has_anchor());
    EXPECT_EQ(guard.anchor().x, 600);
    EXPECT_EQ(guard.anchor().y, 320);

    // 41.2px <= 65px：平滑跟随更新
    EXPECT_TRUE(guard.try_follow(Point{640, 330}, 1.0));
    EXPECT_EQ(guard.anchor().x, 640);
    EXPECT_EQ(guard.anchor().y, 330);

    // 恰好 65px 边界：允许跟随
    EXPECT_TRUE(guard.try_follow(Point{705, 330}, 1.0));
    EXPECT_EQ(guard.anchor().x, 705);

    // > 65px（66px 与 133px 邻鱼跳变）：拒绝污染锚点
    EXPECT_FALSE(guard.try_follow(Point{771, 330}, 1.0));
    EXPECT_EQ(guard.anchor().x, 705);
    EXPECT_FALSE(guard.try_follow(Point{572, 290}, 1.0));
    EXPECT_EQ(guard.anchor().x, 705);
    EXPECT_EQ(guard.anchor().y, 330);

    // 1080p（scale=1.5）下按比例缩放：97px <= 97.5px 放行，100px > 97.5px 拦截
    AimOriginAnchorGuard guard_1080(Point{900, 480});
    EXPECT_TRUE(guard_1080.try_follow(Point{997, 480}, 1.5));
    EXPECT_EQ(guard_1080.anchor().x, 997);
    EXPECT_FALSE(guard_1080.try_follow(Point{1097, 480}, 1.5));
    EXPECT_EQ(guard_1080.anchor().x, 997);
    EXPECT_NEAR(guard_1080.dist_720(Point{1042, 480}, 1.5), 30.0, 1e-6);
}

PETIT_TEST(R24_EffectiveMatchRadius_CapsAt68WhenBobberOccludesFish) {
    // 远离鱼身 (>45px)：保留原有按状态放宽机制
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, false, true, 0, 90.0}),
                88.0, 1e-6);
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, false, true, 2, 90.0}),
                165.0, 1e-6);
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, true, true, 2, 90.0}),
                75.0, 1e-6);

    // 白圈压鱼遮挡高发区 (<=45px)：严禁在 fish_miss_ticks>=2 时放大至 165px，严格封顶 68px
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, false, true, 3, 45.0}),
                68.0, 1e-6);
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, false, false, 5, 18.0}),
                68.0, 1e-6);
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, true, true, 0, 22.0}),
                68.0, 1e-6);
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, false, true, 0, 27.0}),
                68.0, 1e-6);

    // 刚好超出 45px 遮挡区 -> 恢复原半径
    EXPECT_NEAR(effective_aim_match_radius_720(AimMatchRadiusInput{
                    false, true, false, true, 2, 46.0}),
                165.0, 1e-6);
}

PETIT_TEST(R24_FirstLiveSnap_SelectEnforcesPred120HardLimit) {
    const Point pred_pt{600, 300};
    const Point bob_pt{520, 300};

    FishShadow far_neighbor{};
    far_neighbor.cx = 470; // 距 bob 仅 50px，但距 pred 130px (> 120px)
    far_neighbor.cy = 300;

    FishShadow orig_fish{};
    orig_fish.cx = 640; // 距 bob 120px (<=215)，距 pred 40px (<=120)
    orig_fish.cy = 300;

    // 仅有 >120px 邻鱼时必须拒绝，杜绝跨鱼跳锁
    const auto rejected = select_first_live_snap_fish(
        {far_neighbor}, pred_pt, bob_pt, /*bobber_is_hit=*/false, /*bobber_is_miss=*/true, 1.0);
    EXPECT_FALSE(rejected.has_value());

    // 邻鱼离浮标更近但超 d_pred=120，原鱼在 120px 内 -> 必须选中原鱼
    const auto picked = select_first_live_snap_fish(
        {far_neighbor, orig_fish}, pred_pt, bob_pt, /*bobber_is_hit=*/false, /*bobber_is_miss=*/true, 1.0);
    EXPECT_TRUE(picked.has_value());
    EXPECT_EQ(picked->cx, 640);

    // 恰好 120px 边界通过，121px 拒绝
    FishShadow edge_ok{};
    edge_ok.cx = 720;
    edge_ok.cy = 300;
    FishShadow edge_out{};
    edge_out.cx = 721;
    edge_out.cy = 300;
    EXPECT_TRUE(select_first_live_snap_fish({edge_ok}, pred_pt, bob_pt, false, true, 1.0).has_value());
    EXPECT_FALSE(select_first_live_snap_fish({edge_out}, pred_pt, bob_pt, false, true, 1.0).has_value());
}

PETIT_TEST(R24_SolidOriginProtection_ClampExempt_AndRelocateGuard) {
    // 1. solid >= 0.88 距原锚 <= 68px 放行（哪怕 pred 已被邻鱼污染到 130px）
    const double d_anchor_near = compute_solid_anchor_dist_720(130.0, 27.0, /*origin_fresh=*/true);
    EXPECT_NEAR(d_anchor_near, 27.0, 1e-6);
    EXPECT_TRUE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.96, 2.0, 12.0, d_anchor_near, true}));
    EXPECT_TRUE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.88, 12.0, 12.0, 68.0, true}));

    // 2. 距空水 > 68px 严格拒放，绝不盲抛空水
    EXPECT_FALSE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.97, 1.0, 12.0, 80.0, true}));
    EXPECT_FALSE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.97, 1.0, 12.0, 69.0, true}));
    EXPECT_FALSE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.87, 1.0, 12.0, 20.0, true}));
    EXPECT_FALSE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.95, 13.0, 12.0, 20.0, true}));
    EXPECT_FALSE(should_protect_solid_on_origin(AimSolidOriginProtectInput{
        true, true, true, 0.95, 1.0, 12.0, 20.0, false}));

    // 3. 外层 allow_clamp_check：高置信实线距原锚 <=68px 豁免 clamped，空水 >80px 照常检查
    EXPECT_FALSE(should_allow_clamp_check(AimClampCheckInput{
        true, true, true, 0.96, /*approx_d_720=*/104.0, /*d_bob_to_origin_720=*/27.0, true}));
    EXPECT_TRUE(should_allow_clamp_check(AimClampCheckInput{
        true, true, true, 0.96, /*approx_d_720=*/104.0, /*d_bob_to_origin_720=*/81.0, true}));
    EXPECT_TRUE(should_allow_clamp_check(AimClampCheckInput{
        false, false, true, 0.96, /*approx_d_720=*/20.0, /*d_bob_to_origin_720=*/20.0, true}));

    // 4. v037 实线防邻鱼覆写 tracker：白圈距原锚 <=55 且 solid>=0.85，拒覆写 >85px 外邻鱼
    EXPECT_TRUE(should_block_relocate_overwrite(AimRelocateGuardInput{
        true, 0.85, 55.0, 86.0, true}));
    EXPECT_FALSE(should_block_relocate_overwrite(AimRelocateGuardInput{
        true, 0.85, 55.0, 85.0, true}));
    EXPECT_FALSE(should_block_relocate_overwrite(AimRelocateGuardInput{
        true, 0.84, 20.0, 120.0, true}));
    EXPECT_FALSE(should_block_relocate_overwrite(AimRelocateGuardInput{
        true, 0.95, 56.0, 120.0, true}));
}

PETIT_TEST(R24_KnobRedEarlyAbort_AndDraggedRedPullbackCoords) {
    // Red-1 砖角无效拉杆早退：>=0.14s 且下降不足 60px -> 早退；下降 >60px（正在脱红）-> 不早退
    EXPECT_FALSE(should_early_abort_knob_red_rescue(0.10, 595, 598));
    EXPECT_TRUE(should_early_abort_knob_red_rescue(0.14, 592, 598));
    EXPECT_TRUE(should_early_abort_knob_red_rescue(0.16, 538, 598));
    EXPECT_FALSE(should_early_abort_knob_red_rescue(0.16, 537, 598));

    // Red-2 近鱼拖红内收计划：prev_bobber 距鱼 8.94px (<=35px), stick=(-100,-30) (r=104.4>=45)
    DraggedRedPullbackInput in{};
    in.dragged_into_red = true;
    in.already_tried = false;
    in.reticle_ever_seen = true;
    in.has_prev_bobber = true;
    in.prev_bobber = Point{599, 369};
    in.pred_fish_x = 595.0;
    in.pred_fish_y = 361.0;
    in.stick_x = -100.0;
    in.stick_y = -30.0;
    in.cast_pt = Point{1132, 526};
    in.scale = 1.0;
    in.safe_x0 = 0;
    in.safe_y0 = 0;
    in.safe_x1 = 1279;
    in.safe_y1 = 719;

    const DraggedRedPullbackPlan plan = compute_dragged_red_pullback(in);
    EXPECT_TRUE(plan.should_pullback);
    EXPECT_NEAR(plan.next_stick_x, -78.0, 1e-6);
    EXPECT_NEAR(plan.next_stick_y, -23.4, 1e-6);
    EXPECT_EQ(plan.target_ax, 1054);
    EXPECT_EQ(plan.target_ay, 503);

    auto tried_in = in;
    tried_in.already_tried = true;
    EXPECT_FALSE(compute_dragged_red_pullback(tried_in).should_pullback);

    auto far_fish_in = in;
    far_fish_in.prev_bobber = Point{640, 361}; // 距鱼 45px > 35px
    EXPECT_FALSE(compute_dragged_red_pullback(far_fish_in).should_pullback);

    auto shallow_stick_in = in;
    shallow_stick_in.stick_x = -30.0;
    shallow_stick_in.stick_y = -20.0; // r=36.05 < 45
    EXPECT_FALSE(compute_dragged_red_pullback(shallow_stick_in).should_pullback);
}

PETIT_TEST(ShiftLeft_FirstJumpGlideGuard_BlocksPremature400msKillAndAllowsDeadStop) {
    EXPECT_TRUE(should_guard_first_jump_glide(FirstJumpGlideGuardInput{
        /*fast_jump_done=*/true,
        /*first_jump_was_clipped=*/true,
        /*elapsed_since_first_jump_s=*/0.40,
        /*glide_guard_s=*/0.50,
        /*last_bobber_step_720=*/5.0,
    }));
    EXPECT_FALSE(should_guard_first_jump_glide(FirstJumpGlideGuardInput{
        true, true, 0.52, 0.50, 2.0}));
    EXPECT_TRUE(should_guard_first_jump_glide(FirstJumpGlideGuardInput{
        true, true, 0.58, 0.50, 18.0}));
    EXPECT_FALSE(should_guard_first_jump_glide(FirstJumpGlideGuardInput{
        true, true, 0.70, 0.50, 18.0}));
    EXPECT_FALSE(should_guard_first_jump_glide(FirstJumpGlideGuardInput{
        true, false, 0.25, 0.50, 5.0}));
}

PETIT_TEST(ShiftLeft_DraggedRedPullback_PrefersRecentSolidStickOverFakeVelocity) {
    DraggedRedPullbackInput in{};
    in.dragged_into_red = true;
    in.already_tried = false;
    in.reticle_ever_seen = true;
    in.has_prev_bobber = true;
    in.prev_bobber = Point{472, 280};
    in.pred_fish_x = 499.0;
    in.pred_fish_y = 319.0;
    in.stick_x = -12.0;
    in.stick_y = -25.0;
    in.cast_pt = Point{1132, 526};
    in.scale = 1.0;
    in.safe_x0 = 0;
    in.safe_y0 = 0;
    in.safe_x1 = 1279;
    in.safe_y1 = 719;
    in.has_recent_solid_stick = true;
    in.recent_solid_sx = -27.0;
    in.recent_solid_sy = -49.0;

    const DraggedRedPullbackPlan plan = compute_dragged_red_pullback(in);
    EXPECT_TRUE(plan.should_pullback);
    EXPECT_NEAR(plan.next_stick_x, -27.0, 1e-6);
    EXPECT_NEAR(plan.next_stick_y, -49.0, 1e-6);
    EXPECT_EQ(plan.target_ax, 1105);
    EXPECT_EQ(plan.target_ay, 477);
}

PETIT_TEST(ShiftLeft_V040DashedNearSample_BlocksStaleAndSettlingKills) {
    V040DashedNearSampleInput base{};
    base.is_miss_state = true;
    base.reticle_solid_verified = false;
    base.ever_saw_real_fish = true;
    base.jump_settling = false;
    base.ai_used = true;
    base.ai_label_is_miss = true;
    base.eff_p_solid = 0.0;
    base.d_body_720 = 12.0;
    base.elapsed_since_reticle_s = 0.85;

    EXPECT_TRUE(is_v040_dashed_near_sample(base));

    auto no_live = base;
    no_live.ever_saw_real_fish = false;
    EXPECT_FALSE(is_v040_dashed_near_sample(no_live));

    auto settling = base;
    settling.jump_settling = true;
    EXPECT_FALSE(is_v040_dashed_near_sample(settling));

    auto too_early = base;
    too_early.elapsed_since_reticle_s = 0.35;
    EXPECT_FALSE(is_v040_dashed_near_sample(too_early));

    auto too_far = base;
    too_far.d_body_720 = 32.0;
    EXPECT_FALSE(is_v040_dashed_near_sample(too_far));

    // 顶边饱和：横向长轴 (|dy|<=32) 且高置信 (>=0.95) -> base+14 (76px)；
    // 椭圆短轴内对角 (|dy|<=45) 且极高置信 (>=0.97) -> base+8 (70px)；
    // 超出椭圆短轴 (dy=64) 或中置信严格守住 base (62px)。
    EXPECT_NEAR(resolve_edge_saturated_solid_max_dist_720(62.0, 0.99, 20.0), 76.0, 1e-6);
    EXPECT_NEAR(resolve_edge_saturated_solid_max_dist_720(62.0, 0.99, 44.0), 70.0, 1e-6);
    EXPECT_NEAR(resolve_edge_saturated_solid_max_dist_720(62.0, 0.95, 44.0), 62.0, 1e-6);
    EXPECT_NEAR(resolve_edge_saturated_solid_max_dist_720(62.0, 0.98, 64.0), 62.0, 1e-6);
    EXPECT_NEAR(resolve_edge_saturated_solid_max_dist_720(62.0, 0.88, 20.0), 62.0, 1e-6);

    // 首帧平移重标定收口判据（Run 59 回归）
    FirstLiveSnapCloseInput snap_in{};
    snap_in.fast_damped_first_jump = true;
    snap_in.matched_this_frame = false;
    snap_in.bobber_is_hit = false;
    snap_in.ever_saw_real_fish = false;
    snap_in.d_bob_to_pred_720 = 1.0;
    snap_in.elapsed_since_reticle_s = 0.20;
    snap_in.retry_window_s = 0.55;
    EXPECT_FALSE(should_close_first_live_snap(snap_in));

    auto snap_hit = snap_in;
    snap_hit.bobber_is_hit = true;
    EXPECT_TRUE(should_close_first_live_snap(snap_hit));

    auto snap_seen = snap_in;
    snap_seen.ever_saw_real_fish = true;
    EXPECT_TRUE(should_close_first_live_snap(snap_seen));

    auto snap_expired = snap_in;
    snap_expired.elapsed_since_reticle_s = 0.60;
    EXPECT_TRUE(should_close_first_live_snap(snap_expired));

    // Run 64 回归：全程未见实时鱼影且准星为虚线 Miss 时保留镜头平移重锁通路
    EXPECT_TRUE(should_use_first_snap_camera_shift_path(true, false, false, true));
    EXPECT_FALSE(should_use_first_snap_camera_shift_path(true, false, true, true));
    EXPECT_FALSE(should_use_first_snap_camera_shift_path(true, false, false, false));
    EXPECT_FALSE(should_allow_camera_shift_near_pred(false, true, 0, 0, 0.05));
    EXPECT_TRUE(should_allow_camera_shift_near_pred(false, true, 0, 1, 0.05));
    EXPECT_TRUE(should_allow_camera_shift_near_pred(false, true, 0, 0, 0.16));
    EXPECT_FALSE(should_allow_camera_shift_near_pred(true, true, 1, 3, 0.30));

    // Run 66 回归：实线二阶段收心满额后在途/滑行等待停稳
    EXPECT_TRUE(should_wait_verify2_nudge_settle(2, false, 18.0, 16.0, 2, 7, 1.2, 0));
    EXPECT_TRUE(should_wait_verify2_nudge_settle(2, true, 22.0, 16.0, 2, 7, 1.2, 1));
    EXPECT_FALSE(should_wait_verify2_nudge_settle(2, true, 6.0, 16.0, 2, 7, 1.2, 0));
    EXPECT_FALSE(should_wait_verify2_nudge_settle(0, false, 22.0, 16.0, 2, 7, 1.2, 0));
    EXPECT_FALSE(should_wait_verify2_nudge_settle(2, false, 22.0, 16.0, 2, 7, 1.2, 4));
    EXPECT_FALSE(should_wait_verify2_nudge_settle(2, false, 22.0, 16.0, 6, 7, 1.2, 0));
    EXPECT_FALSE(should_wait_verify2_nudge_settle(2, false, 22.0, 16.0, 2, 7, 0.15, 0));

    // Run 75 回归：摇杆顶边 2 次早停，未顶边放宽至 4 次重锚收心
    EXPECT_TRUE(should_abort_verify2_far_release(2, true, 1.5));
    EXPECT_FALSE(should_abort_verify2_far_release(1, true, 1.5));
    EXPECT_FALSE(should_abort_verify2_far_release(2, false, 1.5));
    EXPECT_FALSE(should_abort_verify2_far_release(3, false, 1.5));
    EXPECT_TRUE(should_abort_verify2_far_release(4, false, 1.5));
    EXPECT_TRUE(should_abort_verify2_far_release(1, false, 0.20));

    // Run 76 回归：顶边饱和高置信实线滑行等待停稳
    EXPECT_TRUE(should_wait_verify2_edge_solid_settle(24.0, 16.0, 0, 7, 1.4, 0));
    EXPECT_FALSE(should_wait_verify2_edge_solid_settle(8.0, 16.0, 0, 7, 1.4, 0));
    EXPECT_FALSE(should_wait_verify2_edge_solid_settle(24.0, 16.0, 0, 7, 1.4, 4));
    EXPECT_FALSE(should_wait_verify2_edge_solid_settle(24.0, 16.0, 6, 7, 1.4, 0));
    EXPECT_FALSE(should_wait_verify2_edge_solid_settle(24.0, 16.0, 0, 7, 0.15, 0));
}

PETIT_TEST(Redline_Run78_EstimateAimCameraFeet_AndCastCancelCoordDefault) {
    // 1. Run 78 坐标系隔离铁律：进瞄前后镜头平移 <= 240px@720p 精确平移补偿；> 240px 必须返回 nullopt，严禁静默回退旧脚位。
    {
        const auto ok_720 = estimate_aim_camera_feet(Point{640, 420}, Point{700, 300}, Point{520, 340}, 1.0);
        EXPECT_TRUE(ok_720.has_value());
        EXPECT_NEAR(ok_720->x, 460.0, 1e-6);
        EXPECT_NEAR(ok_720->y, 460.0, 1e-6);

        // 恰好 240px 边界通过，241px 严格拒绝
        EXPECT_TRUE(estimate_aim_camera_feet(Point{640, 420}, Point{700, 300}, Point{460, 300}, 1.0).has_value());
        EXPECT_FALSE(estimate_aim_camera_feet(Point{640, 420}, Point{700, 300}, Point{459, 300}, 1.0).has_value());

        // 1080p (scale=1.5)：360px 边界通过，362px 严格拒绝
        const auto ok_1080 = estimate_aim_camera_feet(Point{960, 630}, Point{1050, 450}, Point{690, 450}, 1.5);
        EXPECT_TRUE(ok_1080.has_value());
        EXPECT_NEAR(ok_1080->x, 600.0, 1e-6);
        EXPECT_FALSE(estimate_aim_camera_feet(Point{960, 630}, Point{1050, 450}, Point{688, 450}, 1.5).has_value());

        // 无效输入（零坐标）拒绝
        EXPECT_FALSE(estimate_aim_camera_feet(Point{0, 420}, Point{700, 300}, Point{680, 300}, 1.0).has_value());
        EXPECT_FALSE(estimate_aim_camera_feet(Point{640, 420}, Point{700, 300}, Point{0, 300}, 1.0).has_value());
    }

    // 2. CoordMapper 默认点位 cast_cancel = BottomRight(-144, -360) -> (1136,360)@720p / (1704,540)@1080p，支持校准覆写。
    {
        CoordMapper m720(1280, 720);
        EXPECT_TRUE(m720.has_point("cast_cancel"));
        EXPECT_EQ(m720.point("cast_cancel"), (Point{1136, 360}));

        CoordMapper m1080(1920, 1080);
        EXPECT_TRUE(m1080.has_point("cast_cancel"));
        EXPECT_EQ(m1080.point("cast_cancel"), (Point{1704, 540}));

        EXPECT_TRUE(m720.apply_profile_json(
            R"({"points":{"cast_cancel":{"anchor":"bottom_right","dx":-150,"dy":-340}}})").ok());
        EXPECT_EQ(m720.point("cast_cancel"), (Point{1130, 380}));
    }
}

PETIT_TEST(PR1532_RangeReturnTolerance5px_OvershootGain_AndTimeoutRetryRetarget) {
    // 1. 放宽回距容差至 5px（4px 量化残余直接接受，5.1px 拒绝）
    EXPECT_NEAR(kCastCalibRangeReturnTolerancePx720, 5.0, 1e-6);
    EXPECT_TRUE(is_within_range_return_tolerance_720(0.0));
    EXPECT_TRUE(is_within_range_return_tolerance_720(4.0));
    EXPECT_TRUE(is_within_range_return_tolerance_720(5.0));
    EXPECT_FALSE(is_within_range_return_tolerance_720(5.1));
    EXPECT_FALSE(is_within_range_return_tolerance_720(-0.1));

    // 2. 过冲增益校正：
    // (a) 误差缩小且增益明显失配 (>1.35x) -> 接受实测增益
    const auto r_closer = update_range_return_gain_720(
        /*current_gain=*/2.0, /*sent_720=*/20.0, /*observed_720=*/80.0,
        /*prev_err_720=*/100.0, /*new_err_720=*/20.0);
    EXPECT_TRUE(r_closer.updated);
    EXPECT_NEAR(r_closer.next_gain, 4.0, 1e-4);

    // (b) 跨目标过冲且误差未缩小 (|new_err| >= |prev_err|)：实测位移可能被远边界裁剪，按 1.35x 额外阻尼上调
    const auto r_cross = update_range_return_gain_720(
        /*current_gain=*/1.5, /*sent_720=*/20.0, /*observed_720=*/60.0,
        /*prev_err_720=*/30.0, /*new_err_720=*/-30.0);
    EXPECT_TRUE(r_cross.updated);
    EXPECT_TRUE(r_cross.measured_gain.has_value());
    EXPECT_NEAR(*r_cross.measured_gain, 3.0, 1e-4);
    EXPECT_NEAR(r_cross.next_gain, 3.0 * kCastCalibReturnGainAdjustRatio, 1e-4);

    // (c) 偏差在 1.35 带宽内或反向位移或误差放大且未跨目标 -> 不更新
    EXPECT_FALSE(update_range_return_gain_720(2.0, 20.0, 44.0, 60.0, 16.0).updated);
    EXPECT_FALSE(update_range_return_gain_720(2.0, 20.0, -40.0, 60.0, 100.0).updated);
    EXPECT_FALSE(update_range_return_gain_720(2.0, 20.0, 80.0, 40.0, 60.0).updated);

    // 3. direct_confidence 在大样本量下严格钳位在 [0, 2]，防越界
    CastAdaptiveCalibrator cal;
    cal.reset_for_test(2.5, 2.5, 999);
    EXPECT_EQ(cal.direct_confidence(120.0, 80.0), 2);
    EXPECT_NEAR(cal.direct_fraction(120.0, 80.0), 1.0, 1e-6);

    // 4. 同鱼瞄准超时单次重试与重目标至最近观测位置
    aim_internal::LastAimDiagSnapshot diag{};
    diag.invoked = true;
    diag.status = AimCastStatus::Cancelled;
    diag.timed_out = true;
    diag.final_fish = Point{930, 280};
    EXPECT_TRUE(should_retry_river_aim_timeout(true, false, diag));
    EXPECT_FALSE(should_retry_river_aim_timeout(true, true, diag));
    auto early_diag = diag;
    early_diag.early_stopped = true;
    EXPECT_FALSE(should_retry_river_aim_timeout(true, false, early_diag));

    FishShadow orig{};
    orig.cx = 850;
    orig.cy = 450;
    orig.is_gold = true;
    const FishShadow retargeted = build_timeout_retry_target(orig, diag);
    EXPECT_EQ(retargeted.cx, 930);
    EXPECT_EQ(retargeted.cy, 280);
    EXPECT_TRUE(retargeted.is_gold);
}

PETIT_TEST(PR1533_AimEarlyStopGuard_StaleTarget_Stagnation_ClampAndMicroProbeGate) {
    // 1. 过期目标 >4.0s 触发 target_lost，但六向微扫期间豁免由微扫自闭环
    {
        AimEarlyStopGuard g;
        EXPECT_EQ(g.observe(1u, false, false, true, 0.0, 15.0, 4.0), AimEarlyStopReason::None);
        EXPECT_EQ(g.observe(1u, false, false, true, 0.0, 15.0, 4.01), AimEarlyStopReason::TargetLost);
        EXPECT_EQ(g.observe(1u, false, /*in_micro_probe=*/true, true, 0.0, 15.0, 10.0), AimEarlyStopReason::None);
    }

    // 2. 偏移停滞需要 >40px 连续 4.5s 无 >=10px 进展才触发 out_of_range
    {
        AimEarlyStopGuard g;
        g.stale_abort_age_s = 0.0;
        EXPECT_EQ(g.observe(1u, false, false, false, 0.0, 100.0, 0.0), AimEarlyStopReason::None);
        EXPECT_EQ(g.observe(1u, false, false, false, 0.0, 95.0, 4.49), AimEarlyStopReason::None);
        EXPECT_EQ(g.observe(1u, false, false, false, 0.0, 95.0, 4.51), AimEarlyStopReason::OutOfRange);

        // 拉近 >=10px 重置计时
        AimEarlyStopGuard g_prog;
        g_prog.stale_abort_age_s = 0.0;
        EXPECT_EQ(g_prog.observe(1u, false, false, false, 0.0, 100.0, 0.0), AimEarlyStopReason::None);
        EXPECT_EQ(g_prog.observe(1u, false, false, false, 0.0, 75.0, 2.0), AimEarlyStopReason::None);
        EXPECT_EQ(g_prog.observe(1u, false, false, false, 0.0, 75.0, 6.49), AimEarlyStopReason::None);
        EXPECT_EQ(g_prog.observe(1u, false, false, false, 0.0, 75.0, 6.51), AimEarlyStopReason::OutOfRange);

        // <=40px 不触发停滞早停
        AimEarlyStopGuard g_close;
        g_close.stale_abort_age_s = 0.0;
        EXPECT_EQ(g_close.observe(1u, false, false, false, 0.0, 30.0, 0.0), AimEarlyStopReason::None);
        EXPECT_EQ(g_close.observe(1u, false, false, false, 0.0, 30.0, 10.0), AimEarlyStopReason::None);
    }

    // 3. 同一目标两次分离的限幅超时事件触发 out_of_range；换目标或命中 Hit 清零
    {
        AimEarlyStopGuard g;
        EXPECT_EQ(g.note_clamp_timeout(1u), AimEarlyStopReason::None);
        EXPECT_EQ(g.note_clamp_timeout(1u), AimEarlyStopReason::OutOfRange);
        // 切换 target_id 清零计数
        EXPECT_EQ(g.note_clamp_timeout(2u), AimEarlyStopReason::None);

        AimEarlyStopGuard g_hit;
        EXPECT_EQ(g_hit.note_clamp_timeout(1u), AimEarlyStopReason::None);
        EXPECT_EQ(g_hit.observe(1u, /*reticle_is_hit=*/true, false, true, 0.0, 10.0, 0.5),
                  AimEarlyStopReason::None);
        EXPECT_EQ(g_hit.note_clamp_timeout(1u), AimEarlyStopReason::None);
    }

    // 4. 过期目标放行微扫门禁，新鲜目标维持自适应等待门禁
    EXPECT_TRUE(is_target_stale_for_micro_probe(2.5));
    EXPECT_FALSE(is_target_stale_for_micro_probe(2.49));
    EXPECT_FALSE(should_suppress_micro_probe_for_adaptive_lead(/*target_stale=*/true, false, true));
    EXPECT_TRUE(should_suppress_micro_probe_for_adaptive_lead(/*target_stale=*/false, false, true));
}

PETIT_TEST(PR1534_RiverPatrolStallGuard_RepeatedFailuresAndIdleEscape) {
    // 1. 连续 2 次无进展失败触发 8s 探索窗口并装备 force_direct_cast（窗口结束后持续生效直到真实进展清零）
    RiverPatrolStallGuard g;
    g.note_progress(100.0);
    EXPECT_FALSE(g.force_direct_cast(100.0));
    EXPECT_FALSE(g.note_failure(101.0));
    EXPECT_FALSE(g.force_direct_cast(101.0));
    EXPECT_TRUE(g.note_failure(105.0));
    EXPECT_TRUE(g.exploring(110.0));
    EXPECT_NEAR(g.skip_until(110.0), 113.0, 1e-6);
    EXPECT_FALSE(g.exploring(113.5));
    EXPECT_TRUE(g.force_direct_cast(113.5));
    g.note_progress(114.0);
    EXPECT_FALSE(g.force_direct_cast(114.0));
    EXPECT_FALSE(g.exploring(114.0));

    // 2. 超过 60s 无抛竿进展同样触发直接抛竿逃生，真实进展后重置计时
    RiverPatrolStallGuard g_idle;
    g_idle.note_progress(100.0);
    EXPECT_FALSE(g_idle.force_direct_cast(159.9));
    EXPECT_TRUE(g_idle.force_direct_cast(160.0));
    g_idle.note_progress(161.0);
    EXPECT_FALSE(g_idle.force_direct_cast(220.9));
    EXPECT_TRUE(g_idle.force_direct_cast(221.0));

    // 3. no_cast_escape_s == 0 时仅关闭超时逃生，仍响应连续失败
    RiverPatrolStallGuard g_dis;
    g_dis.no_cast_escape_s = 0.0;
    g_dis.note_progress(100.0);
    EXPECT_FALSE(g_dis.force_direct_cast(1000.0));
    (void)g_dis.note_failure(1001.0);
    (void)g_dis.note_failure(1002.0);
    EXPECT_TRUE(g_dis.force_direct_cast());
}

PETIT_TEST(Run122_ZeroNudgeLeadCheck_IgnoresPseudoSpeedYoloJitter) {
    EXPECT_FALSE(should_apply_zero_nudge_lead_check(true, 30.0));
    EXPECT_TRUE(should_apply_zero_nudge_lead_check(true, 55.0));
    EXPECT_TRUE(should_apply_zero_nudge_lead_check(true, 110.0));
    EXPECT_TRUE(should_apply_zero_nudge_lead_check(true, 145.0));
    EXPECT_FALSE(should_apply_zero_nudge_lead_check(true, 179.0));
    EXPECT_FALSE(should_apply_zero_nudge_lead_check(false, 90.0));
}

PETIT_TEST(Run127_KnobRedRescueRadius_AndUltraSolidZeroNudgeRelease) {
    EXPECT_NEAR(compute_knob_red_rescue_radius_720(0.0), 68.0, 1e-6);
    EXPECT_NEAR(compute_knob_red_rescue_radius_720(240.0), 68.0, 1e-6);
    EXPECT_NEAR(compute_knob_red_rescue_radius_720(360.0), 68.0, 1e-6);

    // 浮漂在鱼上方（signed_dy<0）<=42px 可超高置信直放；浮漂在鱼下方（signed_dy>0）必须严守 max_below_dy_720（Run 88 / Run 137 r=152）
    EXPECT_TRUE(should_fast_release_ultra_solid_zero_nudge(0.98, 47.0, -39.0, 50.0, 32.0));
    EXPECT_TRUE(should_fast_release_ultra_solid_zero_nudge(0.95, 50.0, 32.0, 50.0, 32.0));
    EXPECT_FALSE(should_fast_release_ultra_solid_zero_nudge(0.96, 36.0, 36.0, 46.0, 24.0));
    EXPECT_FALSE(should_fast_release_ultra_solid_zero_nudge(0.94, 47.0, -39.0, 50.0, 32.0));
    EXPECT_FALSE(should_fast_release_ultra_solid_zero_nudge(0.99, 51.0, 20.0, 50.0, 32.0));
    EXPECT_FALSE(should_fast_release_ultra_solid_zero_nudge(0.99, 45.0, -43.0, 50.0, 32.0));
}

PETIT_TEST(Run134_CancelIdlePollBudget_ExtendsAfterConfirmedRed) {
    const auto b_nocast = resolve_cancel_idle_poll_budget(/*red_knob_no_cast=*/true, /*cancel_red_confirmed=*/false);
    EXPECT_EQ(b_nocast.max_polls, 24);
    EXPECT_NEAR(b_nocast.budget_s, 1.15, 1e-6);

    const auto b_red = resolve_cancel_idle_poll_budget(/*red_knob_no_cast=*/false, /*cancel_red_confirmed=*/true);
    EXPECT_EQ(b_red.max_polls, 22);
    EXPECT_NEAR(b_red.budget_s, 1.05, 1e-6);

    const auto b_unconf = resolve_cancel_idle_poll_budget(/*red_knob_no_cast=*/false, /*cancel_red_confirmed=*/false);
    EXPECT_EQ(b_unconf.max_polls, 14);
    EXPECT_NEAR(b_unconf.budget_s, 0.70, 1e-6);

    EXPECT_TRUE(should_retry_transient_aim_touch_down(1, false));
    EXPECT_TRUE(should_retry_transient_aim_touch_down(2, false));
    EXPECT_FALSE(should_retry_transient_aim_touch_down(3, false));
    EXPECT_FALSE(should_retry_transient_aim_touch_down(1, true));

    EXPECT_FALSE(should_allow_full_wide_solid_below_dy(/*below_dy_ok=*/false, /*nudge_edge_saturated=*/false, /*remain_s=*/1.15));
    EXPECT_TRUE(should_allow_full_wide_solid_below_dy(/*below_dy_ok=*/true, /*nudge_edge_saturated=*/false, /*remain_s=*/1.15));
    EXPECT_TRUE(should_allow_full_wide_solid_below_dy(/*below_dy_ok=*/false, /*nudge_edge_saturated=*/true, /*remain_s=*/1.15));
    EXPECT_TRUE(should_allow_full_wide_solid_below_dy(/*below_dy_ok=*/false, /*nudge_edge_saturated=*/false, /*remain_s=*/0.50));

    // Run 138 r=67：起手红球挽救拉偏摇杆后若 1.15s 仍非空闲态，必须允许兜底安全收竿；原地未拉偏或已恢复空闲仍严禁收竿。
    EXPECT_FALSE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/true, /*red_knob_no_cast=*/true, /*stick_displaced=*/true));
    EXPECT_FALSE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/false, /*red_knob_no_cast=*/true, /*stick_displaced=*/false));
    EXPECT_TRUE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/false, /*red_knob_no_cast=*/true, /*stick_displaced=*/true));
    EXPECT_TRUE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/false, /*red_knob_no_cast=*/false, /*stick_displaced=*/false));
    // 原地红球取消（stick_displaced=false）：仅当末帧明确确认活跃垂钓态特征时放行兜底收竿，
    // 未确认时仍严守 Run 112 零误点不变量，且已恢复空闲时绝不收竿。
    EXPECT_FALSE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/false, /*red_knob_no_cast=*/true, /*stick_displaced=*/false, /*confirmed_active_fishing_hud=*/false));
    EXPECT_TRUE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/false, /*red_knob_no_cast=*/true, /*stick_displaced=*/false, /*confirmed_active_fishing_hud=*/true));
    EXPECT_FALSE(should_retract_after_cancel_idle_timeout(/*idle_restored=*/true, /*red_knob_no_cast=*/true, /*stick_displaced=*/false, /*confirmed_active_fishing_hud=*/true));

    // Run 139 r=92：已见过浮漂（如起手红球挽救后）严禁进入零检出盲抬手路径。
    EXPECT_TRUE(should_allow_zero_detect_recovery(/*reticle_ever_seen=*/false, /*has_v037_origin=*/false, /*has_prev_bobber=*/false));
    EXPECT_FALSE(should_allow_zero_detect_recovery(/*reticle_ever_seen=*/true, /*has_v037_origin=*/false, /*has_prev_bobber=*/false));
    EXPECT_FALSE(should_allow_zero_detect_recovery(/*reticle_ever_seen=*/false, /*has_v037_origin=*/true, /*has_prev_bobber=*/false));
    EXPECT_FALSE(should_allow_zero_detect_recovery(/*reticle_ever_seen=*/false, /*has_v037_origin=*/false, /*has_prev_bobber=*/true));

    // Run 142 实证：前序右缘截断连续 >=2 次未变红时，跳过同样顶死右缘的包络扫红；未顶右缘或失败次数不足时保留。
    EXPECT_TRUE(should_skip_redundant_right_edge_cancel_bracket(/*bracket_x=*/1267, /*drag_x1=*/1267, /*scale=*/1.0, /*fails=*/2));
    EXPECT_TRUE(should_skip_redundant_right_edge_cancel_bracket(/*bracket_x=*/1260, /*drag_x1=*/1267, /*scale=*/1.0, /*fails=*/3));
    EXPECT_FALSE(should_skip_redundant_right_edge_cancel_bracket(/*bracket_x=*/1267, /*drag_x1=*/1267, /*scale=*/1.0, /*fails=*/1));
    EXPECT_FALSE(should_skip_redundant_right_edge_cancel_bracket(/*bracket_x=*/920, /*drag_x1=*/1267, /*scale=*/1.0, /*fails=*/3));

    // Run 142 r=186 + Run 144 r=178 实证：仅 !reticle_ever_seen 起手红球拉偏挽救失败允许抬指前归心；
    // dragged_into_red (reticle_ever_seen=true) 圆心本为有效水面，严禁归心。
    EXPECT_TRUE(should_recenter_initial_red_rescue_before_up(true, true, /*reticle_ever_seen=*/false, true, false));
    EXPECT_FALSE(should_recenter_initial_red_rescue_before_up(true, true, /*reticle_ever_seen=*/true, true, false));
    EXPECT_FALSE(should_recenter_initial_red_rescue_before_up(true, true, false, /*displaced=*/false, false));
    EXPECT_FALSE(should_recenter_initial_red_rescue_before_up(false, true, false, true, false));
    EXPECT_FALSE(should_recenter_initial_red_rescue_before_up(true, false, false, true, false));
    EXPECT_FALSE(should_recenter_initial_red_rescue_before_up(true, true, false, true, /*stop=*/true));

    // Run 145 实证：核心区实线（<=36px 且满足下偏红线）必须绕过 verify2 冷却防重新拖偏；远距或低置信/超下偏仍遵守冷却。
    EXPECT_TRUE(should_bypass_v037_verify_cooldown(true, true, 0.77, 22.0, 22.0, 32.0));
    EXPECT_TRUE(should_bypass_v037_verify_cooldown(true, true, 0.72, 16.0, -4.0, 32.0));
    EXPECT_FALSE(should_bypass_v037_verify_cooldown(true, true, 0.71, 16.0, -4.0, 32.0));
    EXPECT_FALSE(should_bypass_v037_verify_cooldown(true, true, 0.90, 41.0, 2.0, 32.0));
    EXPECT_FALSE(should_bypass_v037_verify_cooldown(true, true, 0.90, 28.0, 35.0, 32.0));
    EXPECT_FALSE(should_bypass_v037_verify_cooldown(true, false, 0.95, 16.0, 0.0, 32.0));
    EXPECT_NEAR(kVerifyRelocFastJumpMinDist720, 115.0, 1e-6);

    // 24Hz 高拍频下边沿限幅/顶边停滞连续帧数按 142ms 墙钟窗口等比换算，14Hz/关闭严格保持 2 帧。
    EXPECT_EQ(resolve_aim_edge_clamp_streak_frames(0.0), 2);
    EXPECT_EQ(resolve_aim_edge_clamp_streak_frames(71.4), 2);
    EXPECT_EQ(resolve_aim_edge_clamp_streak_frames(50.0), 3);
    EXPECT_EQ(resolve_aim_edge_clamp_streak_frames(42.0), 4);
    EXPECT_EQ(resolve_aim_edge_clamp_streak_frames(33.3), 5);
}

PETIT_TEST(PR47_CoastalLowerLeftGuard_PredicatesAndIsolation) {
    // 1. 严格隔离：仅 coastal_patrol=true && strict_hit=true && 左下象限 (x<640, y>420) 激活
    EXPECT_TRUE(should_enable_coastal_lower_left_guard(true, true, 320.0, 560.0));
    EXPECT_FALSE(should_enable_coastal_lower_left_guard(false, true, 320.0, 560.0)); // 定点/白线/六池/内河/集市一律关闭
    EXPECT_FALSE(should_enable_coastal_lower_left_guard(true, false, 320.0, 560.0)); // 非 strict_hit 关闭
    EXPECT_FALSE(should_enable_coastal_lower_left_guard(true, true, 700.0, 560.0));  // 右下不激活
    EXPECT_FALSE(should_enable_coastal_lower_left_guard(true, true, 320.0, 380.0));  // 左上不激活
    EXPECT_FALSE(should_enable_coastal_lower_left_guard(true, true, 640.0, 420.0));  // 边界不激活

    // 2. 搜索下界放宽至 y<=665，未激活时保持 610
    EXPECT_NEAR(resolve_coastal_aim_max_y_720(true), 665.0, 1e-6);
    EXPECT_NEAR(resolve_coastal_aim_max_y_720(false), 610.0, 1e-6);

    // 3. 连续跟踪半径有界 [75, 145]
    EXPECT_NEAR(coastal_lower_left_tracking_radius_720(0.0), 75.0, 1e-6);
    EXPECT_NEAR(coastal_lower_left_tracking_radius_720(0.2), 91.0, 1e-6);
    EXPECT_NEAR(coastal_lower_left_tracking_radius_720(1.0), 145.0, 1e-6);

    // 4. 命中半径上限 95px + 失锁阻断；非护栏模式恒放行
    EXPECT_TRUE(coastal_lower_left_hit_allowed(true, 95.0, 0));
    EXPECT_FALSE(coastal_lower_left_hit_allowed(true, 95.5, 0));
    EXPECT_FALSE(coastal_lower_left_hit_allowed(true, 20.0, 1));
    EXPECT_TRUE(coastal_lower_left_hit_allowed(false, 150.0, 0));

    // 5. 护栏激活时禁止居中微调；非护栏模式保持放行
    EXPECT_FALSE(coastal_lower_left_allow_center_nudge(true, 0));
    EXPECT_TRUE(coastal_lower_left_allow_center_nudge(false, 0));

    // 6. 失锁仅原地重看 1 帧，第 2 帧起立即取消
    int lost = 0;
    EXPECT_EQ(evaluate_coastal_lower_left_miss(lost), CoastalLowerLeftMissAction::RetryInPlace);
    EXPECT_EQ(lost, 1);
    EXPECT_EQ(evaluate_coastal_lower_left_miss(lost), CoastalLowerLeftMissAction::Cancel);
    EXPECT_EQ(lost, 2);

    // 7. 专属目标关联拒绝超出半径的邻鱼
    FishShadow near_f{};
    near_f.cx = 350;
    near_f.cy = 570;
    FishShadow far_neighbor{};
    far_neighbor.cx = 520;
    far_neighbor.cy = 560;
    const auto matched = select_coastal_lower_left_fish({far_neighbor, near_f}, Point{320, 560}, 95.0, 1.0);
    EXPECT_TRUE(matched.has_value());
    EXPECT_EQ(matched->cx, 350);
    const auto none_matched = select_coastal_lower_left_fish({far_neighbor}, Point{320, 560}, 145.0, 1.0);
    EXPECT_FALSE(none_matched.has_value());
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_aim_r24_guards] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
