#include "test_framework.hpp"

#include "../src/tasks/fishing/pond_cast_audit.hpp"
#include "../src/tasks/fishing/pond_cast_gate.hpp"
#include "../src/tasks/fishing/pond_patrol_guard.hpp"
#include "../src/tasks/fishing/pond_stall_watchdog.hpp"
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

    // 4. 咬钩大水花声检测：纯碰钩声与纯中低频 BGM 起伏不得误触发，宽带持续大水花（500-2500Hz + 2500-6000Hz + 6-12kHz）立即触发且支持 arm() 复位与飞溅屏蔽。
    {
        // 4a. 纯 3.8kHz 碰钩声不触发咬钩
        EXPECT_FALSE(det.bite_detected());
        EXPECT_FALSE(gate.bite_detected());

        // 4b. 纯 800Hz BGM 起伏（无 2500-6000Hz 宽带水花）不得触发咬钩
        auto bgm_swell = make_noise(kSr, 0.004f);
        const int swell_start = static_cast<int>(0.45 * kSr);
        for (int i = 0; i < static_cast<int>(0.08 * kSr); ++i) {
            bgm_swell[static_cast<std::size_t>(swell_start + i)] +=
                static_cast<float>(0.25 * std::sin(2.0 * kPi * 800.0 * static_cast<double>(i) / kSr));
        }
        AudioKnockGate bite_gate;
        bite_gate.set_stream_active(true, 20.0);
        bite_gate.arm(20.0);
        // 模拟 0.65s..1.45s 逐块推流（每块 50ms）
        const int chunk = kSr / 20;
        for (int c = 0; c < 18; ++c) {
            const double t = 20.68 + c * 0.05;
            bite_gate.feed_float(bgm_swell.data() + (c * chunk) % (kSr - chunk),
                                 static_cast<std::size_t>(chunk), kSr, t);
        }
        EXPECT_FALSE(bite_gate.bite_detected());

        // 4b2. 低中频闷水声/钢琴和弦（900Hz+1800Hz+弱3600Hz，无 6-12kHz 高频白水嘶嘶声）不得触发咬钩
        std::vector<float> dull_plop(static_cast<std::size_t>(chunk * 2), 0.0f);
        for (std::size_t i = 0; i < dull_plop.size(); ++i) {
            const double tt = static_cast<double>(i) / kSr;
            dull_plop[i] = static_cast<float>(
                0.28 * std::sin(2.0 * kPi * 900.0 * tt) +
                0.20 * std::sin(2.0 * kPi * 1800.0 * tt) +
                0.04 * std::sin(2.0 * kPi * 3600.0 * tt));
        }
        bite_gate.feed_float(dull_plop.data(), dull_plop.size(), kSr, 21.62);
        EXPECT_FALSE(bite_gate.bite_detected());

        // 4c. 真实咬钩宽带持续水花（900Hz + 1800Hz + 3600Hz + 8500Hz 持续 50ms）立即命中
        std::vector<float> splash(static_cast<std::size_t>(chunk * 2), 0.0f);
        for (std::size_t i = 0; i < splash.size(); ++i) {
            const double tt = static_cast<double>(i) / kSr;
            splash[i] = static_cast<float>(
                0.28 * std::sin(2.0 * kPi * 900.0 * tt) +
                0.22 * std::sin(2.0 * kPi * 1800.0 * tt) +
                0.15 * std::sin(2.0 * kPi * 3600.0 * tt) +
                0.08 * std::sin(2.0 * kPi * 8500.0 * tt));
        }
        bite_gate.feed_float(splash.data(), splash.size(), kSr, 21.70);
        EXPECT_TRUE(bite_gate.bite_detected());

        // 4d. 下一竿 arm() 必须清除咬钩标志并屏蔽 0.9s 入水飞溅
        bite_gate.arm(25.0);
        EXPECT_FALSE(bite_gate.bite_detected());
        bite_gate.feed_float(splash.data(), splash.size(), kSr, 25.30);
        EXPECT_FALSE(bite_gate.bite_detected());
    }

    // 5. KnockDetector 硬化单因子回归：最大时长 26ms、主峰波谷 <=0.55、绝对底噪 >=0.010、
    //    6-12kHz 高频嘶嘶占比 <=0.50、谱峰因子 >=6.5 及静默超时 7.5s 常量校验。
    {
        EXPECT_NEAR(kKnockMaxDurationMs, 26.0, 1e-9);
        EXPECT_NEAR(kKnockAbsPeakMin, 0.010, 1e-9);
        EXPECT_NEAR(kKnockValleyMax, 0.55, 1e-9);
        EXPECT_NEAR(kKnockSpectralCrestMin, 6.5, 1e-9);
        EXPECT_NEAR(kKnockHi2OverKnockMax, 0.50, 1e-9);
        EXPECT_NEAR(kKnockSilenceSeconds, 7.5, 1e-9);

        // 5a. 超长持续音（~48ms > 26ms）即使带波谷与窄带载波也必须被拒绝
        auto long_tone = make_noise(kSr, 0.002f);
        for (int i = 0; i < static_cast<int>(0.052 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env = (t_ms < 5.0) ? 1.0 : ((t_ms < 9.0) ? 0.30 : 0.60);
            long_tone[static_cast<std::size_t>(knock_start + i)] +=
                static_cast<float>(0.35 * env * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        KnockDetector det_long(kSr);
        EXPECT_TRUE(det_long.feed(long_tone.data(), long_tone.size()).empty());

        // 5b. 平坦无波谷持续音（18ms 矩形包络，无 <=0.55*peak 波谷）必须被拒绝
        auto flat_tone = make_noise(kSr, 0.002f);
        for (int i = 0; i < static_cast<int>(0.018 * kSr); ++i) {
            flat_tone[static_cast<std::size_t>(knock_start + i)] +=
                static_cast<float>(0.30 * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        KnockDetector det_flat(kSr);
        EXPECT_TRUE(det_flat.feed(flat_tone.data(), flat_tone.size()).empty());

        // 5c. 静音段极弱微噪（峰值 < kKnockAbsPeakMin=0.010）即使形态匹配也必须被拒绝
        auto weak_knock = make_noise(kSr, 1e-5f);
        for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            weak_knock[static_cast<std::size_t>(knock_start + i)] +=
                static_cast<float>(0.004 * (env1 + env2) * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        KnockDetector det_weak(kSr);
        EXPECT_TRUE(det_weak.feed(weak_knock.data(), weak_knock.size()).empty());

        // 5d. 强 6-12kHz 高频嘶嘶声（hi2/knock > 0.50）必须被拒绝
        auto hiss_knock = make_noise(kSr, 0.002f);
        for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            const double sig = 0.25 * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr) +
                               0.25 * std::sin(2.0 * kPi * 8500.0 * static_cast<double>(i) / kSr);
            hiss_knock[static_cast<std::size_t>(knock_start + i)] += static_cast<float>((env1 + env2) * sig);
        }
        KnockDetector det_hiss(kSr);
        EXPECT_TRUE(det_hiss.feed(hiss_knock.data(), hiss_knock.size()).empty());

        // 5e. 2.5-6kHz 宽带平坦瀑布噪声（谱峰因子 < 6.5）即使包络双峰也必须被拒绝
        auto broadband_knock = make_noise(kSr, 0.002f);
        for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            double sum = 0.0;
            for (int m = 0; m < 20; ++m) {
                const double f = 2650.0 + m * 165.0;
                sum += std::sin(2.0 * kPi * f * static_cast<double>(i) / kSr + static_cast<double>(m) * 0.7);
            }
            broadband_knock[static_cast<std::size_t>(knock_start + i)] +=
                static_cast<float>(0.08 * (env1 + env2) * sum);
        }
        KnockDetector det_bb(kSr);
        EXPECT_TRUE(det_bb.feed(broadband_knock.data(), broadband_knock.size()).empty());
    }
}

PETIT_TEST(FishingAudio_ArmGateZeroFftAndFloatFftEquivalence) {
    constexpr int kSr = 48000;
    constexpr double kPi = 3.14159265358979323846;

    // 构造 1.0s 含碰钩双峰弹跳的 16-bit PCM 信号
    std::vector<std::int16_t> pcm16(static_cast<std::size_t>(kSr), 0);
    std::uint32_t seed = 24681357u;
    const int knock_start = static_cast<int>(0.40 * kSr);
    for (int i = 0; i < kSr; ++i) {
        seed = seed * 1664525u + 1013904223u;
        double s = (static_cast<double>(seed & 0xFFFFu) / 32768.0 - 1.0) * 0.002;
        if (i >= knock_start && i < knock_start + static_cast<int>(0.025 * kSr)) {
            const int j = i - knock_start;
            const double t_ms = static_cast<double>(j) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            s += 0.35 * (env1 + env2) * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(j) / kSr);
        }
        const double clamped = std::clamp(s, -0.99, 0.99);
        pcm16[static_cast<std::size_t>(i)] = static_cast<std::int16_t>(std::lround(clamped * 32767.0));
    }

    // 1. 构造默认未上膛（armed=false）：推 1 秒 PCM16 + float 必须 O(1) 返回、零 200Hz FFT 调用
    AudioKnockGate gate;
    EXPECT_FALSE(gate.is_armed());
    gate.set_stream_active(true, 1.0);
    constexpr std::size_t kChunk = 960; // 20ms @ 48kHz
    for (std::size_t off = 0; off + kChunk <= pcm16.size(); off += kChunk) {
        const double t = 1.0 + static_cast<double>(off + kChunk) / kSr;
        gate.feed_pcm16(pcm16.data() + off, kChunk, kSr, t);
    }
    EXPECT_EQ(gate.hop_fft_count(), static_cast<std::uint64_t>(0));
    EXPECT_EQ(gate.knocks(), 0);
    EXPECT_FALSE(gate.bite_detected());

    // 2. arm() 上膛后恢复实时检测：跳过 0.9s 入水屏蔽后必检出碰钩声
    gate.arm(10.0);
    EXPECT_TRUE(gate.is_armed());
    for (std::size_t off = 0; off + kChunk <= pcm16.size(); off += kChunk) {
        const double t = 11.0 + static_cast<double>(off + kChunk) / kSr;
        gate.feed_pcm16(pcm16.data() + off, kChunk, kSr, t);
    }
    const std::uint64_t armed_hops = gate.hop_fft_count();
    EXPECT_TRUE(armed_hops >= 190u);
    EXPECT_TRUE(gate.knocks() >= 1);
    EXPECT_TRUE(gate.available(12.1));

    // 3. disarm() 解除上膛后必须立即清空计数、停止 200Hz FFT（再推 1 秒 PCM16 零新增 FFT）
    gate.disarm();
    EXPECT_FALSE(gate.is_armed());
    EXPECT_EQ(gate.knocks(), 0);
    EXPECT_FALSE(gate.bite_detected());
    for (std::size_t off = 0; off + kChunk <= pcm16.size(); off += kChunk) {
        const double t = 13.0 + static_cast<double>(off + kChunk) / kSr;
        gate.feed_pcm16(pcm16.data() + off, kChunk, kSr, t);
    }
    EXPECT_EQ(gate.hop_fft_count(), armed_hops);
    EXPECT_EQ(gate.knocks(), 0);

    // 4. 非 48kHz（44.1kHz）重采样路径在 arm() 后仍可复用 scratch 缓冲正常检出碰钩
    constexpr int kSr44 = 44100;
    std::vector<std::int16_t> pcm44(static_cast<std::size_t>(kSr44), 0);
    seed = 97531u;
    const int kStart44 = static_cast<int>(0.40 * kSr44);
    for (int i = 0; i < kSr44; ++i) {
        seed = seed * 1664525u + 1013904223u;
        double s = (static_cast<double>(seed & 0xFFFFu) / 32768.0 - 1.0) * 0.002;
        if (i >= kStart44 && i < kStart44 + static_cast<int>(0.025 * kSr44)) {
            const int j = i - kStart44;
            const double t_ms = static_cast<double>(j) * 1000.0 / kSr44;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            s += 0.35 * (env1 + env2) * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(j) / kSr44);
        }
        pcm44[static_cast<std::size_t>(i)] =
            static_cast<std::int16_t>(std::lround(std::clamp(s, -0.99, 0.99) * 32767.0));
    }
    gate.arm(20.0);
    constexpr std::size_t kChunk44 = 882; // 20ms @ 44.1kHz
    for (std::size_t off = 0; off + kChunk44 <= pcm44.size(); off += kChunk44) {
        const double t = 21.0 + static_cast<double>(off + kChunk44) / kSr44;
        gate.feed_pcm16(pcm44.data() + off, kChunk44, kSr44, t);
    }
    EXPECT_TRUE(gate.knocks() >= 1);

    // 5. 单精度 512 点 FFT 与参考双精度 FFT 的宽带咬钩/碰钩频带能量数值等价校验（相对误差 < 1e-4）
    std::vector<float> test_win(480, 0.0f);
    for (std::size_t i = 0; i < test_win.size(); ++i) {
        const double t = static_cast<double>(i) / kSr;
        const double hann = 0.5 - 0.5 * std::cos(2.0 * kPi * static_cast<double>(i) / 479.0);
        const double sig = 0.28 * std::sin(2.0 * kPi * 900.0 * t) +
                           0.22 * std::sin(2.0 * kPi * 1800.0 * t) +
                           0.15 * std::sin(2.0 * kPi * 3600.0 * t) +
                           0.08 * std::sin(2.0 * kPi * 8500.0 * t);
        test_win[i] = static_cast<float>(sig * hann);
    }
    // 使用双精度参考 FFT 验证各频带能量与单精度 FFT 一致
    std::vector<std::complex<double>> ref_d(512, std::complex<double>(0.0, 0.0));
    std::vector<std::complex<float>> spec_f(512, std::complex<float>(0.0f, 0.0f));
    for (std::size_t i = 0; i < test_win.size(); ++i) {
        ref_d[i] = std::complex<double>(static_cast<double>(test_win[i]), 0.0);
        spec_f[i] = std::complex<float>(test_win[i], 0.0f);
    }
    // 参考双精度 Cooley-Tukey FFT
    for (std::size_t i = 1, j = 0; i < 512u; ++i) {
        std::size_t bit = 256u;
        for (; (j & bit) != 0u; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(ref_d[i], ref_d[j]);
            std::swap(spec_f[i], spec_f[j]);
        }
    }
    for (std::size_t len = 2; len <= 512u; len <<= 1) {
        const double ang_step = -2.0 * kPi / static_cast<double>(len);
        const std::size_t half = len >> 1;
        for (std::size_t i = 0; i < 512u; i += len) {
            for (std::size_t j = 0; j < half; ++j) {
                const double ang = ang_step * static_cast<double>(j);
                const std::complex<double> wd(std::cos(ang), std::sin(ang));
                const std::complex<float> wf(static_cast<float>(wd.real()), static_cast<float>(wd.imag()));
                const auto ud = ref_d[i + j];
                const auto vd = ref_d[i + j + half] * wd;
                ref_d[i + j] = ud + vd;
                ref_d[i + j + half] = ud - vd;
                const auto uf = spec_f[i + j];
                const auto vf = spec_f[i + j + half] * wf;
                spec_f[i + j] = uf + vf;
                spec_f[i + j + half] = uf - vf;
            }
        }
    }
    double ref_total = 0.0, f32_total = 0.0;
    double ref_knock = 0.0, f32_knock = 0.0;
    double ref_bite = 0.0, f32_bite = 0.0;
    double ref_hi2 = 0.0, f32_hi2 = 0.0;
    const double df = static_cast<double>(kSr) / 512.0;
    for (std::size_t k = 0; k <= 256u; ++k) {
        const double pd = std::norm(ref_d[k]);
        const double pf = static_cast<double>(spec_f[k].real() * spec_f[k].real() +
                                              spec_f[k].imag() * spec_f[k].imag());
        ref_total += pd;
        f32_total += pf;
        const double freq = static_cast<double>(k) * df;
        if (freq >= kKnockBandLowHz && freq < kKnockBandHighHz) {
            ref_knock += pd;
            f32_knock += pf;
        }
        if (freq >= kBiteBandLowHz && freq <= kBiteBandHighHz) {
            ref_bite += pd;
            f32_bite += pf;
        }
        if (freq >= kBiteHi2LowHz && freq <= kBiteHi2HighHz) {
            ref_hi2 += pd;
            f32_hi2 += pf;
        }
    }
    EXPECT_NEAR(std::sqrt(f32_total), std::sqrt(ref_total), std::sqrt(ref_total) * 1e-4);
    EXPECT_NEAR(std::sqrt(f32_knock), std::sqrt(ref_knock), std::sqrt(ref_knock) * 1e-4);
    EXPECT_NEAR(std::sqrt(f32_bite), std::sqrt(ref_bite), std::sqrt(ref_bite) * 1e-4);
    EXPECT_NEAR(std::sqrt(f32_hi2), std::sqrt(ref_hi2), std::sqrt(ref_hi2) * 1e-4);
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
    EXPECT_NEAR(cfg.tuning.wl_min_fish_cy_720, 220.0, 1e-6);
    EXPECT_NEAR(cfg.tuning.wl_max_fish_cy_720, 545.0, 1e-6);
    EXPECT_NEAR(cfg.tuning.wl_max_fish_dist_720, 425.0, 1e-6);
    EXPECT_NEAR(cfg.tuning.confirm_min_score, 40.0, 1e-6);
    EXPECT_TRUE(cfg.tuning.water_watch_during_guide_back);
    EXPECT_NEAR(cfg.tuning.water_watch_min_score, 36.0, 1e-6);

    // 校验收紧后的白线可达包络（250 <= cy <= 590, dist <= 280）放行近中岸可达鱼并过滤顶部远岸/底部遮挡鱼，
    // 跨陆桥目标必须继续被单岸校验拦截。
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
        single_shore_water.view(), frame, feet, Point{540, 270}, 1.0));
    EXPECT_TRUE(detail::pond_has_single_shore(
        single_shore_water.view(), frame, feet, Point{720, 280}, 1.0));
    EXPECT_TRUE(270.0 >= cfg.tuning.wl_min_fish_cy_720 && 270.0 <= cfg.tuning.wl_max_fish_cy_720);
    EXPECT_TRUE(std::hypot(540.0 - 640.0, 270.0 - 445.0) <= cfg.tuning.wl_max_fish_dist_720);
    EXPECT_TRUE(280.0 >= cfg.tuning.wl_min_fish_cy_720 && 280.0 <= cfg.tuning.wl_max_fish_cy_720);
    EXPECT_TRUE(std::hypot(720.0 - 640.0, 280.0 - 445.0) <= cfg.tuning.wl_max_fish_dist_720);
    EXPECT_TRUE(141.0 < cfg.tuning.wl_min_fish_cy_720);
    EXPECT_TRUE(605.0 > cfg.tuning.wl_max_fish_cy_720);

    // 中间插入陆桥（y in [60, 72] 置 0）时，单岸校验必须拦截跨塘目标
    Image split_water = single_shore_water.clone();
    for (int y = 60; y < 72; ++y) {
        std::uint8_t* row = split_water.ptr(0, y);
        for (int x = 100; x < 260; ++x) {
            row[x] = 0;
        }
    }
    EXPECT_TRUE(!detail::pond_has_single_shore(
        split_water.view(), frame, feet, Point{540, 200}, 1.0));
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

