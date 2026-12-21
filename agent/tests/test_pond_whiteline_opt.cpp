#include "test_framework.hpp"

#include "../src/pond_cast_audit.hpp"
#include "../src/pond_cast_gate.hpp"
#include "../src/pond_patrol_guard.hpp"
#include "../src/pond_stall_watchdog.hpp"
#include "petit/fish_det_lut.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/pond.hpp"
#include "petit/tasks_v2.hpp"

#include <cmath>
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

PETIT_TEST(PondWaterContinuousSlew_ProportionalDeadbandAndCap) {
    // 1. 水域在正前方 ±10° 内（dx=20, dy_up=215 -> ~5.3°），保持静止不抖动。
    EXPECT_NEAR(compute_pond_continuous_water_slew_dx720(660.0, 200.0, 640.0, 415.0), 0.0, 1e-6);

    // 2. 水域小偏右 ~15°（dx=58, dy_up=215），返回温和正值向右追水。
    const double slew_small_r = compute_pond_continuous_water_slew_dx720(698.0, 200.0, 640.0, 415.0);
    EXPECT_TRUE(slew_small_r > 20.0 && slew_small_r < 45.0);

    // 3. 水域大偏左 ~60°，返回负值且限幅 -55px720。
    const double slew_big_l = compute_pond_continuous_water_slew_dx720(260.0, 200.0, 640.0, 415.0);
    EXPECT_NEAR(slew_big_l, -55.0, 1e-6);
}

PETIT_TEST(RouteMotionDetail_ExcludeWaterMaskRecoversLandDisplacement) {
    // 构造 640x360 灰度纹理帧：上半 60% 为静止伪水域高频纹理（不移动），下半 40% 为陆地纹理（水平平移 +10px）。
    constexpr int kW = 640;
    constexpr int kH = 360;
    constexpr int kWaterH = 216;
    Image prev(kW, kH, PixelFormat::BGR24, 0);
    Image cur(kW, kH, PixelFormat::BGR24, 0);
    Image water_mask(kW / 2, kH / 2, PixelFormat::Gray8, 0);

    auto tex_val = [](int x, int y) -> std::uint8_t {
        const int v = ((x * 13 + y * 29) ^ ((x / 7) * 53 + (y / 5) * 97)) & 0xFF;
        return static_cast<std::uint8_t>(40 + (v % 175));
    };
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* pr = prev.row(y);
        std::uint8_t* cr = cur.row(y);
        for (int x = 0; x < kW; ++x) {
            const std::uint8_t pv = tex_val(x, y);
            const std::uint8_t cv = (y < kWaterH) ? tex_val(x, y) : tex_val((x + 10) % kW, y);
            pr[x * 3 + 0] = pv;
            pr[x * 3 + 1] = pv;
            pr[x * 3 + 2] = pv;
            cr[x * 3 + 0] = cv;
            cr[x * 3 + 1] = cv;
            cr[x * 3 + 2] = cv;
        }
    }
    for (int y = 0; y < kWaterH / 2; ++y) {
        std::uint8_t* mr = water_mask.row(y);
        for (int x = 0; x < kW / 2; ++x) {
            mr[x] = 255;
        }
    }

    // 传入缩小的水域排除掩码后，VO 仅在下半陆地区域估计，准确识别出约 10px 有效位移。
    const auto with_mask = route_motion_detail(prev.view(), cur.view(), water_mask.view());
    EXPECT_TRUE(with_mask.frame_changed);
    EXPECT_EQ(with_mask.status, RouteMotionStatus::Progress);
    EXPECT_TRUE(std::hypot(with_mask.vo_dx_px, with_mask.vo_dy_px) >= 6.0);
}

PETIT_TEST(RouteMotionDetail_Water60PercentNarrowShoreRecoversProgress) {
    constexpr int kW = 640;
    constexpr int kH = 360;
    constexpr int kWaterX = 230;
    constexpr int kWaterY = 155;
    Image prev(kW, kH, PixelFormat::BGR24, 0);
    Image cur(kW, kH, PixelFormat::BGR24, 0);
    Image water_mask(kW, kH, PixelFormat::Gray8, 0);

    auto land_tex = [](int x, int y) -> std::uint8_t {
        const int v = ((x * 17 + y * 31) ^ ((x / 5) * 59 + (y / 7) * 101)) & 0xFF;
        return static_cast<std::uint8_t>(40 + (v % 175));
    };
    auto water_ripple = [](int x, int y, int seed) -> std::uint8_t {
        const int v = ((x * 23 + y * 41 + seed * 97) ^ ((x * 3 + seed) * 19 + y * 13)) & 0xFF;
        return static_cast<std::uint8_t>(v % 60);
    };

    for (int y = 0; y < kH; ++y) {
        std::uint8_t* pr = prev.row(y);
        std::uint8_t* cr = cur.row(y);
        std::uint8_t* mr = water_mask.row(y);
        for (int x = 0; x < kW; ++x) {
            const bool is_water = (y < kWaterY || x < kWaterX);
            if (is_water) {
                mr[x] = 255;
                const std::uint8_t rp = water_ripple(x, y, 1);
                const std::uint8_t rc = water_ripple(x, y, 7);
                pr[x * 3 + 0] = static_cast<std::uint8_t>(165 + rp);
                pr[x * 3 + 1] = static_cast<std::uint8_t>(115 + rp / 2);
                pr[x * 3 + 2] = static_cast<std::uint8_t>(45 + rp / 3);
                cr[x * 3 + 0] = static_cast<std::uint8_t>(165 + rc);
                cr[x * 3 + 1] = static_cast<std::uint8_t>(115 + rc / 2);
                cr[x * 3 + 2] = static_cast<std::uint8_t>(45 + rc / 3);
            } else {
                const std::uint8_t pv = land_tex(x, y);
                const std::uint8_t cv = land_tex(x - 5, y);
                pr[x * 3 + 0] = pv;
                pr[x * 3 + 1] = pv;
                pr[x * 3 + 2] = pv;
                cr[x * 3 + 0] = cv;
                cr[x * 3 + 1] = cv;
                cr[x * 3 + 2] = cv;
            }
        }
    }

    const auto detail = route_motion_detail(prev.view(), cur.view(), water_mask.view());
    const auto vo = nav::VisualOdometry2D{}.estimate(prev.view(), cur.view(), water_mask.view());
    EXPECT_TRUE(detail.frame_changed);
    EXPECT_EQ(detail.status, RouteMotionStatus::Progress);
    EXPECT_TRUE(vo.valid_mask_ratio < 0.55);
    EXPECT_TRUE(vo.inlier_cells >= vo.required_inlier_cells);
}

