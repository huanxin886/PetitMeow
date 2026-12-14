#include "test_framework.hpp"

#include <cmath>
#include <functional>
#include <string>
#include <vector>

#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/line_route.hpp"
#include "petit/ort_fish_engine.hpp"
#include "petit/pond.hpp"

namespace {
using namespace petit;

struct PondTouch final : ITouchBackend {
    int operations = 0;
    int clicks = 0;
    int releases = 0;
    int down_count = 0;
    std::vector<Point> click_points;
    bool touch_down(int, int, int, int) override { ++down_count; ++operations; return true; }
    bool touch_move(int, int, int, int) override { ++operations; return true; }
    bool touch_up(int) override { ++releases; ++operations; return true; }
    bool click(int x, int y, int, int) override {
        ++clicks;
        ++operations;
        click_points.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { ++operations; return true; }
};

struct PondClock final : IClock {
    double time = 0.0;
    double now_s() const override { return time; }
    void sleep_s(double elapsed) override { time += elapsed; }
};

struct PondFrames final : IFrameSource {
    int calls = 0;
    int cancel_at = 0;
    Image frame{1280, 720, 3};
    std::function<Result<Image>(int)> hook;
    Result<Image> capture() override {
        ++calls;
        if (hook) return hook(calls);
        return Result<Image>::success(frame.clone());
    }
};

struct PondHud final : IHudProbe {
    bool idle = true;
    bool rod = true;
    std::function<bool()> idle_fn;
    std::function<bool()> rod_fn;
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return idle_fn ? idle_fn() : idle; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return rod_fn ? rod_fn() : rod; }
};

struct PondOcr final : IOcrProvider {
    std::function<std::vector<OcrHit>(const Rect&)> fn;
    std::vector<OcrHit> recognize(const ImageView&, const Rect& roi) override {
        return fn ? fn(roi) : std::vector<OcrHit>{};
    }
};

struct PondNeuralDetector final : INeuralDetectProvider {
    std::vector<FishDetection> detections;
    bool is_available() const override { return true; }
    std::vector<FishDetection> detect_fish(const ImageView&, const Rect&, double) override { return detections; }
};

struct PondFixture {
    PondTouch backend;
    TouchGuard touch{backend, capability_for_backend(BackendMode::Accessibility)};
    PondClock clock;
    PondFrames frames;
    PondHud hud;
    PondOcr ocr;
    PondNeuralDetector nn_det;
    CoordMapper mapper;
    BiteDetector bite;
    VisionBundle vision;
    TaskContext ctx{};

    PondFixture() {
        Image template_img{21, 22, 3};
        template_img.fill_bgr(90, 132, 200);
        template_img.fill_rect_bgr({9, 5, 5, 16}, 248, 248, 248);
        bite.set_template(template_img);
        vision.bobber.set_templates(template_img, template_img);
        ctx.frames = &frames;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vision;
        ctx.ocr = &ocr;
        ctx.is_stopping = [&] { return frames.cancel_at > 0 && frames.calls >= frames.cancel_at; };
    }
};

Image make_pond_water_and_white_line(int width = 1280, int height = 720) {
    Image f(width, height, 3);
    f.fill_bgr(55, 168, 72);
    const CoordMapper map(width, height);
    const Point feet = route_feet(map);
    const double s = map.scale();
    // 脚下上方与左侧绘制可被 segment_river_water 识别的清澈内陆池塘水域（浅青蓝）
    f.fill_rect_bgr({static_cast<int>(200 * s), static_cast<int>(120 * s),
                     static_cast<int>(360 * s), static_cast<int>(260 * s)},
                    192, 164, 92);
    const int rw = static_cast<int>(38 * s);
    const int pw = static_cast<int>(4 * s);
    f.fill_rect_bgr({feet.x - rw, 0, rw * 2, height}, 43, 85, 132);
    f.fill_rect_bgr({feet.x - pw, 0, pw * 2, height}, 235, 235, 235);
    return f;
}

} // namespace

