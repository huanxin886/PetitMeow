#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <vector>

#include "petit/explore/beach_capture_tracker.hpp"

namespace ex = petit::explore;

namespace {

petit::BeachDetection make_det(int cls, double cx, double cy, float conf = 0.85f, int warn_cls = -1) {
    petit::BeachDetection d{};
    d.class_id = cls;
    d.confidence = conf;
    d.x1 = cx - 24.0;
    d.y1 = cy - 20.0;
    d.x2 = cx + 24.0;
    d.y2 = cy + 20.0;
    d.warning_class_id = warn_cls;
    return d;
}

} // namespace

PETIT_TEST(CameraCompensatedVelocityAndRealMotionLead) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.cam_yaw_pixel_gain = 1.0;
    cfg.velocity_ema_alpha = 0.5;
    cfg.lead_fleeing_small_s = 0.35;
    ex::BeachTargetTracker tracker(cfg);
    const petit::CoastlineAnalysis no_coast{};

    // 帧 1：静止海胆位于 (600, 320)
    const auto cmd1 = tracker.update(1.0, 0.10, 1280, 720, {make_det(petit::kBeachClassSeaUrchin, 600.0, 320.0)},
                                     no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_TRUE(cmd1.active);
    EXPECT_EQ(cmd1.track_age, 1);

    // 帧 2：相机向右转 +30px，静止物体在屏幕上左移 -30px -> 补偿后真实速度应为 0
    const auto cmd2 = tracker.update(1.1, 0.10, 1280, 720, {make_det(petit::kBeachClassSeaUrchin, 570.0, 320.0)},
                                     no_coast, petit::OceanSide::None, true, true, true, true, 30.0);
    EXPECT_TRUE(cmd2.active);
    EXPECT_EQ(cmd2.track_age, 2);
    EXPECT_NEAR(cmd2.vx_720_s, 0.0, 1e-3);
    EXPECT_NEAR(cmd2.vy_720_s, 0.0, 1e-3);

    // 新建跟踪器测逃逸虾：相机向右转 +20px（应引起 -20px 反向平移），虾在屏幕上仅移动 -4px
    // => 真实地面速度 = (+16px) / 0.10s = +160 px/s
    tracker.reset();
    (void)tracker.update(2.0, 0.10, 1280, 720, {make_det(petit::kBeachClassShrimp, 520.0, 300.0)},
                         no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    const auto cmd_shrimp = tracker.update(2.1, 0.10, 1280, 720, {make_det(petit::kBeachClassShrimp, 516.0, 290.0)},
                                           no_coast, petit::OceanSide::None, true, true, true, true, 20.0);
    EXPECT_TRUE(cmd_shrimp.active);
    EXPECT_NEAR(cmd_shrimp.vx_720_s, 160.0, 1e-3);
    EXPECT_NEAR(cmd_shrimp.vy_720_s, -100.0, 1e-3);
    EXPECT_TRUE(cmd_shrimp.lead_x_720 > cmd_shrimp.raw_x_720 + 40.0);
    EXPECT_TRUE(cmd_shrimp.lead_y_720 < cmd_shrimp.raw_y_720 - 25.0);
}

PETIT_TEST(LeadTimeTieringClampingAndDiagonalIntercept) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.lead_fleeing_small_s = 0.36;
    cfg.lead_lobster_s = 0.22;
    cfg.lead_stationary_s = 0.05;
    cfg.max_lead_px_720 = 90.0;
    cfg.max_valid_speed_px_s = 500.0;

    EXPECT_TRUE(ex::resolve_beach_lead_time_s(petit::kBeachClassShrimp, cfg) >
                ex::resolve_beach_lead_time_s(petit::kBeachClassClawedLobster, cfg));
    EXPECT_TRUE(ex::resolve_beach_lead_time_s(petit::kBeachClassClawedLobster, cfg) >
                ex::resolve_beach_lead_time_s(petit::kBeachClassSeaUrchin, cfg));

    ex::BeachTargetTracker tracker(cfg);
    const petit::CoastlineAnalysis no_coast{};
    // 螃蟹高速向右上方逃跑（vx=360, vy=-180 -> 0.36s 理论提前量 ~145px，应被钳位至 90px）
    (void)tracker.update(1.0, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 700.0, 340.0)},
                         no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    const auto cmd = tracker.update(1.1, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 736.0, 322.0)},
                                    no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_TRUE(cmd.active);
    const double lead_norm = std::hypot(cmd.lead_x_720 - cmd.raw_x_720, cmd.lead_y_720 - cmd.raw_y_720);
    EXPECT_NEAR(lead_norm, cfg.max_lead_px_720, 1e-3);

    // 预判截击点在玩家右上方 -> 极角应落于 (-pi/2, 0) 第四象限（屏幕向上为 -y）
    EXPECT_TRUE(cmd.walk_angle_rad > -1.5708);
    EXPECT_TRUE(cmd.walk_angle_rad < 0.0);
    EXPECT_TRUE(cmd.yaw_dx_px_720 > 0.0);
}

