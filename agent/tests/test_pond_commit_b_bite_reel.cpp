#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "../src/tasks/fishing/core/fishing_core.hpp"
#include "../src/tasks/fishing/core/fishing_reel_guards.hpp"
#include "../src/tasks/fishing/pond_cast_audit.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/food_vision.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/pond.hpp"
#include "petit/redline_detector.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"

namespace {

using namespace petit;

struct TouchEvent {
    double ts = 0.0;
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
};

class FakeClock : public IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class RecordingTouch : public ITouchBackend {
public:
    FakeClock* clock = nullptr;
    std::vector<TouchEvent> events;

    bool click(int x, int y, int contact = 0, int = 1) override {
        events.push_back({clock ? clock->now_s() : 0.0, "click", contact, x, y});
        return true;
    }
    bool touch_down(int contact, int x, int y, int = 1) override {
        events.push_back({clock ? clock->now_s() : 0.0, "down", contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int = 1) override {
        events.push_back({clock ? clock->now_s() : 0.0, "move", contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({clock ? clock->now_s() : 0.0, "up", contact, 0, 0});
        return true;
    }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
};

class LambdaFrames : public IFrameSource {
public:
    explicit LambdaFrames(std::function<Image(int)> fn) : fn_(std::move(fn)) {}
    Result<Image> capture() override { return Result<Image>::success(fn_(++idx_)); }
    int count() const { return idx_; }

private:
    std::function<Image(int)> fn_;
    int idx_ = 0;
};

class LambdaHudProbe : public IHudProbe {
public:
    explicit LambdaHudProbe(std::function<bool()> fn) : fn_(std::move(fn)) {}
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return fn_(); }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }

private:
    std::function<bool()> fn_;
};

class ScriptedKnockGate : public IKnockGate {
public:
    FakeClock* clock = nullptr;
    std::vector<double> knock_offsets_s;
    double bite_offset_s = -1.0;
    bool avail = true;
    double armed_at_s = 0.0;

    void arm(double released_at_s) override { armed_at_s = released_at_s; }
    bool available(double) const override { return avail; }
    int knocks() const override {
        const double rel = clock ? (clock->now_s() - armed_at_s) : 0.0;
        int c = 0;
        for (double ko : knock_offsets_s) {
            if (rel >= ko) ++c;
        }
        return c;
    }
    double silent_seconds(double now_s) const override {
        const double rel = now_s - armed_at_s;
        double last_t = armed_at_s + kKnockIgnoreAfterReleaseS;
        for (double ko : knock_offsets_s) {
            if (rel >= ko) last_t = std::max(last_t, armed_at_s + ko);
        }
        return std::max(0.0, now_s - last_t);
    }
    bool bite_detected() const override {
        if (bite_offset_s < 0.0 || !clock) return false;
        return (clock->now_s() - armed_at_s) >= bite_offset_s;
    }
};

class CountingOcr : public IOcrProvider {
public:
    int calls = 0;
    std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
        ++calls;
        return {};
    }
};

void draw_filled_circle(Image& img, int cx, int cy, int r, std::uint8_t b, std::uint8_t g, std::uint8_t rr) {
    const int x0 = std::max(0, cx - r);
    const int x1 = std::min(img.width() - 1, cx + r);
    const int y0 = std::max(0, cy - r);
    const int y1 = std::min(img.height() - 1, cy + r);
    for (int y = y0; y <= y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = rr;
            }
        }
    }
}

void draw_yellow_ripple_button(Image& img) {
    // 720p 主按钮 ROI [1035..1235, 445..645] 绘制 4 象限高饱和明黄波纹环
    const int cx = 1135;
    const int cy = 545;
    for (int y = cy - 62; y <= cy + 62; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = cx - 62; x <= cx + 62; ++x) {
            const int d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
            if (d2 >= 26 * 26 && d2 <= 54 * 54) {
                row[x * 3 + 0] = 15;
                row[x * 3 + 1] = 225;
                row[x * 3 + 2] = 250;
            }
        }
    }
}

Image make_test_bite_icon() {
    Image tpl(26, 34, 3);
    tpl.fill_bgr(50, 169, 218); // 外金环 RGB(218,169,50)
    for (int y = 0; y < 34; ++y) {
        for (int x = 0; x < 26; ++x) {
            const double d = std::hypot(static_cast<double>(x - 13), static_cast<double>(y - 14));
            if (d <= 9.5) {
                tpl.set_bgr(x, y, 104, 213, 243); // 内淡黄圆 RGB(243,213,104)
            }
        }
    }
    // 深棕鱼钩主体（RGB(109,88,59)）
    tpl.fill_rect_bgr({14, 7, 3, 12}, 59, 88, 109);
    tpl.fill_rect_bgr({9, 17, 7, 3}, 59, 88, 109);
    tpl.fill_rect_bgr({8, 13, 3, 6}, 59, 88, 109);
    tpl.fill_rect_bgr({12, 6, 6, 4}, 59, 88, 109);
    tpl.set_bgr(15, 8, 104, 213, 243);
    return tpl;
}

void draw_bite_yellow_hook_icon(Image& img, const CoordMapper&) {
    const Image tpl = make_test_bite_icon();
    const int ox = 560;
    const int oy = 270;
    for (int y = 0; y < tpl.height(); ++y) {
        for (int x = 0; x < tpl.width(); ++x) {
            const std::uint8_t* p = tpl.ptr(x, y);
            img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
        }
    }
}

void draw_white_reel_spool(Image& img) {
    // 720p 主按钮 ROI [1035..1235, 445..645] 绘制高密白色渔轮中心
    draw_filled_circle(img, 1135, 545, 36, 240, 245, 245);
}

void draw_red_line_tension_for_reel(Image& img, const CoordMapper& mapper) {
    const Rect r = mapper.roi("red_line").clamped(img.width(), img.height());
    if (r.empty()) return;
    const int x1 = r.x + r.w / 4;
    const int y1 = r.y + r.h / 3;
    const int x2 = r.x + (r.w * 3) / 4;
    const int y2 = r.y + (r.h * 2) / 3;
    const int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1)) * 2 + 1;
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int px = static_cast<int>(std::lround(x1 + (x2 - x1) * t));
        const int py = static_cast<int>(std::lround(y1 + (y2 - y1) * t));
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                if (px + dx >= 0 && px + dx < img.width() && py + dy >= 0 && py + dy < img.height()) {
                    img.set_bgr(px + dx, py + dy, 40, 48, 245);
                }
            }
        }
    }
}

PETIT_TEST(P0_2_ReelFirstSecond_Anti9msAndFilterBiteFlash) {
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    Image calm(1280, 720, 3);
    calm.fill_bgr(110, 95, 75);

    const double t0 = clock.now_s();
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 0.90; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.015); // 模拟快速首帧（t=15ms 即可抓到咬钩黄波残影）
        Image img = calm.clone();
        const double elapsed = clock.now_s() - t0;
        if (elapsed < 0.14) {
            draw_yellow_ripple_button(img); // 咬钩瞬间残留黄波（< 0.14s）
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
    cfg.cast_strategy = CastStrategy::V040Adaptive; // reel_immediate_hold_on_bite = true
    cfg.reel_timeout_s = 4.0;
    cfg.idle_confirm_min_s = 0.80;
    cfg.ocr_catch_name = false;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
    // 咬钩瞬间残影（< 2 帧确认窗）不得误入普通鱼连点模式
    EXPECT_EQ(rr.pulse_taps, 0);

    double first_down = -1.0;
    double first_up = -1.0;
    for (const auto& ev : touch.events) {
        if (ev.contact == 0 && ev.op == "down" && first_down < 0.0) first_down = ev.ts;
        if (ev.contact == 0 && ev.op == "up" && first_down >= 0.0 && first_up < 0.0) first_up = ev.ts;
    }
    EXPECT_TRUE(first_down >= 0.0);
    EXPECT_TRUE(first_up > first_down);
    // 首击最短按压护栏：严禁 9ms 截断，必须 >= 65ms
    EXPECT_TRUE((first_up - first_down) >= 0.065);
}

PETIT_TEST(P0_2_OrdinaryFish_ConfirmedNoRevertToDeadHold_SpoolSwitchesToHold) {
    // Subcase A: 确认普通鱼后 1.2s 暗态漏检黄波（无渔轮）-> 保持高频连点，绝不退回死按长按
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        Image calm(1280, 720, 3);
        calm.fill_bgr(110, 95, 75);

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 1.75; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.030);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            // 仅在 0.18s..0.32s 亮黄波确认普通鱼，随后 1.4s 全程暗态漏检
            if (elapsed >= 0.18 && elapsed <= 0.32) {
                draw_yellow_ripple_button(img);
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
        cfg.reel_timeout_s = 5.0;
        cfg.idle_confirm_min_s = 1.65;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(rr.pulse_taps >= 8);

        // 确认普通鱼后（t >= 0.35s），单次按住时长必须始终是短点（< 0.25s），绝不退回 1.2s 死按
        double cur_down = -1.0;
        double max_hold_after_confirm = 0.0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "down") {
                cur_down = ev.ts;
            } else if (ev.contact == 0 && ev.op == "up" && cur_down >= 0.0) {
                if ((cur_down - t0) >= 0.35) {
                    max_hold_after_confirm = std::max(max_hold_after_confirm, ev.ts - cur_down);
                }
                cur_down = -1.0;
            }
        }
        EXPECT_TRUE(max_hold_after_confirm < 0.25);
    }

    // Subcase B: 确认普通鱼后若出现白色渔轮 has_reel_spool -> 立刻切入拉线长按
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        Image calm(1280, 720, 3);
        calm.fill_bgr(110, 95, 75);

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 1.50; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.030);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed >= 0.18 && elapsed <= 0.45) {
                draw_yellow_ripple_button(img);
            } else if (elapsed > 0.45 && elapsed < 1.50) {
                draw_white_reel_spool(img);
            }
            return img;
        });

        bool saw_pull_switch_log = false;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view msg) {
            if (msg.find("拉线鱼状态") != std::string_view::npos) saw_pull_switch_log = true;
        };

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.reel_timeout_s = 5.0;
        cfg.idle_confirm_min_s = 1.40;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(saw_pull_switch_log);
        // 切回拉线后应出现 >= 0.50s 的持续长按
        double cur_down = -1.0;
        double max_hold_after_spool = 0.0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "down") {
                cur_down = ev.ts;
            } else if (ev.contact == 0 && ev.op == "up" && cur_down >= 0.0) {
                if ((ev.ts - t0) >= 0.55) {
                    max_hold_after_spool = std::max(max_hold_after_spool, ev.ts - cur_down);
                }
                cur_down = -1.0;
            }
        }
        EXPECT_TRUE(max_hold_after_spool >= 0.50);
    }
}

