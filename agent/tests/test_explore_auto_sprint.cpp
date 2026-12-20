#include "petit/explore_auto_sprint.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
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

    // t=3.65: #1048 首次检测到非疾跑 -> 等待连续第二帧确认步行，不立刻切换（防单帧漏检反把疾跑关掉）
    obs.now_s = 3.65;
    obs.is_sprinting = false;
    auto d8 = ctrl.evaluate(obs);
    EXPECT_FALSE(d8.should_tap_sprint);
    EXPECT_EQ(d8.reason, AutoSprintSuppressReason::WalkingConfirmPending);

    // t=3.90: 连续第 2 帧确认步行且冷却已过 -> 允许补点一次
    obs.now_s = 3.90;
    obs.is_sprinting = false;
    auto d9 = ctrl.evaluate(obs);
    EXPECT_TRUE(d9.should_tap_sprint);
    EXPECT_EQ(d9.reason, AutoSprintSuppressReason::None);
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

class FlakyTouch final : public ITouchBackend {
public:
    int fail_remaining = 0;
    std::vector<Point> clicks;
    bool click(int x, int y, int = 0, int = 1) override {
        if (fail_remaining > 0) {
            --fail_remaining;
            return false;
        }
        clicks.push_back(Point{x, y});
        return true;
    }
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
};

class AlwaysNonRodHudProbe final : public IHudProbe {
public:
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return false; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return false; }
};

void draw_sprint_glow(Image& img, const CoordMapper& mapper) {
    // 绘制围绕 sprint_button 的亮黄光环（匹配 eval_sprint_ring_at 的 31..46px 环带）。
    const Point sp = mapper.point("sprint_button");
    const double s = mapper.scale();
    const int r_in = static_cast<int>(std::lround(32.0 * s));
    const int r_out = static_cast<int>(std::lround(45.0 * s));
    for (int y = std::max(0, sp.y - r_out); y <= std::min(img.height() - 1, sp.y + r_out); ++y) {
        std::uint8_t* row = img.row(y);
        const int dy = y - sp.y;
        for (int x = std::max(0, sp.x - r_out); x <= std::min(img.width() - 1, sp.x + r_out); ++x) {
            const int dx = x - sp.x;
            const int d2 = dx * dx + dy * dy;
            if (d2 >= r_in * r_in && d2 <= r_out * r_out) {
                // BGR 亮金黄 (B=30, G=220, R=250)
                row[x * 3 + 0] = 30;
                row[x * 3 + 1] = 220;
                row[x * 3 + 2] = 250;
            }
        }
    }
}

void draw_cream_dialogue_bubble(Image& img, const CoordMapper& mapper) {
    const Rect roi = mapper.bottom_anchored_roi("bubble_interior", 0).clamped(img.width(), img.height());
    for (int y = roi.y; y < roi.bottom(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = roi.x; x < roi.right(); ++x) {
            // 底部奶油气泡底色 + 少量深棕文字墨迹像素，匹配 DialogueDetector::has_cream_bubble_body。
            const bool is_ink = ((y - roi.y) >= 8 && (y - roi.y) <= 18 && ((x - roi.x) % 12) < 2);
            row[x * 3 + 0] = is_ink ? 70 : 212;
            row[x * 3 + 1] = is_ink ? 80 : 234;
            row[x * 3 + 2] = is_ink ? 95 : 236;
        }
    }
}

