#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "petit/common/runtime/clock.hpp"
#include "petit/touch_guard.hpp"

namespace {

int g_failed = 0;

void expect_true(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

void expect_near(double actual, double expected, double tol, const char* expr, int line) {
    if (!std::isfinite(actual) || std::abs(actual - expected) > tol) {
        std::cerr << "[FAIL] line " << line << ": " << expr
                  << " actual=" << actual << " expected=" << expected << " tol=" << tol << "\n";
        ++g_failed;
    }
}

#define EXPECT_TRUE(c) expect_true((c), #c, __LINE__)
#define EXPECT_NEAR(a, e, t) expect_near((a), (e), (t), #a " ~= " #e, __LINE__)

class SimClock final : public petit::IClock {
public:
    explicit SimClock(double start_s = 100.0) : now_(start_s) {}
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) {
            now_ += seconds;
            total_slept_s += seconds;
        }
    }
    void advance_s(double seconds) {
        if (seconds > 0.0) {
            now_ += seconds;
        }
    }

    double total_slept_s = 0.0;

private:
    double now_ = 100.0;
};

struct TouchRec {
    double t_s = 0.0;
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
    int arg_ms = 0;
};

class RecBackend final : public petit::ITouchBackend {
public:
    explicit RecBackend(const SimClock& clk) : clk_(clk) {}
    std::vector<TouchRec> events;
    int fail_up_remaining = 0;
    bool fail_up_always = false;

    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({clk_.now_s(), "down", contact, x, y, 0});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        events.push_back({clk_.now_s(), "move", contact, x, y, 0});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({clk_.now_s(), "up", contact, 0, 0, 0});
        if (fail_up_always) {
            return false;
        }
        if (fail_up_remaining > 0) {
            --fail_up_remaining;
            return false;
        }
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        events.push_back({clk_.now_s(), "click", contact, x, y, 0});
        return true;
    }
    bool click_short(int x, int y, int hold_ms, int contact, int) override {
        events.push_back({clk_.now_s(), "click_short", contact, x, y, hold_ms});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int) override {
        (void)x2;
        (void)y2;
        events.push_back({clk_.now_s(), "swipe", contact, x1, y1, duration_ms});
        return true;
    }

private:
    const SimClock& clk_;
};

void test_bench21_zero_ms_stream_reset_and_zero_overhead_when_elapsed() {
    SimClock clk(1000.0);
    RecBackend be(clk);
    petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

    // 1. 复现 bench21 0ms 竞态：contact=0 抬起结束全指流 (1->0)，0ms 后立刻按下 contact=1 划镜头。
    EXPECT_TRUE(guard.down(0, 180, 520));
    EXPECT_TRUE(guard.move(0, 180, 380));
    const double t_up0 = clk.now_s();
    EXPECT_TRUE(guard.up(0));

    // 0ms 后直接按下 contact=1：统一调度层自动补齐 >=50ms 跨帧流重置间隔，根治同帧吞转镜。
    EXPECT_TRUE(guard.down(1, 760, 320));
    const double t_down1 = be.events.back().t_s;
    EXPECT_TRUE((t_down1 - t_up0) >= 0.050 - 1e-6);
    EXPECT_TRUE(guard.pacing_stats().stream_gap_waits == 1);
    EXPECT_NEAR(guard.pacing_stats().stream_gap_total_ms, 50.0, 1.0);
    EXPECT_TRUE(guard.up(1));

    // 2. 复现 bench21 正常间隔（508ms 后再划镜头）：已有耗时完全抵扣，补睡严格为 0ms！
    const double slept_before = clk.total_slept_s;
    clk.advance_s(0.508);
    EXPECT_TRUE(guard.down(1, 760, 320));
    EXPECT_NEAR(clk.total_slept_s - slept_before, 0.0, 1e-9);
    EXPECT_TRUE(guard.pacing_stats().stream_gap_waits == 1);
    EXPECT_TRUE(guard.up(1));
}

void test_concurrent_multitouch_zero_stream_gap() {
    SimClock clk(2000.0);
    RecBackend be(clk);
    petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

    // contact=0 保持按住期间（active_count > 0），并发按下 contact=1 与 contact=2（ACTION_POINTER_DOWN）必须 0ms 瞬发。
    EXPECT_TRUE(guard.down(0, 180, 520));
    const double t0 = clk.now_s();
    EXPECT_TRUE(guard.down(1, 760, 320));
    EXPECT_TRUE(guard.down(2, 1100, 540));
    EXPECT_NEAR(clk.now_s() - t0, 0.0, 1e-9);
    EXPECT_TRUE(guard.pacing_stats().stream_gap_waits == 0);
    EXPECT_TRUE(guard.active_count() == 3);

    // 抬起非末尾手指 contact=1（active_count 3->2）不算流结束；抬起 contact=2、0 后归零才记录流结束。
    EXPECT_TRUE(guard.up(1));
    EXPECT_TRUE(guard.up(2));
    EXPECT_TRUE(guard.up(0));
    EXPECT_TRUE(guard.active_count() == 0);
}