PETIT_TEST(PredictiveStrikeGatingSafetyAndCooldown) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.min_strike_track_age = 2;
    cfg.min_strike_cooldown_s = 0.85;
    cfg.tongs_windup_s = 0.20;
    ex::BeachTargetTracker tracker(cfg);

    // 1. 过滤警戒姿态 {6, 9}、礁岩 14、禁捡贝壳 4 与深海侧越界目标
    petit::CoastlineAnalysis coast{};
    coast.ahead_edge_x_720 = 500.0;
    const std::vector<petit::BeachDetection> blocked = {
        make_det(petit::kBeachClassClawedLobsterRaised, 640.0, 380.0),
        make_det(petit::kBeachClassClawedLobster, 640.0, 380.0, 0.9f, petit::kBeachClassClawedLobsterRaised),
        make_det(petit::kBeachClassReefRock, 640.0, 380.0),
        make_det(petit::kBeachClassShell, 640.0, 380.0),
        make_det(petit::kBeachClassShrimp, 480.0, 380.0), // 位于左侧深海（< 500+10）
    };
    const auto cmd_blocked = tracker.update(1.0, 0.10, 1280, 720, blocked, coast, petit::OceanSide::Left,
                                            /*in_shallow_wade=*/true, /*shell_coral_pickup_enabled=*/false,
                                            true, true, 0.0);
    EXPECT_FALSE(cmd_blocked.active);
    EXPECT_FALSE(cmd_blocked.should_predictive_strike);

    // 2. 开启捡贝壳时仅追击不挥钳
    const auto cmd_shell = tracker.update(1.2, 0.10, 1280, 720, {make_det(petit::kBeachClassShell, 640.0, 382.0)},
                                          coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    EXPECT_TRUE(cmd_shell.active);
    EXPECT_TRUE(cmd_shell.is_shell_ground_pickup);
    EXPECT_FALSE(cmd_shell.should_predictive_strike);

    // 3. 合法移动螃蟹：远离贴身内圈且第 1 帧在打击区外缘仍不触发（age < 2），第 2 帧预测落入打击椭圆触发预判出钳；
    //    高置信螃蟹已贴身进入 96px 内圈时，允许第 1 帧即时抢钳防惊逃！
    tracker.reset();
    const auto f1 = tracker.update(2.0, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 530.0, 392.0, 0.45f)},
                                   coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    EXPECT_TRUE(f1.active);
    EXPECT_FALSE(f1.should_predictive_strike);

    // 螃蟹以 +350px/s 向右跑过角色正前（当前 565，0.20s 后 predicted strike_x = 635 命中打击中心）
    const auto f2 = tracker.update(2.1, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 565.0, 392.0, 0.85f)},
                                   coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    EXPECT_TRUE(f2.active);
    EXPECT_TRUE(f2.should_predictive_strike);
    EXPECT_NEAR(f2.strike_x_720, 635.0, 1e-3);

    // 贴身抢钳测试：全新轨迹第 1 帧即位于 (566, 415)（距打击中心 ~77px <= 96px，conf=0.62）应立即触发抢钳！
    ex::BeachTargetTracker snap_tracker(cfg);
    const auto snap = snap_tracker.update(3.0, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 566.0, 415.0, 0.62f)},
                                          coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    EXPECT_TRUE(snap.active);
    EXPECT_TRUE(snap.should_predictive_strike);

    // 未装备赶海钳时禁止预判出钳（仍允许追击）
    const auto f2_no_tongs = tracker.update(2.2, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 620.0, 382.0)},
                                            coast, petit::OceanSide::Left, true, true, true, /*tongs_equipped=*/false, 0.0);
    EXPECT_TRUE(f2_no_tongs.active);
    EXPECT_FALSE(f2_no_tongs.should_predictive_strike);

    // 出钳通知后清空轨迹并在 min_strike_cooldown_s 内禁止再次出钳
    tracker.notify_strike_executed(2.3);
    EXPECT_FALSE(tracker.active_track().has_value());
    (void)tracker.update(2.5, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 635.0, 382.0)},
                         coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    const auto f_cool = tracker.update(2.6, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 640.0, 382.0)},
                                       coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    EXPECT_TRUE(f_cool.active);
    EXPECT_FALSE(f_cool.should_predictive_strike);

    const auto f_ready = tracker.update(3.2, 0.10, 1280, 720, {make_det(petit::kBeachClassCrab, 640.0, 382.0)},
                                        coast, petit::OceanSide::Left, true, true, true, true, 0.0);
    EXPECT_TRUE(f_ready.should_predictive_strike);
}