void test_production_hud_probe_and_auto_reel_do_not_block_empty_handed_sprint() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point jcenter = mapper.point("joystick_center");
    const Point sprint_pt = mapper.point("sprint_button");

    Image pushed_frame = make_dark_720p();
    draw_filled_circle(pushed_frame, jcenter.x, jcenter.y - 88, 22, 245, 245, 245);

    MockClock clock{};
    MockTouch touch_backend{};
    TouchGuard guard(touch_backend, BackendCapability{});
    StaticFrameSource frames(std::move(pushed_frame));
    AlwaysNonRodHudProbe hud_probe{};
    BiteDetector bite{};

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud_probe; // 模拟生产态空手/捕虫网探索时 is_idle_hud 恒为 false
    ctx.bite = &bite;

    ExplorationAssistConfig cfg{};
    cfg.enable_rhythm = false;
    cfg.enable_dialogue = false;
    cfg.enable_auto_eat = false;
    cfg.enable_auto_reel = true; // 默认开启自动收线
    cfg.enable_pickup = false;
    cfg.enable_auto_jump = false;
    cfg.enable_auto_sprint = true;
    cfg.enable_tongs = false;
    cfg.enable_bug_catch = false;
    cfg.enable_cooking = false;
    cfg.enable_crafting = false;
    cfg.enable_footprints = false;
    cfg.enable_encyclopedia = false;
    cfg.max_ticks = 12; // enable_auto_reel=true 时为 30Hz 轮询（约 0.033s/tick），12 帧约 0.40s > 0.25s dwell

    const auto res = run_exploration_assist(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.auto_sprint_taps, 1);
    EXPECT_EQ(touch_backend.clicks.size(), std::size_t{1});
    if (!touch_backend.clicks.empty()) {
        EXPECT_EQ(touch_backend.clicks[0].x, sprint_pt.x);
        EXPECT_EQ(touch_backend.clicks[0].y, sprint_pt.y);
    }
}

void test_touch_failure_rolls_back_cooldown_and_count() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point jcenter = mapper.point("joystick_center");
    Image pushed_frame = make_dark_720p();
    draw_filled_circle(pushed_frame, jcenter.x, jcenter.y - 88, 22, 245, 245, 245);

    FlakyTouch flaky{};
    flaky.fail_remaining = 1;
    TouchGuard guard(flaky, BackendCapability{});
    TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;

    ExploreAutoSprintConfig cfg{};
    cfg.enabled = true;
    cfg.outer_ring_dwell_s = 0.25;
    cfg.poll_interval_s = 0.20;
    cfg.cooldown_s = 1.80;
    ExploreAutoSprintController ctrl(cfg);

    // 驻留期
    auto d0 = ctrl.step_and_maybe_tap(ctx, pushed_frame.view(), 10.00, false, false, false, false, true);
    EXPECT_FALSE(d0.should_tap_sprint);
    // 首次触控失败 -> 回滚冷却与锁存态，不得计入 tap
    auto d1 = ctrl.step_and_maybe_tap(ctx, pushed_frame.view(), 10.30, false, false, false, false, true);
    EXPECT_FALSE(d1.should_tap_sprint);
    EXPECT_FALSE(ctrl.sprint_engaged());
    EXPECT_EQ(ctrl.total_taps(), 0);
    EXPECT_TRUE(flaky.clicks.empty());

    // 过 0.25s 轮询间隔（远小于 1.80s 冷却）-> 立即允许重试并成功
    auto d2 = ctrl.step_and_maybe_tap(ctx, pushed_frame.view(), 10.55, false, false, false, false, true);
    EXPECT_TRUE(d2.should_tap_sprint);
    EXPECT_TRUE(ctrl.sprint_engaged());
    EXPECT_EQ(ctrl.total_taps(), 1);
    EXPECT_EQ(flaky.clicks.size(), std::size_t{1});
}

void test_dialogue_bubble_suppresses_sprint_even_when_auto_dialogue_disabled() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point jcenter = mapper.point("joystick_center");
    Image frame = make_dark_720p();
    draw_filled_circle(frame, jcenter.x, jcenter.y - 88, 22, 245, 245, 245);
    draw_cream_dialogue_bubble(frame, mapper);

    MockClock clock{};
    MockTouch touch_backend{};
    TouchGuard guard(touch_backend, BackendCapability{});
    StaticFrameSource frames(std::move(frame));

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    ExplorationAssistConfig cfg{};
    cfg.enable_rhythm = false;
    cfg.enable_dialogue = false; // 关闭自动对话时仍需受对话气泡保护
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
    cfg.max_ticks = 6;

    const auto res = run_exploration_assist(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.auto_sprint_taps, 0);
    EXPECT_TRUE(touch_backend.clicks.empty());
}

