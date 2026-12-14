#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/line_route.hpp"
#include "petit/ort_fish_engine.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/pond.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/resource_resolver.hpp"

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

struct PondMockFishEngine final : IFishInferenceEngine {
    int src_w = 1280;
    int src_h = 720;
    std::vector<FishDetection> detections;
    bool is_loaded() const override { return true; }
    Result<RawYoloTensor> run(const std::vector<float>&, int input_w, int input_h) override {
        const double scale = std::min(static_cast<double>(input_w) / static_cast<double>(src_w),
                                      static_cast<double>(input_h) / static_cast<double>(src_h));
        const int rw = std::max(1, static_cast<int>(std::lround(src_w * scale)));
        const int rh = std::max(1, static_cast<int>(std::lround(src_h * scale)));
        const double pad_x = static_cast<double>((input_w - rw) / 2);
        const double pad_y = static_cast<double>((input_h - rh) / 2);
        RawYoloTensor t{};
        t.dim0 = 1;
        t.dim1 = static_cast<int>(detections.size());
        t.dim2 = 6;
        t.data.reserve(detections.size() * 6u);
        for (const auto& d : detections) {
            t.data.push_back(static_cast<float>(d.x1 * scale + pad_x));
            t.data.push_back(static_cast<float>(d.y1 * scale + pad_y));
            t.data.push_back(static_cast<float>(d.x2 * scale + pad_x));
            t.data.push_back(static_cast<float>(d.y2 * scale + pad_y));
            t.data.push_back(static_cast<float>(d.score));
            t.data.push_back(static_cast<float>(d.class_id));
        }
        return Result<RawYoloTensor>::success(std::move(t));
    }
};

