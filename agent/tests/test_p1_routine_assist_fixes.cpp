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
#include "petit/json_lite.hpp"
#include "petit/planet_gift.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/explore/rhythm_session.hpp"

namespace petit::detail {
RedeemStatus classify_redeem_inline_error_status(std::string_view err_text);

enum class WorldProbeVerdict {
    NotReady,
    BlankSplash,
    LoadingScreen,
    BlockingOverlay,
    ReadyOcrHud,
    ReadyIconHud,
};

struct WorldProbeClassification {
    WorldProbeVerdict verdict = WorldProbeVerdict::NotReady;
    StartGameStage observed_stage = StartGameStage::WaitingLaunch;
    bool login_guard = false;
    std::string detail;
};

WorldProbeClassification classify_world_ready_probe_frame(TaskContext& ctx, const ImageView& fv);
} // namespace petit::detail

namespace {

class RecordingTextInput final : public petit::IInputTextProvider {
public:
    std::vector<std::string> texts;
    bool allow = true;
    bool input_text(std::string_view text) override {
        texts.emplace_back(text);
        return allow;
    }
};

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
    std::vector<petit::Point> attempted_clicks;
    std::vector<petit::Point> downs;
    std::vector<HoldEvent> holds;
    std::function<bool(int, int)> click_filter;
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
        attempted_clicks.push_back({x, y});
        if (!allow_click || (click_filter && !click_filter(x, y))) return false;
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

class LambdaOcr final : public petit::IOcrProvider {
public:
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;

    explicit LambdaOcr(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> f)
        : fn(std::move(f)) {}

    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn ? fn(frame, roi) : std::vector<petit::OcrHit>{};
    }
};

class FixedHudProbe final : public petit::IHudProbe {
public:
    bool idle = true;
    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return false; }
};

petit::Image make_synthetic_yellow_icon() {
    petit::Image tpl(38, 38, petit::PixelFormat::BGRA32, 0);
    for (int y = 2; y < 36; ++y) {
        for (int x = 2; x < 36; ++x) {
            const double dx = x - 18.5;
            const double dy = y - 18.5;
            if (dx * dx + dy * dy <= 15.5 * 15.5) {
                std::uint8_t* p = tpl.ptr(x, y);
                p[0] = 28;
                p[1] = 212;
                p[2] = 248;
                p[3] = 255;
            }
        }
    }
    for (int y = 10; y < 28; ++y) {
        for (int x = 14; x < 24; ++x) {
            std::uint8_t* p = tpl.ptr(x, y);
            p[0] = 242;
            p[1] = 242;
            p[2] = 242;
            p[3] = 255;
        }
    }
    return tpl;
}

void stamp_zero_hunger(petit::Image& img, const petit::CoordMapper& mapper) {
    const petit::Rect hroi = mapper.bottom_anchored_roi("hunger_zero", 0);
    const int x0 = hroi.x + 14;
    const int y0 = hroi.y + 12;
    img.fill_rect_bgr({x0, y0, 12, 3}, 15, 115, 245);
    img.fill_rect_bgr({x0, y0 + 13, 12, 3}, 15, 115, 245);
    img.fill_rect_bgr({x0, y0, 3, 16}, 15, 115, 245);
    img.fill_rect_bgr({x0 + 9, y0, 3, 16}, 15, 115, 245);
}

void stamp_mobile_food_disc(petit::Image& img, const petit::CoordMapper& mapper) {
    const petit::Rect slot = mapper.bottom_anchored_roi("food_slot", 0);
    const double cx = static_cast<double>(slot.x) + static_cast<double>(slot.w) * 0.5;
    const double cy = static_cast<double>(slot.y) + static_cast<double>(slot.h) * 0.5;
    const double r = 34.0 * mapper.scale();
    const double r2 = r * r;
    for (int y = std::max(0, slot.y); y < std::min(img.height(), slot.bottom()); ++y) {
        const double dy = static_cast<double>(y) - cy;
        for (int x = std::max(0, slot.x); x < std::min(img.width(), slot.right()); ++x) {
            const double dx = static_cast<double>(x) - cx;
            if (dx * dx + dy * dy <= r2) {
                img.set_bgr(x, y, 52, 56, 62);
            }
        }
    }
}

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