PETIT_TEST(RouteMotionDetail_LowTextureGrassWithWhiteLineNotFalseUnknown) {
    constexpr int kW = 640;
    constexpr int kH = 360;
    Image prev(kW, kH, PixelFormat::BGR24, 0);
    Image cur(kW, kH, PixelFormat::BGR24, 0);

    // 10 个分散在 4 象限的清晰陆地特征块（避开 HUD 边距与中心角色框），搭配主白线与大片平滑草地。
    struct FeatureBox {
        int x;
        int y;
        int size;
    };
    const FeatureBox features[] = {
        {110, 75, 34},  {200, 80, 34},  {410, 75, 34},  {500, 82, 34},
        {115, 165, 34}, {485, 165, 34}, {115, 250, 34}, {215, 255, 34},
        {405, 250, 34}, {495, 252, 34},
    };

    auto sample_scene = [&](int x, int y, std::uint8_t& b, std::uint8_t& g, std::uint8_t& r) {
        // 大片低纹理平滑草地底色（BGR，避开蓝色水面色域）。
        b = 58;
        g = 118;
        r = 64;
        // 清晰折线白线（含横向与斜向拐角）。
        const int line_y = (x < 340) ? 115 : (115 + (x - 340) / 2);
        if (std::abs(y - line_y) <= 6 && x >= 85 && x <= 555) {
            const int grain = ((x * 11 + y * 19) & 15);
            b = static_cast<std::uint8_t>(226 + grain);
            g = static_cast<std::uint8_t>(232 + grain);
            r = static_cast<std::uint8_t>(230 + grain);
            return;
        }
        // 分散陆地特征纹理（石块/木桩/路径标）。
        for (const auto& f : features) {
            if (x >= f.x && x < f.x + f.size && y >= f.y && y < f.y + f.size) {
                const int lx = x - f.x;
                const int ly = y - f.y;
                const int v = ((lx * 29 + ly * 43) ^ ((lx / 4) * 67 + (ly / 4) * 89)) & 0xFF;
                const std::uint8_t lum = static_cast<std::uint8_t>(35 + (v % 185));
                b = lum;
                g = lum;
                r = lum;
                return;
            }
        }
    };

    for (int y = 0; y < kH; ++y) {
        std::uint8_t* pr = prev.row(y);
        std::uint8_t* cr = cur.row(y);
        for (int x = 0; x < kW; ++x) {
            sample_scene(x, y, pr[x * 3 + 0], pr[x * 3 + 1], pr[x * 3 + 2]);
            const int sx = (x - 6 < 0) ? 0 : (x - 6);
            sample_scene(sx, y, cr[x * 3 + 0], cr[x * 3 + 1], cr[x * 3 + 2]);
        }
    }

    const auto detail = route_motion_detail(prev.view(), cur.view());
    EXPECT_TRUE(detail.frame_changed);
    EXPECT_TRUE(detail.texture_score >= 0.15);
    EXPECT_EQ(detail.status, RouteMotionStatus::Progress);
}

PETIT_TEST(VisualOdometry_SingleFloatingIconStillRejectedUnderAdaptiveCells) {
    constexpr int kW = 640;
    constexpr int kH = 360;
    constexpr int kWaterW = 320;
    Image prev(kW, kH, PixelFormat::BGR24, 95);
    Image cur(kW, kH, PixelFormat::BGR24, 95);
    Image water_mask(kW, kH, PixelFormat::Gray8, 0);

    for (int y = 0; y < kH; ++y) {
        std::uint8_t* mr = water_mask.row(y);
        for (int x = 0; x < kWaterW; ++x) {
            mr[x] = 255;
        }
    }

    // 仅在陆地单个 40x40 区域绘制高纹理浮动图标并平移 +10px，其余陆地完全静止。
    auto icon_tex = [](int lx, int ly) -> std::uint8_t {
        const int v = ((lx * 37 + ly * 53) ^ ((lx / 3) * 71 + (ly / 3) * 97)) & 0xFF;
        return static_cast<std::uint8_t>(20 + (v % 220));
    };
    for (int ly = 0; ly < 40; ++ly) {
        std::uint8_t* pr = prev.row(160 + ly);
        std::uint8_t* cr = cur.row(160 + ly);
        for (int lx = 0; lx < 40; ++lx) {
            const std::uint8_t v = icon_tex(lx, ly);
            const int px = 420 + lx;
            const int cx = 430 + lx;
            pr[px * 3 + 0] = v;
            pr[px * 3 + 1] = v;
            pr[px * 3 + 2] = v;
            cr[cx * 3 + 0] = v;
            cr[cx * 3 + 1] = v;
            cr[cx * 3 + 2] = v;
        }
    }

    const auto vo = nav::VisualOdometry2D{}.estimate(prev.view(), cur.view(), water_mask.view());
    EXPECT_TRUE(vo.valid_mask_ratio < 0.55);
    EXPECT_TRUE(!vo.valid || vo.match_failed || std::hypot(vo.dx_px, vo.dy_px) < 1.2);
}

PETIT_TEST(PondWaterCameraTracker_ZoneScalingAndDeadbandRelease) {
    PondWaterCameraTracker tracker;
    constexpr double kFeetX = 640.0;
    constexpr double kFeetY = 415.0;

    // 1. Ahead 连续 2 拍：第 1 拍不释放，第 2 拍触发 should_release_camera=true。
    const auto a1 = tracker.evaluate(650.0, 200.0, kFeetX, kFeetY);
    EXPECT_EQ(a1.zone, PondWaterZone::Ahead);
    EXPECT_FALSE(a1.should_slew);
    EXPECT_FALSE(a1.should_release_camera);
    const auto a2 = tracker.evaluate(650.0, 200.0, kFeetX, kFeetY);
    EXPECT_EQ(a2.zone, PondWaterZone::Ahead);
    EXPECT_FALSE(a2.should_slew);
    EXPECT_TRUE(a2.should_release_camera);

    // 2. Side 每拍无冷却平滑输出（<=75px）。
    const auto s1 = tracker.evaluate(710.0, 200.0, kFeetX, kFeetY);
    EXPECT_EQ(s1.zone, PondWaterZone::Side);
    EXPECT_TRUE(s1.should_slew);
    EXPECT_FALSE(s1.should_release_camera);
    EXPECT_FALSE(s1.prefer_stop_realign);
    EXPECT_TRUE(s1.dx_720 > 10.0 && s1.dx_720 <= 75.0);

    const auto s2 = tracker.evaluate(860.0, 250.0, kFeetX, kFeetY);
    EXPECT_EQ(s2.zone, PondWaterZone::Side);
    EXPECT_TRUE(s2.should_slew);
    EXPECT_NEAR(s2.dx_720, 75.0, 1e-6);

    // 3. Behind 放宽至 <=115px 且连续 2 拍触发 prefer_stop_realign=true。
    const auto b1 = tracker.evaluate(760.0, 560.0, kFeetX, kFeetY);
    EXPECT_EQ(b1.zone, PondWaterZone::Behind);
    EXPECT_TRUE(b1.should_slew);
    EXPECT_FALSE(b1.prefer_stop_realign);
    EXPECT_TRUE(b1.dx_720 > 75.0 && b1.dx_720 <= 115.0);

    const auto b2 = tracker.evaluate(760.0, 560.0, kFeetX, kFeetY);
    EXPECT_EQ(b2.zone, PondWaterZone::Behind);
    EXPECT_TRUE(b2.should_slew);
    EXPECT_TRUE(b2.prefer_stop_realign);
    EXPECT_NEAR(b2.dx_720, 115.0, 1e-6);

    // 4. observe_skipped() 复位计数并触发 should_release_camera=true。
    const auto sk = tracker.observe_skipped();
    EXPECT_EQ(sk.zone, PondWaterZone::None);
    EXPECT_FALSE(sk.should_slew);
    EXPECT_TRUE(sk.should_release_camera);
    EXPECT_EQ(tracker.deadband_streak(), 0);
    EXPECT_EQ(tracker.behind_streak(), 0);
    EXPECT_EQ(tracker.slew_since_vo(), 0);
}

