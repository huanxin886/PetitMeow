#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/json_lite.hpp"
#include "petit/line_route.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/pond.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/resource_resolver.hpp"

namespace {
using namespace petit;

struct PondTouch final : ITouchBackend {
    struct Event {
        char kind = 0; // 'D'=down, 'M'=move, 'U'=up, 'C'=click, 'S'=swipe
        int contact = 0;
        int x = 0;
        int y = 0;
    };
    int operations = 0;
    int clicks = 0;
    int releases = 0;
    int down_count = 0;
    std::vector<Point> click_points;
    std::vector<Event> events;
    std::function<void(int, int)> on_click;
    bool touch_down(int contact, int x, int y, int) override {
        ++down_count;
        ++operations;
        events.push_back({'D', contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        ++operations;
        events.push_back({'M', contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        ++releases;
        ++operations;
        events.push_back({'U', contact, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        ++clicks;
        ++operations;
        click_points.push_back({x, y});
        events.push_back({'C', contact, x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int x2, int y2, int, int contact, int) override {
        ++operations;
        events.push_back({'S', contact, x2, y2});
        return true;
    }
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
    EXPECT_EQ(defaults.fishing.cast_strategy, CastStrategy::V040Adaptive);
    EXPECT_NEAR(defaults.fishing.bite_timeout_s, 20.0, 1e-9);
    EXPECT_NEAR(defaults.fishing.reel_timeout_s, 60.0, 1e-9);
    EXPECT_EQ(defaults.fishing.effective_sprint_mode(), PatrolSprintMode::Off);
    EXPECT_FALSE(defaults.fishing.effective_continuous_sprint());

    const auto wide_timeout = PondFishingConfig::from_json(R"({"bite_timeout_s":40,"reel_timeout_s":120})");
    EXPECT_TRUE(wide_timeout.error.empty());
    EXPECT_NEAR(wide_timeout.fishing.bite_timeout_s, 40.0, 1e-9);
    EXPECT_NEAR(wide_timeout.fishing.reel_timeout_s, 120.0, 1e-9);
    EXPECT_EQ(PondFishingConfig::from_json(R"({"reel_timeout_s":121})").error, "invalid_pond_timeout");
    EXPECT_EQ(PondFishingConfig::from_json(R"({"bite_timeout_s":7})").error, "invalid_pond_timeout");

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
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        const auto result = run_pond_fishing(f.ctx, PondFishingConfig::from_json(R"({"auto_lock_pitch":false})"));
        EXPECT_FALSE(result.ok);
        EXPECT_EQ(result.error_code, "pond_frame_unverified");
        EXPECT_EQ(f.backend.operations, 1);
        // 双门限（>=3 拍且持续 >=1.5s，每拍重试实等 150ms）：1 初始移动帧 + 1 首未变帧 + 10 次 150ms 复验帧 = 12 帧。
        EXPECT_EQ(f.frames.calls, 12);
        EXPECT_TRUE(f.clock.time >= 1.5);
        EXPECT_EQ(f.touch.active_count(), 0);
        bool has_diag = false;
        for (const auto& l : logs) {
            if (l.find("[pond_frame_unverified]") != std::string::npos &&
                l.find("unchanged_moves=") != std::string::npos &&
                l.find("unchanged_elapsed_ms=") != std::string::npos &&
                l.find("anchor_elapsed_ms=") != std::string::npos) {
                has_diag = true;
                break;
            }
        }
        EXPECT_TRUE(has_diag);
    }
}

PETIT_TEST(PondFrameUnverifiedDualGateSlowTickResetAndDiag) {
    auto make_road_frame = [&](int width, int height, int marker_y) {
        CoordMapper m(width, height);
        Image img(width, height, 3);
        img.fill_bgr(55, 168, 72);
        const auto feet = route_feet(m);
        const double scale = m.scale();
        const int road_w = static_cast<int>(38 * scale);
        const int paint_w = static_cast<int>(4 * scale);
        img.fill_rect_bgr({feet.x - road_w, 32, 2 * road_w, height - 65}, 43, 85, 132);
        img.fill_rect_bgr({feet.x - paint_w, 42, 2 * paint_w, height - 80}, 235, 235, 235);
        if (marker_y >= 0) {
            img.fill_rect_bgr({280, marker_y, 80, 80}, 220, 60, 40);
        }
        return img;
    };

    // (a)+(b)+(c): 单拍前半段耗时 >=120ms (模拟 140ms 截帧) 时：
    //   1) 重试等待不再复用已过期 iter_start_s + 0.12 导致 0ms 连抓，两拍间隔实打实 >= 150ms + 140ms；
    //   2) 连续 3 拍未变化但时长 < 1.5s 时绝不瞬断；
    //   3) 第 5 拍画面恢复变化立即复位 unchanged_moves 与计时器；
    //   4) 之后重新持续静止达到 拍数 + 1.5s 双门限时正常触发 pond_frame_unverified 并打出诊断摘要。
    {
        PondFixture f;
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const Image base_a = make_road_frame(1280, 720, 120);
        const Image base_b = make_road_frame(1280, 720, 320);
        std::vector<double> capture_times;
        double second_stall_first_cap_t = -1.0;

        f.frames.hook = [&](int call_idx) -> Result<Image> {
            // 模拟本拍前半段截屏/处理已耗去 140ms（> 旧 120ms 预算）。
            f.clock.time += 0.14;
            capture_times.push_back(f.clock.time);
            // call 1: 初始帧（触发第 1 次移动）；
            // call 2..4: 连续 3 拍静止（unchanged_moves = 1,2,3，耗时 ~0.58s < 1.5s，严禁 3 拍瞬断）；
            // call 5: 画面恢复明显变化（base_b），复位未变化计数与计时器，随后触发第 2 次移动；
            // call >=6: 持续静止在 base_b，必须从 call 6 起重新计满 >=1.5s 才熔断。
            if (call_idx <= 4) {
                return Result<Image>::success(base_a.clone());
            }
            if (call_idx == 6) {
                second_stall_first_cap_t = f.clock.time;
            }
            return Result<Image>::success(base_b.clone());
        };

        const auto cfg = PondFishingConfig::from_json(R"({"auto_lock_pitch":false,"use_onnx":false})");
        const auto res = run_pond_fishing(f.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, "pond_frame_unverified");
        // 确认第 5 拍复位后执行了第 2 次移动（若 3 拍瞬断或未复位则 operations == 1）。
        EXPECT_EQ(f.backend.operations, 2);
        EXPECT_TRUE(capture_times.size() >= 10u);
        // 验证 call 2->3、3->4 之间每次都实打实等待了 >=150ms（叠加上 140ms 截帧耗时，间隔 >= 0.28s）。
        EXPECT_TRUE((capture_times[2] - capture_times[1]) >= 0.28);
        EXPECT_TRUE((capture_times[3] - capture_times[2]) >= 0.28);
        // 验证第二段静止从 call 6 重新计时，持续 >=1.5s 才触发熔断。
        EXPECT_TRUE(second_stall_first_cap_t > 0.0);
        EXPECT_TRUE((capture_times.back() - second_stall_first_cap_t) >= 1.49);

        bool has_full_diag = false;
        for (const auto& l : logs) {
            if (l.find("[pond_frame_unverified]") != std::string::npos &&
                l.find("unchanged_moves=") != std::string::npos &&
                l.find("unchanged_elapsed_ms=") != std::string::npos &&
                l.find("anchor_elapsed_ms=") != std::string::npos &&
                l.find("frame=1280x720") != std::string::npos &&
                l.find("sample_mad_x10=0") != std::string::npos) {
                has_full_diag = true;
                break;
            }
        }
        EXPECT_TRUE(has_full_diag);
    }

    // (d) 兜底守卫：若测试时钟完全静止不前进，达到硬上限（12 拍）仍能安全熔断不死循环。
    {
        struct FrozenClock final : IClock {
            double now_s() const override { return 10.0; }
            void sleep_s(double) override {}
        } frozen_clock;

        PondFixture f;
        f.ctx.clock = &frozen_clock;
        f.frames.frame = make_road_frame(1280, 720, -1);
        const auto cfg = PondFishingConfig::from_json(R"({"auto_lock_pitch":false,"use_onnx":false})");
        const auto res = run_pond_fishing(f.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, "pond_frame_unverified");
        EXPECT_EQ(f.backend.operations, 1);
        EXPECT_EQ(f.frames.calls, 13); // 1 初始帧 + 12 拍未变化硬上限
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

    // 3. 鱼塘抛竿后 0.15s 早咬钩：浮漂确认期并发黄钩咬钩图标监测在 < 0.25s 内直接中断浮漂等待并提竿，无需苦等 350ms + 2 轮 ONNX！
    {
        PondFixture f;
        Image bite_tpl(26, 34, 3);
        bite_tpl.fill_bgr(50, 169, 218);
        for (int y = 0; y < 34; ++y) {
            for (int x = 0; x < 26; ++x) {
                const double d = std::hypot(static_cast<double>(x - 13), static_cast<double>(y - 14));
                if (d <= 9.5) bite_tpl.set_bgr(x, y, 104, 213, 243);
            }
        }
        bite_tpl.fill_rect_bgr({14, 7, 3, 12}, 59, 88, 109);
        bite_tpl.fill_rect_bgr({9, 17, 7, 3}, 59, 88, 109);
        bite_tpl.fill_rect_bgr({8, 13, 3, 6}, 59, 88, 109);
        bite_tpl.fill_rect_bgr({12, 6, 6, 4}, 59, 88, 109);
        bite_tpl.set_bgr(15, 8, 104, 213, 243);
        EXPECT_TRUE(f.bite.set_template(bite_tpl));
        f.ctx.fish_detector = &f.fish_det;
        f.nn_engine->detections = {{763, 351, 787, 371, 0.99, 0}};
        f.hud.idle_fn = [&] { return f.backend.releases == 0; };
        f.hud.rod_fn = [&] { return f.backend.releases == 0; };
        const Image base = make_water_and_line();
        int frame_seq = 0;
        double cast_release_t = -1.0;
        double lift_t = -1.0;
        int down_at_release = 0;
        bool stop_early = false;
        f.ctx.is_stopping = [&]() { return stop_early; };
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            Image cur = base.clone();
            cur.fill_rect_bgr({515, 295, 26, 24}, (frame_seq % 2) ? 105 : 35, 96, 47);
            if (f.backend.releases >= 1) {
                if (cast_release_t < 0.0) {
                    cast_release_t = f.clock.now_s();
                    down_at_release = f.backend.down_count;
                }
                const double since_release = f.clock.now_s() - cast_release_t;
                if (since_release >= 0.15) {
                    // 在鱼钩落点上方绘制黄钩咬钩图标（不画浮漂，验证未等浮漂确认即由早咬直通提竿）
                    const int ox = 762;
                    const int oy = 310;
                    for (int y = 0; y < bite_tpl.height(); ++y) {
                        for (int x = 0; x < bite_tpl.width(); ++x) {
                            const std::uint8_t* p = bite_tpl.ptr(x, y);
                            cur.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
                        }
                    }
                }
                if (f.backend.down_count > down_at_release && lift_t < 0.0) {
                    lift_t = f.clock.now_s();
                    stop_early = true;
                }
            }
            return Result<Image>::success(std::move(cur));
        };
        const auto cfg = PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"bite_timeout_s":10,"use_onnx":true,"auto_eat":false})");
        (void)run_pond_fishing(f.ctx, cfg);
        EXPECT_TRUE(cast_release_t >= 0.0);
        EXPECT_TRUE(lift_t >= cast_release_t + 0.15);
        EXPECT_TRUE((lift_t - cast_release_t) <= 0.24);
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
            std::string(R"({"route_material":")") + material +
            R"(","custom_hsv":"0-179, 0-36, 22-104","auto_lock_pitch":false})");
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
        const auto res = run_pond_fishing(
            f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false,"auto_lock_pitch":false})"));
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
    EXPECT_TRUE(std::find(logs.begin(), logs.end(), "@@PETIT:GALLERY@@ " + s1.path.string()) != logs.end());
    EXPECT_TRUE(std::find(logs.begin(), logs.end(), "@@PETIT:GALLERY@@ " + s2.path.string()) != logs.end());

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
    // 1. 预处理契约校验：v6 升级为 [1,3,288,480] RGB /255（模型内建 ImageNet 归一化，严禁外部重复归一化）。
    EXPECT_EQ(InlandSegmenterAI::kInputW, 480);
    EXPECT_EQ(InlandSegmenterAI::kInputH, 288);
    EXPECT_EQ(InlandSegmenterAI::kNumClasses, 4);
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

    // 2a. 4 类后处理门禁校验（#578）：
    //     cls1 white_line (thr=0.42) 严禁开运算（1px 细白线必保留）；
    //     cls2 inland_water (thr=0.50) 与 cls3 tilled_soil (thr=0.45) 做 3x3 十字开运算（孤立噪点必清除）；
    //     水面区域强制擦除白线与耕土重叠。
    {
        constexpr int kGW = 32;
        constexpr int kGH = 24;
        const std::size_t plane = static_cast<std::size_t>(kGW * kGH);
        std::vector<float> logits(4u * plane, -2.0f);
        for (std::size_t i = 0; i < plane; ++i) {
            logits[i] = 3.0f; // 默认 class 0 (background)
        }
        auto set_cls = [&](int x, int y, int cls) {
            const std::size_t idx = static_cast<std::size_t>(y * kGW + x);
            for (int c = 0; c < 4; ++c) {
                logits[static_cast<std::size_t>(c) * plane + idx] = (c == cls) ? 4.0f : -2.0f;
            }
        };
        // 1px 宽垂直细白线
        for (int y = 2; y < 20; ++y) set_cls(6, y, 1);
        // 孤立 1px 水噪点 & 孤立 1px 耕土噪点
        set_cls(12, 12, 2);
        set_cls(14, 12, 3);
        // 成片 8x8 水域
        for (int y = 6; y < 14; ++y) {
            for (int x = 18; x < 26; ++x) {
                set_cls(x, y, 2);
            }
        }
        // 成片 6x6 耕种土路
        for (int y = 15; y < 21; ++y) {
            for (int x = 18; x < 24; ++x) {
                set_cls(x, y, 3);
            }
        }

        const auto res = InlandSegmenterAI::postprocess_logits(
            logits.data(), kGW, kGH, 64, 48,
            InlandSegmenterAI::kDefaultWhiteLineThr,
            InlandSegmenterAI::kDefaultWaterThr,
            4,
            InlandSegmenterAI::kDefaultSoilThr);
        EXPECT_TRUE(res.has_value());
        EXPECT_TRUE(res->from_onnx);
        EXPECT_EQ(res->num_classes, 4);
        EXPECT_EQ(res->white_line_mask.width(), 64);
        EXPECT_EQ(res->white_line_mask.height(), 48);
        EXPECT_EQ(res->soil_mask.width(), 64);
        EXPECT_EQ(res->soil_mask.height(), 48);
        EXPECT_EQ(static_cast<int>(res->white_line_mask_small.row(10)[6]), 255);
        EXPECT_EQ(static_cast<int>(res->water_mask_small.row(12)[12]), 0);
        EXPECT_EQ(static_cast<int>(res->soil_mask_small.row(12)[14]), 0);
        EXPECT_EQ(static_cast<int>(res->water_mask_small.row(10)[22]), 255);
        EXPECT_EQ(static_cast<int>(res->soil_mask_small.row(18)[20]), 255);
        EXPECT_TRUE(res->water_px > 0);
        EXPECT_TRUE(res->soil_px > 0);
        EXPECT_TRUE(res->white_line_px > 0);
        EXPECT_TRUE(res->soil_ratio > 0.0);
    }

    // 2b. 3 类旧模型后处理向后兼容校验（num_classes=3 时 soil_mask 保持为空）。
    {
        constexpr int kGW = 16;
        constexpr int kGH = 12;
        const std::size_t plane = static_cast<std::size_t>(kGW * kGH);
        std::vector<float> logits(3u * plane, -2.0f);
        for (std::size_t i = 0; i < plane; ++i) logits[i] = 3.0f;
        for (int y = 2; y < 10; ++y) {
            const std::size_t idx = static_cast<std::size_t>(y * kGW + 4);
            logits[idx] = -2.0f;
            logits[plane + idx] = 4.0f;
        }
        const auto res3 = InlandSegmenterAI::postprocess_logits(
            logits.data(), kGW, kGH, 32, 24,
            InlandSegmenterAI::kDefaultWhiteLineThr,
            InlandSegmenterAI::kDefaultWaterThr,
            3,
            InlandSegmenterAI::kDefaultSoilThr);
        EXPECT_TRUE(res3.has_value());
        EXPECT_EQ(res3->num_classes, 3);
        EXPECT_TRUE(res3->soil_mask.empty());
        EXPECT_EQ(res3->soil_px, 0);
        EXPECT_EQ(static_cast<int>(res3->white_line_mask_small.row(5)[4]), 255);
    }

    // 3. 真实 4 类默认 v7 inland_seg_v7.onnx 与 inland_seg_v7_int8.onnx 端到端加载推理 + budget==1 严格串行线程门禁。
#ifdef PETIT_REPO_RESOURCE_DIR
    namespace fs = std::filesystem;
    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    const fs::path fp32_path = repo_res / "model/inland/inland_seg_v7.onnx";
    const fs::path int8_path = repo_res / "model/inland/inland_seg_v7_int8.onnx";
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
            EXPECT_EQ(bundle.active_inland_version(), std::string("v7"));
            EXPECT_EQ(bundle.inland_seg.intra_threads(), 1);
            if (bundle.fish.ready()) {
                EXPECT_EQ(bundle.fish.intra_threads(), 1);
            }
            const auto& rep = bundle.load_report().inland_seg;
            EXPECT_TRUE(rep.ready);
            if (std::string(pref) == "fp32") {
                EXPECT_FALSE(rep.fell_back);
                EXPECT_EQ(rep.filename, std::string("inland_seg_v7.onnx"));
            } else {
                const bool old_host_opset_limit =
                    rep.fell_back && rep.fallback_reason == "ort_load_failed" &&
                    rep.load_error.find("ai.onnx.ml") != std::string::npos;
                if (old_host_opset_limit) {
                    EXPECT_EQ(rep.filename, std::string("inland_seg_v7.onnx"));
                    EXPECT_EQ(rep.resolved, ModelPrecision::Fp32);
                } else {
                    EXPECT_FALSE(rep.fell_back);
                    EXPECT_EQ(rep.filename, std::string("inland_seg_v7_int8.onnx"));
                    EXPECT_EQ(rep.resolved, ModelPrecision::Int8);
                }
            }

            const auto seg = bundle.inland_seg.segment(sample.view());
            EXPECT_TRUE(seg.has_value());
            EXPECT_TRUE(seg->from_onnx);
            EXPECT_EQ(seg->num_classes, 4);
            EXPECT_EQ(seg->white_line_mask.width(), 1280);
            EXPECT_EQ(seg->white_line_mask.height(), 720);
            EXPECT_EQ(seg->water_mask.width(), 1280);
            EXPECT_EQ(seg->water_mask.height(), 720);
            EXPECT_EQ(seg->soil_mask.width(), 1280);
            EXPECT_EQ(seg->soil_mask.height(), 720);
            EXPECT_EQ(seg->white_line_mask_small.width(), InlandSegmenterAI::kInputW);
            EXPECT_EQ(seg->white_line_mask_small.height(), InlandSegmenterAI::kInputH);
            EXPECT_EQ(seg->soil_mask_small.width(), InlandSegmenterAI::kInputW);
            EXPECT_EQ(seg->soil_mask_small.height(), InlandSegmenterAI::kInputH);
            EXPECT_TRUE(std::isfinite(seg->white_line_ratio) && seg->white_line_ratio >= 0.0 && seg->white_line_ratio <= 1.0);
            EXPECT_TRUE(std::isfinite(seg->water_ratio) && seg->water_ratio >= 0.0 && seg->water_ratio <= 1.0);
            EXPECT_TRUE(std::isfinite(seg->soil_ratio) && seg->soil_ratio >= 0.0 && seg->soil_ratio <= 1.0);

            const auto scene = detail::segment_pond_scene(sample.view(), mapper, &bundle.inland_seg, true);
            EXPECT_EQ(scene.white_line_mask.width(), 1280);
            EXPECT_EQ(scene.white_line_mask.height(), 720);
            EXPECT_EQ(scene.soil_mask.width(), 1280);
            EXPECT_EQ(scene.soil_mask.height(), 720);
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

PETIT_TEST(PondInlandV6SoilGuidedNeuralGateBottomFirstAndLateralShore) {
    const CoordMapper mapper(1280, 720);

    // 1. 4 类耕土引导白线提取（#578）：神经 soil_mask 走廊内白线检出，走廊外木桥/亮板被彻底排除。
    {
        Image frame(1280, 720, PixelFormat::BGR24, 0);
        frame.fill_bgr(55, 165, 70);
        // 左侧耕土带 + 细白线
        frame.fill_rect_bgr({250, 140, 86, 440}, 52, 92, 148);
        frame.fill_rect_bgr({288, 155, 10, 410}, 235, 237, 240);
        // 右侧草地上的孤立白色木桥板（不在耕土掩膜内）
        frame.fill_rect_bgr({900, 180, 12, 320}, 235, 237, 240);

        Image soil(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 140; y < 580; ++y) {
            std::fill_n(soil.row(y) + 250, 86, std::uint8_t{255});
        }
        const Image guided = extract_soil_guided_white_line(frame.view(), soil.view(), {}, {}, &mapper);
        int left_hits = 0;
        int right_bridge_hits = 0;
        for (int y = 160; y < 560; ++y) {
            const auto* row = guided.row(y);
            for (int x = 280; x < 305; ++x) left_hits += (row[x] != 0);
            for (int x = 890; x < 925; ++x) right_bridge_hits += (row[x] != 0);
        }
        EXPECT_TRUE(left_hits >= 400);
        EXPECT_EQ(right_bridge_hits, 0);

        // 2. 神经白线为空且无土壤掩膜时，fuse_inland_white_line_mask 停止盲目按位或 CV 顶帽（木桥不被引入）。
        Image empty_nn(1280, 720, PixelFormat::Gray8, 0);
        const Image fused_empty = fuse_inland_white_line_mask(
            frame.view(), empty_nn.view(), {}, &mapper, /*include_soil_sandwich=*/true, {});
        int bridge_after_fuse = 0;
        for (int y = 180; y < 500; ++y) {
            for (int x = 890; x < 925; ++x) bridge_after_fuse += (fused_empty.row(y)[x] != 0);
        }
        EXPECT_EQ(bridge_after_fuse, 0);
    }

    // 3. 神经白线种子门控（33x33 椭圆晕圈）：紧邻神经种子的 CV 续段保留，远端孤立假条丢弃。
    {
        Image nn(240, 160, PixelFormat::Gray8, 0);
        Image cv(240, 160, PixelFormat::Gray8, 0);
        for (int y = 20; y < 100; ++y) {
            std::fill_n(nn.row(y) + 40, 8, std::uint8_t{255}); // 640px >= 200
        }
        // 与神经种子相连/紧邻的 CV 拐弯续段（在 33x33 晕圈内）
        for (int y = 95; y < 120; ++y) {
            std::fill_n(cv.row(y) + 44, 30, std::uint8_t{255});
        }
        // 远端孤立 CV 假条（x=190）
        for (int y = 30; y < 110; ++y) {
            std::fill_n(cv.row(y) + 190, 10, std::uint8_t{255});
        }
        const Image gated = gate_cv_components_by_neural_seed(cv.view(), nn.view());
        EXPECT_EQ(static_cast<int>(gated.row(110)[60]), 255);
        EXPECT_EQ(static_cast<int>(gated.row(70)[195]), 0);
    }

    // 4. 自下而上鱼序（INLAND_BOTTOM_FIRST_Y_WEIGHT = 1.5）：距脚相近时底部鱼影必排在上方鱼影之前。
    {
        EXPECT_NEAR(kInlandBottomFirstYWeight, 1.5, 1e-6);
        FishShadow top_fish{};
        top_fish.cx = 760;
        top_fish.cy = 240; // y 更靠上（距脚约 216px）
        top_fish.score = 0.90;
        FishShadow bottom_fish{};
        bottom_fish.cx = 770;
        bottom_fish.cy = 580; // y 更靠下（距脚约 206px，优先先钓防前推滑出视野）
        bottom_fish.score = 0.85;
        std::vector<FishShadow> list{top_fish, bottom_fish};
        sort_inland_fish_shadows(list, {640, 420}, "all", 1.0);
        EXPECT_EQ(list.front().cy, 580);
    }

    // 5. 侧方靠鱼纯横移（#578）：侧方鱼（dx=-180, dy=-140）仅向左横移不前推；正前方远鱼才前推。
    {
        const auto lateral = detail::choose_pond_shore_approach({640, 420}, {460, 280}, 1.0);
        EXPECT_TRUE(lateral.left);
        EXPECT_FALSE(lateral.right);
        EXPECT_FALSE(lateral.forward);

        const auto far_front = detail::choose_pond_shore_approach({640, 420}, {650, 210}, 1.0);
        EXPECT_TRUE(far_front.forward);
        EXPECT_FALSE(far_front.left);
        EXPECT_FALSE(far_front.right);
    }
}

PETIT_TEST(PondDeadEndThreeTicksPivotLockAndOfftrackReacquire) {
    // 1. 拐弯单调转向锁（_pivot_cum_dx）：85° 水平线翻转在预算内防震荡，|bearing|<75° Z 字弯立即解锁换向。
    {
        detail::PondPivotLockState lock{};
        const double d1 = lock.resolve_yaw_dx(86.0, 220.0);
        EXPECT_TRUE(d1 > 0.0);
        EXPECT_EQ(lock.lock_sign, 1);
        // 下一帧对称水平线抖到 -85°：预算内（cum_dx=220<700, ticks<=5）保持 +1 单调不来回抽搐
        const double d2 = lock.resolve_yaw_dx(-85.0, -200.0);
        EXPECT_TRUE(d2 >= 160.0);
        EXPECT_EQ(lock.lock_sign, 1);
        // Z 字弯或过冲到 -55°（|bearing| < 75°）：立即解锁换向为左转，绝不强转 180°！
        const double d3 = lock.resolve_yaw_dx(-55.0, -180.0);
        EXPECT_TRUE(d3 < 0.0);
        EXPECT_EQ(lock.lock_sign, -1);
        // 回正至 <= 38° 解锁
        lock.maybe_unlock_aligned(32.0);
        EXPECT_EQ(lock.lock_sign, 0);
        EXPECT_NEAR(lock.cum_dx, 0.0, 1e-6);
    }

    // 2. 拐弯冲出草地脱线重获（check_offtrack_reacquire）严格区分真死路与冲出 90° 弯草地。
    {
        const CoordMapper mapper(1280, 720);
        const Point feet = route_feet(mapper); // (640, 420)
        // 2a. 真死路：脚下短窄竖尾（dmin < 85px, bw = 12px < 180px）-> 严拒重获
        Image dead_end(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 410; y < 560; ++y) {
            std::fill_n(dead_end.row(y) + feet.x - 6, 12, std::uint8_t{255});
        }
        EXPECT_FALSE(check_offtrack_reacquire(dead_end.view(), feet, 1.0, -VirtualJoystick::kPi / 2.0, 0, &mapper)
                         .has_value());

        // 2b. 拐弯冲出草地：角色冲到弯外，主白线位于脚下方 140px 处并向右横向延伸 320px（bw >= 180px）
        Image overshot(1280, 720, PixelFormat::Gray8, 0);
        for (int y = feet.y + 135; y < feet.y + 149; ++y) {
            std::fill_n(overshot.row(y) + feet.x - 20, 320, std::uint8_t{255});
        }
        const auto plan = check_offtrack_reacquire(
            overshot.view(), feet, 1.0, -VirtualJoystick::kPi / 2.0, 0, &mapper);
        EXPECT_TRUE(plan.has_value());
        EXPECT_TRUE(plan->found);
        EXPECT_EQ(plan->side_sign, 1);
        EXPECT_TRUE(plan->reach_px >= 180.0);
    }

    // 3. DEAD_END_CONFIRM_TICKS == 3 端到端确认：2 帧 End 后恢复 Follow 不误停；连续 3 帧 End 才停步完成。
    {
        EXPECT_EQ(kPondDeadEndConfirmTicks, 3);
        PondFixture f;
        const Point feet = route_feet(f.mapper);
        auto make_line_frame = [&](bool show_ahead, int step_tag) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(55, 168, 72);
            const int y0 = show_ahead ? 40 : (feet.y - 4);
            img.fill_rect_bgr({feet.x - 38, y0, 76, 680 - y0}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 5, y0, 10, 680 - y0}, 235, 235, 235);
            img.fill_rect_bgr({320, 140 + (step_tag % 6) * 40, 18, 18}, 145, 150, 155);
            return img;
        };
        f.frames.hook = [&](int call_idx) -> Result<Image> {
            // 帧 1: Follow 推进 1 步；帧 2-3: 仅 2 帧 End（抖动）；帧 4: 恢复 Follow 再推 1 步；
            // 帧 5-7: 连续 3 帧 End -> 确认真死路正常停步！
            const bool ahead = (call_idx == 1 || call_idx == 4);
            return Result<Image>::success(make_line_frame(ahead, call_idx));
        };
        const auto res = run_pond_fishing(
            f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false,"auto_lock_pitch":false})"));
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.message, std::string("白线/铺路尽头，已停步"));
        EXPECT_EQ(f.backend.operations, 2);
    }
}

PETIT_TEST(PondBlurredModalOcclusionRecoveryAndSprintOption) {
    // 1. #547 模糊月卡/季卡遮挡判定：工具栏弱可见(idle=true) 但钓竿消失(rod=false)。
    {
        PondFixture f;
        Image img = make_pond_water_and_white_line();
        f.hud.idle = true;
        f.hud.rod = true;
        EXPECT_FALSE(detail::is_blurred_rod_occluded(f.hud, img.view(), f.mapper));
        f.hud.rod = false;
        EXPECT_TRUE(detail::is_blurred_rod_occluded(f.hud, img.view(), f.mapper));
        f.hud.idle = false;
        EXPECT_FALSE(detail::is_blurred_rod_occluded(f.hud, img.view(), f.mapper));
    }

    // 2. #547 模糊遮挡连续 3 帧触发移动端角标「跳过」安全关闭（<= kMaxLostFrames，抢在丢线熔断前介入），
    //    冷却期内不重复触发 OCR，连续 12 帧未知遮挡收敛 OverlayBlocked。
    {
        struct SkipButtonOcr final : IOcrProvider {
            bool show_skip = true;
            int calls = 0;
            std::vector<OcrHit> recognize(const ImageView&, const Rect& roi) override {
                ++calls;
                if (!show_skip) return {};
                // 仅在右上角跳过 ROI 命中「跳过」
                if (roi.x >= 900 && roi.y <= 120) {
                    return {{"跳过", {1180, 36, 70, 34}, 0.96}};
                }
                return {};
            }
        };
        PondFixture f;
        SkipButtonOcr ocr;
        f.ctx.ocr = &ocr;
        VirtualJoystick stick(f.touch, f.mapper, f.clock);
        detail::PondPopupGuardState state{};
        state.last_call_check_s = f.clock.now_s();
        Image img = make_pond_water_and_white_line();
        f.hud.idle = true;
        f.hud.rod = false;

        // 前 2 帧积累 streak 而不误点，第 3 帧命中跳过按钮并安全点击返回 Continue
        EXPECT_EQ(kPondBlurredRodOccludedTicks, 3);
        for (int i = 0; i < 2; ++i) {
            EXPECT_EQ(detail::guard_pond_patrol_overlay(f.ctx, stick, img.view(), state, true),
                      detail::PondPopupGuardOutcome::Ok);
        }
        EXPECT_EQ(f.backend.operations, 0);
        EXPECT_EQ(detail::guard_pond_patrol_overlay(f.ctx, stick, img.view(), state, true),
                  detail::PondPopupGuardOutcome::Continue);
        EXPECT_EQ(f.backend.operations, 1);
        EXPECT_EQ(state.blurred_rod_occluded_streak, 0);

        // 冷却期节流验证：无按钮恢复失败进入 8s 冷却后，冷却期内再次 3 帧模糊遮挡绝不重复 OCR
        ocr.show_skip = false;
        state.last_call_check_s = f.clock.now_s() + 100.0; // 屏蔽来电 OCR 干扰计数
        for (int i = 0; i < 3; ++i) {
            EXPECT_EQ(detail::guard_pond_patrol_overlay(f.ctx, stick, img.view(), state, true),
                      detail::PondPopupGuardOutcome::Ok);
        }
        const int calls_after_miss = ocr.calls;
        EXPECT_TRUE(calls_after_miss > 0);
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(detail::guard_pond_patrol_overlay(f.ctx, stick, img.view(), state, true),
                      detail::PondPopupGuardOutcome::Ok);
        }
        EXPECT_EQ(ocr.calls, calls_after_miss);

        // 连续 12 帧未知全屏遮挡（idle=false 且无跳过钮）收敛至 OverlayBlocked
        f.hud.idle = false;
        detail::PondPopupGuardOutcome last = detail::PondPopupGuardOutcome::Ok;
        for (int i = 0; i < 12; ++i) {
            last = detail::guard_pond_patrol_overlay(f.ctx, stick, img.view(), state, true);
        }
        EXPECT_EQ(last, detail::PondPopupGuardOutcome::OverlayBlocked);
    }

