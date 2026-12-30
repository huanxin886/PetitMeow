#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "../src/tasks/woodcutting/woodcut_hold.hpp"
#include "../src/tasks/woodcutting/woodcut_wl_hooks.hpp"

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__, __LINE__, #cond);   \
            ++g_failed;                                                                           \
        }                                                                                         \
    } while (0)

#define EXPECT_EQ(a, b)                                                                           \
    do {                                                                                          \
        if (!((a) == (b))) {                                                                      \
            std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__, __LINE__, #a, #b);\
            ++g_failed;                                                                           \
        }                                                                                         \
    } while (0)

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_sec; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) now_sec += seconds;
    }
    double now_sec = 100.0;
};

struct TouchEvent {
    std::string kind;
    int contact = -1;
    int x = 0;
    int y = 0;
};

class MockTouchBackend final : public petit::ITouchBackend {
public:
    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({"down", contact, x, y});
        return !fail_down;
    }
    bool touch_move(int contact, int x, int y, int) override {
        events.push_back({"move", contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({"up", contact, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        events.push_back({"click", contact, x, y});
        return true;
    }
    bool swipe(int x1, int y1, int, int, int, int contact, int) override {
        events.push_back({"swipe", contact, x1, y1});
        return true;
    }

    int count(const char* kind) const {
        int n = 0;
        for (const auto& e : events) {
            if (e.kind == kind) ++n;
        }
        return n;
    }

    bool fail_down = false;
    std::vector<TouchEvent> events;
};

petit::Image make_dummy_frame() {
    return petit::Image(1280, 720, 3);
}

void test_config_parsing_and_defaults() {
    // 默认模式保持计次点击 tap
    const auto def = petit::nav::AutoWoodcuttingConfig::from_json("{}");
    EXPECT_TRUE(def.valid);
    EXPECT_EQ(def.chop_mode, "tap");
    EXPECT_EQ(def.hits_per_tree, 3);
    EXPECT_TRUE(std::abs(def.hold_chop_seconds - 3.5) < 1e-6);

    // 数值与字符串两种 hold_chop_seconds 均支持
    const auto hold_num = petit::nav::AutoWoodcuttingConfig::from_json(
        R"({"chop_mode":"hold","hold_chop_seconds":5.25})");
    EXPECT_TRUE(hold_num.valid);
    EXPECT_EQ(hold_num.chop_mode, "hold");
    EXPECT_TRUE(std::abs(hold_num.hold_chop_seconds - 5.25) < 1e-6);

    const auto hold_str = petit::nav::AutoWoodcuttingConfig::from_json(
        R"({"chop_mode":"HOLD","hold_chop_seconds":"15.0"})");
    EXPECT_TRUE(hold_str.valid);
    EXPECT_EQ(hold_str.chop_mode, "hold");
    EXPECT_TRUE(std::abs(hold_str.hold_chop_seconds - 15.0) < 1e-6);

    // 非法模式或越界时长必须拒绝
    EXPECT_TRUE(!petit::nav::AutoWoodcuttingConfig::from_json(R"({"chop_mode":"burst"})").valid);
    EXPECT_TRUE(!petit::nav::AutoWoodcuttingConfig::from_json(R"({"hold_chop_seconds":0.5})").valid);
    EXPECT_TRUE(!petit::nav::AutoWoodcuttingConfig::from_json(R"({"hold_chop_seconds":15.5})").valid);
    EXPECT_TRUE(!petit::nav::AutoWoodcuttingConfig::from_json(R"({"hold_chop_seconds":"abc"})").valid);
}

void test_hold_completes_full_duration_and_releases() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 2.0;
    opts.poll_interval_s = 0.25;

    petit::nav::HoldChopCallbacks cb{};
    cb.capture_frame = []() { return make_dummy_frame(); };
    cb.has_trunk = [](const petit::ImageView&) { return true; };
    cb.has_pickup_pill = [](const petit::ImageView&) { return false; };
    cb.is_axe_ready = [](const petit::ImageView&) { return true; };

    const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.status, petit::nav::HoldChopStatus::CompletedDuration);
    EXPECT_TRUE(res.hit_confirmed);
    EXPECT_TRUE(res.released_cleanly);
    EXPECT_EQ(guard.active_count(), 0);
    EXPECT_EQ(backend.count("down"), 1);
    EXPECT_EQ(backend.count("up"), 1);
    EXPECT_TRUE(res.elapsed_s >= 1.95);
}

void test_hold_early_releases_on_tree_felled() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    int polls = 0;
    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 8.0;
    opts.poll_interval_s = 0.25;

    petit::nav::HoldChopCallbacks cb{};
    cb.capture_frame = []() { return make_dummy_frame(); };
    cb.has_trunk = [&](const petit::ImageView&) {
        ++polls;
        return polls < 3; // 第 3 次轮询树已倒
    };
    cb.has_pickup_pill = [](const petit::ImageView&) { return false; };

    const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.status, petit::nav::HoldChopStatus::EarlyReleasedTreeFelled);
    EXPECT_TRUE(res.elapsed_s < 2.0);
    EXPECT_EQ(guard.active_count(), 0);
    EXPECT_EQ(backend.count("down"), 1);
    EXPECT_EQ(backend.count("up"), 1);
}

