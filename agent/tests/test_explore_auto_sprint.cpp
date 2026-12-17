#include "petit/explore_auto_sprint.hpp"
#include "petit/tasks_v2.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace petit;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n"; \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                                            \
    do {                                                                                           \
        const auto _va = (a);                                                                      \
        const auto _vb = (b);                                                                      \
        if (!(_va == _vb)) {                                                                       \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b      \
                      << ")\n";                                                                    \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

class MockClock final : public IClock {
public:
    double now = 10.0;
    double now_s() const override { return now; }
    void sleep_s(double seconds) override { now += seconds; }
};

class MockTouch final : public ITouchBackend {
public:
    std::vector<Point> clicks;
    bool click(int x, int y, int = 0, int = 1) override {
        clicks.push_back(Point{x, y});
        return true;
    }
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
};

class StaticFrameSource final : public IFrameSource {
public:
    Image frame;
    explicit StaticFrameSource(Image img) : frame(std::move(img)) {}
    Result<Image> capture() override { return Result<Image>::success(frame.clone()); }
};

Image make_dark_720p() {
    Image img(1280, 720, 3);
    for (int y = 0; y < img.height(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < img.width(); ++x) {
            row[x * 3 + 0] = 35;
            row[x * 3 + 1] = 40;
            row[x * 3 + 2] = 45;
        }
    }
    return img;
}

void draw_filled_circle(Image& img, int cx, int cy, int r, std::uint8_t b, std::uint8_t g, std::uint8_t red) {
    const int r2 = r * r;
    for (int y = std::max(0, cy - r); y <= std::min(img.height() - 1, cy + r); ++y) {
        std::uint8_t* row = img.row(y);
        const int dy = y - cy;
        for (int x = std::max(0, cx - r); x <= std::min(img.width() - 1, cx + r); ++x) {
            const int dx = x - cx;
            if (dx * dx + dy * dy <= r2) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = red;
            }
        }
    }
}

void test_default_off_and_config_parsing() {
    const ExplorationAssistConfig def{};
    EXPECT_FALSE(def.enable_auto_sprint);

    const auto parsed_empty = ExplorationAssistConfig::from_json("{}");
    EXPECT_FALSE(parsed_empty.enable_auto_sprint);

    const auto parsed_on = ExplorationAssistConfig::from_json(R"({"enable_auto_sprint": true})");
    EXPECT_TRUE(parsed_on.enable_auto_sprint);

    ExploreAutoSprintController ctrl{};
    ExploreAutoSprintObservation obs{};
    obs.now_s = 10.0;
    obs.movement_outer_ring_active = true;
    const auto dec = ctrl.evaluate(obs);
    EXPECT_FALSE(dec.should_tap_sprint);
    EXPECT_EQ(dec.reason, AutoSprintSuppressReason::Disabled);
}

void test_dwell_prevents_micro_adjustments_and_cooldown_limits_taps() {
    ExploreAutoSprintConfig cfg{};
    cfg.enabled = true;
    cfg.outer_ring_dwell_s = 0.25;
    cfg.poll_interval_s = 0.20;
    cfg.cooldown_s = 1.80;
    ExploreAutoSprintController ctrl(cfg);

    ExploreAutoSprintObservation obs{};
    obs.movement_outer_ring_active = true;

    // t=1.00: 刚进入外圈 -> 未满驻留时间
    obs.now_s = 1.00;
    auto d1 = ctrl.evaluate(obs);
    EXPECT_FALSE(d1.should_tap_sprint);
    EXPECT_EQ(d1.reason, AutoSprintSuppressReason::DwellNotElapsed);

    // t=1.15: 仍未满 0.25s
    obs.now_s = 1.15;
    auto d2 = ctrl.evaluate(obs);
    EXPECT_FALSE(d2.should_tap_sprint);
    EXPECT_EQ(d2.reason, AutoSprintSuppressReason::DwellNotElapsed);

    // t=1.20: 手动微调松回内圈 -> 驻留计时清零
    obs.now_s = 1.20;
    obs.movement_outer_ring_active = false;
    auto d3 = ctrl.evaluate(obs);
    EXPECT_FALSE(d3.should_tap_sprint);
    EXPECT_EQ(d3.reason, AutoSprintSuppressReason::NotOuterRing);

    // t=1.30 -> t=1.56: 重新持续推到外圈满 0.26s -> 触发单次疾跑点击
    obs.movement_outer_ring_active = true;
    obs.now_s = 1.30;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::DwellNotElapsed);
    obs.now_s = 1.56;
    auto d4 = ctrl.evaluate(obs);
    EXPECT_TRUE(d4.should_tap_sprint);
    EXPECT_EQ(d4.reason, AutoSprintSuppressReason::None);

    // t=1.65: 轮询间隔 0.20s 内抑制
    obs.now_s = 1.65;
    auto d5 = ctrl.evaluate(obs);
    EXPECT_FALSE(d5.should_tap_sprint);
    EXPECT_EQ(d5.reason, AutoSprintSuppressReason::PollInterval);

    // t=2.00: 超过 0.20s 轮询间隔，但仍在 1.80s 冷却内
    obs.now_s = 2.00;
    auto d6 = ctrl.evaluate(obs);
    EXPECT_FALSE(d6.should_tap_sprint);
    EXPECT_EQ(d6.reason, AutoSprintSuppressReason::Cooldown);

    // t=3.40: 超过 1.80s 冷却且已经处于疾跑态 -> 不重复点击
    obs.now_s = 3.40;
    obs.is_sprinting = true;
    auto d7 = ctrl.evaluate(obs);
    EXPECT_FALSE(d7.should_tap_sprint);
    EXPECT_EQ(d7.reason, AutoSprintSuppressReason::AlreadySprinting);

    // t=3.65: 疾跑消失且冷却已过 -> 允许补点一次
    obs.now_s = 3.65;
    obs.is_sprinting = false;
    auto d8 = ctrl.evaluate(obs);
    EXPECT_TRUE(d8.should_tap_sprint);
    EXPECT_EQ(d8.reason, AutoSprintSuppressReason::None);
}