    // 2b. #547 端到端回归：run_pond_fishing 确认持竿（rod_seen_once=true）后突现模糊月卡遮挡帧
    //     （idle=true, rod=false 且白线被整屏遮挡 + 右上角「跳过」），必须在第 3 帧抢先点击关闭并继续巡逻，不误报 pond_route_lost！
    {
        PondFixture f;
        const Point feet = route_feet(f.mapper);
        bool modal_active = false;
        int skip_clicks = 0;
        PondOcr ocr;
        ocr.fn = [&](const Rect& roi) -> std::vector<OcrHit> {
            if (!modal_active) return {};
            if (roi.x >= 900 && roi.y <= 120) {
                return {{"跳过", {1180, 36, 70, 34}, 0.96}};
            }
            return {};
        };
        f.ctx.ocr = &ocr;
        f.backend.on_click = [&](int x, int y) {
            if (modal_active && x >= 1150 && x <= 1265 && y >= 20 && y <= 85) {
                modal_active = false;
                ++skip_clicks;
            }
        };
        f.hud.idle_fn = [&]() { return true; };
        f.hud.rod_fn = [&]() { return !modal_active; };

        auto make_clean_road = [&](int step_tag) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(55, 168, 72);
            img.fill_rect_bgr({feet.x - 38, 40, 76, 640}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 5, 40, 10, 640}, 235, 235, 235);
            img.fill_rect_bgr({320, 140 + (step_tag % 6) * 40, 18, 18}, 145, 150, 155);
            return img;
        };
        auto make_blurred_modal = [&](int step_tag) {
            // 模糊月卡半透明暗罩完全盖住白线 -> observe_route 返回 Lost
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(90, 92, 95);
            img.fill_rect_bgr({300, 160 + (step_tag % 5) * 35, 24, 24}, 130, 132, 135);
            return img;
        };

        f.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx == 2) {
                modal_active = true;
            }
            if (call_idx >= 7) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(modal_active ? make_blurred_modal(call_idx) : make_clean_road(call_idx));
        };
        const auto res = run_pond_fishing(f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.error_code.empty());
        EXPECT_EQ(skip_clicks, 1);
        EXPECT_FALSE(modal_active);
    }

    // 3. #507 鱼塘疾跑开关配置校验与移动端多指触控时序闭环：
    //    - contact 0 左摇杆满推在先，contact 2 sprint_button 点按在后（且持杆不抬 + 补发 contact 0 MOVE 保活）；
    //    - 同持杆代次未亮黄光点按严格封顶 <= 2 次；
    //    - 已亮黄光时 0 次点击 sprint_button；关闭开关时 0 次点击 sprint_button。
    {
        const auto def_cfg = PondFishingConfig::from_json("{}");
        EXPECT_TRUE(def_cfg.error.empty());
        EXPECT_TRUE(def_cfg.enable_sprint);
        EXPECT_TRUE(def_cfg.fishing.enable_sprint);

        const auto on_cfg = PondFishingConfig::from_json(R"({"enable_sprint":true,"patrol_minutes":5,"use_onnx":false})");
        EXPECT_TRUE(on_cfg.error.empty());
        EXPECT_TRUE(on_cfg.enable_sprint);
        EXPECT_TRUE(on_cfg.fishing.enable_sprint);
        // 即使 enable_sprint=true，海岸遗留 sprint_mode 仍保持 Off（[M-02]）
        EXPECT_EQ(on_cfg.fishing.effective_sprint_mode(), PatrolSprintMode::Off);

        const auto bad_cfg = PondFishingConfig::from_json(R"({"enable_sprint":"yes"})");
        EXPECT_EQ(bad_cfg.error, std::string("invalid_enable_sprint"));

        auto make_moving_road = [](const CoordMapper& mapper, int step_tag, bool with_yellow_glow) {
            const Point feet = route_feet(mapper);
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(55, 168, 72);
            img.fill_rect_bgr({feet.x - 38, 40, 76, 640}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 5, 40, 10, 640}, 235, 235, 235);
            // 随步移动的多纹理块保证帧刷新与 VO 进展
            img.fill_rect_bgr({260, 120 + (step_tag % 8) * 35, 36, 36}, 145, 155, 165);
            img.fill_rect_bgr({340, 180 + (step_tag % 8) * 35, 28, 28}, 185, 175, 125);
            if (with_yellow_glow) {
                const Point sp = mapper.point("sprint_button");
                for (int y = sp.y - 60; y <= sp.y + 60; ++y) {
                    if (y < 0 || y >= img.height()) continue;
                    for (int x = sp.x - 60; x <= sp.x + 60; ++x) {
                        if (x < 0 || x >= img.width()) continue;
                        const double r = std::hypot(static_cast<double>(x - sp.x), static_cast<double>(y - sp.y));
                        auto* p = img.ptr(x, y);
                        if (r <= 29.0) {
                            p[0] = 45; p[1] = 45; p[2] = 45;
                        } else if (r >= 31.0 && r <= 46.0) {
                            p[0] = 30; p[1] = 235; p[2] = 250; // 亮金疾跑光波环 r∈[31,46]
                        }
                    }
                }
            }
            return img;
        };

        // 3a. 开启 enable_sprint（无黄光）：contact 0 满推在先，contact 2 点按在后且保活左指，同代次暗点 <= 2
        {
            PondFixture f;
            TouchGuard multi_touch(f.backend, capability_for_backend(BackendMode::Shizuku));
            f.ctx.touch = &multi_touch;
            f.frames.hook = [&](int call_idx) -> Result<Image> {
                if (call_idx >= 18) {
                    f.clock.time += 1200.0;
                }
                return Result<Image>::success(make_moving_road(f.mapper, call_idx, /*with_yellow_glow=*/false));
            };
            const auto res = run_pond_fishing(f.ctx, on_cfg);
            EXPECT_TRUE(res.ok);
            int first_c0_down = -1;
            int first_c0_move = -1;
            int first_c2_down = -1;
            int first_c2_up = -1;
            int c2_down_count = 0;
            bool c0_up_before_first_c2 = false;
            bool c0_keepalive_move_after_c2_up = false;
            for (int i = 0; i < static_cast<int>(f.backend.events.size()); ++i) {
                const auto& ev = f.backend.events[static_cast<std::size_t>(i)];
                if (ev.contact == 0 && ev.kind == 'D' && first_c0_down < 0) first_c0_down = i;
                if (ev.contact == 0 && ev.kind == 'M' && first_c0_move < 0) first_c0_move = i;
                if (ev.contact == 2 && ev.kind == 'D') {
                    ++c2_down_count;
                    if (first_c2_down < 0) first_c2_down = i;
                }
                if (ev.contact == 2 && ev.kind == 'U' && first_c2_up < 0) first_c2_up = i;
                if (ev.contact == 0 && ev.kind == 'U' && first_c2_down < 0) c0_up_before_first_c2 = true;
                if (first_c2_up >= 0 && i == first_c2_up + 1 && ev.contact == 0 && ev.kind == 'M') {
                    c0_keepalive_move_after_c2_up = true;
                }
            }
            EXPECT_TRUE(first_c0_down >= 0);
            EXPECT_TRUE(first_c0_move > first_c0_down);
            EXPECT_TRUE(first_c2_down > first_c0_move);
            EXPECT_FALSE(c0_up_before_first_c2);
            EXPECT_TRUE(c0_keepalive_move_after_c2_up);
            EXPECT_TRUE(c2_down_count >= 1 && c2_down_count <= 2);
        }

        // 3b. 开启 enable_sprint 且已亮黄色疾跑光环：视觉闭环确认疾跑中，contact 2 点击严格为 0
        {
            PondFixture f;
            TouchGuard multi_touch(f.backend, capability_for_backend(BackendMode::Shizuku));
            f.ctx.touch = &multi_touch;
            const Image glow_probe = make_moving_road(f.mapper, 1, /*with_yellow_glow=*/true);
            EXPECT_TRUE(detect_is_sprinting(glow_probe.view(), f.mapper));
            f.frames.hook = [&](int call_idx) -> Result<Image> {
                if (call_idx >= 8) {
                    f.clock.time += 1200.0;
                }
                return Result<Image>::success(make_moving_road(f.mapper, call_idx, /*with_yellow_glow=*/true));
            };
            const auto res = run_pond_fishing(f.ctx, on_cfg);
            EXPECT_TRUE(res.ok);
            int c2_down_count = 0;
            for (const auto& ev : f.backend.events) {
                if (ev.contact == 2 && ev.kind == 'D') ++c2_down_count;
            }
            EXPECT_EQ(c2_down_count, 0);
        }

        // 3c. 关闭 enable_sprint（默认）：即使多指直道推进也绝不点按 contact 2 sprint_button
        {
            PondFixture f;
            TouchGuard multi_touch(f.backend, capability_for_backend(BackendMode::Shizuku));
            f.ctx.touch = &multi_touch;
            f.frames.hook = [&](int call_idx) -> Result<Image> {
                if (call_idx >= 6) {
                    f.clock.time += 1200.0;
                }
                return Result<Image>::success(make_moving_road(f.mapper, call_idx, /*with_yellow_glow=*/false));
            };
            const auto off_cfg = PondFishingConfig::from_json(R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");
            const auto res = run_pond_fishing(f.ctx, off_cfg);
            EXPECT_TRUE(res.ok);
            int c2_down_count = 0;
            for (const auto& ev : f.backend.events) {
                if (ev.contact == 2 && ev.kind == 'D') ++c2_down_count;
            }
            EXPECT_EQ(c2_down_count, 0);
        }

        // 3d. [NF-01] 回归：首帧见候选鱼影但 confirm 复核帧鱼影消失 -> 走 after = std::move(confirm) 后释放 after = {}，
        //     随后 enable_sprint=true 读取 before_step.view() 识别疾跑黄光（零悬垂视图 UAF，不误点 contact 2）。
        {
            PondFixture f;
            TouchGuard multi_touch(f.backend, capability_for_backend(BackendMode::Shizuku));
            f.ctx.touch = &multi_touch;
            auto make_pond_water_and_road = [&](int call_idx, bool draw_transient_fish, bool with_yellow_glow) {
                Image img = make_moving_road(f.mapper, call_idx, with_yellow_glow);
                // 右侧添加足够大且深青的鱼塘水面以触发 pond_fish 检测
                img.fill_rect_bgr({720, 120, 420, 360}, 168, 128, 38);
                if (draw_transient_fish) {
                    img.fill_rect_bgr({880, 260, 48, 28}, 95, 55, 14);
                }
                return img;
            };
            f.frames.hook = [&](int call_idx) -> Result<Image> {
                if (call_idx >= 10) {
                    f.clock.time += 1200.0;
                }
                // 奇数帧短暂出现候选鱼影，紧随其后的 confirm 帧鱼影消失且带疾跑黄光 -> 必走 after = std::move(confirm) + after = {} 分支
                const bool transient_fish = (call_idx % 2 == 1);
                return Result<Image>::success(
                    make_pond_water_and_road(call_idx, transient_fish, /*with_yellow_glow=*/true));
            };
            const auto res = run_pond_fishing(f.ctx, on_cfg);
            EXPECT_TRUE(res.ok);
            int c2_down_count = 0;
            for (const auto& ev : f.backend.events) {
                if (ev.contact == 2 && ev.kind == 'D') ++c2_down_count;
            }
            EXPECT_EQ(c2_down_count, 0);
        }
    }
}

