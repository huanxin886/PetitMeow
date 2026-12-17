#include "petit/cooking_plan_runner.hpp"
#include "test_framework.hpp"

#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

PETIT_TEST(ParseCookingPlanAndInventory) {
    const std::string json = R"({
        "fallback_to_selected": true,
        "explore_unmastered": true,
        "entries": [
            {
                "recipe_id": "tomato_egg",
                "recipe_name": "番茄炒蛋",
                "target_count": 5,
                "mastered": true,
                "ingredients": [
                    {"name": "番茄", "count": 2},
                    {"name": "鸡蛋", "count": 1}
                ]
            },
            {
                "recipe_id": "milk_tea",
                "recipe_name": "奶茶",
                "target_count": 3,
                "mastered": false,
                "ingredients": [
                    {"name": "牛奶", "count": 1}
                ]
            }
        ]
    })";

    const auto parsed = petit::parse_cooking_plan_json(json);
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.fallback_to_selected);
    EXPECT_TRUE(parsed.value.explore_unmastered);
    EXPECT_EQ(parsed.value.entries.size(), std::size_t{2});

    const auto inv_map = petit::parse_inventory_counts_from_texts({
        "番茄 x6",
        "鸡蛋×10",
        "牛奶 2/99",
    });
    EXPECT_EQ(inv_map.at("番茄"), 6);
    EXPECT_EQ(inv_map.at("鸡蛋"), 10);
    EXPECT_EQ(inv_map.at("牛奶"), 2);

    petit::CookingInventorySnapshot snap{};
    snap.ingredient_counts = inv_map;
    snap.recognized = true;
    petit::parse_proficiency_from_texts({"奶茶 未熟练", "番茄炒蛋 已熟练"},
                                        snap.proficiency_levels,
                                        snap.unmastered_recipes);
    EXPECT_EQ(snap.unmastered_recipes.size(), std::size_t{1});
    EXPECT_EQ(snap.unmastered_recipes[0], std::string("奶茶"));

    // explore_unmastered=true 时优先选未熟练的奶茶，批次受牛奶库存 2 限制
    std::map<std::string, int> cooked;
    const auto c1 = petit::select_next_planned_recipe(parsed.value, snap, cooked);
    EXPECT_TRUE(c1.has_value());
    EXPECT_EQ(c1->recipe_id, std::string("milk_tea"));
    EXPECT_EQ(c1->batch_count, 2);
    EXPECT_TRUE(c1->is_unmastered_explore);

    // 完成奶茶后，选番茄炒蛋，批次受番茄 6/2=3 限制
    cooked["milk_tea"] = 3;
    const auto c2 = petit::select_next_planned_recipe(parsed.value, snap, cooked);
    EXPECT_TRUE(c2.has_value());
    EXPECT_EQ(c2->recipe_id, std::string("tomato_egg"));
    EXPECT_EQ(c2->batch_count, 3);
    EXPECT_FALSE(c2->is_unmastered_explore);
}

PETIT_TEST(Non16By9VerticalScaleCookingVisionDoesNotCrash) {
    // 验证 16:10 (1152x720, vertical_scale=0.90) 下 MobileCookingVision 各项检测安全无越界
    petit::CoordMapper mapper_16_10(1152, 720);
    EXPECT_TRUE(mapper_16_10.vertical_scale() < 0.95);
    petit::Image blank(1152, 720, 3, 20);
    petit::MobileCookingVision vision{};
    EXPECT_FALSE(vision.detect_cook_button(blank.view(), mapper_16_10).has_value());
    EXPECT_FALSE(vision.detect_explore_button(blank.view(), mapper_16_10).has_value());
    EXPECT_FALSE(vision.detect_high_quality_warning(blank.view(), mapper_16_10, true).has_value());
    const auto rep = petit::MobileCookingVision::inspect_slots(blank.view(), mapper_16_10);
    EXPECT_FALSE(rep.allowed);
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
    std::cout << "test_cooking_plan_runner: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