struct PondFixture {
    PondTouch backend;
    TouchGuard touch{backend, capability_for_backend(BackendMode::Accessibility)};
    PondClock clock;
    PondFrames frames;
    PondHud hud;
    PondOcr ocr;
    std::shared_ptr<PondMockFishEngine> nn_engine = std::make_shared<PondMockFishEngine>();
    FishDetector fish_det{nn_engine};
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
        f.ctx.fish_detector = &f.fish_det;
        // 鱼影位于河水中（(420, 240) 距脚下 > 200px，同时超鱼塘 165px 限制，确保若误走 active_pond_float 必返 false）
        f.nn_engine->detections = {{320, 175, 360, 205, 0.95, 0}};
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
        f.ctx.fish_detector = &f.fish_det;
        f.nn_engine->detections = {{763, 351, 787, 371, 0.99, 0}};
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
        f.ctx.fish_detector = &f.fish_det;
        f.nn_engine->detections = {{763, 351, 787, 371, 0.99, 0}};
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
                // 跳过前 0.70s，0.70s 以后稳定浮现真实红白浮漂（红顶 7x9=63px + 白色浮帽 8x6=48px）-> 必须在 1.75s 窗口内被确认，然后超时安全收尾
                if (since_release >= 0.70) {
                    cur.fill_rect_bgr({772, 357, 7, 9}, 36, 70, 230);
                    cur.fill_rect_bgr({771, 366, 8, 6}, 238, 240, 242);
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

PETIT_TEST(PondGuideBackToLineSteersTowardRightLeftSlateAndPaving) {
    const CoordMapper mapper(1280, 720);
    const Point feet = route_feet(mapper);
    const double heading = -VirtualJoystick::kPi / 2.0;

    auto make_soil_white_line = [&](int line_cx) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_bgr(55, 168, 72);
        img.fill_rect_bgr({line_cx - 38, 40, 76, 640}, 43, 85, 132);
        img.fill_rect_bgr({line_cx - 5, 40, 10, 640}, 235, 235, 235);
        return img;
    };

    LineObservation lost_obs{};
    lost_obs.status = RouteStatus::Lost;

    // 1. 白线在右侧 130px：observe_route 挂不上线，guide_back_to_line 引导向右回线且保留原巡逻航向。
    {
        const Image right_line = make_soil_white_line(feet.x + 130);
        const auto obs = observe_route(right_line.view(), mapper, heading, "white_line", {}, 720, 420, 960, false);
        EXPECT_EQ(obs.status, RouteStatus::Lost);
        const auto gb = guide_back_to_line(right_line.view(), mapper, obs, heading, "white_line", {}, 720, 420, 960);
        EXPECT_TRUE(gb.has_value());
        EXPECT_TRUE(gb->found);
        EXPECT_EQ(gb->synthetic.status, RouteStatus::Follow);
        EXPECT_TRUE(gb->synthetic.bend);
        EXPECT_NEAR(gb->synthetic.heading, heading, 1e-6);
        EXPECT_TRUE(std::cos(gb->angle) > 0.7);
        EXPECT_NEAR(gb->dist_px, 125.0, 20.0);
    }

    // 2. 白线在左侧 140px：引导向左回线。
    {
        const Image left_line = make_soil_white_line(feet.x - 140);
        const auto gb = guide_back_to_line(left_line.view(), mapper, lost_obs, heading, "white_line", {}, 720, 420, 960);
        EXPECT_TRUE(gb.has_value());
        EXPECT_TRUE(std::cos(gb->angle) < -0.7);
        EXPECT_NEAR(gb->synthetic.heading, heading, 1e-6);
    }

    // 3. 上游 PR #517 雪原石板路 + 路中淡蓝白线场景（右侧）：兜底检测成功回线。
    {
        Image slate(1280, 720, PixelFormat::BGR24, 0);
        slate.fill_bgr(250, 246, 240); // 雪地
        slate.fill_rect_bgr({710, 40, 120, 640}, 168, 170, 175); // 米黄/藕灰石板路
        slate.fill_rect_bgr({760, 40, 18, 640}, 255, 228, 205);  // 淡蓝白线
        const auto gb = guide_back_to_line(slate.view(), mapper, lost_obs, heading, "white_line", {}, 720, 420, 960);
        EXPECT_TRUE(gb.has_value());
        EXPECT_TRUE(std::cos(gb->angle) > 0.7);
    }

    // 4. 铺路材质（urban_asphalt）偏离右侧 130px：宽种子搜索成功回线。
    {
        Image asphalt(1280, 720, PixelFormat::BGR24, 0);
        asphalt.fill_bgr(55, 168, 72);
        asphalt.fill_rect_bgr({feet.x + 92, 60, 76, 600}, 86, 84, 82);
        const auto gb = guide_back_to_line(asphalt.view(), mapper, lost_obs, heading, "urban_asphalt");
        EXPECT_TRUE(gb.has_value());
        EXPECT_TRUE(std::cos(gb->angle) > 0.7);
    }

    // 5. 门禁校验：Follow/Ambiguous 不抢分支；无线/超距/已贴线均返回 nullopt。
    {
        const Image right_line = make_soil_white_line(feet.x + 130);
        LineObservation follow_obs{};
        follow_obs.status = RouteStatus::Follow;
        EXPECT_FALSE(guide_back_to_line(right_line.view(), mapper, follow_obs, heading).has_value());

        LineObservation amb_obs{};
        amb_obs.status = RouteStatus::Ambiguous;
        EXPECT_FALSE(guide_back_to_line(right_line.view(), mapper, amb_obs, heading).has_value());

        Image empty_grass(1280, 720, PixelFormat::BGR24, 0);
        empty_grass.fill_bgr(55, 168, 72);
        EXPECT_FALSE(guide_back_to_line(empty_grass.view(), mapper, lost_obs, heading).has_value());

        GuideBackConfig tight_cfg{};
        tight_cfg.max_dist_px_720 = 60.0;
        EXPECT_FALSE(guide_back_to_line(right_line.view(), mapper, lost_obs, heading,
                                        "white_line", {}, 720, 420, 960, {}, tight_cfg).has_value());

        // 脚下已贴在白线上：dist < min_off_px_720 -> 返回 nullopt，不抢原始规划器。
        const Image on_line = make_soil_white_line(feet.x);
        EXPECT_FALSE(guide_back_to_line(on_line.view(), mapper, lost_obs, heading,
                                        "white_line", {}, 720, 420, 960).has_value());
    }
}

PETIT_TEST(PondRunRecoversOffLineAndBlocks180ReversalLoop) {
    // 1. 抛竿退岸偏离白线 130px 后，分步平稳走回主线并恢复正常巡逻，不触发 pond_route_lost。
    {
        PondFixture f;
        const Point feet = route_feet(f.mapper);
        auto make_shifted = [&](int offset_x, int marker_step) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(55, 168, 72);
            const int cx = feet.x + offset_x;
            img.fill_rect_bgr({cx - 38, 40, 76, 640}, 43, 85, 132);
            img.fill_rect_bgr({cx - 5, 40, 10, 640}, 235, 235, 235);
            // 变化标记确保 route_frame_changed=true
            img.fill_rect_bgr({320, 140 + (marker_step % 6) * 40, 18, 18}, 140, 145, 150);
            return img;
        };

        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
        f.frames.hook = [&](int call_idx) -> Result<Image> {
            // 帧 1: 偏离 +130px -> 回线第 1 步；帧 2: 偏离 +72px -> 回线第 2 步；帧 3+: 回到 0px 恢复正常 Follow
            const int off = (call_idx == 1) ? 130 : ((call_idx == 2) ? 72 : 0);
            if (call_idx >= 5) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(make_shifted(off, call_idx));
        };
        const auto res = run_pond_fishing(f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(f.backend.operations >= 3);
        bool saw_guide_back_log = false;
        for (const auto& l : logs) {
            if (l.find("安全回线引导") != std::string::npos) {
                saw_guide_back_log = true;
                break;
            }
        }
        EXPECT_TRUE(saw_guide_back_log);
    }

    // 2. 防 180° 折返死循环：白线在左右两侧交替跳变时，第 2 步即识别 180° 反向震荡并拒收，安全停机不死循环。
    {
        PondFixture f;
        const Point feet = route_feet(f.mapper);
        f.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(55, 168, 72);
            const int cx = feet.x + ((call_idx == 1) ? 130 : -130);
            img.fill_rect_bgr({cx - 38, 40, 76, 640}, 43, 85, 132);
            img.fill_rect_bgr({cx - 5, 40, 10, 640}, 235, 235, 235);
            img.fill_rect_bgr({320, 140 + (call_idx % 6) * 40, 18, 18}, 140, 145, 150);
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false})"));
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, "pond_route_lost");
        // 仅允许第 1 步迈出，第 2 步起反向被 180° 门禁直接阻断，绝不来回震荡！
        EXPECT_EQ(f.backend.operations, 1);
    }
}