void test_low_fps_adaptive_pacing_and_tap_profiles() {
    SimClock clk(3000.0);
    RecBackend be(clk);
    petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

    // 30 FPS 档位：Fast=55ms, Ui=75ms (路由至 click), Firm=110ms
    EXPECT_TRUE(guard.effective_tap_hold_ms(petit::TapProfile::Fast) == 55);
    EXPECT_TRUE(guard.effective_tap_hold_ms(petit::TapProfile::Ui) == 75);
    EXPECT_TRUE(guard.effective_tap_hold_ms(petit::TapProfile::Firm) == 110);
    EXPECT_NEAR(guard.effective_stream_reset_gap_s(), 0.050, 1e-6);

    EXPECT_TRUE(guard.tap(500, 300, petit::TapProfile::Ui));
    EXPECT_TRUE(be.events.back().op == "click");
    EXPECT_TRUE(guard.tap(500, 300, petit::TapProfile::Fast));
    EXPECT_TRUE(be.events.back().op == "click_short" && be.events.back().arg_ms == 55);
    EXPECT_TRUE(guard.tap(500, 300, petit::TapProfile::Firm));
    EXPECT_TRUE(be.events.back().op == "click_short" && be.events.back().arg_ms == 110);

    // 低帧 12 FPS：流重置自动抬升至 120ms 封顶，Tap 按住抬升至 ceil(2000/12)=167ms（<190ms）
    guard.set_observed_fps(12.0f);
    EXPECT_NEAR(guard.effective_stream_reset_gap_s(), 0.120, 1e-6);
    EXPECT_TRUE(guard.effective_tap_hold_ms(petit::TapProfile::Ui) == 167);

    // 紧接上一次点击后仅过 40ms 再按新流：只补齐剩余 80ms（差值扣减，绝不重复叠睡 120ms）
    clk.advance_s(0.040);
    const double t_before = clk.now_s();
    EXPECT_TRUE(guard.down(0, 200, 200));
    EXPECT_NEAR((clk.now_s() - t_before) * 1000.0, 80.0, 1.0);
    EXPECT_TRUE(guard.up(0));

    // 低帧下 TapProfile::Ui 会经 click_short 透传动态按住时长 167ms
    EXPECT_TRUE(guard.tap(400, 400, petit::TapProfile::Ui));
    EXPECT_TRUE(be.events.back().op == "click_short" && be.events.back().arg_ms == 167);

    // 极小正浮点 FPS（如 1e-9f）必须安全封顶至 120ms / 190ms，严禁 double->int 溢出 UB
    guard.set_observed_fps(1e-9f);
    EXPECT_NEAR(guard.effective_stream_reset_gap_s(), 0.120, 1e-6);
    EXPECT_NEAR(guard.effective_same_contact_repress_gap_s(), 0.120, 1e-6);
    EXPECT_TRUE(guard.effective_tap_hold_ms(petit::TapProfile::Ui) == 190);
}

void test_scope_interrupt_during_pacing_and_accessibility_gap() {
    SimClock clk(4000.0);
    RecBackend be(clk);
    petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Accessibility), &clk);

    EXPECT_TRUE(guard.effective_tap_hold_ms(petit::TapProfile::Ui) == 110);
    EXPECT_TRUE(guard.tap(100, 100, petit::TapProfile::Ui));
    EXPECT_TRUE(be.events.back().op == "click_short" && be.events.back().arg_ms == 110);

    // 在流重置补睡中途由 TouchCommandScope 撤销许可：立即中止，严禁下发新点击！
    int checks = 0;
    const std::size_t before_count = be.events.size();
    {
        petit::TouchCommandScope scope(guard, [&]() { return ++checks <= 2; });
        EXPECT_TRUE(!guard.down(0, 120, 120));
    }
    EXPECT_TRUE(be.events.size() == before_count);
    EXPECT_TRUE(guard.active_count() == 0);
}