PETIT_TEST(P0_1_PondKnockDynamicTimeout_AndPreRetractCheck) {
    // Subcase A: 5.2s、6.9s、10.2s 多次碰钩 + 13.5s（> 旧 12.5s 上限）咬钩 -> 不断竿、正常上鱼、0 超时
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;
        EXPECT_TRUE(bite.set_template(make_test_bite_icon()));
        VisionBundle vb;
        ScriptedKnockGate knock;
        knock.clock = &clock;
        knock.knock_offsets_s = {5.2, 6.9, 10.2};
        knock.bite_offset_s = 13.5;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 15.2; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            const double rel = clock.now_s() - t0;
            if (rel >= 13.45 && rel <= 13.95) {
                draw_bite_yellow_hook_icon(img, mapper);
            }
            return img;
        });

        bool saw_bite_log = false;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;
        ctx.knock_gate = &knock;
        ctx.log = [&](std::string_view msg) {
            if (msg.find("检测到咬钩") != std::string_view::npos) saw_bite_log = true;
        };

        PatrolFishingConfig cfg{};
        cfg.bite_timeout_s = 10.5;
        cfg.reel_timeout_s = 10.0;
        cfg.use_knock_audio = true;
        cfg.ocr_catch_name = false;
        cfg.cast_strategy = CastStrategy::V040Adaptive;

        PatrolFishingResult pres{};
        double last_call = 0.0;
        int escaped = 0;
        int timeouts = 0;
        (void)detail::reel_pond_cast(
            ctx, cfg, illum, pres, last_call, t0 + 30.0, Point{640, 360}, false,
            "test_p0_1a", t0, escaped, timeouts, false, true, 0.5, true);
        EXPECT_TRUE(saw_bite_log);
        EXPECT_EQ(pres.bite_timeouts, 0);
        EXPECT_EQ(timeouts, 0);
    }

    // Subcase B: 无音频门控，刚好卡在超时边界后的复检帧亮起黄钩咬钩图标 -> 复检捕获转入收线，bite_timeouts == 0
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;
        EXPECT_TRUE(bite.set_template(make_test_bite_icon()));
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 12.6; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            const double rel = clock.now_s() - t0;
            // 在刚好超过 10.5s 后的复检帧（10.50..10.95s）连续亮起黄钩咬钩图标
            if (rel >= 10.50 && rel <= 10.95) {
                draw_bite_yellow_hook_icon(img, mapper);
            }
            return img;
        });

        bool saw_bite_log = false;
        bool saw_pre_retract_rescue_log = false;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view msg) {
            if (msg.find("检测到咬钩") != std::string_view::npos) saw_bite_log = true;
            if (msg.find("等咬超时前复检帧捕获延迟黄钩咬钩图标") != std::string_view::npos) {
                saw_pre_retract_rescue_log = true;
            }
        };

        PatrolFishingConfig cfg{};
        cfg.bite_timeout_s = 10.5;
        cfg.reel_timeout_s = 10.0;
        cfg.use_knock_audio = false;
        cfg.ocr_catch_name = false;
        cfg.cast_strategy = CastStrategy::V040Adaptive;

        PatrolFishingResult pres{};
        double last_call = 0.0;
        int escaped = 0;
        int timeouts = 0;
        (void)detail::reel_pond_cast(
            ctx, cfg, illum, pres, last_call, t0 + 30.0, Point{640, 360}, false,
            "test_p0_1b", t0, escaped, timeouts, false, true, 0.5, true);
        EXPECT_TRUE(saw_pre_retract_rescue_log);
        EXPECT_TRUE(saw_bite_log);
        EXPECT_EQ(pres.bite_timeouts, 0);
        EXPECT_EQ(timeouts, 0);
    }

    // Subcase C: 零碰钩 7.5s 静默 -> 照常提前收竿（无耗时回退）
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;
        ScriptedKnockGate knock;
        knock.clock = &clock;
        knock.knock_offsets_s = {};

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return false; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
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
        ctx.knock_gate = &knock;

        PatrolFishingConfig cfg{};
        cfg.bite_timeout_s = 10.5;
        cfg.reel_timeout_s = 10.0;
        cfg.use_knock_audio = true;
        cfg.ocr_catch_name = false;
        cfg.cast_strategy = CastStrategy::V040Adaptive;

        PatrolFishingResult pres{};
        double last_call = 0.0;
        int escaped = 0;
        int timeouts = 0;
        const auto oc = detail::reel_pond_cast(
            ctx, cfg, illum, pres, last_call, t0 + 30.0, Point{640, 360}, false,
            "test_p0_1c", t0, escaped, timeouts, false, true, 0.5, true);
        EXPECT_EQ(oc, detail::PondReelOutcome::Miss);
        EXPECT_TRUE((clock.now_s() - t0) < 9.5);
    }
}

PETIT_TEST(CommitB_PatrolBiteIconFallbackAndBoundedIdleVeto) {
    // 1. should_veto_patrol_idle_hud_by_knock 有界 12 帧否决纯函数验证
    EXPECT_TRUE(should_veto_patrol_idle_hud_by_knock(true, 3));
    EXPECT_TRUE(should_veto_patrol_idle_hud_by_knock(true, 11));
    EXPECT_FALSE(should_veto_patrol_idle_hud_by_knock(true, 12));
    EXPECT_FALSE(should_veto_patrol_idle_hud_by_knock(false, 3));

    // 3. 端到端验证：碰钩声保护下，连续 12 帧真回空闲 HUD 立即退出等咬，且仅在第 3 帧和第 12 帧跑 2 次 OCR（杜绝 2.8s 重复 OCR）
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    CountingOcr ocr;
    ScriptedKnockGate knock;
    knock.clock = &clock;
    knock.knock_offsets_s = {1.5};

    const double t0 = clock.now_s();
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 2.0; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.035);
        Image img(1280, 720, 3);
        img.fill_bgr(110, 95, 75);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.ocr = &ocr;
    ctx.knock_gate = &knock;

    fishing_core::WaitBiteOptions wopts{};
    wopts.timeout_s = 12.0;
    wopts.cancel_grace_s = 1.8;
    wopts.check_stamina_hot = true;
    wopts.use_knock_audio = true;
    double last_call = 0.0;
    const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
    EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::CastCancelled);
    EXPECT_EQ(ocr.calls, 2);
    EXPECT_TRUE((clock.now_s() - t0) < 3.5);
}

PETIT_TEST(CommitB_ReelHotTuningPulseAndRetractFastPoll) {
    // 1. 通过 ScopedPondHotTuningProfile 注入自定义收线连点拍频 (52ms / 40ms)，验证 run_reel_loop 严格采信
    {
        PondHotTuningProfile custom_hot{};
        custom_hot.reel_confirm_min_s = 0.09;
        custom_hot.reel_confirm_fallback_s = 0.13;
        custom_hot.reel_pulse_hold_ms = 52.0;
        custom_hot.reel_pulse_gap_ms = 40.0;
        ScopedPondHotTuningProfile scope(&custom_hot);

        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;

        Image calm(1280, 720, 3);
        calm.fill_bgr(110, 95, 75);

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 0.90; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.020);
            Image img = calm.clone();
            draw_yellow_ripple_button(img);
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.reel_timeout_s = 4.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(rr.pulse_taps >= 4);

        // 检查连点阶段按压时长精确匹配 52ms（非旧默认 48ms 或 34ms），且指离间隔把 20ms 抓帧计入后精确贴合 40ms（不串行叠加至 60ms）
        double cur_down = -1.0;
        double prev_up = -1.0;
        int matched_52ms_taps = 0;
        int matched_40ms_gaps = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "down") {
                cur_down = ev.ts;
                if (prev_up >= 0.0 && (cur_down - t0) >= 0.16) {
                    const double gap_s = cur_down - prev_up;
                    EXPECT_TRUE(gap_s >= 0.040 - 1e-4);
                    if (gap_s <= 0.045) ++matched_40ms_gaps;
                }
            } else if (ev.contact == 0 && ev.op == "up" && cur_down >= 0.0) {
                if ((cur_down - t0) >= 0.12 && std::abs((ev.ts - cur_down) - 0.052) < 1e-4) {
                    ++matched_52ms_taps;
                }
                prev_up = ev.ts;
                cur_down = -1.0;
            }
        }
        EXPECT_TRUE(matched_52ms_taps >= 4);
        EXPECT_TRUE(matched_40ms_gaps >= 3);
    }

    // 2. 验证 retract_cast_and_wait 早退轮询间隔已收紧至 0.06s（仍保持 2.25s 总窗）
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);

        const double t0 = clock.now_s();
        // 按压 0.08s 后在 t0+0.13s 恢复空闲 HUD：0.06s 步进在第 1 拍 t0+0.14s 即早退，显著快于旧 0.10s (t0+0.18s)
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 0.13; });
        LambdaFrames frames([&](int) {
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        EXPECT_TRUE(fishing_core::retract_cast_and_wait(ctx));
        EXPECT_NEAR(clock.now_s() - t0, 0.14, 1e-6);
    }
}

