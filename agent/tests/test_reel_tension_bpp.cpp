#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/network_recovery.hpp"
#include "petit/redline_detector.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "../src/tasks/fishing/core/fishing_reel_guards.hpp"

namespace {

using namespace petit;

void draw_line_bgr(Image& img,
                   int x0,
                   int y0,
                   int x1,
                   int y1,
                   std::uint8_t b,
                   std::uint8_t g,
                   std::uint8_t r,
                   int half_thick = 1) {
    const int steps = std::max(1, static_cast<int>(std::ceil(std::hypot(x1 - x0, y1 - y0) * 2.0)));
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int cx = static_cast<int>(std::lround(x0 + (x1 - x0) * t));
        const int cy = static_cast<int>(std::lround(y0 + (y1 - y0) * t));
        for (int dy = -half_thick; dy <= half_thick; ++dy) {
            const int py = cy + dy;
            if (py < 0 || py >= img.height()) continue;
            std::uint8_t* row = img.row(py);
            for (int dx = -half_thick; dx <= half_thick; ++dx) {
                const int px = cx + dx;
                if (px < 0 || px >= img.width()) continue;
                row[px * 3 + 0] = b;
                row[px * 3 + 1] = g;
                row[px * 3 + 2] = r;
            }
        }
    }
}

void draw_filled_circle(Image& img,
                        int cx,
                        int cy,
                        int radius,
                        std::uint8_t b,
                        std::uint8_t g,
                        std::uint8_t r) {
    const int r2 = radius * radius;
    for (int dy = -radius; dy <= radius; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -radius; dx <= radius; ++dx) {
            const int x = cx + dx;
            if (x < 0 || x >= img.width()) continue;
            if (dx * dx + dy * dy <= r2) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

void draw_white_reel_spool(Image& img) {
    draw_filled_circle(img, 1135, 545, 36, 240, 245, 245);
}

void draw_yellow_ripple_button(Image& img) {
    for (int y = 470; y <= 615; ++y) {
        for (int x = 1060; x <= 1210; ++x) {
            const int dx = x - 1136;
            const int dy = y - 546;
            const int d2 = dx * dx + dy * dy;
            if (d2 >= 56 * 56 && d2 <= 74 * 74) {
                img.set_bgr(x, y, 50, 215, 250);
            }
        }
    }
}

struct TouchEvent {
    double ts = 0.0;
    std::string op;
    int contact = 0;
};

class FakeClock final : public IClock {
public:
    double t = 50.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class RecordingTouch final : public ITouchBackend {
public:
    FakeClock* clock = nullptr;
    bool held = false;
    std::vector<TouchEvent> events;

    bool touch_down(int contact, int, int, int) override {
        if (contact == 0) held = true;
        events.push_back({clock ? clock->now_s() : 0.0, "down", contact});
        return true;
    }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int contact) override {
        if (contact == 0) held = false;
        events.push_back({clock ? clock->now_s() : 0.0, "up", contact});
        return true;
    }
    bool click(int, int, int contact, int) override {
        events.push_back({clock ? clock->now_s() : 0.0, "click", contact});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class LambdaHudProbe final : public IHudProbe {
public:
    explicit LambdaHudProbe(std::function<bool()> fn) : fn_(std::move(fn)) {}
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return fn_ ? fn_() : false; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }

private:
    std::function<bool()> fn_;
};

class LambdaFrames final : public IFrameSource {
public:
    explicit LambdaFrames(std::function<Image(int)> fn) : fn_(std::move(fn)) {}
    Result<Image> capture() override { return Result<Image>::success(fn_(count_++)); }
    int count() const { return count_; }

private:
    std::function<Image(int)> fn_;
    int count_ = 0;
};

// 1. 纯通道颜色分类与帧间色相滞回矩阵校验（对照 FishingTensionDetector.cs:74-77, 278-280）。
PETIT_TEST(TensionColorClassificationAndHysteresisMatrix) {
    // 原始分类：白/浅绿安全、纯黄/暖黄警告、琥珀过渡（原始仍为黄）、退色粉红（原始为白）、纯红/柔红危险。
    EXPECT_EQ(classify_line_tension_raw(255.0, 255.0, 255.0), LineTensionLevel::WhiteSafe);
    EXPECT_EQ(classify_line_tension_raw(190.0, 230.0, 160.0), LineTensionLevel::WhiteSafe);
    EXPECT_EQ(classify_line_tension_raw(255.0, 255.0, 0.0), LineTensionLevel::YellowCaution);
    EXPECT_EQ(classify_line_tension_raw(250.0, 210.0, 60.0), LineTensionLevel::YellowCaution);
    EXPECT_EQ(classify_line_tension_raw(255.0, 165.0, 100.0), LineTensionLevel::YellowCaution); // R-G=90, G-B=65
    EXPECT_EQ(classify_line_tension_raw(240.0, 195.0, 210.0), LineTensionLevel::WhiteSafe);     // R-G=45, G-B=-15
    EXPECT_EQ(classify_line_tension_raw(235.0, 20.0, 20.0), LineTensionLevel::RedDanger);
    EXPECT_EQ(classify_line_tension_raw(215.0, 150.0, 160.0), LineTensionLevel::RedDanger);     // R-G=65, G-B=-10
    EXPECT_EQ(classify_line_tension_raw(120.0, 120.0, 120.0), LineTensionLevel::None);

    // Yellow -> Red 提前触发：琥珀帧 (R-G=90 >= 85) 在无状态/前白下仍为黄，前黄下立即晋升红。
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::YellowCaution, 90.0, 65.0, LineTensionLevel::None),
              LineTensionLevel::YellowCaution);
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::YellowCaution, 90.0, 65.0, LineTensionLevel::WhiteSafe),
              LineTensionLevel::YellowCaution);
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::YellowCaution, 90.0, 65.0, LineTensionLevel::YellowCaution),
              LineTensionLevel::RedDanger);
    // 边界检查：R-G=84 < 85 即使前黄也不误升红。
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::YellowCaution, 84.0, 65.0, LineTensionLevel::YellowCaution),
              LineTensionLevel::YellowCaution);

    // Red -> Red 抗抖动维持：持续琥珀 (R-G=90) 与退色粉红 (R-G=45 >= 40 && G-B=-15 < 0) 均维持 Red。
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::YellowCaution, 90.0, 65.0, LineTensionLevel::RedDanger),
              LineTensionLevel::RedDanger);
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::WhiteSafe, 45.0, -15.0, LineTensionLevel::RedDanger),
              LineTensionLevel::RedDanger);
    // 真正回落至纯白或回冷纯黄时必须干净退出 Red。
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::WhiteSafe, 0.0, 0.0, LineTensionLevel::RedDanger),
              LineTensionLevel::WhiteSafe);
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::YellowCaution, 40.0, 130.0, LineTensionLevel::RedDanger),
              LineTensionLevel::YellowCaution);
    // 退色但 G-B >= 0 且 R-G=45 < 85 不维持红。
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::WhiteSafe, 45.0, 5.0, LineTensionLevel::RedDanger),
              LineTensionLevel::WhiteSafe);
    // None 绝不被滞回凭空捏造为红线。
    EXPECT_EQ(apply_tension_hysteresis(LineTensionLevel::None, 120.0, -10.0, LineTensionLevel::RedDanger),
              LineTensionLevel::None);
}

