#include "test_framework.hpp"

#include "../src/pond_cast_audit.hpp"
#include "../src/pond_cast_gate.hpp"
#include "../src/pond_patrol_guard.hpp"
#include "../src/pond_stall_watchdog.hpp"

#include <iostream>
#include <string>

using namespace petit;

PETIT_TEST(PondFailSkipZone_AddContainsTtlAndGoldIsolation) {
    PondFailSkipZone zone;
    zone.add(Point{500, 320}, /*is_gold=*/false, /*now_s=*/10.0, /*scale=*/1.0, /*ttl_s=*/12.0);

    EXPECT_TRUE(zone.contains(Point{520, 340}, false, 15.0, 1.0));
    EXPECT_NEAR(zone.remaining_s(Point{520, 340}, false, 15.0, 1.0), 7.0, 1e-6);

    // 金边鱼影不受普通鱼失败跳过区屏蔽。
    EXPECT_FALSE(zone.contains(Point{520, 340}, true, 15.0, 1.0));

    // 超出 75px 半径不命中。
    EXPECT_FALSE(zone.contains(Point{600, 320}, false, 15.0, 1.0));

    // 1080p (scale=1.5) 半径按比例放大至 112.5px。
    EXPECT_TRUE(zone.contains(Point{600, 320}, false, 15.0, 1.5));

    // TTL 到期后自动失效。
    EXPECT_FALSE(zone.contains(Point{500, 320}, false, 22.0, 1.0));
    zone.prune(22.0);
    EXPECT_EQ(zone.size(), 0u);
}

PETIT_TEST(PondFailSkipZone_OverlapRefreshesAndEvictsOldest) {
    PondFailSkipZone zone;
    zone.add(Point{300, 300}, false, 1.0, 1.0, 10.0);
    zone.add(Point{310, 305}, false, 5.0, 1.0, 10.0);
    EXPECT_EQ(zone.size(), 1u);
    EXPECT_NEAR(zone.remaining_s(Point{310, 305}, false, 6.0, 1.0), 9.0, 1e-6);

    // 填满上限并验证最旧条目被淘汰。
    for (int i = 1; i <= static_cast<int>(kPondFailSkipMaxEntries); ++i) {
        zone.add(Point{100 + i * 200, 400}, false, 10.0 + static_cast<double>(i), 1.0, 30.0);
    }
    EXPECT_EQ(zone.size(), kPondFailSkipMaxEntries);
    EXPECT_FALSE(zone.contains(Point{310, 305}, false, 20.0, 1.0));
}

PETIT_TEST(PondSkipAuditTracker_DedupsSameFishAndEmitsOnReasonChange) {
    PondSkipAuditTracker audit;

    const auto first = audit.observe(PondSkipAuditReason::GateTooFar, Point{800, 320}, false, 10.0, 1.0, "dx=560");
    EXPECT_TRUE(first.has_value());
    EXPECT_TRUE(first->find("reason=too_far") != std::string::npos);

    // 同一条鱼漂移 40px（<=110px）且原因不变，3s 内去重。
    const auto dup = audit.observe(PondSkipAuditReason::GateTooFar, Point{840, 320}, false, 11.5, 1.0, "dx=560");
    EXPECT_FALSE(dup.has_value());

    // 原因变化立即补记。
    const auto changed = audit.observe(PondSkipAuditReason::ConfirmFailed, Point{840, 320}, false, 12.0, 1.0);
    EXPECT_TRUE(changed.has_value());
    EXPECT_TRUE(changed->find("reason=confirm_failed") != std::string::npos);

    // 相同坐标但金边标记不同，按独立鱼影记录。
    const auto gold = audit.observe(PondSkipAuditReason::ConfirmFailed, Point{840, 320}, true, 12.1, 1.0);
    EXPECT_TRUE(gold.has_value());
    EXPECT_TRUE(gold->find("gold=1") != std::string::npos);

    // 超过 3s 后重新出现再次记录。
    const auto expired = audit.observe(PondSkipAuditReason::ConfirmFailed, Point{840, 320}, false, 15.5, 1.0);
    EXPECT_TRUE(expired.has_value());

    EXPECT_EQ(audit.counts().gate_too_far, 2);
    EXPECT_EQ(audit.counts().confirm_failed, 3);
    EXPECT_EQ(audit.counts().total(), 5);
    const std::string summary = audit.format_summary_cn();
    EXPECT_TRUE(summary.find("总跳过 5 次") != std::string::npos);
}