PETIT_TEST(PondLineModelConfigAndV4LazyResolution) {
    // 1. M2 彻底收口为现役主力 v7：历史 v6 / v4 配置键自动兼容归一至 v7，严格拒绝非法模型名与非字符串。
    {
        const auto def = PondFishingConfig::from_json("{}");
        EXPECT_TRUE(def.error.empty());
        EXPECT_EQ(def.line_model, std::string("v7"));

        const auto v7 = PondFishingConfig::from_json(R"({"line_model":"V7"})");
        EXPECT_TRUE(v7.error.empty());
        EXPECT_EQ(v7.line_model, std::string("v7"));

        const auto v4 = PondFishingConfig::from_json(R"({"line_model":"V4"})");
        EXPECT_TRUE(v4.error.empty());
        EXPECT_EQ(v4.line_model, std::string("v7"));

        const auto v6 = PondFishingConfig::from_json(R"({"line_model":"v6"})");
        EXPECT_TRUE(v6.error.empty());
        EXPECT_EQ(v6.line_model, std::string("v7"));

        const auto bad_val = PondFishingConfig::from_json(R"({"line_model":"v3"})");
        EXPECT_EQ(bad_val.error, std::string("invalid_line_model"));

        const auto bad_type = PondFishingConfig::from_json(R"({"line_model":4})");
        EXPECT_EQ(bad_type.error, std::string("invalid_line_model"));
    }

    // 2. 预处理重载按指定尺寸精确输出 NCHW 张量尺寸（v7 默认 480x288 与显式 320x192 覆盖）。
    {
        Image solid(640, 360, PixelFormat::BGR24, 0);
        solid.fill_bgr(51, 102, 204);
        const auto tensor = InlandSegmenterAI::preprocess_frame(solid.view(), 320, 192);
        const std::size_t plane = static_cast<std::size_t>(320) * static_cast<std::size_t>(192);
        EXPECT_EQ(tensor.size(), 3u * plane);
        const auto tensor_v7 = InlandSegmenterAI::preprocess_frame(
            solid.view(), InlandSegmenterAI::kInputW, InlandSegmenterAI::kInputH);
        const std::size_t plane_v7 = static_cast<std::size_t>(InlandSegmenterAI::kInputW) *
                                     static_cast<std::size_t>(InlandSegmenterAI::kInputH);
        EXPECT_EQ(tensor_v7.size(), 3u * plane_v7);
    }
}

// 回归 (#613)：红白浮漂邻域颜色一致性门禁保留真水面浮漂，拒绝被草地/岸边衣物包围的伪浮漂。
PETIT_TEST(PondRedWhiteBobberWaterColorNeighborhoodGate) {
    CoordMapper mapper(1280, 720);
    const Point feet = mapper.point("player_feet");

    // 构造蓝绿水域背景 + 全水域掩膜。
    Image water_mask(1280, 720, PixelFormat::Gray8, 255);
    auto make_bobber_frame = [&](bool shore_clutter_around_bobber) {
        Image frame(1280, 720, PixelFormat::BGR24, 0);
        frame.fill_bgr(165, 130, 50); // 水面蓝绿 BGR
        const Point bp{820, 320};
        if (shore_clutter_around_bobber) {
            // 模拟镜头偏转导致掩膜偏水，但浮漂周围 113x113 实际为亮黄绿岸边草地/服饰。
            for (int dy = -60; dy <= 60; ++dy) {
                for (int dx = -60; dx <= 60; ++dx) {
                    auto* p = frame.ptr(bp.x + dx, bp.y + dy);
                    p[0] = 40;
                    p[1] = 210;
                    p[2] = 195;
                }
            }
        }
        // 白色浮帽（~120px）+ 红色浮身（~120px）
        for (int dy = -12; dy <= -2; ++dy) {
            for (int dx = -6; dx <= 6; ++dx) {
                auto* p = frame.ptr(bp.x + dx, bp.y + dy);
                p[0] = 240;
                p[1] = 240;
                p[2] = 245;
            }
        }
        for (int dy = 0; dy <= 10; ++dy) {
            for (int dx = -5; dx <= 5; ++dx) {
                auto* p = frame.ptr(bp.x + dx, bp.y + dy);
                p[0] = 35;
                p[1] = 40;
                p[2] = 225;
            }
        }
        return frame;
    };

    const Image clean_water = make_bobber_frame(false);
    const auto ok_hits = detail::find_inland_red_white_bobber(
        clean_water.view(), water_mask.view(), mapper, feet, Point{820, 320}, 120.0);
    EXPECT_EQ(ok_hits.size(), 1u);

    const Image shore_fake = make_bobber_frame(true);
    const auto rej_hits = detail::find_inland_red_white_bobber(
        shore_fake.view(), water_mask.view(), mapper, feet, Point{820, 320}, 120.0);
    EXPECT_TRUE(rej_hits.empty());
}

// 回归 (Issue #19): 柏油路回线引导不误挖人物白衣盒，且在等距候选间优先航向一致的前方点，不向左上角偏航。
PETIT_TEST(PondIssue19GuideBackNoTopLeftBiasOnAsphalt) {
    CoordMapper mapper(1280, 720);
    const Point feet = route_feet(mapper);
    const double heading = -std::numbers::pi / 2.0;

    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(55, 168, 72);
    // 脚下为草地，正前方 42px 处与左前方 42px 处均有等距柏油路像素（模拟窄路前端+侧边）；
    // 旧版在铺路材质上也盲挖 [-30..+30, -68..+16] 且按左上优先扫描，会强行指向左上方。
    frame.fill_rect_bgr({feet.x - 28, 120, 56, feet.y - 162}, 86, 84, 82);
    // 脚下附近保留一小块同色种子让 detect_paving 锚定柏油色
    frame.fill_rect_bgr({feet.x - 28, feet.y - 42, 56, 60}, 86, 84, 82);

    // 传入合成的细化铺路掩膜直接验证 guide_back_to_line 的选点与去左上偏置逻辑：
    // 段 A 位于正前方 [feet.x-3..feet.x+2, feet.y-66..feet.y-46]（面积 120px >= min_area_px，且完全落在旧版 60x84 白衣挖空区内），
    // 段 B 位于左上方 [feet.x-54..feet.x-35, feet.y-44..feet.y-39]（面积 120px，欧氏距离 ~53px，旧版挖空段 A 后会选中段 B 导致向左上走偏）。
    Image custom_mask(1280, 720, PixelFormat::Gray8, 0);
    for (int y = feet.y - 66; y < feet.y - 46; ++y) {
        for (int x = feet.x - 3; x < feet.x + 3; ++x) custom_mask.row(y)[x] = 255;
    }
    for (int y = feet.y - 44; y < feet.y - 38; ++y) {
        for (int x = feet.x - 55; x < feet.x - 35; ++x) custom_mask.row(y)[x] = 255;
    }

    LineObservation lost_obs;
    lost_obs.status = RouteStatus::Lost;
    lost_obs.feet = feet;
    const auto guided = guide_back_to_line(frame.view(), mapper, lost_obs, heading,
                                           "urban_asphalt", {}, 720, 420, 960, custom_mask.view());
    EXPECT_TRUE(guided.has_value());
    if (guided.has_value()) {
        const double diff = std::abs(std::remainder(guided->angle - heading, 2.0 * std::numbers::pi));
        EXPECT_TRUE(diff < 0.30);
    }
}

// 回归 (Issue #19): 开局尚未迈步 (!moved) 且脚下无路线时，禁止触发 offtrack_reacquire 向左上角远处亮条盲走。
PETIT_TEST(PondIssue19StartupBlocksBlindOfftrackReacquireTopLeft) {
    PondFixture f;
    const Point feet = route_feet(f.mapper);
    std::vector<std::string> logs;
    f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    f.frames.hook = [&](int /*call_idx*/) -> Result<Image> {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_bgr(55, 168, 72);
        // 脚下是一格宽城市柏油路，但用户误用默认 white_line；左上角远处有白色路缘/斑马线亮条。
        img.fill_rect_bgr({feet.x - 28, 90, 56, 520}, 86, 84, 82);
        img.fill_rect_bgr({feet.x - 170, feet.y - 170, 90, 14}, 240, 240, 240);
        return Result<Image>::success(std::move(img));
    };

    const auto res = run_pond_fishing(
        f.ctx, PondFishingConfig::from_json(
                   R"({"patrol_minutes":5,"use_onnx":false,"route_material":"white_line","auto_lock_pitch":false})"));
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.error_code, "pond_route_lost");
    EXPECT_EQ(f.backend.operations, 0);
    bool saw_material_hint = false;
    for (const auto& l : logs) {
        if (l.find("当前材质=white_line") != std::string::npos) {
            saw_material_hint = true;
            break;
        }
    }
    EXPECT_TRUE(saw_material_hint);
}

