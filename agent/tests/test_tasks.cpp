#include "test_framework.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "petit/exploration_vision.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/virtual_joystick.hpp"

namespace {

class FakeClock final : public petit::IClock {
public:
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) t += seconds;
    }
};

class ScriptedTouchBackend final : public petit::ITouchBackend {
public:
    bool pressed[5] = {false, false, false, false, false};
    int clicks = 0;
    int downs = 0;
    int ups = 0;
    std::vector<petit::Point> clicked_points;

    bool touch_down(int contact, int /*x*/, int /*y*/, int /*pressure*/) override {
        if (contact >= 0 && contact < 5) pressed[contact] = true;
        ++downs;
        return true;
    }
    bool touch_move(int /*contact*/, int /*x*/, int /*y*/, int /*pressure*/) override { return true; }
    bool touch_up(int contact) override {
        if (contact >= 0 && contact < 5) pressed[contact] = false;
        ++ups;
        return true;
    }
    bool click(int x, int y, int /*contact*/, int /*pressure*/) override {
        ++clicks;
        clicked_points.push_back({x, y});
        return true;
    }
    bool swipe(int /*x1*/, int /*y1*/, int /*x2*/, int /*y2*/, int /*dur*/, int /*c*/, int /*p*/) override {
        return true;
    }
};

class LambdaFrameSource final : public petit::IFrameSource {
public:
    std::function<petit::Result<petit::Image>()> fn;
    explicit LambdaFrameSource(std::function<petit::Result<petit::Image>()> f) : fn(std::move(f)) {}
    petit::Result<petit::Image> capture() override { return fn(); }
};

class LambdaOcrProvider final : public petit::IOcrProvider {
public:
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    explicit LambdaOcrProvider(
        std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> f)
        : fn(std::move(f)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn ? fn(frame, roi) : std::vector<petit::OcrHit>{};
    }
};

class TagHudProbe final : public petit::IHudProbe {
public:
    // 约定：测试合成帧左上角像素 (0,0) 的 R 通道 == 1 表示空闲 HUD，== 0 表示抛竿/收竿中。
    bool is_idle_hud(const petit::ImageView& frame, const petit::CoordMapper& /*mapper*/) override {
        return !frame.empty() && frame.ptr(0, 0)[2] == 1;
    }
    bool is_rod_equipped(const petit::ImageView& /*frame*/, const petit::CoordMapper& /*mapper*/) override {
        return true;
    }
};

petit::Image make_bite_tpl() {
    petit::Image tpl(21, 22, 3);
    tpl.fill_bgr(25, 35, 50);
    for (int y = 2; y < 20; ++y) {
        for (int x = 2; x < 19; ++x) {
            const int d2 = (x - 10) * (x - 10) + (y - 11) * (y - 11);
            if (d2 <= 64 && d2 >= 16) tpl.set_bgr(x, y, 25, 200, 252);
        }
    }
    tpl.fill_rect_bgr({8, 3, 5, 9}, 80, 230, 255);
    return tpl;
}

petit::Image make_tagged_sea(bool idle_hud) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(165, 130, 60);
    img.set_bgr(0, 0, 0, 0, idle_hud ? 1 : 0);
    return img;
}

void stamp_zero_hunger(petit::Image& img, const petit::CoordMapper& mapper) {
    const auto hroi = mapper.roi("hunger_zero");
    for (int y = 2; y < 18; ++y) {
        for (int x = 1; x < 13; ++x) {
            if (x < 3 || x >= 11 || y < 4 || y >= 16) {
                img.set_bgr(hroi.x + 10 + x, hroi.y + 6 + y, 20, 140, 245);
            }
        }
    }
}

void draw_red_line(petit::Image& img) {
    for (int i = 0; i <= 180; ++i) {
        const int x = 480 + i;
        const int y = 240 + i / 2;
        for (int dy = -1; dy <= 1; ++dy) {
            img.set_bgr(x, y + dy, 20, 20, 240);
        }
    }
}

} // namespace

PETIT_TEST(ExtractCatchNameAndSummary) {
    // 括号优先。
    auto n1 = petit::extract_catch_name({"恭喜首次钓到了「星光鲤」新纪录！"});
    EXPECT_TRUE(n1.has_value());
    EXPECT_EQ(*n1, std::string("星光鲤"));

    // 前缀 + 尾部数量剥离。
    auto n2 = petit::extract_catch_name({"恭喜钓到了 金枪鱼 x2"});
    EXPECT_TRUE(n2.has_value());
    EXPECT_EQ(*n2, std::string("金枪鱼"));

    auto n3 = petit::extract_catch_name({"+1 虹鳟鱼"});
    EXPECT_TRUE(n3.has_value());
    EXPECT_EQ(*n3, std::string("虹鳟鱼"));

    auto n4 = petit::extract_catch_name({"获得 蓝鳍金枪鱼 1条"});
    EXPECT_TRUE(n4.has_value());
    EXPECT_EQ(*n4, std::string("蓝鳍金枪鱼"));

    // dialogue_only 拒绝无前缀普通旁白。
    EXPECT_FALSE(petit::extract_catch_name({"小鲤鱼"}, /*dialogue_only=*/true).has_value());
    EXPECT_TRUE(petit::extract_catch_name({"小鲤鱼"}, /*dialogue_only=*/false).has_value());

    // 忽略词与纯英文/超长过滤。
    EXPECT_FALSE(petit::extract_catch_name({"点击继续"}).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"新纪录"}).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"GoldenFish"}).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"获得 一二三四五六七八九十一"}).has_value());

    std::map<std::string, int> counts{{"金枪鱼", 3}, {"星光鲤", 1}};
    const std::string summary = petit::format_harvest_summary(counts, 5);
    EXPECT_EQ(summary, std::string("金枪鱼 ×3、星光鲤 ×1（未识别名称 ×1）"));
}

PETIT_TEST(FixedFishingFullFlowWithRedlineReleaseInvariant) {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    ScriptedTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    const auto tpl = make_bite_tpl();
    EXPECT_TRUE(bite.set_template(tpl, 1.0));
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    TagHudProbe hud;

    enum class Phase { Idle, Casting, Waiting, Bite, ReelingLift, ReelingRed, ReelingClear, CaughtIdle };
    Phase phase = Phase::Idle;
    double reel_start = 0.0;
    int red_captures = 0;
    bool red_capture_held_violation = false;
    int clear_frames = 0;

    LambdaFrameSource frames([&]() -> petit::Result<petit::Image> {
        if (phase == Phase::Idle) {
            if (backend.downs > 0) {
                phase = Phase::Casting;
                return petit::Result<petit::Image>::success(make_tagged_sea(false));
            }
            return petit::Result<petit::Image>::success(make_tagged_sea(true));
        }
        if (phase == Phase::Casting) {
            phase = Phase::Waiting;
            return petit::Result<petit::Image>::success(make_tagged_sea(false));
        }
        if (phase == Phase::Waiting) {
            phase = Phase::Bite;
            auto img = make_tagged_sea(false);
            for (int y = 0; y < tpl.height(); ++y) {
                for (int x = 0; x < tpl.width(); ++x) {
                    const auto* p = tpl.ptr(x, y);
                    img.set_bgr(600 + x, 300 + y, p[0], p[1], p[2]);
                }
            }
            return petit::Result<petit::Image>::success(std::move(img));
        }
        if (phase == Phase::Bite) {
            reel_start = clock.now_s();
            phase = Phase::ReelingLift;
            return petit::Result<petit::Image>::success(make_tagged_sea(false));
        }
        if (phase == Phase::ReelingLift) {
            if (clock.now_s() - reel_start >= 1.15) {
                phase = Phase::ReelingRed;
                auto img = make_tagged_sea(false);
                draw_red_line(img);
                return petit::Result<petit::Image>::success(std::move(img));
            }
            return petit::Result<petit::Image>::success(make_tagged_sea(false));
        }
        if (phase == Phase::ReelingRed) {
            ++red_captures;
            // 不变量：进入红线控线态后的每一次抓帧都必须保持松键！
            if (backend.pressed[0]) {
                red_capture_held_violation = true;
            }
            if (red_captures >= 5) {
                phase = Phase::ReelingClear;
                return petit::Result<petit::Image>::success(make_tagged_sea(false));
            }
            auto img = make_tagged_sea(false);
            draw_red_line(img);
            return petit::Result<petit::Image>::success(std::move(img));
        }
        if (phase == Phase::ReelingClear) {
            if (++clear_frames >= 2) {
                phase = Phase::CaughtIdle;
            }
            return petit::Result<petit::Image>::success(make_tagged_sea(false));
        }
        return petit::Result<petit::Image>::success(make_tagged_sea(true));
    });

    LambdaOcrProvider ocr([&](const petit::ImageView& /*f*/, const petit::Rect& roi) {
        std::vector<petit::OcrHit> hits;
        if (roi == mapper.roi("catch_toast") && phase == Phase::CaughtIdle) {
            hits.push_back({"获得 金枪鱼 x1", roi, 0.99});
        }
        return hits;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;

    auto cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":1,"cast_hold_ms":350,"bite_timeout_s":18,"reel_timeout_s":45,"auto_aim":false,"auto_eat":true,"ocr_catch_name":true,"gentle_redline":true})");
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.reason, petit::FishingStopReason::CompletedMaxCasts);
    EXPECT_EQ(res.casts_attempted, 1);
    EXPECT_EQ(res.total_catches, 1);
    EXPECT_TRUE(res.red_events >= 1);
    // 红线语义对齐电脑端「一收一顿」：无红线常按，见红线首拍松开 60ms 后循环 155ms 点按 + 45ms 松线（抓帧边界仍保持松键）。
    EXPECT_TRUE(res.pulse_taps >= 1);
    EXPECT_FALSE(red_capture_held_violation);
    EXPECT_FALSE(backend.pressed[0]);
    EXPECT_EQ(res.harvest_counts.at("金枪鱼"), 1);
}