void test_contact_dwell_and_hold_tap() {
    SimClock clk(5000.0);
    RecBackend be(clk);
    petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

    EXPECT_TRUE(guard.down(1, 700, 360));
    EXPECT_TRUE(guard.wait_contact_dwell_since_down(1, 0.025));
    EXPECT_TRUE(guard.move(1, 820, 360));
    EXPECT_TRUE(guard.wait_contact_dwell_since_move(1, 0.020));
    EXPECT_TRUE(guard.up(1));

    const double t_down = be.events[0].t_s;
    const double t_move = be.events[1].t_s;
    const double t_up = be.events[2].t_s;
    EXPECT_NEAR((t_move - t_down) * 1000.0, 25.0, 1.0);
    EXPECT_NEAR((t_up - t_move) * 1000.0, 20.0, 1.0);

    // 测试 hold_tap 可中断释放
    bool stop_now = false;
    int poll = 0;
    const bool completed = guard.hold_tap(
        900, 500, 0.20,
        [&]() {
            if (++poll >= 3) stop_now = true;
            return stop_now;
        },
        0,
        true);
    EXPECT_TRUE(!completed);
    EXPECT_TRUE(guard.active_count() == 0);

    // hold_tap 边界：NaN 时长拒发、should_stop 抛异常时必释放触点、无时钟拒发不退化为 0ms 点按
    EXPECT_TRUE(!guard.hold_tap(900, 500, std::numeric_limits<double>::quiet_NaN()));
    EXPECT_TRUE(guard.active_count() == 0);

    int throw_poll = 0;
    const bool threw_ok = guard.hold_tap(
        900, 500, 0.20,
        [&]() -> bool {
            if (++throw_poll >= 2) throw std::runtime_error("stop probe failure");
            return false;
        },
        0,
        true);
    EXPECT_TRUE(!threw_ok);
    EXPECT_TRUE(guard.active_count() == 0);

    petit::TouchGuard no_clock_guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), nullptr);
    EXPECT_TRUE(!no_clock_guard.hold_tap(900, 500, 0.15));
    EXPECT_TRUE(no_clock_guard.active_count() == 0);
}