PETIT_TEST(MissFrameToleranceAndTimeoutSkipZone) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.max_miss_frames = 2;
    cfg.max_chase_duration_s = 2.0;
    cfg.skip_cooldown_s = 3.0;
    cfg.skip_zone_radius_px_720 = 100.0;
    ex::BeachTargetTracker tracker(cfg);
    const petit::CoastlineAnalysis no_coast{};

    (void)tracker.update(1.0, 0.10, 1280, 720, {make_det(petit::kBeachClassHermitCrab, 760.0, 280.0)},
                         no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    // 连续 2 帧水花遮挡丢检仍保持轨迹外推
    const auto m1 = tracker.update(1.1, 0.10, 1280, 720, {}, no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    const auto m2 = tracker.update(1.2, 0.10, 1280, 720, {}, no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_TRUE(m1.active);
    EXPECT_TRUE(m2.active);
    // 丢检帧绝不盲挥赶海钳
    EXPECT_FALSE(m1.should_predictive_strike);
    // 第 3 帧持续丢检才释放轨迹
    const auto m3 = tracker.update(1.3, 0.10, 1280, 720, {}, no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_FALSE(m3.active);

    // 超时保护生成跳过区
    (void)tracker.update(5.0, 0.10, 1280, 720, {make_det(petit::kBeachClassHermitCrab, 780.0, 260.0)},
                         no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    const auto to = tracker.update(7.1, 0.10, 1280, 720, {make_det(petit::kBeachClassHermitCrab, 785.0, 262.0)},
                                   no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_TRUE(to.timed_out_skipped);
    EXPECT_FALSE(to.active);

    // 跳过冷却期内同位置目标被屏蔽
    const auto sup = tracker.update(8.0, 0.10, 1280, 720, {make_det(petit::kBeachClassHermitCrab, 790.0, 265.0)},
                                    no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_FALSE(sup.active);

    // 跳过冷却到期后恢复允许锁定
    const auto res = tracker.update(10.5, 0.10, 1280, 720, {make_det(petit::kBeachClassHermitCrab, 790.0, 265.0)},
                                    no_coast, petit::OceanSide::None, true, true, true, true, 0.0);
    EXPECT_TRUE(res.active);
}

PETIT_TEST(ReefRockAvoidanceSteersAroundBlockingRockTowardSafeSide) {
    // 礁石偏左居中挡路 -> 应向右斜前滑绕
    petit::BeachDetection rock_left{};
    rock_left.class_id = petit::kBeachClassReefRock;
    rock_left.confidence = 0.82f;
    rock_left.x1 = 480.0;
    rock_left.y1 = 280.0;
    rock_left.x2 = 660.0;
    rock_left.y2 = 420.0;
    const auto av1 = ex::compute_reef_rock_avoidance({rock_left}, 1280, 720, petit::OceanSide::Left);
    EXPECT_TRUE(av1.blocked);
    EXPECT_TRUE(av1.yaw_dx_px_720 > 0.0);
    EXPECT_TRUE(av1.walk_angle_rad > -1.5708 && av1.walk_angle_rad < 0.0);

    // 礁石正居中挡路且海洋在右侧 -> 应向左侧（内陆安全侧）滑绕
    petit::BeachDetection rock_center{};
    rock_center.class_id = petit::kBeachClassReefRock;
    rock_center.confidence = 0.85f;
    rock_center.x1 = 560.0;
    rock_center.y1 = 290.0;
    rock_center.x2 = 720.0;
    rock_center.y2 = 430.0;
    const auto av2 = ex::compute_reef_rock_avoidance({rock_center}, 1280, 720, petit::OceanSide::Right);
    EXPECT_TRUE(av2.blocked);
    EXPECT_TRUE(av2.yaw_dx_px_720 < 0.0);
    EXPECT_TRUE(av2.walk_angle_rad < -1.5708);

    // 远景/侧边不挡路的礁石不触发绕障
    petit::BeachDetection rock_far{};
    rock_far.class_id = petit::kBeachClassReefRock;
    rock_far.confidence = 0.90f;
    rock_far.x1 = 100.0;
    rock_far.y1 = 120.0;
    rock_far.x2 = 240.0;
    rock_far.y2 = 220.0;
    const auto av3 = ex::compute_reef_rock_avoidance({rock_far}, 1280, 720, petit::OceanSide::Left);
    EXPECT_FALSE(av3.blocked);
}

// 5) 跳过区转镜补偿：超时跳过旧目标后大幅转镜，原屏幕坐标出现的新目标不得被旧跳过区误屏蔽
PETIT_TEST(SkipZoneCompensatesCameraTurnAndDoesNotBlockFreshTarget) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.max_chase_duration_s = 1.2;
    cfg.chase_stall_abort_s = 0.0; // 本用例只测超时跳过区移位
    cfg.skip_cooldown_s = 5.0;
    cfg.skip_zone_radius_px_720 = 100.0;
    ex::BeachTargetTracker tr(cfg);
    const petit::CoastlineAnalysis no_coast{};

    const auto target = make_det(petit::kBeachClassCrab, 640.0, 260.0, 0.80f);
    (void)tr.update(1.0, 0.15, 1280, 720, {target}, no_coast, petit::OceanSide::None, true, true, true, true);
    const auto timed_out = tr.update(2.4, 0.15, 1280, 720, {target}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(timed_out.timed_out_skipped);
    EXPECT_FALSE(timed_out.active);

    // 相机大幅向右转 260px -> 旧跳过区向左平移 ~299px 至 x≈341，屏幕正中 (640, 260) 的新目标立即起锁
    const auto fresh = tr.update(2.6, 0.15, 1280, 720, {target}, no_coast, petit::OceanSide::None, true, true, true, true,
                                 /*applied_cam_dx_720=*/260.0);
    EXPECT_TRUE(fresh.active);
    EXPECT_NEAR(fresh.raw_x_720, 640.0, 1.0);
}

// 6) 自运动光流剔除：角色满速向前走近静止海胆时，海胆屏幕 y 下移应被自运动抵消，不产生虚假高速
PETIT_TEST(SelfMotionSubtractionKeepsStationaryCreatureVelocityNearZero) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.self_walk_speed_px_s = 140.0;
    ex::BeachTargetTracker tr(cfg);
    const petit::CoastlineAnalysis no_coast{};

    // 正前推 (-pi/2, mag=1.0) dt=0.20s -> 静止物体屏幕上移量 = -sin(-pi/2)*140*0.20 = +28px (向下)
    const double walk_fwd = -1.5707963267948966;
    const auto d0 = make_det(petit::kBeachClassSeaUrchin, 640.0, 200.0, 0.85f);
    const auto d1 = make_det(petit::kBeachClassSeaUrchin, 640.0, 228.0, 0.85f);
    const auto d2 = make_det(petit::kBeachClassSeaUrchin, 640.0, 256.0, 0.85f);
    (void)tr.update(1.0, 0.20, 1280, 720, {d0}, no_coast, petit::OceanSide::None, true, true, true, true, 0.0, walk_fwd, 1.0);
    (void)tr.update(1.2, 0.20, 1280, 720, {d1}, no_coast, petit::OceanSide::None, true, true, true, true, 0.0, walk_fwd, 1.0);
    const auto c2 = tr.update(1.4, 0.20, 1280, 720, {d2}, no_coast, petit::OceanSide::None, true, true, true, true, 0.0, walk_fwd, 1.0);
    EXPECT_TRUE(c2.active);
    EXPECT_TRUE(std::abs(c2.vx_720_s) < 5.0);
    EXPECT_TRUE(std::abs(c2.vy_720_s) < 5.0);
}

// 7) 追击卡障无进展早退：远距目标连续 2.8s 且 >=4 拍未拉近距离应提前跳过，不等满 4.5s；仅 1-2 拍抖动不误弃
PETIT_TEST(ChaseStallEarlyAbortsBeforeMaxChaseDuration) {
    ex::BeachCaptureTrackerConfig cfg{};
    cfg.max_chase_duration_s = 4.5;
    cfg.chase_stall_abort_s = 2.8;
    cfg.chase_stall_min_ticks = 4;
    cfg.chase_stall_min_progress_px_720 = 22.0;
    ex::BeachTargetTracker tr(cfg);
    const petit::CoastlineAnalysis no_coast{};

    // 目标被礁石挡在 (640, 180)，距玩家 (640, 418) 恒为 238px
    const auto blocked = make_det(petit::kBeachClassShrimp, 640.0, 180.0, 0.82f);
    const auto c0 = tr.update(1.0, 0.50, 1280, 720, {blocked}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c0.active);
    // 仅过 2 拍即便超 2.8s 也不误弃（低帧防抖）
    const auto c1 = tr.update(2.5, 0.50, 1280, 720, {blocked}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c1.active);
    const auto c2 = tr.update(3.2, 0.50, 1280, 720, {blocked}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c2.active);
    const auto c3 = tr.update(3.6, 0.40, 1280, 720, {blocked}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c3.active);
    const auto c4 = tr.update(4.0, 0.40, 1280, 720, {blocked}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c4.timed_out_skipped);
    EXPECT_FALSE(c4.active);
}

// 8) 多目标同类优先关联与门限上限：3 只小海鲜同屏低帧下不跨目标跳锁产生虚假高速
PETIT_TEST(MultiTargetCount3PrefersSameClassAndDoesNotJumpAcrossCreatures) {
    ex::BeachCaptureTrackerConfig cfg{};
    ex::BeachTargetTracker tr(cfg);
    const petit::CoastlineAnalysis no_coast{};

    // 帧 1 起锁海胆 (680, 315)
    const auto urchin1 = make_det(petit::kBeachClassSeaUrchin, 680.0, 315.0, 0.65f);
    const auto c0 = tr.update(1.0, 0.50, 1280, 720, {urchin1}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c0.active);
    EXPECT_EQ(c0.class_id, petit::kBeachClassSeaUrchin);

    // 帧 2（低帧 dt=0.75s）：同屏出现较近寄居蟹 (650, 330) 与同一只海胆 (685, 318)，优先继续锁同类海胆不跳锁！
    const auto crab_near = make_det(petit::kBeachClassHermitCrab, 650.0, 330.0, 0.70f);
    const auto urchin2 = make_det(petit::kBeachClassSeaUrchin, 685.0, 318.0, 0.66f);
    const auto c1 = tr.update(1.75, 0.75, 1280, 720, {crab_near, urchin2}, no_coast, petit::OceanSide::None, true, true, true, true);
    EXPECT_TRUE(c1.active);
    EXPECT_EQ(c1.class_id, petit::kBeachClassSeaUrchin);
    EXPECT_NEAR(c1.raw_x_720, 685.0, 1.0);
    EXPECT_TRUE(std::abs(c1.vx_720_s) < 20.0);
}

// 9) 静止海胆转交黄标稳捕（不盲触发预判空挥）+ 远距追击疾跑贴近门控
PETIT_TEST(SeaUrchinDefersToYellowTongsAndChaseApproachSprintGate) {
    ex::BeachCaptureTrackerConfig cfg{};
    ex::BeachTargetTracker tr(cfg);
    const petit::CoastlineAnalysis no_coast{};

    // 静止海胆不会逃跑：即便贴身落于打击区也不盲触发预判出钳，继续贴近等待黄标 100% 稳捕
    const auto urchin = make_det(petit::kBeachClassSeaUrchin, 640.0, 390.0, 0.65f);
    (void)tr.update(1.0, 0.30, 1280, 720, {urchin}, no_coast, petit::OceanSide::None, true, true, true, true);
    const auto cmd_u = tr.update(1.3, 0.30, 1280, 720, {urchin}, no_coast, petit::OceanSide::None,
                                 true, true, true, true);
    EXPECT_TRUE(cmd_u.active);
    EXPECT_FALSE(cmd_u.should_predictive_strike);

    // 远距虾 320px 且安全 -> 允许疾跑贴近；靠近至 140px 或遇贝壳/警戒/深海 -> 禁止疾跑
    ex::BeachChaseCommand far_shrimp{};
    far_shrimp.active = true;
    far_shrimp.class_id = petit::kBeachClassShrimp;
    far_shrimp.dist_px_720 = 320.0;
    far_shrimp.walk_mag = 1.0;
    far_shrimp.yaw_dx_px_720 = 20.0;
    EXPECT_TRUE(ex::should_sprint_during_beach_chase(far_shrimp, true, true, 0.05, 0.02, 0.0, false, false));

    ex::BeachChaseCommand near_shrimp = far_shrimp;
    near_shrimp.dist_px_720 = 140.0;
    EXPECT_FALSE(ex::should_sprint_during_beach_chase(near_shrimp, true, true, 0.05, 0.02, 0.0, false, false));

    ex::BeachChaseCommand far_shell = far_shrimp;
    far_shell.is_shell_ground_pickup = true;
    EXPECT_FALSE(ex::should_sprint_during_beach_chase(far_shell, true, true, 0.05, 0.02, 0.0, false, false));
    EXPECT_FALSE(ex::should_sprint_during_beach_chase(far_shrimp, true, true, 0.30, 0.02, 0.0, false, false));
    EXPECT_FALSE(ex::should_sprint_during_beach_chase(far_shrimp, true, true, 0.05, 0.02, 0.0, true, false));

    // 静止海胆 200px 不开疾跑防惯性冲过头，>=245px 才放行疾跑
    ex::BeachChaseCommand mid_urchin = far_shrimp;
    mid_urchin.class_id = petit::kBeachClassSeaUrchin;
    mid_urchin.dist_px_720 = 200.0;
    EXPECT_FALSE(ex::should_sprint_during_beach_chase(mid_urchin, true, true, 0.05, 0.02, 0.0, false, false));
    mid_urchin.dist_px_720 = 260.0;
    EXPECT_TRUE(ex::should_sprint_during_beach_chase(mid_urchin, true, true, 0.05, 0.02, 0.0, false, false));
}

// 10) 2D 纯深海掩膜精准判安：斜向浅滩下半屏生物虽越过上半屏 1D ahead_edge_x 仍必须放行，真深海像素才拦截
PETIT_TEST(DeepSeaMask2DAllowsLowerShoalCreatureAndBlocksTrueDeepSea) {
    ex::BeachTargetTracker tr{};
    petit::CoastlineAnalysis coast{};
    coast.ahead_edge_x_720 = 600.0; // 上半屏 1D 水线在 x=600（海洋在右 -> 旧 1D 逻辑会误杀 x=750 下半屏浅滩生物）

    petit::Image deep_mask(320, 180, 1, 0);
    // 仅上半屏右侧 (x>=150, y<70) 是纯深海；下半屏 (y>=90) 全部是宽浅滩 (0)
    for (int y = 0; y < 70; ++y) {
        std::uint8_t* row = deep_mask.row(y);
        for (int x = 150; x < 320; ++x) row[x] = 255;
    }

    // 1. 浅滩下半屏 (751, 470)（R7b 真实漏追坐标）-> 2D 掩膜非深海，必须放行追击！
    const auto shoal_urchin = make_det(petit::kBeachClassSeaUrchin, 751.0, 470.0, 0.54f);
    const auto c_ok = tr.update(1.0, 0.25, 1280, 720, {shoal_urchin}, coast, petit::OceanSide::Right,
                                true, true, true, true, 0.0, 0.0, 0.0, deep_mask.view());
    EXPECT_TRUE(c_ok.active);

    // 2. 上半屏纯深海区 (900, 160) -> 2D 掩膜为深海，必须拦截！
    tr.reset();
    const auto deep_shrimp = make_det(petit::kBeachClassShrimp, 900.0, 160.0, 0.80f);
    const auto c_blk = tr.update(2.0, 0.25, 1280, 720, {deep_shrimp}, coast, petit::OceanSide::Right,
                                 true, true, true, true, 0.0, 0.0, 0.0, deep_mask.view());
    EXPECT_FALSE(c_blk.active);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