// 2. 端到端图像管线帧间滞回、无状态向后兼容、清零不串轮与全 ROI 红线安全网校验
//   （对照 AutoFishingReelingVideoTest.FadingRedAndAmberUsePreviousVerifiedColor）。
PETIT_TEST(DetectorInterFrameHysteresisImagePipelineAndResetNoLeak) {
    CoordMapper mapper(1280, 720);
    IlluminantEstimate normal{};
    normal.cast = IlluminantCast::Neutral;
    normal.is_strong_sunset = false;

    auto make_line_scene = [](std::uint8_t b, std::uint8_t g, std::uint8_t r,
                              int x0 = 420, int y0 = 210, int x1 = 920, int y1 = 420) {
        Image img(1280, 720, 3);
        img.fill_bgr(95, 85, 55);
        draw_line_bgr(img, x0, y0, x1, y1, b, g, r, /*half_thick=*/1);
        return img;
    };

    const Image yellow_img = make_line_scene(0, 255, 255);
    const Image amber_img = make_line_scene(100, 165, 255); // R-G=90, G-B=65
    const Image pink_img = make_line_scene(210, 195, 240);  // R-G=45, G-B=-15
    const Image white_img = make_line_scene(255, 255, 255);

    // 2.1 无状态默认调用（向后兼容）：琥珀仍判 Yellow、粉红仍判 White，均不误报红线。
    const auto stateless_amber = RedLineDetector::detect_tension(amber_img.view(), mapper, normal);
    EXPECT_EQ(stateless_amber.raw_level, LineTensionLevel::YellowCaution);
    EXPECT_EQ(stateless_amber.level, LineTensionLevel::YellowCaution);
    EXPECT_FALSE(stateless_amber.promoted_by_hysteresis);
    EXPECT_FALSE(RedLineDetector::detect(amber_img.view(), mapper, normal).has_value());

    const auto stateless_pink = RedLineDetector::detect_tension(pink_img.view(), mapper, normal);
    EXPECT_EQ(stateless_pink.raw_level, LineTensionLevel::WhiteSafe);
    EXPECT_EQ(stateless_pink.level, LineTensionLevel::WhiteSafe);
    EXPECT_FALSE(RedLineDetector::detect(pink_img.view(), mapper, normal).has_value());

    // 2.2 带 RoundLineLock 连续帧状态传递：Yellow -> Amber(晋升 Red) -> Amber(稳态保持 Red) -> Pink(维持 Red) -> White。
    RoundLineLock lock(mapper.roi("red_line"), mapper.scale());
    const auto f1 = RedLineDetector::detect_tension(yellow_img.view(), mapper, normal, &lock);
    EXPECT_EQ(f1.raw_level, LineTensionLevel::YellowCaution);
    EXPECT_EQ(f1.level, LineTensionLevel::YellowCaution);
    EXPECT_EQ(lock.last_level(), LineTensionLevel::YellowCaution);

    const auto f2 = RedLineDetector::detect_tension(amber_img.view(), mapper, normal, &lock);
    EXPECT_EQ(f2.raw_level, LineTensionLevel::YellowCaution);
    EXPECT_EQ(f2.level, LineTensionLevel::RedDanger);
    EXPECT_TRUE(f2.promoted_by_hysteresis);
    EXPECT_EQ(lock.last_level(), LineTensionLevel::RedDanger);

    const auto f3 = RedLineDetector::detect_tension(amber_img.view(), mapper, normal, &lock);
    EXPECT_EQ(f3.level, LineTensionLevel::RedDanger);
    EXPECT_TRUE(f3.promoted_by_hysteresis);
    EXPECT_TRUE(f3.from_lock_region);

    const auto f4 = RedLineDetector::detect_tension(pink_img.view(), mapper, normal, &lock);
    EXPECT_EQ(f4.raw_level, LineTensionLevel::WhiteSafe);
    EXPECT_EQ(f4.level, LineTensionLevel::RedDanger);
    EXPECT_TRUE(f4.promoted_by_hysteresis);
    EXPECT_EQ(lock.last_level(), LineTensionLevel::RedDanger);

    const auto f5 = RedLineDetector::detect_tension(white_img.view(), mapper, normal, &lock);
    EXPECT_EQ(f5.level, LineTensionLevel::WhiteSafe);
    EXPECT_FALSE(f5.promoted_by_hysteresis);
    EXPECT_EQ(lock.last_level(), LineTensionLevel::WhiteSafe);

    // 2.3 清零不串轮：结束在 RedDanger 后执行 lock.reset()，下一轮新帧的琥珀/粉红绝不继承上一轮红态。
    const auto f_back_red = RedLineDetector::detect_tension(
        make_line_scene(20, 20, 240).view(), mapper, normal, &lock);
    EXPECT_EQ(f_back_red.level, LineTensionLevel::RedDanger);
    EXPECT_EQ(lock.last_level(), LineTensionLevel::RedDanger);
    lock.reset();
    EXPECT_EQ(lock.last_level(), LineTensionLevel::None);
    EXPECT_FALSE(lock.region().has_value());

    const auto fresh_pink = RedLineDetector::detect_tension(pink_img.view(), mapper, normal, &lock);
    EXPECT_EQ(fresh_pink.level, LineTensionLevel::WhiteSafe);
    EXPECT_FALSE(fresh_pink.promoted_by_hysteresis);
    lock.reset();
    const auto fresh_amber = RedLineDetector::detect_tension(amber_img.view(), mapper, normal, &lock);
    EXPECT_EQ(fresh_amber.level, LineTensionLevel::YellowCaution);
    EXPECT_FALSE(fresh_amber.promoted_by_hysteresis);

    // 2.4 锁定白线时仍由全 ROI 严格红线安全网兜底：左侧锁定静态白线，右侧出现真实红线必须立即检出 RedDanger。
    RoundLineLock white_lock(mapper.roi("red_line"), mapper.scale());
    const Image left_white = make_line_scene(250, 250, 250, 220, 200, 360, 380);
    EXPECT_EQ(RedLineDetector::detect_tension(left_white.view(), mapper, normal, &white_lock).level,
              LineTensionLevel::WhiteSafe);
    EXPECT_EQ(RedLineDetector::detect_tension(left_white.view(), mapper, normal, &white_lock).level,
              LineTensionLevel::WhiteSafe);
    EXPECT_TRUE(white_lock.region().has_value());

    Image white_and_far_red = left_white.clone();
    draw_line_bgr(white_and_far_red, 820, 210, 960, 420, 20, 20, 245, 1);
    const auto caught_red = RedLineDetector::detect_tension(white_and_far_red.view(), mapper, normal, &white_lock);
    EXPECT_EQ(caught_red.level, LineTensionLevel::RedDanger);
    EXPECT_TRUE(caught_red.from_strict_red);

    // 2.5 竖直黄线与水平白线均能通过 1D 双向 Top-Hat 准确检出。
    const Image vert_yellow = make_line_scene(0, 255, 255, 640, 170, 640, 430);
    EXPECT_EQ(RedLineDetector::detect_tension(vert_yellow.view(), mapper, normal).level,
              LineTensionLevel::YellowCaution);
    const Image horiz_white = make_line_scene(245, 248, 250, 360, 310, 760, 310);
    EXPECT_EQ(RedLineDetector::detect_tension(horiz_white.view(), mapper, normal).level,
              LineTensionLevel::WhiteSafe);
}

// 3. _redLatched 早红防抖锁：单帧颜色跌落或水花瞬态失线绝不误重置红线宽限，必须连续 >=2 帧安全态才解锁
//   （对照 AutoFishingReelingVideoTest.EarlyRedGraceCannotRestartAfterAOneFrameDropout）。
PETIT_TEST(RedLatchedNeverResetsGraceOnSingleDropoutOrTransientLoss) {
    const BackendCapability cap = capability_for_backend(BackendMode::Shizuku);
    ReelTensionConfig tcfg{}; // 第1轮停滞红线宽限 60ms，第2+轮 20ms，失线松手 80ms

    // 3.1 单帧 WhiteSafe 跌落绝不重置 red_since，回到红线时直接跨越宽限进入恢复态。
    {
        RedLinePulser pulser(cap, 2, 0.35, tcfg);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.000, true, true}),
                  PulseAction::HoldContinuous);
        EXPECT_FALSE(pulser.red_latched());

        // t=0.020 初见红线：立即置位 red_latched，处于第 1 轮 60ms 宽限窗内 -> RedGraceHold。
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 0.020, true, true}),
                  PulseAction::RedGraceHold);
        EXPECT_TRUE(pulser.red_latched());
        EXPECT_TRUE(pulser.should_be_released_for_capture());
        EXPECT_FALSE(pulser.in_red_mode());

        // t=0.050 单帧跌落为 WhiteSafe（safe_streak=1 < 2）：锁不解除、必须松手、严禁重置宽限计时。
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.050, true, true}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.red_latched());
        EXPECT_FALSE(pulser.in_red_mode());
        EXPECT_EQ(pulser.safe_streak(), 1);

        // t=0.085 红线复现：距 0.020 已过 65ms >= 60ms -> 立即切入 in_red_mode（绝未重置宽限！）。
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 0.085, true, true}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.in_red_mode());
        EXPECT_TRUE(pulser.red_latched());
        EXPECT_EQ(pulser.red_event_count(), 1);

        // 到达脉冲点按窗口（0.085 + 0.060 = 0.145s）-> PulseTapNow。
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 0.150, true, true}),
                  PulseAction::PulseTapNow);
        pulser.mark_pulse_finished(0.305);

        // 恢复期中穿插失线与黄线：任何中断均清零 safe_streak，必须连续 2 帧有证据 WhiteSafe 才解锁。
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.360, false, true}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.in_red_mode());
        EXPECT_EQ(pulser.safe_streak(), 1);

        EXPECT_EQ(pulser.update_tension({LineTensionLevel::None, 0.380, false, false}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.in_red_mode());
        EXPECT_TRUE(pulser.red_latched());
        EXPECT_EQ(pulser.safe_streak(), 0);

        EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 0.400, false, true}),
                  PulseAction::PulseTapNow); // 0.400 >= 0.305 + 0.045，恢复期黄线继续点放
        pulser.mark_pulse_finished(0.555);
        EXPECT_TRUE(pulser.in_red_mode());
        EXPECT_EQ(pulser.safe_streak(), 0);

        // 连续 2 帧 WhiteSafe：第 1 帧仍锁，第 2 帧解锁并进入第 2 轮！
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.610, false, true}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.in_red_mode());
        EXPECT_TRUE(pulser.red_latched());
        EXPECT_EQ(pulser.round_count(), 1);

        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.640, false, true}),
                  PulseAction::HoldContinuous);
        EXPECT_FALSE(pulser.in_red_mode());
        EXPECT_FALSE(pulser.red_latched());
        EXPECT_EQ(pulser.round_count(), 2);
    }

    // 3.2 早红宽限内遭遇瞬态失线（水花遮挡 None）同样绝不重置宽限计时，并立即松手。
    {
        RedLinePulser pulser(cap, 2, 0.35, tcfg);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.000, true, true}),
                  PulseAction::RedGraceHold);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::None, 1.030, true, false}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.red_latched());
        // t=1.065（距 1.000 已过 65ms >= 60ms）-> 直接入恢复态。
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.065, true, true}),
                  PulseAction::ReleaseAndWait);
        EXPECT_TRUE(pulser.in_red_mode());
    }

    // 3.3 非红态失线行为：
    //     - 默认方案 1A（non_red_missing_line_release=false）：未触红前海浪遮挡白/黄线保持 HoldContinuous，严禁未红先松手；
    //     - 显式开启 non_red_missing_line_release=true 时保留旧连续 2 帧或 >=80ms 失线安全松手契约。
    {
        RedLinePulser pulser_1a(cap, 2, 0.35, tcfg);
        EXPECT_EQ(pulser_1a.update_tension({LineTensionLevel::WhiteSafe, 0.000, false, true}),
                  PulseAction::HoldContinuous);
        EXPECT_EQ(pulser_1a.update_tension({LineTensionLevel::None, 0.030, true, false}),
                  PulseAction::HoldContinuous);
        EXPECT_EQ(pulser_1a.update_tension({LineTensionLevel::None, 0.060, true, false}),
                  PulseAction::HoldContinuous);
        EXPECT_EQ(pulser_1a.update_tension({LineTensionLevel::None, 0.120, true, false}),
                  PulseAction::HoldContinuous);

        ReelTensionConfig opt_in_cfg = tcfg;
        opt_in_cfg.non_red_missing_line_release = true;
        RedLinePulser pulser(cap, 2, 0.35, opt_in_cfg);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.000, false, true}),
                  PulseAction::HoldContinuous);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::None, 0.030, true, false}),
                  PulseAction::HoldContinuous); // 单帧短缺 <80ms
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::None, 0.060, true, false}),
                  PulseAction::ReleaseAndWait); // 连续 2 帧失线 -> 安全松手

        pulser.reset();
        EXPECT_EQ(pulser.round_count(), 1);
        EXPECT_FALSE(pulser.red_latched());
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.000, false, true}),
                  PulseAction::HoldContinuous);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::None, 0.085, true, false}),
                  PulseAction::ReleaseAndWait); // 单帧但失线超 80ms -> 安全松手
    }
}