PETIT_TEST(PondWaterCameraTracker_Behind180HysteresisNoOscillation) {
    PondWaterCameraTracker tracker;
    constexpr double kFeetX = 640.0;
    constexpr double kFeetY = 415.0;
    // dy_up = -150 -> water_y = feet_y + 150 = 565。
    constexpr double kWaterY = kFeetY + 150.0;

    const auto d1 = tracker.evaluate(kFeetX + 3.0, kWaterY, kFeetX, kFeetY);
    const auto d2 = tracker.evaluate(kFeetX - 3.0, kWaterY, kFeetX, kFeetY);
    const auto d3 = tracker.evaluate(kFeetX + 3.0, kWaterY, kFeetX, kFeetY);

    EXPECT_EQ(d1.zone, PondWaterZone::Behind);
    EXPECT_EQ(d2.zone, PondWaterZone::Behind);
    EXPECT_EQ(d3.zone, PondWaterZone::Behind);
    EXPECT_TRUE(d1.should_slew && d2.should_slew && d3.should_slew);
    EXPECT_TRUE(d1.dx_720 > 0.0);
    EXPECT_TRUE(d2.dx_720 > 0.0);
    EXPECT_TRUE(d3.dx_720 > 0.0);
}

PETIT_TEST(PondWaterCameraTracker_YieldsForVoWithoutDeadlock) {
    PondWaterCameraTracker tracker;
    constexpr double kFeetX = 640.0;
    constexpr double kFeetY = 415.0;

    // 连续 8 拍侧方大偏角：前 6 拍持续滑镜，第 7 拍让出 1 拍观测 VO，第 8 拍自动恢复。
    for (int i = 0; i < 6; ++i) {
        const auto d = tracker.evaluate(860.0, 250.0, kFeetX, kFeetY);
        EXPECT_EQ(d.zone, PondWaterZone::Side);
        EXPECT_TRUE(d.should_slew);
        EXPECT_TRUE(d.dx_720 > 0.0 && d.dx_720 <= 75.0);
    }
    const auto yield_tick = tracker.evaluate(860.0, 250.0, kFeetX, kFeetY);
    EXPECT_EQ(yield_tick.zone, PondWaterZone::Side);
    EXPECT_FALSE(yield_tick.should_slew);
    EXPECT_NEAR(yield_tick.dx_720, 0.0, 1e-6);

    const auto resume_tick = tracker.evaluate(860.0, 250.0, kFeetX, kFeetY);
    EXPECT_EQ(resume_tick.zone, PondWaterZone::Side);
    EXPECT_TRUE(resume_tick.should_slew);
    EXPECT_TRUE(resume_tick.dx_720 > 0.0 && resume_tick.dx_720 <= 75.0);
}

PETIT_TEST(PondWeightedWaterCentroid_NearShoreDominatesAndFiltersTinyCornerNoise) {
    constexpr int kMW = 480;
    constexpr int kMH = 288;
    const Size frame{1280, 720};

    // 1. 角落仅 25 像素（<0.25%）返回 std::nullopt。
    Image noise_mask(kMW, kMH, PixelFormat::Gray8, 0);
    for (int y = 0; y < 5; ++y) {
        std::uint8_t* row = noise_mask.row(y);
        for (int x = 0; x < 5; ++x) {
            row[x] = 255;
        }
    }
    EXPECT_FALSE(
        compute_weighted_water_centroid_720(noise_mask.view(), frame, 1.0, 640.0, 415.0).has_value());

    // 2. 近岸右侧（1800 px, 权重 3.0）与远处左侧大片水域（2500 px, 权重 0.4）并存，
    //    尽管远处左侧面积更大，加权质心仍显著偏向近岸右侧（x > 640）。
    Image dual_mask(kMW, kMH, PixelFormat::Gray8, 0);
    for (int y = 136; y < 176; ++y) {
        std::uint8_t* row = dual_mask.row(y);
        for (int x = 270; x < 315; ++x) {
            row[x] = 255;
        }
    }
    for (int y = 20; y < 70; ++y) {
        std::uint8_t* row = dual_mask.row(y);
        for (int x = 15; x < 65; ++x) {
            row[x] = 255;
        }
    }
    const auto centroid =
        compute_weighted_water_centroid_720(dual_mask.view(), frame, 1.0, 640.0, 415.0);
    EXPECT_TRUE(centroid.has_value());
    EXPECT_TRUE(centroid->x > 640.0);
}

PETIT_TEST(PondCameraYawRotation_AllQuadrantsAndOptionalAngles) {
    constexpr double kPi = 3.14159265358979323846;

    // 第一象限 (+45°) 右转 +30° -> +15°
    EXPECT_NEAR(rotate_pond_angle_by_camera_yaw(kPi / 4.0, 30.0), kPi / 12.0, 1e-6);
    // 第二象限 (+135°) 左转 -90° -> +225° 归一化为 -135°
    EXPECT_NEAR(rotate_pond_angle_by_camera_yaw(3.0 * kPi / 4.0, -90.0), -3.0 * kPi / 4.0, 1e-6);
    // 第三象限 (-135°) 右转 +90° -> -225° 归一化为 +135°
    EXPECT_NEAR(rotate_pond_angle_by_camera_yaw(-3.0 * kPi / 4.0, 90.0), 3.0 * kPi / 4.0, 1e-6);
    // 第四象限 (-45°) 右转 +60° -> -105°
    EXPECT_NEAR(rotate_pond_angle_by_camera_yaw(-kPi / 4.0, 60.0), -7.0 * kPi / 12.0, 1e-6);

    // std::nullopt 透传与有值旋转。
    EXPECT_FALSE(rotate_pond_optional_angle_by_camera_yaw(std::nullopt, 45.0).has_value());
    const auto rot_opt = rotate_pond_optional_angle_by_camera_yaw(std::optional<double>{kPi / 2.0}, 45.0);
    EXPECT_TRUE(rot_opt.has_value());
    EXPECT_NEAR(*rot_opt, kPi / 4.0, 1e-6);
}