// 回归：retract_cast_and_wait 首拍点击后即使 hud_probe 因钓竿换皮/弱帧漏检仍返回 false，
// 只要画面右侧米白工具轮圆钮已恢复即刻早退返回 true 且严格仅点击 1 次，杜绝第 2/3 次连点反甩空竿。
PETIT_TEST(RetractCastAndWaitStopsOnToolWheelCreamBadgeWithoutDoubleCast) {
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);

    Image active_fishing(1280, 720, 3);
    active_fishing.fill_bgr(55, 168, 72);
    active_fishing.fill_rect_bgr(Rect{48, 24, 30, 40}, 80, 180, 220);
    active_fishing.fill_rect_bgr(Rect{1192, 28, 44, 38}, 60, 150, 210);

    Image recovered_with_wheel = active_fishing.clone();
    const Point wheel = mapper.point("tool_wheel");
    for (int dy = -36; dy <= 36; ++dy) {
        for (int dx = -36; dx <= 36; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 34 * 34) continue;
            const int px = wheel.x + dx;
            const int py = wheel.y + dy;
            if (px < 0 || py < 0 || px >= 1280 || py >= 720) continue;
            std::uint8_t* p = recovered_with_wheel.row(py) + px * 3;
            if (d2 <= 12 * 12) {
                p[0] = 60;
                p[1] = 70;
                p[2] = 90;
            } else {
                p[0] = 220;
                p[1] = 235;
                p[2] = 240;
            }
        }
    }
    EXPECT_FALSE(TemplateHudProbe::has_tool_wheel_cream_badge(active_fishing.view(), mapper));
    EXPECT_TRUE(TemplateHudProbe::has_tool_wheel_cream_badge(recovered_with_wheel.view(), mapper));

    const double t0 = clock.now_s();
    LambdaHudProbe hud([]() { return false; });
    LambdaFrames frames([&](int call_idx) {
        // 首次 pre 抓帧与点击后前 2 轮处于收竿动画（无工具轮），第 3 轮（t0+0.26s）工具轮圆钮恢复。
        if (call_idx >= 4) {
            return recovered_with_wheel.clone();
        }
        return active_fishing.clone();
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;

    EXPECT_TRUE(fishing_core::retract_cast_and_wait(ctx));
    int down_count = 0;
    int up_count = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "down") ++down_count;
        if (ev.op == "up") ++up_count;
    }
    EXPECT_EQ(down_count, 1);
    EXPECT_EQ(up_count, 1);
    EXPECT_TRUE((clock.now_s() - t0) < 0.50);
}

