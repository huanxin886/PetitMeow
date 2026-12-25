#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"

namespace {

class SimClock final : public petit::IClock {
public:
    explicit SimClock(double start_s = 100.0) : now_(start_s) {}
    double now_s() const override { return now_; }
    void sleep_s(double s) override {
        if (s > 0.0) now_ += s;
    }
    void advance_s(double s) {
        if (s > 0.0) now_ += s;
    }

private:
    double now_ = 100.0;
};

class CountingTouch final : public petit::ITouchBackend {
public:
    int downs = 0;
    int moves = 0;
    int ups = 0;
    int clicks = 0;
    int swipes = 0;

    int total_ops() const noexcept { return downs + moves + ups + clicks + swipes; }

    bool touch_down(int, int, int, int) override {
        ++downs;
        return true;
    }
    bool touch_move(int, int, int, int) override {
        ++moves;
        return true;
    }
    bool touch_up(int) override {
        ++ups;
        return true;
    }
    bool click(int, int, int, int) override {
        ++clicks;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        return true;
    }
};

class FnFrames final : public petit::IFrameSource {
public:
    explicit FnFrames(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_(index_++));
    }
    int index() const noexcept { return index_; }

private:
    std::function<petit::Image(int)> fn_;
    int index_ = 0;
};

// 用像素 (0,0) R 通道 == 1 标记空闲 HUD，便于精确测试非空闲/空闲切换。
class PixelHudProbe final : public petit::IHudProbe {
public:
    bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
        return !f.empty() && f.ptr(0, 0)[2] == 1;
    }
    bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
        return is_idle_hud(f, m);
    }
};

class FixedCatchOcr final : public petit::IOcrProvider {
public:
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
        return {{"获得 草鱼", {60, 388, 120, 30}, 0.96}};
    }
};

petit::Image make_synthetic_bite_tpl() {
    petit::Image tpl(26, 34, 3);
    // 淡黄气泡内底 BGR=(104, 213, 243)
    tpl.fill_bgr(104, 213, 243);
    // 外圈金边 BGR=(50, 169, 218)
    for (int x = 0; x < 26; ++x) {
        tpl.set_bgr(x, 0, 50, 169, 218);
        tpl.set_bgr(x, 1, 50, 169, 218);
        tpl.set_bgr(x, 32, 50, 169, 218);
        tpl.set_bgr(x, 33, 50, 169, 218);
    }
    // 暖棕 J 形鱼钩核 BGR=(59, 88, 109)
    tpl.fill_rect_bgr({14, 5, 5, 20}, 59, 88, 109);
    tpl.fill_rect_bgr({6, 21, 13, 5}, 59, 88, 109);
    tpl.fill_rect_bgr({5, 14, 5, 10}, 59, 88, 109);
    tpl.fill_rect_bgr({13, 4, 7, 5}, 59, 88, 109);
    tpl.fill_rect_bgr({15, 5, 3, 3}, 104, 213, 243);
    return tpl;
}

void blit_bgr(petit::Image& dst, const petit::Image& src, int ox, int oy) {
    for (int y = 0; y < src.height(); ++y) {
        for (int x = 0; x < src.width(); ++x) {
            if (ox + x < 0 || ox + x >= dst.width() || oy + y < 0 || oy + y >= dst.height()) continue;
            const std::uint8_t* p = src.ptr(x, y);
            dst.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
        }
    }
}

petit::Image make_water_frame(int w, int h, bool idle_hud) {
    petit::Image img(w, h, 3);
    img.fill_bgr(135, 110, 55);
    img.set_bgr(0, 0, 0, 0, idle_hud ? 1 : 0);
    return img;
}

int count_logs_containing(const std::vector<std::string>& logs, std::string_view needle) {
    int count = 0;
    for (const auto& line : logs) {
        if (line.find(needle) != std::string::npos) ++count;
    }
    return count;
}

} // namespace