PETIT_TEST(PondWaterSideLock_InitialDetectionAndTargetBearing) {
    constexpr int kMW = 480;
    constexpr int kMH = 288;
    const Size frame{1280, 720};
    constexpr double kFeetX = 640.0;
    constexpr double kFeetY = 415.0;

    // 1. 左侧水域 -> 锁定 -1；右侧水域 -> 锁定 +1；空掩膜 -> 0。
    Image left_mask(kMW, kMH, PixelFormat::Gray8, 0);
    for (int y = 40; y < 180; ++y) {
        std::uint8_t* row = left_mask.row(y);
        for (int x = 30; x < 170; ++x) row[x] = 255;
    }
    EXPECT_EQ(detect_initial_pond_water_side_720(left_mask.view(), frame, 1.0, kFeetX, kFeetY), -1);

    Image right_mask(kMW, kMH, PixelFormat::Gray8, 0);
    for (int y = 40; y < 180; ++y) {
        std::uint8_t* row = right_mask.row(y);
        for (int x = 310; x < 450; ++x) row[x] = 255;
    }
    EXPECT_EQ(detect_initial_pond_water_side_720(right_mask.view(), frame, 1.0, kFeetX, kFeetY), 1);

    Image empty_mask(kMW, kMH, PixelFormat::Gray8, 0);
    EXPECT_EQ(detect_initial_pond_water_side_720(empty_mask.view(), frame, 1.0, kFeetX, kFeetY), 0);

    // 2. 锁定左侧 (-42°) 时：左前方 -42° 在死区内不转；偏左 -80° 向左转；偏中/右 0° 向右转回左侧。
    EXPECT_NEAR(compute_pond_water_camera_yaw_dx720(460.0, 215.0, kFeetX, kFeetY, 0.215, 14.0, 220.0, -42.0), 0.0, 1e-6);
    EXPECT_TRUE(compute_pond_water_camera_yaw_dx720(340.0, 360.0, kFeetX, kFeetY, 0.215, 14.0, 220.0, -42.0) < -28.0);
    EXPECT_TRUE(compute_pond_water_camera_yaw_dx720(640.0, 200.0, kFeetX, kFeetY, 0.215, 14.0, 220.0, -42.0) > 28.0);

    // 3. 锁定右侧 (+42°) 时对称：右前方 +42° 在死区内不转；偏右 +80° 向右转；偏中 0° 向左转回右侧。
    EXPECT_NEAR(compute_pond_water_camera_yaw_dx720(820.0, 215.0, kFeetX, kFeetY, 0.215, 14.0, 220.0, 42.0), 0.0, 1e-6);
    EXPECT_TRUE(compute_pond_water_camera_yaw_dx720(940.0, 360.0, kFeetX, kFeetY, 0.215, 14.0, 220.0, 42.0) > 28.0);
    EXPECT_TRUE(compute_pond_water_camera_yaw_dx720(640.0, 200.0, kFeetX, kFeetY, 0.215, 14.0, 220.0, 42.0) < -28.0);
}

PETIT_TEST(PondWaterCameraTracker_SideLockedAndMissingWaterRecovery) {
    PondWaterCameraTracker tracker;
    constexpr double kFeetX = 640.0;
    constexpr double kFeetY = 415.0;

    // 1. 锁定左侧 (-1)：水体位于左侧 -72° -> Ahead 死区，连续 2 拍释放。
    const auto l1 = tracker.evaluate(400.0, 337.0, kFeetX, kFeetY, 0.215, -1);
    EXPECT_EQ(l1.zone, PondWaterZone::Ahead);
    EXPECT_FALSE(l1.should_slew);
    const auto l2 = tracker.evaluate(400.0, 337.0, kFeetX, kFeetY, 0.215, -1);
    EXPECT_EQ(l2.zone, PondWaterZone::Ahead);
    EXPECT_TRUE(l2.should_release_camera);

    // 2. 水体滑到正前方 (0°) -> 相对 -42° 目标偏右 +42°，向右转把水体放回左侧。
    const auto drift_center = tracker.evaluate(640.0, 200.0, kFeetX, kFeetY, 0.215, -1);
    EXPECT_EQ(drift_center.zone, PondWaterZone::Side);
    EXPECT_TRUE(drift_center.should_slew);
    EXPECT_TRUE(drift_center.dx_720 > 10.0);

    // 3. 画面丢失水体时，按锁定左侧 (-1) 主动向左回转找水，第 2 拍触发停步对齐。
    const auto m1 = tracker.observe_missing_water(-1, 0.215);
    EXPECT_EQ(m1.zone, PondWaterZone::Behind);
    EXPECT_TRUE(m1.should_slew);
    EXPECT_TRUE(m1.dx_720 < -10.0);
    EXPECT_FALSE(m1.prefer_stop_realign);

    const auto m2 = tracker.observe_missing_water(-1, 0.215);
    EXPECT_EQ(m2.zone, PondWaterZone::Behind);
    EXPECT_TRUE(m2.should_slew);
    EXPECT_TRUE(m2.dx_720 < -10.0);
    EXPECT_TRUE(m2.prefer_stop_realign);

    // 4. 锁定右侧 (+1) 画面丢失水体时向右回转找水。
    tracker.reset();
    const auto r1 = tracker.observe_missing_water(1, 0.215);
    EXPECT_TRUE(r1.should_slew);
    EXPECT_TRUE(r1.dx_720 > 10.0);
}

PETIT_TEST(PondWaterCameraTracker_HeadingCoupledActiveTurn) {
    PondWaterCameraTracker tracker;
    constexpr double kFeetX = 640.0;
    constexpr double kFeetY = 415.0;
    constexpr double kPi = 3.14159265358979323846;

    // 水体质心正好在左前方 -42°（纯水体模式处于死区不转），但白线已左拐 90° (heading = pi)：
    // 必须主动向左转镜 (dx < 0) 跟随白线拐弯，且单镜头控制器下不再触发 prefer_stop_realign 与主拐角门控互殴。
    const auto turn_left_1 =
        tracker.evaluate_with_heading(460.0, 215.0, kFeetX, kFeetY, kPi, 0.215, -1);
    EXPECT_TRUE(turn_left_1.should_slew);
    EXPECT_TRUE(turn_left_1.dx_720 < -40.0);
    EXPECT_FALSE(turn_left_1.prefer_stop_realign);

    const auto turn_left_2 =
        tracker.evaluate_with_heading(460.0, 215.0, kFeetX, kFeetY, kPi, 0.215, -1);
    EXPECT_TRUE(turn_left_2.should_slew);
    EXPECT_TRUE(turn_left_2.dx_720 < -40.0);
    EXPECT_FALSE(turn_left_2.prefer_stop_realign);

    // 白线右拐 90° (heading = 0)，水体仍在右前方 +42°：必须主动向右转镜 (dx > 0)。
    tracker.reset();
    const auto turn_right =
        tracker.evaluate_with_heading(820.0, 215.0, kFeetX, kFeetY, 0.0, 0.215, 1);
    EXPECT_TRUE(turn_right.should_slew);
    EXPECT_TRUE(turn_right.dx_720 > 40.0);

    // 白线直行向上 (heading = -pi/2) 且水体在左前方 -42°：处于死区不乱转。
    tracker.reset();
    const auto straight =
        tracker.evaluate_with_heading(460.0, 215.0, kFeetX, kFeetY, -kPi * 0.5, 0.215, -1);
    EXPECT_EQ(straight.zone, PondWaterZone::Ahead);
    EXPECT_FALSE(straight.should_slew);
}