PETIT_TEST(FishingAudio_LowLevelNoiseDecouplesAvailableAndTrust) {
    constexpr int kSr = 48000;
    constexpr std::size_t kChunk = 960; // 20 ms @ 48 kHz
    constexpr double kPi = 3.14159265358979323846;

    // 有效电平门限必须远高于 PCM16 1-LSB (3.05e-5)，且兼容低电平正常环境音
    EXPECT_TRUE(kKnockEffectiveRmsMin > 10.0 * (1.0 / 32768.0));
    EXPECT_TRUE(kKnockEffectiveRmsMin < 0.001);
    EXPECT_TRUE(kKnockEffectivePeakMin > kKnockEffectiveRmsMin);

    // 1. 持续喂入 1-LSB (-90.3 dBFS, rms ≈ 3.05e-5) 微弱底噪 9.0s：
    //    available() 应为 true（流存活），silence_retract_trusted() 必须为 false（禁止假活跃误收竿）。
    std::vector<std::int16_t> lsb_chunk(kChunk, 0);
    for (std::size_t i = 0; i < kChunk; ++i) {
        lsb_chunk[i] = ((i & 1u) == 0u) ? static_cast<std::int16_t>(1) : static_cast<std::int16_t>(-1);
    }

    AudioKnockGate gate;
    gate.set_stream_active(true, 100.0);
    gate.arm(100.0);
    for (int blk = 1; blk <= 450; ++blk) {
        const double t = 100.0 + static_cast<double>(blk) * 0.02;
        gate.feed_pcm16(lsb_chunk.data(), lsb_chunk.size(), kSr, t);
    }
    EXPECT_TRUE(gate.available(109.0));
    EXPECT_FALSE(gate.silence_retract_trusted(109.0));
    EXPECT_TRUE(gate.silent_seconds(109.0) >= 8.0);
    const AudioCastDiagStats low_diag = gate.cast_diag_stats();
    EXPECT_EQ(low_diag.blocks, static_cast<std::uint64_t>(450));
    EXPECT_EQ(low_diag.nonzero_blocks, static_cast<std::uint64_t>(450));
    EXPECT_EQ(low_diag.effective_blocks, static_cast<std::uint64_t>(0));
    EXPECT_TRUE(low_diag.rms_max > 2.5e-5 && low_diag.rms_max < 4.0e-5);
    EXPECT_TRUE(low_diag.peak_max > 2.5e-5 && low_diag.peak_max < 4.0e-5);

    // 2. 仅 1 块 20ms POP 毛刺 (< 60ms) 后持续 1-LSB 底噪 8.5s：仍不可信任静默提前收竿
    gate.arm(200.0);
    std::vector<std::int16_t> pop_chunk(kChunk, 0);
    for (std::size_t i = 0; i < 64u; ++i) {
        pop_chunk[i] = static_cast<std::int16_t>(650); // peak ≈ 0.02
    }
    gate.feed_pcm16(pop_chunk.data(), pop_chunk.size(), kSr, 200.02);
    for (int blk = 2; blk <= 426; ++blk) {
        const double t = 200.0 + static_cast<double>(blk) * 0.02;
        gate.feed_pcm16(lsb_chunk.data(), lsb_chunk.size(), kSr, t);
    }
    EXPECT_TRUE(gate.available(208.52));
    EXPECT_FALSE(gate.silence_retract_trusted(208.52));
    EXPECT_EQ(gate.cast_diag_stats().effective_blocks, static_cast<std::uint64_t>(1));

    // 3. 真实游戏音量平稳环境音（rms ≈ 0.00115 >= kKnockEffectiveRmsMin）持续 >= 60ms 后转为可信
    gate.arm(300.0);
    std::vector<float> ambient_chunk(kChunk, 0.0f);
    std::uint32_t seed = 424242u;
    for (std::size_t i = 0; i < kChunk; ++i) {
        seed = seed * 1664525u + 1013904223u;
        ambient_chunk[i] = (static_cast<float>(seed & 0xFFFFu) / 32768.0f - 1.0f) * 0.002f;
    }
    for (int blk = 1; blk <= 5; ++blk) {
        gate.feed_float(ambient_chunk.data(), ambient_chunk.size(), kSr, 300.0 + blk * 0.02);
    }
    EXPECT_TRUE(gate.available(300.10));
    EXPECT_TRUE(gate.silence_retract_trusted(300.10));
    EXPECT_EQ(gate.cast_diag_stats().effective_blocks, static_cast<std::uint64_t>(5));

    // 4. 新门控绝不阻碍正常碰钩声检出：1-LSB 底噪流中出现单次真实 3.8kHz 碰钩仍立即检出并解锁可信状态
    gate.arm(400.0);
    std::vector<float> knock_stream(static_cast<std::size_t>(kSr), 0.0f);
    for (int i = 0; i < kSr; ++i) {
        knock_stream[static_cast<std::size_t>(i)] = ((i & 1) == 0) ? (1.0f / 32768.0f) : (-1.0f / 32768.0f);
    }
    const int k_start = static_cast<int>(0.40 * kSr);
    for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
        const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
        const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
        const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
        knock_stream[static_cast<std::size_t>(k_start + i)] +=
            static_cast<float>(0.35 * (env1 + env2) * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
    }
    for (std::size_t off = 0; off + kChunk <= knock_stream.size(); off += kChunk) {
        const double t = 401.0 + static_cast<double>(off + kChunk) / kSr;
        gate.feed_float(knock_stream.data() + off, kChunk, kSr, t);
    }
    EXPECT_TRUE(gate.knocks() >= 1);
    EXPECT_TRUE(gate.silence_retract_trusted(402.0));
}