// 4. YellowPreempt 显式开关 + 轮次收紧红线容忍窗口（默认关闭：白/黄全程满拉，开启时保留第 2+ 轮预泄压）。
PETIT_TEST(YellowPreemptRound1VsRound2PlusAndTightenedGrace) {
    const BackendCapability cap = capability_for_backend(BackendMode::Shizuku);
    ReelTensionConfig tcfg{};
    tcfg.yellow_preempt_enabled = true;
    RedLinePulser pulser(cap, 2, 0.35, tcfg);

    // ---- 第 1 轮 ----
    EXPECT_EQ(pulser.round_count(), 1);
    EXPECT_NEAR(pulser.effective_red_grace_s(true), 0.060, 1e-9);
    EXPECT_NEAR(pulser.effective_red_grace_s(false), 0.220, 1e-9);
    EXPECT_NEAR(pulser.pulse_duration_s(), cap.red_tap_pulse_s, 1e-9);

    // 第 1 轮持续黄线停滞 500ms (>= 280ms) 绝不提前预泄压，保持全速拉线。
    for (int ms = 0; ms <= 500; ms += 50) {
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, ms / 1000.0, /*stalled=*/true, true}),
                  PulseAction::HoldContinuous);
    }
    EXPECT_EQ(pulser.yellow_preempt_count(), 0);
    EXPECT_FALSE(pulser.in_red_mode());

    // 第 1 轮鱼靠近时红线宽限可达 220ms：+180ms 仍在 RedGraceHold，+220ms 切入恢复态。
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.000, /*stalled=*/false, true}),
              PulseAction::RedGraceHold);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.180, /*stalled=*/false, true}),
              PulseAction::RedGraceHold);
    EXPECT_FALSE(pulser.in_red_mode());
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.220, /*stalled=*/false, true}),
              PulseAction::ReleaseAndWait);
    EXPECT_TRUE(pulser.in_red_mode());

    // 连续 2 帧 WhiteSafe 结束第 1 轮 -> 推进至第 2 轮！
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 1.300, false, true}),
              PulseAction::ReleaseAndWait);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 1.340, false, true}),
              PulseAction::HoldContinuous);
    EXPECT_EQ(pulser.round_count(), 2);

    // ---- 第 2 轮 ----
    // 轮次收紧：红线宽限从 60..220ms 收紧至 20..65ms，脉冲时长按 0.85 收紧。
    EXPECT_NEAR(pulser.effective_red_grace_s(true), 0.020, 1e-9);
    EXPECT_NEAR(pulser.effective_red_grace_s(false), 0.065, 1e-9);
    EXPECT_TRUE(pulser.pulse_duration_s() < cap.red_tap_pulse_s);

    // 第 2 轮鱼持续有效靠近（is_fish_stalled=false）时，持续黄线 450ms 不打断拉线。
    for (int ms = 2000; ms <= 2450; ms += 50) {
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, ms / 1000.0, /*stalled=*/false, true}),
                  PulseAction::HoldContinuous);
    }
    EXPECT_EQ(pulser.yellow_preempt_count(), 0);

    // 重回安全态清零黄线计时后，再进入第 2 轮停滞黄线：250ms 仍拉，280ms 精准触发预泄压松手！
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 2.500, false, true}),
              PulseAction::HoldContinuous);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 3.000, /*stalled=*/true, true}),
              PulseAction::HoldContinuous);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 3.250, /*stalled=*/true, true}),
              PulseAction::HoldContinuous);
    EXPECT_FALSE(pulser.yellow_preempt_active());

    EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 3.280, /*stalled=*/true, true}),
              PulseAction::ReleaseAndWait);
    EXPECT_TRUE(pulser.in_red_mode());
    EXPECT_TRUE(pulser.yellow_preempt_active());
    EXPECT_EQ(pulser.yellow_preempt_count(), 1);

    // 预泄压冷却 red_release_s (45ms) 后进入高频点按泄压。
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 3.330, /*stalled=*/true, true}),
              PulseAction::PulseTapNow);
    pulser.mark_pulse_finished(3.462);

    // 连续 2 帧 WhiteSafe 退出预泄压 -> 推进至第 3 轮！
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 3.510, false, true}),
              PulseAction::ReleaseAndWait);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 3.550, false, true}),
              PulseAction::HoldContinuous);
    EXPECT_FALSE(pulser.yellow_preempt_active());
    EXPECT_EQ(pulser.round_count(), 3);

    // 第 3 轮红线停滞宽限严格收紧为 20ms（+15ms RedGraceHold，+20ms 入恢复态）。
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 4.000, /*stalled=*/true, true}),
              PulseAction::RedGraceHold);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 4.015, /*stalled=*/true, true}),
              PulseAction::RedGraceHold);
    EXPECT_FALSE(pulser.in_red_mode());
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 4.020, /*stalled=*/true, true}),
              PulseAction::ReleaseAndWait);
    EXPECT_TRUE(pulser.in_red_mode());
}

// 5. 鱼线靠近进展追踪器：区分靠近/停滞并拒绝异常跳变与失线。
PETIT_TEST(LineProgressTrackerDetectsApproachStallAndRejectsJumps) {
    ReelLineProgressTracker tracker(12.0);
    auto make_hit = [](double len) {
        TensionLineHit h{};
        h.level = LineTensionLevel::YellowCaution;
        h.raw_level = LineTensionLevel::YellowCaution;
        h.length = len;
        return h;
    };

    // 停滞（长度恒定 260px）：返回 is_stalled=true。
    EXPECT_TRUE(tracker.observe(0.00, make_hit(260.0), 1.0));
    EXPECT_TRUE(tracker.observe(0.06, make_hit(260.0), 1.0));
    EXPECT_TRUE(tracker.observe(0.14, make_hit(260.0), 1.0));
    EXPECT_TRUE(tracker.has_motion_evidence());
    EXPECT_TRUE(tracker.is_stalled());

    // 明显拉近（长度每 0.05s 缩短 6px -> 120 px/s >> 12 px/s）：返回 is_stalled=false。
    tracker.reset();
    EXPECT_TRUE(tracker.observe(1.00, make_hit(300.0), 1.0));
    EXPECT_TRUE(tracker.observe(1.05, make_hit(294.0), 1.0));
    EXPECT_FALSE(tracker.observe(1.12, make_hit(285.0), 1.0));
    EXPECT_TRUE(tracker.has_motion_evidence());
    EXPECT_FALSE(tracker.is_stalled());
    EXPECT_TRUE(tracker.approach_vel_720() > 100.0);

    // 异常端点大跳变 (>90px) 或失线 -> 立即清空历史并保守回退 is_stalled=true。
    EXPECT_TRUE(tracker.observe(1.16, make_hit(140.0), 1.0));
    EXPECT_FALSE(tracker.has_motion_evidence());
    EXPECT_TRUE(tracker.is_stalled());

    EXPECT_TRUE(tracker.observe(1.20, TensionLineHit{}, 1.0));
    EXPECT_FALSE(tracker.has_motion_evidence());
    EXPECT_TRUE(tracker.is_stalled());
}