void test_hold_early_releases_on_new_pickup_drop() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    int checks = 0;
    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 6.0;
    opts.poll_interval_s = 0.25;

    petit::nav::HoldChopCallbacks cb{};
    cb.capture_frame = []() { return make_dummy_frame(); };
    cb.has_trunk = [](const petit::ImageView&) { return true; };
    cb.has_pickup_pill = [&](const petit::ImageView&) {
        // 第 0 次为起按前检查（false），第 2 次轮询出现新掉落物
        return (++checks) >= 3;
    };

    const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.status, petit::nav::HoldChopStatus::EarlyReleasedPickupDrop);
    EXPECT_TRUE(res.elapsed_s < 2.0);
    EXPECT_EQ(guard.active_count(), 0);
    EXPECT_EQ(backend.count("up"), 1);
}

void test_hold_releases_safely_on_stop_interrupt() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Accessibility));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    std::atomic<bool> stop_flag{false};
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 5.0;
    opts.poll_interval_s = 0.25;

    petit::nav::HoldChopCallbacks cb{};
    cb.is_stopped = [&]() {
        if (clock.now_sec >= 100.35) stop_flag.store(true);
        return stop_flag.load();
    };
    cb.capture_frame = []() { return make_dummy_frame(); };
    cb.has_trunk = [](const petit::ImageView&) { return true; };

    const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
    EXPECT_TRUE(!res.ok());
    EXPECT_EQ(res.status, petit::nav::HoldChopStatus::Stopped);
    EXPECT_TRUE(res.released_cleanly);
    EXPECT_EQ(guard.active_count(), 0);
    // 无障碍模式应只使用 contact 0，绝不使用 contact >= 1
    EXPECT_TRUE(!backend.events.empty());
    EXPECT_EQ(backend.events.front().contact, petit::VirtualJoystick::kMoveContact);
    EXPECT_EQ(backend.count("down"), 1);
    EXPECT_EQ(backend.count("up"), 1);
}

void test_hold_releases_before_auto_eat_and_on_low_stamina() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    bool low_stamina_triggered = false;
    bool released_before_eat = false;
    int stamina_checks = 0;

    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 1.5;
    opts.poll_interval_s = 0.25;
    opts.auto_eat = true;

    petit::nav::HoldChopCallbacks cb{};
    cb.capture_frame = []() { return make_dummy_frame(); };
    cb.has_trunk = [](const petit::ImageView&) { return true; };
    cb.is_low_stamina = [&](const petit::ImageView&) {
        ++stamina_checks;
        if (!low_stamina_triggered && stamina_checks == 2) {
            low_stamina_triggered = true;
            return true;
        }
        return false;
    };
    cb.try_auto_eat = [&](petit::Image&) {
        // 补食回调触发时，所有触点必须已释放！
        released_before_eat = (guard.active_count() == 0);
        return true;
    };

    const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
    EXPECT_TRUE(res.ok());
    EXPECT_TRUE(released_before_eat);
    EXPECT_EQ(guard.active_count(), 0);
    EXPECT_EQ(backend.count("down"), backend.count("up"));

    // auto_eat = false 时低体力直接安全松手停机
    MockTouchBackend backend2;
    petit::TouchGuard guard2(backend2, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::VirtualJoystick joy2(guard2, mapper, clock);
    ctx.touch = &guard2;
    opts.auto_eat = false;
    int checks2 = 0;
    cb.is_low_stamina = [&](const petit::ImageView&) { return (++checks2) >= 2; };
    const auto res2 = petit::nav::run_woodcut_hold_chop(ctx, joy2, frame, opts, cb);
    EXPECT_EQ(res2.status, petit::nav::HoldChopStatus::LowStamina);
    EXPECT_EQ(guard2.active_count(), 0);
    EXPECT_EQ(backend2.count("down"), 1);
    EXPECT_EQ(backend2.count("up"), 1);
}