// 回归（P2）：retract_cast_and_wait 遇持续失败触控后端（窗口重建/注入返回 false）时，
// 绝不盲等 3 × 2.25s（6.75s），应在连续 2 次失败后提前中止（虚拟时钟推进 < 1.0s）并输出告警；
// 单次偶发触控失败后下一拍恢复正常触控仍能顺利完成收竿。
PETIT_TEST(RetractCastAndWaitFailsFastWhenTouchBackendFails) {
    struct ScriptedFailTouch final : ITouchBackend {
        FakeClock* clock = nullptr;
        int down_calls = 0;
        int up_calls = 0;
        int fail_first_n_downs = 99;
        int fail_first_n_ups = 0;
        bool fail_all_ups = false;

        bool touch_down(int, int, int, int) override {
            ++down_calls;
            return down_calls > fail_first_n_downs;
        }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override {
            ++up_calls;
            if (fail_all_ups) return false;
            return up_calls > fail_first_n_ups;
        }
        bool click(int, int, int, int) override { return false; }
        bool swipe(int, int, int, int, int, int, int) override { return false; }
    };

    // 1. 持续 touch_down 失败：连续 2 次失败即中止，耗时远低于 1.0s（不再盲等 3 × 2.25s）。
    {
        FakeClock clock;
        ScriptedFailTouch touch;
        touch.clock = &clock;
        touch.fail_first_n_downs = 99;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([](int) {
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            return img;
        });
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

        const double t0 = clock.now_s();
        EXPECT_FALSE(fishing_core::retract_cast_and_wait(ctx, 3));
        const double elapsed = clock.now_s() - t0;
        EXPECT_TRUE(elapsed < 1.0);
        EXPECT_EQ(touch.down_calls, 2);
        bool has_warn = false;
        for (const auto& line : logs) {
            if (line.find("触控注入失败") != std::string::npos) has_warn = true;
        }
        EXPECT_TRUE(has_warn);
    }

    // 2. 持续 touch_up 失败：同样在 2 次失败后提前中止且耗时 < 1.0s。
    {
        FakeClock clock;
        ScriptedFailTouch touch;
        touch.clock = &clock;
        touch.fail_first_n_downs = 0;
        touch.fail_all_ups = true;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([](int) {
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const double t0 = clock.now_s();
        EXPECT_FALSE(fishing_core::retract_cast_and_wait(ctx, 3));
        EXPECT_TRUE((clock.now_s() - t0) < 1.0);
        // 首拍 down 成功但 up 失败时，短退避 0.12s 后仅显式补抬一次（不二次重按 down）；补抬再失败即中止，共 1 次 down、2 次 up。
        EXPECT_EQ(touch.down_calls, 1);
        EXPECT_EQ(touch.up_calls, 2);
    }

    // 3. 首拍 down 成功、up 瞬态失败 1 次、补发 up 成功：绝不二次重按 down，落入原有 2.25s 等待窗正常恢复空闲 HUD。
    {
        FakeClock clock;
        ScriptedFailTouch touch;
        touch.clock = &clock;
        touch.fail_first_n_downs = 0;
        touch.fail_first_n_ups = 1;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        const double t0 = clock.now_s();
        // 补抬发生在 t0+0.20s（0.08s 按住 + 0.12s 退避），模拟 t0+0.35s 恢复空闲 HUD，验证落入 2.25s 等待窗而非双击。
        LambdaHudProbe hud([&]() { return touch.up_calls >= 2 && (clock.now_s() - t0) >= 0.35; });
        LambdaFrames frames([](int) {
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        EXPECT_TRUE(fishing_core::retract_cast_and_wait(ctx, 3));
        EXPECT_EQ(touch.down_calls, 1);
        EXPECT_EQ(touch.up_calls, 2);
        EXPECT_TRUE((clock.now_s() - t0) >= 0.35);
        EXPECT_TRUE((clock.now_s() - t0) < 0.60);
    }

    // 4. 首拍 down 瞬态失败、次拍恢复成功：短退避后第 2 次注入成功并正常检出空闲 HUD。
    {
        FakeClock clock;
        ScriptedFailTouch touch;
        touch.clock = &clock;
        touch.fail_first_n_downs = 1;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        LambdaHudProbe hud([&]() { return touch.up_calls >= 1; });
        LambdaFrames frames([](int) {
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const double t0 = clock.now_s();
        EXPECT_TRUE(fishing_core::retract_cast_and_wait(ctx, 3));
        EXPECT_EQ(touch.down_calls, 2);
        EXPECT_EQ(touch.up_calls, 1);
        EXPECT_TRUE((clock.now_s() - t0) < 0.50);
    }
}

PETIT_TEST(Run85_ZeroKnockRetract_WaitsForIdleHudNoPhantomCast) {
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    ScriptedKnockGate knock;
    knock.clock = &clock;
    knock.knock_offsets_s = {};

    const double t0 = clock.now_s();
    // 0.9s 屏蔽 + 7.5s 静默 = 8.40s 触发单拍收竿，模拟 0.70s 后在 t0+9.10s 恢复空闲 HUD
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 9.10; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(110, 95, 75);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.knock_gate = &knock;

    fishing_core::WaitBiteOptions wopts{};
    wopts.timeout_s = 10.5;
    wopts.use_knock_audio = true;
    wopts.retract_with_wait_on_knock_silence = false;
    double last_call = 0.0;
    const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
    EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::CastCancelled);
    const double elapsed = clock.now_s() - t0;
    EXPECT_TRUE(elapsed >= 9.10);
    EXPECT_TRUE(elapsed < 9.45);

    int click_count = 0;
    for (const auto& ev : touch.events) {
        if (ev.contact == 0 && ev.op == "click") ++click_count;
    }
    EXPECT_EQ(click_count, 1);
}

PETIT_TEST(Run92_ZeroKnockRetract_DetectsYellowHookRaceAndReturnsBite) {
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    EXPECT_TRUE(bite.set_template(make_test_bite_icon()));
    ScriptedKnockGate knock;
    knock.clock = &clock;
    knock.knock_offsets_s = {};

    const double t0 = clock.now_s();
    LambdaHudProbe hud([]() { return false; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(110, 95, 75);
        // 复现 Run 91 r=25：7.5s 提前收竿点下后（t0+8.40s）约 0.25s 恰逢黄钩亮起，必须转入正常咬钩收线！
        const double rel = clock.now_s() - t0;
        if (rel >= 8.60 && rel <= 9.20) {
            draw_bite_yellow_hook_icon(img, mapper);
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
    ctx.knock_gate = &knock;

    fishing_core::WaitBiteOptions wopts{};
    wopts.timeout_s = 10.5;
    wopts.use_knock_audio = true;
    wopts.retract_with_wait_on_knock_silence = false;
    double last_call = 0.0;
    const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
    EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Bite);
}

PETIT_TEST(Run112_CustomKnockSilenceTimeoutAbortsEarlyAndWaitsFullRetract) {
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    ScriptedKnockGate knock;
    knock.clock = &clock;
    knock.knock_offsets_s = {};

    const double t0 = clock.now_s();
    // 0.9s 落水静音 + 5.9s 静默 = 6.80s 触发单拍收竿；模拟真实 1.20s 收竿动画在 t0+8.00s 恢复空闲 HUD。
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 8.00; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(110, 95, 75);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.knock_gate = &knock;

    fishing_core::WaitBiteOptions wopts{};
    wopts.timeout_s = 10.5;
    wopts.use_knock_audio = true;
    wopts.knock_silence_timeout_s = 5.9;
    wopts.retract_with_wait_on_knock_silence = false;
    double last_call = 0.0;
    const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
    EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::CastCancelled);
    const double elapsed = clock.now_s() - t0;
    EXPECT_TRUE(elapsed >= 8.00);
    EXPECT_TRUE(elapsed < 8.35);
}

namespace {

class ResultLambdaFrames : public IFrameSource {
public:
    explicit ResultLambdaFrames(std::function<Result<Image>(int)> fn) : fn_(std::move(fn)) {}
    Result<Image> capture() override { return fn_(++idx_); }
    int count() const { return idx_; }

private:
    std::function<Result<Image>(int)> fn_;
    int idx_ = 0;
};

void stamp_zero_hunger_for_resilience(Image& img, const CoordMapper& mapper) {
    const auto hroi = mapper.roi("hunger_zero");
    for (int y = 2; y < 18; ++y) {
        for (int x = 1; x < 13; ++x) {
            if (x < 3 || x >= 11 || y < 4 || y >= 16) {
                img.set_bgr(hroi.x + 10 + x, hroi.y + 6 + y, 20, 140, 245);
            }
        }
    }
}

void draw_catch_toast_for_resilience(Image& img, const CoordMapper& mapper) {
    const Rect r = mapper.roi("catch_toast").clamped(img.width(), img.height());
    if (r.empty()) return;
    img.fill_rect_bgr(r, 28, 32, 38);
    img.fill_rect_bgr({r.x + 12, r.y + r.h / 3, std::max(16, r.w / 2), std::max(8, r.h / 4)}, 242, 244, 248);
}

Image make_sunset_static_yellow_frame() {
    // 构造黄昏暖金背景：右下按钮四象限本身就有高饱和暖黄静态光斑（无基线会误判 has_yellow_ripple=true）。
    Image img(1280, 720, 3);
    img.fill_bgr(70, 115, 165);
    draw_yellow_ripple_button(img);
    return img;
}

} // namespace

PETIT_TEST(AutoReel_ResilientOnEatCircuitBrokenNoFoodAndTransientCaptureFailures) {
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    EXPECT_TRUE(bite.set_template(make_test_bite_icon()));

    // 1. 补食熔断（CircuitBroken）不得中止 PetitAutoReel 常驻主循环：本轮停用补食并继续监听成功上鱼。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        FoodVision food;
        // 连续 3 次误开直接进入熔断态，确保 run_safe_eat_guarded 返回 EatOutcome::CircuitBroken。
        (void)food.bag_backoff().record_opening();
        (void)food.bag_backoff().record_opening();
        EXPECT_TRUE(food.bag_backoff().record_opening());

        int stage = 0; // 0=空闲饥饿触发补食熔断 -> 1=抛竿咬钩 -> 2=收线中 -> 3=弹出渔获并恢复空闲
        double reel_t0 = -1.0;
        std::vector<std::string> logs;
        LambdaHudProbe hud([&]() { return stage == 0 || stage == 3; });
        ResultLambdaFrames frames([&](int idx) -> Result<Image> {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            if (idx <= 3) {
                stage = 0;
                stamp_zero_hunger_for_resilience(img, mapper);
                return Result<Image>::success(std::move(img));
            }
            if (stage == 0) {
                stage = 1;
                draw_bite_yellow_hook_icon(img, mapper);
                return Result<Image>::success(std::move(img));
            }
            if (reel_t0 < 0.0) reel_t0 = clock.now_s();
            if ((clock.now_s() - reel_t0) < 0.90) {
                stage = 2;
                draw_white_reel_spool(img);
                if ((clock.now_s() - reel_t0) >= 0.45) draw_catch_toast_for_resilience(img, mapper);
            } else {
                stage = 3;
                draw_catch_toast_for_resilience(img, mapper);
            }
            return Result<Image>::success(std::move(img));
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.food = &food;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        AutoReelConfig cfg{};
        cfg.max_catches = 1;
        cfg.auto_eat = true;
        cfg.ocr_catch_name = false;
        cfg.max_idle_s = 10.0;
        const auto r = run_auto_reel(ctx, cfg);
        EXPECT_EQ(r.reason, FishingStopReason::CompletedMaxCasts);
        EXPECT_EQ(r.total_catches, 1);
        bool saw_eat_pause_warn = false;
        for (const auto& l : logs) {
            if (l.find("暂停自动补食") != std::string::npos) saw_eat_pause_warn = true;
        }
        EXPECT_TRUE(saw_eat_pause_warn);
    }

    // 2. 偶发 1~2 次截屏失败/空帧自动短退避恢复并清零计数；连续 3 次失败才判 CaptureFailed 退出。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        bool in_idle = false;
        double reel_t0 = -1.0;
        LambdaHudProbe hud([&]() { return in_idle; });
        ResultLambdaFrames frames([&](int idx) -> Result<Image> {
            if (idx == 1 || idx == 2) return Result<Image>::failure("transient_err");
            if (idx == 4 || idx == 5) return Result<Image>::success(Image{}); // 连续 2 帧空帧（此前第 3 帧成功已清零）
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            if (idx == 3) {
                in_idle = false;
                return Result<Image>::success(std::move(img));
            }
            if (idx == 6) {
                in_idle = false;
                draw_bite_yellow_hook_icon(img, mapper);
                return Result<Image>::success(std::move(img));
            }
            if (reel_t0 < 0.0) reel_t0 = clock.now_s();
            if ((clock.now_s() - reel_t0) < 0.90) {
                in_idle = false;
                draw_white_reel_spool(img);
                if ((clock.now_s() - reel_t0) >= 0.45) draw_catch_toast_for_resilience(img, mapper);
            } else {
                in_idle = true;
                draw_catch_toast_for_resilience(img, mapper);
            }
            return Result<Image>::success(std::move(img));
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;

        AutoReelConfig cfg{};
        cfg.max_catches = 1;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        const auto r = run_auto_reel(ctx, cfg);
        EXPECT_EQ(r.reason, FishingStopReason::CompletedMaxCasts);
        EXPECT_EQ(r.total_catches, 1);

        // 连续 3 次截屏失败 -> CaptureFailed 退出。
        ResultLambdaFrames always_fail([](int) -> Result<Image> {
            return Result<Image>::failure("hard_capture_fail");
        });
        ctx.frames = &always_fail;
        const auto rf = run_auto_reel(ctx, cfg);
        EXPECT_EQ(rf.reason, FishingStopReason::CaptureFailed);
        EXPECT_EQ(always_fail.count(), 3);
    }
}

PETIT_TEST(PersistentAssistTasks_TolerateTransientCaptureFailuresAndAbortAt3) {
    CoordMapper mapper(1280, 720);
    VisionBundle vb;

    // 1. PetitExplorationAssist: 2 次失败 -> 恢复 -> 2 次空帧 -> 正常跑完 max_ticks；连续 3 次失败 -> 退出。
    {
        FakeClock clock;
        RecordingTouch touch;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        ResultLambdaFrames frames([&](int idx) -> Result<Image> {
            if (idx == 1 || idx == 2) return Result<Image>::failure("err1");
            if (idx == 4 || idx == 5) return Result<Image>::success(Image{});
            Image img(1280, 720, 3);
            img.fill_bgr(90, 110, 95);
            return Result<Image>::success(std::move(img));
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        ExplorationAssistConfig cfg{};
        cfg.enable_rhythm = cfg.enable_dialogue = cfg.enable_auto_eat = cfg.enable_auto_reel = false;
        cfg.enable_pickup = cfg.enable_auto_jump = cfg.enable_auto_sprint = false;
        cfg.enable_tongs = cfg.enable_bug_catch = cfg.enable_cooking = cfg.enable_crafting = false;
        cfg.enable_footprints = cfg.enable_encyclopedia = false;
        cfg.max_ticks = 6;
        const auto r = run_exploration_assist(ctx, cfg);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(frames.count(), 6);

        ResultLambdaFrames hard_fail([](int) -> Result<Image> { return Result<Image>::failure("lost"); });
        ctx.frames = &hard_fail;
        const auto rf = run_exploration_assist(ctx, cfg);
        EXPECT_FALSE(rf.ok);
        EXPECT_EQ(hard_fail.count(), 3);
    }

    // 2. PetitAutoTongs (task_assist_single.cpp): 2 次瞬态失败恢复；3 次连续失败退出。
    {
        FakeClock clock;
        RecordingTouch touch;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        ResultLambdaFrames frames([&](int idx) -> Result<Image> {
            if (idx == 1 || idx == 2) return Result<Image>::failure("blip");
            Image img(1280, 720, 3);
            img.fill_bgr(90, 110, 95);
            return Result<Image>::success(std::move(img));
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        YellowCatchTaskConfig cfg{};
        cfg.auto_eat = false;
        cfg.use_cached_map = false;
        cfg.max_ticks = 4;
        const auto r = run_auto_tongs(ctx, cfg);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(frames.count(), 4);

        ResultLambdaFrames hard_fail([](int) -> Result<Image> { return Result<Image>::success(Image{}); });
        ctx.frames = &hard_fail;
        const auto rf = run_auto_tongs(ctx, cfg);
        EXPECT_FALSE(rf.ok);
        EXPECT_EQ(hard_fail.count(), 3);
    }
}

PETIT_TEST(CalmButtonBaseline_PreventsSunsetFalseOrdinaryTapInAutoReelAssistAndPondEarlyBite) {
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    EXPECT_TRUE(bite.set_template(make_test_bite_icon()));
    const Image sunset_calm = make_sunset_static_yellow_frame();

    // 预检：无基线时黄昏暖金背景会被误判为 has_yellow_ripple=true；传入冷静基线后应精准抑制为 false。
    EXPECT_TRUE(inspect_reel_button_visual(sunset_calm.view(), mapper).has_yellow_ripple);
    EXPECT_FALSE(inspect_reel_button_visual(sunset_calm.view(), mapper, sunset_calm.view()).has_yellow_ripple);

    // 1. PetitAutoReel：黄昏冷静帧后咬钩进入收线 -> 必传 calm_button_baseline，0 次误判普通鱼连点。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        bool in_idle = false;
        double reel_t0 = -1.0;
        LambdaHudProbe hud([&]() { return in_idle; });
        ResultLambdaFrames frames([&](int idx) -> Result<Image> {
            clock.sleep_s(0.05);
            Image img = sunset_calm.clone();
            if (idx == 1) {
                in_idle = false;
                return Result<Image>::success(std::move(img)); // 冷静基线帧
            }
            if (idx == 2) {
                in_idle = false;
                draw_bite_yellow_hook_icon(img, mapper);
                return Result<Image>::success(std::move(img));
            }
            if (reel_t0 < 0.0) reel_t0 = clock.now_s();
            if ((clock.now_s() - reel_t0) < 0.90) {
                in_idle = false;
                if ((clock.now_s() - reel_t0) >= 0.45) draw_catch_toast_for_resilience(img, mapper);
            } else {
                in_idle = true;
                draw_catch_toast_for_resilience(img, mapper);
            }
            return Result<Image>::success(std::move(img));
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;

        AutoReelConfig cfg{};
        cfg.max_catches = 1;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        const auto r = run_auto_reel(ctx, cfg);
        EXPECT_EQ(r.reason, FishingStopReason::CompletedMaxCasts);
        EXPECT_EQ(r.total_catches, 1);
        EXPECT_EQ(r.pulse_taps, 0);
    }

    // 2. 鱼塘早咬（already_bitten=true）：透传 pre_calm_button_baseline -> 不误入普通鱼高频连点。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 0.90; });
        ResultLambdaFrames frames([&](int) -> Result<Image> {
            clock.sleep_s(0.05);
            Image img = sunset_calm.clone();
            if ((clock.now_s() - t0) >= 0.45) draw_catch_toast_for_resilience(img, mapper);
            return Result<Image>::success(std::move(img));
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;

        PatrolFishingConfig pcfg{};
        pcfg.ocr_catch_name = false;
        pcfg.gentle_redline = true;
        pcfg.cast_strategy = CastStrategy::V040Adaptive;
        PatrolFishingResult pres{};
        double last_call = 0.0;
        int escaped = 0;
        int timeouts = 0;
        const auto oc = detail::reel_pond_cast(
            ctx, pcfg, illum, pres, last_call, t0 + 15.0, {640, 360}, false,
            "pond_calm_test", t0, escaped, timeouts, /*already_bitten=*/true,
            /*allow_visual_toast_fallback=*/true, 0.30, /*fast_bite=*/false, sunset_calm.view());
        EXPECT_EQ(oc, detail::PondReelOutcome::Caught);
        // 拉线持续按压（非普通鱼高频连点）下 contact 0 down 次数应极少（仅起竿 1 次，不会 >= 4 次连点）。
        int reel_downs = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "down") ++reel_downs;
        }
        EXPECT_TRUE(reel_downs <= 2);
    }
}

PETIT_TEST(PullFishIgnoresFalseCatchToastAndOrdinaryToastPauseRecovers) {
    // 1. 复现 012844 真机日志根因：拉线鱼 (has_reel_spool=true) 期间左栏 catch_toast ROI 反复出现白字暗底干扰（海浪/好友吐司/角色名），
    //    绝不可触发永久松手死锁，必须持续按压拉线直至真实返回空闲 HUD，且不把战斗中伪吐司误锁为 saw_toast_visual_pop_in。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        Image calm(1280, 720, 3);
        calm.fill_bgr(110, 95, 75);

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 3.20; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.035);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed < 3.20) {
                draw_white_reel_spool(img);
                // 0.60s 起持续注入左栏白字暗底伪吐司（覆盖单帧与多帧两种场景）
                if (elapsed >= 0.60) {
                    draw_catch_toast_for_resilience(img, mapper);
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
        cfg.reel_timeout_s = 10.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_FALSE(rr.saw_toast_visual_pop_in);
        EXPECT_EQ(rr.pulse_taps, 0);

        // 首次松手必须发生在 3.20s 进入空闲 HUD 之后，绝不能在 0.60s 伪吐司出现时提前松手！
        double first_up = -1.0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "up") {
                first_up = ev.ts;
                break;
            }
        }
        EXPECT_TRUE(first_up >= t0 + 3.15);
    }

    // 2. 普通鱼连点模式：
    //    - 活跃黄波期间出现伪吐司不中断连点；
    //    - 战斗按钮消失且伪吐司持续 >= 3 帧进入暂止后，若黄波重现或暂止超 3.2s 仍未回空闲 HUD，必须自动恢复连点（杜绝永久锁死）。
    {
        fishing_core::ReelToastPauseState st{};
        ReelButtonVisual active_yellow{};
        active_yellow.has_yellow_ripple = true;
        ReelButtonVisual no_btn{};
        ReelButtonVisual active_spool{};
        active_spool.has_reel_spool = true;

        // 活跃黄波硬否决暂止
        for (int i = 0; i < 5; ++i) {
            const auto ev = fishing_core::step_reel_toast_pause_state(
                st, active_yellow, /*ordinary_ripple_mode=*/true, /*line_pull_confirmed=*/false,
                /*toast_pop_this_frame=*/true, 1.0 + i * 0.04, 10.0 + i * 0.04, 0.80);
            EXPECT_EQ(ev, fishing_core::ReelToastPauseEvent::None);
            EXPECT_FALSE(st.paused);
        }

        // 无战斗按钮 + 连续 3 帧吐司才进入暂止（第 1、2 帧单/双帧抖动不触发）
        EXPECT_EQ(fishing_core::step_reel_toast_pause_state(st, no_btn, true, false, true, 1.30, 11.00, 0.80),
                  fishing_core::ReelToastPauseEvent::None);
        EXPECT_FALSE(st.paused);
        EXPECT_EQ(fishing_core::step_reel_toast_pause_state(st, no_btn, true, false, true, 1.34, 11.04, 0.80),
                  fishing_core::ReelToastPauseEvent::None);
        EXPECT_FALSE(st.paused);
        EXPECT_EQ(fishing_core::step_reel_toast_pause_state(st, no_btn, true, false, true, 1.38, 11.08, 0.80),
                  fishing_core::ReelToastPauseEvent::EnteredPause);
        EXPECT_TRUE(st.paused);

        // 战斗按钮重现（黄波或渔轮）立即解除暂止
        EXPECT_EQ(fishing_core::step_reel_toast_pause_state(st, active_yellow, true, false, true, 1.42, 11.12, 0.80),
                  fishing_core::ReelToastPauseEvent::ResumedByFightButton);
        EXPECT_FALSE(st.paused);

        // 再次进入暂止后，若超 3.2s 仍未回空闲 HUD，自动超时解除并冷却
        for (int i = 0; i < 3; ++i) {
            (void)fishing_core::step_reel_toast_pause_state(
                st, no_btn, true, false, true, 2.0 + i * 0.04, 12.0 + i * 0.04, 0.80);
        }
        EXPECT_TRUE(st.paused);
        EXPECT_EQ(fishing_core::step_reel_toast_pause_state(st, no_btn, true, false, true, 5.5, 15.30, 0.80),
                  fishing_core::ReelToastPauseEvent::ResumedByTimeout);
        EXPECT_FALSE(st.paused);

        // 拉线鱼模式哪怕无渔轮按钮且吐司持续弹出，也绝不进入吐司暂止
        for (int i = 0; i < 6; ++i) {
            const auto ev = fishing_core::step_reel_toast_pause_state(
                st, no_btn, /*ordinary_ripple_mode=*/false, /*line_pull_confirmed=*/true,
                /*toast_pop_this_frame=*/true, 6.0 + i * 0.04, 20.0 + i * 0.04, 0.80);
            EXPECT_EQ(ev, fishing_core::ReelToastPauseEvent::None);
            EXPECT_FALSE(st.paused);
        }
        EXPECT_EQ(fishing_core::step_reel_toast_pause_state(st, active_spool, false, true, true, 6.3, 20.3, 0.80),
                  fishing_core::ReelToastPauseEvent::None);
        EXPECT_FALSE(st.paused);
    }
}

PETIT_TEST(PullFishCelebrationNoSpoolIgnoresRedLine_CombatSpoolRedLineSetsNearTension) {
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(110, 95, 75);

    // 预检：构造的红线干扰样本确实能触发 RedLineDetector，避免测试因红线本身未被检出而假通过。
    {
        Image probe_img = calm.clone();
        draw_red_line_tension_for_reel(probe_img, mapper);
        IlluminantCache probe_illum;
        const auto& illum = probe_illum.get(probe_img.view(), 1.0);
        EXPECT_TRUE(RedLineDetector::detect(probe_img.view(), mapper, illum, nullptr, nullptr).has_value());
    }

    // 1. 拉线鱼战斗期间 has_reel_spool=true（0 红线），随后进入 2.6s 庆祝动画（has_reel_spool=false）
    //    且画面持续出现红线背景干扰 -> 不得污染 last_red_tension_t，res.ended_near_red_tension 必为 false。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 4.60; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.04);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed < 2.00) {
                // 拉线鱼战斗期：持续可见白色渔轮且无红线。
                draw_white_reel_spool(img);
            } else if (elapsed < 4.60) {
                // 2.6s 庆祝动画期：无渔轮，但背景持续出现可被 RedLineDetector 误检的红线干扰。
                if (elapsed >= 2.20) {
                    draw_red_line_tension_for_reel(img, mapper);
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
        cfg.reel_timeout_s = 12.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_FALSE(rr.ended_near_red_tension);
    }

    // 2. 拉线鱼战斗中 has_reel_spool=true 期间真实出现红线，紧接 0.6s 内断线回空闲 HUD -> ended_near_red_tension 必为 true。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 2.55; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.04);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed < 2.55) {
                draw_white_reel_spool(img);
                // 越过起竿保护期后，在 1.65s..2.10s 战斗中真实拉红线，随后 ~0.45s（<=0.6s）断线回空闲 HUD。
                if (elapsed >= 1.65 && elapsed <= 2.10) {
                    draw_red_line_tension_for_reel(img, mapper);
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

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(rr.red_events >= 1);
        EXPECT_TRUE(rr.ended_near_red_tension);
    }
}

PETIT_TEST(Pr1518WaitForBitePollsPassiveVisitWatcherAndContinuesFresh) {
    CoordMapper mapper(1280, 720);
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    LambdaHudProbe hud([]() { return false; });
    BiteDetector bite;
    bite.set_template(make_test_bite_icon());

    Image calm(1280, 720, 3);
    calm.fill_bgr(120, 145, 95);
    Image with_bite = calm.clone();
    draw_bite_yellow_hook_icon(with_bite, mapper);

    int frame_idx = 0;
    LambdaFrames frames([&](int) {
        ++frame_idx;
        return (frame_idx >= 2) ? with_bite.clone() : calm.clone();
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;

    int watcher_calls = 0;
    fishing_core::WaitBiteOptions wopts{};
    wopts.timeout_s = 5.0;
    wopts.deadline_s = 200.0;
    wopts.strict_pond_result = true;
    wopts.passive_frame_poll = [&](const ImageView&) {
        ++watcher_calls;
        // 首帧模拟点击同意拜访申请（返回 true -> 立即换下一帧再检咬钩）。
        return watcher_calls == 1;
    };

    double last_call_t = 0.0;
    const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call_t);
    EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Bite);
    EXPECT_EQ(watcher_calls, 1);
    EXPECT_EQ(frames.count(), 2);
}

PETIT_TEST(Wave5_OrdinaryRippleWatchdogBreaksDeadLoopAndSwitchesPullTension) {
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(110, 95, 75);

    // Subcase A: 复现 RMX3888 Run 6 第 7 竿 60s 空转死锁——开局黄波锁入 ordinary_ripple_mode 后彻底无黄波/无渔轮/无空闲 HUD，
    // 看门狗必须在 ~11.1s 提前退环止损（< 13.5s），绝不白烧 60s。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.030);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed >= 0.16 && elapsed <= 0.36) {
                draw_yellow_ripple_button(img);
            }
            return img;
        });

        bool saw_dead_loop_log = false;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view msg) {
            if (msg.find("提前结束收线避免 60s 空转死锁") != std::string_view::npos) {
                saw_dead_loop_log = true;
            }
        };

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.gentle_redline = true;
        cfg.reel_timeout_s = 60.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        const double total_s = clock.now_s() - t0;
        EXPECT_EQ(rr.outcome, ReelOutcome::Timeout);
        EXPECT_FALSE(rr.end_frame.empty());
        EXPECT_TRUE(saw_dead_loop_log);
        EXPECT_TRUE(total_s >= 10.5 && total_s <= 13.5);
        EXPECT_FALSE(guard.is_pressed(0));
    }

    // Subcase B: 模拟吐司漏检导致连点穿入「抛竿↔收竿」自循环——只要持续连点 is_idle_hud 就被压为 false，
    // 看门狗停点静默探查 >= 0.45s 后 is_idle_hud 立刻恢复，整竿按 Caught 正常结算。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() {
            const double now = clock.now_s();
            if ((now - t0) < 5.0) return false;
            double last_tap_s = t0;
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "down") last_tap_s = ev.ts;
            }
            return (now - last_tap_s) >= 0.45;
        });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.030);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed >= 0.16 && elapsed <= 0.36) {
                draw_yellow_ripple_button(img);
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
        cfg.reel_timeout_s = 60.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        const double total_s = clock.now_s() - t0;
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(total_s >= 9.8 && total_s <= 12.0);
        EXPECT_FALSE(guard.is_pressed(0));
    }

    // Subcase C: 拉线鱼被早期黄波残影误锁且渔轮漏检，进入静默探针后检出连续 2 帧红线张力 -> 自动切回拉线控线并正常上鱼。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 12.50; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.035);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed >= 0.16 && elapsed <= 0.36) {
                draw_yellow_ripple_button(img);
            } else if (elapsed >= 9.40 && elapsed <= 10.60) {
                draw_red_line_tension_for_reel(img, mapper);
            }
            return img;
        });

        bool saw_switch_pull_log = false;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view msg) {
            if (msg.find("静默探针检出活跃张力鱼线") != std::string_view::npos) {
                saw_switch_pull_log = true;
            }
        };

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.gentle_redline = true;
        cfg.reel_timeout_s = 60.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(saw_switch_pull_log);
        EXPECT_FALSE(guard.is_pressed(0));
    }

    // Subcase D: 低帧率或 6.5s 长拉普通鱼按压护栏不干扰 30 FPS 常规普通鱼，且在卡顿/长拉时自动抬高至 >= 52ms。
    EXPECT_TRUE(std::abs(fishing_core::resolve_ordinary_tap_hold_s(0.040, 3.0, 15.0) - 0.040) < 1e-9);
    EXPECT_TRUE(fishing_core::resolve_ordinary_tap_hold_s(0.040, 6.6, 15.0) >= 0.052);
    EXPECT_TRUE(fishing_core::resolve_ordinary_tap_hold_s(0.040, 2.0, 42.0) >= 0.052);
}

