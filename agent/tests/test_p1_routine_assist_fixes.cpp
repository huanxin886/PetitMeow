#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/task_internal.hpp"

namespace {

class HookClock final : public petit::IClock {
public:
    double t = 10.0;
    std::vector<double> sleeps;
    std::function<void(double, double)> on_sleep;

    double now_s() const override { return t; }
    void sleep_s(double seconds) override {
        sleeps.push_back(seconds);
        if (seconds > 0.0) {
            t += seconds;
        }
        if (on_sleep) {
            on_sleep(seconds, t);
        }
    }
};

class ScriptResultFrames final : public petit::IFrameSource {
public:
    std::function<petit::Result<petit::Image>(int)> fn;
    int calls = 0;

    explicit ScriptResultFrames(std::function<petit::Result<petit::Image>(int)> f) : fn(std::move(f)) {}

    petit::Result<petit::Image> capture() override {
        return fn(calls++);
    }
};

class HookTouch final : public petit::ITouchBackend {
public:
    struct HoldEvent {
        int contact = 0;
        int x = 0;
        int y = 0;
        double down_t = 0.0;
        double up_t = 0.0;
    };

    explicit HookTouch(const petit::IClock* clk = nullptr) : clock_(clk) {}

    bool allow_down = true;
    bool allow_up = true;
    bool allow_click = true;
    int down_calls = 0;
    int move_calls = 0;
    int up_calls = 0;
    int click_calls = 0;
    std::vector<petit::Point> clicks;
    std::vector<petit::Point> downs;
    std::vector<HoldEvent> holds;
    std::function<void(int, int)> on_click;
    std::function<void(int, int, int)> on_down;
    std::function<void(int)> on_up;

    bool touch_down(int contact, int x, int y, int) override {
        ++down_calls;
        if (!allow_down) return false;
        downs.push_back({x, y});
        active_contact_ = contact;
        active_x_ = x;
        active_y_ = y;
        active_down_t_ = clock_ ? clock_->now_s() : 0.0;
        if (on_down) on_down(contact, x, y);
        return true;
    }

    bool touch_move(int, int, int, int) override {
        ++move_calls;
        return true;
    }

    bool touch_up(int contact) override {
        ++up_calls;
        if (!allow_up) return false;
        holds.push_back({contact, active_x_, active_y_, active_down_t_, clock_ ? clock_->now_s() : 0.0});
        if (on_up) on_up(contact);
        return true;
    }

    bool click(int x, int y, int, int) override {
        ++click_calls;
        if (!allow_click) return false;
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }

    bool swipe(int, int, int, int, int, int, int) override { return true; }

private:
    const petit::IClock* clock_ = nullptr;
    int active_contact_ = 0;
    int active_x_ = 0;
    int active_y_ = 0;
    double active_down_t_ = 0.0;
};

petit::Image make_solid_frame(std::uint8_t b = 50, std::uint8_t g = 75, std::uint8_t r = 60) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(b, g, r);
    return img;
}

void blit_patch(petit::Image& dst, const petit::Image& src, int x0, int y0) {
    for (int y = 0; y < src.height(); ++y) {
        const int dy = y0 + y;
        if (dy < 0 || dy >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            const int dx = x0 + x;
            if (dx < 0 || dx >= dst.width()) continue;
            const std::uint8_t* sp = src.ptr(x, y);
            if (src.channels() >= 4 && sp[3] < 128) continue;
            dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
        }
    }
}

petit::Image make_host_idle_template() {
    petit::Image img(140, 180, 3);
    img.fill_bgr(40, 45, 50);
    for (int y = 0; y < 180; y += 20) {
        img.fill_rect_bgr({10, y, 120, 8}, 180, 175, 170);
    }
    return img;
}

petit::Image make_host_pose_a_template() {
    petit::Image img(140, 180, 3);
    img.fill_bgr(35, 40, 45);
    for (int x = 10; x < 130; x += 24) {
        img.fill_rect_bgr({x, 15, 10, 150}, 60, 210, 240);
    }
    return img;
}