// 6. fishing.json 统一热配置解析与越界安全钳制（不引入平行配置）。
PETIT_TEST(ReelTuningProfileParsesAndClampsNewTensionFields) {
    // 6.1 仓库默认 fishing.json 与 ReelTuningProfile C++ 默认值 1:1 对齐。
    if (const char* env_res = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_res && *env_res) {
        ResourceResolver resolver{std::filesystem::path(env_res), std::filesystem::path{}};
        const auto loaded = load_fishing_tuning_profile(&resolver);
        const ReelTuningProfile def{};
        EXPECT_NEAR(loaded->reel.round1_red_min_grace_s, def.round1_red_min_grace_s, 1e-9);
        EXPECT_NEAR(loaded->reel.round1_red_max_grace_s, def.round1_red_max_grace_s, 1e-9);
        EXPECT_NEAR(loaded->reel.late_red_min_grace_s, def.late_red_min_grace_s, 1e-9);
        EXPECT_NEAR(loaded->reel.late_red_max_grace_s, def.late_red_max_grace_s, 1e-9);
        EXPECT_NEAR(loaded->reel.yellow_preempt_s, def.yellow_preempt_s, 1e-9);
        EXPECT_NEAR(loaded->reel.missing_line_release_s, def.missing_line_release_s, 1e-9);
        EXPECT_NEAR(loaded->reel.approach_min_vel_720, def.approach_min_vel_720, 1e-9);
        EXPECT_NEAR(loaded->reel.late_pulse_tap_scale, def.late_pulse_tap_scale, 1e-9);
        EXPECT_EQ(loaded->reel.yellow_preempt_enabled, def.yellow_preempt_enabled);
        EXPECT_EQ(loaded->reel.non_red_missing_line_release, def.non_red_missing_line_release);
        EXPECT_FALSE(def.yellow_preempt_enabled);
        EXPECT_FALSE(def.non_red_missing_line_release);
    }

    // 6.2 越界与 max < min 倒挂配置必须安全钳制且保持 max >= min 不变量。
    const common::TaskProfile bad_prof = common::TaskProfile::from_json_layers({R"({
        "reel": {
            "round1_red_min_grace_s": 0.90,
            "round1_red_max_grace_s": 0.05,
            "late_red_min_grace_s": 0.80,
            "late_red_max_grace_s": 0.01,
            "yellow_preempt_s": 0.01,
            "missing_line_release_s": 9.0,
            "approach_min_vel_720": -10.0,
            "late_pulse_tap_scale": 0.10
        }
    })"});
    const FishingTuningProfile parsed = FishingTuningProfile::from_task_profile(bad_prof);
    EXPECT_NEAR(parsed.reel.round1_red_min_grace_s, 0.25, 1e-9);
    EXPECT_NEAR(parsed.reel.round1_red_max_grace_s, 0.25, 1e-9);
    EXPECT_NEAR(parsed.reel.late_red_min_grace_s, 0.15, 1e-9);
    EXPECT_NEAR(parsed.reel.late_red_max_grace_s, 0.15, 1e-9);
    EXPECT_NEAR(parsed.reel.yellow_preempt_s, 0.08, 1e-9);
    EXPECT_NEAR(parsed.reel.missing_line_release_s, 0.40, 1e-9);
    EXPECT_NEAR(parsed.reel.approach_min_vel_720, 2.0, 1e-9);
    EXPECT_NEAR(parsed.reel.late_pulse_tap_scale, 0.50, 1e-9);
}

// 7. run_reel_loop 端到端闭环：
//    - Subcase A: 第 1 轮 Yellow->Amber 滞回升红 + 粉红维持 -> 双白切第 2 轮 -> 第 2 轮停滞黄线预泄压点放（全程抓帧不按压）
//    - Subcase B: 重入 run_reel_loop 状态彻底清零（第 1 轮红线结束，第 2 轮纯琥珀绝不误触红线）
//    - Subcase C: ordinary_ripple_mode 普通鱼零 OCR 极速连点 100% 不受张力检测影响
PETIT_TEST(RunReelLoopEndToEnd_HysteresisYellowPreemptNoCrossRoundLeakAndOrdinaryUnaffected) {
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(95, 85, 55);

    // ---- Subcase A: 第 1 轮滞回升红 -> 双白进第 2 轮 -> 第 2 轮纯停滞黄线触发预泄压 ----
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        bool saw_first_red_capture = false;
        bool red_capture_held_violation = false;
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 3.25; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.015);
            Image img = calm.clone();
            const double dt = clock.now_s() - t0;
            if (dt < 3.25) {
                draw_white_reel_spool(img);
            }
            if (dt < 1.15) {
                // 起竿保护期：白线
                draw_line_bgr(img, 420, 210, 920, 420, 250, 250, 250, 1);
            } else if (dt < 1.24) {
                // 第 1 轮先见黄线（建立 prev=Yellow）
                draw_line_bgr(img, 420, 210, 920, 420, 0, 255, 255, 1);
            } else if (dt < 1.42) {
                // 琥珀过渡帧：依靠帧间色相滞回提前升为 RedDanger！
                if (!saw_first_red_capture) {
                    saw_first_red_capture = true;
                } else if (touch.held) {
                    red_capture_held_violation = true;
                }
                draw_line_bgr(img, 420, 210, 920, 420, 100, 165, 255, 1);
            } else if (dt < 1.56) {
                // 退色粉红：依靠 Red->Red 滞回维持 RedDanger！
                if (saw_first_red_capture && touch.held) {
                    red_capture_held_violation = true;
                }
                draw_line_bgr(img, 420, 210, 920, 420, 210, 195, 240, 1);
            } else if (dt < 1.85) {
                // 连续多帧白线安全态：解锁并推进至第 2 轮！
                draw_line_bgr(img, 420, 210, 920, 420, 255, 255, 255, 1);
            } else if (dt < 2.85) {
                // 第 2 轮持续停滞纯黄线（1.0s，绝无红线！）：>=280ms 后必须主动触发 YellowPreempt 点放泄压。
                draw_line_bgr(img, 420, 210, 920, 420, 0, 255, 255, 1);
            } else if (dt < 3.25) {
                // 收尾连续白线安全态
                draw_line_bgr(img, 420, 210, 920, 420, 255, 255, 255, 1);
            }
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.gentle_redline = true;
        cfg.reel_timeout_s = 10.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        // 方案 1A 默认关闭 YellowPreempt：第 1 轮 Yellow->Amber 滞回仍正常触发红线控线（且抓帧期零按压），
        // 第 2 轮持续纯黄线（1.85..2.85s，绝无红线）保持 100% 持续拉线、零提前松手点放！
        EXPECT_EQ(rr.red_events, 1);
        EXPECT_FALSE(rr.ended_near_red_tension);
        EXPECT_TRUE(saw_first_red_capture);
        EXPECT_FALSE(red_capture_held_violation);
        int ups_in_yellow_window = 0;
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && (ev.ts - t0) >= 2.05 && (ev.ts - t0) <= 2.80) {
                ++ups_in_yellow_window;
            }
        }
        EXPECT_EQ(ups_in_yellow_window, 0);
    }

    // ---- Subcase B: 重入 run_reel_loop 状态彻底清零（不跨轮残留红态） ----
    {
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        // 轮 A：在红线态结束
        {
            FakeClock clock;
            RecordingTouch touch;
            touch.clock = &clock;
            TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
            const double t0 = clock.now_s();
            LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 1.55; });
            LambdaFrames frames([&](int) {
                clock.sleep_s(0.025);
                Image img = calm.clone();
                const double dt = clock.now_s() - t0;
                if (dt < 1.55) {
                    draw_white_reel_spool(img);
                    if (dt >= 1.15) {
                        draw_line_bgr(img, 420, 210, 920, 420, 20, 20, 245, 1);
                    }
                }
                return img;
            });
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.bite = &bite;
            ctx.vision = &vb;
            FixedFishingConfig cfg{};
            cfg.cast_strategy = CastStrategy::V040Adaptive;
            cfg.gentle_redline = true;
            cfg.reel_timeout_s = 10.0;
            cfg.idle_confirm_min_s = 0.80;
            cfg.ocr_catch_name = false;
            const ReelResult rr_a = run_reel_loop(ctx, cfg, illum, calm.view());
            EXPECT_EQ(rr_a.outcome, ReelOutcome::Caught);
            EXPECT_TRUE(rr_a.red_events >= 1);
        }

        // 轮 B：全新重入 run_reel_loop，起竿后只有纯琥珀线（无前黄/前红），第 1 轮应零红线、零误点放！
        {
            FakeClock clock;
            RecordingTouch touch;
            touch.clock = &clock;
            TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
            const double t0 = clock.now_s();
            LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 1.65; });
            LambdaFrames frames([&](int) {
                clock.sleep_s(0.025);
                Image img = calm.clone();
                const double dt = clock.now_s() - t0;
                if (dt < 1.65) {
                    draw_white_reel_spool(img);
                    // 起竿保护期后直接喂白线 + 1 帧琥珀（原始黄），因无跨轮红态残留绝不误升红。
                    if (dt >= 1.15 && dt < 1.35) {
                        draw_line_bgr(img, 420, 210, 920, 420, 250, 250, 250, 1);
                    } else if (dt >= 1.35 && dt < 1.42) {
                        draw_line_bgr(img, 420, 210, 920, 420, 100, 165, 255, 1);
                    } else {
                        draw_line_bgr(img, 420, 210, 920, 420, 250, 250, 250, 1);
                    }
                }
                return img;
            });
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.bite = &bite;
            ctx.vision = &vb;
            FixedFishingConfig cfg{};
            cfg.cast_strategy = CastStrategy::V040Adaptive;
            cfg.gentle_redline = true;
            cfg.reel_timeout_s = 10.0;
            cfg.idle_confirm_min_s = 0.80;
            cfg.ocr_catch_name = false;
            const ReelResult rr_b = run_reel_loop(ctx, cfg, illum, calm.view());
            EXPECT_EQ(rr_b.outcome, ReelOutcome::Caught);
            EXPECT_EQ(rr_b.red_events, 0);
            EXPECT_EQ(rr_b.pulse_taps, 0);
        }
    }

    // ---- Subcase C: ordinary_ripple_mode 普通鱼零 OCR 极速连点 100% 不受影响 ----
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 1.50; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.015);
            Image img = calm.clone();
            const double dt = clock.now_s() - t0;
            if (dt < 1.50) {
                draw_yellow_ripple_button(img);
                // 即使水面存在红/黄线干扰，普通鱼连点模式也必须在优先级 2.5 直接短路，零红线事件且高频连点不降速！
                draw_line_bgr(img, 420, 210, 920, 420, 20, 20, 245, 1);
            }
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.gentle_redline = true;
        cfg.reel_timeout_s = 8.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_EQ(rr.red_events, 0);
        EXPECT_TRUE(rr.pulse_taps >= 10);
        EXPECT_FALSE(rr.ended_near_red_tension);
        EXPECT_FALSE(touch.held);
    }
}

