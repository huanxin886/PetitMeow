#include "test_framework.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/image.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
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

class MockKnockGate final : public petit::IKnockGate {
public:
    bool avail = true;
    int knock_count = 0;
    double silent_s = 0.0;
    bool bite = false;
    bool clear_on_arm = true;
    int arm_calls = 0;
    double last_arm_s = -1e9;

    void arm(double released_at_s) override {
        ++arm_calls;
        last_arm_s = released_at_s;
        if (clear_on_arm) {
            knock_count = 0;
            bite = false;
        }
    }
    bool available(double) const override { return avail; }
    int knocks() const override { return knock_count; }
    double silent_seconds(double) const override { return silent_s; }
    bool bite_detected() const override { return bite; }
};

void draw_disk_bgr(petit::Image& img, int cx, int cy, double radius,
                   std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int ir = static_cast<int>(std::ceil(radius));
    for (int dy = -ir; dy <= ir; ++dy) {
        for (int dx = -ir; dx <= ir; ++dx) {
            if (static_cast<double>(dx * dx + dy * dy) <= radius * radius) {
                const int px = cx + dx;
                const int py = cy + dy;
                if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                    img.set_bgr(px, py, b, g, r);
                }
            }
        }
    }
}

// 构造顶部局部被亮黄反光/水面高光冲淡的黄钩补丁：随 erase_rows 增加使 cc/sq 连续单调下降，
// 精准构造“主阈值不命中、音频放宽阈值命中”的临界帧。
petit::Image make_contrast_degraded_tpl(const petit::Image& tpl, int erase_rows) {
    petit::Image out = tpl.clone();
    const int limit = std::clamp(erase_rows, 0, out.height());
    for (int y = 0; y < limit; ++y) {
        for (int x = 0; x < out.width(); ++x) {
            out.set_bgr(x, y, 104, 213, 243);
        }
    }
    return out;
}

std::filesystem::path find_repo_resource_dir() {
    std::filesystem::path res_root;
#ifdef PETIT_REPO_RESOURCE_DIR
    if (std::filesystem::is_directory(PETIT_REPO_RESOURCE_DIR)) {
        res_root = std::filesystem::path(PETIT_REPO_RESOURCE_DIR);
    }
#endif
    if (res_root.empty()) {
        std::filesystem::path cur = std::filesystem::current_path();
        for (int i = 0; i < 6; ++i) {
            const auto cand = cur / "resource" / "resource";
            if (std::filesystem::is_regular_file(cand / "image" / "fishing" / "bite_icon.png")) {
                res_root = cand;
                break;
            }
            if (!cur.has_parent_path() || cur.parent_path() == cur) break;
            cur = cur.parent_path();
        }
    }
    return res_root;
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
    EXPECT_TRUE(count_logs_containing(logs, "黄钩图标命中咬钩") >= 1);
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
    EXPECT_TRUE(count_logs_containing(logs, "黄钩图标命中咬钩") >= 1);
}

PETIT_TEST(AutoReelAndExploreAssistKnockAudioConfigParsing) {
    // 1. AutoReelConfig 默认开启 use_knock_audio，显式 false 关闭
    const auto def_ar = petit::AutoReelConfig::from_json("");
    EXPECT_TRUE(def_ar.use_knock_audio);
    const auto off_ar = petit::AutoReelConfig::from_json(R"({"use_knock_audio":false,"max_catches":5})");
    EXPECT_FALSE(off_ar.use_knock_audio);
    EXPECT_EQ(off_ar.max_catches, 5);

    // 2. ExplorationAssistConfig 默认开启 auto_reel_use_knock_audio，兼容两键并优先专用键
    const auto def_ex = petit::ExplorationAssistConfig::from_json("");
    EXPECT_TRUE(def_ex.auto_reel_use_knock_audio);
    const auto off_ex1 = petit::ExplorationAssistConfig::from_json(R"({"auto_reel_use_knock_audio":false})");
    EXPECT_FALSE(off_ex1.auto_reel_use_knock_audio);
    const auto off_ex2 = petit::ExplorationAssistConfig::from_json(R"({"use_knock_audio":false})");
    EXPECT_FALSE(off_ex2.auto_reel_use_knock_audio);
    const auto pref_ex = petit::ExplorationAssistConfig::from_json(
        R"({"auto_reel_use_knock_audio":true,"use_knock_audio":false})");
    EXPECT_TRUE(pref_ex.auto_reel_use_knock_audio);
}