PETIT_TEST(Wave13_PullFishPostFightSuppressesAccidentalRecastRehold) {
    // 1. 纯护栏分支核验：仅当确认拉线鱼 + 已抬指 + 未按压无渔轮 >=0.14s 且 >=2 帧 + 无张力鱼线证据时才抑制新按压。
    EXPECT_TRUE(fishing_core::should_suppress_post_fight_rehold(true, false, 0.15, 2, false));
    EXPECT_FALSE(fishing_core::should_suppress_post_fight_rehold(false, false, 0.30, 4, false));
    EXPECT_FALSE(fishing_core::should_suppress_post_fight_rehold(true, true, 0.30, 4, false));
    EXPECT_FALSE(fishing_core::should_suppress_post_fight_rehold(true, false, 0.10, 2, false));
    EXPECT_FALSE(fishing_core::should_suppress_post_fight_rehold(true, false, 0.20, 1, false));
    EXPECT_FALSE(fishing_core::should_suppress_post_fight_rehold(true, false, 0.30, 4, true));

    // 2. 端到端复现 Run 14 t=224.34s：拉线鱼红线控线结束后进入 2.2s 庆祝动画（无渔轮、无鱼线、未回空闲 HUD），
    //    严禁在庆祝后段（尤其空闲 HUD 淡入前 1 帧）再次向 cast_button 下发 touch_down 导致 35ms 误复抛入水。
    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(110, 95, 75);

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    const double t0 = clock.now_s();
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 4.20; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.035);
        Image img = calm.clone();
        const double elapsed = clock.now_s() - t0;
        if (elapsed < 2.00) {
            draw_white_reel_spool(img);
            if (elapsed >= 1.40 && elapsed <= 1.85) {
                draw_red_line_tension_for_reel(img, mapper);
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
    cfg.reel_timeout_s = 12.0;
    cfg.idle_confirm_min_s = 0.80;
    cfg.ocr_catch_name = false;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
    EXPECT_TRUE(rr.red_events >= 1);
    EXPECT_FALSE(guard.is_pressed(0));

    int post_fight_downs = 0;
    for (const auto& ev : touch.events) {
        const double rel = ev.ts - t0;
        if (ev.contact == 0 && ev.op == "down" && rel >= 2.35) {
            ++post_fight_downs;
        }
    }
    EXPECT_EQ(post_fight_downs, 0);
}

PETIT_TEST(Wave14_PullDeadHoldProbesReleaseAndAbortsDeadLoop) {
    // 1. 纯护栏分支核验
    EXPECT_TRUE(fishing_core::should_probe_release_pull_dead_hold(true, true, 3.5, 110.0, 100.0));
    EXPECT_FALSE(fishing_core::should_probe_release_pull_dead_hold(false, true, 5.0, 110.0, 100.0));
    EXPECT_FALSE(fishing_core::should_probe_release_pull_dead_hold(true, false, 5.0, 110.0, 100.0));
    EXPECT_FALSE(fishing_core::should_probe_release_pull_dead_hold(true, true, 3.4, 110.0, 100.0));
    EXPECT_FALSE(fishing_core::should_probe_release_pull_dead_hold(true, true, 4.0, 110.0, 112.0));

    EXPECT_TRUE(fishing_core::should_abort_pull_unheld_dead_loop(true, false, 4.2, 6.0));
    EXPECT_FALSE(fishing_core::should_abort_pull_unheld_dead_loop(false, false, 5.0, 6.0));
    EXPECT_FALSE(fishing_core::should_abort_pull_unheld_dead_loop(true, true, 5.0, 6.0));
    EXPECT_FALSE(fishing_core::should_abort_pull_unheld_dead_loop(true, false, 4.1, 6.0));
    EXPECT_FALSE(fishing_core::should_abort_pull_unheld_dead_loop(true, false, 5.0, 3.5));

    CoordMapper mapper(1280, 720);
    Image calm(1280, 720, 3);
    calm.fill_bgr(110, 95, 75);

    // 2. Subcase A: 复现 Run 16 10:44:40 死按抛竿瞄准态：死按 3.5s 后触发松指自检，
    //    松指后若空闲 HUD 恢复则立即按 Caught 结算（<7s，不再死烧 60s！）。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        // 模拟按住 cast_button 期间处于瞄准态（is_idle_hud 永远 false），一旦抬指（t>=2.0 且 !pressed）立刻恢复空闲 HUD。
        LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 2.00 && !guard.is_pressed(0); });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.035);
            Image img = calm.clone();
            const double elapsed = clock.now_s() - t0;
            if (elapsed < 1.80) {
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

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.gentle_redline = true;
        cfg.reel_timeout_s = 60.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        const double total_s = clock.now_s() - t0;
        EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
        EXPECT_TRUE(total_s >= 5.0 && total_s <= 7.0);
        EXPECT_FALSE(guard.is_pressed(0));
    }

    // 3. Subcase B: 松指自检后若浮漂甩入水面（is_idle_hud 仍 false、无渔轮无鱼线），
    //    在 ~9.8s（1.8+3.5+4.2）提前 Timeout 退环交由外层收线，而非死烧 60s！
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        IlluminantCache illum;
        BiteDetector bite;
        VisionBundle vb;

        const double t0 = clock.now_s();
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.035);
            Image img = calm.clone();
            if ((clock.now_s() - t0) < 1.80) {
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

        FixedFishingConfig cfg{};
        cfg.cast_strategy = CastStrategy::V040Adaptive;
        cfg.gentle_redline = true;
        cfg.reel_timeout_s = 60.0;
        cfg.idle_confirm_min_s = 0.80;
        cfg.ocr_catch_name = false;

        const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
        const double total_s = clock.now_s() - t0;
        EXPECT_EQ(rr.outcome, ReelOutcome::Timeout);
        EXPECT_FALSE(rr.end_frame.empty());
        EXPECT_TRUE(total_s >= 9.0 && total_s <= 11.5);
        EXPECT_FALSE(guard.is_pressed(0));
    }
}