PETIT_TEST(FishingAudio_KnockDetectorAndGate) {
    constexpr int kSr = 48000;
    constexpr double kPi = 3.14159265358979323846;

    // 1. 构造 0.4s 低电平本底 + 一次典型 3.8 kHz 双弹跳碰钩声（主峰 + 10ms 处二次弹跳 + 14ms 拖尾）+ 0.2s 尾部
    auto make_noise = [](int n, float amp) {
        std::vector<float> v(static_cast<std::size_t>(n), 0.0f);
        std::uint32_t s = 1234567u;
        for (int i = 0; i < n; ++i) {
            s = s * 1664525u + 1013904223u;
            const float u = static_cast<float>(s & 0xFFFFu) / 32768.0f - 1.0f;
            v[static_cast<std::size_t>(i)] = u * amp;
        }
        return v;
    };

    auto pcm = make_noise(kSr, 0.002f); // 1.0 s 背景
    // 在 t = 0.40s 注入碰钩声（2500-6000Hz 带内双峰弹跳，持续 >12ms）
    const int knock_start = static_cast<int>(0.40 * kSr);
    for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
        const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
        const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
        const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
        const double carrier = std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr);
        pcm[static_cast<std::size_t>(knock_start + i)] += static_cast<float>(0.35 * (env1 + env2) * carrier);
    }

    KnockDetector det(kSr);
    const auto hits = det.feed(pcm.data(), pcm.size());
    EXPECT_TRUE(!hits.empty());

    // 2. AudioKnockGate: 抛钩后 0.9s 内入水飞溅不计入碰钩；0.9s 后听见碰钩计入并重置静默时长。
    AudioKnockGate gate;
    gate.set_stream_active(true, 10.0);
    gate.arm(10.0);
    // 喂 0.4s 本底（t=10.4s，处于 0.9s 屏蔽期内）
    gate.feed_float(pcm.data(), static_cast<std::size_t>(0.35 * kSr), kSr, 10.35);
    EXPECT_TRUE(gate.available(10.4));
    EXPECT_EQ(gate.knocks(), 0);
    EXPECT_NEAR(gate.silent_seconds(10.5), 0.0, 1e-6);

    // 在 t=11.5s（屏蔽期 10.9s 之后）喂入碰钩段
    gate.feed_float(pcm.data() + static_cast<std::size_t>(0.35 * kSr),
                    static_cast<std::size_t>(0.35 * kSr), kSr, 11.5);
    EXPECT_TRUE(gate.knocks() >= 1);
    EXPECT_NEAR(gate.silent_seconds(11.5), 0.0, 1e-6);
    EXPECT_NEAR(gate.silent_seconds(19.6), 8.1, 1e-6);

    // 3. 开关默认值与 JSON 解析：默认开启，显式传 false 时关闭。
    EXPECT_TRUE(FixedFishingConfig::from_json("{}").use_knock_audio);
    EXPECT_TRUE(!FixedFishingConfig::from_json(R"({"use_knock_audio":false})").use_knock_audio);
    EXPECT_TRUE(PatrolFishingConfig::from_json("{}").use_knock_audio);
    EXPECT_TRUE(!PatrolFishingConfig::from_json(R"({"use_knock_audio":false})").use_knock_audio);
    EXPECT_TRUE(PatrolFishingConfig::from_json(R"({"use_knock_audio":true})").use_knock_audio);
}