// ============================================================================
// Astra 02-05：捕虫/赶海钳触发补体力后必须重新截帧再做判定（不复用吃前旧帧），
// hold_click_action 在停控/按下失败/原位黄标未消失时绝不提前计入捕获成功。
// ============================================================================
PETIT_TEST(Astra0205BugAndTongsEatRecaptureAndConfirm) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image yellow_tpl = make_synthetic_yellow_icon();

    const petit::Image plain_world = make_solid_frame(50, 85, 50);
    petit::Image bug_world = plain_world.clone();
    blit_patch(bug_world, yellow_tpl, 560, 280);

    // 1. 反例：吃食前画面同时出现零体力与黄标，吃食恢复后新帧目标已飞走 -> 必须重截帧，0 挥网、0 捕获。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        bool ate = false;
        touch_be.on_click = [&](int, int) { ate = true; };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.yellow_catch.set_bug_template(yellow_tpl);
        petit::FoodVision food;
        FixedHudProbe hud;

        petit::Image pre_eat_bug_frame = bug_world.clone();
        stamp_mobile_food_disc(pre_eat_bug_frame, mapper);
        stamp_zero_hunger(pre_eat_bug_frame, mapper);

        petit::Image post_eat_empty_frame = plain_world.clone();
        stamp_mobile_food_disc(post_eat_empty_frame, mapper);

        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(ate ? post_eat_empty_frame : pre_eat_bug_frame);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.food = &food;
        ctx.hud_probe = &hud;

        petit::YellowCatchTaskConfig cfg{};
        cfg.max_catches = 1;
        cfg.max_ticks = 2;
        cfg.auto_eat = true;
        cfg.use_cached_map = false;
        const auto res = petit::run_auto_bug_catch(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.eat_actions, 1);
        EXPECT_EQ(res.bugs_caught, 0);
        EXPECT_EQ(touch_be.down_calls, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. 反例：按下失败 -> 不调用 up、不计入捕获成功。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.allow_down = false;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.yellow_catch.set_tongs_template(yellow_tpl);

        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(bug_world);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::YellowCatchTaskConfig cfg{};
        cfg.max_catches = 1;
        cfg.max_ticks = 2;
        cfg.auto_eat = false;
        cfg.use_cached_map = false;
        const auto res = petit::run_auto_tongs(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.tongs_caught, 0);
        EXPECT_TRUE(touch_be.down_calls >= 1);
        EXPECT_EQ(touch_be.up_calls, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. 反例：hold_click_action 长按中途收到停止 -> 必须安全释放 up(0)，且绝不计入捕获成功。
    {
        HookClock clock;
        bool stop_flag = false;
        HookTouch touch_be(&clock);
        clock.on_sleep = [&](double, double) {
            if (touch_be.down_calls > 0) {
                stop_flag = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.yellow_catch.set_bug_template(yellow_tpl);

        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(touch_be.up_calls > 0 ? plain_world : bug_world);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::YellowCatchTaskConfig cfg{};
        cfg.max_catches = 1;
        cfg.max_ticks = 3;
        cfg.auto_eat = false;
        cfg.use_cached_map = false;
        const auto res = petit::run_auto_bug_catch(ctx, cfg);
        EXPECT_TRUE(stop_flag);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.bugs_caught, 0);
        EXPECT_EQ(touch_be.down_calls, 1);
        EXPECT_EQ(touch_be.up_calls, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4. 反例：长按完整释放但次帧黄标原位保持且无任何捕获反馈 -> 绝不误计入成功。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.yellow_catch.set_tongs_template(yellow_tpl);

        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(bug_world);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::YellowCatchTaskConfig cfg{};
        cfg.max_catches = 1;
        cfg.max_ticks = 2;
        cfg.auto_eat = false;
        cfg.use_cached_map = false;
        const auto res = petit::run_auto_tongs(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.tongs_caught, 0);
        EXPECT_TRUE(touch_be.up_calls >= 1);
    }

    // 5. 正例：长按完成后次帧黄标消失 -> 确认捕获成功 +1 并提前满足 max_catches=1。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.yellow_catch.set_bug_template(yellow_tpl);

        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(touch_be.up_calls > 0 ? plain_world : bug_world);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::YellowCatchTaskConfig cfg{};
        cfg.max_catches = 1;
        cfg.max_ticks = 4;
        cfg.auto_eat = false;
        cfg.use_cached_map = false;
        const auto res = petit::run_auto_bug_catch(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.bugs_caught, 1);
        EXPECT_EQ(touch_be.up_calls, 1);
    }

    // 6. 正例：长按完成后次帧虽仍见黄标但出现捕获反馈 OCR（奖励提示）-> 确认捕获成功 +1。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.yellow_catch.set_tongs_template(yellow_tpl);

        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(bug_world);
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (touch_be.up_calls > 0 && roi == mapper.roi("center_toast")) {
                return {{"获得寄居蟹 x1", {520, 320, 220, 32}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::YellowCatchTaskConfig cfg{};
        cfg.max_catches = 1;
        cfg.max_ticks = 4;
        cfg.auto_eat = false;
        cfg.use_cached_map = false;
        const auto res = petit::run_auto_tongs(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.tongs_caught, 1);
    }
}

// ============================================================================
// Astra 02-08：兑换码等待提交超时或截屏失败时严禁盲点固定坐标 submit_fb；
// 内联红字无法识别返回 RedeemStatus::Unknown 时归入可重试队列而非强判 TerminalFailed。
// ============================================================================
PETIT_TEST(Astra0208RedeemSkipBlindSubmitAndUnknownRetry) {
    petit::CoordMapper mapper(1280, 720);

    // 0. 纯函数核验：空 OCR 与不可分类文案保持 Unknown，明确已兑换才判 TerminalFailed。
    EXPECT_EQ(petit::detail::classify_redeem_inline_error_status(""), petit::RedeemStatus::Unknown);
    EXPECT_EQ(petit::detail::classify_redeem_inline_error_status("网络抖动请稍候"), petit::RedeemStatus::Retryable);
    EXPECT_EQ(petit::detail::classify_redeem_inline_error_status("神秘异常提示"), petit::RedeemStatus::Unknown);
    EXPECT_EQ(petit::detail::classify_redeem_inline_error_status("该兑换码已被使用"), petit::RedeemStatus::TerminalFailed);

    auto any_click_near_submit = [](const std::vector<petit::Point>& clicks) {
        for (const auto& pt : clicks) {
            if (pt.x >= 500 && pt.x <= 780 && pt.y >= 410 && pt.y <= 495) {
                return true;
            }
        }
        return false;
    };

    // 1. 反例：提交按钮始终处于冷却倒计时直至 7.5s 超时 -> 严禁盲点 submit_fb，安全跳过入 retryable_codes。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        ScriptResultFrames frames([](int) { return petit::Result<petit::Image>::success(make_solid_frame()); });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            if (roi.y == 405 && roi.h == 95) return {{"兑换（5s）", {604, 440, 101, 24}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "CODE_CD_TIMEOUT";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.total_attempted, 1);
        EXPECT_EQ(res.succeeded, 0);
        EXPECT_EQ(res.already_or_invalid, 0);
        EXPECT_EQ(res.retryable_errors, 1);
        EXPECT_EQ(res.terminal_codes.size(), std::size_t{0});
        EXPECT_EQ(res.retryable_codes.size(), std::size_t{1});
        EXPECT_EQ(res.retryable_codes[0], std::string("CODE_CD_TIMEOUT"));
        EXPECT_FALSE(any_click_near_submit(touch_be.clicks));
    }

    // 2. 反例：进入提交按钮等待循环时截屏失败 -> 严禁盲点 submit_fb，返回 ok=false 且该码归入可重试。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        ScriptResultFrames frames([&](int) {
            if (!input.texts.empty()) {
                return petit::Result<petit::Image>::failure("capture timeout");
            }
            return petit::Result<petit::Image>::success(make_solid_frame());
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "CODE_CAP_FAIL";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.total_attempted, 1);
        EXPECT_EQ(res.already_or_invalid, 0);
        EXPECT_EQ(res.retryable_errors, 1);
        EXPECT_EQ(res.retryable_codes.size(), std::size_t{1});
        EXPECT_FALSE(any_click_near_submit(touch_be.clicks));
    }

    // 3. 反例：提交后出现珊瑚红内联红字，但 OCR 返回空（无法识别）-> 归入 retryable_codes，
    //    绝不强判 TerminalFailed，绝不写入 terminal_codes 或发射终态 metric。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        bool submitted = false;
        touch_be.on_click = [&](int x, int y) {
            if (x >= 550 && x <= 730 && y >= 420 && y <= 480) {
                submitted = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        std::vector<std::string> logs;

        ScriptResultFrames frames([&](int) {
            petit::Image img = make_solid_frame();
            if (submitted) {
                // BGR 珊瑚红内联错误气泡（对应 RGB≈(201, 100, 72)）
                img.fill_rect_bgr({543, 239, 194, 38}, 72, 100, 201);
            }
            return petit::Result<petit::Image>::success(img);
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            if (roi.y == 405 && roi.h == 95) return {{"兑换", {615, 440, 50, 24}, 0.99}};
            // inline_err_roi 故意返回空，模拟红字 OCR 无法识别。
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "CODE_RED_UNREADABLE";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(submitted);
        EXPECT_EQ(res.total_attempted, 1);
        EXPECT_EQ(res.succeeded, 0);
        EXPECT_EQ(res.already_or_invalid, 0);
        EXPECT_EQ(res.retryable_errors, 1);
        EXPECT_EQ(res.terminal_codes.size(), std::size_t{0});
        EXPECT_EQ(res.retryable_codes.size(), std::size_t{1});
        EXPECT_EQ(res.retryable_codes[0], std::string("CODE_RED_UNREADABLE"));
        for (const auto& line : logs) {
            EXPECT_TRUE(line.find("\"redeem_outcome\"") == std::string::npos);
        }
    }

    // 4. 正例：内联红字明确识别出「兑换码已被使用」-> 准确归入 terminal_codes 并写终态 metric。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        bool submitted = false;
        touch_be.on_click = [&](int x, int y) {
            if (x >= 550 && x <= 730 && y >= 420 && y <= 480) {
                submitted = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        std::vector<std::string> logs;

        ScriptResultFrames frames([&](int) {
            petit::Image img = make_solid_frame();
            if (submitted) {
                img.fill_rect_bgr({543, 239, 194, 38}, 72, 100, 201);
            }
            return petit::Result<petit::Image>::success(img);
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            if (roi.y == 405 && roi.h == 95) return {{"兑换", {615, 440, 50, 24}, 0.99}};
            if (submitted && roi.y == 225 && roi.h == 68) {
                return {{"兑换码已被使用", {568, 247, 144, 21}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "CODE_USED_EXACT";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.already_or_invalid, 1);
        EXPECT_EQ(res.retryable_errors, 0);
        EXPECT_EQ(res.terminal_codes.size(), std::size_t{1});
        EXPECT_EQ(res.terminal_codes[0], std::string("CODE_USED_EXACT"));
        bool saw_terminal_metric = false;
        for (const auto& line : logs) {
            if (line.find("\"redeem_outcome\"") != std::string::npos &&
                line.find("\"CODE_USED_EXACT\"") != std::string::npos &&
                line.find("\"redeemed\"") != std::string::npos) {
                saw_terminal_metric = true;
            }
        }
        EXPECT_TRUE(saw_terminal_metric);
    }
}

// ============================================================================
// Astra 02-20：邮件/活动/收藏/街市循环内 !capture.ok() 必须设置 res.ok=false 并附
// 可定位原因（严禁假报成功）；关键点击前须核验弹窗与页面状态，点后须核验弹窗/变化。
// ============================================================================
PETIT_TEST(Astra0220RoutineCaptureFailureAndNextFrameVerify) {
    petit::CoordMapper mapper(1280, 720);

    // 1. 飞件箱：循环内第 2 次截屏失败必报 ok=false；静态按钮无弹窗无变化绝不误计数；
    //    点击前遇到奖励弹窗先清弹窗再领取，确认弹窗或按钮消失后准确计数。
    {
        // (1a) 切页后领取扫描阶段截屏失败 -> res.ok == false 且含原因。
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int idx) {
            if (idx <= 1) return petit::Result<petit::Image>::success(make_solid_frame());
            return petit::Result<petit::Image>::failure("mail cap lost");
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 100 && roi.x < 100) return {{"飞件箱", {40, 30, 80, 30}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_mail(ctx, petit::ClaimMailConfig{false});
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("mail cap lost") != std::string::npos);
    }
    {
        // (1b) 点击「领取全部」后既无奖励弹窗、按钮也原封不动 -> 绝不计入 claimed_count。
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int) { return petit::Result<petit::Image>::success(make_solid_frame()); });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 100 && roi.x < 100) return {{"飞件箱", {40, 30, 80, 30}, 0.99}};
            if (roi.y >= 600 && roi.x >= 200) return {{"领取全部", {280, 645, 90, 32}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_mail(ctx, petit::ClaimMailConfig{false});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.claimed_count, 0);
        EXPECT_TRUE(res.claim_unverified);
    }
    {
        // (1c) 点击前有阻塞奖励弹窗 -> 先清弹窗防误点，再点领取并确认奖励弹窗 -> claimed_count=1。
        HookClock clock;
        HookTouch touch_be(&clock);
        bool popup_visible = true;
        bool mail_claimed = false;
        int claim_clicks = 0;
        touch_be.on_click = [&](int x, int y) {
            const bool hit_blank =
                (std::abs(x - 640) <= 40 && std::abs(y - 675) <= 40) ||
                (std::abs(x - 160) <= 40 && std::abs(y - 540) <= 40);
            if (popup_visible && hit_blank) {
                popup_visible = false;
            } else if (!popup_visible && y >= 615 && x >= 240 && x <= 500) {
                ++claim_clicks;
                mail_claimed = true;
                popup_visible = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int) { return petit::Result<petit::Image>::success(make_solid_frame()); });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (popup_visible && roi == mapper.roi("reward_prompt")) {
                return {{"点击空白处继续", {540, 620, 200, 32}, 0.99}};
            }
            if (roi.y < 100 && roi.x < 100) return {{"飞件箱", {40, 30, 80, 30}, 0.99}};
            if (!mail_claimed && roi.y >= 600 && roi.x >= 200) {
                return {{"领取全部", {280, 645, 90, 32}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_mail(ctx, petit::ClaimMailConfig{false});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(claim_clicks, 1);
        EXPECT_EQ(res.claimed_count, 1);
        EXPECT_TRUE(res.popups_dismissed >= 2);
    }

    // 2. 活动中心：循环内截屏失败报 ok=false；静态按钮原位不变绝不无限重刷误计数。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int idx) {
            if (idx <= 1) return petit::Result<petit::Image>::success(make_solid_frame());
            return petit::Result<petit::Image>::failure("events cap lost");
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x < 100 && roi.y < 100) return {{"活动中心", {40, 30, 100, 30}, 0.99}};
            if (roi.x < 100 && roi.y >= 120) return {{"每日签到", {60, 180, 110, 32}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_events(ctx, petit::ClaimEventsConfig{3});
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("events cap lost") != std::string::npos);
    }
    {
        // 活动按钮点击后始终原地不变且无弹窗 -> 不计数并立即停止该页签循环。
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int) { return petit::Result<petit::Image>::success(make_solid_frame()); });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x < 100 && roi.y < 100) return {{"活动中心", {40, 30, 100, 30}, 0.99}};
            if (roi.x < 100 && roi.y >= 120) return {{"每日签到", {60, 180, 110, 32}, 0.99}};
            if (roi.x >= 270 && roi.y < 200) return {{"一键领取", {920, 520, 100, 36}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_events(ctx, petit::ClaimEventsConfig{5});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.claimed_count, 0);
        EXPECT_TRUE(res.claim_unverified);
    }

    // 3. 万象收藏：主桌循环内截屏失败必报 ok=false 并附原因。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        ScriptResultFrames frames([](int idx) {
            if (idx == 0) return petit::Result<petit::Image>::success(make_solid_frame());
            return petit::Result<petit::Image>::failure("enc cap lost");
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x == 20 && roi.y == 15 && roi.w == 220) return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{10});
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("enc cap lost") != std::string::npos);
    }

    // 4. 星空街市每日交游：循环内截屏失败报 ok=false；静态按钮原位不变绝不误计数；点击失败不计数。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int idx) {
            if (idx == 0) return petit::Result<petit::Image>::success(make_solid_frame());
            return petit::Result<petit::Image>::failure("bazaar cap lost");
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x == 20 && roi.y == 15) return {{"街市导览", {60, 25, 110, 30}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_bazaar_daily(ctx, petit::ClaimBazaarDailyConfig{6});
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("bazaar cap lost") != std::string::npos);
    }
    {
        // 点击「领取」返回失败或按钮原位不动 -> claimed_count 必须为 0。
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int) { return petit::Result<petit::Image>::success(make_solid_frame()); });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x == 20 && roi.y == 15) return {{"街市导览", {60, 25, 110, 30}, 0.99}};
            if (roi.x == 160 && roi.y == 320) return {{"领取", {500, 440, 80, 32}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        const auto res = petit::run_claim_bazaar_daily(ctx, petit::ClaimBazaarDailyConfig{6});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.claimed_count, 0);
        EXPECT_TRUE(res.claim_unverified);
    }
}