// 回归 (Issue #19): 1) 移动端 #646 排除区上延适配 (24px) 不误删弯前/虚线白线；
// 2) 一格宽城市柏油路+角色遮挡+白中线端到端巡逻稳定直行，不向左上角走偏也不误报 pond_route_lost。
PETIT_TEST(PondIssue19MobileHeadroomAndNarrowAsphaltEndToEnd) {
    // 1. 移动端 #646 排除区上延：前方白线在 ey0 上方延伸 28px（未贴到 roi.y+4）仍应保留并 Follow。
    {
        CoordMapper mapper(1280, 720);
        const Point feet = route_feet(mapper);
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_bgr(55, 168, 72);
        img.fill_rect_bgr({feet.x - 36, feet.y - 196, 72, 240}, 43, 85, 132);
        // 白线从 feet.y - 196 到 feet.y + 10（比 ey0=feet.y-168 高出 28px，但离 roi.y=feet.y-205 仍有 9px）
        img.fill_rect_bgr({feet.x - 5, feet.y - 196, 10, 206}, 238, 238, 238);
        const auto obs = observe_route(img.view(), mapper, -std::numbers::pi / 2.0, "white_line");
        EXPECT_EQ(obs.status, RouteStatus::Follow);
    }

    // 2. 一格宽城市柏油路（带角色躯干遮挡与 9px 白中线）端到端鱼塘沿线巡逻不触发 pond_route_lost。
    {
        PondFixture f;
        const Point feet = route_feet(f.mapper);
        f.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(55, 168, 72);
            // 一格宽城市柏油路 (58px) + 9px 白色中线 + 角色装扮遮挡
            img.fill_rect_bgr({feet.x - 29, 80, 58, 560}, 86, 84, 82);
            img.fill_rect_bgr({feet.x - 4, 100, 9, 520}, 238, 238, 238);
            img.fill_rect_bgr({feet.x - 22, feet.y - 78, 44, 74}, 235, 225, 215);
            // 左上角路缘亮条干扰
            img.fill_rect_bgr({feet.x - 135, 230, 24, 110}, 225, 225, 225);
            // 变化标记确保推进核验通过
            img.fill_rect_bgr({320, 140 + (call_idx % 6) * 40, 18, 18}, 140, 145, 150);
            if (call_idx >= 5) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(
            f.ctx, PondFishingConfig::from_json(
                       R"({"patrol_minutes":5,"use_onnx":false,"route_material":"urban_asphalt"})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(f.backend.operations >= 3);
    }
}

// 回归：主世界右上工具栏（络米足迹/背包）清晰可见、仅因非默认钓竿皮肤或未切竿导致 is_idle_hud=false 时，
// guard_pond_patrol_overlay 不得误报 OverlayBlocked 阻断沿线巡逻；而真正遮挡（空 OCR 或含关闭/跳过按钮）仍须 12 帧收敛停机。
PETIT_TEST(PondOverlayGuardAllowsVisibleMainWorldToolbarWhenRodIconMisses) {
    PondFixture f;
    VirtualJoystick stick(f.touch, f.mapper, f.clock);
    Image frame(1280, 720, 3);
    frame.fill_bgr(55, 168, 72);
    f.hud.idle = false;
    f.hud.rod = false;

    // 1. 右上角清晰识别到「络米足迹」「背包」：连续 15 帧均判定主世界正常（Ok），不累计遮挡计数。
    f.ocr.fn = [](const Rect& roi) -> std::vector<OcrHit> {
        if (roi.x >= 1000 && roi.y <= 30) {
            return {
                OcrHit{"络米足迹", {1115, 73, 72, 19}, 0.998},
                OcrHit{"背包", {1203, 73, 40, 19}, 0.999},
            };
        }
        return {};
    };
    detail::PondPopupGuardState st{};
    for (int i = 0; i < 15; ++i) {
        const auto oc = detail::guard_pond_patrol_overlay(f.ctx, stick, frame.view(), st);
        EXPECT_EQ(oc, detail::PondPopupGuardOutcome::Ok);
        EXPECT_EQ(st.hidden_hud_miss_streak, 0);
    }

    // 2. 右上角出现「关闭」等遮挡关键字时不得豁免，须正常收敛为 OverlayBlocked。
    f.ocr.fn = [](const Rect& roi) -> std::vector<OcrHit> {
        if (roi.x >= 1000 && roi.y <= 30) {
            return {OcrHit{"背包 关闭", {1180, 30, 80, 30}, 0.95}};
        }
        return {};
    };
    detail::PondPopupGuardOutcome final_oc = detail::PondPopupGuardOutcome::Ok;
    for (int i = 0; i < 12; ++i) {
        final_oc = detail::guard_pond_patrol_overlay(f.ctx, stick, frame.view(), st);
    }
    EXPECT_EQ(final_oc, detail::PondPopupGuardOutcome::OverlayBlocked);
}

// 回归：活跃垂钓态（鱼线仍在水中，顶角双图标常驻但右侧工具轮圆钮隐藏）即使右上 OCR 命中「络米足迹/背包」
// 也必须拒绝放行；而同时存在右侧完整米白工具轮圆钮（含深色内核笔画）的真实主世界空闲帧仍应放行 Ok。
PETIT_TEST(PondOverlayGuardRejectsActiveFishingHudAndAllowsToolWheelBadge) {
    PondFixture f;
    VirtualJoystick stick(f.touch, f.mapper, f.clock);
    f.hud.idle = false;
    f.hud.rod = false;
    f.ocr.fn = [](const Rect& roi) -> std::vector<OcrHit> {
        if (roi.x >= 1000 && roi.y <= 30) {
            return {
                OcrHit{"络米足迹", {1115, 73, 72, 19}, 0.998},
                OcrHit{"背包", {1203, 73, 40, 19}, 0.999},
            };
        }
        return {};
    };

    // 1. 活跃垂钓帧：左上手机 + 右上背包暖色像素可见，无右侧工具轮米白圆钮 -> 严禁返回 Ok，须计入非空闲并收敛。
    Image active_fishing(1280, 720, 3);
    active_fishing.fill_bgr(55, 168, 72);
    active_fishing.fill_rect_bgr(Rect{48, 24, 30, 40}, 80, 180, 220);
    active_fishing.fill_rect_bgr(Rect{1192, 28, 44, 38}, 60, 150, 210);
    EXPECT_FALSE(TemplateHudProbe::has_tool_wheel_cream_badge(active_fishing.view(), f.mapper));
    EXPECT_TRUE(TemplateHudProbe::is_active_fishing_hud_signature(active_fishing.view(), f.mapper));

    detail::PondPopupGuardState st_active{};
    const auto first_oc = detail::guard_pond_patrol_overlay(f.ctx, stick, active_fishing.view(), st_active);
    EXPECT_TRUE(first_oc != detail::PondPopupGuardOutcome::Ok);
    EXPECT_TRUE(st_active.hidden_hud_miss_streak > 0);
    detail::PondPopupGuardOutcome final_oc = first_oc;
    for (int i = 0; i < 14 && final_oc != detail::PondPopupGuardOutcome::OverlayBlocked; ++i) {
        final_oc = detail::guard_pond_patrol_overlay(f.ctx, stick, active_fishing.view(), st_active);
    }
    EXPECT_EQ(final_oc, detail::PondPopupGuardOutcome::OverlayBlocked);

    // 2. 真实空闲主世界帧：顶角双图标 + 右侧完整米白工具轮圆钮（含深色内核笔画），即使 f.hud.idle=false 仍正常放行 Ok。
    Image idle_with_wheel = active_fishing.clone();
    const Point wheel = f.mapper.point("tool_wheel");
    for (int dy = -36; dy <= 36; ++dy) {
        for (int dx = -36; dx <= 36; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 34 * 34) continue;
            const int px = wheel.x + dx;
            const int py = wheel.y + dy;
            if (px < 0 || py < 0 || px >= 1280 || py >= 720) continue;
            std::uint8_t* p = idle_with_wheel.row(py) + px * 3;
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
    EXPECT_TRUE(TemplateHudProbe::has_tool_wheel_cream_badge(idle_with_wheel.view(), f.mapper));
    EXPECT_FALSE(TemplateHudProbe::is_active_fishing_hud_signature(idle_with_wheel.view(), f.mapper));

    detail::PondPopupGuardState st_idle{};
    const auto ok_oc = detail::guard_pond_patrol_overlay(f.ctx, stick, idle_with_wheel.view(), st_idle);
    EXPECT_EQ(ok_oc, detail::PondPopupGuardOutcome::Ok);
    EXPECT_EQ(st_idle.hidden_hud_miss_streak, 0);

    // 3. 中亮水面/雪地反光背景（wout_med ≈ 172，落于原 151..190 盲区）：
    //    工具轮圆钮必须稳定检出且 is_active_fishing_hud_signature=false，不触发工具栏 OCR 拦截与急刹停步。
    Image mid_bright_idle(1280, 720, 3);
    mid_bright_idle.fill_bgr(172, 174, 170);
    mid_bright_idle.fill_rect_bgr(Rect{48, 24, 30, 40}, 80, 180, 220);
    mid_bright_idle.fill_rect_bgr(Rect{1192, 28, 44, 38}, 60, 150, 210);
    for (int dy = -36; dy <= 36; ++dy) {
        for (int dx = -36; dx <= 36; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 34 * 34) continue;
            const int px = wheel.x + dx;
            const int py = wheel.y + dy;
            if (px < 0 || py < 0 || px >= 1280 || py >= 720) continue;
            std::uint8_t* p = mid_bright_idle.row(py) + px * 3;
            if (d2 <= 12 * 12) {
                p[0] = 60;
                p[1] = 70;
                p[2] = 90;
            } else {
                p[0] = 212;
                p[1] = 218;
                p[2] = 222;
            }
        }
    }
    EXPECT_TRUE(TemplateHudProbe::has_tool_wheel_cream_badge(mid_bright_idle.view(), f.mapper));
    EXPECT_FALSE(TemplateHudProbe::is_active_fishing_hud_signature(mid_bright_idle.view(), f.mapper));

    detail::PondPopupGuardState st_mid{};
    const auto mid_oc = detail::guard_pond_patrol_overlay(f.ctx, stick, mid_bright_idle.view(), st_mid);
    EXPECT_EQ(mid_oc, detail::PondPopupGuardOutcome::Ok);
    EXPECT_EQ(st_mid.hidden_hud_miss_streak, 0);
}

// 回归：guard_pond_patrol_overlay 必须复用跨帧会话级 DialogueService/OverlayGuard，
// 连续 2 帧 Choice 对话在第 1 帧 ChoiceSettling 时不累加失败计数、第 2 帧稳定收敛点击选项，不得误报 OverlayBlocked。
PETIT_TEST(PondOverlayGuardChoiceDialogueConvergesWithoutOverlayBlocked) {
    PondFixture f;
    VirtualJoystick stick(f.touch, f.mapper, f.clock);
    Image frame(1280, 720, 3);
    frame.fill_bgr(55, 168, 72);
    f.hud.idle = false;
    f.hud.rod = false;
    DialogueDetector dummy_dialogue{};
    f.ctx.dialogue = &dummy_dialogue;

    const Rect choice_box{700, 400, 180, 48};
    const Rect choice_box2{700, 460, 180, 48};
    f.ocr.fn = [&](const Rect&) -> std::vector<OcrHit> {
        return {OcrHit{"继续聊天", choice_box, 0.99}};
    };

    auto make_choice_hooks = [&]() {
        services::DialogueDetectHooks hooks{};
        hooks.detect = [&](const ImageView&, const CoordMapper&) -> std::optional<DialogueHit> {
            DialogueHit hit{};
            hit.kind = DialogueKind::Choice;
            hit.box = choice_box;
            hit.choice_boxes = {choice_box, choice_box2};
            hit.cc_score = 0.95;
            return hit;
        };
        hooks.compute_ink_signature = [](const ImageView&, const CoordMapper&) -> BubbleInkSignature {
            BubbleInkSignature sig{};
            sig.valid = true;
            sig.grid.fill(1);
            return sig;
        };
        return hooks;
    };

    // 1. 显式传入会话级 OverlayGuard + DialogueService：第 1 帧 ChoiceSettling 零点击不记失败，第 2 帧稳定收敛点击选项。
    {
        services::OverlayGuard ov_guard{};
        services::DialogueService dlg_svc{make_choice_hooks()};
        detail::PondPopupGuardState st{};

        const auto oc1 = detail::guard_pond_patrol_overlay(
            f.ctx, stick, frame.view(), st, /*allow_blurred_rod_hint=*/true, nullptr, &ov_guard, &dlg_svc);
        EXPECT_EQ(oc1, detail::PondPopupGuardOutcome::Continue);
        EXPECT_EQ(f.backend.clicks, 0);
        EXPECT_EQ(st.consecutive_skip_ticks, 0);
        EXPECT_EQ(st.dialogue_recovery_failures, 0);

        const auto oc2 = detail::guard_pond_patrol_overlay(
            f.ctx, stick, frame.view(), st, /*allow_blurred_rod_hint=*/true, nullptr, &ov_guard, &dlg_svc);
        EXPECT_EQ(oc2, detail::PondPopupGuardOutcome::Continue);
        EXPECT_EQ(f.backend.clicks, 1);
        EXPECT_EQ(f.backend.click_points.back().x, choice_box.center().x);
        EXPECT_EQ(f.backend.click_points.back().y, choice_box.center().y);
        EXPECT_EQ(st.dialogue_recovery_failures, 0);

        // 连续多轮 Choice 均稳定收敛，绝不因局部重建 DialogueService 而卡死触发 OverlayBlocked。
        for (int round = 0; round < 7; ++round) {
            const int clicks_before = f.backend.clicks;
            const auto s1 = detail::guard_pond_patrol_overlay(
                f.ctx, stick, frame.view(), st, true, nullptr, &ov_guard, &dlg_svc);
            EXPECT_EQ(s1, detail::PondPopupGuardOutcome::Continue);
            EXPECT_EQ(f.backend.clicks, clicks_before);
            const auto s2 = detail::guard_pond_patrol_overlay(
                f.ctx, stick, frame.view(), st, true, nullptr, &ov_guard, &dlg_svc);
            EXPECT_EQ(s2, detail::PondPopupGuardOutcome::Continue);
            EXPECT_EQ(f.backend.clicks, clicks_before + 1);
        }
    }

    // 2. 即使已接近 12 帧遮挡阈值，ChoiceSettling 帧也不得累加失败计数或误报 OverlayBlocked。
    {
        f.backend.clicks = 0;
        f.backend.click_points.clear();
        services::OverlayGuard ov_guard{};
        services::DialogueService dlg_svc{make_choice_hooks()};
        detail::PondPopupGuardState st{};
        st.consecutive_skip_ticks = 11;
        st.dialogue_recovery_failures = 1;

        const auto oc1 = detail::guard_pond_patrol_overlay(
            f.ctx, stick, frame.view(), st, true, nullptr, &ov_guard, &dlg_svc);
        EXPECT_EQ(oc1, detail::PondPopupGuardOutcome::Continue);
        EXPECT_EQ(f.backend.clicks, 0);
        EXPECT_EQ(st.consecutive_skip_ticks, 11);
        EXPECT_EQ(st.dialogue_recovery_failures, 1);
    }
}

// 回归：鱼塘沿线钓鱼默认开启 auto_lock_pitch，开局自动压俯视角，且钓完鱼返回主世界后自动恢复俯视角。
PETIT_TEST(PondStartupAndPostFishingAutoLockTopDownPitch) {
    // 1. 配置默认值与类型校验
    {
        const auto def_cfg = PondFishingConfig::from_json("{}");
        EXPECT_TRUE(def_cfg.error.empty());
        EXPECT_TRUE(def_cfg.auto_lock_pitch);

        const auto off_cfg = PondFishingConfig::from_json(R"({"auto_lock_pitch":false})");
        EXPECT_TRUE(off_cfg.error.empty());
        EXPECT_FALSE(off_cfg.auto_lock_pitch);

        const auto bad_cfg = PondFishingConfig::from_json(R"({"auto_lock_pitch":"yes"})");
        EXPECT_EQ(bad_cfg.error, "invalid_auto_lock_pitch");
    }

    // 2. 开局自动执行俯视角下压（>= 5 次 +dy 相机拖拽）后再沿白线巡逻
    {
        PondFixture f;
        const Point cam_origin = f.mapper.point("camera_drag_center");
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        f.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img = make_pond_water_and_white_line(1280, 720);
            img.fill_rect_bgr({320, 140 + (call_idx % 6) * 40, 18, 18}, 140, 145, 150);
            if (call_idx >= 5) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(std::move(img));
        };

        const auto res = run_pond_fishing(
            f.ctx, PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false})"));
        EXPECT_TRUE(res.ok);

        int down_pitch_swipes = 0;
        for (const auto& ev : f.backend.events) {
            if (ev.kind == 'S' && ev.x == cam_origin.x && ev.y > cam_origin.y) {
                ++down_pitch_swipes;
            }
        }
        EXPECT_TRUE(down_pitch_swipes >= 5);

        bool saw_startup_pitch_log = false;
        for (const auto& l : logs) {
            if (l.find("开局已自动压至俯视角") != std::string::npos) {
                saw_startup_pitch_log = true;
                break;
            }
        }
        EXPECT_TRUE(saw_startup_pitch_log);
    }

    // 3. 钓完鱼（本轮抛竿流程结束后）自动恢复俯视角（额外 >= 3 次 +dy 相机拖拽）
    {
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

        PondFixture f;
        f.ctx.fish_detector = &f.fish_det;
        f.nn_engine->detections = {{763, 351, 787, 371, 0.99, 0}};
        const Point cam_origin = f.mapper.point("camera_drag_center");
        std::vector<std::string> logs;
        bool saw_post_fish_pitch_log = false;
        f.ctx.log = [&](std::string_view m) {
            logs.emplace_back(m);
            if (m.find("钓完鱼已自动恢复俯视角") != std::string::npos) {
                saw_post_fish_pitch_log = true;
            }
        };

        Image base(1280, 720, 3);
        base.fill_bgr(55, 168, 72);
        base.fill_rect_bgr({602, 0, 76, 720}, 43, 85, 132);
        base.fill_rect_bgr({636, 0, 8, 720}, 235, 235, 235);
        base.fill_rect_bgr({703, 160, 350, 410}, 100, 150, 65);

        int frame_seq = 0;
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            Image cur = base.clone();
            cur.fill_rect_bgr({515, 295, 26, 24}, (frame_seq % 2) ? 105 : 35, 96, 47);
            if (saw_post_fish_pitch_log || frame_seq >= 120) {
                f.nn_engine->detections.clear();
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(std::move(cur));
        };

        const auto res = run_pond_fishing(
            f.ctx, PondFishingConfig::from_json(
                       R"({"patrol_minutes":5,"use_onnx":true,"auto_eat":false,"cast_strategy":"v034_classic","post_fish_pitch_passes":3})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.fish_sighted >= 1);
        EXPECT_TRUE(res.casts_attempted >= 1);

        int down_pitch_swipes = 0;
        for (const auto& ev : f.backend.events) {
            if (ev.kind == 'S' && ev.x == cam_origin.x && ev.y > cam_origin.y) {
                ++down_pitch_swipes;
            }
        }
        // 开局 5 次 + 钓完鱼恢复 3 次 = 至少 8 次下压俯视角拖拽
        EXPECT_TRUE(down_pitch_swipes >= 8);
        EXPECT_TRUE(saw_post_fish_pitch_log);
    }
}

PETIT_TEST(PondFishDetectedUpTo260PxAndDuringGentleBend) {
    // 1. 距脚底 ~206px 的近岸鱼塘鱼影（原 165px 上限会误杀，放宽至 260px 后正常发现）
    {
        struct HookReset {
            ~HookReset() { detail::set_bobber_detect_test_hook({}); }
        } hook_reset;
        detail::set_bobber_detect_test_hook([](const ImageView&, const CoordMapper&, std::optional<Point>,
                                               const ReticleClassifierAI*) -> BobberHit {
            BobberHit h{};
            h.state = BobberState::Hit;
            h.center = {820, 320};
            h.score = 0.99;
            h.ring_cov = 1.0;
            h.ai_used = true;
            h.ai_label = ReticleClass::Solid;
            h.ai_confidence = 0.99;
            h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)] = 0.99;
            return h;
        });

        PondFixture f;
        f.ctx.fish_detector = &f.fish_det;
        // 鱼影中心 (820, 320)，距脚底 (640, 420) 约 206px（> 165px 且 <= 260px），水体紧贴岸边 x=703 起
        f.nn_engine->detections = {{808, 310, 832, 330, 0.99, 0}};

        Image base(1280, 720, 3);
        base.fill_bgr(55, 168, 72);
        base.fill_rect_bgr({602, 0, 76, 720}, 43, 85, 132);
        base.fill_rect_bgr({636, 0, 8, 720}, 235, 235, 235);
        base.fill_rect_bgr({703, 140, 420, 440}, 100, 150, 65);

        int frame_seq = 0;
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            Image cur = base.clone();
            cur.fill_rect_bgr({515, 295, 26, 24}, (frame_seq % 2) ? 105 : 35, 96, 47);
            if (frame_seq >= 60) {
                f.nn_engine->detections.clear();
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(std::move(cur));
        };

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":true,"auto_eat":false,"auto_lock_pitch":false})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.fish_sighted >= 1);
    }

    // 2. 平缓弯道（far 环偏折置 route.bend=true，但未触发 >=35° 原地急转）仍正常触发鱼影检测
    {
        PondFixture f;
        f.ctx.fish_detector = &f.fish_det;
        f.nn_engine->detections = {{790, 340, 814, 360, 0.99, 0}};

        Image base(1280, 720, 3);
        base.fill_bgr(55, 168, 72);
        // 脚底纵向白线，上方约 90px 处平缓向左偏折约 20°（使 far 环产生 bend=true 但 bearing < 35°）
        for (int y = 0; y < 720; ++y) {
            const int cx = (y < 350) ? (640 - static_cast<int>((350 - y) * 0.38)) : 640;
            base.fill_rect_bgr({cx - 38, y, 76, 1}, 43, 85, 132);
            base.fill_rect_bgr({cx - 4, y, 8, 1}, 235, 235, 235);
        }
        base.fill_rect_bgr({703, 160, 400, 410}, 100, 150, 65);

        int frame_seq = 0;
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            Image cur = base.clone();
            cur.fill_rect_bgr({515, 295, 26, 24}, (frame_seq % 2) ? 105 : 35, 96, 47);
            if (frame_seq >= 40) {
                f.nn_engine->detections.clear();
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(std::move(cur));
        };

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":true,"auto_eat":false,"auto_lock_pitch":false})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.fish_sighted >= 1);
    }
}

PETIT_TEST(PondGuideBackToPerpendicularHorizontalLineResolvesAmbiguous) {
    // 复现录屏回线死局：
    // 第 1 帧角色偏离在横向白线下方约 155px（旧航向朝上，白线位于正前方且超出 104px 宽半径），触发 guide_back_to_line 拉回白线；
    // 第 2 帧起角色已回到横向白线上，若直接沿用朝上旧航向会被判 Ambiguous 并在 3 帧内报 pond_route_ambiguous；
    // 修复后应通过正交航向消歧恢复唯一 Follow 臂并顺利巡逻至时长上限，绝不误判任务失败。
    PondFixture f;
    std::vector<std::string> logs;
    f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    Image offtrack(1280, 720, 3);
    offtrack.fill_bgr(55, 168, 72);
    offtrack.fill_rect_bgr({120, 226, 1040, 76}, 43, 85, 132);
    offtrack.fill_rect_bgr({120, 260, 1040, 8}, 235, 235, 235);

    Image on_horizontal(1280, 720, 3);
    on_horizontal.fill_bgr(55, 168, 72);
    on_horizontal.fill_rect_bgr({120, 382, 1040, 76}, 43, 85, 132);
    on_horizontal.fill_rect_bgr({120, 416, 1040, 8}, 235, 235, 235);

    int frame_seq = 0;
    f.frames.hook = [&](int) -> Result<Image> {
        ++frame_seq;
        Image cur = (frame_seq == 1) ? offtrack.clone() : on_horizontal.clone();
        // 交替移动背景纹理块使 VO 确认推进，避免停滞守卫干预
        const int shift = (frame_seq % 4) * 18;
        cur.fill_rect_bgr({220 + shift, 180, 48, 48}, 110, 95, 70);
        cur.fill_rect_bgr({880 + shift, 200, 48, 48}, 90, 120, 80);
        cur.fill_rect_bgr({300 + shift, 560, 48, 48}, 125, 105, 75);
        if (frame_seq >= 10) {
            f.clock.time += 1200.0;
        }
        return Result<Image>::success(std::move(cur));
    };

    const auto res = run_pond_fishing(
        f.ctx,
        PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false})"));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.error_code, "");

    bool saw_guide_back = false;
    bool saw_disambiguate = false;
    for (const auto& l : logs) {
        if (l.find("启动安全回线引导") != std::string::npos) saw_guide_back = true;
        if (l.find("双臂歧义") != std::string::npos) saw_disambiguate = true;
    }
    EXPECT_TRUE(saw_guide_back);
    EXPECT_TRUE(saw_disambiguate);
}