PETIT_TEST(AllDay_ReelButtonBaselineDiffFourLightingPeriods) {
    CoordMapper mapper(1280, 720);
    auto make_bg = [](std::uint8_t b, std::uint8_t g, std::uint8_t r) {
        Image img(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.ptr(0, y);
            for (int x = 0; x < 1280; ++x) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        return img;
    };
    auto paint_ring = [&](Image& img, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
        const double s = mapper.scale();
        const int x0 = static_cast<int>(std::lround(1280 - 245.0 * s));
        const int x1 = static_cast<int>(std::lround(1280 - 45.0 * s));
        const int y0 = static_cast<int>(std::lround(720 - 275.0 * s));
        const int y1 = static_cast<int>(std::lround(720 - 75.0 * s));
        const int cx = (x0 + x1) / 2;
        const int cy = (y0 + y1) / 2;
        const double r_in = 42.0 * s;
        const double r_out = 68.0 * s;
        for (int y = y0; y < y1; ++y) {
            std::uint8_t* row = img.ptr(0, y);
            for (int x = x0; x < x1; ++x) {
                const double d = std::hypot(x - cx, y - cy);
                if (d >= r_in && d <= r_out) {
                    row[x * 3 + 0] = b;
                    row[x * 3 + 1] = g;
                    row[x * 3 + 2] = r;
                }
            }
        }
    };
    auto paint_spool = [&](Image& img) {
        const double s = mapper.scale();
        const int x0 = static_cast<int>(std::lround(1280 - 245.0 * s));
        const int x1 = static_cast<int>(std::lround(1280 - 45.0 * s));
        const int y0 = static_cast<int>(std::lround(720 - 275.0 * s));
        const int y1 = static_cast<int>(std::lround(720 - 75.0 * s));
        const int cx = (x0 + x1) / 2;
        const int cy = (y0 + y1) / 2;
        const double rad = 34.0 * s;
        for (int y = y0; y < y1; ++y) {
            std::uint8_t* row = img.ptr(0, y);
            for (int x = x0; x < x1; ++x) {
                if (std::hypot(x - cx, y - cy) <= rad) {
                    row[x * 3 + 0] = 240;
                    row[x * 3 + 1] = 242;
                    row[x * 3 + 2] = 244;
                }
            }
        }
    };

    // 1. 早晨 (Morning): 柔暖晨光背景 -> 静态不误报，出现亮黄波命中
    {
        const Image base = make_bg(155, 190, 215);
        EXPECT_TRUE(!inspect_reel_button_visual(base.view(), mapper, base.view()).has_yellow_ripple);
        Image rip = base.clone();
        paint_ring(rip, 25, 215, 245);
        EXPECT_TRUE(inspect_reel_button_visual(rip.view(), mapper, base.view()).has_yellow_ripple);
    }
    // 2. 白天 (Day): 强光暖色木桥/沙滩 -> 静态不误报，出现亮黄波命中
    {
        const Image base = make_bg(110, 185, 220);
        EXPECT_TRUE(!inspect_reel_button_visual(base.view(), mapper, base.view()).has_yellow_ripple);
        Image rip = base.clone();
        paint_ring(rip, 20, 220, 250);
        EXPECT_TRUE(inspect_reel_button_visual(rip.view(), mapper, base.view()).has_yellow_ripple);
    }
    // 3. 黄昏 (Dusk): 高饱和橙金夕阳反射（无基线时会命中旧绝对阈值）-> 有基线时彻底抑制，渔轮图标优先
    {
        const Image base = make_bg(30, 198, 232);
        EXPECT_TRUE(inspect_reel_button_visual(base.view(), mapper).has_yellow_ripple);
        EXPECT_TRUE(!inspect_reel_button_visual(base.view(), mapper, base.view()).has_yellow_ripple);
        Image spool = base.clone();
        paint_spool(spool);
        const auto sv = inspect_reel_button_visual(spool.view(), mapper, base.view());
        EXPECT_TRUE(sv.has_reel_spool);
        EXPECT_TRUE(!sv.has_yellow_ripple);
    }
    // 4. 晚上 (Night): 深蓝夜色背景 + 暗夜低亮度黄波 (V=195 < 210) -> 无基线会漏检，有基线凭强 ΔYellow 精准命中
    {
        const Image base = make_bg(45, 32, 24);
        EXPECT_TRUE(!inspect_reel_button_visual(base.view(), mapper, base.view()).has_yellow_ripple);
        Image night_rip = base.clone();
        paint_ring(night_rip, 40, 165, 195);
        EXPECT_TRUE(!inspect_reel_button_visual(night_rip.view(), mapper).has_yellow_ripple);
        EXPECT_TRUE(inspect_reel_button_visual(night_rip.view(), mapper, base.view()).has_yellow_ripple);
    }
}

PETIT_TEST(AllDay_RedLineDarkNightLowVAndSunsetGuard) {
    CoordMapper mapper(1280, 720);
    const Rect roi = mapper.roi("red_line");
    auto make_scene = [&](std::uint8_t bg_b, std::uint8_t bg_g, std::uint8_t bg_r,
                          std::uint8_t ln_b, std::uint8_t ln_g, std::uint8_t ln_r) {
        Image img(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.ptr(0, y);
            for (int x = 0; x < 1280; ++x) {
                row[x * 3 + 0] = bg_b;
                row[x * 3 + 1] = bg_g;
                row[x * 3 + 2] = bg_r;
            }
        }
        // 在 red_line ROI 中央绘制一条 3px 宽、150px 长的斜向红线
        const int cx = roi.x + roi.w / 2;
        const int cy = roi.y + roi.h / 2;
        for (int i = -75; i <= 75; ++i) {
            const int px = cx + i;
            const int py = cy + i / 3;
            for (int dy = -1; dy <= 1; ++dy) {
                if (py + dy >= 0 && py + dy < 720 && px >= 0 && px < 1280) {
                    std::uint8_t* p = img.ptr(px, py + dy);
                    p[0] = ln_b;
                    p[1] = ln_g;
                    p[2] = ln_r;
                }
            }
        }
        return img;
    };

    // 1. 暗夜低亮度红线 (R=122, G=26, B=30, V=122 < 140)：DarkNight 精准检出，Neutral 严格不放宽
    {
        const Image night_img = make_scene(48, 30, 22, 30, 26, 122);
        IlluminantEstimate night_illum{};
        night_illum.cast = IlluminantCast::DarkNight;
        night_illum.is_strong_sunset = false;
        EXPECT_TRUE(RedLineDetector::detect(night_img.view(), mapper, night_illum).has_value());

        IlluminantEstimate day_illum{};
        day_illum.cast = IlluminantCast::Neutral;
        day_illum.is_strong_sunset = false;
        EXPECT_TRUE(!RedLineDetector::detect(night_img.view(), mapper, day_illum).has_value());
    }
    // 2. 白天标准红线 (R=220, G=40, B=45)：Neutral 正常检出
    {
        const Image day_img = make_scene(135, 165, 110, 45, 40, 220);
        IlluminantEstimate day_illum{};
        day_illum.cast = IlluminantCast::Neutral;
        day_illum.is_strong_sunset = false;
        EXPECT_TRUE(RedLineDetector::detect(day_img.view(), mapper, day_illum).has_value());
    }
    // 3. 黄昏静态橙红背景无细红线：WarmSunset 零误报
    {
        Image dusk_bg(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = dusk_bg.ptr(0, y);
            for (int x = 0; x < 1280; ++x) {
                row[x * 3 + 0] = 65;
                row[x * 3 + 1] = 115;
                row[x * 3 + 2] = 210;
            }
        }
        IlluminantEstimate dusk_illum{};
        dusk_illum.cast = IlluminantCast::WarmSunset;
        dusk_illum.is_strong_sunset = true;
        EXPECT_TRUE(!RedLineDetector::detect(dusk_bg.view(), mapper, dusk_illum).has_value());
    }
}

PETIT_TEST(PondFishReachEnvelope_CapturesUpperAndMidRangeShadows) {
    const auto cfg = PondFishingConfig::from_json("{}");
    EXPECT_NEAR(cfg.tuning.wl_min_fish_cy_720, 135.0, 1e-6);
    EXPECT_NEAR(cfg.tuning.wl_max_fish_dist_720, 365.0, 1e-6);
    EXPECT_NEAR(cfg.tuning.confirm_min_score, 30.0, 1e-6);
    EXPECT_TRUE(cfg.tuning.water_watch_during_guide_back);
    EXPECT_NEAR(cfg.tuning.water_watch_min_score, 38.0, 1e-6);

    // 回归 bench21 拐角对角鱼：t=24.5s..37.0s 位于 (510,141)/(734,155)，距脚 303~330px，
    // 在方案 B 包络（cy>=135, d<=365）内且单岸直达，必须放行；跨陆桥目标必须继续被单岸校验拦截。
    const Size frame{1280, 720};
    const Point feet{640, 445};
    Image single_shore_water(320, 180, 1);
    std::fill(single_shore_water.data(), single_shore_water.data() + 320 * 180, 0);
    for (int y = 25; y < 110; ++y) {
        std::uint8_t* row = single_shore_water.ptr(0, y);
        for (int x = 100; x < 260; ++x) {
            row[x] = 255;
        }
    }
    EXPECT_TRUE(detail::pond_has_single_shore(
        single_shore_water.view(), frame, feet, Point{510, 141}, 1.0));
    EXPECT_TRUE(detail::pond_has_single_shore(
        single_shore_water.view(), frame, feet, Point{734, 155}, 1.0));
    EXPECT_TRUE(141.0 >= cfg.tuning.wl_min_fish_cy_720);
    EXPECT_TRUE(std::hypot(510.0 - 640.0, 141.0 - 445.0) <= cfg.tuning.wl_max_fish_dist_720);
    EXPECT_TRUE(155.0 >= cfg.tuning.wl_min_fish_cy_720);
    EXPECT_TRUE(std::hypot(734.0 - 640.0, 155.0 - 445.0) <= cfg.tuning.wl_max_fish_dist_720);

    // 中间插入陆桥（y in [60, 72] 置 0）时，单岸校验必须拦截跨塘目标
    Image split_water = single_shore_water.clone();
    for (int y = 60; y < 72; ++y) {
        std::uint8_t* row = split_water.ptr(0, y);
        for (int x = 100; x < 260; ++x) {
            row[x] = 0;
        }
    }
    EXPECT_TRUE(!detail::pond_has_single_shore(
        split_water.view(), frame, feet, Point{510, 141}, 1.0));
}

PETIT_TEST(CastStrategy_V040AdaptiveProfileAndParse) {
    CastStrategy parsed = CastStrategy::V034Classic;
    EXPECT_TRUE(try_parse_cast_strategy("v040_adaptive", parsed));
    EXPECT_EQ(parsed, CastStrategy::V040Adaptive);
    EXPECT_EQ(std::string(cast_strategy_to_string(CastStrategy::V040Adaptive)), "v040_adaptive");
    EXPECT_TRUE(is_v037_or_newer(CastStrategy::V037FastPrecise));
    EXPECT_TRUE(is_v037_or_newer(CastStrategy::V040Adaptive));
    EXPECT_TRUE(!is_v037_or_newer(CastStrategy::V034Classic));
    const auto p37 = resolve_cast_strategy_profile(CastStrategy::V037FastPrecise);
    const auto p40 = resolve_cast_strategy_profile(CastStrategy::V040Adaptive);
    EXPECT_TRUE(p40.fast_first_jump_min_dist_720 < p37.fast_first_jump_min_dist_720);
    EXPECT_TRUE(p40.nudge_settle_s < p37.nudge_settle_s);
    EXPECT_TRUE(p40.loop_sleep_s < p37.loop_sleep_s);
    EXPECT_TRUE(p40.approach_trigger_dist_720 > p37.approach_trigger_dist_720);
}

PETIT_TEST(AllDay_V040NightGammaLutIdentityDayAndLiftNight) {
    const auto cfg = make_fish_det_lut_preset(FishDetLutPreset::NightGamma, /*enabled=*/true);
    EXPECT_TRUE(cfg.enabled);

    // 白天/早晨高亮度水域：必须零开销直通 identity，不改变白天鱼影检出特征
    FishDetWaterStats day_stats{};
    day_stats.mean_r = 0.42f;
    day_stats.mean_g = 0.50f;
    day_stats.mean_b = 0.44f;
    day_stats.luma = 0.46f;
    day_stats.sample_count = 400;
    const auto day_lut = build_fish_det_lut(day_stats, cfg);
    EXPECT_TRUE(day_lut.is_identity);

    // 暗夜/暮光低亮度水域：自动柔和提亮 gamma < 0.90 提升鱼影对比度
    FishDetWaterStats night_stats{};
    night_stats.mean_r = 0.10f;
    night_stats.mean_g = 0.14f;
    night_stats.mean_b = 0.18f;
    night_stats.luma = 0.13f;
    night_stats.sample_count = 400;
    const auto night_lut = build_fish_det_lut(night_stats, cfg);
    EXPECT_TRUE(!night_lut.is_identity);
    EXPECT_TRUE(night_lut.gamma < 0.90f);
    EXPECT_TRUE(night_lut.lut[1][48] > (48.0f / 255.0f));
}

PETIT_TEST(PondWaterMask_RejectsBrightCyanLampTilePlazaKeepsRealPond) {
    constexpr int kW = 1024;
    constexpr int kH = 576;
    Image frame(kW, kH, 3);
    // 默认暖色陆地背景
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = frame.ptr(0, y);
        for (int x = 0; x < kW; ++x) {
            row[x * 3 + 0] = 60;
            row[x * 3 + 1] = 110;
            row[x * 3 + 2] = 135;
        }
    }
    // 左侧真实池塘水体：橄榄青绿、低频平滑 (BGR≈78,128,74)
    for (int y = 120; y < 500; ++y) {
        std::uint8_t* row = frame.ptr(0, y);
        for (int x = 40; x < 360; ++x) {
            row[x * 3 + 0] = 78;
            row[x * 3 + 1] = 128;
            row[x * 3 + 2] = 74;
        }
    }
    // 右下角“蓝灯”亮青色发光圆点瓷砖广场：48px 瓷砖网格 + 深缝 + 中央白青发光圆点
    for (int y = 320; y < 560; ++y) {
        std::uint8_t* row = frame.ptr(0, y);
        for (int x = 600; x < 980; ++x) {
            const int tx = (x - 600) % 48;
            const int ty = (y - 320) % 48;
            const int dx = tx - 24;
            const int dy = ty - 24;
            if (tx < 3 || ty < 3) {
                // 瓷砖暗缝
                row[x * 3 + 0] = 95;
                row[x * 3 + 1] = 122;
                row[x * 3 + 2] = 90;
            } else if (dx * dx + dy * dy <= 14 * 14) {
                // 发光白青色圆灯
                row[x * 3 + 0] = 185;
                row[x * 3 + 1] = 198;
                row[x * 3 + 2] = 180;
            } else {
                // 浅青色瓷砖底面
                row[x * 3 + 0] = 132;
                row[x * 3 + 1] = 160;
                row[x * 3 + 2] = 122;
            }
        }
    }

    // 构造模拟误分割掩膜（320x180）：左真池塘与右下蓝灯广场都被标成 255
    Image mask_small(320, 180, 1);
    std::fill(mask_small.data(), mask_small.data() + 320 * 180, 0);
    int left_before = 0;
    int right_before = 0;
    for (int sy = 0; sy < 180; ++sy) {
        std::uint8_t* mrow = mask_small.ptr(0, sy);
        const int fy = (sy * kH + kH / 2) / 180;
        for (int sx = 0; sx < 320; ++sx) {
            const int fx = (sx * kW + kW / 2) / 320;
            if (fx >= 40 && fx < 360 && fy >= 120 && fy < 500) {
                mrow[sx] = 255;
                ++left_before;
            } else if (fx >= 600 && fx < 980 && fy >= 320 && fy < 560) {
                mrow[sx] = 255;
                ++right_before;
            }
        }
    }
    int water_px = (left_before + right_before) * 10;
    const int removed = detail::filter_decorative_tiled_water_mask(frame.view(), mask_small, water_px);
    EXPECT_EQ(removed, right_before);

    int left_after = 0;
    int right_after = 0;
    for (int sy = 0; sy < 180; ++sy) {
        const std::uint8_t* mrow = mask_small.ptr(0, sy);
        for (int sx = 0; sx < 320; ++sx) {
            if (mrow[sx] == 0) continue;
            if (sx < 160) ++left_after;
            else ++right_after;
        }
    }
    EXPECT_EQ(left_after, left_before);
    EXPECT_EQ(right_after, 0);
    EXPECT_TRUE(water_px > 0);
}