// 回归：confirm_wait_bite_hit 纯函数不变量——严格高置信黄钩单帧零延迟即出；
// 仅音频放宽阈值边缘命中时必须连续 2 帧确认，单帧闪现或断开则归零拒绝抢拉。
PETIT_TEST(ConfirmWaitBiteHitGuardRequiresTwoFramesForAudioRelaxedOnly) {
    const BiteDetectThresholds strict_thr{}; // cc=0.78, sq=0.70, relax=0.06
    BiteHit strict_hit{};
    strict_hit.cc_score = 0.82;
    strict_hit.sq_score = 0.76;

    BiteHit relaxed_hit{};
    relaxed_hit.cc_score = 0.74;
    relaxed_hit.sq_score = 0.66;

    int streak = 0;
    // 1. 严格高置信黄钩：纯视觉或叠加音频均 1 帧瞬发且重置连击。
    {
        streak = 1;
        const auto d_icon = fishing_core::confirm_wait_bite_hit(strict_hit, strict_thr, false, streak);
        EXPECT_TRUE(d_icon.confirmed);
        EXPECT_TRUE(d_icon.by_icon);
        EXPECT_FALSE(d_icon.by_audio);
        EXPECT_FALSE(d_icon.pending_audio_relax);
        EXPECT_EQ(streak, 0);

        streak = 1;
        const auto d_audio = fishing_core::confirm_wait_bite_hit(strict_hit, strict_thr, true, streak);
        EXPECT_TRUE(d_audio.confirmed);
        EXPECT_TRUE(d_audio.by_audio);
        EXPECT_FALSE(d_audio.by_icon);
        EXPECT_EQ(streak, 0);
    }

    // 2. 音频放宽边缘命中单帧后断开：第 1 帧不触发，断帧归零，后续再单帧仍不触发。
    {
        streak = 0;
        const auto d1 = fishing_core::confirm_wait_bite_hit(relaxed_hit, strict_thr, true, streak);
        EXPECT_FALSE(d1.confirmed);
        EXPECT_TRUE(d1.pending_audio_relax);
        EXPECT_EQ(streak, 1);

        const auto d_gap = fishing_core::confirm_wait_bite_hit(std::nullopt, strict_thr, true, streak);
        EXPECT_FALSE(d_gap.confirmed);
        EXPECT_FALSE(d_gap.pending_audio_relax);
        EXPECT_EQ(streak, 0);

        // 非音频帧即使出现边缘分数也不计连击且不触发。
        const auto d_no_audio = fishing_core::confirm_wait_bite_hit(relaxed_hit, strict_thr, false, streak);
        EXPECT_FALSE(d_no_audio.confirmed);
        EXPECT_EQ(streak, 0);
    }

    // 3. 音频放宽边缘命中连续 2 帧：第 1 帧挂起，第 2 帧确认命中并标记 by_audio=true。
    {
        streak = 0;
        const auto d1 = fishing_core::confirm_wait_bite_hit(relaxed_hit, strict_thr, true, streak);
        EXPECT_FALSE(d1.confirmed);
        EXPECT_TRUE(d1.pending_audio_relax);
        EXPECT_EQ(streak, 1);

        const auto d2 = fishing_core::confirm_wait_bite_hit(relaxed_hit, strict_thr, true, streak);
        EXPECT_TRUE(d2.confirmed);
        EXPECT_TRUE(d2.by_audio);
        EXPECT_FALSE(d2.by_icon);
        EXPECT_FALSE(d2.pending_audio_relax);
        EXPECT_EQ(streak, 2);
    }

    // 4. 音频咬钩叠加中高置信放宽分（cc=0.76, sq=0.68 >= 0.75/0.67）：单帧零延迟即刻确认，避免夜间/反光下白增 1 帧提竿延迟。
    {
        BiteHit mid_high_hit{};
        mid_high_hit.cc_score = 0.76;
        mid_high_hit.sq_score = 0.68;
        streak = 0;
        const auto d_fast = fishing_core::confirm_wait_bite_hit(mid_high_hit, strict_thr, true, streak);
        EXPECT_TRUE(d_fast.confirmed);
        EXPECT_TRUE(d_fast.by_audio);
        EXPECT_FALSE(d_fast.pending_audio_relax);
        EXPECT_EQ(streak, 0);
    }
}