PETIT_TEST(PondConfigClearsSprintModeAndParsesSunHoursM02) {
    // [M-02] 必增回归单测：旧覆写含 sprint_mode="always" 时 effective_continuous_sprint 必为 false，且支持 sun_hours
    const auto defaults = PondFishingConfig::from_json("{}");
    EXPECT_TRUE(defaults.error.empty());
    EXPECT_EQ(defaults.route_material, "white_line");
    EXPECT_EQ(defaults.sunrise, 420);
    EXPECT_EQ(defaults.sunset, 960);
    EXPECT_EQ(defaults.fishing.cast_strategy, CastStrategy::V034Classic);
    EXPECT_EQ(defaults.fishing.effective_sprint_mode(), PatrolSprintMode::Off);
    EXPECT_FALSE(defaults.fishing.effective_continuous_sprint());

    for (const auto* strategy : {"v034_classic", "mobile_refined", "center_recheck", "flick_cast"}) {
        const auto cfg = PondFishingConfig::from_json(
            std::string(R"({"cast_strategy":")") + strategy +
            R"(","use_map":true,"use_cached_map":true,"continuous_sprint":true,"sprint_mode":"always","sun_hours":"06:30-18:15","route_material":"fan_stone"})");
        EXPECT_TRUE(cfg.error.empty());
        EXPECT_EQ(std::string(cast_strategy_to_string(cfg.fishing.cast_strategy)), strategy);
        EXPECT_FALSE(cfg.fishing.effective_use_map());
        EXPECT_FALSE(cfg.fishing.effective_use_cached_map());
        EXPECT_EQ(cfg.fishing.effective_sprint_mode(), PatrolSprintMode::Off);
        EXPECT_FALSE(cfg.fishing.effective_continuous_sprint());
        EXPECT_EQ(cfg.sunrise, 390);
        EXPECT_EQ(cfg.sunset, 1095);
    }
    EXPECT_FALSE(PondFishingConfig::from_json(R"({"sun_hours":"25:00-16:00"})").error.empty());
    EXPECT_FALSE(PondFishingConfig::from_json(R"({"sun_hours":"07:00-07:00"})").error.empty());
    EXPECT_FALSE(PondFishingConfig::from_json(R"({"route_material":null})").error.empty());
    EXPECT_FALSE(PondFishingConfig::from_json(R"({"route_material":"unknown"})").error.empty());
    EXPECT_FALSE(PondFishingConfig::from_json(R"({"route_material":"custom","custom_hsv":"999-999,0-255,0-255"})").error.empty());
    // [M-03] 鱼塘配置放行红区回绕 + 空格 HSV
    const auto wrap = PondFishingConfig::from_json(R"({"route_material":"custom","custom_hsv":" 166-12, 85-190, 64-235 "})");
    EXPECT_TRUE(wrap.error.empty());
}

PETIT_TEST(PondShoreGuardRejectsBridgeDryEdgeAndOffScreen) {
    Image water{96, 54, 1};
    for (int y = 0; y < 28; ++y) std::fill_n(water.row(y), 96, std::uint8_t{255});
    EXPECT_TRUE(detail::pond_has_single_shore(water.view(), {1280, 720}, {640, 420}, {640, 280}, 1.0));
    EXPECT_TRUE(detail::pond_has_single_shore(water.view(), {1920, 1080}, {960, 630}, {960, 420}, 1.5));
    EXPECT_FALSE(detail::pond_has_single_shore(water.view(), {1280, 720}, {-1, 700}, {640, 280}, 1.0));
    EXPECT_FALSE(detail::pond_has_single_shore(water.view(), {1280, 720}, {640, 420}, {640, 373}, 1.0));
    for (int y : {23, 24}) std::fill_n(water.row(y), 96, std::uint8_t{0});
    EXPECT_FALSE(detail::pond_has_single_shore(water.view(), {1280, 720}, {640, 420}, {640, 280}, 1.0));
}

PETIT_TEST(PondReacquiresOnlyUnambiguousSameQualityFish) {
    FishShadow target{};
    target.cx = 600;
    target.cy = 265;
    target.is_gold = true;
    auto near = target;
    near.cx += 9;
    auto neighbor = near;
    neighbor.cx += 2;
    auto distant = target;
    distant.cx += 70;
    auto wrong = target;
    wrong.is_gold = false;
    EXPECT_FALSE(detail::match_pond_fish(target, {wrong, distant}, 42).has_value());
    EXPECT_FALSE(detail::match_pond_fish(target, {near, neighbor}, 42).has_value());
    const auto locked = detail::match_pond_fish(target, {wrong, near, distant}, 42);
    EXPECT_TRUE(locked.has_value());
    EXPECT_EQ(locked->cx, near.cx);
}