PETIT_TEST(FixedFishingEatCircuitBreakerAndOvereatCancel) {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    ScriptedTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(make_bite_tpl(), 1.0));
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    TagHudProbe hud;

    // 1. 持续零饥饿不恢复 -> 达到 MAX_EAT_ATTEMPTS=2 后必须熔断！
    LambdaFrameSource always_hungry([&]() {
        auto img = make_tagged_sea(true);
        stamp_zero_hunger(img, mapper);
        return petit::Result<petit::Image>::success(std::move(img));
    });
    LambdaOcrProvider empty_ocr(nullptr);

    petit::TaskContext ctx{};
    ctx.frames = &always_hungry;
    ctx.touch = &guard;
    ctx.ocr = &empty_ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;

    petit::FixedFishingConfig cfg{};
    cfg.max_casts = 5;
    const auto res = petit::run_fixed_fishing(ctx, cfg);
    EXPECT_EQ(res.reason, petit::FishingStopReason::EatCircuitBroken);
    EXPECT_EQ(res.eat_attempts, petit::kMaxEatAttempts);
    EXPECT_EQ(backend.clicks, petit::kMaxEatAttempts);

    // 2. 过饱确认弹窗：点击吃食后弹出"还不是很饿"与"取消"，自动点取消且复核弹窗消失，不连按二次吃食。
    backend.clicks = 0;
    backend.clicked_points.clear();
    int eat_polls = 0;
    LambdaOcrProvider overeat_ocr([&](const petit::ImageView& /*f*/, const petit::Rect& roi) {
        std::vector<petit::OcrHit> hits;
        const bool cancel_clicked = std::any_of(
            backend.clicked_points.begin(), backend.clicked_points.end(),
            [](const petit::Point& pt) { return std::abs(pt.x - 906) <= 20 && std::abs(pt.y - 433) <= 20; });
        if (eat_polls > 0 && !cancel_clicked && roi == mapper.roi("overeat_choice")) {
            hits.push_back({"继续食用", {862, 354, 125, 46}, 0.98});
            hits.push_back({"取消", {862, 410, 88, 47}, 0.99});
        }
        return hits;
    });
    LambdaFrameSource overeat_frames([&]() {
        if (backend.clicks > 0) ++eat_polls;
        auto img = make_tagged_sea(true);
        stamp_zero_hunger(img, mapper);
        return petit::Result<petit::Image>::success(std::move(img));
    });
    ctx.frames = &overeat_frames;
    ctx.ocr = &overeat_ocr;

    const auto eat_res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
    EXPECT_EQ(eat_res.outcome, petit::EatOutcome::OvereatDismissed);
    EXPECT_TRUE(eat_res.overeat_cancelled);
    EXPECT_EQ(eat_res.attempts, 1);
    EXPECT_EQ(backend.clicks, 2); // 1 次吃食 + 1 次点击"取消"
    EXPECT_EQ(backend.clicked_points[1], (petit::Point{906, 433}));
}

PETIT_TEST(FixedFishingBagFullAndRejectSpot) {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    ScriptedTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(make_bite_tpl(), 1.0));
    TagHudProbe hud;
    LambdaFrameSource idle_frames([&]() { return petit::Result<petit::Image>::success(make_tagged_sea(true)); });

    petit::TaskContext ctx{};
    ctx.frames = &idle_frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;

    // 背包已满。
    LambdaOcrProvider bag_ocr([&](const petit::ImageView&, const petit::Rect&) {
        return std::vector<petit::OcrHit>{{"背包空间不足", {400, 180, 200, 40}, 0.98}};
    });
    ctx.ocr = &bag_ocr;
    EXPECT_EQ(petit::run_fixed_fishing(ctx, petit::FixedFishingConfig{}).reason,
              petit::FishingStopReason::BagFullOrToolBroken);

    // 抛竿被拒。
    LambdaOcrProvider reject_ocr([&](const petit::ImageView&, const petit::Rect&) {
        if (backend.downs > 0) {
            return std::vector<petit::OcrHit>{{"离水面近一点再试", {400, 180, 200, 40}, 0.98}};
        }
        return std::vector<petit::OcrHit>{};
    });
    ctx.ocr = &reject_ocr;
    EXPECT_EQ(petit::run_fixed_fishing(ctx, petit::FixedFishingConfig{}).reason,
              petit::FishingStopReason::RejectCastSpot);
}

