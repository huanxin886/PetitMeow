#include "test_framework.hpp"

#include "../src/tasks/explore/eat_diagnostics.hpp"

#include <string>

using namespace petit;
using namespace petit::detail;

PETIT_TEST(eat_diagnostics_code_roundtrip) {
    const EatStopReason all[] = {
        EatStopReason::Disabled,
        EatStopReason::FoodNotConfigured,
        EatStopReason::FoodExhausted,
        EatStopReason::PreWaitTimeout,
        EatStopReason::Unconfirmed,
        EatStopReason::ClickFailed,
        EatStopReason::StateBlocked,
        EatStopReason::BagMisopened,
        EatStopReason::BagCloseUnconfirmed,
        EatStopReason::BagCircuitBroken,
        EatStopReason::MaxAttemptsReached,
    };
    for (EatStopReason r : all) {
        const std::string code = eat_stop_reason_code(r);
        const std::string cn = eat_stop_reason_cn(r);
        EXPECT_TRUE(!code.empty());
        EXPECT_TRUE(code.rfind("eat_", 0) == 0);
        EXPECT_TRUE(!cn.empty());
        EXPECT_TRUE(parse_eat_stop_reason(code) == r);
    }
    EXPECT_TRUE(std::string(eat_stop_reason_code(EatStopReason::None)).empty());
    EXPECT_TRUE(parse_eat_stop_reason("unknown_reason") == EatStopReason::None);
}

PETIT_TEST(eat_diagnostics_classify_branches) {
    AutoEatResult res{};
    EXPECT_TRUE(classify_eat_stop_reason(res, false, false) == EatStopReason::Disabled);
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true, true) == EatStopReason::MaxAttemptsReached);
    EXPECT_TRUE(classify_eat_stop_reason(res, true, true) == EatStopReason::PreWaitTimeout);

    res.outcome = EatOutcome::NoFoodConfigured;
    res.attempts = 0;
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::FoodNotConfigured);

    res.attempts = 1;
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::FoodExhausted);

    res.outcome = EatOutcome::CircuitBroken;
    res.food_bag_circuit_broken = true;
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::BagCircuitBroken);

    res.food_bag_circuit_broken = false;
    res.stop_reason_code = "eat_click_failed";
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::ClickFailed);

    EXPECT_EQ(std::string(resolve_fishing_interrupt_reason(
                  FishingStopReason::OutOfStaminaNoFood, EatStopReason::FoodNotConfigured)),
              std::string("eat_food_not_configured"));
    EXPECT_EQ(std::string(resolve_fishing_interrupt_reason(
                  FishingStopReason::NetworkFatal, EatStopReason::None)),
              std::string("network_fatal"));
}

int main() {
    for (const auto& tc : petit::test::registry()) {
        tc.fn();
    }
    return 0;
}