// 回归：wait_for_bite_30hz 端到端验证——降质黄钩仅靠音频放宽阈值命中时单帧不抢拉、连续 2 帧稳定返回 Bite(by_audio=true)，
// 严格高置信黄钩帧仍保持 1 帧瞬发。
PETIT_TEST(WaitForBiteAudioRelaxedRequiresTwoConsecutiveFrames) {
    CoordMapper mapper(1280, 720);
    Image tpl(26, 34, 3);
    tpl.fill_bgr(104, 213, 243);
    for (int x = 0; x < 26; ++x) {
        tpl.set_bgr(x, 0, 50, 169, 218);
        tpl.set_bgr(x, 1, 50, 169, 218);
        tpl.set_bgr(x, 32, 50, 169, 218);
        tpl.set_bgr(x, 33, 50, 169, 218);
    }
    tpl.fill_rect_bgr({14, 5, 5, 20}, 59, 88, 109);
    tpl.fill_rect_bgr({6, 21, 13, 5}, 59, 88, 109);
    tpl.fill_rect_bgr({5, 14, 5, 10}, 59, 88, 109);
    tpl.fill_rect_bgr({13, 4, 7, 5}, 59, 88, 109);
    tpl.fill_rect_bgr({15, 5, 3, 3}, 104, 213, 243);

    BiteDetector bite;
    EXPECT_TRUE(bite.set_template(tpl, 1.0));

    auto make_water = [&]() {
        Image img(1280, 720, 3);
        img.fill_bgr(135, 110, 55);
        return img;
    };
    auto blit_bgr = [](Image& dst, const Image& src, int ox, int oy) {
        for (int y = 0; y < src.height(); ++y) {
            for (int x = 0; x < src.width(); ++x) {
                const std::uint8_t* p = src.ptr(x, y);
                dst.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
            }
        }
    };

    Image strict_frame = make_water();
    blit_bgr(strict_frame, tpl, 580, 310);

    BiteDetectThresholds strict_thr{};
    BiteDetectThresholds rel_thr{};
    rel_thr.cc_threshold = std::max(0.50, strict_thr.cc_threshold - strict_thr.audio_relax_margin);
    rel_thr.sq_threshold = std::max(0.45, strict_thr.sq_threshold - strict_thr.audio_relax_margin);
    EXPECT_TRUE(bite.detect(strict_frame.view(), mapper, nullptr, nullptr, &strict_thr).has_value());

    // 标定一帧仅音频放宽阈值命中而严格阈值不命中的降质黄钩帧。
    Image relaxed_frame = make_water();
    bool calibrated = false;
    for (int erase_rows = 1; erase_rows <= tpl.height() - 4; ++erase_rows) {
        Image deg = tpl.clone();
        for (int y = 0; y < erase_rows; ++y) {
            for (int x = 0; x < deg.width(); ++x) {
                deg.set_bgr(x, y, 104, 213, 243);
            }
        }
        Image cand = make_water();
        blit_bgr(cand, deg, 580, 310);
        const bool strict_hit = bite.detect(cand.view(), mapper, nullptr, nullptr, &strict_thr).has_value();
        const bool relax_hit = bite.detect(cand.view(), mapper, nullptr, nullptr, &rel_thr).has_value();
        if (!strict_hit && relax_hit) {
            relaxed_frame = std::move(cand);
            calibrated = true;
            break;
        }
    }
    EXPECT_TRUE(calibrated);

    // 1. 仅喂 1 帧音频放宽边缘命中帧（其余为空水面）：绝不误返 Bite，平稳走到 Timeout。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return false; });
        ScriptedKnockGate knock;
        knock.clock = &clock;
        knock.bite_offset_s = 0.0;
        LambdaFrames frames([&](int idx) {
            clock.sleep_s(0.035);
            return (idx == 2) ? relaxed_frame.clone() : make_water();
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.knock_gate = &knock;

        fishing_core::WaitBiteOptions wopts{};
        wopts.timeout_s = 0.25;
        wopts.cancel_grace_s = 1.8;
        wopts.use_knock_audio = true;
        double last_call = 0.0;
        const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
        EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Timeout);
        EXPECT_FALSE(wr.bite_by_audio);
    }

    // 2. 连续喂 2 帧音频放宽边缘命中帧（第 2、3 帧）：在第 2 帧连击处稳定返回 Bite 且 bite_by_audio=true。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return false; });
        ScriptedKnockGate knock;
        knock.clock = &clock;
        knock.bite_offset_s = 0.0;
        LambdaFrames frames([&](int idx) {
            clock.sleep_s(0.035);
            return (idx == 2 || idx == 3) ? relaxed_frame.clone() : make_water();
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.knock_gate = &knock;

        fishing_core::WaitBiteOptions wopts{};
        wopts.timeout_s = 0.50;
        wopts.cancel_grace_s = 1.8;
        wopts.use_knock_audio = true;
        double last_call = 0.0;
        const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
        EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Bite);
        EXPECT_TRUE(wr.bite_by_audio);
        EXPECT_EQ(frames.count(), 3);
    }

    // 3. 严格高置信黄钩帧（仅第 2 帧）：仍保持单帧零延迟瞬发返回 Bite。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int idx) {
            clock.sleep_s(0.035);
            return (idx == 2) ? strict_frame.clone() : make_water();
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;

        fishing_core::WaitBiteOptions wopts{};
        wopts.timeout_s = 0.50;
        wopts.cancel_grace_s = 1.8;
        wopts.use_knock_audio = false;
        double last_call = 0.0;
        const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
        EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Bite);
        EXPECT_FALSE(wr.bite_by_audio);
        EXPECT_EQ(frames.count(), 2);
    }
}

