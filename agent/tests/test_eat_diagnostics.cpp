#include "test_framework.hpp"

#include "../src/tasks/explore/eat_diagnostics.hpp"

#include <limits>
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

PETIT_TEST(eat_diagnostics_failure_summary_formatting) {
    EatFailureDiagContext diag{};
    diag.trigger_source = "体力归零";
    diag.popup_cue = "好友完成星标";
    diag.slot_visible = false;
    diag.eat_clicks_sent = 2;
    diag.active_contacts = 1;
    diag.pre_wait_s = 3.5;
    diag.retry_count = 1;
    diag.max_retries = 2;
    const std::string s1 = format_eat_failure_summary(diag, "安全停止");
    EXPECT_TRUE(s1.find("疑似弹窗（好友完成星标）") != std::string::npos);
    EXPECT_TRUE(s1.find("触发源=体力归零") != std::string::npos);
    EXPECT_TRUE(s1.find("快捷栏不可见，食物和零值未知") != std::string::npos);
    EXPECT_TRUE(s1.find("已发进食键 2 次") != std::string::npos);
    EXPECT_TRUE(s1.find("活跃触点=1") != std::string::npos);
    EXPECT_TRUE(s1.find("前置等待 3.5s") != std::string::npos);
    EXPECT_TRUE(s1.find("已重试 1/2") != std::string::npos);
    EXPECT_TRUE(s1.find("动作=安全停止") != std::string::npos);

    EatFailureDiagContext diag2{};
    diag2.slot_visible = true;
    diag2.food_configured = true;
    diag2.hunger_zero = true;
    diag2.eat_clicks_sent = -3;
    diag2.active_contacts = -1;
    diag2.pre_wait_s = std::numeric_limits<double>::infinity();
    const std::string s2 = format_eat_failure_summary(diag2);
    EXPECT_TRUE(s2.find("无明显阻塞线索") != std::string::npos);
    EXPECT_TRUE(s2.find("快捷栏可见，食物已配置，识别到零值") != std::string::npos);
    EXPECT_TRUE(s2.find("已发进食键 0 次") != std::string::npos);
    EXPECT_TRUE(s2.find("活跃触点=0") != std::string::npos);
    EXPECT_TRUE(s2.find("前置等待") == std::string::npos);
}

int main() {
    for (const auto& tc : petit::test::registry()) {
        tc.fn();
    }
    return 0;
}