PETIT_TEST(PondDiagonalShoreBrickRoadDoesNotTriggerWaterAheadStop) {
    // 复现斜角岸边砖路向前走 8s 误触 pond_water_ahead 致命停机：
    // 1) 斜角红砖路（retro_street）紧贴鱼塘斜岸水缘，即使水掩膜边缘紧贴脚前 14..27px 也不得报 pond_water_ahead；
    // 2) 砖路路基扣水 + 水缘切线/干燥侧微调保证平稳推进至时长上限。
    PondFixture f;
    std::vector<std::string> logs;
    f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const Point feet = route_feet(f.mapper);
    auto make_diagonal_brick_shore = [&](int step_idx) {
        Image img(1280, 720, 3);
        img.fill_bgr(55, 168, 72);
        // 在全屏草地铺设单调滚动的高对比非周期伪随机纹理块，保证 VO texture_score 稳定高于 0.15（零水域/砖路误检）。
        const int shift_y = step_idx * 14;
        constexpr int kCell = 20;
        const int min_wy = (-shift_y) / kCell - 2;
        const int max_wy = (img.height() - shift_y) / kCell + 2;
        for (int wy = min_wy; wy <= max_wy; ++wy) {
            for (int wx = -2; wx <= img.width() / kCell + 2; ++wx) {
                std::uint32_t h = (static_cast<std::uint32_t>(wx) * 73856093u) ^
                                  (static_cast<std::uint32_t>(wy) * 19349663u) ^ 0x9E3779B9u;
                h ^= h >> 16;
                h *= 0x85EBCA6Bu;
                h ^= h >> 13;
                const int x = wx * kCell;
                const int y = wy * kCell + shift_y;
                const int delta = static_cast<int>(h & 0x3Fu) - 32;
                const std::uint8_t b = static_cast<std::uint8_t>(std::clamp(42 + delta / 2, 14, 72));
                const std::uint8_t g = static_cast<std::uint8_t>(std::clamp(158 + delta * 2, 86, 230));
                const std::uint8_t r = static_cast<std::uint8_t>(std::clamp(56 + delta / 2, 20, 92));
                const int w = 10 + static_cast<int>((h >> 6) & 0x7u);
                const int hh = 10 + static_cast<int>((h >> 9) & 0x7u);
                const Rect tile = Rect{x, y, w, hh}.clamped(img.width(), img.height());
                if (!tile.empty()) {
                    img.fill_rect_bgr(tile, b, g, r);
                }
            }
        }
        // 鱼塘大片水域紧贴斜角砖路右侧（斜岸切入脚前右侧区域，保留充足高纹理运动草地供 VO 观测）
        for (int y = 60; y < 620; ++y) {
            const int road_cx = feet.x - static_cast<int>(std::lround((feet.y - y) * 0.45));
            const int water_x0 = std::clamp(road_cx + 30, 0, 1279);
            const int water_w = std::min(360, 1220 - water_x0);
            if (water_w > 0) {
                img.fill_rect_bgr({water_x0, y, water_w, 1}, 100, 150, 65);
            }
            // 斜角红砖路基（BGR 92,82,168）
            const int rx0 = std::clamp(road_cx - 38, 0, 1279);
            const int rx1 = std::clamp(road_cx + 38, rx0 + 1, 1280);
            img.fill_rect_bgr({rx0, y, rx1 - rx0, 1}, 92, 82, 168);
        }
        return img;
    };

    int frame_seq = 0;
    f.frames.hook = [&](int) -> Result<Image> {
        ++frame_seq;
        if (frame_seq >= 14) {
            f.clock.time += 1200.0;
        }
        return Result<Image>::success(make_diagonal_brick_shore(frame_seq));
    };

    const auto res = run_pond_fishing(
        f.ctx,
        PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"retro_street"})"));
    EXPECT_EQ(res.error_code, "");
    EXPECT_TRUE(res.error_code != std::string("pond_water_ahead"));
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(f.backend.operations >= 2);
}