void test_safety_suppression_dialogue_fishing_indoor_low_stamina() {
    ExploreAutoSprintConfig cfg{};
    cfg.enabled = true;
    cfg.outer_ring_dwell_s = 0.25;
    ExploreAutoSprintController ctrl(cfg);

    ExploreAutoSprintObservation obs{};
    obs.movement_outer_ring_active = true;
    obs.now_s = 10.0;
    (void)ctrl.evaluate(obs);
    obs.now_s = 10.30;
    EXPECT_TRUE(ctrl.evaluate(obs).should_tap_sprint);

    // 低体力自动停止并请求释放，且重置驻留计时
    obs.now_s = 10.50;
    obs.low_stamina = true;
    auto d_low = ctrl.evaluate(obs);
    EXPECT_FALSE(d_low.should_tap_sprint);
    EXPECT_TRUE(d_low.should_release_sprint);
    EXPECT_EQ(d_low.reason, AutoSprintSuppressReason::LowStamina);
    obs.low_stamina = false;

    // 室内抑制
    obs.now_s = 11.0;
    obs.is_indoor = true;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::Indoor);
    obs.is_indoor = false;

    // 钓鱼抑制
    obs.now_s = 11.5;
    obs.is_fishing = true;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::Fishing);
    obs.is_fishing = false;

    // 对话保护期抑制
    obs.now_s = 12.0;
    obs.in_dialogue_guard = true;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::DialogueGuard);
    obs.in_dialogue_guard = false;

    // 非主世界 HUD 抑制
    obs.now_s = 12.5;
    obs.has_main_world_hud = false;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::NotMainWorldHud);
}

void test_visual_outer_ring_and_joystick_sample_helpers() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point center = mapper.point("joystick_center");

    Image idle_frame = make_dark_720p();
    EXPECT_FALSE(detect_joystick_outer_ring_active(idle_frame.view(), mapper));

    // 在摇杆正上方外圈 (dy = -88@720p) 绘制白色滑块
    Image pushed_frame = make_dark_720p();
    draw_filled_circle(pushed_frame, center.x, center.y - 88, 22, 245, 245, 245);
    EXPECT_TRUE(detect_joystick_outer_ring_active(pushed_frame.view(), mapper));

    // 全屏纯白背景不得误判为摇杆外圈
    Image all_white(1280, 720, 3);
    for (int y = 0; y < all_white.height(); ++y) {
        std::uint8_t* row = all_white.row(y);
        for (int x = 0; x < all_white.width() * 3; ++x) row[x] = 250;
    }
    EXPECT_FALSE(detect_joystick_outer_ring_active(all_white.view(), mapper));

    // VirtualJoystick 时间线样本辅助函数
    TouchTimelineSample sample{};
    sample.event_kind = TouchEventKind::Move;
    sample.outer_radius_px = 100.0;
    sample.actual_radius_px = 92.0;
    EXPECT_TRUE(is_joystick_sample_outer_ring(sample));
    sample.actual_radius_px = 60.0;
    EXPECT_FALSE(is_joystick_sample_outer_ring(sample));
    sample.actual_radius_px = 96.0;
    sample.event_kind = TouchEventKind::Up;
    EXPECT_FALSE(is_joystick_sample_outer_ring(sample));
}

void test_exploration_assist_integration_clicks_sprint_button() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point jcenter = mapper.point("joystick_center");
    const Point sprint_pt = mapper.point("sprint_button");

    Image pushed_frame = make_dark_720p();
    draw_filled_circle(pushed_frame, jcenter.x, jcenter.y - 88, 22, 245, 245, 245);

    MockClock clock{};
    MockTouch touch_backend{};
    TouchGuard guard(touch_backend, BackendCapability{});
    StaticFrameSource frames(std::move(pushed_frame));

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    ExplorationAssistConfig cfg{};
    cfg.enable_rhythm = false;
    cfg.enable_dialogue = false;
    cfg.enable_auto_eat = false;
    cfg.enable_auto_reel = false;
    cfg.enable_pickup = false;
    cfg.enable_auto_jump = false;
    cfg.enable_auto_sprint = true;
    cfg.enable_tongs = false;
    cfg.enable_bug_catch = false;
    cfg.enable_cooking = false;
    cfg.enable_crafting = false;
    cfg.enable_footprints = false;
    cfg.enable_encyclopedia = false;
    cfg.max_ticks = 6; // 6 ticks * 0.14s ≈ 0.84s > 0.25s dwell

    const auto res = run_exploration_assist(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.auto_sprint_taps, 1);
    EXPECT_EQ(touch_backend.clicks.size(), std::size_t{1});
    if (!touch_backend.clicks.empty()) {
        EXPECT_EQ(touch_backend.clicks[0].x, sprint_pt.x);
        EXPECT_EQ(touch_backend.clicks[0].y, sprint_pt.y);
    }
}

} // namespace

int main() {
    test_default_off_and_config_parsing();
    test_dwell_prevents_micro_adjustments_and_cooldown_limits_taps();
    test_safety_suppression_dialogue_fishing_indoor_low_stamina();
    test_visual_outer_ring_and_joystick_sample_helpers();
    test_exploration_assist_integration_clicks_sprint_button();
    if (g_failures > 0) {
        std::cerr << "test_explore_auto_sprint FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "test_explore_auto_sprint PASSED.\n";
    return 0;
}