// ============================================================================
// Astra 02-27：probe_world_ready 在走 detect_ocr_main_hud 之前必须补齐只读黑/白屏、
// kLoadingKeywords 加载页与弹窗/对话/登录/协议遮挡过滤，且全程严格只读、零点击。
// ============================================================================
PETIT_TEST(Astra0227ProbeWorldReadyReadonlyFilters) {
    petit::CoordMapper mapper(1280, 720);

    auto make_probe_cfg = []() {
        petit::StartGameConfig cfg{};
        cfg.probe_only = true;
        cfg.timeout_s = 0.6;
        cfg.poll_interval_s = 0.1;
        cfg.hud_confirm_frames = 1;
        return cfg;
    };

    auto make_textured_world = []() {
        petit::Image img(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            for (int x = 0; x < 1280; ++x) {
                const bool odd = (((x / 32) + (y / 32)) % 2) == 0;
                img.set_bgr(x, y, odd ? 70 : 145, odd ? 115 : 180, odd ? 85 : 155);
            }
        }
        return img;
    };

    // 1. 反例：纯黑过场帧即使右上角 HUD OCR 残留误命中「背包」，也必须被黑屏守卫拦截（零点击）。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([](int) { return petit::Result<petit::Image>::success(make_solid_frame(4, 4, 4)); });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) return {{"背包", {1120, 20, 60, 26}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, make_solid_frame(4, 4, 4).view());
        EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::BlankSplash);

        const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
        EXPECT_FALSE(res.success);
        EXPECT_FALSE(res.world_ready);
        EXPECT_EQ(res.error_code, std::string("WORLD_NOT_READY"));
        EXPECT_EQ(touch_be.click_calls, 0);
        EXPECT_EQ(touch_be.down_calls, 0);
    }

    // 2. 反例：右上角透出 HUD「活动中心」，同时中央/底部存在 kLoadingKeywords（如「加载中」/「健康游戏忠告」），
    //    必须拦截为未就绪且严格零点击。
    for (const bool bottom_loading : {false, true}) {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image world = make_textured_world();
        ScriptResultFrames frames([&](int) { return petit::Result<petit::Image>::success(world); });
        const petit::Rect bottom_roi = mapper.map_roi({petit::Anchor::BottomCenter, -340.0, -160.0, 680.0, 140.0});
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            if (!bottom_loading && roi == mapper.roi("center_dialog")) {
                return {{"健康游戏忠告", {520, 310, 240, 36}, 0.99}};
            }
            if (bottom_loading && roi == bottom_roi) {
                return {{"资源加载中...", {540, 620, 180, 30}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, world.view());
        EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::LoadingScreen);

        const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
        EXPECT_FALSE(res.success);
        EXPECT_FALSE(res.world_ready);
        EXPECT_EQ(res.error_code, std::string("WORLD_NOT_READY"));
        EXPECT_EQ(touch_be.click_calls, 0);
        EXPECT_EQ(touch_be.down_calls, 0);
    }

    // 3. 反例：右上角透出 HUD，同时叠加遮挡弹窗（奖励弹窗 / 种星月卡 / 登录弹窗 / 隐私协议 / 每日星光播报），
    //    probe_world_ready 必须全部拦截且严格零点击。
    {
        struct BlockerCase {
            petit::Rect roi;
            std::string text;
            petit::StartGameStage expected_stage;
        };
        const std::vector<BlockerCase> cases = {
            {mapper.roi("reward_prompt"), "点击空白处继续", petit::StartGameStage::PostEntryPopup},
            {mapper.roi("blocking_modal"), "种星月卡每日福利", petit::StartGameStage::PostEntryPopup},
            {mapper.roi("center_dialog"), "验证码登录", petit::StartGameStage::ManualLoginGuard},
            {mapper.roi("center_dialog"), "隐私政策与用户协议", petit::StartGameStage::ManualPolicyGuard},
        };
        const petit::Image world = make_textured_world();
        for (const auto& bc : cases) {
            HookClock clock;
            HookTouch touch_be(&clock);
            petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            ScriptResultFrames frames([&](int) { return petit::Result<petit::Image>::success(world); });
            LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi == mapper.roi("top_right_hud")) return {{"络米足迹", {1010, 20, 90, 30}, 0.99}};
                if (roi == bc.roi) return {{bc.text, {bc.roi.x + 20, bc.roi.y + 20, 180, 32}, 0.99}};
                return {};
            });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, world.view());
            EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::BlockingOverlay);
            EXPECT_EQ(cls.observed_stage, bc.expected_stage);

            const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
            EXPECT_FALSE(res.success);
            EXPECT_FALSE(res.world_ready);
            EXPECT_EQ(res.last_observed_stage, bc.expected_stage);
            EXPECT_EQ(touch_be.click_calls, 0);
            EXPECT_EQ(touch_be.down_calls, 0);
        }
    }

    // 4. 正例：无黑/白屏、无加载词、无遮挡弹窗的干净主世界（OCR HUD 与纯图标 HUD 双路径）准确放行且零点击。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image world = make_textured_world();
        ScriptResultFrames frames([&](int) { return petit::Result<petit::Image>::success(world); });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
        EXPECT_TRUE(res.success);
        EXPECT_TRUE(res.world_ready);
        EXPECT_TRUE(res.hud_confirmed);
        EXPECT_EQ(res.last_stage, petit::StartGameStage::ReadyHud);
        EXPECT_EQ(touch_be.click_calls, 0);
        EXPECT_EQ(touch_be.down_calls, 0);

        // 纯图标 HUD 路径（无 OCR，有纹理 + idle hud probe）
        FixedHudProbe hud;
        hud.idle = true;
        ctx.ocr = nullptr;
        ctx.hud_probe = &hud;
        const auto icon_res = petit::probe_world_ready(ctx, make_probe_cfg());
        EXPECT_TRUE(icon_res.success);
        EXPECT_TRUE(icon_res.world_ready);
        EXPECT_EQ(touch_be.click_calls, 0);
        EXPECT_EQ(touch_be.down_calls, 0);
    }
}