// 8. 行主序 Van Herk / Gil-Werman 1D 行/列形态学与朴素滑动窗口 100% 逐像素等价回归 + 暗夜/Tier2 零召回退化校验。
PETIT_TEST(RedLineMorph1DRowMajorParityAndTier2DarkNightRecall) {
    auto ref_rows = [](const std::vector<std::int16_t>& src, int w, int h, int k, bool is_max) {
        std::vector<std::int16_t> dst(src.size(), 0);
        const int r = k / 2;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                std::int16_t acc = src[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                       static_cast<std::size_t>(std::clamp(x - r, 0, w - 1))];
                for (int d = -r + 1; d <= r; ++d) {
                    const int cx = std::clamp(x + d, 0, w - 1);
                    const std::int16_t v =
                        src[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(cx)];
                    acc = is_max ? std::max(acc, v) : std::min(acc, v);
                }
                dst[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] = acc;
            }
        }
        return dst;
    };
    auto ref_cols = [](const std::vector<std::int16_t>& src, int w, int h, int k, bool is_max) {
        std::vector<std::int16_t> dst(src.size(), 0);
        const int r = k / 2;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                std::int16_t acc = src[static_cast<std::size_t>(std::clamp(y - r, 0, h - 1)) *
                                           static_cast<std::size_t>(w) +
                                       static_cast<std::size_t>(x)];
                for (int d = -r + 1; d <= r; ++d) {
                    const int cy = std::clamp(y + d, 0, h - 1);
                    const std::int16_t v =
                        src[static_cast<std::size_t>(cy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
                    acc = is_max ? std::max(acc, v) : std::min(acc, v);
                }
                dst[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] = acc;
            }
        }
        return dst;
    };

    const int dims[] = {1, 2, 3, 7, 10, 11, 12, 20, 22, 25, 47};
    const int ks[] = {1, 3, 7, 9, 11, 13, 17};
    std::uint32_t seed = 0x9E3779B9u;
    auto next_i16 = [&]() -> std::int16_t {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<std::int16_t>(static_cast<int>((seed >> 16) & 511u) - 255);
    };

    for (int h : dims) {
        for (int w : dims) {
            const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
            std::vector<std::int16_t> src(n);
            for (std::size_t i = 0u; i < n; ++i) {
                src[i] = next_i16();
            }
            std::vector<std::int16_t> got(n, 0);
            for (int k : ks) {
                for (bool is_max : {false, true}) {
                    petit::detail::morph_1d_rows_i16(src.data(), got.data(), w, h, k, is_max);
                    const auto exp_r = ref_rows(src, w, h, k, is_max);
                    EXPECT_TRUE(got == exp_r);

                    petit::detail::morph_1d_cols_i16(src.data(), got.data(), w, h, k, is_max);
                    const auto exp_c = ref_cols(src, w, h, k, is_max);
                    EXPECT_TRUE(got == exp_c);
                }
            }
        }
    }

    // 暗夜低亮度红线（R=135 < Tier1 184 门限，必须无条件穿透至 Tier2 detect_strict_red_in_roi 检出，零召回退化！）
    CoordMapper mapper(1280, 720);
    IlluminantEstimate dark_night{};
    dark_night.cast = IlluminantCast::DarkNight;
    dark_night.is_strong_sunset = false;

    Image dark_frame(1280, 720, PixelFormat::BGR24);
    dark_frame.fill_bgr(45, 25, 18);
    draw_line_bgr(dark_frame, 430, 220, 860, 410, 22, 20, 135, 1);

    const TensionLineHit hit = RedLineDetector::detect_tension(dark_frame.view(), mapper, dark_night);
    EXPECT_TRUE(hit.is_red_danger());
    EXPECT_TRUE(hit.from_strict_red);
}

// 9. 失线防 0% 占空比死锁回归（针对 2c1f74dc「拉半天拉不起来」）：
//    - 白线后持续 50 帧 None：首拍短松手防抖后快速恢复 HoldContinuous，绝不永久 0% 死松手；
//    - 红线恢复态 / 早红防抖锁中持续 None：继续按节拍 PulseTapNow 拉鱼，连续无红线后自动解锁恢复满拉。
PETIT_TEST(MissingLineNeverDeadlocksZeroDutyInSafeOrRedRecovery) {
    const BackendCapability cap = capability_for_backend(BackendMode::Shizuku);
    ReelTensionConfig tcfg{};

    // 9.1 方案 1A 默认：白线/黄线后持续 50 帧 None（海浪/反光遮挡），从未触红时保持 100% HoldContinuous（0 误松手）；
    //     显式开启 non_red_missing_line_release 时仍保留旧防死锁点放契约。
    {
        RedLinePulser pulser_1a(cap, 2, 0.35, tcfg);
        EXPECT_EQ(pulser_1a.update_tension({LineTensionLevel::YellowCaution, 0.000, true, true}),
                  PulseAction::HoldContinuous);
        for (int i = 1; i <= 50; ++i) {
            EXPECT_EQ(pulser_1a.update_tension({LineTensionLevel::None, i * 0.038, true, false}),
                      PulseAction::HoldContinuous);
        }

        ReelTensionConfig opt_in = tcfg;
        opt_in.non_red_missing_line_release = true;
        RedLinePulser pulser(cap, 2, 0.35, opt_in);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::WhiteSafe, 0.000, false, true}),
                  PulseAction::HoldContinuous);
        int hold_or_tap = 0;
        int rel_cnt = 0;
        for (int i = 1; i <= 50; ++i) {
            const PulseAction act = pulser.update_tension({LineTensionLevel::None, i * 0.038, true, false});
            if (act == PulseAction::HoldContinuous || act == PulseAction::PulseTapNow) {
                ++hold_or_tap;
            } else if (act == PulseAction::ReleaseAndWait) {
                ++rel_cnt;
            }
        }
        EXPECT_TRUE(hold_or_tap >= 42);
        EXPECT_TRUE(rel_cnt <= 5);
    }

    // 9.2 显式开启 non_red_missing_line_release 时，黄线后连续 40 帧 None：先以脉冲点放拉鱼，0.50s 无红线后恢复满拉。
    {
        ReelTensionConfig opt_in = tcfg;
        opt_in.non_red_missing_line_release = true;
        RedLinePulser pulser(cap, 2, 0.35, opt_in);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 0.000, true, true}),
                  PulseAction::HoldContinuous);
        int taps = 0;
        int holds = 0;
        for (int i = 1; i <= 40; ++i) {
            const double t = i * 0.038;
            const PulseAction act = pulser.update_tension({LineTensionLevel::None, t, true, false});
            if (act == PulseAction::PulseTapNow) ++taps;
            if (act == PulseAction::HoldContinuous) ++holds;
        }
        EXPECT_TRUE(taps >= 1);
        EXPECT_TRUE(holds >= 20);
    }

    // 9.3 红线恢复态中连续 40 帧 None（模拟移动端鱼线被水花/暗光遮挡）：必须继续脉冲点放并在 >=0.90s 解锁。
    {
        RedLinePulser pulser(cap, 2, 0.35, tcfg);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 0.000, true, true}),
                  PulseAction::RedGraceHold);
        pulser.finish_red_grace(0.060);
        EXPECT_TRUE(pulser.in_red_mode());
        int taps = 0;
        int holds = 0;
        double t = 0.098;
        for (int i = 0; i < 40; ++i) {
            const PulseAction act = pulser.update_tension({LineTensionLevel::None, t, true, false});
            if (act == PulseAction::PulseTapNow) {
                ++taps;
                t += pulser.pulse_duration_s();
                pulser.mark_pulse_finished(t);
            } else if (act == PulseAction::HoldContinuous) {
                ++holds;
            }
            t += 0.038;
        }
        EXPECT_TRUE(taps >= 3);
        EXPECT_TRUE(holds >= 5);
        EXPECT_FALSE(pulser.in_red_mode());
        EXPECT_FALSE(pulser.red_latched());
    }

    // 9.4 早红防抖锁遭遇持续 None（未见新红线）：>=0.45s 自动解除陈旧锁恢复满拉。
    {
        RedLinePulser pulser(cap, 2, 0.35, tcfg);
        EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.000, true, true}),
                  PulseAction::RedGraceHold);
        EXPECT_TRUE(pulser.red_latched());
        int holds = 0;
        for (int i = 1; i <= 25; ++i) {
            const PulseAction act = pulser.update_tension({LineTensionLevel::None, 1.000 + i * 0.038, true, false});
            if (act == PulseAction::HoldContinuous) ++holds;
        }
        EXPECT_TRUE(holds >= 8);
        EXPECT_FALSE(pulser.red_latched());
    }
}