void test_release_sprint_taps_only_when_currently_sprinting() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point jcenter = mapper.point("joystick_center");
    Image no_glow = make_dark_720p();
    draw_filled_circle(no_glow, jcenter.x, jcenter.y - 88, 22, 245, 245, 245);

    Image with_glow = no_glow.clone();
    draw_sprint_glow(with_glow, mapper);
    EXPECT_FALSE(detect_is_sprinting(no_glow.view(), mapper));
    EXPECT_TRUE(detect_is_sprinting(with_glow.view(), mapper));

    MockTouch touch_backend{};
    TouchGuard guard(touch_backend, BackendCapability{});
    TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;

    ExploreAutoSprintConfig cfg{};
    cfg.enabled = true;
    cfg.outer_ring_dwell_s = 0.25;
    ExploreAutoSprintController ctrl(cfg);

    // 1. 触发疾跑
    (void)ctrl.step_and_maybe_tap(ctx, no_glow.view(), 10.00, false, false, false, false, true);
    EXPECT_TRUE(ctrl.step_and_maybe_tap(ctx, no_glow.view(), 10.30, false, false, false, false, true).should_tap_sprint);
    EXPECT_EQ(touch_backend.clicks.size(), std::size_t{1});

    // 2. 低体力触发释放，但画面已无疾跑光环 -> 不点按（防误把疾跑重新打开）
    auto rel_no_glow = ctrl.step_and_maybe_tap(ctx, no_glow.view(), 10.60, false, false, false, true, true);
    EXPECT_TRUE(rel_no_glow.should_release_sprint);
    EXPECT_EQ(touch_backend.clicks.size(), std::size_t{1});

    // 3. 重新触发疾跑后，低体力且画面确认疾跑光环激活 -> 点按 sprint_button 释放一次
    (void)ctrl.step_and_maybe_tap(ctx, no_glow.view(), 12.50, false, false, false, false, true);
    EXPECT_TRUE(ctrl.step_and_maybe_tap(ctx, no_glow.view(), 12.80, false, false, false, false, true).should_tap_sprint);
    EXPECT_EQ(touch_backend.clicks.size(), std::size_t{2});

    auto rel_with_glow = ctrl.step_and_maybe_tap(ctx, with_glow.view(), 13.10, false, false, false, true, true);
    EXPECT_TRUE(rel_with_glow.should_release_sprint);
    EXPECT_EQ(touch_backend.clicks.size(), std::size_t{3});
}

void test_1080p_with_insets_and_outer_ring_min_ratio() {
    CoordMapper mapper_1080(1920, 1080, Insets{60, 0, 60, 0});
    const Point c1080 = mapper_1080.point("joystick_center");
    Image img1080(1920, 1080, 3);
    for (int y = 0; y < img1080.height(); ++y) {
        std::uint8_t* row = img1080.row(y);
        for (int x = 0; x < img1080.width(); ++x) {
            row[x * 3 + 0] = 35;
            row[x * 3 + 1] = 40;
            row[x * 3 + 2] = 45;
        }
    }
    EXPECT_FALSE(detect_joystick_outer_ring_active(img1080.view(), mapper_1080));
    const int offset_1080 = static_cast<int>(std::lround(88.0 * mapper_1080.scale()));
    const int r_1080 = static_cast<int>(std::lround(22.0 * mapper_1080.scale()));
    draw_filled_circle(img1080, c1080.x + offset_1080, c1080.y, r_1080, 245, 245, 245);
    EXPECT_TRUE(detect_joystick_outer_ring_active(img1080.view(), mapper_1080));

    // outer_ring_min_ratio 阈值调节：半外圈滑块 (dy=-64@720p, r=22) 在 0.95 时未达外圈，在 0.55 时计为外圈
    CoordMapper mapper_720(1280, 720, Insets{});
    const Point c720 = mapper_720.point("joystick_center");
    Image mid_ring = make_dark_720p();
    draw_filled_circle(mid_ring, c720.x, c720.y - 64, 22, 245, 245, 245);
    EXPECT_FALSE(detect_joystick_outer_ring_active(mid_ring.view(), mapper_720, 0.95));
    EXPECT_TRUE(detect_joystick_outer_ring_active(mid_ring.view(), mapper_720, 0.55));
}