// ============================================================================
// Astra 02-20 补充闭环：络米足迹全阶段截屏失败绝不假报完成 + 无居中弹窗正常领奖正例；
// 万象收藏值子页停控空帧绝不假报 ok=true；分类页分组礼盒二次弹窗须校验点击与领后消失。
// ============================================================================
PETIT_TEST(Astra0220FootprintsAndEncyclopediaEdgeGuards) {
    petit::CoordMapper mapper(1280, 720);

    auto make_perm_fp_frame = [](bool has_yellow_card, bool has_perm_badge) {
        petit::Image img = make_solid_frame(165, 160, 120);
        if (has_perm_badge) {
            // 常驻顶栏角标 [249, 13, 24, 24]
            img.fill_rect_bgr({249, 13, 24, 24}, 45, 115, 245);
            img.fill_rect_bgr({256, 18, 10, 14}, 246, 246, 246);
        }
        if (has_yellow_card) {
            // 常驻亮金黄色可领成就卡（cards_roi (260, 100, 960, 580) 内，BGR=(85, 212, 248) 满足亮金黄卡）
            img.fill_rect_bgr({320, 160, 260, 95}, 85, 212, 248);
        }
        return img;
    };

    // 1. run_claim_footprints(daily_only=true)：进入每日页前（L1000）截屏失败 -> res.ok=false 且含原因。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        const petit::Image daily_frame = make_solid_frame(175, 165, 110);
        ScriptResultFrames frames([&](int idx) {
            // idx=0: 入口首帧；idx=1: 页面就绪轮询；idx=2: 进入每日页段前截屏 -> 注入失败
            if (idx <= 1) return petit::Result<petit::Image>::success(daily_frame);
            return petit::Result<petit::Image>::failure("fp daily entry lost");
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::ClaimFootprintsConfig cfg{};
        cfg.daily_only = true;
        cfg.poll_interval_s = 0.2;
        cfg.max_page_polls = 3;
        const auto res = petit::run_claim_footprints(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("fp daily entry lost") != std::string::npos);
    }

    // 2. run_claim_footprints(daily_only=false)：切常驻页轮询期间截屏失败 -> res.ok=false 且绝不假报完成。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        const petit::Image daily_frame = make_solid_frame(175, 165, 110);
        ScriptResultFrames frames([&](int idx) {
            // idx=0: 入口（在每日页）；idx=1: 就绪轮询（仍在每日页）；idx=2: 点击「常驻」后切页轮询 -> 截屏失败
            if (idx <= 1) return petit::Result<petit::Image>::success(daily_frame);
            return petit::Result<petit::Image>::failure("fp perm switch lost");
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::ClaimFootprintsConfig cfg{};
        cfg.daily_only = false;
        cfg.poll_interval_s = 0.2;
        cfg.max_page_polls = 3;
        const auto res = petit::run_claim_footprints(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("fp perm switch lost") != std::string::npos);
    }

    // 3. run_claim_footprints(daily_only=false)：常驻点击亮黄卡后领后核验截屏失败 -> res.ok=false 且不计数。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        bool card_clicked = false;
        touch_be.on_click = [&](int x, int y) {
            if (x >= 320 && x <= 580 && y >= 160 && y <= 255) {
                card_clicked = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        const petit::Image perm_ready = make_perm_fp_frame(true, true);
        int post_click_caps = 0;
        ScriptResultFrames frames([&](int) {
            if (card_clicked) {
                // dismiss_reward_popup 会先抓 1 帧，随后常驻领后复核抓帧时注入失败。
                if (++post_click_caps >= 2) {
                    return petit::Result<petit::Image>::failure("fp perm verify lost");
                }
            }
            return petit::Result<petit::Image>::success(perm_ready);
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::ClaimFootprintsConfig cfg{};
        cfg.daily_only = false;
        cfg.poll_interval_s = 0.2;
        cfg.max_page_polls = 3;
        const auto res = petit::run_claim_footprints(ctx, cfg);
        EXPECT_TRUE(card_clicked);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.claimed_count, 0);
        EXPECT_TRUE(res.message.find("截屏失败") != std::string::npos);
        EXPECT_TRUE(res.message.find("fp perm verify lost") != std::string::npos);
    }

    // 4. 正例：run_claim_footprints(daily_only=false) 常驻页无居中奖励弹窗，点击黄卡后黄卡消失 -> ok=true, claimed=1。
    {
        HookClock clock;
        HookTouch touch_be(&clock);
        bool card_claimed = false;
        bool exited_book = false;
        touch_be.on_click = [&](int x, int y) {
            if (!card_claimed && x >= 320 && x <= 580 && y >= 160 && y <= 255) {
                card_claimed = true;
            } else if (card_claimed && x >= 1150 && y <= 100) {
                exited_book = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        const petit::Image perm_ready = make_perm_fp_frame(true, true);
        const petit::Image perm_done = make_perm_fp_frame(false, false);
        const petit::Image world_bg = make_solid_frame(90, 120, 140);
        ScriptResultFrames frames([&](int) {
            if (exited_book) return petit::Result<petit::Image>::success(world_bg);
            return petit::Result<petit::Image>::success(card_claimed ? perm_done : perm_ready);
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (exited_book) {
                if (roi == mapper.roi("top_right_hud")) return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
                return {};
            }
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::ClaimFootprintsConfig cfg{};
        cfg.daily_only = false;
        cfg.poll_interval_s = 0.2;
        cfg.max_page_polls = 3;
        const auto res = petit::run_claim_footprints(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.claimed_count, 1);
        EXPECT_EQ(res.perm_claimed_count, 1);
        EXPECT_EQ(res.popups_dismissed, 0);
        EXPECT_TRUE(res.exited_to_hud);
    }

    // 5. run_claim_encyclopedia：收藏值子页 settle_encyclopedia_value_intro 期间手动停止返回空帧 ->
    //    绝不假报 res.ok=true，必须返回 ok=false 与「已手动停止」。
    {
        HookClock clock;
        bool stop_flag = false;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;

        ScriptResultFrames frames([&](int idx) {
            if (idx == 0) return petit::Result<petit::Image>::success(make_solid_frame());
            // 进入 claim_encyclopedia_value_page -> settle_encyclopedia_value_intro 首次取帧时触发停止并返空图。
            stop_flag = true;
            return petit::Result<petit::Image>::success(petit::Image{});
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x == 20 && roi.y == 15 && roi.w == 280) return {{"万象收藏值", {40, 25, 160, 30}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.is_stopping = [&]() { return stop_flag; };

        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{10});
        EXPECT_TRUE(stop_flag);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.message, std::string("已手动停止"));
    }

    // 6. run_claim_encyclopedia 分类页分组礼盒二次弹窗：
    //    (6a) 二次弹窗点击失败或按钮原地不变时绝不计入 claimed_count；
    //    (6b) 点击成功且次帧二次按钮消失时准确计入 claimed_count=1。
    {
        petit::ResourceResolver rr(PETIT_REPO_RESOURCE_DIR, "");
        const auto gp = rr.resolve_image("ui/gift_badge.png");
        EXPECT_TRUE(gp.has_value());
        auto gtpl = petit::load_png_file(*gp);
        EXPECT_TRUE(gtpl.ok());
        const petit::Image big_gift = petit::resize(
            gtpl.value.view(), gtpl.value.width() * 2, gtpl.value.height() * 2, petit::InterpMode::Bilinear);

        petit::VisionBundle vb_check;
        vb_check.claim.set_gift_badge(gtpl.value);
        petit::Image check_frame = make_solid_frame(42, 46, 54);
        blit_patch(check_frame, big_gift, 1140, 220);
        const auto pre_small = vb_check.claim.find_gift_badges(
            check_frame.view(), petit::detail::map_720(mapper, 60, 82, 1165, 526), 1.0);
        const auto pre_group = vb_check.claim.find_encyclopedia_group_gifts(
            check_frame.view(), petit::detail::map_720(mapper, 1100, 82, 130, 540), 1.0);
        EXPECT_TRUE(pre_small.empty());
        EXPECT_FALSE(pre_group.empty());
        const petit::Point expected_group_center = pre_group.front().center;

        for (const int mode : {0, 1, 2}) {
            // mode=0: 二次弹窗点击失败；mode=1: 点击成功但按钮原地不变；mode=2: 点击成功且次帧按钮消失（正例）
            HookClock clock;
            HookTouch touch_be(&clock);
            bool group_clicked = false;
            bool group_clicked_exact = false;
            int popup_click_attempts = 0;
            bool popup_claimed = false;
            bool exited = false;
            touch_be.click_filter = [&](int x, int y) {
                if (group_clicked && x >= 500 && x <= 740 && y >= 340 && y <= 460) {
                    ++popup_click_attempts;
                    if (mode == 0) {
                        return false;
                    }
                }
                return true;
            };
            touch_be.on_click = [&](int x, int y) {
                if (!group_clicked && x >= 1100 && x <= 1230 && y >= 180 && y <= 320) {
                    group_clicked = true;
                    group_clicked_exact =
                        (std::abs(x - expected_group_center.x) <= 2 &&
                         std::abs(y - expected_group_center.y) <= 2);
                } else if (group_clicked && x >= 500 && x <= 740 && y >= 340 && y <= 460) {
                    if (mode == 2) {
                        popup_claimed = true;
                    }
                } else if (x >= 1150 && y <= 100) {
                    exited = true;
                }
            };
            petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::VisionBundle vb;
            vb.claim.set_gift_badge(gtpl.value);

            petit::Image cat_with_gift = make_solid_frame(42, 46, 54);
            blit_patch(cat_with_gift, big_gift, 1140, 220);
            const petit::Image cat_empty = make_solid_frame(42, 46, 54);

            ScriptResultFrames frames([&](int) {
                if (exited) return petit::Result<petit::Image>::success(cat_empty);
                return petit::Result<petit::Image>::success(popup_claimed ? cat_empty : cat_with_gift);
            });
            LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (exited) {
                    if (roi.x == 20 && roi.y == 15 && roi.w == 220) return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
                    return {};
                }
                if (roi.x == 70 && roi.y == 15 && roi.w == 220) return {{"生物", {90, 25, 60, 30}, 0.99}};
                if (group_clicked && !popup_claimed && roi.x == 100 && roi.y == 90 && roi.w == 1080) {
                    return {{"领取奖励", {560, 380, 120, 40}, 0.99}};
                }
                return {};
            });

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.vision = &vb;

            const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{6});
            EXPECT_TRUE(res.ok);
            EXPECT_TRUE(group_clicked);
            EXPECT_TRUE(group_clicked_exact);
            EXPECT_TRUE(popup_click_attempts >= 1);
            EXPECT_TRUE(exited);
            if (mode == 2) {
                EXPECT_EQ(res.claimed_count, 1);
                EXPECT_FALSE(res.claim_unverified);
            } else {
                EXPECT_EQ(res.claimed_count, 0);
                EXPECT_TRUE(res.claim_unverified);
            }
        }
    }
}

// ============================================================================
// RMX3888 实机诊断 #971-1：手机子 App 退出后等待过渡动画并关闭手机菜单回主世界
// 覆盖 run_claim_mail / run_claim_events（手机入口 vs 主世界入口）/ run_claim_encyclopedia / run_redeem_codes
// ============================================================================
PETIT_TEST(LiveDiagSubappExitClosesPhoneAcrossTransition) {
    petit::CoordMapper mapper(1280, 720);

    // 1. run_claim_mail：关闭飞件箱 X 后经历 0.8s（>0.55s）过渡空白帧才淡入手机菜单 -> 必须关手机回主世界。
    {
        enum class Screen { Mail, ClosingToPhone, PhoneOpen, WorldHud };
        Screen screen = Screen::Mail;
        double close_t = 0.0;
        int phone_close_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::Mail && x >= 1150 && y <= 100) {
                screen = Screen::ClosingToPhone;
                close_t = clock.now_s();
            } else if (screen == Screen::PhoneOpen && x >= 50 && x <= 115 && y >= 40 && y <= 105) {
                ++phone_close_clicks;
                screen = Screen::WorldHud;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) {
            if (screen == Screen::ClosingToPhone && (clock.now_s() - close_t) >= 0.80) {
                screen = Screen::PhoneOpen;
            }
            return petit::Result<petit::Image>::success(make_solid_frame());
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (screen == Screen::Mail && roi.x < 100 && roi.y < 100) {
                return {{"飞件箱", {40, 30, 80, 30}, 0.99}};
            }
            if (screen == Screen::PhoneOpen && roi == mapper.roi("phone_apps")) {
                return {{"络米足迹", {485, 236, 66, 20}, 0.98}, {"奇物商城", {220, 236, 96, 24}, 0.98}};
            }
            if (screen == Screen::WorldHud && roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1120, 24, 90, 26}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::run_claim_mail(ctx, petit::ClaimMailConfig{false});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(phone_close_clicks, 1);
        EXPECT_TRUE(screen == Screen::WorldHud);
    }

    // 2. run_claim_events：(a) 手机入口进入 -> 关活动中心后淡入手机菜单 -> 关闭手机回主世界；
    //                      (b) 主世界右上入口进入 -> 关活动中心直接回主世界 -> 严禁误点手机按钮。
    for (const bool via_phone : {true, false}) {
        enum class Screen { WorldHud, PhoneOpen, Events, Closing, PhoneAfter };
        Screen screen = Screen::WorldHud;
        double close_t = 0.0;
        int phone_close_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::WorldHud && !via_phone && x >= 1060 && y <= 100) {
                screen = Screen::Events;
            } else if (screen == Screen::WorldHud && via_phone && x <= 120 && y <= 100) {
                screen = Screen::PhoneOpen;
            } else if (screen == Screen::PhoneOpen && x >= 200 && y >= 150) {
                screen = Screen::Events;
            } else if (screen == Screen::Events && x >= 1150 && y <= 100) {
                if (via_phone) {
                    screen = Screen::Closing;
                    close_t = clock.now_s();
                } else {
                    screen = Screen::WorldHud;
                }
            } else if (screen == Screen::PhoneAfter && x >= 50 && x <= 115 && y >= 40 && y <= 105) {
                ++phone_close_clicks;
                screen = Screen::WorldHud;
            } else if (screen == Screen::WorldHud && x >= 50 && x <= 115 && y >= 40 && y <= 105) {
                // 不允许在回到主世界后误点左上手机钮
                ++phone_close_clicks;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) {
            if (screen == Screen::Closing && (clock.now_s() - close_t) >= 0.75) {
                screen = Screen::PhoneAfter;
            }
            return petit::Result<petit::Image>::success(make_solid_frame());
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (screen == Screen::WorldHud && roi == mapper.roi("top_right_hud")) {
                if (!via_phone) return {{"活动中心", {1120, 24, 90, 26}, 0.99}};
                return {{"背包", {1160, 24, 60, 26}, 0.99}};
            }
            if ((screen == Screen::PhoneOpen || screen == Screen::PhoneAfter) && roi == mapper.roi("phone_apps")) {
                return {{"活动中心", {320, 260, 90, 26}, 0.99}, {"奇物商城", {180, 260, 96, 26}, 0.99}};
            }
            if (screen == Screen::Events && roi.x < 100 && roi.y < 100) {
                return {{"活动中心", {40, 30, 100, 30}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::run_claim_events(ctx, petit::ClaimEventsConfig{2});
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(screen == Screen::WorldHud);
        EXPECT_EQ(phone_close_clicks, via_phone ? 1 : 0);
    }

    // 3. run_claim_encyclopedia：关主桌 X 后经历 0.75s 过渡帧淡入手机菜单 -> 必须关闭手机回主世界。
    {
        enum class Screen { MainDesk, ClosingToPhone, PhoneOpen, WorldHud };
        Screen screen = Screen::MainDesk;
        double close_t = 0.0;
        int phone_close_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::MainDesk && x >= 1150 && y <= 100) {
                screen = Screen::ClosingToPhone;
                close_t = clock.now_s();
            } else if (screen == Screen::PhoneOpen && x >= 50 && x <= 115 && y >= 40 && y <= 105) {
                ++phone_close_clicks;
                screen = Screen::WorldHud;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        ScriptResultFrames frames([&](int) {
            if (screen == Screen::ClosingToPhone && (clock.now_s() - close_t) >= 0.75) {
                screen = Screen::PhoneOpen;
            }
            return petit::Result<petit::Image>::success(make_solid_frame());
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (screen == Screen::MainDesk && roi.x == 20 && roi.y == 15 && roi.w == 220) {
                return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
            }
            if (screen == Screen::PhoneOpen && roi == mapper.roi("phone_apps")) {
                return {{"万象收藏", {320, 260, 90, 26}, 0.99}, {"奇物商城", {180, 260, 96, 26}, 0.99}};
            }
            if (screen == Screen::WorldHud && roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1120, 24, 90, 26}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{4});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(phone_close_clicks, 1);
        EXPECT_TRUE(screen == Screen::WorldHud);
    }

    // 4. run_redeem_codes：关设置 X 后经历 0.85s 空白过渡帧（超过原 0.55s 硬睡竞态）才淡入手机菜单 ->
    //    不再提前误判手机已关，必须点击 (83, 71) 回到主世界。
    {
        enum class Screen { World, PhoneOpen, SettingsAccount, Modal, ClosingSettings, PhoneAfter };
        Screen screen = Screen::World;
        double close_settings_t = 0.0;
        bool submitted = false;
        int phone_close_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::World && x <= 120 && y <= 100) {
                screen = Screen::PhoneOpen;
            } else if (screen == Screen::PhoneOpen && x >= 150 && x <= 260 && y >= 610) {
                screen = Screen::SettingsAccount;
            } else if (screen == Screen::SettingsAccount && x >= 920 && y >= 180 && y <= 300) {
                screen = Screen::Modal;
            } else if (screen == Screen::Modal && x >= 550 && x <= 730 && y >= 420 && y <= 490) {
                submitted = true;
            } else if (screen == Screen::Modal && x >= 880 && x <= 920 && y >= 155 && y <= 200) {
                screen = Screen::SettingsAccount;
            } else if (screen == Screen::SettingsAccount && x >= 1150 && y <= 100) {
                screen = Screen::ClosingSettings;
                close_settings_t = clock.now_s();
            } else if (screen == Screen::PhoneAfter && x >= 50 && x <= 115 && y >= 40 && y <= 105) {
                ++phone_close_clicks;
                screen = Screen::World;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        ScriptResultFrames frames([&](int) {
            if (screen == Screen::ClosingSettings && (clock.now_s() - close_settings_t) >= 0.85) {
                screen = Screen::PhoneAfter;
            }
            petit::Image img = make_solid_frame();
            if (screen == Screen::Modal && submitted) {
                img.fill_rect_bgr({543, 239, 194, 38}, 72, 100, 201);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if ((screen == Screen::PhoneOpen || screen == Screen::PhoneAfter) && roi == mapper.roi("phone_apps")) {
                return {{"络米足迹", {485, 236, 66, 20}, 0.98}, {"奇物商城", {220, 236, 96, 24}, 0.98}};
            }
            if (screen == Screen::SettingsAccount) {
                if (roi.x == 40 && roi.y == 15) return {{"设置", {97, 20, 36, 18}, 0.98}, {"账号", {97, 45, 47, 22}, 0.98}};
                if (roi.x == 900 && roi.y == 165) return {{"前往兑换", {1000, 242, 108, 22}, 0.98}};
            }
            if (screen == Screen::Modal) {
                if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
                if (roi.y == 405 && roi.h == 95) return {{"兑换", {615, 440, 50, 24}, 0.99}};
                if (submitted && roi.y == 225 && roi.h == 68) {
                    return {{"无效的兑换码", {568, 247, 144, 21}, 0.99}};
                }
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "TESTEDGE01";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.already_or_invalid, 1);
        EXPECT_EQ(phone_close_clicks, 1);
        EXPECT_TRUE(screen == Screen::World);
    }
}

// ============================================================================
// RMX3888 实机诊断 #971-2：万象收藏子页退出等待主桌轮询 + 主循环过渡帧容忍
// 复现 05_claim_encyclopedia：收藏值子页退回主桌动画 >0.5s 不得漏领「生物」且必须关主桌与手机
// ============================================================================
PETIT_TEST(LiveDiagEncyclopediaWaitsDeskAfterSubpageAndTransition) {
    petit::CoordMapper mapper(1280, 720);
    petit::ResourceResolver rr(PETIT_REPO_RESOURCE_DIR, "");
    const auto gp = rr.resolve_image("ui/gift_badge.png");
    EXPECT_TRUE(gp.has_value());
    auto gtpl = petit::load_png_file(*gp);
    EXPECT_TRUE(gtpl.ok());

    // 1. 收藏值领完点 X 后经历 1.2s（>0.5s）淡入动画才回主桌 -> 不提前 break，继续进「生物」领奖、再经 0.9s 回主桌、关主桌并关手机。
    {
        enum class Screen { MainDesk, ValuePage, ValueToDeskAnim, BioPage, BioToDeskAnim, DeskToPhoneAnim, PhoneOpen, WorldHud };
        Screen screen = Screen::MainDesk;
        double anim_t = 0.0;
        bool value_claimed = false;
        bool bio_claimed = false;
        bool entered_value = false;
        bool entered_bio = false;
        int main_close_clicks = 0;
        int phone_close_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::MainDesk) {
                if (x >= 100 && x <= 240 && y >= 590 && y <= 700) {
                    entered_value = true;
                    screen = Screen::ValuePage;
                } else if (x >= 500 && x <= 740 && y >= 430 && y <= 620) {
                    entered_bio = true;
                    screen = Screen::BioPage;
                } else if (x >= 1150 && y <= 100) {
                    ++main_close_clicks;
                    screen = Screen::DeskToPhoneAnim;
                    anim_t = clock.now_s();
                }
            } else if (screen == Screen::ValuePage) {
                if (!value_claimed && x >= 500 && x <= 780 && y >= 300 && y <= 460) {
                    value_claimed = true;
                } else if (x >= 1150 && y <= 100) {
                    screen = Screen::ValueToDeskAnim;
                    anim_t = clock.now_s();
                }
            } else if (screen == Screen::BioPage) {
                if (!bio_claimed && x >= 340 && x <= 460 && y >= 240 && y <= 360) {
                    bio_claimed = true;
                } else if (x >= 1150 && y <= 100) {
                    screen = Screen::BioToDeskAnim;
                    anim_t = clock.now_s();
                }
            } else if (screen == Screen::PhoneOpen && x >= 50 && x <= 115 && y >= 40 && y <= 105) {
                ++phone_close_clicks;
                screen = Screen::WorldHud;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.claim.set_gift_badge(gtpl.value);

        ScriptResultFrames frames([&](int) {
            if (screen == Screen::ValueToDeskAnim && (clock.now_s() - anim_t) >= 1.20) {
                screen = Screen::MainDesk;
            } else if (screen == Screen::BioToDeskAnim && (clock.now_s() - anim_t) >= 0.90) {
                screen = Screen::MainDesk;
            } else if (screen == Screen::DeskToPhoneAnim && (clock.now_s() - anim_t) >= 0.70) {
                screen = Screen::PhoneOpen;
            }
            petit::Image img = make_solid_frame(42, 46, 54);
            if (screen == Screen::MainDesk) {
                if (!value_claimed) blit_patch(img, gtpl.value, 185, 620); // 映射到「当前收藏值」
                if (!bio_claimed) blit_patch(img, gtpl.value, 632, 516);   // 映射到「生物」(实机 643,527 附近)
            } else if (screen == Screen::BioPage && !bio_claimed) {
                blit_patch(img, gtpl.value, 400, 280);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (screen == Screen::MainDesk) {
                if (roi.x == 20 && roi.y == 15 && roi.w == 220) return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
            } else if (screen == Screen::ValuePage) {
                if (roi.x == 20 && roi.y == 15 && roi.w == 280) return {{"万象收藏值", {40, 25, 160, 30}, 0.99}};
                if (!value_claimed && roi.x == 100 && roi.y == 90) return {{"领取", {600, 380, 90, 36}, 0.99}};
            } else if (screen == Screen::BioPage) {
                if (roi.x == 70 && roi.y == 15 && roi.w == 220) return {{"生物", {90, 25, 60, 30}, 0.99}};
            } else if (screen == Screen::PhoneOpen) {
                if (roi == mapper.roi("phone_apps")) {
                    return {{"万象收藏", {320, 260, 90, 26}, 0.99}, {"奇物商城", {180, 260, 96, 26}, 0.99}};
                }
            } else if (screen == Screen::WorldHud) {
                if (roi == mapper.roi("top_right_hud")) return {{"活动中心", {1120, 24, 90, 26}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{20});
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(entered_value);
        EXPECT_TRUE(entered_bio);
        EXPECT_TRUE(value_claimed);
        EXPECT_TRUE(bio_claimed);
        EXPECT_EQ(res.claimed_count, 2);
        EXPECT_EQ(main_close_clicks, 1);
        EXPECT_EQ(phone_close_clicks, 1);
        EXPECT_TRUE(screen == Screen::WorldHud);
    }

    // 2. 主循环首帧遇到 2 帧未知淡入过渡帧（总耗时 0.70s）后才显现主桌「生物」角标 -> 不提前 break，正常领奖。
    {
        enum class Screen { PhoneOpen, OpeningDeskAnim, MainDesk, BioPage, DeskClosedWorld };
        Screen screen = Screen::PhoneOpen;
        double anim_t = 0.0;
        bool bio_claimed = false;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::PhoneOpen && x >= 260 && x <= 440 && y >= 220 && y <= 320) {
                screen = Screen::OpeningDeskAnim;
                anim_t = clock.now_s();
            } else if (screen == Screen::MainDesk) {
                if (!bio_claimed && x >= 500 && x <= 740 && y >= 430 && y <= 620) {
                    screen = Screen::BioPage;
                } else if (x >= 1150 && y <= 100) {
                    screen = Screen::DeskClosedWorld;
                }
            } else if (screen == Screen::BioPage) {
                if (!bio_claimed && x >= 340 && x <= 460 && y >= 240 && y <= 360) {
                    bio_claimed = true;
                } else if (x >= 1150 && y <= 100) {
                    screen = Screen::MainDesk;
                }
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        vb.claim.set_gift_badge(gtpl.value);

        ScriptResultFrames frames([&](int) {
            // 超过入口固定 0.75s 后仍额外持续 0.65s 淡入，强行落入主循环过渡重试逻辑！
            if (screen == Screen::OpeningDeskAnim && (clock.now_s() - anim_t) >= 1.40) {
                screen = Screen::MainDesk;
            }
            petit::Image img = make_solid_frame(42, 46, 54);
            if (screen == Screen::MainDesk && !bio_claimed) {
                blit_patch(img, gtpl.value, 632, 516);
            } else if (screen == Screen::BioPage && !bio_claimed) {
                blit_patch(img, gtpl.value, 400, 280);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (screen == Screen::PhoneOpen && roi == mapper.roi("phone_apps")) {
                return {{"万象收藏", {320, 260, 90, 26}, 0.99}, {"奇物商城", {180, 260, 96, 26}, 0.99}};
            }
            if (screen == Screen::MainDesk && roi.x == 20 && roi.y == 15 && roi.w == 220) {
                return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
            }
            if (screen == Screen::BioPage && roi.x == 70 && roi.y == 15 && roi.w == 220) {
                return {{"生物", {90, 25, 60, 30}, 0.99}};
            }
            if (screen == Screen::DeskClosedWorld && roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1120, 24, 90, 26}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{12});
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(bio_claimed);
        EXPECT_EQ(res.claimed_count, 1);
        EXPECT_TRUE(screen == Screen::DeskClosedWorld);
    }
}

// ============================================================================
// RMX3888 实机诊断 #971-3a：兑换码深色主题/第三方软键盘遮挡收起兜底
// 1) 深色输入条（非纯白条）右侧「完成」收起并正常提交；
// 2) 第三方无确定字软键盘遮挡 submit_roi -> 点击弹窗上方安全空白 (640,115) 收起并提交；
// 3) 若空白点击后仍被遮挡 -> 超时安全跳过入 retryable_codes，绝不盲点 submit_fb 或退出设置。
// ============================================================================
PETIT_TEST(LiveDiagRedeemDarkKeyboardAndSafeBlankFallback) {
    petit::CoordMapper mapper(1280, 720);

    // 1. 深色主题中部暗灰输入条 + 右侧「完成」按钮（非纯白条，原实现必漏检）。
    {
        bool dark_kb_open = false;
        bool submitted = false;
        int dark_done_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (x >= 440 && x <= 730 && y >= 285 && y <= 340) {
                dark_kb_open = true;
            } else if (dark_kb_open && x >= 1100 && y >= 310 && y <= 410) {
                dark_kb_open = false;
                ++dark_done_clicks;
            } else if (!dark_kb_open && x >= 550 && x <= 730 && y >= 420 && y <= 490) {
                submitted = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        ScriptResultFrames frames([&](int) {
            petit::Image img = make_solid_frame(145, 150, 160);
            if (dark_kb_open) {
                // 中部深色主题输入条（RGB≈42,44,48）+ 下方深色软键盘区域
                img.fill_rect_bgr({0, 324, 1280, 64}, 48, 44, 42);
            }
            if (submitted) {
                img.fill_rect_bgr({543, 239, 194, 38}, 72, 100, 201);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            if (dark_kb_open && roi.x >= 1060 && roi.y <= 360 && roi.bottom() >= 350) {
                return {{"完成", {1155, 342, 66, 28}, 0.99}};
            }
            if (!dark_kb_open && roi.y == 405 && roi.h == 95) {
                return {{"兑换", {615, 440, 50, 24}, 0.99}};
            }
            if (submitted && roi.y == 225 && roi.h == 68) {
                return {{"无效的兑换码", {568, 247, 144, 21}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "DARKKB001";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(dark_done_clicks, 1);
        EXPECT_TRUE(submitted);
        EXPECT_EQ(res.already_or_invalid, 1);
    }

    // 2. 第三方软键盘无右侧「确定/完成」文字且遮挡 submit_roi -> 点击弹窗上方安全空白 (640, 115) 收起后成功提交。
    {
        bool third_party_kb_open = false;
        bool submitted = false;
        int safe_blank_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (x >= 440 && x <= 730 && y >= 285 && y <= 340) {
                third_party_kb_open = true;
            } else if (third_party_kb_open && x >= 580 && x <= 700 && y >= 90 && y <= 138) {
                third_party_kb_open = false;
                ++safe_blank_clicks;
            } else if (!third_party_kb_open && x >= 550 && x <= 730 && y >= 420 && y <= 490) {
                submitted = true;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        ScriptResultFrames frames([&](int) {
            petit::Image img = make_solid_frame(145, 150, 160);
            if (submitted) {
                img.fill_rect_bgr({543, 239, 194, 38}, 72, 100, 201);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            if (!third_party_kb_open && roi.y == 405 && roi.h == 95) {
                return {{"兑换", {615, 440, 50, 24}, 0.99}};
            }
            if (submitted && roi.y == 225 && roi.h == 68) {
                return {{"该兑换码已被使用", {568, 247, 144, 21}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "THIRDPARTYKB02";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(safe_blank_clicks, 1);
        EXPECT_TRUE(submitted);
        EXPECT_EQ(res.already_or_invalid, 1);
        // 严禁误点左上返回或右上关闭 X
        for (const auto& pt : touch_be.clicks) {
            EXPECT_FALSE(pt.x <= 120 && pt.y <= 100);
            EXPECT_FALSE(pt.x >= 1150 && pt.y <= 100);
        }
    }

    // 3. 反例：即使点过 1 次安全空白仍被遮挡无法看到 submit_roi -> 只试 1 次空白，绝不盲点 submit_fb，安全归入 retryable。
    {
        int safe_blank_clicks = 0;
        int submit_clicks = 0;

        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int x, int y) {
            if (x >= 580 && x <= 700 && y >= 90 && y <= 138) ++safe_blank_clicks;
            if (x >= 550 && x <= 730 && y >= 420 && y <= 490) ++submit_clicks;
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        RecordingTextInput input;
        ScriptResultFrames frames([](int) {
            return petit::Result<petit::Image>::success(make_solid_frame(145, 150, 160));
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &input;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "STILLBLOCKED03";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(safe_blank_clicks, 1);
        EXPECT_EQ(submit_clicks, 0);
        EXPECT_EQ(res.retryable_errors, 1);
        EXPECT_EQ(res.retryable_codes.size(), std::size_t{1});
    }
}

// ============================================================================
// RMX3888 实机诊断 #971-3b：独立 run_auto_dialogue 每日鹊可播报推进 + 防瞬时 quote 模板漏检误退守卫
// ============================================================================
PETIT_TEST(LiveDiagAutoDialogueBroadcastAndTransientQuoteGuard) {
    petit::CoordMapper mapper(1280, 720);

    // 构造一个特征明显的合成 quote 模板，便于精确控制「quote 命中 vs 瞬时漏检」。
    auto make_quote_tpl = []() {
        petit::Image tpl(28, 22, 3);
        tpl.fill_bgr(212, 234, 236);
        tpl.fill_rect_bgr({4, 4, 8, 14}, 45, 95, 195);
        tpl.fill_rect_bgr({16, 4, 8, 14}, 45, 95, 195);
        return tpl;
    };
    const petit::Image quote_tpl = make_quote_tpl();
    const petit::Rect quote_roi = mapper.roi("bubble_quote");

    auto make_cream_frame = [&](bool with_quote, int text_shift_px) {
        petit::Image img = make_solid_frame(90, 110, 90);
        img.fill_rect_bgr({320, 515, 640, 185}, 212, 234, 236);
        img.fill_rect_bgr({420 + text_shift_px, 575, 170, 14}, 58, 72, 92);
        if (with_quote) {
            blit_patch(img, quote_tpl, quote_roi.x + 8, quote_roi.y + 8);
        }
        return img;
    };

    // 1. 每日鹊可播报端到端：暗色片头「嗒啦~」 -> 奶油气泡名牌「鹊可 / 超短波趣闻」(无 quote 命中) -> 「播报完毕」 -> 退出。
    {
        petit::DialogueDetector dd;
        dd.set_quote_template(quote_tpl, "synth_quote.png");

        int stage = 0;
        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int, int) {
            ++stage;
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptResultFrames frames([&](int) {
            if (stage == 0) {
                // 底部暗色半透明播报框（亮场景背景 + 底部低饱和深色半透明条，使 has_dark_broadcast_box 为真）
                petit::Image img = make_solid_frame(165, 185, 175);
                img.fill_rect_bgr({250, 560, 780, 120}, 32, 34, 38);
                img.fill_rect_bgr({480, 612, 180, 18}, 235, 235, 235);
                return petit::Result<petit::Image>::success(std::move(img));
            }
            if (stage == 1) return petit::Result<petit::Image>::success(make_cream_frame(false, 0));
            if (stage == 2) return petit::Result<petit::Image>::success(make_cream_frame(false, 85));
            return petit::Result<petit::Image>::success(make_solid_frame(90, 110, 90));
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y <= 455 && roi.bottom() >= 660) {
                if (stage == 0) return {{"嗒啦~ 每日星光播报", {460, 600, 260, 30}, 0.99}};
                if (stage == 1) return {{"鹊可", {335, 455, 59, 35}, 0.99}, {"超短波趣闻", {520, 560, 180, 30}, 0.99}};
                if (stage == 2) return {{"播报完毕", {540, 580, 140, 30}, 0.99}};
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

        petit::AutoDialogueConfig cfg{};
        cfg.max_steps = 20;
        cfg.clear_confirm_frames = 2;
        const auto res = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(res.taps, 3);
        EXPECT_EQ(stage, 3);
    }

    // 2. 反例：播报区混入付费禁词（「立即购买」+「鹊可」）时，无论普通背景、暖奶油弹窗底色还是底部暗色框，
    //    都必须硬阻断全部纯视觉兜底分支，严格 0 点击并安全 Completed 退出。
    for (const int bg_kind : {0, 1, 2}) {
        // bg_kind=0: 普通无框底图；bg_kind=1: 暖奶油弹窗底色帧；bg_kind=2: 底部暗色播报框帧
        petit::DialogueDetector dd;
        dd.set_quote_template(quote_tpl, "synth_quote.png");

        auto make_forbid_frame = [&]() {
            if (bg_kind == 1) {
                petit::Image img = make_cream_frame(false, 0);
                EXPECT_TRUE(petit::DialogueDetector::has_cream_bubble_body(img.view(), mapper));
                return img;
            }
            if (bg_kind == 2) {
                petit::Image img = make_solid_frame(165, 185, 175);
                img.fill_rect_bgr({250, 560, 780, 120}, 32, 34, 38);
                img.fill_rect_bgr({480, 612, 180, 18}, 235, 235, 235);
                EXPECT_TRUE(petit::DialogueDetector::has_dark_broadcast_box(img.view(), mapper));
                return img;
            }
            return make_solid_frame(90, 110, 90);
        };

        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(make_forbid_frame());
        });
        LambdaOcr ocr([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"鹊可", {335, 455, 59, 35}, 0.99}, {"立即购买", {560, 580, 120, 30}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::AutoDialogueConfig cfg{};
        cfg.max_steps = 15;
        cfg.clear_confirm_frames = 2;
        const auto res = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(res.taps, 0);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{0});
    }

    // 3. 瞬时 quote 模板漏检防误退守卫：连续 2 帧（== clear_confirm_frames）引号漏检但奶油气泡仍在 ->
    //    绝不提前退出，待第 3 帧引号恢复后继续推进完第二句再正常结束。
    {
        petit::DialogueDetector dd;
        dd.set_quote_template(quote_tpl, "synth_quote.png");

        int line_idx = 0;
        int line1_miss_frames = 0;
        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int, int) {
            ++line_idx;
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptResultFrames frames([&](int) {
            if (line_idx == 0) {
                return petit::Result<petit::Image>::success(make_cream_frame(true, 0));
            }
            if (line_idx == 1) {
                ++line1_miss_frames;
                // 前 2 帧故意漏掉 quote 引号（等于 clear_confirm_frames=2），第 3 帧恢复。
                const bool quote_ok = (line1_miss_frames >= 3);
                return petit::Result<petit::Image>::success(make_cream_frame(quote_ok, 110));
            }
            return petit::Result<petit::Image>::success(make_solid_frame(90, 110, 90));
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::AutoDialogueConfig cfg{};
        cfg.max_steps = 20;
        cfg.clear_confirm_frames = 2;
        cfg.tap_while_typing = true;
        const auto res = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(res.taps, 2);
        EXPECT_EQ(line_idx, 2);
        EXPECT_TRUE(line1_miss_frames >= 3);
    }

    // 4. 反例：静态米白非对话底图持续误触 has_cream 且墨迹永不变化 -> 兜底最多 3 次后熔断退出（不打满 max_steps）。
    {
        petit::DialogueDetector dd;
        dd.set_quote_template(quote_tpl, "synth_quote.png");

        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(make_cream_frame(false, 0));
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::AutoDialogueConfig cfg{};
        cfg.max_steps = 30;
        cfg.clear_confirm_frames = 2;
        const auto res = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(res.taps, 3);
    }

    // 5. 反例：静态底部暗色框持续命中 has_dark_broadcast_box（无播报词、无禁词）->
    //    在默认 clear_confirm_frames=2 下必须严格熔断于 3 次点击并 Completed 退出，绝不重置计数器打满 max_steps。
    {
        petit::DialogueDetector dd;
        dd.set_quote_template(quote_tpl, "synth_quote.png");

        petit::Image dark_frame = make_solid_frame(165, 185, 175);
        dark_frame.fill_rect_bgr({250, 560, 780, 120}, 32, 34, 38);
        dark_frame.fill_rect_bgr({480, 612, 180, 18}, 235, 235, 235);
        EXPECT_TRUE(petit::DialogueDetector::has_dark_broadcast_box(dark_frame.view(), mapper));

        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) {
            return petit::Result<petit::Image>::success(dark_frame.clone());
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::AutoDialogueConfig cfg{};
        cfg.max_steps = 30;
        cfg.clear_confirm_frames = 2;
        const auto res = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(res.taps, 3);
    }
}

// ============================================================================
// 提交 1 Shift-Left 全场景回归：主世界 HUD 多信号检测与跨机型适配
// 覆盖：雪地高曝+亮背景工具轮、浅色地面暖奶油不误拦、单帧共享 FramePerception 消重、
//       WORLD_NOT_READY 诊断透传、好友星球顶中「回家」与屋内左侧追踪栏、单 App 词不误判手机、
//       20:9/16:10 跨机型锚点、reward_guard_tripped 随场景切换自动复位、全负例 100% 拦截。
// ============================================================================
PETIT_TEST(FixHudMultiSignalSnowLightGroundAndFriendWorld) {
    auto make_probe_cfg = []() {
        petit::StartGameConfig cfg{};
        cfg.probe_only = true;
        cfg.timeout_s = 0.6;
        cfg.poll_interval_s = 0.1;
        cfg.hud_confirm_frames = 1;
        return cfg;
    };

    auto paint_corner_icons = [](petit::Image& img, const petit::CoordMapper& mapper) {
        const petit::Rect phone_roi = mapper.map_roi({petit::Anchor::TopLeft, 42.0, 18.0, 44.0, 58.0});
        const petit::Rect bag_roi = mapper.map_roi({petit::Anchor::TopRight, -94.0, 22.0, 60.0, 54.0});
        img.fill_rect_bgr(phone_roi, 80, 180, 220);
        img.fill_rect_bgr(bag_roi, 60, 150, 210);
    };

    auto paint_tool_wheel_badge = [](petit::Image& img, const petit::CoordMapper& mapper) {
        const petit::Point wheel = mapper.bottom_anchored_point("tool_wheel");
        const double s = mapper.scale();
        const int r_out = static_cast<int>(std::lround(34.0 * s));
        const int r_core = static_cast<int>(std::lround(12.0 * s));
        for (int dy = -r_out - 2; dy <= r_out + 2; ++dy) {
            for (int dx = -r_out - 2; dx <= r_out + 2; ++dx) {
                const int d2 = dx * dx + dy * dy;
                if (d2 > r_out * r_out) continue;
                const int px = wheel.x + dx;
                const int py = wheel.y + dy;
                if (px < 0 || py < 0 || px >= img.width() || py >= img.height()) continue;
                if (d2 <= r_core * r_core) {
                    img.set_bgr(px, py, 58, 68, 86);
                } else {
                    img.set_bgr(px, py, 222, 236, 240);
                }
            }
        }
    };

    auto make_textured_snow_world = [&](int w, int h, const petit::CoordMapper& mapper, bool with_wheel) {
        petit::Image img(w, h, 3);
        img.fill_bgr(244, 246, 248); // >78% 高曝雪白背景
        // 中心树影/角色轮廓形成真实纹理方差，绝非空白过场
        for (int y = h / 4; y < (h * 3) / 4; ++y) {
            for (int x = w / 4; x < (w * 3) / 4; ++x) {
                if (((x / 24) + (y / 24)) % 4 == 0) {
                    img.set_bgr(x, y, 72, 108, 92);
                }
            }
        }
        paint_corner_icons(img, mapper);
        if (with_wheel) {
            paint_tool_wheel_badge(img, mapper);
        }
        return img;
    };

    // 1. 雪地高曝有纹理 + 亮背景工具轮：既不被误判 BlankSplash，又能在 16:9 / 20:9 / 16:10 下通过工具轮与主世界探针。
    for (const auto [w, h] : std::vector<std::pair<int, int>>{{1280, 720}, {1600, 720}, {1152, 720}}) {
        petit::CoordMapper mapper(w, h);
        const petit::Image snow_with_wheel = make_textured_snow_world(w, h, mapper, /*with_wheel=*/true);
        const petit::Image snow_no_wheel = make_textured_snow_world(w, h, mapper, /*with_wheel=*/false);
        EXPECT_TRUE(petit::TemplateHudProbe::has_tool_wheel_cream_badge(snow_with_wheel.view(), mapper));
        EXPECT_FALSE(petit::TemplateHudProbe::has_tool_wheel_cream_badge(snow_no_wheel.view(), mapper));

        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) { return petit::Result<petit::Image>::success(snow_with_wheel); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, snow_with_wheel.view());
        EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::ReadyIconHud);
        const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
        EXPECT_TRUE(res.success && res.world_ready);
        EXPECT_EQ(touch_be.click_calls, 0);
    }

    // 2. 浅色地面暖奶油（无高置信对话模板）+ 主世界强正例（活动中心）绝不误判 dialogue_overlay；
    //    同时验证单帧共享 FramePerception：top_right_hud 与 phone_apps 同帧各自至多 OCR 1 次！
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image light_ground = make_solid_frame(110, 145, 120);
        // 底部铺暖奶油模拟浅色地砖/沙滩触发 raw has_cream_bubble
        light_ground.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
        light_ground.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);

        int phone_apps_ocr_calls = 0;
        int top_right_ocr_calls = 0;
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("phone_apps")) {
                ++phone_apps_ocr_calls;
                // 任务追踪单 App 词绝不误判为手机菜单
                return {{"完成1次星订单", {130, 180, 150, 28}, 0.98}};
            }
            if (roi == mapper.roi("top_right_hud")) {
                ++top_right_ocr_calls;
                return {{"活动中心", {1020, 20, 88, 28}, 0.99}};
            }
            return {};
        });
        HookClock clock;
        HookTouch touch_be(&clock);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, light_ground.view());
        EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::ReadyOcrHud);
        EXPECT_EQ(phone_apps_ocr_calls, 1);
        EXPECT_EQ(top_right_ocr_calls, 1);
    }

    // 3. 好友星球顶中「回家」正例 + 屋内左侧追踪栏正例（无任何季节词、top_right_hud 为空时均稳定放行）。
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image indoor_world = make_textured_snow_world(1280, 720, mapper, /*with_wheel=*/false);
        const petit::Rect top_home_roi = mapper.map_roi({petit::Anchor::TopCenter, -90.0, 10.0, 240.0, 95.0});

        // 3a. 好友星球顶中「回家」
        {
            LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi == top_home_roi) return {{"回家", {705, 68, 48, 24}, 0.99}};
                return {};
            });
            HookClock clock;
            petit::TaskContext ctx{};
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, indoor_world.view());
            EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::ReadyOcrHud);
            EXPECT_TRUE(cls.detail.find("回家") != std::string::npos);
        }

        // 3b. 屋内左侧常驻备忘/追踪栏（「暂无追踪」/「查看备忘」）+ 顶角双图标
        {
            LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi == mapper.roi("phone_apps")) {
                    return {{"暂无追踪", {102, 168, 96, 28}, 0.99}, {"查看备忘", {102, 208, 96, 28}, 0.99}};
                }
                return {};
            });
            HookClock clock;
            petit::TaskContext ctx{};
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, indoor_world.view());
            EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::ReadyOcrHud);
            EXPECT_TRUE(cls.detail.find("左侧追踪栏") != std::string::npos);
        }
    }

    // 4. WORLD_NOT_READY 诊断透传（含 JSON lastProbeDetail）+ 负例 100% 拦截（手机双词 / 纯白屏 / 右上覆盖词）。
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image world = make_textured_snow_world(1280, 720, mapper, /*with_wheel=*/true);

        // 4a. 手机双词阻断并透传 blocker:phone_menu
        {
            HookClock clock;
            HookTouch touch_be(&clock);
            petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            ScriptResultFrames frames([&](int) { return petit::Result<petit::Image>::success(world); });
            LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi == mapper.roi("phone_apps")) {
                    return {{"奇物商城", {200, 220, 96, 28}, 0.99}, {"万象收藏", {340, 220, 96, 28}, 0.99}};
                }
                if (roi == mapper.roi("top_right_hud")) {
                    return {{"活动中心", {1020, 20, 88, 28}, 0.99}};
                }
                return {};
            });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
            EXPECT_FALSE(res.success);
            EXPECT_EQ(res.error_code, std::string("WORLD_NOT_READY"));
            EXPECT_EQ(res.last_probe_detail, std::string("blocker:phone_menu"));
            EXPECT_TRUE(res.message.find("blocker:phone_menu") != std::string::npos);
            EXPECT_EQ(touch_be.click_calls, 0);

            petit::ActiveTaskContext atc{};
            atc.execution_id = "e1";
            atc.task_instance_id = "t1";
            const std::string json_str = petit::format_start_game_result_json(res, atc, "PetitStartGame");
            const auto parsed = petit::parse_json(json_str);
            EXPECT_TRUE(parsed.ok());
            const auto* lp = parsed.value.find("lastProbeDetail");
            EXPECT_TRUE(lp != nullptr && lp->is_string() && lp->as_string() == "blocker:phone_menu");
        }

        // 4b. 纯白均匀过场屏（center_std < 10）严格拦截并透传 blank:white_splash
        {
            HookClock clock;
            HookTouch touch_be(&clock);
            petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            const petit::Image pure_white = make_solid_frame(248, 248, 248);
            ScriptResultFrames frames([&](int) { return petit::Result<petit::Image>::success(pure_white); });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            const auto res = petit::probe_world_ready(ctx, make_probe_cfg());
            EXPECT_FALSE(res.success);
            EXPECT_EQ(res.last_probe_detail, std::string("blank:white_splash"));
            EXPECT_EQ(touch_be.click_calls, 0);
        }

        // 4c. 右上角含覆盖阻挡词「关闭」时，即使有工具轮与顶角图标也绝不误放行
        {
            HookClock clock;
            petit::TaskContext ctx{};
            LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi == mapper.roi("top_right_hud")) {
                    return {{"背包", {1110, 20, 60, 26}, 0.99}, {"关闭", {1190, 20, 56, 26}, 0.99}};
                }
                return {};
            });
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            const auto cls = petit::detail::classify_world_ready_probe_frame(ctx, world.view());
            EXPECT_EQ(cls.verdict, petit::detail::WorldProbeVerdict::NotReady);
            EXPECT_EQ(cls.detail, std::string("top_right_hud_blocked"));
        }
    }

    // 5. run_start_game 的 bcast_guard.reward_guard_tripped 随画面指纹显著切换自动复位：
    //    阶段 0 付费禁词触发锁存零点击 -> 阶段 1 画面显著切换为安全领奖弹窗 -> 自动复位并点击关闭 -> 阶段 2 进入主世界。
    {
        petit::CoordMapper mapper(1280, 720);
        const petit::Image paid_frame = make_solid_frame(25, 30, 45);
        const petit::Image safe_reward_frame = make_solid_frame(195, 185, 165);
        const petit::Image ready_world_frame = make_textured_snow_world(1280, 720, mapper, /*with_wheel=*/true);

        int phase = 0; // 0: 付费风险弹窗(2帧) -> 1: 安全领奖弹窗 -> 2: 主世界 HUD
        int phase0_captures = 0;
        int safe_reward_clicks = 0;
        HookClock clock;
        HookTouch touch_be(&clock);
        touch_be.on_click = [&](int, int) {
            if (phase == 1) {
                ++safe_reward_clicks;
                phase = 2;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptResultFrames frames([&](int) {
            if (phase == 0) {
                if (++phase0_captures >= 3) phase = 1;
                return petit::Result<petit::Image>::success(paid_frame.clone());
            }
            if (phase == 1) {
                return petit::Result<petit::Image>::success(safe_reward_frame.clone());
            }
            return petit::Result<petit::Image>::success(ready_world_frame.clone());
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phase == 0) {
                if (roi == mapper.roi("center_dialog")) {
                    return {{"购买礼包 ¥68", {480, 300, 180, 34}, 0.99}};
                }
                if (roi == mapper.roi("top_right_hud")) {
                    return {{"活动中心", {1020, 20, 88, 28}, 0.99}};
                }
            } else if (phase == 1) {
                if (roi == mapper.roi("blocking_prompt") || roi == mapper.roi("reward_prompt")) {
                    return {{"点击空白处继续", {500, 620, 200, 32}, 0.99}};
                }
                if (roi == mapper.roi("top_right_hud")) {
                    return {{"活动中心", {1020, 20, 88, 28}, 0.99}};
                }
            } else if (phase == 2) {
                if (roi == mapper.roi("top_right_hud")) {
                    return {{"活动中心", {1020, 20, 88, 28}, 0.99}};
                }
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 20.0;
        cfg.poll_interval_s = 0.2;
        cfg.hud_confirm_frames = 2;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_TRUE(res.success && res.world_ready);
        EXPECT_EQ(safe_reward_clicks, 1);
        EXPECT_TRUE(res.popups_dismissed >= 1);
    }
}

// ---- PR #1871：常驻探索辅助「自动赠礼（友情惊喜礼盒）」720p 状态机、反色按钮与相对位置守卫 ----
PETIT_TEST(PlanetGiftAssistStateMachineAndGeometryPr1871) {
    // 1. 解析开关配置默认 false，可切换 true。
    EXPECT_FALSE(petit::ExplorationAssistConfig::from_json("{}").enable_planet_gift);
    EXPECT_TRUE(petit::ExplorationAssistConfig::from_json(R"({"enable_planet_gift":true})").enable_planet_gift);

    // 2. 相对位置守卫 [-4, 75] x [160, 360]。
    EXPECT_TRUE(petit::PlanetGiftHelper::is_valid_send_relative_offset(-4.0, 160.0));
    EXPECT_TRUE(petit::PlanetGiftHelper::is_valid_send_relative_offset(20.0, 240.0));
    EXPECT_TRUE(petit::PlanetGiftHelper::is_valid_send_relative_offset(75.0, 360.0));
    EXPECT_FALSE(petit::PlanetGiftHelper::is_valid_send_relative_offset(-5.0, 240.0));
    EXPECT_FALSE(petit::PlanetGiftHelper::is_valid_send_relative_offset(76.0, 240.0));
    EXPECT_FALSE(petit::PlanetGiftHelper::is_valid_send_relative_offset(20.0, 159.0));
    EXPECT_FALSE(petit::PlanetGiftHelper::is_valid_send_relative_offset(20.0, 361.0));

    // 3. 加载真实 5 张 720p 模板（resource/resource/image/exploration/planet_gift/*.png）。
    std::filesystem::path res_dir;
    for (const auto& cand : {std::filesystem::path("resource/resource"),
                             std::filesystem::path("../resource/resource"),
                             std::filesystem::path("../../resource/resource")}) {
        if (std::filesystem::is_directory(cand / "image/exploration/planet_gift")) {
            res_dir = cand;
            break;
        }
    }
    EXPECT_TRUE(!res_dir.empty());
    petit::ResourceResolver resolver(res_dir, {});
    petit::PlanetGiftHelper helper;
    EXPECT_TRUE(helper.init_from_resolver(resolver));
    EXPECT_TRUE(helper.ready());

    auto load_tpl = [&](const char* rel) {
        const auto p = resolver.resolve_image(rel);
        EXPECT_TRUE(p.has_value());
        const auto r = petit::load_png_file(*p);
        EXPECT_TRUE(r.ok());
        return petit::to_bgr24(r.value.view());
    };
    const petit::Image tpl_prompt = load_tpl("exploration/planet_gift/prompt.png");
    const petit::Image tpl_panel = load_tpl("exploration/planet_gift/panel.png");
    const petit::Image tpl_box = load_tpl("exploration/planet_gift/box.png");
    const petit::Image tpl_name = load_tpl("exploration/planet_gift/name.png");
    const petit::Image tpl_send = load_tpl("exploration/planet_gift/send.png");

    auto blit_bgr = [](petit::Image& dst, const petit::Image& src, int x0, int y0, bool invert = false) {
        for (int y = 0; y < src.height(); ++y) {
            if (y0 + y < 0 || y0 + y >= dst.height()) continue;
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = dst.row(y0 + y);
            for (int x = 0; x < src.width(); ++x) {
                if (x0 + x < 0 || x0 + x >= dst.width()) continue;
                for (int c = 0; c < 3; ++c) {
                    const std::uint8_t v = sr[x * 3 + c];
                    dr[(x0 + x) * 3 + c] = invert ? static_cast<std::uint8_t>(255u - v) : v;
                }
            }
        }
    };

    petit::CoordMapper mapper(1280, 720);
    double fake_now = 10.0;
    std::vector<petit::Point> taps;
    std::vector<std::string> logs;
    auto do_tap = [&](petit::Point pt) {
        taps.push_back(pt);
        return true;
    };
    auto do_log = [&](const std::string& m) { logs.push_back(m); };

    // Step 1: 靠近赠礼台（显示 prompt） -> 点击交互进入 Opening，冷却 0.55s。
    petit::Image f_prompt = make_solid_frame(60, 80, 95);
    blit_bgr(f_prompt, tpl_prompt, 840, 320);
    EXPECT_EQ(helper.step(f_prompt.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::OpenedStand);
    EXPECT_EQ(helper.stage(), petit::PlanetGiftHelper::Stage::Opening);
    EXPECT_EQ(taps.size(), std::size_t{1});

    // 冷却期内（+0.2s）跳过不动作。
    fake_now += 0.20;
    EXPECT_EQ(helper.step(f_prompt.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::None);

    // Step 2: 打开面板后显示 panel + box（未选中礼盒） -> 点击礼盒进入 Selected。
    fake_now += 0.50;
    petit::Image f_box = make_solid_frame(50, 65, 80);
    blit_bgr(f_box, tpl_panel, 900, 30);
    blit_bgr(f_box, tpl_box, 960, 220);
    EXPECT_EQ(helper.step(f_box.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::SelectedBox);
    EXPECT_EQ(helper.stage(), petit::PlanetGiftHelper::Stage::Selected);
    EXPECT_EQ(taps.size(), std::size_t{2});

    // Step 3a: name 与 send 相对位置非法（dx = 150 > 75） -> 绝不误点赠送！
    fake_now += 0.65;
    petit::Image f_bad_pos = make_solid_frame(50, 65, 80);
    blit_bgr(f_bad_pos, tpl_panel, 900, 30);
    blit_bgr(f_bad_pos, tpl_name, 560, 180); // center ~(624, 194)
    blit_bgr(f_bad_pos, tpl_send, 780, 420); // center ~(804, 435), dx=+180 > 75
    EXPECT_EQ(helper.step(f_bad_pos.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::None);
    EXPECT_EQ(taps.size(), std::size_t{2});

    // Step 3b: name 与反色聚焦态 send（invert=true）且相对位置合法（dx~+10, dy~+240） -> 命中并点击赠送，冷却 5.0s！
    petit::Image f_send = make_solid_frame(50, 65, 80);
    blit_bgr(f_send, tpl_panel, 900, 30);
    blit_bgr(f_send, tpl_name, 600, 180);           // center ~(664, 194)
    blit_bgr(f_send, tpl_send, 650, 420, true);     // inverted! center ~(674, 435), dx=+10, dy=+241
    EXPECT_EQ(helper.step(f_send.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::SentGift);
    EXPECT_EQ(helper.stage(), petit::PlanetGiftHelper::Stage::Ready);
    EXPECT_EQ(taps.size(), std::size_t{3});

    // 5s 冷却期内不重复触发，满 5s 后恢复可再次触发。
    fake_now += 4.5;
    EXPECT_EQ(helper.step(f_send.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::None);
    fake_now += 0.6;
    EXPECT_EQ(helper.step(f_send.view(), mapper, fake_now, [&]() { return fake_now; }, do_tap, do_log),
              petit::PlanetGiftHelper::StepOutcome::SentGift);
    EXPECT_EQ(taps.size(), std::size_t{4});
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