PETIT_TEST(AutoDialogueAdvancesWaitsDotsAndPausesOnChoice) {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    ScriptedTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::DialogueDetector dd;

    int step = 0;
    LambdaFrameSource frames([&]() {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(90, 110, 90);
        img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
        img.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);
        if (step == 1) {
            // 三点等待波浪：不点击。
            img.fill_rect_bgr({614, 670, 10, 10}, 120, 130, 140);
            img.fill_rect_bgr({636, 670, 10, 10}, 120, 130, 140);
            img.fill_rect_bgr({658, 670, 10, 10}, 120, 130, 140);
        } else if (step >= 2) {
            // 选项胶囊：暂停。
            img.fill_rect_bgr({880, 280, 140, 44}, 42, 46, 53);
            img.fill_rect_bgr({900, 294, 60, 12}, 235, 235, 235);
        }
        ++step;
        return petit::Result<petit::Image>::success(std::move(img));
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.dialogue = &dd;

    const auto cfg = petit::AutoDialogueConfig::from_json(R"({"pause_on_choice":true,"tap_while_typing":true})");
    const auto res = petit::run_auto_dialogue(ctx, cfg);
    EXPECT_EQ(res.reason, petit::DialogueStopReason::PausedOnChoice);
    EXPECT_EQ(res.taps, 1);
    EXPECT_EQ(res.waiting_dots_polls, 1);
}

PETIT_TEST(TaskRecoveryAccidentalDialogueRescueBroadcastAndLockTopDownPitch) {
    struct CamTrackTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> clicks;
        std::vector<double> cam_dy_drags;
        int c0_ups = 0;
        bool cam_down = false;
        int cam_y0 = 0;
        int cam_y1 = 0;

        bool touch_down(int c, int /*x*/, int y, int) override {
            if (c == 1) {
                cam_down = true;
                cam_y0 = cam_y1 = y;
            }
            return true;
        }
        bool touch_move(int c, int /*x*/, int y, int) override {
            if (c == 1 && cam_down) cam_y1 = y;
            return true;
        }
        bool touch_up(int c) override {
            if (c == 0) ++c0_ups;
            if (c == 1 && cam_down) {
                cam_dy_drags.push_back(static_cast<double>(cam_y1 - cam_y0));
                cam_down = false;
            }
            return true;
        }
        bool click(int x, int y, int, int) override {
            clicks.push_back({x, y});
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dd;

    auto make_world = []() {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(70, 130, 82);
        return img;
    };
    auto make_cream_with_two_pills = [&]() {
        petit::Image img = make_world();
        img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
        img.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);
        // 上下两个炭黑选项胶囊。
        img.fill_rect_bgr({700, 310, 220, 44}, 42, 46, 53);
        img.fill_rect_bgr({730, 326, 90, 12}, 235, 235, 235);
        img.fill_rect_bgr({700, 380, 220, 44}, 42, 46, 53);
        img.fill_rect_bgr({730, 396, 90, 12}, 235, 235, 235);
        return img;
    };

    // 1. 正常大世界帧：零触控、零 OCR 极速返回 {was_blocked=false, recovered=true}。
    {
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        LambdaFrameSource frames([&]() { return petit::Result<petit::Image>::success(make_world()); });
        int ocr_calls = 0;
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, true);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(r.actions_taken, 0);
        EXPECT_EQ(ocr_calls, 0); // 热路径像素预门控：正常 3D 主世界 0 次 OCR！
        EXPECT_TRUE(tb.clicks.empty());
        EXPECT_TRUE(tb.cam_dy_drags.empty());
    }

    // 2. 奶油气泡 + 2 个无退出词纯剧情回复分支 -> 点最底部安全胶囊 -> 退出后自动按 +dy 压俯视！
    {
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        EXPECT_TRUE(stick.walk_forward(1.0)); // 模拟移动中误触 NPC

        int stage = 0; // 0=剧情双分支, 1=结尾纯气泡, 2..=大世界恢复
        LambdaFrameSource frames([&]() {
            if (stage == 0 && tb.clicks.size() >= 1) stage = 1;
            else if (stage == 1 && tb.clicks.size() >= 2) stage = 2;
            if (stage == 0) return petit::Result<petit::Image>::success(make_cream_with_two_pills());
            if (stage == 1) {
                petit::Image img = make_world();
                img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
                img.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);
                return petit::Result<petit::Image>::success(std::move(img));
            }
            return petit::Result<petit::Image>::success(make_world());
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (stage == 0 && roi == mapper.roi("dialogue_choice")) {
                return {
                    {"举手之劳，交给我吧！", {700, 310, 220, 44}, 0.99},
                    {"有点难度，我姑且一试！", {700, 380, 220, 44}, 0.99},
                };
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, /*relock_pitch_after=*/true);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_TRUE(r.relocked_pitch);
        EXPECT_FALSE(stick.is_moving());
        EXPECT_TRUE(tb.clicks.size() >= std::size_t{2});
        // 第 1 次点击必须落在最底部安全选项「有点难度，我姑且一试！」(y=402)。
        EXPECT_EQ(tb.clicks[0].y, 402);
        // 第 2 次点击推进纯气泡落在安全底部居中 dialogue_continue (640, 620)，避开 cast_button。
        EXPECT_EQ(tb.clicks[1], (petit::Point{640, 620}));
        // 退出后自动调用 lock_top_down_pitch：至少 5 段 +dy 压俯视！
        EXPECT_EQ(tb.cam_dy_drags.size(), std::size_t{5});
        for (double dy : tb.cam_dy_drags) {
            EXPECT_TRUE(dy >= 115.0);
        }
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. 「呼叫救援 / 取消」弹窗 -> 绝不点呼叫救援，必点「取消」！
    {
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        LambdaFrameSource frames([&]() {
            if (!tb.clicks.empty()) return petit::Result<petit::Image>::success(make_world());
            return petit::Result<petit::Image>::success(make_cream_with_two_pills());
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.clicks.empty() && roi == mapper.roi("dialogue_choice")) {
                // 故意把「取消」放在上面、「呼叫救援」放在下面，验证显式取消优先于底部策略！
                return {
                    {"取消", {700, 310, 220, 44}, 0.99},
                    {"呼叫救援", {700, 380, 220, 44}, 0.99},
                };
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0].y, 332); // 严格命中「取消」而非下方「呼叫救援」
    }

    // 4. 底部暗色星光播报框 -> 点击安全底部居中点 (640, 620) 推进清除。
    {
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        LambdaFrameSource frames([&]() {
            petit::Image img = make_world();
            if (tb.clicks.empty()) {
                img.fill_rect_bgr({220, 535, 840, 130}, 32, 36, 42);
                img.fill_rect_bgr({280, 568, 320, 18}, 238, 240, 244);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, true);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{640, 620}));
        EXPECT_EQ(tb.cam_dy_drags.size(), std::size_t{5});
    }

    // 5. lock_top_down_pitch 显式验证 +dy 极性与段数。
    {
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        EXPECT_TRUE(petit::lock_top_down_pitch(ctx, stick, 5));
        EXPECT_EQ(tb.cam_dy_drags.size(), std::size_t{5});
        for (double dy : tb.cam_dy_drags) {
            EXPECT_NEAR(dy, 120.0, 2.0);
        }
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 6. 纯视觉暗色播报框防误报熔断：静态误报画面点击 1 次发现无变化即熔断，绝不产生 12s 点击风暴！
    {
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        LambdaFrameSource frames([&]() {
            petit::Image img = make_world();
            img.fill_rect_bgr({220, 535, 840, 130}, 32, 36, 42);
            img.fill_rect_bgr({420, 568, 320, 18}, 238, 240, 244);
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 12.0, true);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_FALSE(r.recovered);
        EXPECT_EQ(r.actions_taken, 1);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{640, 620}));
        EXPECT_TRUE(tb.cam_dy_drags.empty()); // 熔断退出不乱压俯视角
    }

    // 7. is_idle_hud=true 且无 OCR 播报关键词佐证时，门控拦截纯视觉暗色框（0 点击、不阻塞）。
    {
        struct AlwaysIdleHud final : public petit::IHudProbe {
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        } idle_hud;
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        LambdaFrameSource frames([&]() {
            petit::Image img = make_world();
            img.fill_rect_bgr({220, 535, 840, 130}, 32, 36, 42);
            img.fill_rect_bgr({420, 568, 320, 18}, 238, 240, 244);
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.hud_probe = &idle_hud;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, true);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(r.actions_taken, 0);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 8. VirtualJoystick::push 中途 touch_move 失败 -> 立即 release_move()，严禁触点 0 泄漏按住！
    {
        struct FailOnMoveTouch final : public petit::ITouchBackend {
            int fail_on_move_idx = 1;
            int moves = 0;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return (++moves != fail_on_move_idx); }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };
        // 8a. 首次推杆第 1 次 mid move 失败。
        {
            FakeClock clock;
            FailOnMoveTouch tb;
            tb.fail_on_move_idx = 1;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::VirtualJoystick stick(guard, mapper, clock);
            EXPECT_FALSE(stick.push(-petit::VirtualJoystick::kPi * 0.5, 1.0));
            EXPECT_FALSE(stick.is_moving());
            EXPECT_EQ(guard.active_count(), 0);
        }
        // 8b. 按住转向弧线过渡第 4 次 move 失败。
        {
            FakeClock clock;
            FailOnMoveTouch tb;
            tb.fail_on_move_idx = 4;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::VirtualJoystick stick(guard, mapper, clock);
            EXPECT_TRUE(stick.push(-petit::VirtualJoystick::kPi * 0.5, 1.0)); // 消耗 2 次 move
            EXPECT_TRUE(guard.is_pressed(0));
            EXPECT_FALSE(stick.push(-petit::VirtualJoystick::kPi * 0.25, 1.0)); // 弧线第 2 步失败
            EXPECT_FALSE(stick.is_moving());
            EXPECT_EQ(guard.active_count(), 0);
        }
    }

    // 9. 误停留/残留手机应用菜单页面 -> 自动点击左上外侧关闭钮 (83, 71) 恢复主世界（并验证最多 2 次上限）。
    {
        // 9a. 首次点击 (83, 71) 后退回主世界 -> 成功恢复并重锁俯视角。
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        EXPECT_TRUE(stick.walk_forward(1.0));

        bool phone_open = true;
        LambdaFrameSource frames([&]() {
            if (!tb.clicks.empty() && tb.clicks.back() == (petit::Point{83, 71})) {
                phone_open = false;
            }
            petit::Image img = make_world();
            if (phone_open) {
                // 模拟手机页面左侧米白卡片（同时验证手机菜单优先于 has_modal 处理，不被误点 modal_cancel）。
                img.fill_rect_bgr({90, 120, 520, 480}, 235, 240, 245);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"奇物商城", {280, 180, 90, 40}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, /*relock_pitch_after=*/true);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_TRUE(r.relocked_pitch);
        EXPECT_FALSE(phone_open);
        EXPECT_FALSE(stick.is_moving());
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{83, 71}));
        EXPECT_EQ(tb.cam_dy_drags.size(), std::size_t{5});
        EXPECT_EQ(guard.active_count(), 0);
    }
    {
        // 9b. 若点击 (83, 71) 2 次仍未关闭手机菜单 -> 触发 2 次上限安全停止，不无限点击。
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        LambdaFrameSource frames([&]() {
            petit::Image img = make_world();
            img.fill_rect_bgr({126, 135, 455, 440}, 235, 240, 245); // 左侧米白手机面板底色
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"奇物商城", {280, 180, 96, 40}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, true);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_FALSE(r.recovered);
        EXPECT_EQ(r.actions_taken, 2);
        EXPECT_EQ(tb.clicks.size(), std::size_t{2});
        EXPECT_EQ(tb.clicks[0], (petit::Point{83, 71}));
        EXPECT_EQ(tb.clicks[1], (petit::Point{83, 71}));
        EXPECT_TRUE(tb.cam_dy_drags.empty());
    }
    {
        // 9c. 仅左上外侧黑色圆底白 × 关闭钮 (83, 71) 特征（无左侧亮卡片）同样通过预门控并精准点击 (83, 71) 恢复。
        FakeClock clock;
        CamTrackTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        bool phone_open = true;
        LambdaFrameSource frames([&]() {
            if (!tb.clicks.empty() && tb.clicks.back() == (petit::Point{83, 71})) {
                phone_open = false;
            }
            petit::Image img = make_world();
            if (phone_open) {
                for (int y = 53; y < 89; ++y) {
                    for (int x = 65; x < 101; ++x) {
                        const int dx = x - 83;
                        const int dy = y - 71;
                        if (dx * dx + dy * dy <= 16 * 16) {
                            img.set_bgr(x, y, 28, 30, 34);
                        }
                    }
                }
                // 中心亮白 × 笔画。
                for (int d = -6; d <= 6; ++d) {
                    for (int t = -1; t <= 1; ++t) {
                        img.set_bgr(83 + d + t, 71 + d, 244, 245, 248);
                        img.set_bgr(83 + d + t, 71 - d, 244, 245, 248);
                    }
                }
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phone_open && roi == mapper.roi("phone_apps")) {
                return {{"星海唤舟", {180, 180, 90, 40}, 0.99}, {"奇物商城", {290, 180, 96, 40}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_FALSE(phone_open);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{83, 71}));
    }

    // 10. 误开背包/右侧面板自愈（非主世界 HUD + 像素预门控 + OCR/find_close_x 精检 -> 点击右上关闭 × (1212, 54)）。
    {
        struct NotIdleHud final : public petit::IHudProbe {
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return false; }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return false; }
        } not_idle_hud;

        auto draw_top_right_close_x = [](petit::Image& img, int cx, int cy) {
            for (int y = cy - 18; y <= cy + 18; ++y) {
                for (int x = cx - 18; x <= cx + 18; ++x) {
                    const int dx = x - cx;
                    const int dy = y - cy;
                    if (dx * dx + dy * dy <= 16 * 16) {
                        img.set_bgr(x, y, 28, 30, 34);
                    }
                }
            }
            for (int d = -6; d <= 6; ++d) {
                for (int t = -1; t <= 1; ++t) {
                    img.set_bgr(cx + d + t, cy + d, 244, 245, 248);
                    img.set_bgr(cx + d + t, cy - d, 244, 245, 248);
                }
            }
        };

        // 10a. 右侧浅米白背包面板 + OCR 命中「背包 / 消耗品」-> 点击 (1212, 54) 退回主世界。
        {
            FakeClock clock;
            CamTrackTouch tb;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::VirtualJoystick stick(guard, mapper, clock);

            bool bag_open = true;
            LambdaFrameSource frames([&]() {
                if (!tb.clicks.empty() && tb.clicks.back() == (petit::Point{1212, 54})) {
                    bag_open = false;
                }
                petit::Image img = make_world();
                if (bag_open) {
                    img.fill_rect_bgr({700, 110, 520, 510}, 236, 240, 244);
                    draw_top_right_close_x(img, 1212, 54);
                }
                return petit::Result<petit::Image>::success(std::move(img));
            });
            LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (bag_open && roi.x >= 600 && roi.y <= 40) {
                    return {{"背包", {740, 42, 70, 30}, 0.99}, {"消耗品", {840, 42, 90, 30}, 0.99}};
                }
                return {};
            });

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.dialogue = &dd;
            ctx.hud_probe = &not_idle_hud;

            const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, true);
            EXPECT_TRUE(r.was_blocked);
            EXPECT_TRUE(r.recovered);
            EXPECT_FALSE(bag_open);
            EXPECT_EQ(tb.clicks.size(), std::size_t{1});
            EXPECT_EQ(tb.clicks[0], (petit::Point{1212, 54}));
            EXPECT_EQ(tb.cam_dy_drags.size(), std::size_t{5});
        }

        // 10b. 无 OCR 时仅凭右上圆底关闭 × + find_close_x 模板命中 -> 自动点击关闭 × 退回主世界。
        {
            FakeClock clock;
            CamTrackTouch tb;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::VirtualJoystick stick(guard, mapper, clock);

            petit::Image tpl_x(36, 36, 3);
            tpl_x.fill_bgr(70, 145, 85);
            draw_top_right_close_x(tpl_x, 18, 18);
            petit::VisionBundle vb;
            vb.claim.set_close_x(tpl_x);

            bool panel_open = true;
            LambdaFrameSource frames([&]() {
                if (!tb.clicks.empty() && std::abs(tb.clicks.back().x - 1212) <= 4 &&
                    std::abs(tb.clicks.back().y - 54) <= 4) {
                    panel_open = false;
                }
                petit::Image img = make_world();
                if (panel_open) {
                    draw_top_right_close_x(img, 1212, 54);
                }
                return petit::Result<petit::Image>::success(std::move(img));
            });

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.dialogue = &dd;
            ctx.vision = &vb;
            ctx.hud_probe = &not_idle_hud;

            const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, false);
            EXPECT_TRUE(r.was_blocked);
            EXPECT_TRUE(r.recovered);
            EXPECT_FALSE(panel_open);
            EXPECT_EQ(tb.clicks.size(), std::size_t{1});
            EXPECT_TRUE(std::abs(tb.clicks[0].x - 1212) <= 4);
            EXPECT_TRUE(std::abs(tb.clicks[0].y - 54) <= 4);
        }

        // 10c. 点击关闭 × 2 次仍未退出 -> 触发 2 次上限安全停止。
        {
            FakeClock clock;
            CamTrackTouch tb;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::VirtualJoystick stick(guard, mapper, clock);

            LambdaFrameSource frames([&]() {
                petit::Image img = make_world();
                img.fill_rect_bgr({700, 110, 520, 510}, 236, 240, 244);
                draw_top_right_close_x(img, 1212, 54);
                return petit::Result<petit::Image>::success(std::move(img));
            });
            LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi.x >= 600 && roi.y <= 40) {
                    return {{"背包", {740, 42, 70, 30}, 0.99}};
                }
                return {};
            });

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.dialogue = &dd;
            ctx.hud_probe = &not_idle_hud;

            const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, true);
            EXPECT_TRUE(r.was_blocked);
            EXPECT_FALSE(r.recovered);
            EXPECT_EQ(r.actions_taken, 2);
            EXPECT_EQ(tb.clicks.size(), std::size_t{2});
            EXPECT_EQ(tb.clicks[0], (petit::Point{1212, 54}));
            EXPECT_EQ(tb.clicks[1], (petit::Point{1212, 54}));
            EXPECT_TRUE(tb.cam_dy_drags.empty());
        }
    }
}
namespace {

// 真机「消耗品」背包面板帧（pm-p 实测几何）：右侧米白卡片面板 + 裸深棕色 × 关闭钮。
// 该 × 是笔画直接画在米白圆底上，与资源模板 ui/close_x.png（深色底板 + 白 ×）形态不同。
petit::Image make_consumable_bag_panel_frame() {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(70, 130, 82);                              // 主世界草地
    img.fill_rect_bgr({0, 455, 800, 265}, 112, 173, 211);   // 沙滩
    img.fill_rect_bgr({790, 14, 490, 646}, 203, 225, 229);  // 背包面板本体（实测 BGR）
    img.fill_rect_bgr({34, 600, 210, 46}, 52, 62, 74);      // 左下「便携餐食包」徽章
    // 右上角裸深棕 ×（真机 bbox 1204..1225 × 24..45，中心带一粒米白点）。
    const int cx = 1214;
    const int cy = 34;
    for (int d = -10; d <= 10; ++d) {
        for (int t = -3; t <= 3; ++t) {
            img.set_bgr(cx + d + t, cy + d, 50, 71, 90);
            img.set_bgr(cx + d + t, cy - d, 50, 71, 90);
        }
    }
    for (int dy = -3; dy <= 3; ++dy) {
        for (int dx = -3; dx <= 3; ++dx) {
            if (dx * dx + dy * dy <= 9) img.set_bgr(cx + dx, cy + dy, 217, 250, 255);
        }
    }
    return img;
}

// 正常 3D 主世界帧：草地 + 沙滩 + 右上角手机快捷图标（真机为橙色系，无深色 × 簇）。
petit::Image make_beach_world_frame() {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(70, 130, 82);
    img.fill_rect_bgr({0, 455, 1280, 265}, 112, 173, 211);
    img.fill_rect_bgr({30, 585, 200, 60}, 48, 60, 72);      // 左下摇杆底
    img.fill_rect_bgr({1148, 24, 40, 40}, 92, 196, 233);    // 「络米足迹」快捷图标
    img.fill_rect_bgr({1196, 24, 40, 40}, 92, 196, 233);    // 「背包」快捷图标
    img.fill_rect_bgr({1096, 520, 120, 120}, 214, 232, 236); // 右下动作钮底盘
    return img;
}

} // namespace