PETIT_TEST(PondFishDetV8ThresholdCalibration) {
    const InlandPondFishDetectOptions opts{};
    EXPECT_NEAR(opts.conf_fish, 0.35, 1e-6);
    EXPECT_NEAR(opts.conf_gold, 0.35, 1e-6);

    // 端到端边界验证：默认 conf_fish=0.35 必须拒收旧阈值区间 0.30，放行 0.36。
    struct ThresholdFishEngine final : IFishInferenceEngine {
        bool is_loaded() const override { return true; }
        Result<RawYoloTensor> run(const std::vector<float>&, int input_w, int input_h) override {
            const double scale = std::min(static_cast<double>(input_w) / 1280.0,
                                          static_cast<double>(input_h) / 720.0);
            const double pad_x = static_cast<double>((input_w - static_cast<int>(std::lround(1280.0 * scale))) / 2);
            const double pad_y = static_cast<double>((input_h - static_cast<int>(std::lround(720.0 * scale))) / 2);
            const std::vector<FishDetection> dets = {
                {520, 300, 560, 330, 0.30, 0},
                {700, 300, 740, 330, 0.36, 0},
            };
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
    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(130, 120, 40);
    RiverSegmentResult rv{};
    rv.mask_small = Image(320, 180, 1, 0);
    for (int y = 50; y < 140; ++y) {
        std::fill_n(rv.mask_small.row(y) + 100, 130, std::uint8_t{255});
    }
    rv.river_ratio = 0.25;
    rv.med_h = 40.0;

    auto eng = std::make_shared<ThresholdFishEngine>();
    FishDetector det(eng);
    const auto hits = detect_inland_pond_fish_shadows(frame.view(), mapper, rv, nullptr, &det, opts);
    EXPECT_EQ(hits.size(), std::size_t{1});
    EXPECT_NEAR(hits.front().cx, 720.0, 4.0);
    EXPECT_TRUE(hits.front().score >= 0.35);
}

PETIT_TEST(PondFishingConfigCustomStopAndAutoJump) {
    const auto def = PondFishingConfig::from_json("{}");
    EXPECT_FALSE(def.fishing.custom_stop);
    EXPECT_FALSE(def.fishing.auto_jump);

    const auto cfg = PondFishingConfig::from_json(
        R"({"custom_stop":true,"custom_target_catches":42,"custom_max_duration_minutes":15,"auto_jump":true})");
    EXPECT_TRUE(cfg.fishing.custom_stop);
    EXPECT_EQ(cfg.fishing.custom_target_catches, 42);
    EXPECT_EQ(cfg.fishing.custom_max_duration_minutes, 15);
    EXPECT_TRUE(cfg.fishing.auto_jump);
}

PETIT_TEST(PondTuningConfigJsonAndClamp) {
    const auto def = PondFishingConfig::from_json("{}");
    EXPECT_TRUE(def.tuning.water_watch_enabled);
    EXPECT_EQ(def.tuning.water_watch_slice_ms, 30);
    EXPECT_NEAR(def.tuning.water_watch_min_score, 36.0, 1e-6);
    EXPECT_TRUE(def.tuning.water_watch_during_guide_back);
    EXPECT_TRUE(def.tuning.prefer_closest_fish);
    EXPECT_NEAR(def.tuning.confirm_min_score, 40.0, 1e-6);
    EXPECT_NEAR(def.tuning.wl_min_fish_cy_720, 220.0, 1e-6);
    EXPECT_NEAR(def.tuning.wl_max_fish_cy_720, 545.0, 1e-6);
    EXPECT_NEAR(def.tuning.wl_max_fish_dist_720, 425.0, 1e-6);
    EXPECT_NEAR(def.tuning.cruise_step_s, 0.16, 1e-6);
    EXPECT_NEAR(def.tuning.wl_fast_bite_timeout_s, 9.0, 1e-6);
    EXPECT_TRUE(def.tuning.allow_visual_toast_catch_fallback);
    EXPECT_NEAR(def.tuning.post_reel_wait_s, 0.15, 1e-6);
    EXPECT_FALSE(def.nn_white_line_fast_path);

    const auto flat = PondFishingConfig::from_json(
        R"({"water_watch_slice_ms":45,"wl_min_fish_cy_720":225,"prefer_closest_fish":false,"allow_visual_toast_catch_fallback":false})");
    EXPECT_EQ(flat.tuning.water_watch_slice_ms, 45);
    EXPECT_NEAR(flat.tuning.wl_min_fish_cy_720, 225.0, 1e-6);
    EXPECT_FALSE(flat.tuning.prefer_closest_fish);
    EXPECT_FALSE(flat.tuning.allow_visual_toast_catch_fallback);

    const auto nested = PondFishingConfig::from_json(
        R"({"wl_min_fish_cy_720":180,"pond_tuning":{"wl_min_fish_cy_720":240,"wl_fast_bite_timeout_s":9.5,"post_move_lost_recoveries":99}})");
    EXPECT_NEAR(nested.tuning.wl_min_fish_cy_720, 240.0, 1e-6);
    EXPECT_NEAR(nested.tuning.wl_fast_bite_timeout_s, 9.5, 1e-6);
    EXPECT_EQ(nested.tuning.post_move_lost_recoveries, 15);
}

namespace {

// 复用 hud_icon_tiny 标定样本（32x32 RGB hex）以零外部文件依赖精准合成槽位外观。
constexpr const char* kPondTestRodCastNormalHex =
    "1f82811e82811d80821d7c811c7b811d73781f696e1f676e1f676e1e676f1f68711f69731f6a731f6a741f6a741f69741f69731f69731f69731f69741f68731f68731f68731e66711b6b77197382197482187382187282187281187180187180"
    "1e7f801e7f801d7f801c7b7f1e6e731f686d1f696e1f6a701f6a711f69711f69721f69721f69731f69731f69731f69731f68731f69721f68721f68721f68721f67711f67721f67721e66711b687418728118718118718118718019717f197180"
    "1d7c7f1d7c7f1d7d7f1f6f7220696d206b70206b70206a711f69711f68711f68711f68721f68721f68721f68721f68721f68721f67721f67711f67711f67711f67711f67711f67711f66711e656f1a697518718018718018717f18707f18707e"
    "1d7a7e1c7a7e1e7174206a6d206b6f206a701f6a701f69701f68701f68701f67701f68701f67701f67701f67701f67711f67711e67701f67701f67701f67701e67701f66701e66701e66701e65701d636e1a6a7718707f186f7e186f7d186f7d"
    "1c787c1c757920686c216b6e206b6e206a6e1f696f1f686f1f68701f67701f67701f67701f67701f67701f67701f67701f67701e67701f67701e66701e66701e66701e656f1e65701e646f1e646e1e636f1c616d186c7b176e7d176e7c176e7c"
    "1c757b1e6a6e20696c206a6e206a6e1f686e1f686e20686f20676f1f676f497f815687871f666f1f666f1e666f1e666f1f67701e66701e666f1e666f1e656f1e656e1e646e1e646f1e636e1d636d1d636e1d616c1a636f196f7d196e7c176d7b"
    "1c71771f6569206a6d20696d20686d1f676d20676d1f676e20676e317074aebfb484a49c1e656d1e656e1e656e1e656e1e656e1e656e1e656e20656d29686f26676e1e646d21656f1d636d1d636c1d636c1d626c1c5e68186876176d7b176c7a"
    "1d6c701f656920696d20696d20676c20676c20676d20676d286a6f9dada42e6b701f646c1e656c1e646d1e646d1e646d21656e58868785a29e85a29c7b9e9a7fa19c8ca59e2d6b721d636d1d626c1d626c1d626c1c5e681b616d176c7a176c79"
    "1e676b1f656920676c21686c21676c20676c20666c20666c3e7678769a961f646c1e646c1e646c1e646c2a686f6f95928aa39c52818321646c28686e43787b7097935e87873c74791d626c1d616c1d616b1d616b1c5e691b5d68176977176b78"
    "1f64671f656820666a20676b20676b20676c20666b20656b21656b7f9e9a8fa9a27397947c9c9597aca391a7a144797c1f636c2e6b708ba59fdad8cb7a98933c72771d616b1d616b1d606b1d606b1d606a1d606a1c5e681b5c66186471166a77"
    "1f636520666820666a20656920666a20656a1f656a1f64691e636a1e636929676d407679326d7221636a1e626b22646c809f9aa1b1aeaabbb23d74771d626b1d616a1d616a1d606a1d606a1d606a1d60691d60691c5e671c5b6519616c166a76"
    "1f62642064672065692064681f64681f64681f64681e63681e62691e62681d62681d62691d61691d6269366f72bdc5b9dedecf5e87871f626a22646b1e616a1e61691d60691d60691d60681d5f691d5f681d5f681c5e671c5b641a5e68166975"
    "1f61631f63662064681f63671f63671f63681e63681e63681e62681e61681d61681d61681d61683f7376bcc6baa5b3ab4f7e7f1d60681d60681d606825646b1d60681c5f681c5f681d5f681c5f681c5f671c5f671c5e661b5b631a5d66166874"
    "1e60621f61651f63661f63661f62661e61661e62671e62671e61681d61671d60671d60672f696eccd2c4ebe8d8648b8a1d60681d60681c5f681d5f6823636a1c5f671c5f671d5f671c5f671c5e661c5e661c5e661c5e661b5962195d67166773"
    "1e60621e60631f62651f61651f62651e61661e61661e61661e60661d5f661d5f661f60668ea29be0dfcd9eb0a61e5f671d5f671d5f671c5f671c5f671d60671c5f661c5f661c5f661c5e661c5e651c5e661c5e651b5c641b5961185e68166772"
    "1e61631e5f611f61651e60641e60651d60641d60651e60651d5f651d5f651d5f65638a8ab7c1b8839d9729656a1d5f661d5f661c5f661d5f661c5f661c5e661c5e661c5e661c5e651c5e651c5d651c5d651c5d651b5b631b586017616b166671"
    "1d63651e5e601e60631e60641e5f641e5f641d5f641d5f641d5f641d5f65246266d2d7c9ebe7d77195911c5e641c5e651c5e651c5e651c5e651c5e651c5d651c5d651c5d651c5d651c5d641c5c641c5c641c5c641b5a611a586116646e166570"
    "1b67681d5d601d5e601e60631e60641d5f641d5f641d5f641d5f641d5e645e8886ebe7d7e2dece2964691c5d641c5d641c5d641c5d641c5d641c5d641c5d641c5d641c5c641b5c641c5c641c5b641c5b631c5b631a5860195b6415646f15646f"
    "1a6a6c1e5d5f1d5d5e1d5d601e60631e5f631d5f631d5e631d5d631d5d64a0b3a8ebe7d7a4b5ac1d5d641c5c631c5d641c5d641c5d631c5c641c5c641c5c641c5b641c5c641c5b631c5b631b5b631c5b631b5a611a575e17606915646e15646e"
    "196c6f1c5f621d5d5e1d5c5e1d5d601d5f621d5e621d5d621c5c621c5c62b3c0b3eae7d75f86841c5c621c5b621c5c631c5c631c5b621b5b631c5b631c5b631c5b631c5b631c5b621b5a611b5b621c5b621b575f195a6215636d15636d15636d"
    "186a6d1866681e5e601d5f601c5b5d1d5f611d5e611d5c611c5c611c5b612e65694d78781c5b611c5b611c5b611c5b621c5b621b5b611c5c621e5c631c5b621c5b621b5b611b59601a575d1b5a601a585e1a575e15616915636c15626b15626c"
    "18696c18686b1b62641e5e601c5b5d1d5e5f1c5d601c5c601c5b611c5b611c5b601b5b601c5b611c5b611c5b611b5b611b5b611c5b611c5b611f5c621c5b611b5a611b5a611b5a601b585f1a575d1a565c175c6415626b15626b15616b15616b"
    "18686a18676a1766691b5b5e1c5a5c1c5b5d1c5c5f1c5b601c5b601c5a601c5a601c5b601c5b601c5a601b5a601b5a601b5a601b5a601b5a601b5a601b5a601b5a601b59601b585e1a565c1a565b19585f15616a15616b15616a15616a15606a"
    "17666a1766691766691763661b5a5d1c585b1c5a5d1c5b5f1c5a5f1c5a5f1b5a5f1c5a601b595f1b5a5f1b595f1b59601c5a601b595f1b5a601b59601b59601b59601b585e1a555b1a565b19575d155f6815606a15616a156069156069156069"
    "176668176568176568166468176367195c5e1b575a1c585c1b595e1b595e1b595e1b595e1b595e1b595e1b595e1b595f1b595f1b585f1b585f1b585f1b585f1b575d1a555b1a545a19585e155f68156069156069156069155f68155f68155f68"
    "176667176467166467166467166468166367175e621a575b1b565b1b575d1b585c1b575d1b585e1b585d1b585d1b575d1b585e1b575d1b585e1b575d1a555c1a545a1a545a18585e155f67155f68155f68145f67145f68145e67145e67145f66"
    "176666176466166366166367166367166267166266166167175b6119575c1a555a1b565b1b565b1b575c1b565c1b565c1b575b1b565b1a555a1a54591a545919565c165b62145f67155f67145f67145f67145f67145e67145e66145e66145e66"
    "176465166365166365166266166266166266196367176167156066155f66155e64165b6018585d19575c19555a19555919555919565a18575c175960155d64145f67145f66145f66145e66145e66145e66145e66145e66145e65145d65145d65"
    "166265166264166165166165166165166065166065166065155f65155f64155f65155e65155f65145f65145e65145e66155f66145e66145e66145e65145e66145e66145e66145e66145e65145e65145e65145d65145d65145d65145d65145d65"
    "166163166163166164166064156064155f64155f64155f65155e65155e64155e64155e65145e64155e65145e64155e65145e64145e65145e65145e65145e65145e65145d64145e65145d65145d64145d65145d65145d64145d64145c64145d64"
    "156063156063156063166063155f63155e63155e63155e63155e63145d63155d63155e64155e64145d64145e63145d65155e64175f65155e64145d64145d64145d64145d64145d64145d64145d64145d63145c63145c63145c63145c63145c63"
    "155f62155f63155f63155f63155e63155e63155d63155d63145d63145d63145d63145d63145d63145d63145d63145d63145d63145d63155d63145d63145d64145d63145d63145d63145c63145c63145c63145c63145c63145c63145c63145c63";

constexpr const char* kPondTestShovelBtnHex =
    "bdc3acbfc4adc0c5adbfc4adbdc3abadb29d9ca08d999e8a999d8a9a9e8b9ba08c9da28e9da28e9ea28f9ea38f9fa3909ea38f9fa3909fa3909fa3909fa3909ea3909ea28f9ba08da6ab96b6bca5b7bca5b7bca5b6bca5b6bca4b5bba4b4baa3"
    "bec4acc1c5aec2c6b0c0c5aea9ac999da08d9da28e9fa3909fa4909fa3909da28f9da28e9da28e9da28e9ea28f9ea28f9ea28f9ea28f9da28f9da28f9da18e9da18e9da28f9ea28f9ca08da3a893b6bba4b6bba4b5bba4b5bba4b4baa3b3b9a2"
    "bfc4acc0c5aebfc4aea9ad999fa390a1a592a0a591a0a490a0a4919fa3909fa3909fa38f9ea28f9ea38f9ea38f9fa3909ea38f9ea28f9da28f9ca18e9ba08d9ca08e9ca18d9da18e9da18e9b9f8ca5aa95b5bba4b5baa4b5baa3b4b9a3b3b9a2"
    "bec3abbec4adadb19da1a492a3a794a2a693a1a592a1a592a0a492a1a592a0a491a0a491a0a491a0a491a0a491a0a3909fa3909ea28f9ea28f9da18e9ca08d9ba08d9b9f8c9ba08d9ca08d9ca08d999d8ba9ae99b5baa3b5baa3b4b9a3b4b9a2"
    "bcc1aab6baa49fa290a2a693a1a592a1a592a0a492a2a593a1a592a1a592a1a491a1a592a1a492a1a592a0a491a0a3919fa3909fa2909ea18f9da18e9ca08d9b9f8c9b9f8c9b9f8c9b9f8c9b9f8c9b9f8c999c8ab2b7a1b6bba4b5baa4b4b9a3"
    "b9bea7a2a6929fa390a1a492a0a3919fa3909fa390a0a491a1a491a1a492a1a491a1a492a0a491a1a492a0a391a0a3919fa3909fa18fc9c6b4d4cfbfb0af9c9b9f8c9b9f8c9b9f8c9b9f8c9b9e8c9b9f8c989c8aa0a390b6baa5b6baa5b5b9a3"
    "b0b59f999d8a9fa390a0a3909fa3909fa3909ea28f9ea28f9fa391a0a391a0a391a0a391a0a391a0a3909fa3909fa3909fa390b0ae9ad9d5c2b3b19ee4dac8b0ad9b9b9f8c9b9f8c9a9e8c9a9e8b9a9e8c9a9d8b959987adb19db5b9a4b4b9a3"
    "a5aa95999d8b9da18f9ea28f9ea28f9fa3909ea28f9ea28f9fa2909fa3909fa3909fa3909fa3909fa3909fa2909fa2909fa290acab98dedac7b3b19ce1dac7aead9a9b9f8d9b9f8c9b9f8c9b9e8c9b9e8c9b9f8c9599879fa290b3b7a2b3b7a2"
    "9ba08d999d8a9ba08d9b9f8d9b9f8d9b9f8d9b9f8d9ca08d9ca08d9da18e9da18e9ea18f9ea18f9ea18f9ea18f9ea18f9ea08faead9bebe5d2d7d4c1c0b7a59a9e8b9b9f8c9b9f8c9b9e8c9b9e8c9a9d8c9a9d8c959887949887aeb39eb2b6a1"
    "959988979c8a999e8b9a9e8c9a9f8b9a9e8b9a9e8b9a9e8b9a9e8c9a9e8c9b9f8c9c9f8d9ca08e9ca08e9ca08e9c9f8d9e9f8eddd9c7e5e0cd9d9f8c999d8b999c8a989c8b999d8b999c8a989c8a989c8a989b8a949887929585a5a995b0b59f"
    "929784969a88979b89979c8a989c8a989d8a999d8a999d8a999d8a999d8b9a9e8c9b9e8c9b9f8c9b9f8c9b9f8c9b9f8ccdc8b6ebe6d3c1beab9a9d8c989c8a989c8a979b89979b89979b89979b89979b89979b899498869195839da28eadb39d"
    "8f9582939985959b87969b88969b88979b88979b89979c89989c8a999d8a999d8b9a9d8c9a9d8cb7b5a2d0cab7bebca9ded9c6cecab7a6a693989c8a979b89979b89969b88959a88959a88959a88969b88969a889498868e9382969b88aab19a"
    "8d9381919784939985939985939986949a87959b87979b88979b89989c89989c8a989c8a9e9f8de6e2ceebe7d3ebe7d3ece7d4b2b09e989c8a989b8a969b88959a889499879499869398869398859499869399869297858d9281939885a7af97"
    "8d92808f9582929884939885939884939986949986959a87969b88979b88979b88979b88cfcab8ece7d3ebe7d3ebe7d3ebe7d3e6e1cea9a896979b88969b889599879398859297849297849197849297849297849196838c917f939985a6ad95"
    "8c927f8d9380919784919784929884939884939885939986949987b1ad9bb7b4a1a8a895ece7d4ebe7d3ebe7d3ebe7d3ebe7d3eae7d3b2b29f969a889499879499869398859197849096839096839197849297849095828a907e969c88a4ac94"
    "8c93808a917d909682919784929884939884939884939884939885aaa996aeaa96b6b4a1ebe6d3ebe7d3ebe7d3ebe7d3dddac5d8d4c09699869398869298859297859297849197849096839096829097839197838e948289907d9ca28ca4ab94"
    "8f9682888e7b8d937f8f9682919783929784929784929784959986c0bda9cfccbaa6a693ebe5d2ebe7d3ebe7d3dcd7c4e1dfc7a2a28ea1a28f9197839096829096829095828f95828f94818f94818f94818f94818b917e8a907da1a992a3aa93"
    "949b86878d7a898f7c8e94808f95829096828f9682909682c4c2adebe7d3cccbb8929582dcd6c4ebe6d2d8d1c0cabfadbab7a4989987ded9c79296838e94808e94808d937f8c937f8c937f8c927f8c927f8c937f888d7b909682a2a992a1a991"
    "9aa28b868c79878c7a898f7c8d93808d94808e94808e9480c3bea8ece7d4ebe7d3d3cebbbebba7cfcbb8cac4b1bcb7a4c0beabe4decbe3decb9195828d93808b927e8b917d8a907d8a907c898f7c898f7c888e7c858a78989f8a9fa78f9fa790"
    "9ea68f8a907d868b79868c79888e7b8b927e8b927e8b927e8d927fb3b29fd9d2beeae7d3eae7d4ebe7d3ebe6d3ece7d4e3ddcbc7c3b09a9c898c92808b917e8a907d888f7c888e7c868c7a878d7a878d7a82897789907d9ba48d9ba48d9ca48d"
    "9ca58d959d87878e7b878e7b848a77888f7c898f7c89907c89907d8a8f7c8a8f7c929582a1a28fa4a592a4a4919c9d8b8d927e8c927f8b917e8a907e8a907c888f7c878e7b858c79818774858b78828876818875959d8798a18a99a18a99a18a"
    "9aa38b9aa28b8e9580868d79828876868c79878e7b878e7b878e7b888f7b888e7c888f7c89907d8a907d8b917e8b917f8b917e8b907e8a8f7d898f7c888f7c878e7b878d7a858c798389778087747f86738b947e979f88969f88969f88969f88"
    "98a18998a18a969f87838a76808774828876868c79878c79868c79868d7a868d7a878d7a878e7b888e7b888e7c898f7c898f7c898f7c888f7c888e7c878d7b868c7a858c798288767e86737e8572848b78959e87959e87949e87949d86949e86"
    "969f8896a088969f88919a848188757f8673838977858c79858c79858b78858c79858b79858b79858c79868c7a868d7a878e7b878d7b878d7b868c7a858c79848b788189767e86737e8572808875919b85949e87939d86939d85929c85929c85"
    "949e86949e86949e86949e87929b85858d787e8673828976858b79848b78838b78838b78838b78838b78848b78848b78858b79858b79848b78838b78838a788188767d84727c8471818a75919a83929c85929c84929c84919c84919b83909b83"
    "939d84929d84939d84929d85929d85949d868b947f818875818875838a78828a77818976818975818976818976828976828a77828a778289778188757e85727c83707b8370838b76919b83919b83909a83909a839099828f9a828f99818f9982"
    "959875919b82929c83919b83929c83929c84939d85939c858b937e838a777e86737e86737e86737f87737e86737e87737e86737d85727c84717b836f7a836f7f88738a937d919b83919b83909a828f99828f99828e99818e98818e98808d9880"
    "94936b929470909980909a82909b82909b83919b83919c84929c85929c848f998289927c838c777f88737d85717b84707c84707d8571808974858e788b957e8f9a828f9a828f9a828f99828f99828e99818d98808d97808d97808c977f8b967f"
    "92906892906991926e8f98808e99818f99818f9982909a82909a82909a83909a83909a838f99828f99828f99818e99818e99818e99818e98818d98818d98808d98808d98808d97808d98808d98808d97808c977f8b967f8b967f8b967e8b957e"
    "8f8c63918f679190699093708d987f8d98808d98808e98818e98818e99818e99818e99818e98808e98808d97808d98808c977f8c977f8c977f8c977f8b967f8b967e8b967e8b967f8b967f8b967f8b967f8b967f8b967f8a957e8a957e8a957d"
    "8e8c638f8d648f8e67908f688d94788b967f8c977f8c977f8c977f8d97808d977f8c96808c977f8c977f8b967e8b967e8b967e8b957e8a957d89957d89947d89947d89947c89947d89947d89947d89947c89947d89947d89947d88947c89947c"
    "9190688e8b638f8e66908f678f906b8a957c8a957e8b967e8b967e8b967e8b967f8b967f8b957e8b957e8a957d8a957d8a947d89947d89947c89947b88937b88937b87937b87937b87927b87927b88937b87937b87937b87937b88937b87937b";

constexpr const char* kPondTestWheelRodBadgeHex =
    "1d879a1c86991d869a1d86981c86991d869a1d86991c86991d85982b8b9a39929f4398a24599a24699a24598a14598a24598a14598a14599a13c939e2d8b9a1e85971c83971c82971c83971c83971c84961c83961c83961c83961c83961c8296"
    "1d86991d87991d869a1d86991c85971c859926899b348f9e4297a1479aa367a9ab8ebdb6abcbbdc7d9c5c8dac5c8dac5c8dac5bad3c295c0b769aaab4698a24196a02c8a9a2989992085961c83961c83961c83961c82961c82961b82961c8296"
    "1d86991d86991c86991d869a20879937909d3e95a1499aa386b9b3dae3caf4f0d1f4f0d1f3efd0f0eccdede9cbede9cbede9cbeeeaccf1edcff3efd1d6e1c96eacab4497a04397a03e949e2788971b82951b82951b82961c82961c82961c8296"
    "1d86991d86991d869a26899a4196a14699a280b6b2dee5cbf4f0d1f4f0d1f4f0d1eeeacce9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ece8cbedecce89bab34597a04597a040949e2284971b82961b82961c82961b81951b8195"
    "1d86991d8699288a994397a04699a1a6c9bcf4f0d1f4f0d1f3efd0f0ecceebe7c9e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8efebcdacccbd4697a04496a03d929e1f83961c82961c82951c82941b8193"
    "1d8698288a994498a052a0a5c2d7c3f2eecfece8cbeae6c9e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ece8cbc2d6c34e9ba344969f3a909b1e82941c81941c81941b81941d8698"
    "3e959f509ea4d9e2caefebcde9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e8e4c7d9d5b9ddd9bce9e5c8e9e5c8e9e5c8ebe7caaeccbd45969e45959e3189981b80941b80941c81942c8c9a"
    "4498a1b2cfbfefebcde9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e2dec1aca894736654726c56e6e2c5e9e5c8e9e5c8e9e5c8efebce70acab44959e45959e1f82941b7f931b80943e959f"
    "63a7aaf3efd0e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e7e3c6d7d3b7b6b3a2acab9fa8a7a68d8b86d0cbafe9e5c8e9e5c8e9e5c8ece8cbdce3c949979f46969f2d89981b80941b80934499a0"
    "acccbdedeacce9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8d9d4b8ada78c8d876d837d6b938869988d6addccb2d4c392c7b383d3d0b3e9e5c8e9e5c8e9e5c8f3efd0aacabc44949e398e9a1b7f921b80934698a0"
    "e1e6cbe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e1dcbfd7d2b6c7c1a5b1ad93776c5b756a5b877c588d7a4df3e0a1f7e2a2f6db99eecc86ac9b70e4e0c3e9e5c8e9e5c8f0eccdf2efd05ea2a542939c1c7f911b7f925ea5a7"
    "f2eecfe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e6e2c57e734f9b9072baab8fa39f9187837cc4ac79bd9d65998961f4d893f2d694efd499e4c388b99b6acac5a9e9e5c8e9e5c8eeeaccf4f0d19fc3b843939d2684941a7e917db4af"
    "f1edcfe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ccc7aa947c50bd9861b1998797948aab976ccda56b9c6c43a48f6bddbf8eddc390d8bd8dd2b283b29166cbc5a9e9e5c8e9e5c8ebe7caf4f0d1d4dfc843939d2c86951a7e92a1c6b9"
    "f1edcfe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8b4ae92795e3a684b2c6847299e8656c5a56a6b5334bdb397b8a88ca86850b26d4eb36d4fa85e449a7b5fe5e1c4e9e5c8e9e5c8eae6c9f4f0d1f3efd14e99a13288971b7e92b8d1c0"
    "f2eecfe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ada28787603e8f6b417359338b77506d4a2a7f7151e9e5c8e8e4c7aca0828e674d9d4b3a9b876ee3dfc2e9e5c8e9e5c8e9e5c8e9e5c8f3efd1f4f0d169a6a73489961b7e91b8d1c0"
    "f2eecfe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e3dfc2aca58a7060418561358f76585b432ac0b99de9e5c8e9e5c8e9e5c8d6d2b5765b3fc8c3a6e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8f2eed0f4f0d16ea9a93288951a7d90adccbd"
    "f3efd0e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8cfcbafa897697c583453341da3987ee8e4c7e9e5c8e9e5c8e9e5c8dbd6ba7d583abab599e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8f1edcff4f0d160a1a33187941a7d908fbdb3"
    "f4f0d1eae6c9e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8dad7bac1b38cd4b073a87648a4967ce9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e6e1c5b3a589d8d3b7e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8f3efd1edeccf44929b2983921a7c9071aeaa"
    "f3efd0ede9cbe9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e6e2c5beb798e5c38bba814c9f8768e8e4c7e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8eae6c9f4f0d1c4d6c241909b227f901a7c8e"
    "509ca0f3efd1f2eed0e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8bcb89cddc090c58e5896704edcd8bce9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ece8caf3efd08bb7b03e8f991b7b8e1a7c8f"
    "45969dd6e1c8f4f0d1f1eccee9e5c8e9e5c8e9e5c8d0ccb0caba8fd8ab72976c44c9c3a8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8f0ecceebebce4c969d378a971a7b8e1a7b8d"
    "46969ca1c5b8f4f0d1f4f0d1f1edcfe9e5c8d6d2b6c1b58ee3bf85aa7b4abbb294e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ebe7caf4f0d195bdb342919a2983921b7c8e1a7c8e"
    "42939a5da1a3efeccde9e5c8f1edcfebe7caafa57ce2c98abd8550a78e6de8e4c7e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8efebcdf3efd0e9e5c8f2eed0d1ddc644919a3d8d991c7c8e1a7b8d1a7b8d"
    "328b9446969c9fc3b5e9e5c8eeeacceee9cca49977b77f56946947d9d3b7e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ece8caede9cbf2eecff1efd066a3a543919a2a82911a7c8d1a7b8c1a7b8d"
    "1e819142939b4b979dcddac3f3efd0f1edcfe3dfc2bcb497cbc5a8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8f0eccef4f0d1f4f0d1aac8ba4591993c8c961b7b8c1a7b8d1a7b8c1a7a8d"
    "1c7f8f318a9445959b559ca0c7d8c3f4f0d1eeeacce9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8f0eccef4f0d1f4f0d1c8d8c34f979c3c8c961e7c8d1a7b8d1a7b8d1a7a8d1c7b8d"
    "1b7f8e1c7f8e3c8e9742929945949ab4cebdf4f0d1efebcde9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8eeeaccf4f0d1f4f0d1b5cebd46929a408e971d7b8c1a7b8d1a7a8d1a7a8d1c7b8c1e7c8d"
    "1b7f8f1b7f8f1f808f3d8f9844939a44939a8bb8b0e4e7ccf2eed0ece8cae9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8e9e5c8ebe7caf1edcff4f0d1f0eed094bcb3449098438f97247f8e1a7b8c1a7b8c1a7a8b1a7a8b1a7a8b19798a"
    "1b7f8f1b7f8f1b7f8e207f8d3a8e9642919842909849959b8db9b1d8e1c9f1edcfefebcdede8cbece8cbede8cbeeeaccf0eccdf2eed0f4f0d1f4f0d1d5dfc770a8a74391983f8d97227e8c1a7b8b1a7b8b1a7a8b1a7a8b1a7a8b1a7a8c1a798b"
    "1b7f8e1b7e8d1b7e8d1a7d8c1b7d8c23818e29838f368a943e8f9742919860a2a280b2aca2c4b7b5cebdc4d6c2c7d7c2c1d4c1acc9ba8cb8b062a1a2459199408e962d838f1c7b8a1a7b8b1b7b8b1a7a8b1a7a8b1a7a8b1a7a8b1a798b19798b"
    "1b7e8d1b7e8d1b7e8d1a7d8b1a7d8c1a7d8b1b7c8c1a7c8d1b7d8c2882903689933d8e95419098429198439199439199429098429097408f96398a932c838f1c7b8a1a7b8a1a7b8a1a7a8b1a7a891a798a1a798b1a798a1a798a1a79891a7989"
    "1b7e8d1b7d8d1b7d8d1a7d8c1b7d8d1b7d8c1b7d8a1b7d8c1a7c8c1a7c8c1a7c8d1b7b8b1d7c8c24808e27818f27818e26808e227e8c1c7b8b1b7b8b1a7a8b1a7b8b1a7a8a1a7a8a1a7a8b1a7a8a1a79891a79891a79891c7a8a1b79891a7889";

constexpr const char* kPondTestUiCloseBtnHex =
    "e4e7cee6e7cfe6e8cfb0ca9a9abf84c9d6b3afc8999abe849abf85cdd9b7e7e9d1e6e8d1e6e7d0e5e6cee5e6cfd1deba76c05667bb3589c94587bf478bc14ec3d999a3cc8372bd4963b93664ba3669bc376ebf3771c23770c23770c13770c138"
    "dfe3c9abc69779ae615aa3414c9d3166a64f549e3c46992c47992cacc597e7e7cfe9e9d2e8e9d1e7e8d1e6e7d0cadab17cbe5671bb3f71bb3c64af3865b1397dbb5965b83968bb3873c13a74c33971c13872c23878c53974c33870c1386fc138"
    "90b1824d93404a95394b99354c9c334c9c324a9b3047962d47952d4c953190b678b6ca9fe9e9d2e9e9d2e8e8d1e7e8d1e5e6ceafd09662ae3963b03a6bb83b6bbb3b68b93a6ebe3a86cb3d7ec73b70c13875c4377cc83a7ec83b74c33a71c13b"
    "7fa577458942468e3e49963a509d3752a035519e344a952f48922d47932d49942d76a85ddce0c6e9e9d2e9e9d2e9e9d2e7e8d1d8e0c261ac3a63b03980c33c7ec43c6cbb3c6ebc3a85cb3d82ca3c7cc83b7cc73b75c13c72bd3b8cc75794c555"
    "d5dcbf81a47841853f458e3b4691384a95374c9935479331458f2e468f2d46902c46902cb9c9a3e8e8d1e8e9d2e8e8d1e9e9d2a5c78c60ab3b64af3986c53d8ac93e6bba3b78c13c7bc53e78c13d71b93b6cb73d7db859bad0a0c2d39dafca65"
    "e0e3c9aabb9c4275433c61353c57313a482e383c2c36332b352f2a36332a383d2b3a4a2b556446b3b69fe1e4cbe4e6cddce2c57cb55f5fab3d60ad3a7dc03d87c73f74be3d71ba3c81bc5584bc5ea3c885ccd9b6cfdab9dae0c5c1d297a0c34d"
    "9b9b8a68645a38312d352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352f2a666358b3b39f95bf7a5fab3e5fab3e61ad3f73ba3f7fc23e70b93c83a240ced3a7e0e3c6dce1c7dbe1c6dbe0c6d1dbba90be5892bf47"
    "352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a362f2b464f3753853a63ac416bb04476b73e98a73fbd7b44b86d53d4c9b0dde1c6dbe0c6dae0c5dbe0c5cfdaae7ebc4668b83b"
    "352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a35312b5f8a3e99a843c68e46d27246cb6846cb8e74dfe2c8dde2c8dde1c6dbe1c6dce1c6afce8277bd3d71bf43"
    "352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352f2a352f2a3d3e2da1833cd96d46c96443c1664adbc8acdee2c8dce1c7dce1c6dae0c5cedab78cc1577ebd3e74bd43"
    "352e2a423b358d8776827b6c403934352e2a352e2a352e2a362f2b3d3631746d6097917e716a5d39322d352e2a352e2a352e2a352e2a352e2a7f4737cf6342c16042bc7863dad6bddde2c7dbe0c5dbe1c6dbe0c5cad8b27bbc4875b63d6aad42"
    "514a43e8e3c4fffad8fffad8eae4c677706337302b352e2a676055dcd7bafffad8fffad8fffad88e8776352e2a352e2a352e2a352e2a352e2a382f2bb85b3ebc5d42c2947fdee2c8dde1c7dce1c6dce1c5dae0c192c37580bf459fce54a7d35e"
    "a39d89fffad8fffad8fffad8fffad8fdf8d7bcb79f847e6efbf6d4fffad8fffad8fffad8fffad8ddd8ba352e2a352e2a352e2a352e2a352e2a352e2a744333b96249c8aa92dee2c8dce0c5dce1c6bbd4a377c15571be4099cb4eb1d95eb4d767"
    "a9a38dfffad8fffad8fffad8fffad8fffad8fffad8fef9d7fffad8fffad8fffad8fffad8fffad8e0dbbd352e2a352e2a352e2a352e2a352e2a352e2a3c302bb57b66e7e6c8dee2c7dde1c6d3ddbe92c57664b9337ec43f87ca4587c54db0d08c"
    "534c44f3edcdfffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad897917e352e2a352e2a352e2a352e2a352e2a362f2b362f2b887c71cdc9b7dfe3cadee2c8dde2c7c7d8af77bb546bbb386ab636549b35b8c295"
    "352e2a888272fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8eee9c9474039352e2a352e2a352e2a352e2a352e2a362f2b362f2b858175d5d3c0e3e5cde2e4cce1e4cacad8af83bf5676be3c68b237929f55c1ad75"
    "352e2a352e2acdc7adfffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8756f61352e2a352e2a352e2a352e2a352e2a352e2a362f2b362f2b7c786be5e6cee5e6cfe5e6cee5e6cdc3d6a47abe4375be3a8eb253e5a37cdfae70"
    "352e2a352e2aada792fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8eee9ca504941352e2a352e2a352e2a352e2a352e2a352e2a362f2b362f2b787468e3e5cde4e5cde4e6cddde2c6a0c88275bf4071bd38c1b26ff09a69f2b681"
    "352e2a7d7769fbf6d5fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8ded8bc48413a352e2a352e2a352e2a352e2a352e2a352e2a352e2a817d71e4e5cde3e4cce4e4cdd2dcbb69b54671bd3a77bb3fcfa263ef905aec905f"
    "5f594ffbf6d4fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8a39d89362f2b352e2a352e2a352e2a352e2a352e2a352e2a989686e4e6cde4e5cde6e6cca5c68175ba416dbe368ab950eb9c73ed8953e88251"
    "a7a18cfffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fffad8fef9d7e1dcbe362f2b352e2a352e2a352e2a352e2a352e2a352e2ac2c2ade4e5cde3e5cde7e6cb97bb657abb3d73ba3b91b358ea9973ea814fe3794a"
    "aca691fffad8fffad8fffad8fffad8fffad8eee9c9c7c2a8fffad8fffad8fffad8fffad8fef9d7e7e2c3352e2a352e2a352e2a352e2a352e2a352e2a554f47e4e6cde4e5cde4e5cde6e6cb8ebc6479b6407ab240a0a55de79570e67e4ddc7348"
    "70695dfdf8d6fffad8fffad8fef9d7bfb9a049433b3c3530aca691fbf6d4fef9d7fef9d7fffad8b0aa94352e2a352e2a352e2a352e2a352e2a352e2a989586e5e7cfe5e6cee4e5cebac59492af4d86b53d79b93884ac4dde906bde7349cb6542"
    "352e2a5f584ea29c889c96835c554c37302c352e2a352e2a352e2a544d45938d7baaa48f8e8877403933352e2a352e2a352e2a352e2a352e2a352e2a615b52dedcc5e2e2cae2e1cae4e3c9b0ba789cad42cacb69e9e594a7bd5ab68544d96944"
    "c15d40352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a362f2a362f2a40362fa38361ab8966a88766a48465a48f64a3a34caea63dd3c76beee3979fa649b38856d36141"
    "bc593f352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a362e2a362e2a7f6143ac8153a67d52a37b519f785199784f9a864ba99c3cb1a337ada33a888d2eb08564cd5a42"
    "ba583d352f2b352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a372f2b70563bb48550b2834fad814fa87d4fa3794f9d754e98724c9b7b489c7c4797833a8779318e733f"
    "b96e49c063453b312b352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a352e2a47392e916e43bc8a4fba884eb7864eb4844eb0814eac7d4ea5794d9f764c99724b966f4a95704b93704a"
    "988446b79b53c79555e58c3ea8682b664529372f2a352e2a362e2a362e2a352e2a352e2a352e2a352e2a352e2a352e2a50382b8c5432c28749c18d50c08c4fbd8a4ebc894dba884db7844db2814dac7c4ba6784aa2774a9d73499d764ac0b058"
    "d4ce60dcdc64d8d863f38f3bf58827f48623e67d23ca7024b96824ac6124a25a249d55249d50259f5024a45022b65623cc622acd713bc7904dc08c50bf8b4fbd894dbc894cbb884cba874bb7854cb3804aad7d49a97a49a47749a37749a9844d"
    "a6844da1814d9c7f4deb883bf38326f38422f18022f07e21ef7c21ec7920e8731fe36b20dc6420d5601ecf5c20ce6026ce6937c3844ebe8a50bd894fbc894fbb884dbb884db9864bbb874cbc884cb8864bb3824baf7e4aa97a49a77949a57749"
    "a075499b7249966f49d29241f28125f38122ef7d21ef7c21ed7820ea751fe36c1fdb6720d4601fcf5b1ed05f22ce632bc4663db98f65b68856b78650b8864fb8874fba884eb9864dba874cbc884cba874cb8864cb3814aaf7e4aaa7a49a87949";

void paste_pond_test_hud_hex_to_slot(Image& img,
                                     const CoordMapper& mapper,
                                     HudIconSlot slot,
                                     const char* hex) {
    auto nib = [](char c) -> std::uint8_t {
        if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<std::uint8_t>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<std::uint8_t>(c - 'A' + 10);
        return 0;
    };
    const Rect dst = HudIconTinyClassifier::slot_roi(img.view(), mapper, slot);
    for (int y = 0; y < dst.h; ++y) {
        const int sy = (y * 32) / dst.h;
        std::uint8_t* row = img.row(dst.y + y);
        for (int x = 0; x < dst.w; ++x) {
            const int sx = (x * 32) / dst.w;
            const std::size_t off = static_cast<std::size_t>((sy * 32 + sx) * 6);
            const std::uint8_t r = static_cast<std::uint8_t>((nib(hex[off + 0]) << 4) | nib(hex[off + 1]));
            const std::uint8_t g = static_cast<std::uint8_t>((nib(hex[off + 2]) << 4) | nib(hex[off + 3]));
            const std::uint8_t b = static_cast<std::uint8_t>((nib(hex[off + 4]) << 4) | nib(hex[off + 5]));
            std::uint8_t* d = row + (dst.x + x) * 3;
            d[0] = b;
            d[1] = g;
            d[2] = r;
        }
    }
}

void clear_pond_test_sprint_jump_bg(Image& img, const CoordMapper& mapper) {
    const Rect sprint_roi = HudIconTinyClassifier::slot_roi(img.view(), mapper, HudIconSlot::SprintButton);
    const Rect jump_roi = HudIconTinyClassifier::slot_roi(img.view(), mapper, HudIconSlot::JumpButton);
    img.fill_rect_bgr(sprint_roi, 198, 216, 190);
    img.fill_rect_bgr(jump_roi, 198, 216, 190);
}

void draw_pond_test_cream_tool_wheel(Image& img, const CoordMapper& mapper) {
    const Point wheel = mapper.point("tool_wheel");
    for (int dy = -36; dy <= 36; ++dy) {
        for (int dx = -36; dx <= 36; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 34 * 34) continue;
            const int px = wheel.x + dx;
            const int py = wheel.y + dy;
            if (px < 0 || py < 0 || px >= img.width() || py >= img.height()) continue;
            std::uint8_t* p = img.row(py) + px * 3;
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
}

void draw_pond_test_stakes_on_tool_wheel(Image& img, const CoordMapper& mapper) {
    const Rect wheel_roi = HudIconTinyClassifier::slot_roi(img.view(), mapper, HudIconSlot::ToolWheel);
    img.fill_rect_bgr(Rect{wheel_roi.x, wheel_roi.y, wheel_roi.w, wheel_roi.h / 2}, 185, 210, 218);
    img.fill_rect_bgr(Rect{wheel_roi.x + 12, wheel_roi.y + 8, 12, wheel_roi.h - 12}, 52, 82, 128);
    img.fill_rect_bgr(Rect{wheel_roi.x + 42, wheel_roi.y + 8, 12, wheel_roi.h - 12}, 48, 78, 124);
    img.fill_rect_bgr(Rect{wheel_roi.x + 72, wheel_roi.y + 8, 12, wheel_roi.h - 12}, 54, 84, 130);
}

TemplateHudProbe make_pond_test_probe_with_self_rod_tpl(const Image& src, const CoordMapper& mapper) {
    const Rect rod_roi = mapper.roi("rod_action").clamped(src.width(), src.height());
    const int tpl_w = std::min(56, std::max(16, rod_roi.w - 16));
    const int tpl_h = std::min(56, std::max(16, rod_roi.h - 16));
    const int tpl_x = rod_roi.x + (rod_roi.w - tpl_w) / 2;
    const int tpl_y = rod_roi.y + (rod_roi.h - tpl_h) / 2;
    Image rod_tpl(tpl_w, tpl_h, 3);
    for (int y = 0; y < tpl_h; ++y) {
        std::copy_n(src.row(tpl_y + y) + tpl_x * 3, tpl_w * 3, rod_tpl.row(y));
    }
    TemplateHudProbe p;
    p.set_rod_action_template(rod_tpl);
    return p;
}

Image make_pond_test_patrol_scene(const CoordMapper& mapper,
                                  int scroll_step,
                                  bool active_fishing_line,
                                  int ripple_phase,
                                  bool occlude_top_corners,
                                  bool use_stakes_on_wheel,
                                  bool use_wheel_rod_badge_on_idle = false) {
    const Point feet = route_feet(mapper);
    Image img(1280, 720, 3);
    img.fill_bgr(55, 168, 72);
    const int shift_y = scroll_step * 18;
    constexpr int kCell = 20;
    const int min_wy = (-shift_y) / kCell - 2;
    const int max_wy = (img.height() - shift_y) / kCell + 2;
    for (int wy = min_wy; wy <= max_wy; ++wy) {
        for (int wx = -2; wx <= img.width() / kCell + 2; ++wx) {
            // 使用无符号乘法防止 32 位有符号整数溢出 UB。
            std::uint32_t h = (static_cast<std::uint32_t>(wx) * 73856093u) ^
                              (static_cast<std::uint32_t>(wy) * 19349663u) ^ 0x9E3779B9u;
            h ^= h >> 16;
            h *= 0x85EBCA6Bu;
            h ^= h >> 13;
            const int x = wx * kCell;
            const int y = wy * kCell + shift_y;
            const int delta = static_cast<int>(h & 0x3Fu) - 32;
            const std::uint8_t b = static_cast<std::uint8_t>(std::clamp(42 + delta / 2, 14, 72));
            const std::uint8_t g = static_cast<std::uint8_t>(std::clamp(158 + delta * 2, 86, 230));
            const std::uint8_t r = static_cast<std::uint8_t>(std::clamp(56 + delta / 2, 20, 92));
            const Rect tile = Rect{x, y, 12, 12}.clamped(img.width(), img.height());
            if (!tile.empty()) img.fill_rect_bgr(tile, b, g, r);
        }
    }
    // 左侧池塘水域 + 微小波纹（保证静止时 frame_changed=true 但 VO 无位移）+ 脚下垂直白线。
    img.fill_rect_bgr({180, 100, 360, 420}, 192, 164, 92);
    if ((ripple_phase % 2) == 1) {
        img.fill_rect_bgr({250, 220, 80, 12}, 212, 188, 118);
    }
    img.fill_rect_bgr({feet.x - 36, 0, 72, 720}, 43, 85, 132);
    img.fill_rect_bgr({feet.x - 4, 0, 8, 720}, 235, 235, 235);
    if (occlude_top_corners) {
        // 模拟左上 30 FPS 与右上状态悬浮胶囊遮挡顶角暖色双图标。
        img.fill_rect_bgr(Rect{20, 14, 110, 48}, 42, 44, 46);
        img.fill_rect_bgr(Rect{1150, 14, 115, 48}, 42, 44, 46);
    } else {
        // 主世界顶角双暖色图标
        img.fill_rect_bgr(Rect{48, 24, 30, 40}, 80, 180, 220);
        img.fill_rect_bgr(Rect{1192, 28, 44, 38}, 60, 150, 210);
    }
    clear_pond_test_sprint_jump_bg(img, mapper);
    paste_pond_test_hud_hex_to_slot(img, mapper, HudIconSlot::CastButton, kPondTestRodCastNormalHex);
    if (!active_fishing_line) {
        if (use_wheel_rod_badge_on_idle) {
            paste_pond_test_hud_hex_to_slot(img, mapper, HudIconSlot::ToolWheel, kPondTestWheelRodBadgeHex);
        } else {
            draw_pond_test_cream_tool_wheel(img, mapper);
        }
    } else if (use_stakes_on_wheel) {
        draw_pond_test_stakes_on_tool_wheel(img, mapper);
    }
    return img;
}

} // namespace

// 回归：复杂岸线木桩/石台背景 + 顶角悬浮遮挡下的已抛竿待咬态，
// 即使 tool_wheel 槽位被杂类（如 ShovelBtn 或木桩色块）污染且顶角双图标不可见、rod_match_score 高匹配，
// 仍必须判定 is_positive_active_fishing_hud=true、is_active_fishing_hud_signature=true、is_idle_hud=false、is_rod_equipped=false；
// 同时排斥右上关闭 X 弹窗（即使 rod_match_score 满分也不得判空闲/持竿），且弱顶角暖色无钓竿帧不得误判为强正向活跃垂钓。
PETIT_TEST(PondActiveCastWaitingComplexBgAndCornerOccludedHudProbe) {
    CoordMapper mapper(1280, 720);
    Image cast_waiting(1280, 720, 3);
    // 浅绿背景确保 SprintButton / JumpButton 识别为 BgEmpty，且顶角无暖色双图标（模拟 30 FPS 与悬浮胶囊遮挡）。
    cast_waiting.fill_bgr(198, 216, 190);
    paste_pond_test_hud_hex_to_slot(cast_waiting, mapper, HudIconSlot::CastButton, kPondTestRodCastNormalHex);

    // 子用例 A：ToolWheel 处被木桩纹理误判为 ShovelBtn（无米白圆环），即使 rod_match_score 满分仍判强正向活跃抛竿待咬！
    Image with_shovel_noise = cast_waiting.clone();
    paste_pond_test_hud_hex_to_slot(with_shovel_noise, mapper, HudIconSlot::ToolWheel, kPondTestShovelBtnHex);
    TemplateHudProbe probe_shovel = make_pond_test_probe_with_self_rod_tpl(with_shovel_noise, mapper);
    EXPECT_TRUE(probe_shovel.rod_match_score(with_shovel_noise.view(), mapper) >= 0.85);
    EXPECT_FALSE(TemplateHudProbe::has_tool_wheel_cream_badge(with_shovel_noise.view(), mapper));
    EXPECT_TRUE(TemplateHudProbe::is_positive_active_fishing_hud(with_shovel_noise.view(), mapper));
    EXPECT_TRUE(TemplateHudProbe::is_active_fishing_hud_signature(with_shovel_noise.view(), mapper));
    EXPECT_FALSE(probe_shovel.is_idle_hud(with_shovel_noise.view(), mapper));
    EXPECT_FALSE(probe_shovel.is_rod_equipped(with_shovel_noise.view(), mapper));

    // 子用例 B：ToolWheel 处叠加浅色石台 + 三根棕木桩边界（压低 wheel.BgEmpty 置信度），同样命中强正向活跃抛竿待咬！
    Image with_stakes = cast_waiting.clone();
    draw_pond_test_stakes_on_tool_wheel(with_stakes, mapper);
    TemplateHudProbe probe_stakes = make_pond_test_probe_with_self_rod_tpl(with_stakes, mapper);
    EXPECT_TRUE(probe_stakes.rod_match_score(with_stakes.view(), mapper) >= 0.85);
    EXPECT_FALSE(TemplateHudProbe::has_tool_wheel_cream_badge(with_stakes.view(), mapper));
    EXPECT_TRUE(TemplateHudProbe::is_positive_active_fishing_hud(with_stakes.view(), mapper));
    EXPECT_TRUE(TemplateHudProbe::is_active_fishing_hud_signature(with_stakes.view(), mapper));
    EXPECT_FALSE(probe_stakes.is_idle_hud(with_stakes.view(), mapper));
    EXPECT_FALSE(probe_stakes.is_rod_equipped(with_stakes.view(), mapper));

    // 子用例 C：右上角出现 UiCloseBtn（模拟子界面弹窗），不仅不得误判为活跃抛竿态，
    // 即使挂载满分 rod_match_score 模板也不得跳过负门坠落误判空闲/持竿！
    Image with_close_popup = with_stakes.clone();
    paste_pond_test_hud_hex_to_slot(with_close_popup, mapper, HudIconSlot::TopBackpack, kPondTestUiCloseBtnHex);
    TemplateHudProbe probe_close = make_pond_test_probe_with_self_rod_tpl(with_close_popup, mapper);
    EXPECT_TRUE(probe_close.rod_match_score(with_close_popup.view(), mapper) >= 0.85);
    EXPECT_FALSE(TemplateHudProbe::is_positive_active_fishing_hud(with_close_popup.view(), mapper));
    EXPECT_FALSE(TemplateHudProbe::is_active_fishing_hud_signature(with_close_popup.view(), mapper));
    EXPECT_FALSE(probe_close.is_idle_hud(with_close_popup.view(), mapper));
    EXPECT_FALSE(probe_close.is_rod_equipped(with_close_popup.view(), mapper));

    // 子用例 D：恢复真实右侧米白工具轮圆钮（含深色图标内核），立刻解除活跃垂钓并判定空闲！
    Image idle_restored = cast_waiting.clone();
    draw_pond_test_cream_tool_wheel(idle_restored, mapper);
    TemplateHudProbe probe_idle = make_pond_test_probe_with_self_rod_tpl(idle_restored, mapper);
    EXPECT_TRUE(probe_idle.rod_match_score(idle_restored.view(), mapper) >= 0.85);
    EXPECT_TRUE(TemplateHudProbe::has_tool_wheel_cream_badge(idle_restored.view(), mapper));
    EXPECT_FALSE(TemplateHudProbe::is_positive_active_fishing_hud(idle_restored.view(), mapper));
    EXPECT_FALSE(TemplateHudProbe::is_active_fishing_hud_signature(idle_restored.view(), mapper));
    EXPECT_TRUE(probe_idle.is_idle_hud(idle_restored.view(), mapper));
    EXPECT_TRUE(probe_idle.is_rod_equipped(idle_restored.view(), mapper));

    // 子用例 E：仅顶角有暖色像素且无工具轮/无钓竿按钮的弱特征帧，
    // is_active_fishing_hud_signature 保留合成兼容兜底，但 is_positive_active_fishing_hud 必须坚决返回 false！
    Image weak_corner_only(1280, 720, 3);
    weak_corner_only.fill_bgr(198, 216, 190);
    weak_corner_only.fill_rect_bgr(Rect{48, 24, 30, 40}, 80, 180, 220);
    weak_corner_only.fill_rect_bgr(Rect{1192, 28, 44, 38}, 60, 150, 210);
    EXPECT_FALSE(TemplateHudProbe::is_positive_active_fishing_hud(weak_corner_only.view(), mapper));
    EXPECT_TRUE(TemplateHudProbe::is_active_fishing_hud_signature(weak_corner_only.view(), mapper));
}

// 核心 Shift-Left 端到端回归：直接挂载真实 TemplateHudProbe（无 PondHud mock）且带满分 rod_match_score 模板，
// 在顶角被遮挡 + ToolWheel 压在石台木桩上的实拍同构已抛竿态下，验证从 HUD 探测 -> 活跃垂钓自动收杆 -> 恢复沿线巡逻全链路闭环。
PETIT_TEST(PondPatrolRealTemplateHudProbeComplexBgAutoRetracts) {
    PondFixture f;
    std::vector<std::string> logs;
    f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const Point cast_pt = f.mapper.point("cast_button");
    // 先校验真实 TemplateHudProbe 在空闲/活跃抛竿双态上的真实真值（加载活跃帧自模板施加 rod_match_score==1.0 压力）。
    const Image sample_idle = make_pond_test_patrol_scene(
        f.mapper, 0, /*active_fishing_line=*/false, 0,
        /*occlude_top_corners=*/true, /*use_stakes_on_wheel=*/true,
        /*use_wheel_rod_badge_on_idle=*/true);
    const Image sample_active = make_pond_test_patrol_scene(
        f.mapper, 0, /*active_fishing_line=*/true, 1,
        /*occlude_top_corners=*/true, /*use_stakes_on_wheel=*/true,
        /*use_wheel_rod_badge_on_idle=*/true);
    TemplateHudProbe real_probe = make_pond_test_probe_with_self_rod_tpl(sample_active, f.mapper);
    EXPECT_TRUE(real_probe.rod_match_score(sample_active.view(), f.mapper) >= 0.85);
    EXPECT_TRUE(real_probe.is_idle_hud(sample_idle.view(), f.mapper));
    EXPECT_TRUE(real_probe.is_rod_equipped(sample_idle.view(), f.mapper));
    EXPECT_TRUE(TemplateHudProbe::is_positive_active_fishing_hud(sample_active.view(), f.mapper));
    EXPECT_FALSE(real_probe.is_idle_hud(sample_active.view(), f.mapper));
    EXPECT_FALSE(real_probe.is_rod_equipped(sample_active.view(), f.mapper));

    // 将真实 TemplateHudProbe 接入主巡逻会话，零 mock。
    f.ctx.hud_probe = &real_probe;

    bool active_line_injected = false;
    bool retracted_by_cast_tap = false;
    int scroll_step = 0;
    int frame_seq = 0;

    auto check_cast_retract_tap = [&]() {
        if (!active_line_injected || retracted_by_cast_tap) return;
        for (const auto& ev : f.backend.events) {
            if ((ev.kind == 'D' || ev.kind == 'C') &&
                std::hypot(static_cast<double>(ev.x - cast_pt.x),
                           static_cast<double>(ev.y - cast_pt.y)) <= 16.0) {
                retracted_by_cast_tap = true;
                break;
            }
        }
    };

    f.frames.hook = [&](int) -> Result<Image> {
        ++frame_seq;
        check_cast_retract_tap();
        if (frame_seq == 4 && !retracted_by_cast_tap) {
            active_line_injected = true;
        }
        const bool active_now = active_line_injected && !retracted_by_cast_tap;
        if (!active_now) {
            ++scroll_step;
        }
        if ((retracted_by_cast_tap && scroll_step >= 8) || frame_seq >= 60) {
            f.clock.time += 1200.0;
        }
        return Result<Image>::success(make_pond_test_patrol_scene(
            f.mapper, scroll_step, active_now, frame_seq,
            /*occlude_top_corners=*/true, /*use_stakes_on_wheel=*/true,
            /*use_wheel_rod_badge_on_idle=*/true));
    };

    const auto res = run_pond_fishing(
        f.ctx,
        PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"white_line"})"));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.error_code, "");
    EXPECT_TRUE(retracted_by_cast_tap);
    bool saw_patrol_active_retract_log = false;
    for (const auto& pt : f.backend.click_points) {
        EXPECT_TRUE(std::hypot(static_cast<double>(pt.x - 80), static_cast<double>(pt.y - 360)) > 15.0);
    }
    for (const auto& line : logs) {
        if (line.find("鱼塘巡航检测到明确活跃垂钓非空闲态") != std::string::npos) {
            saw_patrol_active_retract_log = true;
        }
        EXPECT_TRUE(line.find("pond_movement_stalled") == std::string::npos);
        EXPECT_TRUE(line.find("pond_overlay_blocked") == std::string::npos);
    }
    EXPECT_TRUE(saw_patrol_active_retract_log);
}

// 回归：鱼塘沿线巡逻途中进入强正向活跃垂钓非空闲态（已抛竿导致推摇杆无位移）时，
// 优先在 guard_pond_patrol_overlay 之前自动收杆恢复移动，严禁误报 pond_overlay_blocked 或 pond_movement_stalled。
PETIT_TEST(PondPatrolActiveFishingLineAutoRetractsInsteadOfOverlayBlockedOrMovementStalled) {
    PondFixture f;
    std::vector<std::string> logs;
    f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const Point cast_pt = f.mapper.point("cast_button");

    bool active_line_injected = false;
    bool retracted_by_cast_tap = false;
    int scroll_step = 0;
    int frame_seq = 0;

    auto check_cast_retract_tap = [&]() {
        if (!active_line_injected || retracted_by_cast_tap) return;
        for (const auto& ev : f.backend.events) {
            if ((ev.kind == 'D' || ev.kind == 'C') &&
                std::hypot(static_cast<double>(ev.x - cast_pt.x),
                           static_cast<double>(ev.y - cast_pt.y)) <= 16.0) {
                retracted_by_cast_tap = true;
                break;
            }
        }
    };

    f.hud.idle_fn = [&]() {
        check_cast_retract_tap();
        return !active_line_injected || retracted_by_cast_tap;
    };
    f.hud.rod_fn = [&]() {
        check_cast_retract_tap();
        return !active_line_injected || retracted_by_cast_tap;
    };

    f.frames.hook = [&](int) -> Result<Image> {
        ++frame_seq;
        check_cast_retract_tap();
        if (frame_seq == 4 && !retracted_by_cast_tap) {
            active_line_injected = true;
        }
        const bool active_now = active_line_injected && !retracted_by_cast_tap;
        if (!active_now) {
            ++scroll_step;
        }
        if ((retracted_by_cast_tap && scroll_step >= 10) || frame_seq >= 80) {
            f.clock.time += 1200.0;
        }
        return Result<Image>::success(make_pond_test_patrol_scene(
            f.mapper, scroll_step, active_now, frame_seq,
            /*occlude_top_corners=*/false, /*use_stakes_on_wheel=*/true));
    };

    const auto res = run_pond_fishing(
        f.ctx,
        PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"white_line"})"));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.error_code, "");
    EXPECT_TRUE(retracted_by_cast_tap);
    // 确认走通了 guard_pond_patrol_overlay 前置活跃垂钓自动收杆分支，未走左空白暗幕点击 (80, 360) 或停滞重按。
    bool saw_patrol_active_retract_log = false;
    for (const auto& pt : f.backend.click_points) {
        EXPECT_TRUE(std::hypot(static_cast<double>(pt.x - 80), static_cast<double>(pt.y - 360)) > 15.0);
    }
    for (const auto& line : logs) {
        if (line.find("鱼塘巡航检测到明确活跃垂钓非空闲态") != std::string::npos) {
            saw_patrol_active_retract_log = true;
        }
        EXPECT_TRUE(line.find("pond_movement_stalled") == std::string::npos);
        EXPECT_TRUE(line.find("pond_overlay_blocked") == std::string::npos);
    }
    EXPECT_TRUE(saw_patrol_active_retract_log);
}

// 回归：当沿线巡航因前序停滞推进到 Exhausted 即将报 pond_movement_stalled 时，
// 若检测到强正向活跃垂钓态，停滞前置自动收杆必须拦截强停报错、收杆并重置停滞状态恢复巡逻。
PETIT_TEST(PondStallPrecheckAutoRetractsActiveLineBeforeReseatAndStallError) {
    PondFixture f;
    std::vector<std::string> logs;
    bool bypass_started = false;
    f.ctx.log = [&](std::string_view m) {
        logs.emplace_back(m);
        if (m.find("向无水侧正交绕障微步脱困") != std::string::npos ||
            m.find("正交绕障侧仍受阻") != std::string::npos) {
            bypass_started = true;
        }
    };

    const Point cast_pt = f.mapper.point("cast_button");

    bool retracted = false;
    bool inject_non_idle_on_exhausted = false;
    int bypass_frames = 0;
    int frame_seq = 0;
    int scroll_step = 0;

    auto poll_retract = [&]() {
        if (retracted) return;
        for (const auto& ev : f.backend.events) {
            if ((ev.kind == 'D' || ev.kind == 'C') &&
                std::hypot(static_cast<double>(ev.x - cast_pt.x),
                           static_cast<double>(ev.y - cast_pt.y)) <= 16.0) {
                retracted = true;
                break;
            }
        }
    };

    f.hud.idle_fn = [&]() {
        poll_retract();
        if (retracted) return true;
        return !inject_non_idle_on_exhausted;
    };
    f.hud.rod_fn = [&]() {
        poll_retract();
        if (retracted) return true;
        return !inject_non_idle_on_exhausted;
    };

    f.frames.hook = [&](int) -> Result<Image> {
        ++frame_seq;
        poll_retract();
        if (bypass_started && !retracted) {
            ++bypass_frames;
            // 待绕障步即将耗尽、即将坠入 Exhausted 时切入强正向活跃垂钓态，验证 Exhausted 前置收杆自愈。
            if (bypass_frames >= 5) {
                inject_non_idle_on_exhausted = true;
            }
        }
        const bool stuck_now = (frame_seq >= 3) && !retracted;
        if (!stuck_now) {
            ++scroll_step;
        } else {
            f.clock.time += 0.35;
        }
        if ((retracted && scroll_step >= 5) || frame_seq >= 45) {
            f.clock.time += 1200.0;
        }
        return Result<Image>::success(make_pond_test_patrol_scene(
            f.mapper, scroll_step, inject_non_idle_on_exhausted && !retracted, frame_seq,
            /*occlude_top_corners=*/false, /*use_stakes_on_wheel=*/true));
    };

    const auto res = run_pond_fishing(
        f.ctx,
        PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"white_line"})"));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.error_code, "");
    EXPECT_TRUE(retracted);
    bool saw_stall_precheck_retract = false;
    for (const auto& line : logs) {
        if (line.find("停滞耗尽前检测到强正向活跃垂钓态") != std::string::npos ||
            line.find("停滞前置自动收竿已恢复空闲HUD") != std::string::npos) {
            saw_stall_precheck_retract = true;
        }
        EXPECT_TRUE(line.find("pond_movement_stalled") == std::string::npos);
    }
    EXPECT_TRUE(saw_stall_precheck_retract);
}