void test_hold_releases_safely_on_bag_full() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 4.0;
    opts.poll_interval_s = 0.25;

    petit::nav::HoldChopCallbacks cb{};
    cb.capture_frame = []() { return make_dummy_frame(); };
    cb.has_trunk = [](const petit::ImageView&) { return true; };
    cb.is_bag_full = [](const petit::ImageView&) { return true; };

    const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
    EXPECT_EQ(res.status, petit::nav::HoldChopStatus::BagFull);
    EXPECT_EQ(guard.active_count(), 0);
    EXPECT_EQ(backend.count("down"), 1);
    EXPECT_EQ(backend.count("up"), 1);
}

void test_hold_hit_feedback_distinguishes_air_swing_from_real_hit() {
    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::Image frame = make_dummy_frame();
    petit::nav::HoldChopOptions opts{};
    opts.duration_s = 1.0;
    opts.poll_interval_s = 0.25;

    // 1) 空挥全程无受击反馈、树未倒、无掉落 -> CompletedDuration 但 hit_confirmed 必须为 false
    petit::nav::HoldChopCallbacks miss_cb{};
    miss_cb.capture_frame = []() { return make_dummy_frame(); };
    miss_cb.has_trunk = [](const petit::ImageView&) { return true; };
    miss_cb.has_pickup_pill = [](const petit::ImageView&) { return false; };
    miss_cb.has_hit_feedback = [](const petit::ImageView&, const petit::ImageView&) {
        return false;
    };

    const auto miss_res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, miss_cb);
    EXPECT_EQ(miss_res.status, petit::nav::HoldChopStatus::CompletedDuration);
    EXPECT_TRUE(!miss_res.hit_confirmed);
    EXPECT_TRUE(miss_res.released_cleanly);
    EXPECT_EQ(guard.active_count(), 0);

    // 2) 中途任一轮检测到树干晃动受击，后续静止 -> hit_confirmed 锁存为 true
    int feedback_calls = 0;
    petit::nav::HoldChopCallbacks hit_cb = miss_cb;
    hit_cb.has_hit_feedback = [&](const petit::ImageView&, const petit::ImageView&) {
        return (++feedback_calls) == 2;
    };
    const auto hit_res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, hit_cb);
    EXPECT_EQ(hit_res.status, petit::nav::HoldChopStatus::CompletedDuration);
    EXPECT_TRUE(hit_res.hit_confirmed);
    EXPECT_EQ(guard.active_count(), 0);
}