PETIT_TEST(RadiantScreenshotPathSafetyMaskUidAndUniqueNaming) {
    namespace fs = std::filesystem;
    struct ScopedTmpDir {
        fs::path path;
        ScopedTmpDir() {
            path = fs::temp_directory_path() / "petit_b4_radiant_shot_test";
            std::error_code ec;
            fs::remove_all(path, ec);
            fs::create_directories(path, ec);
        }
        ~ScopedTmpDir() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } tmp;

    // 1. 路径安全合规校验：允许空与安全相对/自定义路径，拒绝遍历、非法字符与受限系统目录。
    EXPECT_TRUE(is_safe_radiant_screenshot_dir_spec(""));
    EXPECT_TRUE(is_safe_radiant_screenshot_dir_spec("   "));
    EXPECT_TRUE(is_safe_radiant_screenshot_dir_spec("overrides/fishing_screenshots"));
    EXPECT_TRUE(is_safe_radiant_screenshot_dir_spec("custom_shots/pond"));
    EXPECT_TRUE(is_safe_radiant_screenshot_dir_spec(tmp.path.string()));

    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("../escape"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("overrides/../../etc"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("/system/bin"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("/etc"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("C:\\Windows\\System32"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("\\\\server\\share"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("bad*name"));
    EXPECT_FALSE(is_safe_radiant_screenshot_dir_spec("bad\nline"));

    PondFixture f;
    f.ctx.debug_root = tmp.path;
    std::vector<std::string> logs;
    f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const auto def_dir = resolve_radiant_screenshot_dir(f.ctx, "");
    EXPECT_TRUE(def_dir.ok());
    EXPECT_EQ(def_dir.value, (tmp.path / "overrides" / "fishing_screenshots").lexically_normal());
    EXPECT_FALSE(resolve_radiant_screenshot_dir(f.ctx, "../escape").ok());

    // 2. 构造测试帧（右下角 UID 处填充亮白 240,240,240，左上角填充特征蓝 200,120,40）
    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(200, 120, 40);
    frame.fill_rect_bgr({1040, 685, 220, 30}, 240, 240, 240);

    // 2a. 默认开启 UID 遮挡：右下角 UID 区域涂黑，左上角保留原色，连续两次保存不互相覆盖。
    RadiantScreenshotConfig cfg_mask{};
    cfg_mask.enabled = true;
    cfg_mask.mask_uid = true;
    const auto s1 = save_radiant_catch_screenshot(f.ctx, cfg_mask, frame.view(), {}, "青鱼", "pond");
    const auto s2 = save_radiant_catch_screenshot(f.ctx, cfg_mask, frame.view(), {}, "青鱼", "pond");
    EXPECT_TRUE(s1.saved);
    EXPECT_TRUE(s2.saved);
    EXPECT_TRUE(s1.path != s2.path);
    EXPECT_TRUE(fs::is_regular_file(s1.path));
    EXPECT_TRUE(fs::is_regular_file(s2.path));

    const auto loaded1 = load_png_file(s1.path);
    EXPECT_TRUE(loaded1.ok());
    EXPECT_EQ(loaded1.value.width(), 1280);
    EXPECT_EQ(loaded1.value.height(), 720);
    const auto* uid_px = loaded1.value.ptr(1150, 700);
    EXPECT_EQ(static_cast<int>(uid_px[0]), 0);
    EXPECT_EQ(static_cast<int>(uid_px[1]), 0);
    EXPECT_EQ(static_cast<int>(uid_px[2]), 0);
    const auto* corner_px = loaded1.value.ptr(40, 40);
    EXPECT_EQ(static_cast<int>(corner_px[0]), 200);
    EXPECT_EQ(static_cast<int>(corner_px[1]), 120);
    EXPECT_EQ(static_cast<int>(corner_px[2]), 40);

    // 2b. 关闭 UID 遮挡 + 自定义安全相对子目录：右下角像素完整保留。
    RadiantScreenshotConfig cfg_raw{};
    cfg_raw.enabled = true;
    cfg_raw.dir = "my_radiant_album";
    cfg_raw.mask_uid = false;
    const auto s3 = save_radiant_catch_screenshot(f.ctx, cfg_raw, frame.view(), {}, "锦鲤", "coastal");
    EXPECT_TRUE(s3.saved);
    EXPECT_EQ(s3.path.parent_path(), (tmp.path / "my_radiant_album").lexically_normal());
    const auto loaded3 = load_png_file(s3.path);
    EXPECT_TRUE(loaded3.ok());
    const auto* uid_raw_px = loaded3.value.ptr(1150, 700);
    EXPECT_EQ(static_cast<int>(uid_raw_px[0]), 240);
    EXPECT_EQ(static_cast<int>(uid_raw_px[1]), 240);
    EXPECT_EQ(static_cast<int>(uid_raw_px[2]), 240);

    // 2c. 非法目录不崩溃、不中断，记警告并跳过保存。
    RadiantScreenshotConfig cfg_bad{};
    cfg_bad.enabled = true;
    cfg_bad.dir = "../outside_forbidden";
    const auto s_bad = save_radiant_catch_screenshot(f.ctx, cfg_bad, frame.view(), {}, "锦鲤", "pond");
    EXPECT_TRUE(s_bad.attempted);
    EXPECT_FALSE(s_bad.saved);
}

PETIT_TEST(RadiantScreenshotEndToEndPondConfigAndS1Validation) {
    namespace fs = std::filesystem;
    struct ScopedTmpDir {
        fs::path path;
        ScopedTmpDir() {
            path = fs::temp_directory_path() / "petit_b4_radiant_e2e_test";
            std::error_code ec;
            fs::remove_all(path, ec);
            fs::create_directories(path, ec);
        }
        ~ScopedTmpDir() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } tmp;

    // 1. 解析 Fixed/Patrol/Pond 焕彩截图配置及 S1 严格校验（不改动 16 键黄金哈希）。
    const auto fcfg = FixedFishingConfig::from_json(
        R"({"auto_radiant_screenshot":true,"radiant_screenshot_dir":"fixed_shots","radiant_screenshot_mask_uid":false})");
    EXPECT_TRUE(fcfg.radiant_screenshot.enabled);
    EXPECT_EQ(fcfg.radiant_screenshot.dir, "fixed_shots");
    EXPECT_FALSE(fcfg.radiant_screenshot.mask_uid);

    const auto pcfg = PondFishingConfig::from_json(
        R"({"auto_radiant_screenshot":true,"radiant_screenshot_dir":"pond_shots","radiant_screenshot_mask_uid":true,"ocr_catch_name":false})");
    EXPECT_TRUE(pcfg.error.empty());
    EXPECT_TRUE(pcfg.fishing.radiant_screenshot.enabled);
    EXPECT_EQ(pcfg.fishing.radiant_screenshot.dir, "pond_shots");
    EXPECT_TRUE(pcfg.fishing.radiant_screenshot.mask_uid);
    EXPECT_FALSE(pcfg.fishing.ocr_catch_name);

    const auto val_ok = parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":true,"use_map":false,"auto_radiant_screenshot":true,"radiant_screenshot_dir":"coastal_shots","radiant_screenshot_mask_uid":false})",
        165.0, "PetitCoastalFishing");
    EXPECT_TRUE(val_ok.ok);
    EXPECT_TRUE(val_ok.config.radiant_screenshot.enabled);
    EXPECT_EQ(val_ok.config.radiant_screenshot.dir, "coastal_shots");
    EXPECT_FALSE(val_ok.config.radiant_screenshot.mask_uid);
    const auto val_base = parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":true,"use_map":false})", 165.0, "PetitCoastalFishing");
    EXPECT_TRUE(val_base.ok);
    EXPECT_EQ(val_ok.semantic_hash, val_base.semantic_hash);

    const auto val_bad = parse_and_validate_patrol_fishing_config(
        R"({"auto_radiant_screenshot":"yes"})", 165.0, "PetitCoastalFishing");
    EXPECT_FALSE(val_bad.ok);
    EXPECT_EQ(val_bad.reject_code, "CONFIG_TYPE_MISMATCH");

    // 2. 鱼塘 reel_pond_cast 端到端闭环：ocr_catch_name=false 且 auto_radiant_screenshot=true，
    //    早到新图鉴/焕彩气泡触发自动截图（遮挡右下角 UID）且 harvest_counts 保持为空（独立于鱼名统计）。
    PondFixture f;
    f.ctx.debug_root = tmp.path;
    DialogueDetector dlg;
    f.ctx.dialogue = &dlg;
    f.hud.idle = false;

    const Rect bubble_roi = f.mapper.bottom_anchored_roi("bubble_interior", 0);
    f.frames.frame = Image(1280, 720, PixelFormat::BGR24, 0);
    f.frames.frame.fill_bgr(110, 150, 90);
    f.frames.frame.fill_rect_bgr({1040, 685, 220, 30}, 245, 245, 245); // UID 亮块
    f.frames.frame.fill_rect_bgr(bubble_roi, 212, 234, 236);            // 奶油气泡底色
    f.frames.frame.fill_rect_bgr({bubble_roi.x + 24, bubble_roi.y + 18, 96, 18}, 45, 45, 45); // 文字墨迹

    const Rect text_roi = f.mapper.bottom_anchored_roi("dialogue_text", 4);
    f.ocr.fn = [&](const Rect& roi) -> std::vector<OcrHit> {
        if (roi == text_roi) {
            return {OcrHit{"钓到了少见的【焕彩】锦鲤", {text_roi.x + 12, text_roi.y + 10, 180, 28}, 0.98}};
        }
        return {};
    };

    IlluminantCache illum;
    PatrolFishingResult out{};
    double last_call = 0.0;
    int escaped = 0, timeouts = 0;
    const auto outcome = detail::reel_pond_cast(
        f.ctx, pcfg.fishing, illum, out, last_call, 60.0, {480, 260}, false, "pond-rad-1", 0.0, escaped, timeouts);
    EXPECT_EQ(outcome, detail::PondReelOutcome::Caught);
    EXPECT_EQ(out.total_catches, 1);
    EXPECT_EQ(out.radiant_catches, 1);
    EXPECT_TRUE(out.harvest_counts.empty()); // 关闭鱼名统计时不写入鱼名榜，但焕彩截图独立生效！

    const fs::path shot_dir = tmp.path / "pond_shots";
    EXPECT_TRUE(fs::is_directory(shot_dir));
    int png_count = 0;
    fs::path png_file;
    for (const auto& ent : fs::directory_iterator(shot_dir)) {
        if (ent.is_regular_file() && ent.path().extension() == ".png") {
            ++png_count;
            png_file = ent.path();
        }
    }
    EXPECT_EQ(png_count, 1);
    const auto loaded_pond = load_png_file(png_file);
    EXPECT_TRUE(loaded_pond.ok());
    EXPECT_EQ(static_cast<int>(loaded_pond.value.ptr(1150, 700)[0]), 0);
}

PETIT_TEST(InlandSegmenterPostprocessAndRealOnnxFp32Int8BudgetOne) {
    // 1. 预处理契约校验：[1,3,192,320] RGB /255，严禁重复减 ImageNet 均值除方差（值域必在 [0, 1]）。
    {
        Image solid(640, 360, PixelFormat::BGR24, 0);
        solid.fill_bgr(51, 102, 204); // B=0.2, G=0.4, R=0.8
        const auto tensor = InlandSegmenterAI::preprocess_frame(solid.view());
        const std::size_t plane = static_cast<std::size_t>(InlandSegmenterAI::kInputW) *
                                  static_cast<std::size_t>(InlandSegmenterAI::kInputH);
        EXPECT_EQ(tensor.size(), 3u * plane);
        EXPECT_NEAR(tensor[0], 204.0f / 255.0f, 1e-3);
        EXPECT_NEAR(tensor[plane], 102.0f / 255.0f, 1e-3);
        EXPECT_NEAR(tensor[2u * plane], 51.0f / 255.0f, 1e-3);
    }

    // 2. 后处理门禁校验：wl_s (p1>=0.45) 严禁开运算（1px 细白线必保留）；wa_s (p2>=0.50) 做 3x3 椭圆开运算（孤立噪点必清除）。
    {
        constexpr int kGW = 32;
        constexpr int kGH = 24;
        const std::size_t plane = static_cast<std::size_t>(kGW * kGH);
        std::vector<float> logits(3u * plane, 0.0f);
        // 默认全部偏向 class 0 (land)
        for (std::size_t i = 0; i < plane; ++i) {
            logits[i] = 3.0f;
            logits[plane + i] = -2.0f;
            logits[2u * plane + i] = -2.0f;
        }
        auto set_cls = [&](int x, int y, int cls) {
            const std::size_t idx = static_cast<std::size_t>(y * kGW + x);
            logits[idx] = (cls == 0) ? 4.0f : -2.0f;
            logits[plane + idx] = (cls == 1) ? 4.0f : -2.0f;
            logits[2u * plane + idx] = (cls == 2) ? 4.0f : -2.0f;
        };
        // 1px 宽垂直细白线
        for (int y = 2; y < 20; ++y) set_cls(6, y, 1);
        // 孤立 1px 水噪点
        set_cls(12, 12, 2);
        // 成片 8x8 水域
        for (int y = 6; y < 14; ++y) {
            for (int x = 18; x < 26; ++x) {
                set_cls(x, y, 2);
            }
        }

        const auto res = InlandSegmenterAI::postprocess_logits(logits.data(), kGW, kGH, 64, 48);
        EXPECT_TRUE(res.has_value());
        EXPECT_TRUE(res->from_onnx);
        EXPECT_EQ(res->white_line_mask.width(), 64);
        EXPECT_EQ(res->white_line_mask.height(), 48);
        // 1px 细白线未被开运算抹除
        EXPECT_EQ(static_cast<int>(res->white_line_mask_small.row(10)[6]), 255);
        // 孤立 1px 水噪点被 3x3 椭圆开运算清除
        EXPECT_EQ(static_cast<int>(res->water_mask_small.row(12)[12]), 0);
        // 成片水域中心保留
        EXPECT_EQ(static_cast<int>(res->water_mask_small.row(10)[22]), 255);
        EXPECT_TRUE(res->water_px > 0);
    }

    // 3. 真实 inland_seg.onnx 与 inland_seg_int8.onnx 端到端加载推理 + budget==1 严格串行线程门禁。
#ifdef PETIT_REPO_RESOURCE_DIR
    namespace fs = std::filesystem;
    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    const fs::path fp32_path = repo_res / "model/inland/inland_seg.onnx";
    const fs::path int8_path = repo_res / "model/inland/inland_seg_int8.onnx";
    if (OrtRuntime::instance().available() && fs::is_regular_file(fp32_path) && fs::is_regular_file(int8_path)) {
        ResourceResolver resolver(repo_res, fs::path{});
        const Image sample = make_pond_water_and_white_line(1280, 720);
        const CoordMapper mapper(1280, 720);

        for (const char* pref : {"fp32", "int8"}) {
            CoastalAiBundle bundle;
            CoastalAiLoadOptions opts{};
            // 2 核设备硬封顶 <=50% -> budget == 1（即使请求 4 核仍钳位至 1），严守串行门禁！
            opts.inference = InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/4);
            opts.inland_seg_precision = pref;
            EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
            EXPECT_FALSE(bundle.allow_parallel());
            EXPECT_TRUE(bundle.inland_seg.ready());
            EXPECT_EQ(bundle.inland_seg.intra_threads(), 1);
            if (bundle.fish.ready()) {
                EXPECT_EQ(bundle.fish.intra_threads(), 1);
            }
            const auto& rep = bundle.load_report().inland_seg;
            EXPECT_TRUE(rep.ready);
            if (std::string(pref) == "fp32") {
                EXPECT_FALSE(rep.fell_back);
                EXPECT_EQ(rep.filename, std::string("inland_seg.onnx"));
            } else {
                // Android 生产运行时为 ORT 1.29.0（支持 ai.onnx.ml opset 5）；部分 Windows 系统自带旧版
                // System32/onnxruntime.dll (1.17.1) 仅支持 ai.onnx.ml opset <= 4，会自动回退至 FP32 基准文件。
                const bool old_host_opset_limit =
                    rep.fell_back && rep.fallback_reason == "ort_load_failed" &&
                    rep.load_error.find("ai.onnx.ml") != std::string::npos;
                if (old_host_opset_limit) {
                    EXPECT_EQ(rep.filename, std::string("inland_seg.onnx"));
                    EXPECT_EQ(rep.resolved, ModelPrecision::Fp32);
                } else {
                    EXPECT_FALSE(rep.fell_back);
                    EXPECT_EQ(rep.filename, std::string("inland_seg_int8.onnx"));
                    EXPECT_EQ(rep.resolved, ModelPrecision::Int8);
                }
            }

            const auto seg = bundle.inland_seg.segment(sample.view());
            EXPECT_TRUE(seg.has_value());
            EXPECT_TRUE(seg->from_onnx);
            EXPECT_EQ(seg->white_line_mask.width(), 1280);
            EXPECT_EQ(seg->white_line_mask.height(), 720);
            EXPECT_EQ(seg->water_mask.width(), 1280);
            EXPECT_EQ(seg->water_mask.height(), 720);
            EXPECT_EQ(seg->white_line_mask_small.width(), InlandSegmenterAI::kInputW);
            EXPECT_EQ(seg->white_line_mask_small.height(), InlandSegmenterAI::kInputH);
            EXPECT_TRUE(std::isfinite(seg->white_line_ratio) && seg->white_line_ratio >= 0.0 && seg->white_line_ratio <= 1.0);
            EXPECT_TRUE(std::isfinite(seg->water_ratio) && seg->water_ratio >= 0.0 && seg->water_ratio <= 1.0);

            const auto scene = detail::segment_pond_scene(sample.view(), mapper, &bundle.inland_seg, true);
            EXPECT_EQ(scene.white_line_mask.width(), 1280);
            EXPECT_EQ(scene.white_line_mask.height(), 720);
            EXPECT_FALSE(scene.water.mask_small.empty());
        }
    }
#endif
}

PETIT_TEST(SoilSandwichWhiteLineNorthCliffExclusionAndWaterErase) {
    const CoordMapper mapper(1280, 720);
    // 构造 1280x720 内陆耕土白线 + 鱼塘北岸石坎亮边场景：
    // - 绿草背景 BGR=(55, 165, 70)（Lab a* 偏负）
    // - 棕色耕土带 BGR=(52, 92, 148)（Lab a* 明显高于绿草 >= 12，L 适中）
    // - 路中白色寻路线 BGR=(236, 238, 240)（细条 10px，高 L、高顶帽、低 S）
    // - 右侧鱼塘水域 + 北岸石坎亮白边（位于水面上方 ~25px，必须被 shift(wm_b, 0, -6|-12|-16) 屏蔽！）
    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(55, 165, 70);
    // 左侧安全陆地区域：垂直耕土带 + 路中细白线（避开角色中心与 HUD）
    frame.fill_rect_bgr({450, 120, 96, 460}, 52, 92, 148);
    frame.fill_rect_bgr({494, 130, 10, 440}, 236, 238, 240);
    // 右侧鱼塘水域 (x=760..1120, y=300..500) 及紧贴水面上方的北岸石坎亮边 (y=268..282)
    frame.fill_rect_bgr({760, 300, 360, 200}, 192, 164, 92);
    frame.fill_rect_bgr({760, 250, 360, 46}, 52, 92, 148); // 北岸土壤
    frame.fill_rect_bgr({780, 268, 300, 10}, 240, 240, 240); // 水面上方 ~25px 处的石坎亮边

    Image water_mask(1280, 720, 1, 0);
    for (int y = 300; y < 500; ++y) {
        std::fill_n(water_mask.row(y) + 760, 360, std::uint8_t{255});
    }

    const Image wl_cv = extract_soil_sandwich_white_line(frame.view(), water_mask.view(), &mapper);
    EXPECT_EQ(wl_cv.width(), 1280);
    EXPECT_EQ(wl_cv.height(), 720);
    // 1. 左侧耕土夹心白线稳定检出
    const int road_hits = count_nonzero(wl_cv.view(), {485, 160, 28, 340});
    EXPECT_TRUE(road_hits >= 400);
    // 2. 北岸石坎亮边被 shift(0, -6|-12|-16) 精确排斥（0 误检）
    const int cliff_hits = count_nonzero(wl_cv.view(), {775, 260, 310, 30});
    EXPECT_EQ(cliff_hits, 0);

    // 3. 即使神经网络白线掩膜在水体内部出现伪白线，fuse_inland_white_line_mask 必按 water_mask 强制擦除水上白线！
    Image noisy_nn(1280, 720, 1, 0);
    for (int y = 340; y < 420; ++y) {
        std::fill_n(noisy_nn.row(y) + 840, 80, std::uint8_t{255}); // 水上伪白线
    }
    for (int y = 200; y < 520; ++y) {
        std::fill_n(noisy_nn.row(y) + 636, 8, std::uint8_t{255}); // 脚下真白线
    }
    const Image fused = fuse_inland_white_line_mask(frame.view(), noisy_nn.view(), water_mask.view(), &mapper);
    EXPECT_EQ(count_nonzero(fused.view(), {760, 300, 360, 200}), 0);
    EXPECT_TRUE(count_nonzero(fused.view(), {632, 220, 16, 260}) > 100);
}

PETIT_TEST(InlandPondFishLowerYNotClippedRouteBypassWaterAndLightingNorm) {
    // 1. 验证夕阳暖色与暗夜水色分类及通道变换公式精度
    {
        Image water(320, 180, 1, 255);
        Image sunset(640, 360, PixelFormat::BGR24, 0);
        sunset.fill_bgr(35, 95, 185); // B=35 < 95*0.78=74.1 && B<72 && G>=30
        const auto s_info = classify_inland_water_lighting(sunset.view(), water.view());
        EXPECT_EQ(s_info.lighting, InlandWaterLighting::WarmSunset);
        const Image s_norm = normalize_inland_water_for_fish_det(sunset.view(), s_info.lighting);
        const auto* sp = s_norm.ptr(100, 100);
        EXPECT_EQ(static_cast<int>(sp[0]), 147); // round(1.45*95 + 0.25*35)
        EXPECT_EQ(static_cast<int>(sp[1]), 124); // round(1.25*95 + 0.15*35)
        EXPECT_EQ(static_cast<int>(sp[2]), 138); // round(0.72*185 + 0.15*35)

        Image night(640, 360, PixelFormat::BGR24, 0);
        night.fill_bgr(48, 52, 38); // max(B,G,R)=52 < 88, B>=G*0.78
        const auto n_info = classify_inland_water_lighting(night.view(), water.view());
        EXPECT_EQ(n_info.lighting, InlandWaterLighting::DimNight);
        const Image n_norm = normalize_inland_water_for_fish_det(night.view(), n_info.lighting);
        const auto* np = n_norm.ptr(100, 100);
        EXPECT_EQ(static_cast<int>(np[0]), 82); // round(1.42*48 + 14)
        EXPECT_EQ(static_cast<int>(np[1]), 88); // round(1.42*52 + 14)
        EXPECT_EQ(static_cast<int>(np[2]), 68); // round(1.42*38 + 14)

        Image day(640, 360, PixelFormat::BGR24, 0);
        day.fill_bgr(185, 160, 90);
        EXPECT_EQ(classify_inland_water_lighting(day.view(), water.view()).lighting, InlandWaterLighting::Normal);
    }

    // 2. 下底 y=635 (>575) 鱼影在内陆鱼塘模式不被裁切；白线/路基排斥严格绕开 water_mask；
    //    夕阳/暗夜二次检测在 budget==1 下仅首检 0 鱼或 confirming 才补跑，并按 38px 去重。
    struct CountingPondFishEngine final : IFishInferenceEngine {
        int calls = 0;
        std::function<std::vector<FishDetection>(int)> on_call;
        bool is_loaded() const override { return true; }
        Result<RawYoloTensor> run(const std::vector<float>&, int input_w, int input_h) override {
            const int c = ++calls;
            const auto dets = on_call ? on_call(c) : std::vector<FishDetection>{};
            const double scale = std::min(static_cast<double>(input_w) / 1280.0,
                                          static_cast<double>(input_h) / 720.0);
            const double pad_x = static_cast<double>((input_w - static_cast<int>(std::lround(1280.0 * scale))) / 2);
            const double pad_y = static_cast<double>((input_h - static_cast<int>(std::lround(720.0 * scale))) / 2);
            RawYoloTensor t{};
            t.dim0 = 1;
            t.dim1 = static_cast<int>(dets.size());
            t.dim2 = 6;
            for (const auto& d : dets) {
                t.data.push_back(static_cast<float>(d.x1 * scale + pad_x));
                t.data.push_back(static_cast<float>(d.y1 * scale + pad_y));
                t.data.push_back(static_cast<float>(d.x2 * scale + pad_x));
                t.data.push_back(static_cast<float>(d.y2 * scale + pad_y));
                t.data.push_back(static_cast<float>(d.score));
                t.data.push_back(static_cast<float>(d.class_id));
            }
            return Result<RawYoloTensor>::success(std::move(t));
        }
    };

    const CoordMapper mapper(1280, 720);
    Image sunset_frame(1280, 720, PixelFormat::BGR24, 0);
    sunset_frame.fill_bgr(35, 95, 185); // 夕阳暖水色
    RiverSegmentResult rv{};
    rv.mask_small = Image(320, 180, 1, 0);
    for (int y = 60; y < 176; ++y) { // 对应 720p y=240..704，覆盖 y=635！
        std::fill_n(rv.mask_small.row(y) + 110, 110, std::uint8_t{255}); // x=440..880（避开左右下角 HUD）
    }
    rv.river_ratio = 0.20;
    rv.med_h = 40.0; // 避免触发纯 CV 暗鱼分支干扰

    // 路基排斥掩膜刻意覆盖水中鱼影 (640, 635)，验证严格绕开 water_mask 绝不误遮水中真鱼！
    Image route_excl(1280, 720, 1, 0);
    for (int y = 610; y < 660; ++y) {
        std::fill_n(route_excl.row(y) + 610, 60, std::uint8_t{255});
    }

    // 2a. 旧河钓模式切掉 y=635；内陆鱼塘模式完整保留 y=635 且不被水中 route_excl 遮盲，
    //     budget==1 首检已出鱼时跳过二次检测（calls == 1）。
    {
        auto eng = std::make_shared<CountingPondFishEngine>();
        eng->on_call = [](int) {
            return std::vector<FishDetection>{{620, 620, 660, 650, 0.88, 0}};
        };
        FishDetector det(eng);
        const auto old_river = detect_river_fish_shadows(
            sunset_frame.view(), mapper, &rv, &det, true, "all", nullptr, /*inland_pond_mode=*/false);
        EXPECT_TRUE(old_river.empty());

        eng->calls = 0;
        InlandPondFishDetectOptions opts{};
        opts.use_onnx = true;
        opts.budget_is_single_core = true;
        opts.confirming = false;
        opts.route_exclusion_mask = route_excl.view();
        const auto pond_hits = detect_inland_pond_fish_shadows(
            sunset_frame.view(), mapper, rv, nullptr, &det, opts);
        EXPECT_EQ(pond_hits.size(), std::size_t{1});
        EXPECT_NEAR(pond_hits.front().cy, 635.0, 4.0);
        EXPECT_EQ(eng->calls, 1); // budget==1 首检有鱼 -> 禁止额外跑二次检测
    }

    // 2b. budget==1 首检 0 鱼时触发二次归一化补跑（calls == 2），且 confirming 态对 38px 内重复鱼自动去重。
    {
        auto eng = std::make_shared<CountingPondFishEngine>();
        eng->on_call = [](int call_idx) -> std::vector<FishDetection> {
            if (call_idx == 1) return {};
            return {{620, 620, 660, 650, 0.85, 0}};
        };
        FishDetector det(eng);
        InlandPondFishDetectOptions opts{};
        opts.budget_is_single_core = true;
        opts.confirming = false;
        const auto rescued = detect_inland_pond_fish_shadows(
            sunset_frame.view(), mapper, rv, nullptr, &det, opts);
        EXPECT_EQ(eng->calls, 2);
        EXPECT_EQ(rescued.size(), std::size_t{1});

        eng->calls = 0;
        eng->on_call = [](int call_idx) -> std::vector<FishDetection> {
            if (call_idx == 1) return {{620, 620, 660, 650, 0.72, 0}};
            // 二次检测在 18px 偏移处复检到同一条鱼（更高置信度），应按 38px 去重合并为 1 条！
            return {{634, 624, 674, 654, 0.91, 0}};
        };
        opts.confirming = true;
        const auto deduped = detect_inland_pond_fish_shadows(
            sunset_frame.view(), mapper, rv, nullptr, &det, opts);
        EXPECT_EQ(eng->calls, 2);
        EXPECT_EQ(deduped.size(), std::size_t{1});
        EXPECT_TRUE(deduped.front().score >= 0.90);
    }
}

PETIT_TEST(PondPeninsulaIsolation180PxAndCancelHint) {
    // 1. 首段入水前陆地跨度 > 180px (720p) -> 即使远方只有单一水域无水->陆->水，也必须判半岛隔离拒绝！
    Image water(320, 180, 1, 0);
    // 远方鱼塘位于 x >= 860 (320 网格 x >= 215)，脚在 x=640：首段陆地跨度 = 220px > 180px
    for (int y = 40; y < 140; ++y) {
        std::fill_n(water.row(y) + 215, 90, std::uint8_t{255});
    }
    EXPECT_FALSE(detail::pond_has_single_shore(water.view(), {1280, 720}, {640, 360}, {940, 360}, 1.0));
    // 走近岸边后（脚在 x=740，首段陆地跨度 = 120px <= 180px）允许抛竿
    EXPECT_TRUE(detail::pond_has_single_shore(water.view(), {1280, 720}, {740, 360}, {940, 360}, 1.0));

    // 2. infer_pond_cancel_hint 依据 water_mask 质心指向右岸水域
    const auto hint_r = detail::infer_pond_cancel_hint(water.view(), {1280, 720}, {640, 360}, Point{940, 360});
    EXPECT_TRUE(hint_r.has_value());
    EXPECT_TRUE(std::cos(*hint_r) > 0.7);
}

PETIT_TEST(InlandRedWhiteBobberFourSectorWaterCapAndPlayerGuard) {
    const CoordMapper mapper(1280, 720);
    const Point feet = route_feet(mapper); // (640, 420)
    Image water(320, 180, 1, 0);
    // 水域：720p x in [720, 1080), y in [160, 560) -> 320x180 网格 x in [180, 270), y in [40, 140)
    for (int y = 40; y < 140; ++y) {
        std::fill_n(water.row(y) + 180, 90, std::uint8_t{255});
    }

    auto make_base = [] {
        Image f(1280, 720, PixelFormat::BGR24, 0);
        f.fill_bgr(55, 168, 72);
        f.fill_rect_bgr({720, 160, 360, 400}, 110, 155, 70);
        return f;
    };

    // 1. 合法四面环水红白浮漂：红顶 8x8 (64px) + 白色浮帽 8x6 (48px >= 40)，距脚 220px > 78px，四边满水 -> 检出
    {
        Image f = make_base();
        f.fill_rect_bgr({856, 356, 8, 8}, 30, 60, 230);
        f.fill_rect_bgr({856, 364, 8, 6}, 238, 240, 242);
        const auto hits = detail::find_inland_red_white_bobber(f.view(), water.view(), mapper, feet);
        EXPECT_EQ(hits.size(), std::size_t{1});
        EXPECT_NEAR(hits.front().x, 860.0, 6.0);
        EXPECT_NEAR(hits.front().y, 360.0, 6.0);
    }

    // 2. 纯红无白帽（white_px == 0 < 40，模拟岸边红花/粉袖误导）-> 严拒
    {
        Image f = make_base();
        f.fill_rect_bgr({856, 356, 8, 8}, 30, 60, 230);
        const auto hits = detail::find_inland_red_white_bobber(f.view(), water.view(), mapper, feet);
        EXPECT_TRUE(hits.empty());
    }

    // 3. 紧贴水边仅三侧有水（左侧正交扇区干地 < 0.22，即使总环水 > 0.52）-> 严拒
    {
        Image f = make_base();
        // 水左缘在 x=720，把红白浮漂贴在 x=722（左扇区几乎全为陆地 < 0.22，但上下右皆水总覆盖 > 0.55）
        f.fill_rect_bgr({720, 356, 8, 8}, 30, 60, 230);
        f.fill_rect_bgr({720, 364, 8, 6}, 238, 240, 242);
        const auto hits = detail::find_inland_red_white_bobber(f.view(), water.view(), mapper, feet);
        EXPECT_TRUE(hits.empty());
    }

    // 4. 距角色 78px 半径内（即使四周皆水且红白俱全）-> 严拒
    {
        Image full_water(320, 180, 1, 255);
        Image f = make_base();
        const Point near_player{feet.x + 50, feet.y - 10}; // dist ≈ 51px <= 78px
        f.fill_rect_bgr({near_player.x - 4, near_player.y - 4, 8, 8}, 30, 60, 230);
        f.fill_rect_bgr({near_player.x - 4, near_player.y + 4, 8, 6}, 238, 240, 242);
        const auto hits = detail::find_inland_red_white_bobber(f.view(), full_water.view(), mapper, feet);
        EXPECT_TRUE(hits.empty());
    }
}
