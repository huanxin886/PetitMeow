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
    if (g_failed == 0) {
        std::printf("[PASS] test_woodcut_hold: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_woodcut_hold: %d failure(s).\n", g_failed);
    return 1;
}
