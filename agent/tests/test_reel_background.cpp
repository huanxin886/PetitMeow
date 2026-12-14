#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/redline_detector.hpp"
#include "petit/reel_background.hpp"
#include "petit/tasks.hpp"

namespace {

using namespace petit;

void draw_thick_line_bgr(Image& img,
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

Image make_textured_sunset_base(int w, int h, std::uint32_t seed) {
    Image base(w, h, PixelFormat::BGR24, 0);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> bg_dist(55, 135);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = base.row(y);
        for (int x = 0; x < w; ++x) {
            const int b = bg_dist(rng);
            const int g = bg_dist(rng);
            const int r = std::clamp(bg_dist(rng), 45, 95);
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(g);
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    return base;
}

Image roll_bgr(const Image& src, int dx, int dy) {
    const int w = src.width();
    const int h = src.height();
    Image out(w, h, PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        const int sy = ((y - dy) % h + h) % h;
        const std::uint8_t* srow = src.row(sy);
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < w; ++x) {
            const int sx = ((x - dx) % w + w) % w;
            drow[x * 3 + 0] = srow[sx * 3 + 0];
            drow[x * 3 + 1] = srow[sx * 3 + 1];
            drow[x * 3 + 2] = srow[sx * 3 + 2];
        }
    }
    return out;
}

Image render_sunset_pier_scene(const Image& base,
                               int dx,
                               int dy,
                               bool draw_real_red_line,
                               bool draw_cool_crimson_line = false) {
    Image canvas = roll_bgr(base, dx, dy);
    // 两条静态红建筑干扰：水平木栈桥红栏杆 + 竖直红门柱
    draw_thick_line_bgr(canvas, 710 + dx, 185 + dy, 840 + dx, 188 + dy, 35, 35, 245, 1);
    draw_thick_line_bgr(canvas, 280 + dx, 155 + dy, 282 + dx, 245 + dy, 35, 35, 245, 1);
    if (draw_real_red_line) {
        draw_thick_line_bgr(canvas, 320, 310, 590, 485, 42, 42, 255, 1);
    }
    if (draw_cool_crimson_line) {
        // 青水背景下的冷紫红抗锯齿鱼线（H≈158, S≈140, V≈235；B 偏高但 R-G 明显跃升）
        draw_thick_line_bgr(canvas, 360, 260, 560, 420, 175, 95, 235, 1);
    }
    return canvas;
}

struct ReelBgTouch final : ITouchBackend {
    int downs = 0;
    int ups = 0;
    bool touch_down(int, int, int, int) override {
        ++downs;
        return true;
    }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override {
        ++ups;
        return true;
    }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

struct ReelBgClock final : IClock {
    double t = 10.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

struct ReelBgHud final : IHudProbe {
    bool idle = false;
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return idle; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }
};

struct ReelBgFrames final : IFrameSource {
    std::function<Image(int)> fn;
    int calls = 0;
    Result<Image> capture() override { return Result<Image>::success(fn(calls++)); }
};

} // namespace

PETIT_TEST(ReelBackgroundModelSuppressesShiftedMultiRedClutterAndPreservesRealLine) {
    const CoordMapper mapper(1280, 720);
    const Rect red_roi = mapper.roi("red_line").clamped(1280, 720);
    const Image base = make_textured_sunset_base(1280, 720, 42);
    const IlluminantEstimate illum = estimate_scene_illuminant(base.view());

    // 1. 不带背景差分模型时，单帧红线检测会被静态红横梁/红门柱误触发。
    const Image static_0 = render_sunset_pier_scene(base, 0, 0, /*draw_real_red_line=*/false);
    const auto baseline_fp = RedLineDetector::detect(static_0.view(), mapper, illum);
    EXPECT_TRUE(baseline_fp.has_value());

    // 2. 跨 >=0.30s 建立双时刻相机对齐背景基线（含镜头微移 (+8, +12)）。
    ReelBackgroundModel model(red_roi, mapper.scale());
    EXPECT_TRUE(model.observe_safe(0.55, static_0.view()));
    EXPECT_FALSE(model.observe_safe(0.60, static_0.view())); // < 0.16s 节流拦截
    const Image static_1 = render_sunset_pier_scene(base, 8, 12, false);
    EXPECT_TRUE(model.observe_safe(0.90, static_1.view()));
    EXPECT_TRUE(model.has_baseline());

    // 3. 镜头继续漂移至 (+20, +16)（相对最新参考帧漂移 (+12, +4)）：两条静态红特征全部被像素级抑制！
    const Image shifted_safe = render_sunset_pier_scene(base, 20, 16, false);
    const auto aligned = model.aligned_bg(shifted_safe.view());
    EXPECT_TRUE(aligned.has_value());
    EXPECT_TRUE(model.last_response() >= ReelBackgroundModel::kMinPhaseResponse);
    EXPECT_NEAR(static_cast<double>(model.last_shift().x), 12.0, 4.0);
    EXPECT_NEAR(static_cast<double>(model.last_shift().y), 4.0, 4.0);
    EXPECT_FALSE(RedLineDetector::detect(shifted_safe.view(), mapper, illum, nullptr, &model).has_value());

    // 4. 在同一漂移夕阳场景中出现真实紧绷红线：必须干净检出真实鱼线而非背景！
    const Image shifted_danger = render_sunset_pier_scene(base, 20, 16, true);
    const auto real_hit = RedLineDetector::detect(shifted_danger.view(), mapper, illum, nullptr, &model);
    EXPECT_TRUE(real_hit.has_value());
    EXPECT_TRUE(std::abs(real_hit->segment.y2 - real_hit->segment.y1) > 40);

    // 5. 双时刻 min(aligned_old, latest) 瞬态抗污染：即使最近一次观察混入短暂红线残影，
    //    因 >=0.30s 前的旧快照该位置非红，min 基线仍保持低值，真红线持续可见不漏检。
    EXPECT_TRUE(model.observe_safe(1.10, shifted_danger.view()));
    const auto hit_after_transient = RedLineDetector::detect(shifted_danger.view(), mapper, illum, nullptr, &model);
    EXPECT_TRUE(hit_after_transient.has_value());
    EXPECT_TRUE(std::abs(hit_after_transient->segment.y2 - hit_after_transient->segment.y1) > 40);

    // 6. 青水紫红线通道（R-G 差分）在正常背景上也保持灵敏不漏检。
    const Image shifted_cool = render_sunset_pier_scene(base, 20, 16, false, /*draw_cool_crimson_line=*/true);
    const auto cool_hit = RedLineDetector::detect(shifted_cool.view(), mapper, illum, nullptr, &model);
    EXPECT_TRUE(cool_hit.has_value());
}

PETIT_TEST(ReelBackgroundModelFailOpenOnFlatSceneJumpAndDayNightSensitivity) {
    const CoordMapper mapper(1280, 720);
    const Rect red_roi = mapper.roi("red_line").clamped(1280, 720);
    const Image base = make_textured_sunset_base(1280, 720, 99);

    ReelBackgroundModel model(red_roi, mapper.scale());
    const Image static_0 = render_sunset_pier_scene(base, 0, 0, false);
    const Image static_1 = render_sunset_pier_scene(base, 4, 4, false);
    EXPECT_TRUE(model.observe_safe(0.50, static_0.view()));
    EXPECT_TRUE(model.observe_safe(0.85, static_1.view()));

    // 1. 纯色无纹理场景：phase_correlate 低纹理/低置信度 -> aligned_bg fail-open 返回 nullopt，
    //    单帧检测依然捕获真实红线防止拉断。
    Image flat(1280, 720, PixelFormat::BGR24, 0);
    flat.fill_bgr(150, 125, 50);
    draw_thick_line_bgr(flat, 480, 380, 650, 270, 45, 45, 255, 1);
    EXPECT_FALSE(model.aligned_bg(flat.view()).has_value());
    const IlluminantEstimate flat_illum = estimate_scene_illuminant(flat.view());
    EXPECT_TRUE(RedLineDetector::detect(flat.view(), mapper, flat_illum, nullptr, &model).has_value());

    // 2. 镜头大跳变（超过 ±120px 限幅）或完全不同纹理场景 -> fail-open 返回 nullopt。
    const Image unrelated = make_textured_sunset_base(1280, 720, 7777);
    EXPECT_FALSE(model.aligned_bg(unrelated.view()).has_value());

    // 3. 边界退化：非有限时间戳、黑屏、尺寸不足均不崩溃且保守拒绝。
    EXPECT_FALSE(model.observe_safe(std::numeric_limits<double>::quiet_NaN(), static_0.view()));
    Image tiny(64, 64, PixelFormat::BGR24, 0);
    EXPECT_FALSE(model.observe_safe(2.0, tiny.view()));
    EXPECT_FALSE(model.aligned_bg(tiny.view()).has_value());

    Image black(1280, 720, PixelFormat::BGR24, 0);
    EXPECT_FALSE(model.aligned_bg(black.view()).has_value());

    // 4. 白天/夜间无红背景场景：建立安全基线后，正常红线拉扯灵敏度零退化。
    for (int mode = 0; mode < 2; ++mode) {
        Image scene(1280, 720, PixelFormat::BGR24, 0);
        std::mt19937 rng(mode == 0 ? 1234u : 5678u);
        std::uniform_int_distribution<int> d_day(110, 175);
        std::uniform_int_distribution<int> d_night(25, 65);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = scene.row(y);
            for (int x = 0; x < 1280; ++x) {
                const int b = (mode == 0) ? d_day(rng) : d_night(rng) + 30;
                const int g = (mode == 0) ? d_day(rng) : d_night(rng) + 10;
                const int r = (mode == 0) ? std::max(10, g - 35) : std::max(5, d_night(rng) - 15);
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(b, 0, 255));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(r, 0, 255));
            }
        }
        ReelBackgroundModel m(red_roi, mapper.scale());
        EXPECT_TRUE(m.observe_safe(0.50, scene.view()));
        EXPECT_TRUE(m.observe_safe(0.85, scene.view()));

