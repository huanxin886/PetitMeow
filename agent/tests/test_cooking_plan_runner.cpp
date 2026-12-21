#include "petit/cooking_plan_runner.hpp"
#include "test_framework.hpp"

#include <algorithm>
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
    // PR #1277 / #1317：榨汁机排除鱼类、肉与非贝类海鲜，但保留贝类、蛋、奶与其他厨具
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("any_fish", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("freshwater_fish", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("sea_fish", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("aquatic", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("any_seafood", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("crab", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("shrimp", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("lobster", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("sea_urchin", "juicer"));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_appliance("meat", "juicer"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("shellfish", "juicer"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("egg", "juicer"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("milk", "juicer"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("any_fish", "pot"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("crab", "pot"));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_appliance("meat", "oven"));

    // 材料级判定：珠贝含 any_seafood + shellfish 放行；梭子蟹/海星/肉拦截
    EXPECT_TRUE(petit::is_material_allowed_for_appliance("coastal", {"any_seafood", "shellfish", "meat_dish"}, "juicer"));
    EXPECT_FALSE(petit::is_material_allowed_for_appliance("coastal", {"any_seafood", "crab", "meat_dish"}, "juicer"));
    EXPECT_FALSE(petit::is_material_allowed_for_appliance("coastal", {"any_seafood", "meat_dish"}, "juicer"));
    EXPECT_FALSE(petit::is_material_allowed_for_appliance("material", {"meat", "meat_dish"}, "juicer"));
    EXPECT_TRUE(petit::is_material_allowed_for_appliance("material", {"egg", "meat_dish"}, "juicer"));
    EXPECT_TRUE(petit::is_material_allowed_for_appliance("coastal", {"any_seafood", "crab", "meat_dish"}, "pot"));

    const auto juicer_tabs = petit::inventory_tabs_for_slot({"veg_dish", "meat_dish"}, "juicer");
    EXPECT_EQ(juicer_tabs.size(), std::size_t{6});
    EXPECT_TRUE(std::find(juicer_tabs.begin(), juicer_tabs.end(), 3) == juicer_tabs.end());

    const auto pot_tabs = petit::inventory_tabs_for_slot({"veg_dish", "meat_dish"}, "pot");
    EXPECT_EQ(pot_tabs.size(), std::size_t{7});
    EXPECT_TRUE(std::find(pot_tabs.begin(), pot_tabs.end(), 3) != pot_tabs.end());

    const auto juicer_fish_only = petit::inventory_tabs_for_slot({"any_fish"}, "juicer");
    EXPECT_TRUE(juicer_fish_only.empty());
    EXPECT_TRUE(petit::inventory_tabs_for_slot({"crab", "meat"}, "juicer").empty());
    EXPECT_EQ(petit::inventory_tabs_for_slot({"crab"}, "pot"), std::vector<int>({4}));
}

PETIT_TEST(FreeCookMixedDishesAndAutoExplore) {
    // PR #1264：自由烹饪专属什锦菜在图鉴已同步但未收集时跳过；未同步时放行
    petit::CookingPlanEntry free_dish{};
    free_dish.recipe_id = "梦幻什锦砂锅";
    free_dish.recipe_name = "梦幻什锦砂锅";
    free_dish.appliance = "pot";
    free_dish.category = "free";
    free_dish.target_count = 2;
    free_dish.ingredients = {{"any_fish", 1}, {"mushroom", 1}};

    const auto skipped = petit::evaluate_free_cook_entry(free_dish, false, true);
    EXPECT_FALSE(skipped.can_cook);
    EXPECT_TRUE(skipped.is_free_only);
    EXPECT_EQ(skipped.skip_reason, std::string("not_explored"));

    const auto synced_ok = petit::evaluate_free_cook_entry(free_dish, true, true);
    EXPECT_TRUE(synced_ok.can_cook);
    EXPECT_TRUE(synced_ok.is_free_only);
    EXPECT_TRUE(synced_ok.skip_reason.empty());

    const auto unsynced_ok = petit::evaluate_free_cook_entry(free_dish, false, false);
    EXPECT_TRUE(unsynced_ok.can_cook);
    EXPECT_TRUE(unsynced_ok.is_free_only);

    // PR #1264：未知结果终止计划，跳过类结果按 Skipped 分类
    EXPECT_TRUE(petit::classify_cook_stop_reason("cook_other_dish") == petit::CookPlanOutcome::Unknown);
    EXPECT_TRUE(petit::classify_cook_stop_reason("cook_unverified") == petit::CookPlanOutcome::Unknown);
    EXPECT_TRUE(petit::classify_cook_stop_reason("not_explored") == petit::CookPlanOutcome::Skipped);
    EXPECT_TRUE(petit::classify_cook_stop_reason("free_cook_skipped") == petit::CookPlanOutcome::Skipped);

    // PR #1233：批量自动探索候选校验（已学会 / 品质超上限 / 缺食材 / 可探索 + 榨汁机排鱼）
    petit::CookingInventorySnapshot inv{};
    inv.recognized = true;
    inv.ingredient_counts = {{"any_fish", 3}, {"mushroom", 2}};

    const auto learned = petit::evaluate_explore_candidate(free_dish, 3, 2, true, inv);
    EXPECT_FALSE(learned.explorable);
    EXPECT_EQ(learned.skip_reason, std::string("already_learned"));

    const auto over_cap = petit::evaluate_explore_candidate(free_dish, 1, 2, false, inv);
    EXPECT_FALSE(over_cap.explorable);
    EXPECT_EQ(over_cap.skip_reason, std::string("quality_above_cap"));

    const auto ok_explore = petit::evaluate_explore_candidate(free_dish, 3, 2, false, inv);
    EXPECT_TRUE(ok_explore.explorable);
    EXPECT_TRUE(ok_explore.free_only);
    EXPECT_TRUE(ok_explore.skip_reason.empty());

    petit::CookingPlanEntry juicer_free = free_dish;
    juicer_free.recipe_id = "梦幻什锦饮";
    juicer_free.appliance = "juicer";
    const auto juicer_no_fish = petit::evaluate_explore_candidate(juicer_free, 3, 2, false, inv);
    EXPECT_FALSE(juicer_no_fish.explorable);
    EXPECT_EQ(juicer_no_fish.skip_reason, std::string("insufficient_ingredients"));

    // 解析 explore 根字段与 category="free" 条目
    const std::string explore_json = R"({
        "explore": true,
        "max_stars": 2,
        "entries": [
            {"name": "梦幻什锦砂锅", "appliance": "pot", "category": "free", "portions": 1}
        ]
    })";
    const auto parsed = petit::parse_cooking_plan_json(explore_json);
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.explore_mode);
    EXPECT_EQ(parsed.value.entries.size(), std::size_t{1});
    EXPECT_EQ(parsed.value.entries[0].category, std::string("free"));
    EXPECT_EQ(parsed.value.entries[0].appliance, std::string("pot"));
}

PETIT_TEST(FreeCookUnlockDeductsInventory) {
    // PR #1303：自由烹饪解锁后扣减库存（含重复食材聚合、未确认解锁但已开锅扣减、未开锅跳过不扣减）
    petit::CookingInventorySnapshot unlock_inv{};
    unlock_inv.ingredient_counts = {{"番茄", 3}, {"鸡蛋", 1}};

    petit::FreeCookUnlockOutcome unlocked{};
    unlocked.status = "unlocked";
    unlocked.used = {
        {"番茄", 0, 1, 1},
        {"番茄", 1, 2, 1},
        {"鸡蛋", 0, 1, 1},
    };
    std::string summary;
    const auto deducted = petit::consume_unlock_ingredients(unlock_inv, unlocked, &summary);
    EXPECT_EQ(deducted.at("番茄"), 2);
    EXPECT_EQ(deducted.at("鸡蛋"), 1);
    EXPECT_EQ(unlock_inv.ingredient_counts.at("番茄"), 1);
    EXPECT_EQ(unlock_inv.ingredient_counts.at("鸡蛋"), 0);
    EXPECT_TRUE(summary.find("番茄 2 个") != std::string::npos);
    EXPECT_TRUE(summary.find("鸡蛋 1 个") != std::string::npos);

    // 已开锅但未确认解锁（status=skipped, used 非空）仍须扣减，且不出现负库存
    petit::FreeCookUnlockOutcome unconfirmed{};
    unconfirmed.status = "skipped";
    unconfirmed.used = {{"番茄", 0, 1, 2}};
    const auto d2 = petit::consume_unlock_ingredients(unlock_inv, unconfirmed, &summary);
    EXPECT_EQ(d2.at("番茄"), 2);
    EXPECT_EQ(unlock_inv.ingredient_counts.at("番茄"), 0);

    // 未开锅即跳过（used 为空）不扣减库存
    petit::CookingInventorySnapshot untouched{};
    untouched.ingredient_counts = {{"苹果", 4}};
    petit::FreeCookUnlockOutcome skipped_no_cook{};
    skipped_no_cook.status = "skipped";
    const auto d3 = petit::consume_unlock_ingredients(untouched, skipped_no_cook, &summary);
    EXPECT_TRUE(d3.empty());
    EXPECT_TRUE(summary.empty());
    EXPECT_EQ(untouched.ingredient_counts.at("苹果"), 4);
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
