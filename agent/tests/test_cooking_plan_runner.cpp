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

PETIT_TEST(InventoryScanTallyAndGapDiagnostics) {
    // PR #954 + #1225：多屏重叠去重、冲突检测与按行缺漏解释
    petit::InventoryScanTally tally{};
    petit::InventoryScanPageReading p1{};
    p1.page = 1;
    p1.slots = {{0, 0}, {0, 1}, {0, 2}};
    p1.cells = {
        {0, 1, std::string("苹果"), 12},
        {1, 2, std::nullopt, 5},
        {0, 0, std::string("牛奶"), 8},
    };
    const auto f1 = tally.add(p1);
    EXPECT_EQ(f1.size(), std::size_t{1});
    EXPECT_EQ(f1[0].kind, std::string("icon"));

    // 第 2 屏重叠读取 (0, 0) 但数量不同 → 冲突，不猜测
    petit::InventoryScanPageReading p2{};
    p2.page = 2;
    p2.slots = {{0, 0}, {1, 0}};
    p2.cells = {
        {0, 1, std::string("苹果"), 99},
        {0, 1, std::string("小麦"), 4},
    };
    const auto f2 = tally.add(p2);
    EXPECT_EQ(f2.size(), std::size_t{1});
    EXPECT_EQ(f2[0].kind, std::string("count"));
    EXPECT_FALSE(tally.stacks.at({0, 0}).is_read());

    // #1225 行级缺漏说明（与上游单测一致）
    const auto lines = petit::explain_inventory_scan_gaps(
        {{2, 1}, {2, 3}, {9, 0}},
        {{1, {0, 6}}, {2, {2, 8}}, {3, {10, 16}}});
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(lines[0], std::string("第 3 行第 2、4 格没有找到格子：第 1、2 屏认出的行范围包括这一行，可能是格子的外圈没认出来。"));
    EXPECT_EQ(lines[1], std::string("第 10 行第 1 格没有找到格子：没有哪一屏认出的行范围包括这一行，可能是翻页时行数算错了，也可能是某一屏首尾整行都没认出来。"));
}

PETIT_TEST(RecipeScanCompletenessAndIngredientBudget) {
    // PR #954：仅当完整扫描且收集数匹配时标记未解锁
    petit::RecipeTabReading complete_tab{};
    complete_tab.category = "simple";
    complete_tab.label = "简单";
    complete_tab.tiers = {{"番茄炒蛋", 4}, {"蛋包饭", 0}};
    complete_tab.mastered = 1;
    complete_tab.counts = std::make_pair(1, 3);
    complete_tab.ended = true;
    complete_tab.missed = 0;

    petit::RecipeTabReading incomplete_tab{};
    incomplete_tab.category = "signature";
    incomplete_tab.label = "招牌";
    incomplete_tab.tiers = {{"海鲜意面", 2}};
    incomplete_tab.ended = false;

    const auto changes = petit::compute_recipe_scan_changes(
        {complete_tab, incomplete_tab},
        {{"simple", {"番茄炒蛋", "蛋包饭", "隐藏料理"}}, {"signature", {"海鲜意面", "未读料理"}}});
    EXPECT_EQ(changes.unlocked.size(), std::size_t{3});
    EXPECT_EQ(changes.locked.size(), std::size_t{1});
    EXPECT_EQ(changes.locked[0], std::string("隐藏料理"));
    EXPECT_EQ(changes.notes.size(), std::size_t{1});

    // PR #955：按星级保留数量与预算计算
    petit::IngredientReserve res{};
    res.stars = std::vector<int>{1, 2};
    res.keep = {0, 4, 2, 0};
    const auto budget = petit::evaluate_ingredient_stock(
        {{1, 0, 10}, {2, 0, 5}, {3, 0, 20}},
        1, 3, res);
    EXPECT_TRUE(budget.problem.empty());
    EXPECT_EQ(budget.in_range, 15);
    EXPECT_EQ(budget.usable, 9); // 1★: 10-4=6, 2★: 5-2=3 => 9
    EXPECT_EQ(budget.pools.size(), std::size_t{2});

    // PR #955：12 份拆分为 5 + 5 + 2 与停止原因分类
    const auto batches = petit::split_portions_to_batches(12);
    EXPECT_EQ(batches.size(), std::size_t{3});
    EXPECT_EQ(batches[0], 5);
    EXPECT_EQ(batches[1], 5);
    EXPECT_EQ(batches[2], 2);
    EXPECT_TRUE(petit::classify_cook_stop_reason("portions_reached") == petit::CookPlanOutcome::Done);
    EXPECT_TRUE(petit::classify_cook_stop_reason("hq_warning_modal") == petit::CookPlanOutcome::Skipped);
    EXPECT_TRUE(petit::classify_cook_stop_reason("cook_start_unknown") == petit::CookPlanOutcome::Unknown);
    EXPECT_TRUE(petit::classify_cook_stop_reason("round_timeout") == petit::CookPlanOutcome::Failed);
    EXPECT_TRUE(petit::is_quality_cap_stop("gold_slot"));

    // 解析带 reserves（新旧双格式）与 unlock_first 的计划 JSON
    const std::string plan_json = R"({
        "max_stars": 2,
        "reserves": {
            "番茄": {"stars": [1], "keep": {"1": 4}},
            "牛奶": 5
        },
        "entries": [
            {"name": "番茄炒蛋", "portions": 12, "unlock_first": true}
        ]
    })";
    const auto p = petit::parse_cooking_plan_json(plan_json);
    EXPECT_TRUE(p.ok());
    EXPECT_EQ(p.value.max_stars, 2);
    EXPECT_EQ(p.value.reserves.size(), std::size_t{2});
    EXPECT_EQ(p.value.reserves.at("番茄").kept(1), 4);
    EXPECT_EQ(p.value.reserves.at("牛奶").total, 5);
    EXPECT_EQ(p.value.entries.size(), std::size_t{1});
    EXPECT_EQ(p.value.entries[0].target_count, 12);
    EXPECT_TRUE(p.value.entries[0].unlock_first);

    // 非法负保留数应 fail-closed
    const auto bad = petit::parse_cooking_plan_json(R"({"reserves": {"牛奶": -1}})");
    EXPECT_FALSE(bad.ok());
}

PETIT_TEST(JuicerMixedDrinkExcludesFishIngredients) {
    // PR #1277：榨汁机排除鱼类/水产，但保留贝类与其他厨具
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("any_fish", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("freshwater_fish", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("sea_fish", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("aquatic", "juicer"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("shellfish", "juicer"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("any_fish", "pot"));

    const auto juicer_tabs = petit::inventory_tabs_for_slot({"veg_dish", "meat_dish"}, "juicer");
    EXPECT_EQ(juicer_tabs.size(), std::size_t{6});
    EXPECT_TRUE(std::find(juicer_tabs.begin(), juicer_tabs.end(), 3) == juicer_tabs.end());

    const auto pot_tabs = petit::inventory_tabs_for_slot({"veg_dish", "meat_dish"}, "pot");
    EXPECT_EQ(pot_tabs.size(), std::size_t{7});
    EXPECT_TRUE(std::find(pot_tabs.begin(), pot_tabs.end(), 3) != pot_tabs.end());

    const auto juicer_fish_only = petit::inventory_tabs_for_slot({"any_fish"}, "juicer");
    EXPECT_TRUE(juicer_fish_only.empty());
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