void test_pickup_pill_guard_excludes_neighbor_dialogue() {
    auto mk = [](const char* text) {
        return std::vector<petit::OcrHit>{{text, {100, 100, 80, 28}, 0.95}};
    };
    // 正常拾取 / 摇树胶囊放行
    EXPECT_TRUE(petit::nav::is_woodcut_interact_pill_allowed(mk("拾取"), false));
    EXPECT_TRUE(petit::nav::is_woodcut_interact_pill_allowed(mk("拾取 木材"), false));
    EXPECT_TRUE(petit::nav::is_woodcut_interact_pill_allowed(mk("摇树"), true));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("拾取"), true));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("摇树"), false));

    // #1113：友邻对话、雪球及空文本必须拒绝，即使误拼了「拾取」也不允许触发交互
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed({}, false));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("雪球"), false));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("对话"), false));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("与鹤玉交谈"), false));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("聊天"), false));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("好友 拾取"), false));
    EXPECT_TRUE(!petit::nav::is_woodcut_interact_pill_allowed(mk("对话 拾取"), false));
    EXPECT_TRUE(std::abs(petit::nav::kWoodcutPickupRetryWaitS - 0.12) < 1e-6);
    EXPECT_TRUE(petit::nav::kWoodcutPickupMaxRetries >= 4);
    EXPECT_TRUE(petit::nav::kWoodcutPickupHoldSeconds >= 0.75);

    // 验证砍树后掉落物延迟 2 帧才弹出「拾取」胶囊时：interact_woodcut_pill 会等待落地并执行 >= 0.80s 长按范围吸取。
    {
        struct DelayedPillOcr final : public petit::IOcrProvider {
            int calls = 0;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
                ++calls;
                std::vector<petit::OcrHit> out;
                if (calls == 1) {
                    out.push_back(petit::OcrHit{"拾取", {10, 10, 50, 24}, 0.96});
                }
                return out;
            }
        };
        auto make_pill_frame = [](bool show_pill) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(200, 180, 150);
            if (show_pill) {
                img.fill_rect_bgr({679, 390, 240, 62}, 43, 47, 54);
                img.fill_rect_bgr({700, 408, 42, 24}, 235, 232, 226);
            }
            return img;
        };

        FakeClock clock;
        MockTouchBackend touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);
        DelayedPillOcr ocr;

        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::Image frame = make_pill_frame(/*show_pill=*/false);
        int capture_calls = 0;
        int actions = 0;
        const double t0 = clock.now_sec;
        const bool ok = petit::nav::interact_woodcut_pill(
            ctx,
            joy,
            frame,
            /*shake=*/false,
            []() { return false; },
            [&](petit::Image& f, double wait_s, bool) {
                clock.sleep_s(wait_s);
                ++capture_calls;
                // 第 1 次重试仍未落地，第 2 次重试（0.24s）掉落物落地弹出「拾取」胶囊，长按后消失。
                f = make_pill_frame(capture_calls == 2);
                return true;
            },
            /*quiet_if_missing=*/false,
            &actions);
        EXPECT_TRUE(ok);
        EXPECT_EQ(actions, 1);
        EXPECT_TRUE((clock.now_sec - t0) >= 0.85 + 0.24 - 1e-6);
        EXPECT_TRUE(touch_be.count("down") >= 1 && touch_be.count("up") >= 1);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

void test_low_angle_woodcutting_config_parsing() {
    // Wave P1 交接：原 test_chop_viewgen_ai 中依赖 L3 AutoWoodcuttingConfig 的配置断言
    const auto def_cfg = petit::nav::AutoWoodcuttingConfig::from_json(R"({})");
    EXPECT_TRUE(def_cfg.valid);
    EXPECT_EQ(def_cfg.route_style, std::string("white_line"));
    EXPECT_TRUE(std::abs(def_cfg.low_angle_pitch_u - 0.55) < 1e-6);

    const auto low_cfg = petit::nav::AutoWoodcuttingConfig::from_json(
        R"({"route_style":"low_angle_backward","low_angle_pitch_u":"0.60"})");
    EXPECT_TRUE(low_cfg.valid);
    EXPECT_EQ(low_cfg.route_style, std::string("low_angle_backward"));
    EXPECT_TRUE(std::abs(low_cfg.low_angle_pitch_u - 0.60) < 1e-6);

    const auto bad_style = petit::nav::AutoWoodcuttingConfig::from_json(R"({"route_style":"zigzag"})");
    EXPECT_TRUE(!bad_style.valid);

    const auto bad_pitch = petit::nav::AutoWoodcuttingConfig::from_json(R"({"low_angle_pitch_u":0.05})");
    EXPECT_TRUE(!bad_pitch.valid);
}

