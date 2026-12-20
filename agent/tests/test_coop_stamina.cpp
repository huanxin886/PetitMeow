#include "petit/food_vision.hpp"
#include "test_framework.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace {

PETIT_TEST(CoopStaminaDepletedKeywordsMatchAndDoNotTriggerEat) {
    EXPECT_TRUE(petit::is_coop_stamina_depleted_texts({"联机生机值已耗尽，无法继续采集"}));
    EXPECT_TRUE(petit::is_coop_stamina_depleted_texts({"今日联机生机值已达上限"}));
    EXPECT_TRUE(petit::is_coop_stamina_depleted_texts({"生机值已耗尽"}));
    EXPECT_FALSE(petit::is_coop_stamina_depleted_texts({"体力不足，请食用食物"}));
    // 联机生机耗尽不应误触发常规进食恢复关键词
    EXPECT_FALSE(petit::is_no_stamina_texts({"联机生机值已耗尽"}));
}

PETIT_TEST(RejectCastObsoleteWordsRemoved) {
    // 保留有效抛竿拒绝提示
    EXPECT_TRUE(petit::is_reject_cast_texts({"请离水面近一点"}));
    EXPECT_TRUE(petit::is_reject_cast_texts({"当前位置无法钓鱼"}));
    // 已清理的过宽/过时词不再误报
    EXPECT_FALSE(petit::is_reject_cast_texts({"距离目标太远"}));
    EXPECT_FALSE(petit::is_reject_cast_texts({"不可钓鱼"}));
    EXPECT_FALSE(petit::is_reject_cast_texts({"不能钓鱼"}));
}

} // namespace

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
    std::cout << "test_coop_stamina: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