PETIT_TEST(PondEntryRejectsMissingDetectorsAndMisconfiguredRouteBeforeTouch) {
    PondFixture f;
    f.ctx.bite = nullptr;
    const auto missing = run_pond_fishing(f.ctx, PondFishingConfig::from_json("{}"));
    EXPECT_FALSE(missing.ok);
    EXPECT_EQ(missing.error_code, "pond_missing_vision");
    const auto invalid = run_pond_fishing(f.ctx, PondFishingConfig::from_json(R"({"route_material":"nonsense"})"));
    EXPECT_FALSE(invalid.ok);
    EXPECT_EQ(invalid.error_code, "invalid_route_material");
    EXPECT_EQ(f.frames.calls, 0);
    EXPECT_EQ(f.backend.operations, 0);
}

PETIT_TEST(PondEntryDoesNotRepeatMoveAgainstStaticFrameAcrossViewportSizes) {
    for (const auto size : {Size{1280, 720}, Size{1920, 1080}, Size{1600, 720}}) {
        PondFixture f;
        f.mapper.update_frame_geometry(size.width, size.height, size.width == 1600 ? Insets{160, 0, 160, 0} : Insets{});
        f.frames.frame = Image(size.width, size.height, 3);
        f.frames.frame.fill_bgr(55, 168, 72);
        const auto feet = route_feet(f.mapper);
        const double scale = f.mapper.scale();
        const int road_width = static_cast<int>(38 * scale);
        const int paint_width = static_cast<int>(4 * scale);
        f.frames.frame.fill_rect_bgr({feet.x - road_width, 32, 2 * road_width, size.height - 65}, 43, 85, 132);
        f.frames.frame.fill_rect_bgr({feet.x - paint_width, 42, 2 * paint_width, size.height - 80}, 235, 235, 235);
        const auto result = run_pond_fishing(f.ctx, PondFishingConfig::from_json("{}"));
        EXPECT_FALSE(result.ok);
        EXPECT_EQ(result.error_code, "pond_frame_unverified");
        EXPECT_EQ(f.backend.operations, 1);
        EXPECT_EQ(f.frames.calls, 4);
        EXPECT_EQ(f.touch.active_count(), 0);
    }
}

PETIT_TEST(PondLowTextureVoUnknownDoesNotAbortIn3FramesH05) {
    // [H-05] 必增回归单测：纯色低纹理路面下连续 4 帧 VO Unknown 但画面持续变化且白线持续 Follow 时，不 3 帧误熔断
    PondFixture f;
    Image base(1280, 720, 3);
    base.fill_bgr(55, 168, 72);
    const auto feet = route_feet(f.mapper);
    base.fill_rect_bgr({feet.x - 38, 0, 76, 720}, 43, 85, 132);
    base.fill_rect_bgr({feet.x - 4, 0, 8, 720}, 235, 235, 235);

    int step_seen = 0;
    f.frames.hook = [&](int call_idx) -> Result<Image> {
        ++step_seen;
        if (call_idx > 5) {
            f.clock.time += 1200.0; // 到时长上限正常收尾
        }
        Image cur = base.clone();
        // 仅画一个移动中的小色块确保 route_frame_changed=true，同时整帧低纹理令 VO 返回 Unknown
        const int y_mark = 160 + (call_idx % 5) * 45;
        cur.fill_rect_bgr({380, y_mark, 18, 18}, 140, 145, 150);
        return Result<Image>::success(std::move(cur));
    };
    const auto cfg = PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false})");
    const auto res = run_pond_fishing(f.ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(f.backend.operations >= 4); // 至少连续推进 4 步，未在 3 帧内误熔断
}