void test_food_bag_backoff_suppresses_sprint() {
    CoordMapper mapper(1280, 720, Insets{});
    const Point jcenter = mapper.point("joystick_center");
    Image pushed = make_dark_720p();
    draw_filled_circle(pushed, jcenter.x, jcenter.y - 88, 22, 245, 245, 245);

    FoodVision food{};
    (void)food.bag_backoff().record_opening();
    (void)food.bag_backoff().record_opening();
    (void)food.bag_backoff().record_opening();
    EXPECT_TRUE(food.bag_backoff().paused());

    MockTouch touch_backend{};
    TouchGuard guard(touch_backend, BackendCapability{});
    TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.food = &food;

    ExploreAutoSprintConfig cfg{};
    cfg.enabled = true;
    ExploreAutoSprintController ctrl(cfg);

    auto d = ctrl.step_assist_frame(ctx, pushed.view(), 20.0, -1e9, -1e9, false);
    EXPECT_FALSE(d.should_tap_sprint);
    EXPECT_EQ(d.reason, AutoSprintSuppressReason::LowStamina);
    EXPECT_TRUE(touch_backend.clicks.empty());
}

void test_consecutive_walking_confirm_guards_transient_sprint_miss() {
    ExploreAutoSprintConfig cfg{};
    cfg.enabled = true;
    cfg.outer_ring_dwell_s = 0.25;
    cfg.poll_interval_s = 0.20;
    cfg.cooldown_s = 1.80;
    cfg.min_walking_confirm_frames = 2;
    ExploreAutoSprintController ctrl(cfg);

    ExploreAutoSprintObservation obs{};
    obs.movement_outer_ring_active = true;
    obs.is_sprinting = true;
    obs.now_s = 10.00;
    (void)ctrl.evaluate(obs);
    obs.now_s = 10.30;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::AlreadySprinting);

    // 单帧瞬时漏检疾跑光环 -> 必须暂缓，不得点击
    obs.now_s = 10.55;
    obs.is_sprinting = false;
    auto d_miss = ctrl.evaluate(obs);
    EXPECT_FALSE(d_miss.should_tap_sprint);
    EXPECT_EQ(d_miss.reason, AutoSprintSuppressReason::WalkingConfirmPending);

    // 下一帧恢复疾跑光环 -> 步行连续计数清零
    obs.now_s = 10.80;
    obs.is_sprinting = true;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::AlreadySprinting);

    // 再次单帧漏检 -> 仍暂缓
    obs.now_s = 11.05;
    obs.is_sprinting = false;
    EXPECT_EQ(ctrl.evaluate(obs).reason, AutoSprintSuppressReason::WalkingConfirmPending);

    // 连续第 2 帧确认步行 -> 触发补点
    obs.now_s = 11.30;
    obs.is_sprinting = false;
    auto d_confirm = ctrl.evaluate(obs);
    EXPECT_TRUE(d_confirm.should_tap_sprint);
    EXPECT_EQ(d_confirm.reason, AutoSprintSuppressReason::None);
}

void test_dialogue_bubble_suppresses_auto_jump_even_when_auto_dialogue_disabled() {
    CoordMapper mapper(1280, 720, Insets{});
    Image frame = make_dark_720p();
    // 绘制有效的跳跃提示按钮 + 底部奶油对话气泡
    frame.fill_rect_bgr({952, 371, 80, 80}, 20, 215, 240);
    draw_cream_dialogue_bubble(frame, mapper);

    MockClock clock{};
    MockTouch touch_backend{};
    TouchGuard guard(touch_backend, BackendCapability{});
    StaticFrameSource frames(std::move(frame));

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    ExplorationAssistConfig cfg{};
    cfg.enable_rhythm = false;
    cfg.enable_dialogue = false; // #871：关闭自动对话时仍需拦截对话期间误跳
    cfg.enable_auto_eat = false;
    cfg.enable_auto_reel = false;
    cfg.enable_pickup = false;
    cfg.enable_auto_jump = true;
    cfg.enable_auto_sprint = false;
    cfg.enable_tongs = false;
    cfg.enable_bug_catch = false;
    cfg.enable_cooking = false;
    cfg.enable_crafting = false;
    cfg.enable_footprints = false;
    cfg.enable_encyclopedia = false;
    cfg.max_ticks = 4;

    const auto res = run_exploration_assist(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.jumps, 0);
    EXPECT_TRUE(touch_backend.clicks.empty());
}