// 回归：真机「消耗品」背包面板必须被判为需要自愈，且在 3s 内点掉（点的是面板右上真实 × 位置），
// 全程 0 OCR 0 模板匹配；同时正常沙滩帧与「HUD 深色小图标」世界帧都不得误判。
PETIT_TEST(TaskRecoveryConsumableBagPanelPixelRescue) {
    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dd;

    // 1. 背包面板帧（无 OCR、无视觉模板）-> 像素直判自愈，点击落在 (1214, 34) 附近。
    {
        FakeClock clock;
        ScriptedTouchBackend tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        int ocr_on_panel = 0;
        bool panel_open = true;
        LambdaFrameSource frames([&]() {
            if (panel_open && !tb.clicked_points.empty()) {
                const auto& pt = tb.clicked_points.back();
                if (std::abs(pt.x - 1214) <= 6 && std::abs(pt.y - 34) <= 6) panel_open = false;
            }
            return petit::Result<petit::Image>::success(panel_open ? make_consumable_bag_panel_frame()
                                                                   : make_beach_world_frame());
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (panel_open) ++ocr_on_panel;
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 10.0, false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_TRUE(panel_open == false);
        EXPECT_TRUE(clock.t <= 3.0);       // 3s 内必须关掉
        EXPECT_EQ(ocr_on_panel, 0);        // 面板帧靠像素直判，不依赖 OCR
        EXPECT_EQ(tb.clicked_points.size(), std::size_t{1});
        EXPECT_TRUE(std::abs(tb.clicked_points[0].x - 1214) <= 2);
        EXPECT_TRUE(std::abs(tb.clicked_points[0].y - 34) <= 2);
    }

    // 2. 正常沙滩帧 -> 不阻塞、零点击、零 OCR（热路径 0 模板匹配、0 OCR 约束）。
    {
        FakeClock clock;
        ScriptedTouchBackend tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        int ocr_calls = 0;
        LambdaFrameSource frames([&]() {
            return petit::Result<petit::Image>::success(make_beach_world_frame());
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, false);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(r.actions_taken, 0);
        EXPECT_EQ(ocr_calls, 0);
        EXPECT_TRUE(tb.clicked_points.empty());
    }

    // 3. 世界帧右上角存在深色小图标（模拟 HUD 深色轮廓）-> 无米白面板时绝不当成背包面板点掉。
    {
        FakeClock clock;
        ScriptedTouchBackend tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        int ocr_calls = 0;
        LambdaFrameSource frames([&]() {
            petit::Image img = make_beach_world_frame();
            img.fill_rect_bgr({1204, 24, 21, 21}, 50, 71, 90);  // 小而方的深色块
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, false);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(ocr_calls, 0);
        EXPECT_TRUE(tb.clicked_points.empty());
    }
}

PETIT_TEST(OrdinaryYellowRippleRapidClickVsSpoolHoldReelMode) {
    petit::CoordMapper mapper(1280, 720);
    petit::IlluminantCache illum(1.0);
    petit::FixedFishingConfig cfg{};
    cfg.reel_timeout_s = 12.0;
    cfg.ocr_catch_name = false;
    cfg.gentle_redline = true;

    // 1. 普通鱼：右下按钮周围持续出现亮黄波动环 (BGR=(60,210,245), H≈25) 且无白色圆渔轮 -> 必须高频连续点击而非死按！
    {
        FakeClock clock;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        TagHudProbe hud;
        int frame_idx = 0;
        LambdaFrameSource frames([&]() {
            ++frame_idx;
            if (frame_idx >= 8 && clock.now_s() >= 0.90) {
                return petit::Result<petit::Image>::success(make_tagged_sea(true));
            }
            auto img = make_tagged_sea(false);
            // 在 cast_button (1136,546) 外围绘制黄色波动环
            for (int y = 470; y <= 615; ++y) {
                for (int x = 1060; x <= 1210; ++x) {
                    const int dx = x - 1136;
                    const int dy = y - 546;
                    const int d2 = dx * dx + dy * dy;
                    if (d2 >= 56 * 56 && d2 <= 74 * 74) {
                        img.set_bgr(x, y, 60, 210, 245);
                    }
                }
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto rr = petit::run_reel_loop(ctx, cfg, illum);
        EXPECT_EQ(rr.outcome, petit::ReelOutcome::Caught);
        EXPECT_TRUE(rr.pulse_taps >= 5);
        EXPECT_EQ(rr.red_events, 0);
        EXPECT_FALSE(backend.pressed[0]);
    }

    // 2. 需要拉线的鱼：右下按钮切换为白色圆形渔轮图标且无黄色波动 + 夕阳粉沙滩背景 (H=162,S=73,V=209) 白线 -> 必须常按拉线、0 假红线！
    {
        FakeClock clock;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        TagHudProbe hud;
        int frame_idx = 0;
        LambdaFrameSource frames([&]() {
            ++frame_idx;
            if (frame_idx >= 12 && clock.now_s() >= 1.60) {
                return petit::Result<petit::Image>::success(make_tagged_sea(true));
            }
            auto img = make_tagged_sea(false);
            // 夕阳粉红沙滩斜带 (BGR=(160,147,206) -> H≈163, S≈73, V=206) + 白色鱼线，绝不能误触发红线松手！
            img.fill_rect_bgr({700, 180, 420, 220}, 160, 147, 206);
            for (int i = 0; i < 200; ++i) {
                img.set_bgr(460 + i * 2, 320 - i / 2, 238, 242, 244);
            }
            // 白色圆形渔轮图标 (r<=24 around (1136,546))
            for (int dy = -24; dy <= 24; ++dy) {
                for (int dx = -24; dx <= 24; ++dx) {
                    if (dx * dx + dy * dy <= 24 * 24) {
                        img.set_bgr(1136 + dx, 546 + dy, 230, 232, 235);
                    }
                }
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto rr = petit::run_reel_loop(ctx, cfg, illum);
        EXPECT_EQ(rr.outcome, petit::ReelOutcome::Caught);
        EXPECT_EQ(rr.red_events, 0);
        EXPECT_EQ(rr.pulse_taps, 0);
        EXPECT_FALSE(backend.pressed[0]);
    }
}

PETIT_TEST(AutoEatReleasesLingeringContactsAndHandlesClickFailure) {
    struct EatTraceTouch final : public petit::ITouchBackend {
        FakeClock* clock = nullptr;
        bool pressed[5] = {false, false, false, false, false};
        int click_calls = 0;
        int fail_first_n_clicks = 0;
        bool fail_all_clicks = false;
        double last_up_time = -1.0;
        double first_click_time = -1.0;
        bool any_contact_held_at_click = false;
        std::vector<petit::Point> clicked_points;

        bool touch_down(int contact, int /*x*/, int /*y*/, int /*pressure*/) override {
            if (contact >= 0 && contact < 5) pressed[contact] = true;
            return true;
        }
        bool touch_move(int /*contact*/, int /*x*/, int /*y*/, int /*pressure*/) override { return true; }
        bool touch_up(int contact) override {
            if (contact >= 0 && contact < 5) pressed[contact] = false;
            if (clock) last_up_time = clock->now_s();
            return true;
        }
        bool click(int x, int y, int /*contact*/, int /*pressure*/) override {
            ++click_calls;
            clicked_points.push_back({x, y});
            if (first_click_time < 0.0 && clock) first_click_time = clock->now_s();
            for (bool p : pressed) {
                if (p) any_contact_held_at_click = true;
            }
            if (fail_all_clicks || click_calls <= fail_first_n_clicks) {
                return false;
            }
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;
    LambdaOcrProvider empty_ocr(nullptr);

    // 1. 点击前存在残留双指（contact 0 摇杆 + contact 1 视角）：必须先 release_all 并等待 >= 80ms 后再点 eat_button。
    {
        FakeClock clock;
        EatTraceTouch tb;
        tb.clock = &clock;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        EXPECT_TRUE(guard.down(0, 266, 523));
        EXPECT_TRUE(guard.down(1, 660, 290));
        EXPECT_EQ(guard.active_count(), 2);

        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            if (tb.click_calls == 0) {
                stamp_zero_hunger(img, mapper);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
        EXPECT_FALSE(tb.any_contact_held_at_click);
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_TRUE(tb.last_up_time >= 0.0);
        EXPECT_TRUE(tb.first_click_time - tb.last_up_time >= 0.079);
        EXPECT_EQ(tb.clicked_points.size(), std::size_t{1});
        EXPECT_EQ(tb.clicked_points[0], (petit::Point{1165, 257}));
    }

    // 2. 首次 click 返回 false：立即告警并短暂补点一次成功，绝不盲等 5.5s。
    {
        FakeClock clock;
        EatTraceTouch tb;
        tb.clock = &clock;
        tb.fail_first_n_clicks = 1;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        std::vector<std::string> logs;

        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            // 仅在第 2 次点击（补点成功）后恢复饥饿 "0"。
            if (tb.click_calls < 2) {
                stamp_zero_hunger(img, mapper);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
        EXPECT_EQ(tb.click_calls, 2);
        EXPECT_TRUE(clock.now_s() < 1.5);
        bool saw_warn = false;
        for (const auto& line : logs) {
            if (line.find("[warn]") != std::string::npos) saw_warn = true;
        }
        EXPECT_TRUE(saw_warn);
    }

    // 3. 所有点击均返回 false：快速跳过 5.5s 盲等并熔断，绝不假报 AteRestored。
    {
        FakeClock clock;
        EatTraceTouch tb;
        tb.clock = &clock;
        tb.fail_all_clicks = true;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));

        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            stamp_zero_hunger(img, mapper);
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
        EXPECT_EQ(res.outcome, petit::EatOutcome::CircuitBroken);
        EXPECT_EQ(res.attempts, petit::kMaxEatAttempts);
        EXPECT_EQ(tb.click_calls, petit::kMaxEatAttempts * 2);
        EXPECT_TRUE(clock.now_s() < 2.0);
    }
}

PETIT_TEST(AutoEatRejectsToastFadeOrForceAttemptFalseSuccessWithoutHudFeedback) {
    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;

    // 合成高对比度暗条「没有力气」吐司模板（深灰底 55 + 亮白字符 240，满足边距中位数<=115 与对比度>=65）。
    petit::Image toast_tpl(48, 22, 3);
    toast_tpl.fill_bgr(55, 55, 55);
    toast_tpl.fill_rect_bgr({8, 6, 6, 10}, 240, 240, 240);
    toast_tpl.fill_rect_bgr({20, 6, 8, 10}, 240, 240, 240);
    toast_tpl.fill_rect_bgr({34, 6, 6, 10}, 240, 240, 240);
    food.set_no_stamina_template(toast_tpl);

    auto stamp_toast = [&](petit::Image& img) {
        const auto strip = mapper.roi("low_stamina_strip");
        img.fill_rect_bgr(strip, 55, 55, 55);
        const auto troi = mapper.roi("low_stamina_toast");
        const int ox = troi.x + 120;
        const int oy = troi.y + 20;
        for (int y = 0; y < toast_tpl.height(); ++y) {
            for (int x = 0; x < toast_tpl.width(); ++x) {
                const auto* p = toast_tpl.ptr(x, y);
                img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
            }
        }
    };
    auto stamp_food_icon = [&](petit::Image& img, bool pressed_or_changed) {
        const auto slot = mapper.roi("food_slot");
        if (!pressed_or_changed) {
            img.fill_rect_bgr({slot.x + 16, slot.y + 16, 62, 62}, 70, 180, 230);
        } else {
            // 模拟点击进食后的按压变暗/进食动画 HUD 变化。
            img.fill_rect_bgr({slot.x + 16, slot.y + 16, 62, 62}, 30, 60, 80);
        }
    };
    LambdaOcrProvider empty_ocr(nullptr);

    // 1. 仅靠短时低体力吐司触发：点击后吐司自然消退，但食槽与体力数字纹丝不动 -> 绝不能误判 AteRestored！
    {
        FakeClock clock;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            stamp_food_icon(img, /*pressed_or_changed=*/false);
            if (backend.clicks == 0) {
                stamp_toast(img);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
        EXPECT_EQ(res.outcome, petit::EatOutcome::CircuitBroken);
        EXPECT_EQ(res.attempts, petit::kMaxEatAttempts);
    }

    // 2. 仅靠低体力吐司触发：点击后食槽内切圆出现真实按压/动画变化且吐司消退 -> 确认 AteRestored！
    {
        FakeClock clock;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            stamp_food_icon(img, /*pressed_or_changed=*/backend.clicks > 0);
            if (backend.clicks == 0) {
                stamp_toast(img);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
    }

    // 3. force_attempt=true（无 0 无吐司）：点击后食槽零变化 -> 熔断绝不伪造成功！
    {
        FakeClock clock;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            stamp_food_icon(img, /*pressed_or_changed=*/false);
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{}, /*force_attempt=*/true);
        EXPECT_EQ(res.outcome, petit::EatOutcome::CircuitBroken);
        EXPECT_EQ(res.attempts, petit::kMaxEatAttempts);
    }

    // 4. force_attempt=true：点击后食槽出现真实视觉变化 -> 确认 AteRestored！
    {
        FakeClock clock;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() {
            auto img = make_tagged_sea(true);
            stamp_food_icon(img, /*pressed_or_changed=*/backend.clicks > 0);
            return petit::Result<petit::Image>::success(std::move(img));
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{}, /*force_attempt=*/true);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
    }
}

PETIT_TEST(SafeEatGuardedReleasesActiveContactsBeforePreCheck) {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    ScriptedTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::FoodVision food;
    TagHudProbe hud;
    LambdaOcrProvider empty_ocr(nullptr);

    EXPECT_TRUE(guard.down(1, 660, 290));
    EXPECT_EQ(guard.active_count(), 1);
    bool contact_held_during_precheck = false;

    LambdaFrameSource frames([&]() {
        if (backend.pressed[1]) contact_held_during_precheck = true;
        auto img = make_tagged_sea(true);
        if (backend.clicks == 0) {
            stamp_zero_hunger(img, mapper);
        }
        return petit::Result<petit::Image>::success(std::move(img));
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &empty_ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.food = &food;
    ctx.hud_probe = &hud;

    const auto res = petit::run_safe_eat_guarded(ctx, petit::AutoEatConfig{}, false, 1.0, 0.10, nullptr);
    EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
    EXPECT_FALSE(contact_held_during_precheck);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(V034ClassicReelImmediateHoldOnBite) {
    // 1. FixedFishingConfig::from_json 默认解析为 V040Adaptive，并正确解析全部抛竿策略。
    EXPECT_EQ(petit::FixedFishingConfig::from_json("").cast_strategy, petit::CastStrategy::V040Adaptive);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"max_casts":5})").cast_strategy,
              petit::CastStrategy::V040Adaptive);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"cast_strategy":"v034_classic"})").cast_strategy,
              petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"cast_strategy":"mobile_refined"})").cast_strategy,
              petit::CastStrategy::MobileRefined);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"cast_strategy":"center_recheck"})").cast_strategy,
              petit::CastStrategy::CenterRecheck);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"cast_strategy":"flick_cast"})").cast_strategy,
              petit::CastStrategy::FlickCast);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"cast_strategy":"v040_adaptive"})").cast_strategy,
              petit::CastStrategy::V040Adaptive);
    EXPECT_EQ(petit::FixedFishingConfig::from_json(R"({"cast_strategy":"unknown"})").cast_strategy,
              petit::CastStrategy::V040Adaptive);

    // 2. 对比 V034Classic 与 MobileRefined 在 run_reel_loop 首帧的触控时序：
    //    - V034Classic：t=0 即刻 ensure_hold() 保持 contact 0 按下，首帧抓帧时 pressed[0]==true 且时间未插入 115ms 放指空窗；
    //    - MobileRefined：起手 60ms -> up -> 55ms（首帧抓帧时 pressed[0]==false 且 t>=0.115s）。
    petit::CoordMapper mapper(1280, 720);
    petit::IlluminantCache illum(1.0);

    auto run_probe = [&](petit::CastStrategy strategy,
                         bool& out_pressed_on_first_capture,
                         double& out_first_capture_dt_s,
                         int& out_ups_before_first_capture) {
        FakeClock clock;
        const double t0 = clock.now_s();
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        TagHudProbe hud;
        int frame_idx = 0;
        out_pressed_on_first_capture = false;
        out_first_capture_dt_s = -1.0;
        out_ups_before_first_capture = 0;

        LambdaFrameSource frames([&]() {
            ++frame_idx;
            if (frame_idx == 1) {
                out_pressed_on_first_capture = backend.pressed[0];
                out_first_capture_dt_s = clock.now_s() - t0;
                out_ups_before_first_capture = backend.ups;
            }
            if (clock.now_s() - t0 >= 0.90 && frame_idx >= 6) {
                return petit::Result<petit::Image>::success(make_tagged_sea(true));
            }
            return petit::Result<petit::Image>::success(make_tagged_sea(false));
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        petit::FixedFishingConfig cfg{};
        cfg.reel_timeout_s = 10.0;
        cfg.ocr_catch_name = false;
        cfg.gentle_redline = true;
        cfg.cast_strategy = strategy;

        const auto rr = petit::run_reel_loop(ctx, cfg, illum);
        EXPECT_EQ(rr.outcome, petit::ReelOutcome::Caught);
        EXPECT_EQ(guard.active_count(), 0);
    };

    bool v034_pressed = false;
    double v034_dt = -1.0;
    int v034_ups = -1;
    run_probe(petit::CastStrategy::V034Classic, v034_pressed, v034_dt, v034_ups);
    EXPECT_TRUE(v034_pressed);
    EXPECT_NEAR(v034_dt, 0.0, 1e-6);
    EXPECT_EQ(v034_ups, 0);

    bool mob_pressed = true;
    double mob_dt = -1.0;
    int mob_ups = -1;
    run_probe(petit::CastStrategy::MobileRefined, mob_pressed, mob_dt, mob_ups);
    EXPECT_FALSE(mob_pressed);
    EXPECT_NEAR(mob_dt, 0.115, 1e-6);
    EXPECT_EQ(mob_ups, 1);
}

PETIT_TEST(FishingTimeoutSplit20s60sAndPatrolS1HashInvariance) {
    // 1. 默认值对齐：等咬 20s [8, 40]，拉鱼 60s [15, 120]，抛竿策略默认 v040_adaptive。
    const petit::FixedFishingConfig f_def{};
    EXPECT_NEAR(f_def.bite_timeout_s, 20.0, 1e-9);
    EXPECT_NEAR(f_def.reel_timeout_s, 60.0, 1e-9);
    EXPECT_EQ(f_def.cast_strategy, petit::CastStrategy::V040Adaptive);

    const auto f_clamped = petit::FixedFishingConfig::from_json(R"({"bite_timeout_s":3,"reel_timeout_s":150})");
    EXPECT_NEAR(f_clamped.bite_timeout_s, 8.0, 1e-9);
    EXPECT_NEAR(f_clamped.reel_timeout_s, 120.0, 1e-9);

    const auto f_mid = petit::FixedFishingConfig::from_json(R"({"bite_timeout_s":25,"reel_timeout_s":90})");
    EXPECT_NEAR(f_mid.bite_timeout_s, 25.0, 1e-9);
    EXPECT_NEAR(f_mid.reel_timeout_s, 90.0, 1e-9);

    const petit::AutoReelConfig ar_def{};
    EXPECT_NEAR(ar_def.reel_timeout_s, 60.0, 1e-9);
    EXPECT_NEAR(petit::AutoReelConfig::from_json(R"({"reel_timeout_s":95})").reel_timeout_s, 95.0, 1e-9);
    EXPECT_NEAR(petit::AutoReelConfig::from_json(R"({"reel_timeout_s":200})").reel_timeout_s, 120.0, 1e-9);
    EXPECT_NEAR(petit::AutoReelConfig::from_json(R"({"reel_timeout_s":5})").reel_timeout_s, 15.0, 1e-9);

    const petit::PatrolFishingConfig p_def{};
    EXPECT_NEAR(p_def.bite_timeout_s, 20.0, 1e-9);
    EXPECT_NEAR(p_def.reel_timeout_s, 60.0, 1e-9);
    EXPECT_EQ(p_def.cast_strategy, petit::CastStrategy::V040Adaptive);

    const auto p_parsed = petit::PatrolFishingConfig::from_json(R"({"bite_timeout_s":28,"reel_timeout_s":105})");
    EXPECT_NEAR(p_parsed.bite_timeout_s, 28.0, 1e-9);
    EXPECT_NEAR(p_parsed.reel_timeout_s, 105.0, 1e-9);

    const auto p_clamped = petit::PatrolFishingConfig::from_json(R"({"bite_timeout_s":99,"reel_timeout_s":10})");
    EXPECT_NEAR(p_clamped.bite_timeout_s, 40.0, 1e-9);
    EXPECT_NEAR(p_clamped.reel_timeout_s, 15.0, 1e-9);

    // 2. S1 校验：解析 bite_timeout_s / reel_timeout_s 时保持 16 键 semantic_hash 零漂移，越界/错类型严格拒收。
    const auto base = petit::parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":false,"use_map":true,"use_onnx":true})", 165.0, "PetitCoastalFishing");
    const auto with_timeouts = petit::parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":false,"use_map":true,"use_onnx":true,"bite_timeout_s":25,"reel_timeout_s":95})",
        165.0, "PetitCoastalFishing");
    EXPECT_TRUE(base.ok);
    EXPECT_TRUE(with_timeouts.ok);
    EXPECT_NEAR(with_timeouts.config.bite_timeout_s, 25.0, 1e-9);
    EXPECT_NEAR(with_timeouts.config.reel_timeout_s, 95.0, 1e-9);
    EXPECT_EQ(with_timeouts.semantic_hash, base.semantic_hash);

    const auto bad_bite = petit::parse_and_validate_patrol_fishing_config(R"({"bite_timeout_s":41})");
    EXPECT_FALSE(bad_bite.ok);
    EXPECT_EQ(bad_bite.reject_code, std::string("CONFIG_OUT_OF_RANGE"));

    const auto bad_reel = petit::parse_and_validate_patrol_fishing_config(R"({"reel_timeout_s":121})");
    EXPECT_FALSE(bad_reel.ok);
    EXPECT_EQ(bad_reel.reject_code, std::string("CONFIG_OUT_OF_RANGE"));

    const auto bad_type = petit::parse_and_validate_patrol_fishing_config(R"({"reel_timeout_s":"60"})");
    EXPECT_FALSE(bad_type.ok);
    EXPECT_EQ(bad_type.reject_code, std::string("CONFIG_TYPE_MISMATCH"));
}