        Image with_red = scene.clone();
        draw_thick_line_bgr(with_red, 420, 240, 620, 410, 40, 40, 250, 1);
        const IlluminantEstimate il = estimate_scene_illuminant(with_red.view());
        const auto hit = RedLineDetector::detect(with_red.view(), mapper, il, nullptr, &m);
        EXPECT_TRUE(hit.has_value());
    }
}

PETIT_TEST(RunReelLoopUsesReelBackgroundModelToSuppressShiftedClutterAndTriggerOnRealRed) {
    const Image base = make_textured_sunset_base(1280, 720, 2026);
    CoordMapper mapper(1280, 720);
    ReelBgTouch backend;
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    ReelBgClock clock;
    ReelBgHud hud;

    // 时间轴：
    // - 0.00..1.10s 起竿保护期：镜头位于 (0,0) -> (6,6)，bg_model 学习静态双红柱；
    // - 1.10..1.65s 白/黄线安全拉扯期：镜头漂移至 (+20, +16)（已超 bg_ignore_segments 的 28px 垂直容差！），
    //   依靠 ReelBackgroundModel 零误触发红线；
    // - 1.65..2.05s 真实红线出现：必须立刻触发红线事件并执行松手控线；
    // - >=2.05s 恢复空闲 HUD 连续 2 帧完成上鱼。
    int red_events_before_real = -1;
    ReelBgFrames frames;
    frames.fn = [&](int) -> Image {
        const double elapsed = clock.now_s() - 10.0;
        if (elapsed >= 2.05) {
            hud.idle = true;
            return render_sunset_pier_scene(base, 20, 16, false);
        }
        hud.idle = false;
        if (elapsed < 0.75) {
            return render_sunset_pier_scene(base, 0, 0, false);
        }
        if (elapsed < 1.10) {
            return render_sunset_pier_scene(base, 6, 6, false);
        }
        if (elapsed < 1.65) {
            red_events_before_real = backend.ups;
            return render_sunset_pier_scene(base, 20, 16, false);
        }
        return render_sunset_pier_scene(base, 20, 16, true);
    };

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;

    FixedFishingConfig cfg{};
    cfg.cast_strategy = CastStrategy::V034Classic;
    cfg.gentle_redline = true;
    cfg.ocr_catch_name = false;
    cfg.reel_timeout_s = 10.0;
    IlluminantCache illum;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum);
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);
    // 1.10..1.65s 漂移静态红背景期间 0 误松手（V034Classic 全程连续按住）
    EXPECT_EQ(red_events_before_real, 0);
    // 1.65..2.05s 真红线触发红线控线事件
    EXPECT_TRUE(rr.red_events >= 1);
}