PETIT_TEST(FishingAudio_CastDiagStatsAccumulationAndArmReset) {
    constexpr int kSr = 48000;
    constexpr std::size_t kChunk = 960;
    constexpr double kPi = 3.14159265358979323846;

    auto make_noise = [](int n, float amp, std::uint32_t seed) {
        std::vector<float> v(static_cast<std::size_t>(n), 0.0f);
        std::uint32_t s = seed;
        for (int i = 0; i < n; ++i) {
            s = s * 1664525u + 1013904223u;
            v[static_cast<std::size_t>(i)] = (static_cast<float>(s & 0xFFFFu) / 32768.0f - 1.0f) * amp;
        }
        return v;
    };

    auto run_single_clip = [&](const std::vector<float>& clip) {
        AudioKnockGate g;
        g.set_stream_active(true, 10.0);
        g.arm(10.0);
        for (std::size_t off = 0; off + kChunk <= clip.size(); off += kChunk) {
            const double t = 11.0 + static_cast<double>(off + kChunk) / kSr;
            g.feed_float(clip.data() + off, kChunk, kSr, t);
        }
        return g.cast_diag_stats();
    };

    const int k_start = static_cast<int>(0.40 * kSr);

    // 1. 验证 6 类 shape_rej_* 诊断计数各自精准命中
    // 1a. shape_rej_abs（峰值 < kKnockAbsPeakMin=0.010）
    {
        auto clip = make_noise(kSr, 1e-5f, 11u);
        for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            clip[static_cast<std::size_t>(k_start + i)] +=
                static_cast<float>(0.004 * (env1 + env2) * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        const auto d = run_single_clip(clip);
        EXPECT_TRUE(d.cand_cnt >= 1u);
        EXPECT_TRUE(d.shape_rej_abs >= 1u);
        EXPECT_TRUE(d.knock_peak_max > 0.0 && d.knock_peak_max < kKnockAbsPeakMin);
        EXPECT_EQ(d.knock_hits, static_cast<std::uint64_t>(0));
    }

    // 1b. shape_rej_dur（超长持续音 ~48ms > 26ms）
    {
        auto clip = make_noise(kSr, 0.002f, 22u);
        for (int i = 0; i < static_cast<int>(0.052 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env = (t_ms < 5.0) ? 1.0 : ((t_ms < 9.0) ? 0.30 : 0.60);
            clip[static_cast<std::size_t>(k_start + i)] +=
                static_cast<float>(0.35 * env * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        const auto d = run_single_clip(clip);
        EXPECT_TRUE(d.cand_cnt >= 1u);
        EXPECT_TRUE(d.shape_rej_dur >= 1u);
        EXPECT_TRUE(d.knock_peak_max >= kKnockAbsPeakMin);
    }

    // 1c. shape_rej_bounce（持续 11ms 过 dur 门，但峰值后 3..25ms 仅 0.28*peak < 0.40 无二次弹跳）
    {
        auto clip = make_noise(kSr, 0.002f, 33u);
        for (int i = 0; i < static_cast<int>(0.013 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env = (t_ms < 2.2) ? 1.0 : 0.28;
            clip[static_cast<std::size_t>(k_start + i)] +=
                static_cast<float>(0.35 * env * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        const auto d = run_single_clip(clip);
        EXPECT_TRUE(d.cand_cnt >= 1u);
        EXPECT_TRUE(d.shape_rej_bounce >= 1u);
    }

    // 1d. shape_rej_valley（前峰 1.0 + 持续高台 0.78 共 15ms：主峰稳落前缘以过 dur/bounce，因无 <=0.55*peak 波谷被 valley 拒收）
    {
        auto clip = make_noise(kSr, 0.002f, 44u);
        for (int i = 0; i < static_cast<int>(0.015 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env = (t_ms < 3.0) ? 1.0 : 0.78;
            clip[static_cast<std::size_t>(k_start + i)] +=
                static_cast<float>(0.30 * env * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
        }
        const auto d = run_single_clip(clip);
        EXPECT_TRUE(d.cand_cnt >= 1u);
        EXPECT_TRUE(d.shape_rej_valley >= 1u);
    }

    // 1e. shape_rej_crest（2.5-6kHz 宽带平坦瀑布噪声，Schroeder 相位保真双峰包络过 dur/bounce/valley，因谱峰因子 < 6.5 被 crest 拒收）
    {
        auto clip = make_noise(kSr, 0.002f, 55u);
        constexpr int kTones = 16;
        for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            double sum = 0.0;
            for (int m = 0; m < kTones; ++m) {
                const double f = 2650.0 + m * 200.0;
                const double phi = kPi * static_cast<double>(m * (m + 1)) / static_cast<double>(kTones);
                sum += std::sin(2.0 * kPi * f * static_cast<double>(i) / kSr + phi);
            }
            clip[static_cast<std::size_t>(k_start + i)] += static_cast<float>(0.09 * (env1 + env2) * sum);
        }
        const auto d = run_single_clip(clip);
        EXPECT_TRUE(d.cand_cnt >= 1u);
        EXPECT_TRUE(d.shape_rej_crest >= 1u);
    }

    // 1f. shape_rej_hi2（6-12kHz 高频嘶嘶声占比 > 0.50）
    {
        auto clip = make_noise(kSr, 0.002f, 66u);
        for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
            const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
            const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
            const double sig = 0.25 * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr) +
                               0.25 * std::sin(2.0 * kPi * 8500.0 * static_cast<double>(i) / kSr);
            clip[static_cast<std::size_t>(k_start + i)] += static_cast<float>((env1 + env2) * sig);
        }
        const auto d = run_single_clip(clip);
        EXPECT_TRUE(d.cand_cnt >= 1u);
        EXPECT_TRUE(d.shape_rej_hi2 >= 1u);
    }

    // 2. 验证块计数、零块/非零块、有效命中（knock_hits + bite_hits）、disarm() 保留与下次 arm() 干净重置
    AudioKnockGate gate;
    gate.set_stream_active(true, 50.0);
    gate.arm(50.0);

    // 2a. 先喂 3 块全零静音（blocks+=3, nonzero_blocks+=0, effective_blocks+=0）
    std::vector<float> zero_chunk(kChunk, 0.0f);
    for (int i = 0; i < 3; ++i) {
        gate.feed_float(zero_chunk.data(), zero_chunk.size(), kSr, 50.66 + i * 0.02);
    }
    // 2b. 再喂 1.0s 正常本底 + 碰钩声（t=50.72..51.72，覆盖 0.9s 屏蔽期后）
    auto bg_and_knock = make_noise(kSr, 0.003f, 77u);
    for (int i = 0; i < static_cast<int>(0.025 * kSr); ++i) {
        const double t_ms = static_cast<double>(i) * 1000.0 / kSr;
        const double env1 = std::exp(-0.5 * std::pow((t_ms - 3.0) / 2.2, 2.0));
        const double env2 = 0.65 * std::exp(-0.5 * std::pow((t_ms - 11.0) / 2.5, 2.0));
        bg_and_knock[static_cast<std::size_t>(k_start + i)] +=
            static_cast<float>(0.35 * (env1 + env2) * std::sin(2.0 * kPi * 3800.0 * static_cast<double>(i) / kSr));
    }
    for (std::size_t off = 0; off + kChunk <= bg_and_knock.size(); off += kChunk) {
        const double t = 50.72 + static_cast<double>(off + kChunk) / kSr;
        gate.feed_float(bg_and_knock.data() + off, kChunk, kSr, t);
    }
    // 2c. 再喂 100ms 真实咬钩大水花（5 块）
    std::vector<float> splash(kChunk * 5, 0.0f);
    for (std::size_t i = 0; i < splash.size(); ++i) {
        const double tt = static_cast<double>(i) / kSr;
        splash[i] = static_cast<float>(
            0.28 * std::sin(2.0 * kPi * 900.0 * tt) +
            0.22 * std::sin(2.0 * kPi * 1800.0 * tt) +
            0.15 * std::sin(2.0 * kPi * 3600.0 * tt) +
            0.08 * std::sin(2.0 * kPi * 8500.0 * tt));
    }
    for (std::size_t off = 0; off + kChunk <= splash.size(); off += kChunk) {
        const double t = 51.80 + static_cast<double>(off + kChunk) / kSr;
        gate.feed_float(splash.data() + off, kChunk, kSr, t);
    }

    const AudioCastDiagStats st = gate.cast_diag_stats();
    EXPECT_EQ(st.blocks, static_cast<std::uint64_t>(3 + 50 + 5));
    EXPECT_EQ(st.nonzero_blocks, static_cast<std::uint64_t>(50 + 5));
    EXPECT_EQ(st.effective_blocks, static_cast<std::uint64_t>(50 + 5));
    EXPECT_TRUE(st.rms_max > 0.15);
    EXPECT_TRUE(st.peak_max > 0.30);
    EXPECT_TRUE(st.knock_peak_max >= kKnockAbsPeakMin);
    EXPECT_TRUE(st.high_frac_max >= kKnockHighFractionMin);
    EXPECT_TRUE(st.z_max >= kKnockZMin);
    EXPECT_TRUE(st.cand_cnt >= 1u);
    EXPECT_TRUE(st.knock_hits >= 1u);
    EXPECT_EQ(st.bite_hits, static_cast<std::uint64_t>(1));
    EXPECT_TRUE(st.bite_s_max >= kBiteAbsEnergyMin);
    EXPECT_TRUE(st.bite_ratio_m1_max >= kBiteMid1RatioMin);
    EXPECT_TRUE(st.bite_ratio_hi1_max >= kBiteHiRatioMin);
    EXPECT_TRUE(st.bite_ratio_hi2_max >= kBiteHi2RatioMin);

    // disarm() 后最后一竿统计仍可读取，方便调用方在收尾后采样
    gate.disarm();
    const AudioCastDiagStats after_disarm = gate.cast_diag_stats();
    EXPECT_EQ(after_disarm.blocks, st.blocks);
    EXPECT_EQ(after_disarm.knock_hits, st.knock_hits);
    EXPECT_EQ(after_disarm.bite_hits, st.bite_hits);

    // 下次 arm() 必须干净清零全部统计字段
    gate.arm(60.0);
    const AudioCastDiagStats reset_st = gate.cast_diag_stats();
    EXPECT_EQ(reset_st.blocks, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.nonzero_blocks, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.effective_blocks, static_cast<std::uint64_t>(0));
    EXPECT_NEAR(reset_st.rms_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.peak_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.knock_peak_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.high_frac_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.z_max, 0.0, 1e-12);
    EXPECT_EQ(reset_st.cand_cnt, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.shape_rej_abs, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.shape_rej_dur, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.shape_rej_bounce, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.shape_rej_valley, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.shape_rej_crest, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.shape_rej_hi2, static_cast<std::uint64_t>(0));
    EXPECT_NEAR(reset_st.bite_s_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.bite_ratio_m1_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.bite_ratio_hi1_max, 0.0, 1e-12);
    EXPECT_NEAR(reset_st.bite_ratio_hi2_max, 0.0, 1e-12);
    EXPECT_EQ(reset_st.knock_hits, static_cast<std::uint64_t>(0));
    EXPECT_EQ(reset_st.bite_hits, static_cast<std::uint64_t>(0));
}