void test_woodcut_wl_hooks_custom_max_steps_and_clean_release() {
    struct StraightRoadFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(55, 168, 72);
            for (int k = 0; k < 5; ++k) {
                const int gy = (80 + k * 130 + idx * 28) % 660;
                img.fill_rect_bgr({220, gy, 36, 26}, 38, 128, 52);
                img.fill_rect_bgr({1020, gy, 36, 26}, 38, 128, 52);
            }
            img.fill_rect_bgr({600, 0, 80, 720}, 43, 85, 132);
            img.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
            ++idx;
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };

    FakeClock clock;
    MockTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    StraightRoadFrames frames;
    std::vector<std::string> logs;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    petit::nav::AutoWoodcuttingConfig cfg{};
    cfg.line_detector = "cv";
    cfg.auto_eat = false;
    cfg.custom_stop = true;
    cfg.custom_max_steps = 3;
    cfg.max_steps_without_tree = 20;

    EXPECT_TRUE(petit::run_auto_woodcutting(ctx, cfg));
    EXPECT_EQ(guard.active_count(), 0);
    bool saw_max_steps_ok = false;
    for (const auto& l : logs) {
        if (l.find("已达单趟最大步数保护上限（3 步）") != std::string::npos) {
            saw_max_steps_ok = true;
            break;
        }
    }
    EXPECT_TRUE(saw_max_steps_ok);
}

void test_woodcut_two_same_dir_corners_and_lost_clears_still() {
    // 1. P1 #1：2 帧转角确认下连转 2 个同向 90° 拐角绝不双计 total_turn_ 误报「路线疑似成环」。
    {
        auto make_scene = [](int mode, int seq) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(55, 168, 72);
            for (int k = 0; k < 4; ++k) {
                const int gy = (80 + k * 140 + seq * 28) % 660;
                img.fill_rect_bgr({220, gy, 36, 26}, 38, 128, 52);
                img.fill_rect_bgr({1020, gy, 36, 26}, 38, 128, 52);
            }
            if (mode == 0) {
                img.fill_rect_bgr({600, 0, 80, 720}, 43, 85, 132);
                img.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
            } else {
                // 处于 Follow 态但主延伸折向右方（触发 State 1 连续 2 帧转角确认 -> 右转 90°）
                img.fill_rect_bgr({600, 425, 80, 120}, 43, 85, 132);
                img.fill_rect_bgr({636, 425, 8, 120}, 232, 232, 232);
                img.fill_rect_bgr({640, 387, 360, 80}, 43, 85, 132);
                img.fill_rect_bgr({640, 423, 360, 8}, 232, 232, 232);
            }
            return img;
        };

        struct CornerFrames final : public petit::IFrameSource {
            int seq = 0;
            int right_drags = 0;
            int confirm_after_turn = 0;
            int straight_after_turn1 = 0;
            decltype(make_scene) painter;
            explicit CornerFrames(decltype(make_scene) p) : painter(p) {}
            petit::Result<petit::Image> capture() override {
                const int s = seq++;
                if (s == 0) return petit::Result<petit::Image>::success(painter(0, s));
                if (right_drags == 0) return petit::Result<petit::Image>::success(painter(1, s));
                if (right_drags == 1) {
                    if (confirm_after_turn == 0) {
                        ++confirm_after_turn;
                        return petit::Result<petit::Image>::success(painter(0, s));
                    }
                    if (straight_after_turn1++ < 2) {
                        return petit::Result<petit::Image>::success(painter(0, s));
                    }
                    return petit::Result<petit::Image>::success(painter(1, s));
                }
                return petit::Result<petit::Image>::success(painter(0, s));
            }
        };

        struct CamTrackTouch final : public petit::ITouchBackend {
            int cam_c = -1;
            int x0 = 0;
            int x1 = 0;
            int* right_drags = nullptr;
            bool touch_down(int c, int x, int, int) override {
                if (x >= 500) {
                    cam_c = c;
                    x0 = x;
                    x1 = x;
                }
                return true;
            }
            bool touch_move(int c, int x, int, int) override {
                if (c == cam_c) x1 = x;
                return true;
            }
            bool touch_up(int c) override {
                if (c == cam_c) {
                    if (x1 - x0 > 40 && right_drags != nullptr) ++(*right_drags);
                    cam_c = -1;
                }
                return true;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };

        FakeClock clock;
        CornerFrames frames(make_scene);
        CamTrackTouch touch_be;
        touch_be.right_drags = &frames.right_drags;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::nav::AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        cfg.custom_stop = true;
        cfg.custom_max_steps = 4;
        cfg.max_steps_without_tree = 20;

        petit::nav::WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        petit::nav::WhiteLineNavConfig nav_cfg{};
        nav_cfg.task_label = "白线砍树双弯单测";
        nav_cfg.line_detector = "cv";
        nav_cfg.auto_lock_pitch = false;
        nav_cfg.auto_jump = false;
        nav_cfg.wood_stations = true;
        nav_cfg.continuous_cruise = false;
        nav_cfg.complete_on_timeout = true;
        nav_cfg.use_stall_guard = false;
        nav_cfg.use_route_step_primitive = true;
        nav_cfg.allow_corner_turns = true;
        nav_cfg.corner_cooldown_s = 0.0;
        nav_cfg.post_turn_exit_steps = 0;
        nav_cfg.straight_steer_clamp_deg = 0.0;
        nav_cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, nav_cfg, &hooks);
        const auto stats = nav.run();
        EXPECT_TRUE(stats.completed);
        EXPECT_TRUE(stats.corner_turns >= 2);
        bool saw_loop_abort = false;
        for (const auto& l : logs) {
            if (l.find("路线疑似成环") != std::string::npos) {
                saw_loop_abort = true;
                break;
            }
        }
        EXPECT_TRUE(!saw_loop_abort);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. P2 #3：Lost 状态必须清零 WoodcutHooks::still_，避免后续单次 NoProgress 误报受阻。
    {
        FakeClock clock;
        MockTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::nav::AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        petit::nav::WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);

        // 构造两张带丰富固定纹理、仅角落 1 块微变的帧 -> route_frame_changed=true 但 VO 位移 ~0 (NoProgress)
        auto make_textured = [](bool toggle) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(55, 168, 72);
            for (int y = 120; y < 600; y += 60) {
                for (int x = 160; x < 1120; x += 80) {
                    img.fill_rect_bgr({x, y, 28, 28}, 40, 120, 60);
                }
            }
            if (toggle) {
                img.fill_rect_bgr({600, 320, 26, 26}, 200, 60, 60);
            }
            return img;
        };
        const petit::Image f_a = make_textured(false);
        const petit::Image f_b = make_textured(true);
        petit::Image blank_lost(1280, 720, 3);
        blank_lost.fill_bgr(55, 168, 72);

        const auto r1 = hooks.on_frame_motion(f_a.view(), f_b.view(), true, joy);
        EXPECT_EQ(r1.decision, petit::nav::HookDecision::Continue);
        clock.sleep_s(1.5);
        const auto r2 = hooks.on_frame_motion(f_b.view(), f_a.view(), true, joy);
        EXPECT_EQ(r2.decision, petit::nav::HookDecision::Continue);
        clock.sleep_s(2.0);
        // 触发一帧 Lost 感知 -> 清零 still_
        const auto lost_snap = hooks.custom_observe(blank_lost.view(), -1.5707963267948966);
        EXPECT_TRUE(lost_snap.has_value() && lost_snap->route.status == petit::RouteStatus::Lost);
        // 再次 NoProgress 时 still_ 应从 1 起算，绝不能直接 >=3 误报受阻
        const auto r3 = hooks.on_frame_motion(f_a.view(), f_b.view(), true, joy);
        EXPECT_EQ(r3.decision, petit::nav::HookDecision::Continue);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