PETIT_TEST(AutoReelPortraitGateSkipsBiteAndRecoversOnLandscape) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image tpl = make_synthetic_bite_tpl();
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(tpl, 1.0));

    SimClock clk(100.0);
    CountingTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
    PixelHudProbe hud;
    FixedCatchOcr ocr;
    std::vector<std::string> logs;
    bool stop = false;

    // 帧 0..4 为竖屏画面（模拟前台停在 App 竖屏日志页），即使故意贴入黄钩模板也必须 0 触控、0 咬钩；
    // 期间跨过 >10s 后应限流输出 2 次竖屏提示，切回横屏后自动恢复咬钩并正常收线。
    int portrait_frames = 0;
    double reel_t0 = -1.0;
    FnFrames frames([&](int idx) {
        if (idx < 5) {
            ++portrait_frames;
            if (idx == 1) clk.advance_s(3.0);  // 距首次 3s -> 被 10s 节流抑制
            if (idx == 3) clk.advance_s(11.0); // 距首次 >10s -> 再次放行提示
            auto pf = make_water_frame(720, 1280, /*idle_hud=*/false);
            blit_bgr(pf, tpl, 320, 320);
            return pf;
        }
        if (idx == 5) {
            // 切回横屏但尚无咬钩：确认之前竖屏未触发任何触控
            EXPECT_EQ(tb.total_ops(), 0);
            return make_water_frame(1280, 720, /*idle_hud=*/false);
        }
        if (idx == 6) {
            reel_t0 = clk.now_s();
            auto lf = make_water_frame(1280, 720, /*idle_hud=*/false);
            blit_bgr(lf, tpl, 580, 310);
            return lf;
        }
        if (reel_t0 >= 0.0 && (clk.now_s() - reel_t0) >= 1.25) {
            return make_water_frame(1280, 720, /*idle_hud=*/true);
        }
        return make_water_frame(1280, 720, /*idle_hud=*/false);
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;
    ctx.ocr = &ocr;
    ctx.is_stopping = [&]() { return stop; };
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::AutoReelConfig cfg{};
    cfg.max_catches = 1;
    cfg.auto_eat = false;
    cfg.ocr_catch_name = true;
    const auto res = petit::run_auto_reel(ctx, cfg);

    EXPECT_EQ(portrait_frames, 5);
    EXPECT_EQ(res.total_catches, 1);
    EXPECT_TRUE(tb.total_ops() > 0);
    EXPECT_EQ(count_logs_containing(logs, "当前为竖屏画面，等待切回横屏游戏后再自动收线"), 2);
}

PETIT_TEST(ExploreAssistPortraitGateSkipsAutoReelAndRecoversOnLandscape) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image tpl = make_synthetic_bite_tpl();
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(tpl, 1.0));

    SimClock clk(200.0);
    CountingTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
    PixelHudProbe hud;
    FixedCatchOcr ocr;
    std::vector<std::string> logs;
    double reel_t0 = -1.0;

    FnFrames frames([&](int idx) {
        if (idx < 4) {
            if (idx == 2) clk.advance_s(11.0);
            auto pf = make_water_frame(720, 1280, /*idle_hud=*/false);
            blit_bgr(pf, tpl, 320, 320);
            return pf;
        }
        if (idx == 4) {
            EXPECT_EQ(tb.total_ops(), 0);
            reel_t0 = clk.now_s();
            auto lf = make_water_frame(1280, 720, /*idle_hud=*/false);
            blit_bgr(lf, tpl, 580, 310);
            return lf;
        }
        if (reel_t0 >= 0.0 && (clk.now_s() - reel_t0) >= 1.25) {
            return make_water_frame(1280, 720, /*idle_hud=*/true);
        }
        return make_water_frame(1280, 720, /*idle_hud=*/false);
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::ExplorationAssistConfig cfg{};
    cfg.enable_rhythm = false;
    cfg.enable_dialogue = false;
    cfg.enable_auto_eat = false;
    cfg.enable_pickup = false;
    cfg.enable_auto_jump = false;
    cfg.enable_auto_sprint = false;
    cfg.enable_tongs = false;
    cfg.enable_bug_catch = false;
    cfg.enable_cooking = false;
    cfg.enable_crafting = false;
    cfg.enable_footprints = false;
    cfg.enable_encyclopedia = false;
    cfg.enable_auto_reel = true;
    cfg.max_ticks = 6;

    const auto res = petit::run_exploration_assist(ctx, cfg);
    EXPECT_EQ(res.fish_caught, 1);
    EXPECT_TRUE(tb.total_ops() > 0);
    EXPECT_EQ(count_logs_containing(logs, "当前为竖屏画面，等待切回横屏游戏后再自动收线"), 2);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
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