Image make_jump_prompt_frame(const CoordMapper& mapper, bool with_prompt) {
    Image img = make_dark_720p();
    if (!with_prompt) return img;
    // 在 jump_prompt ROI (924,343,136,136) 中央填充 ~35% 亮黄色像素（落入 [0.15, 0.72] 检测区间）。
    const Rect roi = mapper.roi("jump_prompt");
    const int x0 = roi.x + roi.w / 5;
    const int y0 = roi.y + roi.h / 5;
    const int x1 = roi.x + (roi.w * 4) / 5;
    const int y1 = roi.y + (roi.h * 4) / 5;
    for (int y = y0; y < y1; ++y) {
        auto* row = img.row(y);
        for (int x = x0; x < x1; ++x) {
            row[x * 3 + 0] = 20;  // B
            row[x * 3 + 1] = 225; // G
            row[x * 3 + 2] = 250; // R
        }
    }
    return img;
}

class ScriptedFrameSource final : public IFrameSource {
public:
    std::vector<Image> frames;
    std::size_t idx = 0;
    Result<Image> capture() override {
        if (frames.empty()) return Result<Image>::success(make_dark_720p());
        const std::size_t cur = std::min(idx, frames.size() - 1);
        ++idx;
        return Result<Image>::success(frames[cur].clone());
    }
};