PETIT_TEST(AudioKnock_FakeActive1LsbNoiseNeverEarlyRetracts) {
    constexpr int kSr = 48000;
    constexpr std::size_t kFrameAudioSamples = 2400; // 50 ms @ 48 kHz
    std::vector<std::int16_t> lsb_pcm(kFrameAudioSamples, 0);
    for (std::size_t i = 0; i < kFrameAudioSamples; ++i) {
        lsb_pcm[i] = ((i & 1u) == 0u) ? static_cast<std::int16_t>(1) : static_cast<std::int16_t>(-1);
    }

    // 1. 持续喂入 1-LSB (-90.3 dBFS, rms ≈ 3.05e-5) 微弱底噪超过 6.8s/7.5s：
    //    绝不触发静默提前收竿，保持纯视觉等咬至完整超时，本竿低电平提示仅打印 1 次且输出 [AUDIO_CAST] 统计。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        BiteDetector bite;
        AudioKnockGate gate;
        gate.set_stream_active(true, clock.now_s());

        const double t0 = clock.now_s();
        std::vector<std::string> logs;
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            gate.feed_pcm16(lsb_pcm.data(), lsb_pcm.size(), kSr, clock.now_s());
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.knock_gate = &gate;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        fishing_core::WaitBiteOptions wopts{};
        wopts.timeout_s = 9.5;
        wopts.use_knock_audio = true;
        wopts.knock_silence_timeout_s = 6.8;
        wopts.retract_with_wait_on_knock_silence = false;
        double last_call = 0.0;
        const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);

        EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Timeout);
        EXPECT_TRUE((clock.now_s() - t0) >= 9.5);
        int click_count = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "click") ++click_count;
        }
        EXPECT_EQ(click_count, 0);

        int low_level_msgs = 0;
        int audio_cast_msgs = 0;
        bool saw_untrusted_diag = false;
        for (const auto& line : logs) {
            if (line.find("跳过静默提前收竿") != std::string::npos) {
                ++low_level_msgs;
                EXPECT_TRUE(line.find("rms_max=") != std::string::npos);
                EXPECT_TRUE(line.find("peak_max=") != std::string::npos);
            }
            if (line.find("[AUDIO_CAST]") != std::string::npos) {
                ++audio_cast_msgs;
                if (line.find("avail=1 trust=0") != std::string::npos &&
                    line.find("eff=0") != std::string::npos) {
                    saw_untrusted_diag = true;
                }
            }
        }
        EXPECT_EQ(low_level_msgs, 1);
        EXPECT_EQ(audio_cast_msgs, 1);
        EXPECT_TRUE(saw_untrusted_diag);
    }

    // 2. 1-LSB 假活跃期间若鱼在 t0+8.9s（晚于 0.9+7.5=8.4s 静默门限）出现黄钩，必须顺利纯视觉命中 Bite。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        BiteDetector bite;
        EXPECT_TRUE(bite.set_template(make_test_bite_icon()));
        AudioKnockGate gate;
        gate.set_stream_active(true, clock.now_s());

        const double t0 = clock.now_s();
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            gate.feed_pcm16(lsb_pcm.data(), lsb_pcm.size(), kSr, clock.now_s());
            Image img(1280, 720, 3);
            img.fill_bgr(110, 95, 75);
            if ((clock.now_s() - t0) >= 8.90) {
                draw_bite_yellow_hook_icon(img, mapper);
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
        ctx.knock_gate = &gate;

        fishing_core::WaitBiteOptions wopts{};
        wopts.timeout_s = 10.5;
        wopts.use_knock_audio = true;
        wopts.retract_with_wait_on_knock_silence = false;
        double last_call = 0.0;
        const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);
        EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::Bite);
        EXPECT_TRUE((clock.now_s() - t0) >= 8.90);
    }
}

PETIT_TEST(AudioKnock_RealGameLevelAmbientStillTriggersSilenceRetract) {
    constexpr int kSr = 48000;
    constexpr std::size_t kFrameAudioSamples = 2400; // 50 ms @ 48 kHz
    std::vector<std::int16_t> ambient_pcm(kFrameAudioSamples, 0);
    std::uint32_t seed = 987654321u;
    for (std::size_t i = 0; i < kFrameAudioSamples; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const double u = static_cast<double>(seed & 0xFFFFu) / 32768.0 - 1.0;
        // 振幅 ~0.002 -> rms ≈ 0.00115 > kKnockEffectiveRmsMin，平稳无碰钩脉冲
        ambient_pcm[i] = static_cast<std::int16_t>(std::lround(u * 0.002 * 32767.0));
    }

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    BiteDetector bite;
    AudioKnockGate gate;
    gate.set_stream_active(true, clock.now_s());

    const double t0 = clock.now_s();
    std::vector<std::string> logs;
    // 0.9s 落水屏蔽 + 6.8s 静默 = 7.70s 触发提前收竿，模拟 0.90s 后在 t0+8.60s 恢复空闲 HUD
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 8.60; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        gate.feed_pcm16(ambient_pcm.data(), ambient_pcm.size(), kSr, clock.now_s());
        Image img(1280, 720, 3);
        img.fill_bgr(110, 95, 75);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.knock_gate = &gate;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    fishing_core::WaitBiteOptions wopts{};
    wopts.timeout_s = 10.5;
    wopts.use_knock_audio = true;
    wopts.knock_silence_timeout_s = 6.8;
    wopts.retract_with_wait_on_knock_silence = false;
    double last_call = 0.0;
    const auto wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call);

    EXPECT_EQ(wr.outcome, fishing_core::WaitBiteOutcome::CastCancelled);
    const double elapsed = clock.now_s() - t0;
    EXPECT_TRUE(elapsed >= 8.60);
    EXPECT_TRUE(elapsed < 9.10);

    int click_count = 0;
    for (const auto& ev : touch.events) {
        if (ev.contact == 0 && ev.op == "click") ++click_count;
    }
    EXPECT_EQ(click_count, 1);

    bool saw_retract_msg = false;
    bool saw_trusted_diag = false;
    bool saw_low_level_msg = false;
    for (const auto& line : logs) {
        if (line.find("未闻碰钩声") != std::string::npos) saw_retract_msg = true;
        if (line.find("跳过静默提前收竿") != std::string::npos) saw_low_level_msg = true;
        if (line.find("[AUDIO_CAST]") != std::string::npos &&
            line.find("avail=1 trust=1") != std::string::npos) {
            saw_trusted_diag = true;
        }
    }
    EXPECT_TRUE(saw_retract_msg);
    EXPECT_TRUE(saw_trusted_diag);
    EXPECT_FALSE(saw_low_level_msg);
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
    std::cout << "[test_pond_commit_b_bite_reel] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