petit::Image make_rhythm_frame(petit::RhythmBanner banner,
                               const petit::Image& host_patch,
                               const petit::CoordMapper& mapper) {
    petit::Image img = make_solid_frame(42, 48, 55);
    const petit::Rect broi = mapper.roi("rhythm_banner");
    if (banner == petit::RhythmBanner::Listen) {
        img.fill_rect_bgr({broi.x + 20, broi.y + 10, 140, 24}, 245, 245, 245);
    } else if (banner == petit::RhythmBanner::Play) {
        img.fill_rect_bgr({broi.x + 20, broi.y + 10, 140, 24}, 40, 220, 245);
    }
    const petit::Rect hroi = mapper.roi("rhythm_host");
    blit_patch(img, host_patch, hroi.x, hroi.y);
    return img;
}

} // namespace

// ============================================================================
// Astra 02-04：节拍演奏等待循环退出后必须复查 should_stop()，停止不打多余拍、
// 不记入完成曲数，且两处调用点（run_auto_rhythm / run_exploration_assist）同步收口。
// ============================================================================
PETIT_TEST(Astra0204RhythmStopCheckAndCallerPropagation) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image idle_tpl = make_host_idle_template();
    const petit::Image pose_a_tpl = make_host_pose_a_template();
    const petit::Image f_listen_idle = make_rhythm_frame(petit::RhythmBanner::Listen, idle_tpl, mapper);
    const petit::Image f_listen_a = make_rhythm_frame(petit::RhythmBanner::Listen, pose_a_tpl, mapper);
    const petit::Image f_play = make_rhythm_frame(petit::RhythmBanner::Play, idle_tpl, mapper);
    const petit::Image f_none = make_solid_frame(42, 48, 55);

    auto make_vision = [&]() {
        petit::VisionBundle vb;
        vb.rhythm.add_host_template(petit::RhythmPose::Idle, idle_tpl);
        vb.rhythm.add_host_template(petit::RhythmPose::A, pose_a_tpl);
        return vb;
    };

    // 1. 正例：完整 Listen -> Play -> 无横幅退出，run_auto_rhythm 精准打拍并记 1 曲完成。
    {
        HookClock clock;
        clock.t = 0.0;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        auto vb = make_vision();

        ScriptResultFrames frames([&](int) {
            const double t = clock.now_s();
            if (t < 0.25) return petit::Result<petit::Image>::success(f_listen_idle);
            if (t < 0.65) return petit::Result<petit::Image>::success(f_listen_a);
            if (t < 1.00) return petit::Result<petit::Image>::success(f_listen_idle);
            if (t < 1.90) return petit::Result<petit::Image>::success(f_play);
            return petit::Result<petit::Image>::success(f_none);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::AutoRhythmConfig cfg{};
        cfg.max_songs = 1;
        cfg.replay_bias_ms = 0;
        const auto res = petit::run_auto_rhythm(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.songs_completed, 1);
        EXPECT_EQ(res.bars_replayed, 1);
        EXPECT_EQ(res.notes_played, 1);
        EXPECT_EQ(touch_be.down_calls, 1);
        EXPECT_EQ(touch_be.up_calls, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. 反例（核心 02-04）：在 Play 音符最后几毫秒紧对齐等待期间请求停止，
    //    绝不多打一拍（0 down/up）、不增加 notes_played、不计入 songs_completed、不打完成日志。
    {
        HookClock clock;
        clock.t = 0.0;
        bool stop_flag = false;
        clock.on_sleep = [&](double s, double now_t) {
            // 在进入 1ms 细粒度紧对齐等待循环时立刻触发停止信号。
            if (now_t >= 1.0 && std::abs(s - 0.001) < 1e-6) {
                stop_flag = true;
            }
        };

        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        auto vb = make_vision();
        std::vector<std::string> logs;

        ScriptResultFrames frames([&](int) {
            const double t = clock.now_s();
            if (t < 0.25) return petit::Result<petit::Image>::success(f_listen_idle);
            if (t < 0.65) return petit::Result<petit::Image>::success(f_listen_a);
            if (t < 1.00) return petit::Result<petit::Image>::success(f_listen_idle);
            return petit::Result<petit::Image>::success(f_play);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.is_stopping = [&]() { return stop_flag; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::AutoRhythmConfig cfg{};
        cfg.max_songs = 1;
        cfg.replay_bias_ms = 0;
        const auto res = petit::run_auto_rhythm(ctx, cfg);
        EXPECT_TRUE(stop_flag);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.songs_completed, 0);
        EXPECT_EQ(res.notes_played, 0);
        EXPECT_EQ(touch_be.down_calls, 0);
        EXPECT_EQ(touch_be.up_calls, 0);
        EXPECT_EQ(guard.active_count(), 0);
        for (const auto& line : logs) {
            EXPECT_TRUE(line.find("完成第") == std::string::npos);
        }
    }

    // 3. 反例（调用点 2：run_exploration_assist）：节拍等待期间停止不计 rhythm_songs 且不打多余拍。
    {
        HookClock clock;
        clock.t = 10.0;
        bool stop_flag = false;
        clock.on_sleep = [&](double s, double now_t) {
            if (now_t >= 11.0 && std::abs(s - 0.001) < 1e-6) {
                stop_flag = true;
            }
        };

        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        auto vb = make_vision();

        ScriptResultFrames frames([&](int) {
            const double rel = clock.now_s() - 10.0;
            if (rel < 0.25) return petit::Result<petit::Image>::success(f_listen_idle);
            if (rel < 0.65) return petit::Result<petit::Image>::success(f_listen_a);
            if (rel < 1.00) return petit::Result<petit::Image>::success(f_listen_idle);
            return petit::Result<petit::Image>::success(f_play);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::ExplorationAssistConfig ecfg{};
        ecfg.enable_rhythm = true;
        ecfg.enable_dialogue = false;
        ecfg.enable_auto_eat = false;
        ecfg.enable_auto_reel = false;
        ecfg.enable_pickup = false;
        ecfg.enable_auto_jump = false;
        ecfg.enable_tongs = false;
        ecfg.enable_bug_catch = false;
        ecfg.enable_cooking = false;
        ecfg.max_ticks = 4;
        const auto res = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_TRUE(stop_flag);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.rhythm_songs, 0);
        EXPECT_EQ(touch_be.down_calls, 0);
        EXPECT_EQ(touch_be.up_calls, 0);
    }

    // 4. 反例：按下失败时绝不调用 up(0) 且不计音符；截屏失败时返回 CaptureFailed 且不计完成。
    {
        HookClock clock;
        clock.t = 0.0;
        HookTouch touch_be(&clock);
        touch_be.allow_down = false;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        auto vb = make_vision();

        ScriptResultFrames frames([&](int) {
            const double t = clock.now_s();
            if (t < 0.25) return petit::Result<petit::Image>::success(f_listen_idle);
            if (t < 0.65) return petit::Result<petit::Image>::success(f_listen_a);
            if (t < 1.00) return petit::Result<petit::Image>::success(f_listen_idle);
            if (t < 1.90) return petit::Result<petit::Image>::success(f_play);
            return petit::Result<petit::Image>::success(f_none);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        int bars = 0;
        int notes = 0;
        const auto end = petit::detail::run_single_rhythm_session(ctx, 0.0, bars, notes);
        EXPECT_EQ(end, petit::detail::RhythmSessionEnd::Completed);
        EXPECT_EQ(bars, 1);
        EXPECT_EQ(notes, 0);
        EXPECT_EQ(touch_be.down_calls, 1);
        EXPECT_EQ(touch_be.up_calls, 0);

        // 截屏失败分支
        ScriptResultFrames fail_frames([&](int idx) {
            if (idx == 0) return petit::Result<petit::Image>::success(f_listen_idle);
            return petit::Result<petit::Image>::failure("frame lost");
        });
        ctx.frames = &fail_frames;
        petit::AutoRhythmConfig cfg{};
        cfg.max_songs = 1;
        const auto fail_res = petit::run_auto_rhythm(ctx, cfg);
        EXPECT_FALSE(fail_res.ok);
        EXPECT_EQ(fail_res.songs_completed, 0);
        EXPECT_TRUE(fail_res.message.find("截屏失败") != std::string::npos);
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
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