void test_resident_auto_jump_latch_pr816() {
    CoordMapper mapper(1280, 720, Insets{});
    const Image with_jump = make_jump_prompt_frame(mapper, true);
    const Image no_jump = make_jump_prompt_frame(mapper, false);
    EXPECT_TRUE(JumpPromptDetector::is_visible(with_jump.view(), mapper));
    EXPECT_FALSE(JumpPromptDetector::is_visible(no_jump.view(), mapper));

    // 1. 持续显示跳跃提示（模拟聊天框打开未真正起跳）：多轮冷却后仍严格只触发 1 次。
    {
        MockClock clock{};
        clock.now = 10.0;
        MockTouch touch_be{};
        TouchGuard guard(touch_be, BackendCapability{});
        ScriptedFrameSource frames{};
        for (int i = 0; i < 20; ++i) frames.frames.push_back(with_jump.clone());
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        ExplorationAssistConfig cfg{};
        cfg.enable_rhythm = cfg.enable_dialogue = cfg.enable_auto_eat = cfg.enable_auto_reel = false;
        cfg.enable_pickup = cfg.enable_tongs = cfg.enable_bug_catch = cfg.enable_cooking = false;
        cfg.enable_crafting = cfg.enable_footprints = cfg.enable_encyclopedia = false;
        cfg.enable_auto_sprint = false;
        cfg.enable_auto_jump = true;
        cfg.max_ticks = 20;
        const auto res = run_exploration_assist(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.jumps, 1);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{1});
    }

    // 2. 单帧闪烁丢失不解锁；连续 2 帧消失后再出现才重新武装并触发第 2 次。
    {
        MockClock clock{};
        clock.now = 10.0;
        MockTouch touch_be{};
        TouchGuard guard(touch_be, BackendCapability{});
        ScriptedFrameSource frames{};
        // tick 0: True (press #1, t=10.0); ticks 1..5: 冷却中 (t=10.1..10.5)
        for (int i = 0; i < 6; ++i) frames.frames.push_back(with_jump.clone());
        // tick 6 (t=10.6): 单次 False -> missing_streak=1（不可解锁）
        frames.frames.push_back(no_jump.clone());
        // tick 7 (t=10.7): True -> 仍锁存，不按
        frames.frames.push_back(with_jump.clone());
        // tick 8, 9 (t=10.8, 10.9): 连续 2 次 False -> 解锁
        frames.frames.push_back(no_jump.clone());
        frames.frames.push_back(no_jump.clone());
        // tick 10..12: True -> 重新触发 press #2，后续继续锁存
        frames.frames.push_back(with_jump.clone());
        frames.frames.push_back(with_jump.clone());
        frames.frames.push_back(with_jump.clone());

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        ExplorationAssistConfig cfg{};
        cfg.enable_rhythm = cfg.enable_dialogue = cfg.enable_auto_eat = cfg.enable_auto_reel = false;
        cfg.enable_pickup = cfg.enable_tongs = cfg.enable_bug_catch = cfg.enable_cooking = false;
        cfg.enable_crafting = cfg.enable_footprints = cfg.enable_encyclopedia = false;
        cfg.enable_auto_sprint = false;
        cfg.enable_auto_jump = true;
        cfg.max_ticks = static_cast<int>(frames.frames.size());
        const auto res = run_exploration_assist(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.jumps, 2);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{2});
    }

    // 3. 对话气泡中断会清零 missing_streak（中断前 1 次 False + 中断后 1 次 False 不可拼凑解锁）。
    {
        Image cream_dlg = make_dark_720p();
        draw_cream_dialogue_bubble(cream_dlg, mapper);
        MockClock clock{};
        clock.now = 10.0;
        MockTouch touch_be{};
        TouchGuard guard(touch_be, BackendCapability{});
        DialogueDetector dlg{};
        ScriptedFrameSource frames{};
        // tick 0: True (press #1); ticks 1..5: 冷却
        for (int i = 0; i < 6; ++i) frames.frames.push_back(with_jump.clone());
        // tick 6: False (miss #1 pre-interruption)
        frames.frames.push_back(no_jump.clone());
        // tick 7: 对话气泡中断 -> 重置 missing_streak
        frames.frames.push_back(cream_dlg.clone());
        // ticks 8..13: 退出对话后的 0.55s 保护期（仍应保持 missing_streak=0）
        for (int i = 0; i < 6; ++i) frames.frames.push_back(no_jump.clone());
        // tick 14: 保护期结束后的第 1 次有效 False -> 只能算 miss #1，不可与 tick 6 拼凑
        frames.frames.push_back(no_jump.clone());
        // tick 15: True -> 必须仍处于锁存态，不得再次触发跳跃
        frames.frames.push_back(with_jump.clone());

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dlg;

        ExplorationAssistConfig cfg{};
        cfg.enable_rhythm = cfg.enable_auto_eat = cfg.enable_auto_reel = false;
        cfg.enable_pickup = cfg.enable_tongs = cfg.enable_bug_catch = cfg.enable_cooking = false;
        cfg.enable_crafting = cfg.enable_footprints = cfg.enable_encyclopedia = false;
        cfg.enable_auto_sprint = false;
        cfg.enable_dialogue = true;
        cfg.enable_auto_jump = true;
        cfg.max_ticks = static_cast<int>(frames.frames.size());
        const auto res = run_exploration_assist(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.jumps, 1);
    }
}

} // namespace

int main() {
    test_default_off_and_config_parsing();
    test_dwell_prevents_micro_adjustments_and_cooldown_limits_taps();
    test_safety_suppression_dialogue_fishing_indoor_low_stamina();
    test_visual_outer_ring_and_joystick_sample_helpers();
    test_exploration_assist_integration_clicks_sprint_button();
    test_production_hud_probe_and_auto_reel_do_not_block_empty_handed_sprint();
    test_touch_failure_rolls_back_cooldown_and_count();
    test_dialogue_bubble_suppresses_sprint_even_when_auto_dialogue_disabled();
    test_release_sprint_taps_only_when_currently_sprinting();
    test_1080p_with_insets_and_outer_ring_min_ratio();
    test_food_bag_backoff_suppresses_sprint();
    test_consecutive_walking_confirm_guards_transient_sprint_miss();
    test_dialogue_bubble_suppresses_auto_jump_even_when_auto_dialogue_disabled();
    test_resident_auto_jump_latch_pr816();
    if (g_failures > 0) {
        std::cerr << "test_explore_auto_sprint FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "test_explore_auto_sprint PASSED.\n";
    return 0;
}