PETIT_TEST(PondSkipAuditTracker_RateLimitsAndFlushesSuppressedCount) {
    PondSkipAuditTracker audit;
    int emitted = 0;
    for (int i = 0; i < 25; ++i) {
        const auto line = audit.observe(
            PondSkipAuditReason::FilterSkipZone, Point{50 + i * 200, 300}, false, 100.0 + i * 0.1, 1.0);
        if (line.has_value()) {
            ++emitted;
        }
    }
    EXPECT_EQ(emitted, static_cast<int>(kPondAuditMaxLogsPerWindow));
    EXPECT_EQ(audit.suppressed_count(), 5);

    // 10s 窗口滑出后放行并注明此前省略数。
    const auto after_window = audit.observe(
        PondSkipAuditReason::AimCancelled, Point{900, 300}, false, 115.0, 1.0);
    EXPECT_TRUE(after_window.has_value());
    EXPECT_TRUE(after_window->find("此前限流省略 5 条") != std::string::npos);
    EXPECT_EQ(audit.suppressed_count(), 0);
}

PETIT_TEST(PondCornerGeometry_SlopeAndAheadValidation) {
    const PondCornerPoint player{640.0, 450.0};

    // 水平前出腿：near=(700, 350), far=(820, 350) -> slope=0.0, ahead=100px。
    const auto level_slope = pond_corner_leg_slope({700.0, 350.0}, {820.0, 350.0}, player, true, false);
    EXPECT_TRUE(level_slope.has_value());
    EXPECT_NEAR(*level_slope, 0.0, 1e-6);

    const auto level_ahead = pond_corner_ahead_px({700.0, 350.0}, {820.0, 350.0}, player, true, false);
    EXPECT_TRUE(level_ahead.has_value());
    EXPECT_NEAR(*level_ahead, 100.0, 1e-6);

    // 倾斜前出腿（slope=0.25）及覆盖斜率（0.0）验证。
    const auto tilted_slope = pond_corner_leg_slope({700.0, 350.0}, {820.0, 380.0}, player, true, false);
    EXPECT_TRUE(tilted_slope.has_value());
    EXPECT_NEAR(*tilted_slope, 0.25, 1e-6);

    const auto raw_ahead = pond_corner_ahead_px({700.0, 350.0}, {820.0, 380.0}, player, true, false);
    EXPECT_TRUE(raw_ahead.has_value());
    // player.y - (350 + (640 - 700) * 0.25) = 450 - (350 - 15) = 115.0
    EXPECT_NEAR(*raw_ahead, 115.0, 1e-6);

    const auto overridden_ahead = pond_corner_ahead_px({700.0, 350.0}, {820.0, 380.0}, player, true, false, 0.0);
    EXPECT_TRUE(overridden_ahead.has_value());
    EXPECT_NEAR(*overridden_ahead, 100.0, 1e-6);

    // 异常几何拦截：丢线、死胡同、横跨 <60px、方向相背、斜率 >0.45。
    EXPECT_FALSE(pond_corner_leg_slope({700.0, 350.0}, {820.0, 350.0}, player, false, false).has_value());
    EXPECT_FALSE(pond_corner_leg_slope({700.0, 350.0}, {820.0, 350.0}, player, true, true).has_value());
    EXPECT_FALSE(pond_corner_leg_slope({700.0, 350.0}, {750.0, 350.0}, player, true, false).has_value());
    EXPECT_FALSE(pond_corner_leg_slope({700.0, 350.0}, {600.0, 350.0}, player, true, false).has_value());
    EXPECT_FALSE(pond_corner_leg_slope({700.0, 350.0}, {800.0, 410.0}, player, true, false).has_value());
}