PETIT_TEST(AutoReelAudioFusionFallbackIdleBlockAndNoSilentRetract) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image tpl = make_synthetic_bite_tpl();
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(tpl, 1.0));

    // A. 7.5s+ 持续静默（手动抛竿玩家发呆）严禁自动点击收竿！
    {
        SimClock clk(300.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        MockKnockGate gate;
        gate.silent_s = 12.5;
        gate.bite = false;
        bool stop = false;

        FnFrames frames([&](int idx) {
            clk.advance_s(2.0);
            if (idx >= 8) stop = true;
            return make_water_frame(1280, 720, /*idle_hud=*/false);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.knock_gate = &gate;
        ctx.is_stopping = [&]() { return stop; };

        petit::AutoReelConfig cfg{};
        cfg.auto_eat = false;
        cfg.use_knock_audio = true;
        const auto res = petit::run_auto_reel(ctx, cfg);
        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(tb.total_ops(), 0);
        EXPECT_TRUE(gate.arm_calls >= 1);
    }

    // B. 空闲 HUD 下大世界杂音触发 bite_detected() 必须严格拦截（0 触控）并立即重上膛清锁存。
    {
        SimClock clk(400.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        MockKnockGate gate;
        bool stop = false;

        FnFrames frames([&](int idx) {
            if (idx == 0) {
                gate.bite = true; // 空闲 HUD 杂音
            }
            if (idx >= 3) stop = true;
            return make_water_frame(1280, 720, /*idle_hud=*/true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.knock_gate = &gate;
        ctx.is_stopping = [&]() { return stop; };

        petit::AutoReelConfig cfg{};
        cfg.auto_eat = false;
        cfg.use_knock_audio = true;
        const auto res = petit::run_auto_reel(ctx, cfg);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(tb.total_ops(), 0);
        // 初始化 arm 1 次 + 拦截空闲杂音重上膛 1 次
        EXPECT_TRUE(gate.arm_calls >= 2);
        EXPECT_FALSE(gate.bite);
    }

    // C. 碰钩声音 + 放宽阈值黄钩图标双通道联合命中（单独主阈值不命中，音频放宽后命中）。
    {
        SimClock clk(500.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        FixedCatchOcr ocr;
        MockKnockGate gate;
        std::vector<std::string> logs;

        // 挑选一个单独默认阈值 (0.78/0.70) 无法命中、但音频放宽阈值 (0.72/0.64) 可命中的雾化图标帧。
        petit::Image relaxed_frame = make_water_frame(1280, 720, /*idle_hud=*/false);
        bool calibrated = false;
        petit::BiteDetectThresholds def_thr{};
        petit::BiteDetectThresholds rel_thr{};
        rel_thr.cc_threshold = std::max(0.50, def_thr.cc_threshold - def_thr.audio_relax_margin);
        rel_thr.sq_threshold = std::max(0.45, def_thr.sq_threshold - def_thr.audio_relax_margin);
        for (int rows = 1; rows <= tpl.height() - 4; ++rows) {
            auto cand_f = make_water_frame(1280, 720, /*idle_hud=*/false);
            const auto deg = make_contrast_degraded_tpl(tpl, rows);
            blit_bgr(cand_f, deg, 580, 310);
            const bool strict_hit = bite.detect(cand_f.view(), mapper, nullptr, nullptr, &def_thr).has_value();
            const bool relax_hit = bite.detect(cand_f.view(), mapper, nullptr, nullptr, &rel_thr).has_value();
            if (!strict_hit && relax_hit) {
                relaxed_frame = std::move(cand_f);
                calibrated = true;
                break;
            }
        }
        EXPECT_TRUE(calibrated);

        double reel_t0 = -1.0;
        FnFrames frames([&](int idx) {
            if (idx == 0) {
                gate.knock_count = 1;
                return make_water_frame(1280, 720, /*idle_hud=*/false);
            }
            if (idx == 1) {
                gate.bite = true;
                reel_t0 = clk.now_s();
                return relaxed_frame.clone();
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
        ctx.knock_gate = &gate;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::AutoReelConfig cfg{};
        cfg.max_catches = 1;
        cfg.auto_eat = false;
        cfg.use_knock_audio = true;
        const auto res = petit::run_auto_reel(ctx, cfg);

        EXPECT_EQ(res.total_catches, 1);
        EXPECT_TRUE(count_logs_containing(logs, "检测到碰钩声（第 1 次）") >= 1);
        EXPECT_TRUE(count_logs_containing(logs, "碰钩声音+黄钩图标命中咬钩") >= 1);
        // 初始化 arm + 收线结算后重新 arm
        EXPECT_TRUE(gate.arm_calls >= 2);
        EXPECT_FALSE(gate.bite);
    }

    // D. 非空闲 HUD + 无视觉黄钩（被水花遮挡）时，音频 bite_detected() 触发视觉兜底并结算后重上膛。
    {
        SimClock clk(600.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        FixedCatchOcr ocr;
        MockKnockGate gate;
        std::vector<std::string> logs;
        double reel_t0 = -1.0;

        FnFrames frames([&](int idx) {
            if (idx == 0) {
                gate.bite = true;
                reel_t0 = clk.now_s();
                return make_water_frame(1280, 720, /*idle_hud=*/false);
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
        ctx.knock_gate = &gate;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::AutoReelConfig cfg{};
        cfg.max_catches = 1;
        cfg.auto_eat = false;
        cfg.use_knock_audio = true;
        const auto res = petit::run_auto_reel(ctx, cfg);

        EXPECT_EQ(res.total_catches, 1);
        EXPECT_TRUE(count_logs_containing(logs, "碰钩声音命中咬钩（视觉兜底）") >= 1);
        EXPECT_TRUE(gate.arm_calls >= 2);
    }

    // E. 关闭 use_knock_audio=false 时严格忽略 knock_gate（不调用 arm、不触发音频兜底）。
    {
        SimClock clk(650.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        MockKnockGate gate;
        gate.bite = true;
        bool stop = false;
        FnFrames frames([&](int idx) {
            if (idx >= 3) stop = true;
            return make_water_frame(1280, 720, /*idle_hud=*/false);
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.knock_gate = &gate;
        ctx.is_stopping = [&]() { return stop; };

        petit::AutoReelConfig cfg{};
        cfg.auto_eat = false;
        cfg.use_knock_audio = false;
        const auto res = petit::run_auto_reel(ctx, cfg);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(tb.total_ops(), 0);
        EXPECT_EQ(gate.arm_calls, 0);
    }
}

PETIT_TEST(ExploreAssistAudioFusionFallbackIdleBlockAndNoSilentRetract) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image tpl = make_synthetic_bite_tpl();
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(tpl, 1.0));

    auto make_assist_cfg = []() {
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
        cfg.auto_reel_use_knock_audio = true;
        return cfg;
    };

    // A. 7.5s+ 静默严禁自动收竿（0 触控）
    {
        SimClock clk(700.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        MockKnockGate gate;
        gate.silent_s = 15.0;
        gate.bite = false;

        FnFrames frames([&](int) {
            clk.advance_s(2.0);
            return make_water_frame(1280, 720, /*idle_hud=*/false);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.knock_gate = &gate;

        auto cfg = make_assist_cfg();
        cfg.max_ticks = 6;
        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_EQ(res.fish_caught, 0);
        EXPECT_EQ(tb.total_ops(), 0);
        EXPECT_TRUE(gate.arm_calls >= 1);
    }

    // B. 空闲 HUD 拦截杂音（0 触控 + 重上膛）
    {
        SimClock clk(800.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        MockKnockGate gate;

        FnFrames frames([&](int idx) {
            if (idx == 0) gate.bite = true;
            return make_water_frame(1280, 720, /*idle_hud=*/true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.knock_gate = &gate;

        auto cfg = make_assist_cfg();
        cfg.max_ticks = 3;
        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_EQ(res.fish_caught, 0);
        EXPECT_EQ(tb.total_ops(), 0);
        EXPECT_TRUE(gate.arm_calls >= 2);
        EXPECT_FALSE(gate.bite);
    }

    // C. 碰钩声音 + 放宽阈值黄钩图标联合命中
    {
        SimClock clk(900.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        FixedCatchOcr ocr;
        MockKnockGate gate;
        std::vector<std::string> logs;

        petit::Image relaxed_frame = make_water_frame(1280, 720, /*idle_hud=*/false);
        bool calibrated = false;
        petit::BiteDetectThresholds def_thr{};
        petit::BiteDetectThresholds rel_thr{};
        rel_thr.cc_threshold = std::max(0.50, def_thr.cc_threshold - def_thr.audio_relax_margin);
        rel_thr.sq_threshold = std::max(0.45, def_thr.sq_threshold - def_thr.audio_relax_margin);
        for (int rows = 1; rows <= tpl.height() - 4; ++rows) {
            auto cand_f = make_water_frame(1280, 720, /*idle_hud=*/false);
            const auto deg = make_contrast_degraded_tpl(tpl, rows);
            blit_bgr(cand_f, deg, 580, 310);
            if (!bite.detect(cand_f.view(), mapper, nullptr, nullptr, &def_thr).has_value() &&
                bite.detect(cand_f.view(), mapper, nullptr, nullptr, &rel_thr).has_value()) {
                relaxed_frame = std::move(cand_f);
                calibrated = true;
                break;
            }
        }
        EXPECT_TRUE(calibrated);

        double reel_t0 = -1.0;
        FnFrames frames([&](int idx) {
            if (idx == 0) {
                gate.knock_count = 1;
                return make_water_frame(1280, 720, /*idle_hud=*/false);
            }
            if (idx == 1) {
                gate.bite = true;
                reel_t0 = clk.now_s();
                return relaxed_frame.clone();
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
        ctx.knock_gate = &gate;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        auto cfg = make_assist_cfg();
        cfg.max_ticks = 4;
        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_EQ(res.fish_caught, 1);
        EXPECT_TRUE(count_logs_containing(logs, "碰钩声音+黄钩图标命中咬钩") >= 1);
        EXPECT_TRUE(gate.arm_calls >= 2);
    }

    // D. 非空闲 HUD + 无视觉黄钩：音频视觉兜底安全触发并在收线结束后重上膛
    {
        SimClock clk(1000.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        FixedCatchOcr ocr;
        MockKnockGate gate;
        std::vector<std::string> logs;
        double reel_t0 = -1.0;

        FnFrames frames([&](int idx) {
            if (idx == 0) {
                gate.bite = true;
                reel_t0 = clk.now_s();
                return make_water_frame(1280, 720, /*idle_hud=*/false);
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
        ctx.knock_gate = &gate;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        auto cfg = make_assist_cfg();
        cfg.max_ticks = 3;
        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_EQ(res.fish_caught, 1);
        EXPECT_TRUE(count_logs_containing(logs, "碰钩声音命中咬钩（视觉兜底）") >= 1);
        EXPECT_TRUE(gate.arm_calls >= 2);
    }

    // E. 关闭 auto_reel_use_knock_audio=false 时严格忽略 knock_gate（不调用 arm、不触发音频兜底）。
    {
        SimClock clk(1050.0);
        CountingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);
        PixelHudProbe hud;
        MockKnockGate gate;
        gate.bite = true;
        FnFrames frames([&](int) {
            return make_water_frame(1280, 720, /*idle_hud=*/false);
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.knock_gate = &gate;

        auto cfg = make_assist_cfg();
        cfg.auto_reel_use_knock_audio = false;
        cfg.max_ticks = 3;
        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_EQ(res.fish_caught, 0);
        EXPECT_EQ(tb.total_ops(), 0);
        EXPECT_EQ(gate.arm_calls, 0);
    }
}

PETIT_TEST(BiteDetectorEdgeSplashRecallAndAntiBeaconBrightSandGuard) {
    const std::filesystem::path res_root = find_repo_resource_dir();
    EXPECT_TRUE(!res_root.empty() && std::filesystem::is_regular_file(res_root / "image" / "fishing" / "bite_icon.png"));

    petit::ResourceResolver resolver(res_root, std::filesystem::path{});
    petit::BiteDetector det;
    auto loaded = det.load_from_resolver(resolver, 1.0);
    EXPECT_TRUE(loaded.ok() && loaded.value);

    auto tpl_res = petit::load_png_file(res_root / "image" / "fishing" / "bite_icon.png");
    EXPECT_TRUE(tpl_res.ok());
    const petit::Image tpl_native = petit::to_bgr24(tpl_res.value.view());
    const double tpl_scale = resolver.resolve_image_scale_factor("fishing/bite_icon.png");
    const petit::Image tpl_720 =
        (std::abs(tpl_scale - 1.0) > 1e-3)
            ? petit::resize(tpl_native.view(),
                            std::max(8, static_cast<int>(std::lround(tpl_native.width() * tpl_scale))),
                            std::max(8, static_cast<int>(std::lround(tpl_native.height() * tpl_scale))),
                            petit::InterpMode::Area)
            : tpl_native.clone();

    petit::CoordMapper mapper(1280, 720);

    // 1. 真实黄钩气泡左侧叠加 ~25% 亮白水花遮挡：原始全像素 CC 跌破 0.78 主阈值，
    //    新形态 + 抗水花掩膜二次校验必须精准找回且耗时低。
    {
        petit::Image splash_pond(1280, 720, 3);
        splash_pond.fill_bgr(77, 143, 77);
        const int bx = 560, by = 300;
        draw_disk_bgr(splash_pond, bx, by, 23.0, 50, 169, 218);
        draw_disk_bgr(splash_pond, bx, by, 16.0, 104, 213, 243);
        const int ox = bx - tpl_720.width() / 2;
        const int oy = by - tpl_720.height() / 2;
        blit_bgr(splash_pond, tpl_720, ox, oy);
        // 在左侧边缘叠加亮白水花条（覆盖模板约 24% 面积）
        splash_pond.fill_rect_bgr({ox - 3, oy + 1, 9, tpl_720.height() - 4}, 244, 248, 250);

        const petit::ImageView patch = splash_pond.view().subview({ox, oy, tpl_720.width(), tpl_720.height()});
        const double raw_cc = petit::match_patch_score(patch, tpl_720.view(), petit::MatchMethod::CCoeffNormed);
        EXPECT_TRUE(raw_cc < petit::BiteDetector::kCcThreshold);
        EXPECT_TRUE(raw_cc >= 0.56);

        petit::BiteDetectStats st{};
        const auto t0 = std::chrono::steady_clock::now();
        const auto hit = det.detect(splash_pond.view(), mapper, &st);
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        EXPECT_TRUE(hit.has_value());
        EXPECT_TRUE(hit->from_morph_fallback);
        EXPECT_TRUE(st.used_morph_fallback);
        EXPECT_FALSE(st.used_full_frame_full_res);
        EXPECT_TRUE(std::abs((hit->box.x + hit->box.w / 2) - bx) <= 4);
        EXPECT_TRUE(std::abs((hit->box.y + hit->box.h / 2) - by) <= 4);
        // 宿主机 Release 通常 <1ms；留足抖动余量但守住高速不退化
        EXPECT_TRUE(elapsed_ms < 25.0);
    }

    // 2. 任务方向信标（干净与叠加水花，在音频放宽阈值下）必须 0 误报。
    petit::BiteDetectThresholds audio_relaxed{};
    audio_relaxed.cc_threshold = 0.66;
    audio_relaxed.sq_threshold = 0.58;
    for (bool add_splash : {false, true}) {
        petit::Image beacon(1280, 720, 3);
        beacon.fill_bgr(96, 112, 128);
        const int qx = 660, qy = 420;
        draw_disk_bgr(beacon, qx, qy, 18.0, 114, 233, 255);
        draw_disk_bgr(beacon, qx, qy, 9.0, 64, 69, 71);
        draw_disk_bgr(beacon, qx, qy, 3.0, 214, 231, 234);
        beacon.fill_rect_bgr({qx - 5, qy + 20, 11, 8}, 114, 233, 255);
        if (add_splash) {
            beacon.fill_rect_bgr({qx - 14, qy - 12, 7, 22}, 244, 248, 250);
        }
        EXPECT_FALSE(det.detect(beacon.view(), mapper, nullptr, nullptr, &audio_relaxed).has_value());
    }

    // 3. 亮金沙滩 + 白浪水花 + 同色系虫/钳/信标资产（含叠加白水花）在音频放宽阈值下均必须 0 误报。
    {
        petit::Image bright_sand(1280, 720, 3);
        bright_sand.fill_bgr(70, 195, 245);
        bright_sand.fill_rect_bgr({480, 280, 38, 44}, 246, 249, 252);
        bright_sand.fill_rect_bgr({512, 290, 24, 28}, 95, 200, 240);
        EXPECT_FALSE(det.detect(bright_sand.view(), mapper, nullptr, nullptr, &audio_relaxed).has_value());
    }
    for (const char* neg_rel :
         {"exploration/bug_catch_icon.png", "exploration/tongs_catch_icon.png", "nav/beacon_bullseye.png"}) {
        const auto neg_path = res_root / "image" / neg_rel;
        if (!std::filesystem::is_regular_file(neg_path)) continue;
        auto neg_img = petit::load_png_file(neg_path);
        if (!neg_img.ok()) continue;
        const petit::Image neg_bgr = petit::to_bgr24(neg_img.value.view());
        const double ns = resolver.resolve_image_scale_factor(neg_rel);
        const petit::Image neg_720 =
            (std::abs(ns - 1.0) > 1e-3)
                ? petit::resize(neg_bgr.view(),
                                std::max(8, static_cast<int>(std::lround(neg_bgr.width() * ns))),
                                std::max(8, static_cast<int>(std::lround(neg_bgr.height() * ns))),
                                petit::InterpMode::Area)
                : neg_bgr.clone();
        for (bool add_splash : {false, true}) {
            petit::Image neg_frame(1280, 720, 3);
            neg_frame.fill_bgr(77, 143, 77);
            blit_bgr(neg_frame, neg_720, 600, 300);
            if (add_splash) {
                neg_frame.fill_rect_bgr({600, 302, 7, std::max(8, neg_720.height() - 4)}, 245, 248, 250);
            }
            EXPECT_FALSE(det.detect(neg_frame.view(), mapper, nullptr, nullptr, &audio_relaxed).has_value());
        }
    }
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