// 回归（Item 6b）：中心米白引导弹窗或暗幕奖励弹窗覆盖画面时，即使右下角残留 RodCastNormal 外观，
// 前置活跃垂钓拦截也必须拒绝对弹窗误点抛竿/收杆按钮，完整交由 guard_pond_patrol_overlay 处理。
PETIT_TEST(PondPatrolDimmedOverlayAndCenterModalNeverMisretractedBeforeOverlayGuard) {
    auto run_popup_case = [](bool use_dimmed_reward) {
        PondFixture f;
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
        const Point cast_pt = f.mapper.point("cast_button");
        int frame_seq = 0;

        f.hud.idle_fn = [&]() { return frame_seq <= 2; };
        f.hud.rod_fn = [&]() { return frame_seq <= 2; };
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            const bool show_popup = frame_seq >= 3;
            Image img = make_pond_test_patrol_scene(
                f.mapper, show_popup ? 2 : frame_seq, show_popup, frame_seq,
                /*occlude_top_corners=*/true, /*use_stakes_on_wheel=*/true);
            if (show_popup) {
                if (!use_dimmed_reward) {
                    // 中心米白引导弹窗（命中 detail::has_center_guide_modal_cue）
                    const Rect modal = f.mapper.roi("blocking_modal").clamped(img.width(), img.height());
                    img.fill_rect_bgr(modal, 210, 232, 240);
                } else {
                    // 暗幕奖励覆盖层：左上/右上暗角 + 底部提示条高对比白字条纹（命中 detect_dimmed_reward_overlay_cue_fast）
                    img.fill_rect_bgr(Rect{0, 0, 140, 140}, 30, 35, 40);
                    img.fill_rect_bgr(Rect{1140, 0, 140, 140}, 30, 35, 40);
                    const Rect prompt =
                        f.mapper.bottom_anchored_roi("blocking_prompt", 0).clamped(img.width(), img.height());
                    img.fill_rect_bgr(prompt, 32, 34, 38);
                    const int band_y = prompt.y + prompt.h / 2 - 4;
                    for (int x = prompt.x + 24; x + 8 < prompt.x + prompt.w - 24; x += 14) {
                        img.fill_rect_bgr(Rect{x, band_y, 6, 10}, 248, 250, 252);
                    }
                }
            }
            if (frame_seq >= 24) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(std::move(img));
        };

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"white_line"})"));
        (void)res;
        int cast_taps = 0;
        for (const auto& ev : f.backend.events) {
            if ((ev.kind == 'D' || ev.kind == 'C') &&
                std::hypot(static_cast<double>(ev.x - cast_pt.x),
                           static_cast<double>(ev.y - cast_pt.y)) <= 18.0) {
                ++cast_taps;
            }
        }
        EXPECT_EQ(cast_taps, 0);
        for (const auto& line : logs) {
            EXPECT_TRUE(line.find("鱼塘巡航检测到明确活跃垂钓非空闲态") == std::string::npos);
        }
    };

    run_popup_case(/*use_dimmed_reward=*/false);
    run_popup_case(/*use_dimmed_reward=*/true);
}