PETIT_TEST(PondRodRecheckResetsAttemptAndSplitsUiVsRouteLostM07) {
    // [M-07] 必增回归单测：首次未装备钓竿后等待 0.35s 装竿，装竿成功后复位 rod_select_attempted；UI 遮挡计数与路线丢失计数独立
    PondFixture f;
    int rod_checks = 0;
    f.hud.rod_fn = [&] {
        ++rod_checks;
        // 第 1 次未装竿 -> 触发 ensure_rod_equipped；第 2-4 次已装竿（应复位标记）；第 5 次再次脱竿应允许再装而非直接报错
        return rod_checks != 1 && rod_checks != 5;
    };
    Image base(1280, 720, 3);
    base.fill_bgr(55, 168, 72);
    const auto feet = route_feet(f.mapper);
    base.fill_rect_bgr({feet.x - 38, 0, 76, 720}, 43, 85, 132);
    base.fill_rect_bgr({feet.x - 4, 0, 8, 720}, 235, 235, 235);
    f.frames.hook = [&](int call_idx) -> Result<Image> {
        if (call_idx >= 7) {
            f.clock.time += 1200.0;
        }
        Image cur = base.clone();
        cur.fill_rect_bgr({380, 140 + (call_idx % 6) * 40, 18, 18}, 120, 150, 170);
        return Result<Image>::success(std::move(cur));
    };
    const auto res = run_pond_fishing(f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false})"));
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.error_code.empty());
}

PETIT_TEST(PondReelTimeoutAndPatrolIsolationC02) {
    // [C-02] 必增回归单测 1：鱼塘 strict_pond_result=true 在等咬超时且非空闲 HUD 时执行有界收竿，不挂线离场；
    // 而在已为空闲 HUD 时不乱补点。
    {
        PondFixture f;
        f.hud.idle = false; // 非空闲态（鱼线仍在水中）
        f.frames.frame = make_pond_water_and_white_line();
        PatrolFishingConfig pcfg{};
        pcfg.bite_timeout_s = 0.25;
        IlluminantCache illum;
        PatrolFishingResult out{};
        double last_call = 0.0;
        int escaped = 0, timeouts = 0;
        const auto outcome = detail::reel_pond_cast(
            f.ctx, pcfg, illum, out, last_call, 30.0, {480, 260}, false, "s1", 0.0, escaped, timeouts);
        EXPECT_EQ(outcome, detail::PondReelOutcome::Miss);
        EXPECT_EQ(timeouts, 1);
        EXPECT_TRUE(f.backend.clicks >= 1); // 必须点按 cast_button 安全收竿
        EXPECT_EQ(f.backend.click_points.back(), f.mapper.point("cast_button"));
    }
    {
        PondFixture f;
        f.hud.idle = true; // 已回空闲 HUD
        f.frames.frame = make_pond_water_and_white_line();
        PatrolFishingConfig pcfg{};
        pcfg.bite_timeout_s = 0.25;
        IlluminantCache illum;
        PatrolFishingResult out{};
        double last_call = 0.0;
        int escaped = 0, timeouts = 0;
        const auto outcome = detail::reel_pond_cast(
            f.ctx, pcfg, illum, out, last_call, 30.0, {480, 260}, false, "s2", 0.0, escaped, timeouts);
        EXPECT_EQ(outcome, detail::PondReelOutcome::Miss);
        EXPECT_EQ(f.backend.clicks, 0); // 空闲 HUD 不误点
    }

    // [C-02] 必增回归单测 2：非鱼塘巡逻（strict_pond_result=false，以 run_river_fishing 验证共享 run_one_bite_and_reel）
    // 等咬超时与到达时长上限两个分支，在 active_pond_float 必返 false 的场景下都必须点按 cast_button 安全收竿！
    for (bool expire_during_wait : {false, true}) {
        PondFixture f;
        f.ctx.nn_detect = &f.nn_det;
        // 鱼影位于河水中（(420, 240) 距脚下 > 200px，同时超鱼塘 165px 限制，确保若误走 active_pond_float 必返 false）
        f.nn_det.detections = {{320, 175, 360, 205, 0.95, 0}};
        f.frames.frame = Image(1280, 720, 3);
        f.frames.frame.fill_bgr(55, 168, 72);
        f.frames.frame.fill_rect_bgr({180, 110, 420, 280}, 100, 150, 65);
        // 抛竿前处于空闲 HUD（允许找鱼抛竿），抛竿抬指后变为非空闲态（进入等咬钩等待）
        f.hud.idle_fn = [&] { return f.backend.releases == 0; };
        f.hud.rod = true;
        // 去掉 bobber 模板使 aim_and_cast 走稳定直抛并立刻进入 run_one_bite_and_reel
        f.vision.bobber = BobberDetector{};

        PatrolFishingConfig rcfg = PatrolFishingConfig::from_json(
            R"({"max_catches":1,"patrol_minutes":1,"use_onnx":true,"use_map":false,"use_cached_map":false,"auto_eat":false})");
        rcfg.bite_timeout_s = expire_during_wait ? 5.0 : 0.25;
        rcfg.patrol_minutes = expire_during_wait ? (0.8 / 60.0) : (2.5 / 60.0);
        const auto rres = run_river_fishing(f.ctx, rcfg);
        (void)rres;
        const Point cast_pt = f.mapper.point("cast_button");
        int cast_clicks = 0;
        for (const Point& pt : f.backend.click_points) {
            if (pt == cast_pt) ++cast_clicks;
        }
        EXPECT_TRUE(f.backend.down_count >= 1);
        EXPECT_TRUE(cast_clicks >= 1); // 海钓/河钓等咬超时与到时上限均必点按 cast_button 安全收竿！
    }
}