PETIT_TEST(PondWaterCameraTracker_LCornerNoBackwardFight) {
    // L-shaped pond corner: water locked LEFT (-1), water centroid sits back-left (bearing ≈ -140°,
    // signed_bearing = +140°) or ahead-left (bearing ≈ +8°, signed_bearing = -8°), while white line
    // turns RIGHT (+90°, heading = 0 rad). Must follow heading (+dx), NEVER fight backward (-dx),
    // and NEVER arm prefer_stop_realign against the single corner controller.
    PondWaterCameraTracker tracker{};
    const double dpp = 0.14;
    // Back-left L-corner water centroid: dx = -120, dy_up = -140 -> bearing ≈ -139°, signed = +139°
    const auto d1 = tracker.evaluate_with_heading(
        520.0, 540.0, 640.0, 400.0, 0.0, dpp, /*locked_water_side=*/-1);
    EXPECT_TRUE(d1.should_slew);
    EXPECT_TRUE(d1.dx_720 > 120.0);
    EXPECT_TRUE(!d1.prefer_stop_realign);

    // Ahead-of-corner water centroid: dx = +15, dy_up = +150 -> bearing ≈ +5.7°, signed = -5.7°
    const auto d2 = tracker.evaluate_with_heading(
        655.0, 250.0, 640.0, 400.0, 0.0, dpp, /*locked_water_side=*/-1);
    EXPECT_TRUE(d2.should_slew);
    EXPECT_TRUE(d2.dx_720 > 120.0);
    EXPECT_TRUE(!d2.prefer_stop_realign);

    // Repeated large heading error while water remains on locked side must still not fight via prefer_stop_realign.
    const auto d3 = tracker.evaluate_with_heading(
        520.0, 540.0, 640.0, 400.0, 0.0, dpp, /*locked_water_side=*/-1);
    EXPECT_TRUE(!d3.prefer_stop_realign);
}