void test_up_desync_self_heal_and_reset() {
    // 1. 复现 Android 16 前台长按后 TOUCH_UP 连续被 InputDispatcher 丢弃（UP_DESYNC）：
    //    前 kUpDesyncResetThreshold - 1 次保守保持 active_；达到阈值时强制自愈清槽并刷新时间戳，
    //    当次仍诚实返回 false（绝不伪报抬指成功），随后阻断 ensure_release() 无限连刷并允许下一轮 down() 恢复。
    {
        SimClock clk(6000.0);
        RecBackend be(clk);
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

        EXPECT_TRUE(guard.down(0, 1100, 520));
        clk.advance_s(2.4);
        be.fail_up_always = true;

        // 前 threshold - 1 次 up 失败：保守保持 active_，允许上层重试并阻断受损多段手势
        for (int attempt = 1; attempt < petit::TouchGuard::kUpDesyncResetThreshold; ++attempt) {
            EXPECT_TRUE(!guard.up(0));
            EXPECT_TRUE(guard.is_pressed(0));
            EXPECT_TRUE(guard.active_count() == 1);
            EXPECT_TRUE(guard.up_fail_streak(0) == attempt);
            EXPECT_TRUE(guard.desync_reset_count() == 0);
        }

        // 第 threshold 次 up 仍失败：触发有界失同步自愈，强清 active_、记录流结束并递增诊断计数，当次诚实返回 false
        const double t_heal = clk.now_s();
        EXPECT_TRUE(!guard.up(0));
        EXPECT_TRUE(!guard.is_pressed(0));
        EXPECT_TRUE(guard.active_count() == 0);
        EXPECT_TRUE(guard.up_fail_streak(0) == 0);
        EXPECT_TRUE(guard.desync_reset_count() == 1);
        EXPECT_NEAR(guard.last_contact_up_s(0), t_heal, 1e-9);
        EXPECT_NEAR(guard.last_stream_end_s(), t_heal, 1e-9);

        // 模拟 ensure_release() 后续 200 次轮询：不再下发任何无效 touch_up
        const std::size_t events_after_heal = be.events.size();
        for (int i = 0; i < 200; ++i) {
            if (guard.is_pressed(0)) {
                (void)guard.up(0);
            }
        }
        EXPECT_TRUE(be.events.size() == events_after_heal);

        // 后续 down() 立即恢复工作，并遵守流重置跨帧间隔 (>=50ms)
        be.fail_up_always = false;
        EXPECT_TRUE(guard.down(0, 1100, 520));
        EXPECT_TRUE(guard.is_pressed(0));
        EXPECT_TRUE((be.events.back().t_s - t_heal) >= 0.050 - 1e-6);
        EXPECT_TRUE(guard.up(0));
    }

    // 2. 达到阈值前触发自愈清槽后，下一轮 down() 不被永久锁死、立即恢复落指。
    {
        SimClock clk(7000.0);
        RecBackend be(clk);
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

        EXPECT_TRUE(guard.down(0, 900, 480));
        be.fail_up_always = true;
        for (int attempt = 1; attempt < petit::TouchGuard::kUpDesyncResetThreshold; ++attempt) {
            EXPECT_TRUE(!guard.up(0));
            EXPECT_TRUE(guard.is_pressed(0));
        }

        // 本次 down(0) 内部触发第 threshold 次 up 失败：自愈清槽且当次诚实返回 false 不在同一手势里强发 down
        EXPECT_TRUE(!guard.down(0, 900, 480));
        EXPECT_TRUE(!guard.is_pressed(0));
        EXPECT_TRUE(guard.desync_reset_count() == 1);

        // 下一轮新 down(0) 立即恢复成功落指
        EXPECT_TRUE(guard.down(0, 900, 480));
        EXPECT_TRUE(guard.is_pressed(0));
        EXPECT_TRUE(be.events.back().op == "down");

        be.fail_up_always = false;
        EXPECT_TRUE(guard.up(0));
    }

    // 3. 瞬态单次失败后第 2 次重试成功 / move 成功：正常清零 streak，不误增 desync_reset_count_。
    {
        SimClock clk(8000.0);
        RecBackend be(clk);
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

        EXPECT_TRUE(guard.down(0, 800, 400));
        be.fail_up_remaining = 1;
        EXPECT_TRUE(!guard.up(0));
        EXPECT_TRUE(guard.up_fail_streak(0) == 1);
        // 第 2 次重试成功：正常释放，非失同步自愈
        EXPECT_TRUE(guard.up(0));
        EXPECT_TRUE(!guard.is_pressed(0));
        EXPECT_TRUE(guard.up_fail_streak(0) == 0);
        EXPECT_TRUE(guard.desync_reset_count() == 0);

        // 单次失败后 move 成功证明触点仍存活，必须清零 streak
        EXPECT_TRUE(guard.down(0, 800, 400));
        be.fail_up_remaining = 1;
        EXPECT_TRUE(!guard.up(0));
        EXPECT_TRUE(guard.up_fail_streak(0) == 1);
        EXPECT_TRUE(guard.move(0, 810, 405));
        EXPECT_TRUE(guard.up_fail_streak(0) == 0);
        EXPECT_TRUE(guard.up(0));
        EXPECT_TRUE(guard.desync_reset_count() == 0);
    }

    // 4. emergency_stop() 与 reset() 正确清零计数器与状态。
    {
        SimClock clk(9000.0);
        RecBackend be(clk);
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku), &clk);

        EXPECT_TRUE(guard.down(0, 700, 350));
        be.fail_up_always = true;
        for (int attempt = 1; attempt < petit::TouchGuard::kUpDesyncResetThreshold; ++attempt) {
            EXPECT_TRUE(!guard.up(0));
            EXPECT_TRUE(guard.up_fail_streak(0) == attempt);
        }
        // emergency_stop 内部尝试 release_all 触发第 threshold 次失败自愈并清零 streak
        guard.emergency_stop();
        EXPECT_TRUE(guard.is_stopped());
        EXPECT_TRUE(guard.active_count() == 0);
        EXPECT_TRUE(guard.up_fail_streak(0) == 0);
        EXPECT_TRUE(guard.desync_reset_count() == 1);

        // reset() 清零 desync_reset_count_、streak、急停标志与节拍统计
        guard.reset();
        EXPECT_TRUE(!guard.is_stopped());
        EXPECT_TRUE(guard.active_count() == 0);
        EXPECT_TRUE(guard.up_fail_streak(0) == 0);
        EXPECT_TRUE(guard.desync_reset_count() == 0);
        EXPECT_TRUE(guard.pacing_stats().stream_gap_waits == 0);

        be.fail_up_always = false;
        EXPECT_TRUE(guard.down(0, 700, 350));
        EXPECT_TRUE(guard.up(0));
    }
}

} // namespace

int main() {
    test_bench21_zero_ms_stream_reset_and_zero_overhead_when_elapsed();
    test_concurrent_multitouch_zero_stream_gap();
    test_low_fps_adaptive_pacing_and_tap_profiles();
    test_scope_interrupt_during_pacing_and_accessibility_gap();
    test_contact_dwell_and_hold_tap();
    test_up_desync_self_heal_and_reset();
    if (g_failed != 0) {
        std::cerr << "test_touch_scheduler failed count=" << g_failed << "\n";
        return 1;
    }
    std::cout << "[PASS] test_touch_scheduler (all 6 suites)\n";
    return 0;
}