PETIT_TEST(PondCornerApproachGuard_MedianPriorAndReset) {
    PondCornerApproachGuard guard;
    EXPECT_NEAR(guard.effective_slope(), 0.0, 1e-6);

    // 单帧浅色地面误读 0.40：与水平 0.0 先验取中位数，衰减至 0.20。
    guard.observe_slope(0.40);
    EXPECT_NEAR(guard.effective_slope(), 0.20, 1e-6);

    // 下一帧恢复水平 0.0：median([0.0, 0.0, 0.40]) = 0.0，完全滤除单帧噪声。
    guard.observe_slope(0.0);
    EXPECT_NEAR(guard.effective_slope(), 0.0, 1e-6);

    // 暂停/丢线 reset 后进入真实倾斜弯道（连续两帧 0.30）：median([0.0, 0.30, 0.30]) = 0.30。
    guard.reset();
    EXPECT_EQ(guard.slope_count(), 0u);
    guard.observe_slope(0.30);
    guard.observe_slope(0.30);
    EXPECT_NEAR(guard.effective_slope(), 0.30, 1e-6);
}

PETIT_TEST(PondCornerApproachGuard_StallTapsAndMaxSteps) {
    PondCornerApproachGuard guard;

    // 仅 1 次未推进 (<8px) 不放弃，允许继续点按。
    EXPECT_TRUE(guard.record_tap_progress(120.0, 116.0));
    EXPECT_EQ(guard.stall_taps(), 1);
    EXPECT_FALSE(guard.skipped());

    // 有效推进 (>=8px) 清零停滞计数。
    EXPECT_TRUE(guard.record_tap_progress(116.0, 96.0));
    EXPECT_EQ(guard.stall_taps(), 0);
    EXPECT_FALSE(guard.skipped());

    // 连续 2 次未推进触发放弃回退。
    EXPECT_TRUE(guard.record_tap_progress(96.0, 92.0));
    EXPECT_FALSE(guard.record_tap_progress(92.0, 88.0));
    EXPECT_TRUE(guard.skipped());
    EXPECT_EQ(guard.stall_taps(), kPondCornerStallTaps);

    // 持续推进但达到最大步数上限 (6) 也强制停止接近。
    guard.reset();
    for (int i = 0; i < kPondCornerMaxSteps - 1; ++i) {
        EXPECT_TRUE(guard.record_tap_progress(180.0 - i * 15.0, 165.0 - i * 15.0));
    }
    EXPECT_FALSE(guard.record_tap_progress(105.0, 90.0));
    EXPECT_TRUE(guard.skipped());
    EXPECT_EQ(guard.steps(), kPondCornerMaxSteps);
}

PETIT_TEST(PondFastAimWindow_ContractsOnFastHitsAndResetsOnTimeout) {
    PondFastAimWindow win;
    const Size frame{1280, 720};
    FishShadow normal_fish;
    normal_fish.box = Rect{620, 300, 40, 40};
    normal_fish.is_gold = false;

    EXPECT_TRUE(PondFastAimWindow::eligible(normal_fish, frame));
    EXPECT_NEAR(win.timeout_s(normal_fish, frame, 5.5), 5.5, 1e-6);

    // 连续 4 次快速命中后超时窗口收缩至 max(3.0, max_recent + 1.0) = 3.0s (< 5.5s)。
    for (int i = 0; i < 4; ++i) {
        win.observe(normal_fish, frame, /*hit_cast=*/true, /*timed_out=*/false, 1.2 + 0.1 * i);
    }
    EXPECT_EQ(win.sample_count(), 4u);
    const double contracted = win.timeout_s(normal_fish, frame, 5.5);
    EXPECT_TRUE(contracted < 5.5);
    EXPECT_NEAR(contracted, 3.0, 1e-6);

    // 一旦超时立即清空样本并回退保守上限。
    win.observe(normal_fish, frame, /*hit_cast=*/false, /*timed_out=*/true, 3.0);
    EXPECT_EQ(win.sample_count(), 0u);
    EXPECT_NEAR(win.timeout_s(normal_fish, frame, 5.5), 5.5, 1e-6);
}