// 10. 方案 1A 海钓长线专向回归：
//     - 按钮外大块白色海浪泡沫不得拽偏渔轮中位数中心导致漏检；
//     - soft_reel_spool（0.48..0.62 柔轮盘）连续 2 帧即可单向锁定持续拉线并阻断黄波累加；
//     - 海岸 0.22s + 严格 2 帧确认窗拦截 0.165s 咬钩残影与单帧黄波误锁；
//     - 极端情况误入普通鱼连点后，<1.0s 经早期反证护栏秒切回持续拉线（无需干等 9.5s）。
PETIT_TEST(CoastalLongLine_SeaFoamSoftSpoolStrictConfirmAndEarlyRecovery) {
    CoordMapper mapper(1280, 720);

    // 10.1 按钮外环（r > 70px）铺满刺眼白色海浪泡沫，按钮内渔轮仍 100% 检出 has_reel_spool。
    {
        Image sea_foam(1280, 720, PixelFormat::BGR24);
        sea_foam.fill_bgr(110, 95, 55);
        for (int y = 446; y < 505; ++y) {
            for (int x = 1036; x < 1110; ++x) {
                const double d = std::hypot(x - 1136.0, y - 546.0);
                if (d > 75.0) {
                    sea_foam.set_bgr(x, y, 245, 245, 245);
                }
            }
        }
        draw_white_reel_spool(sea_foam);
        const ReelButtonVisual vis = inspect_reel_button_visual(sea_foam.view(), mapper);
        EXPECT_TRUE(vis.has_reel_spool);
        EXPECT_FALSE(vis.has_yellow_ripple);
    }

    // 10.2 柔轮盘 2 帧确认 + 海岸严格 2 帧防残影
    {
        petit::fishing_core::ReelModeState st{};
        ReelButtonVisual yellow{};
        yellow.has_yellow_ripple = true;
        EXPECT_EQ(petit::fishing_core::step_reel_mode_state(st, yellow, 0.14, 0.22, 0.42, true),
                  petit::fishing_core::ReelModeLogEvent::None);
        EXPECT_EQ(petit::fishing_core::step_reel_mode_state(st, yellow, 0.17, 0.22, 0.42, true),
                  petit::fishing_core::ReelModeLogEvent::None);
        EXPECT_FALSE(st.ordinary_ripple_mode);
        EXPECT_EQ(petit::fishing_core::step_reel_mode_state(st, yellow, 0.25, 0.22, 0.42, true),
                  petit::fishing_core::ReelModeLogEvent::None);
        EXPECT_FALSE(st.ordinary_ripple_mode);
        ReelButtonVisual soft_wheel{};
        soft_wheel.soft_reel_spool = true;
        EXPECT_EQ(petit::fishing_core::step_reel_mode_state(st, soft_wheel, 0.29, 0.22, 0.42, true),
                  petit::fishing_core::ReelModeLogEvent::None);
        EXPECT_EQ(petit::fishing_core::step_reel_mode_state(st, soft_wheel, 0.33, 0.22, 0.42, true),
                  petit::fishing_core::ReelModeLogEvent::SwitchedToPull);
        EXPECT_TRUE(st.line_pull_confirmed);
        EXPECT_FALSE(st.ordinary_ripple_mode);
    }

    // 10.3 普通鱼连点早期反证自愈（0.75s + 3 帧无黄环 + 2 帧张力证据 -> 立即切回持续拉线）
    {
        petit::fishing_core::ReelEarlyPullRecoveryState rec{};
        ReelButtonVisual plain{};
        plain.ml_yellow_prob = 0.05f;
        EXPECT_FALSE(petit::fishing_core::should_probe_early_pull_recovery(rec, plain, true, false, false, 10.50, 10.00));
        EXPECT_FALSE(petit::fishing_core::should_probe_early_pull_recovery(rec, plain, true, false, false, 10.60, 10.00));
        EXPECT_TRUE(petit::fishing_core::should_probe_early_pull_recovery(rec, plain, true, false, false, 10.76, 10.00));
        EXPECT_FALSE(petit::fishing_core::observe_early_pull_recovery_tension(rec, true));
        EXPECT_TRUE(petit::fishing_core::observe_early_pull_recovery_tension(rec, true));
    }
}

// 11. 零拷贝移位背景视图与紧致子区严格红线检测比特等价回归。
PETIT_TEST(AlignedBgViewZeroCopyBitExactAndFastStrictRedEquivalence) {
    CoordMapper mapper(1280, 720);
    const Rect roi = mapper.roi("red_line").clamped(1280, 720);
    auto make_textured_sea = [&](int shift_x, int shift_y) {
        Image img(1280, 720, PixelFormat::BGR24);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const int sx = x - shift_x;
                const int sy = y - shift_y;
                const int wave = ((sx / 24 + sy / 18) & 1) ? 18 : 0;
                row[x * 3 + 0] = static_cast<std::uint8_t>(140 + wave);
                row[x * 3 + 1] = static_cast<std::uint8_t>(105 + wave);
                row[x * 3 + 2] = static_cast<std::uint8_t>(55 + wave / 2);
            }
        }
        // 静态红木柱子（应被背景模型扣除）
        const int px0 = std::clamp(300 + shift_x, 0, 1250);
        const int py0 = std::clamp(160 + shift_y, 0, 560);
        img.fill_rect_bgr({px0, py0, 14, 150}, 32, 36, 225);
        return img;
    };

    ReelBackgroundModel bg(roi, 1.0);
    const Image f0 = make_textured_sea(0, 0);
    const Image f1 = make_textured_sea(0, 0);
    EXPECT_TRUE(bg.observe_safe(0.0, f0.view()));
    EXPECT_TRUE(bg.observe_safe(0.40, f1.view()));

    Image shifted = make_textured_sea(12, -8);
    const auto owned = bg.aligned_bg(shifted.view());
    const auto view = bg.aligned_bg_view(shifted.view());
    EXPECT_TRUE(owned.has_value());
    EXPECT_TRUE(view.has_value());
    EXPECT_TRUE(view->valid_for(roi));
    for (int y = 0; y < roi.h; y += 7) {
        for (int x = 0; x < roi.w; x += 11) {
            EXPECT_EQ(view->sample_red(x, y), owned->bg_red.row(y)[x]);
            EXPECT_EQ(view->sample_rg(x, y), owned->bg_rg.row(y)[x]);
        }
    }

    // 11.2 仅静物红柱无鱼线 -> 零拷贝快路径不误报红线；叠加真实细红鱼线 -> 100% 检出 RedDanger。
    const IlluminantEstimate illum{};
    const TensionLineHit no_line = RedLineDetector::detect_tension(shifted.view(), mapper, illum, nullptr, &bg);
    EXPECT_FALSE(no_line.is_red_danger());

    Image with_red = shifted.clone();
    for (int i = 0; i < 160; ++i) {
        const int lx = 640 + i;
        const int ly = 220 + (i * 2) / 3;
        for (int dy = -1; dy <= 1; ++dy) {
            with_red.set_bgr(lx, ly + dy, 28, 30, 245);
        }
    }
    const TensionLineHit red_hit = RedLineDetector::detect_tension(with_red.view(), mapper, illum, nullptr, &bg);
    EXPECT_TRUE(red_hit.is_red_danger());
}

