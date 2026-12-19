#include "test_framework.hpp"

#include "../src/tasks/explore/stamina_toast_latch.hpp"

using namespace petit;
using namespace petit::detail;

namespace {

int simulate_toast_window(double toast_duration_s, double cooldown_s) {
    StaminaToastEatLatch latch{};
    int eats = 0;
    double cooldown_until = -1e9;
    // 以 0.1s 步长模拟 12s 窗口：0.0s~toast_duration_s 吐司持续存在；进食后 1.0s 内 HUD 隐藏。
    double hud_hidden_until = -1e9;
    for (int step = 0; step <= 120; ++step) {
        const double t = step * 0.1;
        const bool hud_clear = (t >= hud_hidden_until);
        const bool slot_visible = hud_clear;
        const bool toast_visible = hud_clear && (t <= toast_duration_s + 1e-6);
        latch.observe(hud_clear, slot_visible, /*hunger_zero=*/false, toast_visible);
        if (t >= cooldown_until && hud_clear && slot_visible &&
            latch.should_trigger(/*hunger_zero=*/false, toast_visible)) {
            ++eats;
            AutoEatResult er{};
            er.outcome = EatOutcome::AteRestored;
            er.attempts = 1;
            latch.on_eat_result(/*triggered_by_toast=*/true, er, /*bag_openings=*/0);
            hud_hidden_until = t + 1.0;
            cooldown_until = t + cooldown_s;
        }
    }
    return eats;
}

} // namespace

PETIT_TEST(stamina_toast_latch_3_2s_and_7_0s_eat_once) {
    // 3.2s 短吐司与 7.0s 长吐司（超过 4.2s 冷却）均只触发一次吃食。
    EXPECT_EQ(simulate_toast_window(3.2, 4.2), 1);
    EXPECT_EQ(simulate_toast_window(7.0, 4.2), 1);
}

PETIT_TEST(stamina_toast_latch_hidden_hud_never_unlocks) {
    StaminaToastEatLatch latch{};
    AutoEatResult ok{};
    ok.outcome = EatOutcome::AteRestored;
    latch.on_eat_result(true, ok, 0);
    EXPECT_TRUE(latch.consumed());

    // 进食动画隐藏 HUD 或隐藏食物槽时，即使吐司检测为 false 也不得解锁。
    latch.observe(/*hud_clear=*/false, /*food_slot_visible=*/true, false, false);
    EXPECT_TRUE(latch.consumed());
    latch.observe(/*hud_clear=*/true, /*food_slot_visible=*/false, false, false);
    EXPECT_TRUE(latch.consumed());

    // 仅在清晰空闲 HUD 且无饥饿/无吐司时解锁。
    latch.observe(/*hud_clear=*/true, /*food_slot_visible=*/true, false, false);
    EXPECT_FALSE(latch.consumed());
}

PETIT_TEST(stamina_toast_latch_preserves_zero_hunger_and_rejection_retry) {
    StaminaToastEatLatch latch{};
    AutoEatResult ok{};
    ok.outcome = EatOutcome::AteRestored;
    latch.on_eat_result(true, ok, 0);
    EXPECT_TRUE(latch.consumed());

    // 吐司锁存期间：纯吐司被拦截，饥饿归零仍允许直通吃食。
    EXPECT_FALSE(latch.should_trigger(/*hunger_zero=*/false, /*low_stamina_toast=*/true));
    EXPECT_TRUE(latch.should_trigger(/*hunger_zero=*/true, /*low_stamina_toast=*/true));

    // 首次便携餐食包误开重置锁存，允许短冷却后重试。
    AutoEatResult bag{};
    bag.outcome = EatOutcome::CircuitBroken;
    bag.food_bag_misopened = true;
    latch.on_eat_result(true, bag, /*bag_openings=*/1);
    EXPECT_FALSE(latch.consumed());

    // 显式拒食/无提升不消耗锁存，保留快速重试。
    AutoEatResult rejected{};
    rejected.outcome = EatOutcome::CircuitBroken;
    rejected.attempts = 1;
    latch.on_eat_result(true, rejected, 0);
    EXPECT_FALSE(latch.consumed());

    // 过饱弹窗关闭视为本次吐司已处理，锁存避免反复触发。
    AutoEatResult overeat{};
    overeat.outcome = EatOutcome::OvereatDismissed;
    overeat.attempts = 1;
    latch.on_eat_result(true, overeat, 0);
    EXPECT_TRUE(latch.consumed());

    // 食物槽未配置食物时同样锁存本次吐司，避免在 3.2s~7.0s 窗口内逐拍打断巡逻。
    latch.observe(true, true, false, false);
    EXPECT_FALSE(latch.consumed());
    AutoEatResult no_food{};
    no_food.outcome = EatOutcome::NoFoodConfigured;
    latch.on_eat_result(true, no_food, 0);
    EXPECT_TRUE(latch.consumed());
}

int main() {
    for (const auto& tc : petit::test::registry()) {
        tc.fn();
    }
    return 0;
}