PETIT_TEST(PondStallWatchdog_ShortBypassStepCountedInSummary) {
    PondStallWatchdog wd;
    wd.init(10.0, 0, 0);
    wd.record_short_bypass_step();
    wd.record_short_bypass_step();
    EXPECT_EQ(wd.stats().short_reseat_count, 0);
    EXPECT_EQ(wd.stats().short_bypass_steps, 2);
    const std::string bypass_only = wd.stats().format_summary_cn();
    EXPECT_TRUE(bypass_only.find("绕障步=2") != std::string::npos);
    EXPECT_TRUE(bypass_only.find("reseat") == std::string::npos);

    wd.record_short_reseat();
    EXPECT_EQ(wd.stats().short_reseat_count, 1);
    const std::string with_reseat = wd.stats().format_summary_cn();
    EXPECT_TRUE(with_reseat.find("reseat=1") != std::string::npos);
}

PETIT_TEST(PondReseatProgressGuard_IgnoresMicroJitterAndEscalatesOnTimeout) {
    PondReseatProgressGuard guard;
    EXPECT_FALSE(guard.active());
    EXPECT_FALSE(guard.should_escalate_to_bypass(100.0));

    guard.begin(10.0);
    EXPECT_TRUE(guard.active());
    // < 5px 微抖不计入脱困位移。
    EXPECT_FALSE(guard.observe_moved(2.4));
    EXPECT_FALSE(guard.observe_moved(4.9));
    EXPECT_NEAR(guard.progress_px_720(), 0.0, 1e-6);
    EXPECT_FALSE(guard.confirmed_escaped());
    EXPECT_FALSE(guard.should_escalate_to_bypass(12.0));
    // 超过 2.8s 仍无真实位移（哪怕穿插微抖或低纹理帧），必须升级正交绕障。
    EXPECT_TRUE(guard.should_escalate_to_bypass(13.0));

    // 累计有效推进 >= 18px 后确认已脱困，不再升级。
    EXPECT_TRUE(guard.observe_moved(9.5));
    EXPECT_FALSE(guard.confirmed_escaped());
    EXPECT_TRUE(guard.observe_moved(9.5));
    EXPECT_TRUE(guard.confirmed_escaped());
    EXPECT_FALSE(guard.should_escalate_to_bypass(15.0));
}

PETIT_TEST(PondWaterCameraYaw_FacesWaterCentroidAndRespectsDeadband) {
    // 1. 水域已在角色正前方（误差 < 22°），不转镜。
    EXPECT_NEAR(compute_pond_water_camera_yaw_dx720(660.0, 200.0, 640.0, 415.0, 0.215, 22.0, 220.0), 0.0, 1e-6);

    // 2. 水域在右侧（如卡石截图 x=1050, y=350），返回正值向右转镜且限幅 <= 220px。
    const double dx_right =
        compute_pond_water_camera_yaw_dx720(1050.0, 350.0, 640.0, 415.0, 0.215, 22.0, 220.0);
    EXPECT_TRUE(dx_right > 150.0 && dx_right <= 220.0);

    // 3. 水域在左侧，返回负值向左转镜。
    const double dx_left =
        compute_pond_water_camera_yaw_dx720(220.0, 340.0, 640.0, 415.0, 0.215, 22.0, 220.0);
    EXPECT_TRUE(dx_left < -150.0 && dx_left >= -220.0);

    // 4. 水域在角色身后右偏（y=560 > feet_y=415），应大步向右转镜（限幅 220px）。
    const double dx_behind =
        compute_pond_water_camera_yaw_dx720(760.0, 560.0, 640.0, 415.0, 0.215, 22.0, 220.0);
    EXPECT_NEAR(dx_behind, 220.0, 1e-6);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : ::petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed (total "
              << (passed + failed) << ")\n";
    return failed == 0 ? 0 : 1;
}