// 12. 对齐 MaaPetit 高占空比瞬时泄压控制器与非预泄压黄线自动退锁单测：
//     - 安全态（白/黄/None）100% 持续满拉；
//     - 初入红线且已连按 >=80ms 立即触发 45ms FlushAndRehold；
//     - 持续红线维持 ~160ms 按 / 45ms 松高占空比（>=74%），单次连续按住峰值远低于 0.80s 断线阈值；
//     - 转白 1 帧 / 转纯黄 2 帧即退出 red_active()，彻底杜绝巨型海鱼黄线 45s 锁死；
//     - Accessibility 后端自动收紧至 red_hold<=150ms、red_release>=60ms；
//     - 旧 RedLinePulser 持续纯黄线 >=0.24s 自动退出红线恢复态（且单帧黄线仍保持兼容）。
PETIT_TEST(MaaPetitRedFlushController_HighDutyNoYellowDeadlockAndAccessibilityClamp) {
    const BackendCapability shizuku = capability_for_backend(BackendMode::Shizuku);
    MaaPetitRedFlushConfig cfg{};
    MaaPetitRedFlushController ctrl(shizuku, cfg);

    TensionLineHit white_hit{};
    white_hit.level = LineTensionLevel::WhiteSafe;
    TensionLineHit yellow_hit{};
    yellow_hit.level = LineTensionLevel::YellowCaution;
    TensionLineHit red_hit{};
    red_hit.level = LineTensionLevel::RedDanger;

    // 12.1 白/黄安全态全程 HoldContinuous
    ctrl.note_hold_started(0.0);
    EXPECT_EQ(ctrl.step(white_hit, 0.200, 0.032), MaaPetitFlushAction::HoldContinuous);
    EXPECT_EQ(ctrl.step(yellow_hit, 0.500, 0.032), MaaPetitFlushAction::HoldContinuous);
    EXPECT_FALSE(ctrl.red_active());
    EXPECT_EQ(ctrl.red_event_count(), 0);

    // 12.2 初入红线且已连按 0.54s >= 0.08s -> 立即 FlushAndRehold 并记 1 次红线事件
    EXPECT_EQ(ctrl.step(red_hit, 0.540, 0.032), MaaPetitFlushAction::FlushAndRehold);
    EXPECT_TRUE(ctrl.red_active());
    EXPECT_EQ(ctrl.red_event_count(), 1);
    ctrl.note_released();

    // 12.3 持续红线 2.0s 仿真（每帧 38ms，flush 松指 45ms）：单次峰值连续按压 << 0.80s，真实时间占空比 >= 74%
    double t = 0.540 + ctrl.red_release_s();
    ctrl.note_hold_started(t);
    double held_total_s = 0.0;
    double release_total_s = 0.0;
    double cur_seg_start_s = t;
    double peak_continuous_hold_s = 0.0;
    int flush_count = 0;
    const double sim_end_s = t + 2.0;
    while (t < sim_end_s) {
        t += 0.038;
        const auto act = ctrl.step(red_hit, t, 0.032);
        if (act == MaaPetitFlushAction::FlushAndRehold) {
            const double seg = t - cur_seg_start_s;
            peak_continuous_hold_s = std::max(peak_continuous_hold_s, seg);
            held_total_s += seg;
            ++flush_count;
            ctrl.note_released();
            t += ctrl.red_release_s();
            release_total_s += ctrl.red_release_s();
            ctrl.note_hold_started(t);
            cur_seg_start_s = t;
        }
    }
    held_total_s += (t - cur_seg_start_s);
    const double duty_ratio = held_total_s / std::max(1e-6, held_total_s + release_total_s);
    EXPECT_TRUE(flush_count >= 7);
    EXPECT_TRUE(peak_continuous_hold_s < 0.26);
    EXPECT_TRUE(duty_ratio >= 0.74);

    // 12.4 转入纯黄线连续 2 帧即退出 red_active()（彻底消除 45s 黄线死锁），再进红线后转白 1 帧即退出
    const auto y1 = ctrl.step(yellow_hit, t + 0.038, 0.032);
    if (y1 == MaaPetitFlushAction::FlushAndRehold) {
        ctrl.note_released();
        t += 0.038 + ctrl.red_release_s();
        ctrl.note_hold_started(t);
    } else {
        t += 0.038;
    }
    EXPECT_TRUE(ctrl.red_active());
    EXPECT_EQ(ctrl.step(yellow_hit, t + 0.038, 0.032), MaaPetitFlushAction::HoldContinuous);
    EXPECT_FALSE(ctrl.red_active());
    EXPECT_EQ(ctrl.round_count(), 2);

    const double t2 = t + 0.60;
    EXPECT_EQ(ctrl.step(red_hit, t2, 0.032), MaaPetitFlushAction::FlushAndRehold);
    EXPECT_TRUE(ctrl.red_active());
    EXPECT_EQ(ctrl.red_event_count(), 2);
    ctrl.note_released();
    ctrl.note_hold_started(t2 + ctrl.red_release_s());
    EXPECT_EQ(ctrl.step(white_hit, t2 + ctrl.red_release_s() + 0.038, 0.032), MaaPetitFlushAction::HoldContinuous);
    EXPECT_FALSE(ctrl.red_active());
    EXPECT_EQ(ctrl.round_count(), 3);

    // 12.5 Accessibility 后端保守收紧（red_hold <= 0.15s, red_release >= 0.06s）
    const BackendCapability acc = capability_for_backend(BackendMode::Accessibility);
    MaaPetitRedFlushController acc_ctrl(acc, cfg);
    EXPECT_TRUE(acc_ctrl.red_hold_s() <= 0.15 + 1e-9);
    EXPECT_TRUE(acc_ctrl.red_release_s() >= 0.06 - 1e-9);

    // 12.6 旧 RedLinePulser 非预泄压模式下：单帧黄线仍维持，持续纯黄线 >=0.24s 自动退出红线恢复态
    ReelTensionConfig leg_cfg{};
    leg_cfg.yellow_preempt_enabled = false;
    leg_cfg.yellow_clear_confirm_s = 0.24;
    RedLinePulser pulser(shizuku, 2, 0.35, leg_cfg);
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::RedDanger, 1.000, true, true}), PulseAction::RedGraceHold);
    pulser.finish_red_grace(1.060);
    EXPECT_TRUE(pulser.in_red_mode());
    EXPECT_TRUE(pulser.update_tension({LineTensionLevel::YellowCaution, 1.100, true, true}) != PulseAction::HoldContinuous);
    EXPECT_TRUE(pulser.in_red_mode());
    EXPECT_EQ(pulser.update_tension({LineTensionLevel::YellowCaution, 1.350, true, true}), PulseAction::HoldContinuous);
    EXPECT_FALSE(pulser.in_red_mode());
    EXPECT_FALSE(pulser.red_latched());
}