namespace petit::detail {
using PondBobberHookFn = std::function<BobberHit(const ImageView&, const CoordMapper&,
                                                 std::optional<Point>, const ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(PondBobberHookFn hook);
} // namespace petit::detail

PETIT_TEST(PondAimUnified13And14ParamSignatureH02) {
    // [H-02] 统一签名验证：第 13 参 local_fish_detect_fn 与第 14 参 authorize_release 无冲突共存
    struct HookReset {
        ~HookReset() { detail::set_bobber_detect_test_hook({}); }
    } reset;
    detail::set_bobber_detect_test_hook([](const ImageView&, const CoordMapper&, std::optional<Point>,
                                           const ReticleClassifierAI*) {
        BobberHit h{};
        h.state = BobberState::Hit;
        h.center = {735, 365};
        h.score = 0.99;
        h.ring_cov = 1.0;
        h.ai_used = true;
        h.ai_label = ReticleClass::Solid;
        h.ai_confidence = 0.99;
        h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)] = 0.99;
        return h;
    });
    for (const auto strategy : {CastStrategy::V034Classic, CastStrategy::MobileRefined,
                                CastStrategy::CenterRecheck, CastStrategy::FlickCast}) {
        PondFixture f;
        int checks = 0;
        const auto result = aim_and_cast_reticle_guarded(
            f.ctx, {735, 365}, 0.2, 2.0, true, false, OceanSide::None, false, {},
            [](const ImageView&) {
                FishShadow fish{};
                fish.cx = 735;
                fish.cy = 365;
                return std::vector<FishShadow>{fish};
            },
            std::nullopt, strategy, {},
            [&](const ImageView& frame, Point bobber) {
                ++checks;
                EXPECT_FALSE(frame.empty());
                EXPECT_EQ(bobber, (Point{735, 365}));
                return false;
            });
        EXPECT_EQ(checks, 1);
        EXPECT_EQ(result.status, AimCastStatus::Cancelled);
        EXPECT_FALSE(result.cast_released);
        EXPECT_EQ(f.touch.active_count(), 0);
    }
}