PETIT_TEST(PondWaterSideInvariant_FlipsBackwardArm) {
    constexpr double kPi = 3.14159265358979323846;
    const Size frame{1280, 720};
    const double feet_x = 640.0;
    const double feet_y = 400.0;

    // 场景 1：池塘在屏幕右侧 (x in [720, 1120], y in [180, 580])，locked_water_side = +1
    Image right_water(320, 180, 1);
    std::fill(right_water.data(), right_water.data() + 320 * 180, 0);
    for (int y = 45; y < 145; ++y) {
        std::uint8_t* row = right_water.ptr(0, y);
        for (int x = 180; x < 280; ++x) {
            row[x] = 255;
        }
    }
    bool flipped = false;
    // 真前进臂（向上 -pi/2）：水在右侧 -> 不应翻转
    const double fwd_ok = enforce_pond_water_side_angle_720(
        right_water.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5, +1, &flipped);
    EXPECT_TRUE(!flipped);
    EXPECT_TRUE(std::abs(std::remainder(fwd_ok - (-kPi * 0.5), 2.0 * kPi)) < 1e-6);

    // 180° 反向臂（向下 +pi/2）：水在左侧（反侧）-> 必须翻转回 -pi/2
    const double back_fixed = enforce_pond_water_side_angle_720(
        right_water.view(), frame, 1.0, feet_x, feet_y, +kPi * 0.5, +1, &flipped);
    EXPECT_TRUE(flipped);
    EXPECT_TRUE(std::abs(std::remainder(back_fixed - (-kPi * 0.5), 2.0 * kPi)) < 1e-6);

    // 场景 2：90° 凸拐角，池塘在右下方 (x in [600, 1080], y in [440, 680])，locked_water_side = +1
    Image corner_water(320, 180, 1);
    std::fill(corner_water.data(), corner_water.data() + 320 * 180, 0);
    for (int y = 110; y < 170; ++y) {
        std::uint8_t* row = corner_water.ptr(0, y);
        for (int x = 150; x < 270; ++x) {
            row[x] = 255;
        }
    }
    // 真拐角臂（向右 0 rad）：水在下方（即向右走时的右侧）-> 不应翻转
    const double corner_ok = enforce_pond_water_side_angle_720(
        corner_water.view(), frame, 1.0, feet_x, feet_y, 0.0, +1, &flipped);
    EXPECT_TRUE(!flipped);
    EXPECT_TRUE(std::abs(std::remainder(corner_ok - 0.0, 2.0 * kPi)) < 1e-6);

    // 误选反向拐角臂（向左 pi rad）：水在下方（即向左走时的左侧）-> 必须翻转回 0 rad
    const double corner_fixed = enforce_pond_water_side_angle_720(
        corner_water.view(), frame, 1.0, feet_x, feet_y, kPi, +1, &flipped);
    EXPECT_TRUE(flipped);
    EXPECT_TRUE(std::abs(std::remainder(corner_fixed - 0.0, 2.0 * kPi)) < 1e-6);
}

PETIT_TEST(PondUpcomingCorner_DetectsRightAngleAndIgnoresStraight) {
    constexpr double kPi = 3.14159265358979323846;
    const Size frame{1280, 720};
    const double feet_x = 640.0;
    const double feet_y = 400.0;

    auto paint_rect = [](Image& img, int x0, int y0, int x1, int y1) {
        for (int y = std::max(0, y0); y < std::min(img.height(), y1); ++y) {
            std::uint8_t* row = img.ptr(0, y);
            for (int x = std::max(0, x0); x < std::min(img.width(), x1); ++x) {
                row[x] = 255;
            }
        }
    };

    // 1) 直道白线：沿 x=640 一直向上延伸到 y=100（720p）-> 不应触发拐角预瞄
    Image straight(320, 180, 1);
    std::fill(straight.data(), straight.data() + 320 * 180, 0);
    paint_rect(straight, 157, 25, 163, 120);  // 720p: x=[628,652], y=[100,480]
    EXPECT_TRUE(!detect_pond_upcoming_corner_720(
        straight.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5));

    // 2) 左转 90° 拐角：垂直线在 y=300（距脚 100px）截止，向左延伸至 x=480 -> 必须触发拐角预瞄
    Image left_corner(320, 180, 1);
    std::fill(left_corner.data(), left_corner.data() + 320 * 180, 0);
    paint_rect(left_corner, 157, 75, 163, 120);  // 720p: x=[628,652], y=[300,480]
    paint_rect(left_corner, 120, 73, 163, 79);   // 720p: x=[480,652], y=[292,316]
    EXPECT_TRUE(detect_pond_upcoming_corner_720(
        left_corner.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5));

    // 3) 右转 90° 拐角：垂直线在 y=300 截止，向右延伸至 x=800 -> 必须触发拐角预瞄
    Image right_corner(320, 180, 1);
    std::fill(right_corner.data(), right_corner.data() + 320 * 180, 0);
    paint_rect(right_corner, 157, 75, 163, 120);
    paint_rect(right_corner, 157, 73, 200, 79);
    EXPECT_TRUE(detect_pond_upcoming_corner_720(
        right_corner.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5));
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