// 13. 仓库真实 fishing.json 启用 maapetit_red_flush 的 run_reel_loop 端到端巨型海鱼闭环回归：
//     白 -> 红 1.2s -> 纯黄 1.8s -> 红 0.8s -> 白 -> 上鱼：验证高时间占空比、零黄线死锁、峰值按压远低于 0.80s。
PETIT_TEST(RunReelLoopEndToEnd_MaaPetitRedFlushGiantFishHighDutyAndZeroYellowLock) {
    std::filesystem::path res_root;
    if (const char* env_dir = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_dir != nullptr && *env_dir != '\0') {
        res_root = env_dir;
    } else {
        res_root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "resource" / "resource";
    }
    ResourceResolver resolver(res_root, {});
    const auto prof = load_fishing_tuning_profile(&resolver);
    EXPECT_TRUE(prof->reel.maapetit_red_flush);
    EXPECT_NEAR(prof->reel.red_flush_hold_s, 0.16, 1e-9);
    EXPECT_NEAR(prof->reel.red_flush_release_s, 0.045, 1e-9);

    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(95, 85, 55);

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    const double t0 = clock.now_s();
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 5.60; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.020);
        Image img = calm.clone();
        const double dt = clock.now_s() - t0;
        if (dt < 5.60) {
            draw_white_reel_spool(img);
        }
        if (dt < 1.20) {
            draw_line_bgr(img, 420, 210, 920, 420, 250, 250, 250, 1);
        } else if (dt < 2.40) {
            // 第一段 1.2s 真红线
            draw_line_bgr(img, 420, 210, 920, 420, 22, 24, 246, 1);
        } else if (dt < 4.20) {
            // 1.8s 纯黄线：必须迅速退红并保持 100% 持续拉线！
            draw_line_bgr(img, 420, 210, 920, 420, 0, 255, 255, 1);
        } else if (dt < 5.00) {
            // 第二段 0.8s 真红线
            draw_line_bgr(img, 420, 210, 920, 420, 22, 24, 246, 1);
        } else if (dt < 5.60) {
            draw_line_bgr(img, 420, 210, 920, 420, 250, 250, 250, 1);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.vision = &vb;
    ctx.resolver = &resolver;

    FixedFishingConfig cfg{};
    cfg.cast_strategy = CastStrategy::V040Adaptive;
    cfg.gentle_redline = true;
    cfg.reel_timeout_s = 12.0;
    cfg.idle_confirm_min_s = 0.80;
    cfg.ocr_catch_name = false;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
    EXPECT_EQ(rr.red_events, 2);
    EXPECT_TRUE(rr.pulse_taps >= 6);

    // 校验纯黄段 (2.60..4.15s) 绝不出现持续脉冲松手，以及红线段单次连续持压远低于 0.80s 断线阈值。
    int ups_in_yellow = 0;
    double down_ts = -1.0;
    double peak_red_hold_s = 0.0;
    double held_after_lift_s = 0.0;
    const double eval_start = t0 + 1.20;
    const double eval_end = t0 + 5.55;
    for (const auto& ev : touch.events) {
        if (ev.op == "down") {
            down_ts = ev.ts;
        } else if (ev.op == "up") {
            const double rel = ev.ts - t0;
            if (rel >= 2.60 && rel <= 4.15) {
                ++ups_in_yellow;
            }
            if (down_ts >= 0.0) {
                const double a = std::max(down_ts, eval_start);
                const double b = std::min(ev.ts, eval_end);
                if (b > a) held_after_lift_s += (b - a);
                // 红线期内的单段连续按住（排除 1.20s 之前刚进入红线前的起竿阶段）
                if ((down_ts - t0) >= 1.25 && (ev.ts - t0) <= 2.40) {
                    peak_red_hold_s = std::max(peak_red_hold_s, ev.ts - down_ts);
                }
                if ((down_ts - t0) >= 4.25 && (ev.ts - t0) <= 5.00) {
                    peak_red_hold_s = std::max(peak_red_hold_s, ev.ts - down_ts);
                }
            }
            down_ts = -1.0;
        }
    }
    const double overall_duty = held_after_lift_s / (eval_end - eval_start);
    EXPECT_EQ(ups_in_yellow, 0);
    EXPECT_TRUE(peak_red_hold_s > 0.10 && peak_red_hold_s < 0.35);
    EXPECT_TRUE(overall_duty >= 0.82);
}

// 14. #1854: 空闲首帧优先确认退环，严禁先进入弹窗检测分支执行松手/重按而误开新一竿。
PETIT_TEST(RunReelLoop_IdleFirstFrameSkipsPopupCheckAndNeverRecasts) {
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(95, 85, 55);

    auto make_cream_cue_frame = [&]() {
        Image img = calm.clone();
        const Rect r = mapper.roi("blocking_modal").clamped(1280, 720);
        for (int y = r.y; y < r.bottom(); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = r.x; x < r.right(); ++x) {
                row[x * 3 + 0] = 205;
                row[x * 3 + 1] = 224;
                row[x * 3 + 2] = 232;
            }
        }
        return img;
    };

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    struct CountingOcr final : IOcrProvider {
        int calls = 0;
        std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
            ++calls;
            return {};
        }
    } ocr;

    const double t0 = clock.now_s();
    double idle_entered_t = -1.0;
    LambdaHudProbe hud([&]() {
        const bool idle = (clock.now_s() - t0) >= 1.10;
        if (idle && idle_entered_t < 0.0) idle_entered_t = clock.now_s();
        return idle;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.060);
        const double dt = clock.now_s() - t0;
        // 1.10s 起进入空闲 HUD 且同时存在米白中心视觉假阳性线索（模拟岸边暖金景物）。
        if (dt >= 1.10) {
            return make_cream_cue_frame();
        }
        Image img = calm.clone();
        draw_white_reel_spool(img);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.vision = &vb;
    ctx.ocr = &ocr;

    FixedFishingConfig cfg{};
    cfg.cast_strategy = CastStrategy::V040Adaptive;
    cfg.gentle_redline = true;
    cfg.reel_timeout_s = 6.0;
    cfg.idle_confirm_min_s = 0.80;
    cfg.ocr_catch_name = false;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
    EXPECT_EQ(ocr.calls, 0);
    EXPECT_TRUE(idle_entered_t >= 0.0);
    int downs_after_idle = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "down" && ev.ts >= idle_entered_t) {
            ++downs_after_idle;
        }
    }
    EXPECT_EQ(downs_after_idle, 0);
}

// 15. #1854: 弹窗核验返回 false 后不得立刻 ensure_hold()，必须先采下一新鲜帧复核空闲 HUD，防止误开新一竿。
PETIT_TEST(RunReelLoop_PopupDismissFalseDoesNotImmediateReholdBeforeFreshFrame) {
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(95, 85, 55);

    auto make_cream_cue_frame = [&]() {
        Image img = calm.clone();
        const Rect r = mapper.roi("blocking_modal").clamped(1280, 720);
        for (int y = r.y; y < r.bottom(); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = r.x; x < r.right(); ++x) {
                row[x * 3 + 0] = 205;
                row[x * 3 + 1] = 224;
                row[x * 3 + 2] = 232;
            }
        }
        return img;
    };

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    bool ocr_ran = false;
    double ocr_ran_t = -1.0;
    struct SlowEmptyOcr final : IOcrProvider {
        FakeClock* clk = nullptr;
        bool* ran = nullptr;
        double* ran_t = nullptr;
        std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
            clk->sleep_s(0.25);
            *ran = true;
            if (*ran_t < 0.0) *ran_t = clk->now_s();
            return {};
        }
    } ocr;
    ocr.clk = &clock;
    ocr.ran = &ocr_ran;
    ocr.ran_t = &ocr_ran_t;

    const double t0 = clock.now_s();
    // 弹窗 OCR 执行完成后（落地动画已结束），下一帧立即进入空闲 HUD。
    LambdaHudProbe hud([&]() { return ocr_ran; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.060);
        const double dt = clock.now_s() - t0;
        if (!ocr_ran && dt >= 1.02) {
            return make_cream_cue_frame();
        }
        Image img = calm.clone();
        if (!ocr_ran) {
            draw_white_reel_spool(img);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.vision = &vb;
    ctx.ocr = &ocr;

    FixedFishingConfig cfg{};
    cfg.cast_strategy = CastStrategy::V040Adaptive;
    cfg.gentle_redline = true;
    cfg.reel_timeout_s = 6.0;
    cfg.idle_confirm_min_s = 0.80;
    cfg.ocr_catch_name = false;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
    EXPECT_TRUE(ocr_ran);
    int downs_after_ocr = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "down" && ev.ts >= ocr_ran_t) {
            ++downs_after_ocr;
        }
    }
    EXPECT_EQ(downs_after_ocr, 0);
}

// 16. #1854: 1.0s 节流间隙弹出居中网络断线/异地登录弹窗时，即便模糊背景透出空闲 HUD 也不误判上鱼而是返回 NetworkFatal。
PETIT_TEST(RunReelLoop_CenterNetworkPromptModalGuardsIdleAndReturnsNetworkFatal) {
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(95, 85, 55);

    auto make_modal_frame = [&]() {
        Image img(1280, 720, 3, 45);
        auto fill_box = [&](int x0, int y0, int x1, int y1, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = x0; x < x1; ++x) {
                    row[x * 3 + 0] = b;
                    row[x * 3 + 1] = g;
                    row[x * 3 + 2] = r;
                }
            }
        };
        fill_box(390, 215, 890, 500, 214, 232, 240);
        fill_box(390, 168, 890, 215, 56, 62, 68);
        fill_box(430, 430, 615, 480, 62, 66, 72);
        fill_box(650, 430, 855, 480, 58, 62, 68);
        return img;
    };
    const Image modal_img = make_modal_frame();
    EXPECT_TRUE(detect_center_prompt_modal(modal_img.view(), mapper));

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    struct KickoutOcr final : IOcrProvider {
        std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
            return {{"您的账号已在其他设备登录", {430, 290, 360, 40}, 0.99}};
        }
    } ocr;

    const double t0 = clock.now_s();
    // 模拟 0.85s（在 1.0s 节流窗内）背景仍被误判为 idle HUD，但居中已弹出异地顶号弹窗。
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 0.82; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.060);
        const double dt = clock.now_s() - t0;
        if (dt >= 0.82) {
            return modal_img.clone();
        }
        Image img = calm.clone();
        draw_white_reel_spool(img);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.vision = &vb;
    ctx.ocr = &ocr;

    FixedFishingConfig cfg{};
    cfg.cast_strategy = CastStrategy::V040Adaptive;
    cfg.gentle_redline = true;
    cfg.reel_timeout_s = 6.0;
    cfg.idle_confirm_min_s = 0.80;
    cfg.ocr_catch_name = false;

    NetworkReconnectGuard net_guard{};
    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view(), &net_guard);
    EXPECT_EQ(rr.outcome, ReelOutcome::NetworkFatal);
    EXPECT_TRUE(!rr.network_error_code.empty());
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
    std::cout << "[test_reel_tension_bpp] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