void test_post_eat_axe_double_check_and_stop_interrupt() {
    // 1) 起按前补食后首帧斧头淡出 -> 等待 0.25s 重抓复核通过后正常完成
    {
        FakeClock clock;
        MockTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.mapper = &mapper;
        ctx.clock = &clock;

        petit::Image frame = make_dummy_frame();
        petit::nav::HoldChopOptions opts{};
        opts.duration_s = 1.0;
        opts.poll_interval_s = 0.25;
        opts.auto_eat = true;

        int axe_checks = 0;
        int captures = 0;
        double eat_done_t = 0.0;
        double second_axe_t = 0.0;
        petit::nav::HoldChopCallbacks cb{};
        cb.is_low_stamina = [&](const petit::ImageView&) { return eat_done_t == 0.0; };
        cb.try_auto_eat = [&](petit::Image&) {
            eat_done_t = clock.now_sec;
            return true;
        };
        cb.capture_frame = [&]() {
            ++captures;
            return make_dummy_frame();
        };
        cb.is_axe_ready = [&](const petit::ImageView&) {
            ++axe_checks;
            if (axe_checks == 1) return false;
            second_axe_t = clock.now_sec;
            return true;
        };
        cb.has_trunk = [](const petit::ImageView&) { return true; };

        const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
        EXPECT_TRUE(res.ok());
        EXPECT_EQ(axe_checks, 2);
        EXPECT_TRUE(captures >= 1);
        EXPECT_TRUE(second_axe_t - eat_done_t >= 0.24);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2) 长按中途补食恢复路径同样走 0.25s 斧头复核；若等待期间收到停机信号立即返回 Stopped
    {
        FakeClock clock;
        MockTouchBackend backend;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.mapper = &mapper;
        ctx.clock = &clock;

        petit::Image frame = make_dummy_frame();
        petit::nav::HoldChopOptions opts{};
        opts.duration_s = 1.5;
        opts.poll_interval_s = 0.25;
        opts.auto_eat = true;

        int stamina_checks = 0;
        int axe_checks = 0;
        double resume_eat_t = -1.0;
        petit::nav::HoldChopCallbacks cb{};
        cb.is_stopped = [&]() {
            return resume_eat_t > 0.0 && (clock.now_sec - resume_eat_t) >= 0.10;
        };
        cb.capture_frame = []() { return make_dummy_frame(); };
        cb.has_trunk = [](const petit::ImageView&) { return true; };
        cb.is_low_stamina = [&](const petit::ImageView&) { return (++stamina_checks) == 2; };
        cb.try_auto_eat = [&](petit::Image&) {
            resume_eat_t = clock.now_sec;
            return true;
        };
        cb.is_axe_ready = [&](const petit::ImageView&) {
            // 首次起按为 true，中途补食恢复后首检为 false 触发 0.25s 等待并在 0.10s 处被停机中断
            return (++axe_checks) == 1;
        };

        const auto res = petit::nav::run_woodcut_hold_chop(ctx, joy, frame, opts, cb);
        EXPECT_EQ(res.status, petit::nav::HoldChopStatus::Stopped);
        EXPECT_EQ(axe_checks, 2); // 中断后严禁再次调用 is_axe_ready
        EXPECT_TRUE(res.released_cleanly);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

void test_woodcut_straight_tilted_no_false_loop_and_cool_snow_vo() {
    FakeClock clock;
    MockTouchBackend touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick joy(guard, mapper, clock);

    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::nav::AutoWoodcuttingConfig cfg{};
    cfg.line_detector = "cv";
    cfg.auto_eat = false;
    cfg.custom_stop = true;
    cfg.custom_max_steps = 50;
    cfg.max_steps_without_tree = 50;

    // 1. 沿倾斜 15° 直线连续走 20 步，严禁因 heading 偏差重复叠加误报「路线疑似成环」；
    //    而真实连续 4 次同向 90° 转角仍必须正常检出成环中止。
    {
        petit::nav::WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        petit::nav::WhiteLineSnapshot snap{};
        snap.route.status = petit::RouteStatus::Follow;
        snap.route.feet = {640, 457};
        snap.route.nearest = {640, 457};
        snap.route.heading = -3.14159265358979323846 * 0.5 + 0.26;
        snap.ahead_px_720 = 240.0;
        for (int step = 1; step <= 20; ++step) {
            const auto r = hooks.on_step_progress(step, snap);
            EXPECT_EQ(r.decision, petit::nav::HookDecision::Continue);
        }
        for (int c = 0; c < 4; ++c) {
            hooks.on_corner_turned(1);
        }
        const auto loop_r = hooks.on_step_progress(21, snap);
        EXPECT_EQ(loop_r.decision, petit::nav::HookDecision::Abort);
    }

    // 2. 冷蓝雪地（BGR=(210,175,130)）在移除硬编码 HSV 蓝水误挖后，原始 route_motion_detail 即可直接识别真实背景滚动，
    //    不再被挖空为 low_texture_vo；同时冷蓝雪地静止帧仍准确识别 NoProgress，且纯白无纹理雪地继续受低纹理保护不误中止。
    {
        auto make_cool_snow_scene = [](int dy_shift) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(210, 175, 130); // 冷蓝雪地（H≈105, S≈97, V≈210）
            // 多列冷蓝色雪坑/树影地标
            constexpr int kCols[] = {180, 330, 470, 790, 930, 1080};
            for (int ci = 0; ci < 6; ++ci) {
                for (int k = 0; k < 5; ++k) {
                    const int sy = ((50 + k * 130 + ci * 27 + dy_shift) % 620) + 40;
                    img.fill_rect_bgr({kCols[ci], sy, 62, 42}, 182, 142, 98);
                }
            }
            img.fill_rect_bgr({636, 100, 8, 520}, 244, 244, 244);
            return img;
        };

        const auto raw_sample = petit::route_motion_detail(
            make_cool_snow_scene(0).view(), make_cool_snow_scene(28).view());
        EXPECT_TRUE(!raw_sample.low_texture_vo);
        EXPECT_EQ(raw_sample.status, petit::RouteMotionStatus::Progress);

        // 冷蓝雪地静止帧（附轻微像素刷新但无位移）仍必须正确识别 NoProgress，防止真卡死漏检。
        petit::Image still_a = make_cool_snow_scene(0);
        petit::Image still_b = make_cool_snow_scene(0);
        still_b.fill_rect_bgr({636, 350, 8, 20}, 220, 220, 220);
        const auto still_sample = petit::route_motion_detail(still_a.view(), still_b.view());
        EXPECT_TRUE(!still_sample.low_texture_vo);
        EXPECT_EQ(still_sample.status, petit::RouteMotionStatus::NoProgress);

        // 真正纯白无地标雪地仍触发 low_texture_vo 且 WoodcutHooks 绝不误中止。
        petit::Image blank_a(1280, 720, 3);
        blank_a.fill_bgr(245, 245, 245);
        petit::Image blank_b(1280, 720, 3);
        blank_b.fill_bgr(245, 245, 245);
        blank_b.fill_rect_bgr({636, 350, 8, 20}, 235, 235, 235);
        const auto blank_sample = petit::route_motion_detail(blank_a.view(), blank_b.view());
        EXPECT_TRUE(blank_sample.low_texture_vo);

        petit::nav::WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        petit::nav::WhiteLineSnapshot snap{};
        snap.route.status = petit::RouteStatus::Follow;
        snap.route.feet = {640, 457};
        snap.route.nearest = {640, 457};
        snap.route.heading = -3.14159265358979323846 * 0.5;
        snap.ahead_px_720 = 260.0;

        for (int step = 0; step < 12; ++step) {
            petit::Image prev = make_cool_snow_scene(step * 28);
            petit::Image cur = make_cool_snow_scene((step + 1) * 28);
            const auto mr = hooks.on_frame_motion(prev.view(), cur.view(), /*frame_changed=*/true, joy);
            EXPECT_EQ(mr.decision, petit::nav::HookDecision::Continue);
            const auto obs_r = hooks.on_frame_observed(cur, step + 1, snap, joy);
            EXPECT_EQ(obs_r.decision, petit::nav::HookDecision::Continue);
            const auto pr = hooks.on_step_progress(step + 1, snap);
            EXPECT_EQ(pr.decision, petit::nav::HookDecision::Continue);
        }
    }
}

} // namespace

int main() {
    test_config_parsing_and_defaults();
    test_hold_completes_full_duration_and_releases();
    test_hold_early_releases_on_tree_felled();
    test_hold_early_releases_on_new_pickup_drop();
    test_hold_releases_safely_on_stop_interrupt();
    test_hold_releases_before_auto_eat_and_on_low_stamina();
    test_hold_releases_safely_on_bag_full();
    test_hold_hit_feedback_distinguishes_air_swing_from_real_hit();
    test_pickup_pill_guard_excludes_neighbor_dialogue();
    test_low_angle_woodcutting_config_parsing();
    test_woodcut_wl_hooks_custom_max_steps_and_clean_release();
    test_woodcut_two_same_dir_corners_and_lost_clears_still();
    test_post_eat_axe_double_check_and_stop_interrupt();
    test_woodcut_straight_tilted_no_false_loop_and_cool_snow_vo();
    if (g_failed == 0) {
        std::printf("[PASS] test_woodcut_hold: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_woodcut_hold: %d failure(s).\n", g_failed);
    return 1;
}