PETIT_TEST(StingrayAliasesRadiantStripToastWindowAndRedPulseDuty) {
    // 1. 全部 8 种魟鱼 × 8 类形近尾字（64 组）全部精确归一化，且不误改非魟鱼名。
    static constexpr const char* kStems[] = {
        "赤", "花尾燕", "豹纹", "鞭尾", "黑斑条尾", "蓝斑条尾", "多鳞沙粒", "满天星黑白",
    };
    static constexpr const char* kTails[] = {
        "红", "虹", "缸", "杠", "扛", "肛", "江", "工",
    };
    for (const char* stem : kStems) {
        const std::string expected = std::string(stem) + "魟";
        for (const char* tail : kTails) {
            const std::string noisy = std::string(stem) + tail;
            EXPECT_EQ(petit::normalize_fish_name(noisy), expected);
        }
    }
    EXPECT_EQ(petit::normalize_fish_name("红衫鱼"), std::string("红衫鱼"));
    EXPECT_EQ(petit::normalize_fish_name("红绿灯鱼"), std::string("红绿灯鱼"));
    EXPECT_EQ(petit::normalize_fish_name("玫瑰鿕"), std::string("玫瑰鿕"));

    // 2. extract_catch_name 跳过括号内纯【焕彩】标记，直接保留真实鱼名。
    EXPECT_EQ(petit::extract_catch_name({"【焕彩】花尾燕缸"}, /*dialogue_only=*/false).value_or(""),
              std::string("花尾燕魟"));
    EXPECT_EQ(petit::extract_catch_name({"钓到了【焕彩】花尾燕虹"}, /*dialogue_only=*/true).value_or(""),
              std::string("花尾燕魟"));
    EXPECT_FALSE(petit::extract_catch_name({"【焕彩】"}, /*dialogue_only=*/false).has_value());

    // 3. 长拉锯 25s 中前期 3 次高分暗礁浪花噪点必须被 6s 近窗淘汰，末段弹窗帧不被占死且能被读取。
    {
        petit::CoordMapper mapper(1280, 720);
        FakeClock clk;
        ScriptedTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        TagHudProbe hud;
        petit::IlluminantCache illum(1.0);

        const petit::Rect tr = mapper.roi("catch_toast");
        auto make_toast_img = [&](bool idle, bool draw_toast, std::uint8_t marker_b) {
            auto img = make_tagged_sea(idle);
            if (draw_toast) {
                img.fill_rect_bgr(tr, 20, 20, 20);
                img.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, std::max(24, tr.w / 2), std::max(10, tr.h / 4)},
                                  245, 245, 245);
                img.set_bgr(tr.x + 2, tr.y + 2, marker_b, 20, 20);
            }
            return img;
        };

        const double t0 = clk.now_s();
        LambdaFrameSource frames([&]() {
            const double dt = clk.now_s() - t0;
            // 前期 2s/5s/8s 出现 3 次极高分历史背景噪声（marker=111）
            if ((dt >= 2.0 && dt < 2.2) || (dt >= 5.0 && dt < 5.2) || (dt >= 8.0 && dt < 8.2)) {
                return petit::Result<petit::Image>::success(make_toast_img(false, true, 111));
            }
            // 末段 22.0..23.2s 弹出真鱼获浮条（marker=222），23.4s 回到空闲 HUD
            if (dt >= 22.0 && dt < 23.4) {
                return petit::Result<petit::Image>::success(make_toast_img(false, true, 222));
            }
            if (dt >= 23.4) {
                return petit::Result<petit::Image>::success(make_toast_img(true, false, 0));
            }
            return petit::Result<petit::Image>::success(make_toast_img(false, false, 0));
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        petit::FixedFishingConfig cfg{};
        cfg.reel_timeout_s = 60.0;
        cfg.ocr_catch_name = true;
        cfg.gentle_redline = false;
        const auto rr = petit::run_reel_loop(ctx, cfg, illum);
        EXPECT_EQ(rr.outcome, petit::ReelOutcome::Caught);
        EXPECT_FALSE(rr.catch_toast_frames.empty());
        bool saw_late_real_toast = false;
        bool saw_stale_noise = false;
        for (const auto& cf : rr.catch_toast_frames) {
            const int lx = tr.x + 2 - cf.origin.x;
            const int ly = tr.y + 2 - cf.origin.y;
            if (lx >= 0 && lx < cf.img.width() && ly >= 0 && ly < cf.img.height()) {
                const std::uint8_t b = cf.img.ptr(lx, ly)[0];
                if (b == 222) saw_late_real_toast = true;
                if (b == 111) saw_stale_noise = true;
            }
        }
        EXPECT_TRUE(saw_late_real_toast);
        EXPECT_FALSE(saw_stale_noise);
    }

    // 4. 红线 PulseTapNow 去除尾部多余 38.46ms 叠加休眠：模拟 15ms 真机截屏下 Accessibility 有效占空比恢复至 ~71%（原 ~58%），
    //    且抓帧全程保持松手、实际松手间隔严格 >= red_release_s 防断线下限。
    {
        petit::CoordMapper mapper(1280, 720);
        FakeClock clk;
        struct DutyTouchBackend final : public petit::ITouchBackend {
            FakeClock* clk = nullptr;
            bool held = false;
            double down_at = 0.0;
            double up_at = -1.0;
            double red_phase_start = -1.0;
            double red_pulse_hold_s = 0.0;
            double min_release_gap_s = 1e9;

            bool touch_down(int contact, int, int, int) override {
                if (contact == 0 && !held) {
                    held = true;
                    down_at = clk->now_s();
                    if (red_phase_start >= 0.0 && up_at >= red_phase_start) {
                        min_release_gap_s = std::min(min_release_gap_s, down_at - up_at);
                    }
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int contact) override {
                if (contact == 0 && held) {
                    held = false;
                    up_at = clk->now_s();
                    if (red_phase_start >= 0.0 && down_at >= red_phase_start) {
                        red_pulse_hold_s += (up_at - down_at);
                    }
                }
                return true;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb;
        tb.clk = &clk;
        const auto a11y_cap = petit::capability_for_backend(petit::BackendMode::Accessibility);
        petit::TouchGuard guard(tb, a11y_cap);
        TagHudProbe hud;
        petit::IlluminantCache illum(1.0);

        bool capture_held_violation = false;
        double red_phase_end = -1.0;
        const double t0 = clk.now_s();

        LambdaFrameSource frames([&]() {
            // 模拟 15ms 真机截屏耗时：旧逻辑 38.46ms + 15ms < 60ms 必撞二次空等整帧（占空比跌至 ~58%）。
            clk.sleep_s(0.015);
            const double dt = clk.now_s() - t0;
            if (dt >= 1.25 && dt < 3.60) {
                if (tb.red_phase_start < 0.0) {
                    tb.red_phase_start = clk.now_s();
                } else if (tb.held) {
                    capture_held_violation = true;
                }
                red_phase_end = clk.now_s();
                auto img = make_tagged_sea(false);
                draw_red_line(img);
                return petit::Result<petit::Image>::success(std::move(img));
            }
            if (dt >= 3.60) {
                return petit::Result<petit::Image>::success(make_tagged_sea(true));
            }
            return petit::Result<petit::Image>::success(make_tagged_sea(false));
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        petit::FixedFishingConfig cfg{};
        cfg.reel_timeout_s = 10.0;
        cfg.ocr_catch_name = false;
        cfg.gentle_redline = true;
        const auto rr = petit::run_reel_loop(ctx, cfg, illum);
        EXPECT_EQ(rr.outcome, petit::ReelOutcome::Caught);
        EXPECT_TRUE(rr.red_events >= 1);
        EXPECT_TRUE(rr.pulse_taps >= 10);
        EXPECT_FALSE(capture_held_violation);
        EXPECT_TRUE(tb.min_release_gap_s + 1e-6 >= a11y_cap.red_release_s);
        const double red_span_s = std::max(0.1, red_phase_end - tb.red_phase_start);
        const double eff_duty = tb.red_pulse_hold_s / red_span_s;
        EXPECT_TRUE(eff_duty >= 0.65);
    }
}

PETIT_TEST(TaskRecoveryEnsureMainWorldHudRespectsBlockingWords) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect tr_roi = mapper.roi("top_right_hud");

    auto make_world = []() {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(70, 130, 82);
        return img;
    };
    auto make_cream_only_frame = [&]() {
        petit::Image img = make_world();
        // 触发纯视觉 raw_cream=true（无 dialogue_hit），精确命中 task_recovery::ensure_main_world_hud() 分支。
        img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
        img.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);
        return img;
    };
    auto run_case = [&](const std::vector<std::string>& tr_words, bool expect_blocked) {
        FakeClock clock;
        ScriptedTouchBackend tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        bool blocked_frame = true;
        int tr_ocr_calls = 0;
        LambdaFrameSource frames([&]() {
            if (blocked_frame && !tb.clicked_points.empty()) {
                blocked_frame = false;
            }
            return petit::Result<petit::Image>::success(blocked_frame ? make_cream_only_frame() : make_world());
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (blocked_frame && roi == tr_roi) {
                ++tr_ocr_calls;
                std::vector<petit::OcrHit> hits;
                int ox = tr_roi.x + 20;
                for (const auto& w : tr_words) {
                    hits.push_back({w, {ox, tr_roi.y + 10, 90, 28}, 0.96});
                    ox += 100;
                }
                return hits;
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        // 置空 ctx.dialogue，确保不经模板直出 DialogueHit，严格走 raw_cream -> ensure_main_world_hud() 判定路径。
        ctx.dialogue = nullptr;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, false);
        EXPECT_TRUE(tr_ocr_calls >= 1);
        EXPECT_EQ(r.was_blocked, expect_blocked);
        EXPECT_TRUE(r.recovered);
        if (expect_blocked) {
            EXPECT_TRUE(!tb.clicked_points.empty());
        } else {
            EXPECT_TRUE(tb.clicked_points.empty());
        }
    };

    // 1. 含「沐雪季生物」或「万象收藏」阻断词时，绝不把画面误判为主世界 HUD 而跳过清理。
    run_case({"沐雪季生物"}, /*expect_blocked=*/true);
    run_case({"万象收藏", "沐雪季"}, /*expect_blocked=*/true);
    // 2. 纯主世界右上角 HUD「沐雪季」（无阻断词）放行，不误触发奶油底清理。
    run_case({"沐雪季"}, /*expect_blocked=*/false);
}