PETIT_TEST(PondFloatConfirmWindowAndRetryGuardH04) {
    // [H-04] 必增回归单测：单次抛竿浮漂未确认时先安全收竿并记 Miss，不因单次失败即终止整趟鱼塘任务；
    // 连续 3 次未确认才返回 pond_float_unverified 报错停机；且确认窗 > 0.56s（0.85s 延迟出现仍可成功确认）。
    struct HookReset {
        ~HookReset() { detail::set_bobber_detect_test_hook({}); }
    } hook_reset;
    detail::set_bobber_detect_test_hook([](const ImageView&, const CoordMapper&, std::optional<Point>,
                                           const ReticleClassifierAI*) -> BobberHit {
        BobberHit h{};
        h.state = BobberState::Hit;
        h.center = {775, 361};
        h.score = 0.99;
        h.ring_cov = 1.0;
        h.ai_used = true;
        h.ai_label = ReticleClass::Solid;
        h.ai_confidence = 0.99;
        h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)] = 0.99;
        return h;
    });

    auto make_water_and_line = [] {
        Image f(1280, 720, 3);
        f.fill_bgr(55, 168, 72);
        f.fill_rect_bgr({602, 0, 76, 720}, 43, 85, 132);
        f.fill_rect_bgr({636, 0, 8, 720}, 235, 235, 235);
        f.fill_rect_bgr({703, 160, 350, 410}, 100, 150, 65);
        return f;
    };

    // 1. 连续 3 次未确认浮漂才报错停机（非单次失败就终止），且未确认时会收竿防挂线
    {
        PondFixture f;
        f.ctx.nn_detect = &f.nn_det;
        f.nn_det.detections = {{763, 351, 787, 371, 0.99, 0}};
        const Image base = make_water_and_line();
        int frame_seq = 0;
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            Image cur = base.clone();
            cur.fill_rect_bgr({515, 295, 26, 24}, (frame_seq % 2) ? 105 : 35, 96, 47);
            return Result<Image>::success(std::move(cur));
        };
        const auto cfg = PondFishingConfig::from_json(R"({"patrol_minutes":10,"use_onnx":true,"auto_eat":false})");
        const auto res = run_pond_fishing(f.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, "pond_float_unverified");
        EXPECT_EQ(res.casts_attempted, 3);
    }

    // 2. 落水浮漂在抛竿后 ~0.9s（超出旧 0.56s 窗口、落在新 1.75s 窗口内）才稳定出现 -> 成功确认进入等咬！
    {
        PondFixture f;
        f.ctx.nn_detect = &f.nn_det;
        f.nn_det.detections = {{763, 351, 787, 371, 0.99, 0}};
        f.hud.idle_fn = [&] { return f.backend.releases == 0; };
        f.hud.rod_fn = [&] { return f.backend.releases == 0; };
        const Image base = make_water_and_line();
        int frame_seq = 0;
        double cast_release_t = -1.0;
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            Image cur = base.clone();
            cur.fill_rect_bgr({515, 295, 26, 24}, (frame_seq % 2) ? 105 : 35, 96, 47);
            if (f.backend.releases >= 1) {
                if (cast_release_t < 0.0) cast_release_t = f.clock.now_s();
                const double since_release = f.clock.now_s() - cast_release_t;
                // 跳过前 0.70s，0.70s 以后稳定浮现暖色浮漂 -> 必须在 1.75s 窗口内被确认，然后超时安全收尾
                if (since_release >= 0.70) {
                    cur.fill_rect_bgr({772, 357, 7, 9}, 36, 70, 230);
                }
                if (since_release >= 2.2) {
                    f.clock.sleep_s(1200.0); // 确认已进入等咬阶段后推进到时长上限安全结束
                }
            }
            return Result<Image>::success(std::move(cur));
        };
        const auto cfg = PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"bite_timeout_s":10,"use_onnx":true,"auto_eat":false})");
        const auto res = run_pond_fishing(f.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.casts_attempted, 1);
    }
}

PETIT_TEST(PondEntryFollowsEachCalibratedRoadSurface) {
    for (const auto* material : {"urban_asphalt", "retro_street", "square_stone",
                                 "fan_stone", "multi_road", "custom"}) {
        PondFixture f;
        f.frames.frame = Image(1280, 720, 3);
        f.frames.frame.fill_bgr(55, 168, 72);
        const auto p = route_feet(f.mapper);
        const Rect road{p.x - 38, 70, 76, 565};
        const std::string name(material);
        if (name == "retro_street") f.frames.frame.fill_rect_bgr(road, 92, 82, 168);
        else if (name == "square_stone") f.frames.frame.fill_rect_bgr(road, 134, 174, 184);
        else if (name == "fan_stone") f.frames.frame.fill_rect_bgr(road, 182, 170, 152);
        else {
            f.frames.frame.fill_rect_bgr(road, 86, 84, 82);
            if (name == "multi_road") f.frames.frame.fill_rect_bgr({road.x, 70, 76, 292}, 134, 174, 184);
        }
        auto config = PondFishingConfig::from_json(
            std::string(R"({"route_material":")") + material + R"(","custom_hsv":"0-179, 0-36, 22-104"})");
        EXPECT_TRUE(config.error.empty());
        const auto r = run_pond_fishing(f.ctx, config);
        EXPECT_EQ(r.error_code, "pond_frame_unverified");
        EXPECT_EQ(f.backend.operations, 1);
    }
}