// 回归（Item 6c）：
// 1) 巡航前置自动收杆连续 2 次失败后，必须停止重试并交还 guard_pond_patrol_overlay 安全收敛（不死循环）；
// 2) 停滞推进至 Exhausted 时若前置收杆失败（RetractFailed），不得重置停滞或跳过 Exhausted，必须可靠终结为 pond_movement_stalled。
PETIT_TEST(PondPatrolRetractFailStreakFallsBackAndExhaustedRetractFailConvergesStalled) {
    // 子场景 1：前置收杆连续失败 2 次 -> 熔断交还遮挡守卫收敛为 pond_overlay_blocked（或 pond_ui_blocked）。
    {
        PondFixture f;
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
        const Point cast_pt = f.mapper.point("cast_button");
        int frame_seq = 0;

        f.hud.idle_fn = [&]() { return frame_seq <= 2; };
        f.hud.rod_fn = [&]() { return frame_seq <= 2; };
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            const bool active_now = frame_seq >= 3;
            if (frame_seq >= 450) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(make_pond_test_patrol_scene(
                f.mapper, active_now ? 2 : frame_seq, active_now, frame_seq,
                /*occlude_top_corners=*/true, /*use_stakes_on_wheel=*/true));
        };

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"white_line"})"));
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.error_code == "pond_overlay_blocked" || res.error_code == "pond_ui_blocked");
        int cast_taps = 0;
        for (const auto& ev : f.backend.events) {
            if ((ev.kind == 'D' || ev.kind == 'C') &&
                std::hypot(static_cast<double>(ev.x - cast_pt.x),
                           static_cast<double>(ev.y - cast_pt.y)) <= 18.0) {
                ++cast_taps;
            }
        }
        // 2 轮自动收杆（每轮最多 3 次尝试），绝不无限连打。
        EXPECT_TRUE(cast_taps >= 2 && cast_taps <= 8);
        bool saw_fail_streak_2 = false;
        for (const auto& line : logs) {
            if (line.find("连续失败 2/2") != std::string::npos) {
                saw_fail_streak_2 = true;
            }
        }
        EXPECT_TRUE(saw_fail_streak_2);
    }

    // 子场景 2：Exhausted 处前置收杆失败（RetractFailed）仍必须可靠终结为 pond_movement_stalled。
    {
        PondFixture f;
        std::vector<std::string> logs;
        bool bypass_started = false;
        f.ctx.log = [&](std::string_view m) {
            logs.emplace_back(m);
            if (m.find("向无水侧正交绕障微步脱困") != std::string::npos ||
                m.find("正交绕障侧仍受阻") != std::string::npos) {
                bypass_started = true;
            }
        };

        bool inject_non_idle_on_exhausted = false;
        int bypass_frames = 0;
        int frame_seq = 0;
        int scroll_step = 0;

        f.hud.idle_fn = [&]() { return !inject_non_idle_on_exhausted; };
        f.hud.rod_fn = [&]() { return !inject_non_idle_on_exhausted; };
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            if (bypass_started) {
                ++bypass_frames;
                if (bypass_frames >= 5) {
                    inject_non_idle_on_exhausted = true;
                }
            }
            const bool stuck_now = (frame_seq >= 3);
            if (!stuck_now) {
                ++scroll_step;
            } else {
                f.clock.time += 0.35;
            }
            if (frame_seq >= 300) {
                f.clock.time += 1200.0;
            }
            return Result<Image>::success(make_pond_test_patrol_scene(
                f.mapper, scroll_step, inject_non_idle_on_exhausted, frame_seq,
                /*occlude_top_corners=*/false, /*use_stakes_on_wheel=*/true));
        };

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false,"route_material":"white_line"})"));
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, "pond_movement_stalled");
        bool saw_stall_retract_attempt = false;
        bool saw_stall_retract_fail = false;
        for (const auto& line : logs) {
            if (line.find("停滞耗尽前检测到强正向活跃垂钓态") != std::string::npos) {
                saw_stall_retract_attempt = true;
            }
            if (line.find("鱼塘停滞前置自动收竿未能在上限内恢复空闲HUD") != std::string::npos) {
                saw_stall_retract_fail = true;
            }
        }
        EXPECT_TRUE(saw_stall_retract_attempt);
        EXPECT_TRUE(saw_stall_retract_fail);
    }
}

PETIT_TEST(PondEmptyHandRetriesRodEquipUpToThreeAttempts) {
    // 子场景 1：空手开局第 1 次切竿动画未就绪（仍返回 rod=false），第 2 次自动切竿成功 -> 正常巡逻不报 pond_rod_unverified。
    {
        PondFixture f;
        int equip_clicks = 0;
        bool rod_ready = false;
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
        f.ocr.fn = [&](const Rect&) -> std::vector<OcrHit> {
            return {OcrHit{"钓竿", {1010, 50, 80, 28}, 0.99}};
        };
        f.backend.on_click = [&](int x, int y) {
            if (x >= 960 && x <= 1120 && y >= 20 && y <= 140) {
                ++equip_clicks;
                if (equip_clicks >= 2) {
                    rod_ready = true;
                }
            }
        };
        f.hud.idle = true;
        f.hud.rod_fn = [&]() { return rod_ready; };
        int frame_seq = 0;
        f.frames.hook = [&](int) -> Result<Image> {
            ++frame_seq;
            if (rod_ready && frame_seq >= 16) {
                f.clock.time += 1200.0;
            }
            Image img = make_pond_water_and_white_line();
            img.fill_rect_bgr({320, 120 + (frame_seq % 6) * 35, 22, 22}, 140, 145, 150);
            return Result<Image>::success(std::move(img));
        };

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false})"));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(rod_ready);
        EXPECT_EQ(equip_clicks, 2);
        bool saw_attempt_1 = false;
        bool saw_attempt_2 = false;
        for (const auto& l : logs) {
            if (l.find("自动切换钓竿（第 1/3 次）") != std::string::npos) saw_attempt_1 = true;
            if (l.find("自动切换钓竿（第 2/3 次）") != std::string::npos) saw_attempt_2 = true;
        }
        EXPECT_TRUE(saw_attempt_1);
        EXPECT_TRUE(saw_attempt_2);
    }

    // 子场景 2：工具栏缺失钓竿致 3 次自动切换均无法确认 -> 满 3 次后可靠收敛为 pond_rod_unverified。
    {
        PondFixture f;
        std::vector<std::string> logs;
        f.ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
        f.ocr.fn = [&](const Rect&) -> std::vector<OcrHit> {
            return {OcrHit{"钓竿", {1010, 50, 80, 28}, 0.99}};
        };
        f.hud.idle = true;
        f.hud.rod = false;
        f.frames.frame = make_pond_water_and_white_line();

        const auto res = run_pond_fishing(
            f.ctx,
            PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false})"));
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, "pond_rod_unverified");
        bool saw_attempt_3 = false;
        for (const auto& l : logs) {
            if (l.find("自动切换钓竿（第 3/3 次）") != std::string::npos) saw_attempt_3 = true;
        }
        EXPECT_TRUE(saw_attempt_3);
    }
}
