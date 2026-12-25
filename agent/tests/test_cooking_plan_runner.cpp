#include "petit/cooking_plan_runner.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

std::filesystem::path locate_resource_dir() {
    if (const char* env = std::getenv("PETIT_REPO_RESOURCE_DIR"); env != nullptr && env[0] != '\0') {
        const std::filesystem::path p(env);
        if (std::filesystem::is_directory(p)) return p;
    }
    for (const char* rel : {"resource/resource", "../resource/resource", "../../resource/resource"}) {
        const std::filesystem::path p(rel);
        if (std::filesystem::is_directory(p)) return p;
    }
    return std::filesystem::path("resource/resource");
}

void blit_bgr_image(petit::Image& dst, const petit::Image& src, int dst_x, int dst_y) {
    for (int y = 0; y < src.height(); ++y) {
        const int dy = dst_y + y;
        if (dy < 0 || dy >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            const int dx = dst_x + x;
            if (dx < 0 || dx >= dst.width()) continue;
            const std::uint8_t* sp = src.ptr(x, y);
            if (src.channels() == 4) {
                if (sp[3] == 0) continue;
                dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
            } else if (src.channels() >= 3) {
                dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
            } else if (src.channels() == 1) {
                dst.set_bgr(dx, dy, sp[0], sp[0], sp[0]);
            }
        }
    }
}

void draw_white_cook_slot(petit::Image& img, double cx, double cy) {
    const int rad = 44;
    const int icx = static_cast<int>(std::lround(cx));
    const int icy = static_cast<int>(std::lround(cy));
    for (int dy = -rad; dy <= rad; ++dy) {
        const int y = icy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -rad; dx <= rad; ++dx) {
            const int x = icx + dx;
            if (x < 0 || x >= img.width()) continue;
            const double dist = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            if (dist >= 37.0 && dist <= 42.0) {
                img.set_bgr(x, y, 245, 248, 250);
            } else if (dist < 37.0) {
                img.set_bgr(x, y, 210, 224, 228);
            }
        }
    }
}

struct PlanFakeClock final : petit::IClock {
    double now = 0.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override {
        if (s > 0.0) now += s;
    }
};

struct PlanFakeTouch final : petit::ITouchBackend {
    std::vector<petit::Point> clicks;
    int start_btn_clicks = 0;
    petit::Rect start_btn_box{};
    std::function<void()> on_start_click;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (start_btn_box.w > 0 &&
            x >= start_btn_box.x && x <= start_btn_box.x + start_btn_box.w &&
            y >= start_btn_box.y && y <= start_btn_box.y + start_btn_box.h) {
            ++start_btn_clicks;
            if (on_start_click) on_start_click();
        }
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

struct PlanFakeScreen final : petit::IFrameSource {
    petit::Image menu_frame;
    petit::Image cooking_frame;
    int cooking_frames_left = 0;
    petit::Result<petit::Image> capture() override {
        if (cooking_frames_left > 0) {
            --cooking_frames_left;
            return petit::Result<petit::Image>::success(cooking_frame.clone());
        }
        return petit::Result<petit::Image>::success(menu_frame.clone());
    }
};

struct PlanFakeOcr final : petit::IOcrProvider {
    std::vector<petit::OcrHit> list_boxes;
    std::vector<petit::OcrHit> stock_boxes;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        if (roi.x > 600) return stock_boxes;
        return list_boxes;
    }
};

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

PETIT_TEST(P101_KotlinCppJsonContractAndLegacyCompat) {
    // 1. 标准 Kotlin 序列化 JSON（含蛇形/驼峰别名、reserves all_fish、ingredient_groups、crab_guard、unlimited=-1）
    const std::string kotlin_json = R"({
        "version": 1,
        "max_stars": 3,
        "crab_guard_enabled": true,
        "reserves": {
            "all_fish": {"keep": {"1": 0, "2": 2, "3": -1}},
            "41002": {"keep": {"1": 3, "2": 1, "3": 0}}
        },
        "ingredient_groups": [
            {"id": "u-cheapfish", "name": "便宜鱼", "items": [{"id": "41002", "max_stars": 2}, {"id": "41003"}]}
        ],
        "entries": [
            {
                "recipe_id": "和煦花果茶",
                "recipe_name": "和煦花果茶",
                "appliance": "pot",
                "target_count": 3,
                "rounds": 3,
                "slot_materials": [["group:u-cheapfish"], ["30161"]],
                "follow_previous": [1]
            },
            {
                "recipeId": "麦烘蛋糕",
                "appliance": "oven",
                "portions": -1
            }
        ]
    })";
    const auto parsed = petit::parse_cooking_plan(kotlin_json);
    EXPECT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value.entries.size(), std::size_t{2});
    EXPECT_EQ(parsed.value.entries[0].recipe_id, std::string("和煦花果茶"));
    EXPECT_EQ(parsed.value.entries[0].target_count, 3);
    EXPECT_EQ(parsed.value.entries[0].slot_materials.size(), std::size_t{2});
    EXPECT_EQ(parsed.value.entries[0].follow_previous, std::vector<int>({1}));
    EXPECT_TRUE(parsed.value.entries[1].unlimited);
    EXPECT_EQ(parsed.value.entries[1].recipe_name, std::string("麦烘蛋糕"));
    EXPECT_TRUE(parsed.value.crab_guard_enabled);
    EXPECT_TRUE(parsed.value.reserves.at("all_fish").is_keep_all(3));
    EXPECT_EQ(parsed.value.reserves.at("all_fish").kept(2), 2);
    EXPECT_EQ(parsed.value.ingredient_groups.size(), std::size_t{1});

    // 2. 向后兼容旧 `pot:id:rounds` 紧凑串
    const auto legacy = petit::parse_cooking_plan("pot:和煦花果茶:3,oven:麦烘蛋糕:2");
    EXPECT_TRUE(legacy.ok());
    EXPECT_EQ(legacy.value.entries.size(), std::size_t{2});
    EXPECT_EQ(legacy.value.entries[0].appliance, std::string("pot"));
    EXPECT_EQ(legacy.value.entries[0].recipe_name, std::string("和煦花果茶"));
    EXPECT_EQ(legacy.value.entries[0].target_count, 3);
    EXPECT_EQ(legacy.value.entries[1].appliance, std::string("oven"));
    EXPECT_EQ(legacy.value.entries[1].target_count, 2);

    // 3. 畸形 JSON 必须 fail-closed，绝不降级成紧凑串
    const auto malformed = petit::parse_cooking_plan("{broken json");
    EXPECT_FALSE(malformed.ok());
}

PETIT_TEST(P101_ActionRoutingAndZeroOutputAndMaxRoundsStop) {
    // 1. 路由验证：非空 cooking_plan 必须路由到 run_cooking_plan；空 cooking_plan 直调 run_auto_cook_task
    PlanFakeClock clock;
    PlanFakeTouch touch_backend;
    petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    PlanFakeScreen screen;
    screen.menu_frame = petit::Image(1280, 720, petit::PixelFormat::BGR24, 25);
    screen.cooking_frame = petit::Image(1280, 720, petit::PixelFormat::BGR24, 25);
    PlanFakeOcr ocr;
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &screen;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;

    // 1a. 非空合法计划 + plan_fallback_to_selected=false，但菜谱不在列表中 -> 命中 run_cooking_plan 返回 recipe_not_found
    const std::string route_param = R"({
        "cooking_plan": "{\"version\":1,\"entries\":[{\"recipe_id\":\"番茄炒蛋\",\"recipe_name\":\"番茄炒蛋\",\"appliance\":\"pot\",\"target_count\":2}]}",
        "plan_fallback_to_selected": false
    })";
    const auto routed = petit::run_auto_cooking_action(ctx, route_param);
    EXPECT_TRUE(routed.used_plan_runner);
    EXPECT_FALSE(routed.ok);
    EXPECT_EQ(routed.stop_reason, std::string("recipe_not_found"));

    // 1b. 非法 JSON 计划 -> fail-closed
    const auto bad_route = petit::run_auto_cooking_action(ctx, R"({"cooking_plan": "{invalid"})");
    EXPECT_TRUE(bad_route.used_plan_runner);
    EXPECT_FALSE(bad_route.ok);
    EXPECT_EQ(bad_route.stop_reason, std::string("invalid_cooking_plan"));

    // 1c. 空 cooking_plan -> 直调 run_auto_cook_task（未注入模板时返回 missing_templates）
    const auto empty_route = petit::run_auto_cooking_action(ctx, R"({"cooking_plan": ""})");
    EXPECT_FALSE(empty_route.used_plan_runner);
    EXPECT_FALSE(empty_route.ok);
    EXPECT_EQ(empty_route.stop_reason, std::string("missing_templates"));

    // 2. 0 产出绝不递增 cooked_counts，并记失败中止
    ocr.list_boxes = {petit::OcrHit{"番茄炒蛋", petit::Rect{100, 180, 120, 30}, 0.98}};
    petit::CookingPlanSpec zero_spec{};
    zero_spec.fallback_to_selected = false;
    zero_spec.entries.push_back(petit::CookingPlanEntry{
        "tomato_egg", "番茄炒蛋", "pot", "simple", 3, false, true, false, {{"番茄", 2}}, {}, {}
    });
    petit::AutoCookTaskConfig zero_cfg{};
    zero_cfg.settle_s = 0.0;
    zero_cfg.double_check_s = 0.0;
    zero_cfg.poll_s = 0.01;
    // 无模板的 vision 会令 run_auto_cook_task 返回 0 产出 (missing_templates)
    petit::MobileCookingVision empty_vision{};
    const auto zero_res = petit::run_cooking_plan(ctx, zero_spec, zero_cfg, &empty_vision);
    EXPECT_FALSE(zero_res.ok);
    EXPECT_EQ(zero_res.recipes_attempted, 1);
    EXPECT_EQ(zero_res.dishes_completed, 0);
    EXPECT_TRUE(zero_res.cooked_counts.empty());
    EXPECT_TRUE(zero_res.consumed_ingredients.empty());
    EXPECT_EQ(zero_res.stop_reason, std::string("missing_templates"));

    // 3. 完整端到端 max_rounds 停机 + 清空 base_cfg.recipe + 覆盖 use_custom_rounds 校验
    petit::ResourceResolver resolver(locate_resource_dir(), {});
    petit::MobileCookingVision real_vision{};
    const auto loaded = real_vision.load_from_resolver(resolver);
    EXPECT_TRUE(loaded.ok());
    EXPECT_TRUE(real_vision.auto_cook_ready());

    const auto start_path = resolver.resolve_image("exploration/cook_start_btn.png");
    EXPECT_TRUE(start_path.has_value());
    const auto start_img = petit::load_png_file(*start_path);
    EXPECT_TRUE(start_img.ok());

    petit::Image menu(1280, 720, petit::PixelFormat::BGR24, 28);
    const int btn_x = 1052;
    const int btn_y = 632;
    blit_bgr_image(menu, start_img.value, btn_x, btn_y);
    draw_white_cook_slot(menu, 1194.5, 316.5);
    draw_white_cook_slot(menu, 1194.5, 423.5);

    screen.menu_frame = menu;
    screen.cooking_frame = petit::Image(1280, 720, petit::PixelFormat::BGR24, 18); // 离开烹饪主界面模拟烹饪动画
    touch_backend.clicks.clear();
    touch_backend.start_btn_clicks = 0;
    touch_backend.start_btn_box = petit::Rect{btn_x, btn_y, start_img.value.width(), start_img.value.height()};
    touch_backend.on_start_click = [&]() { screen.cooking_frames_left = 2; };

    petit::AutoCookTaskConfig base_cfg{};
    base_cfg.auto_max_batch = false;
    base_cfg.use_custom_rounds = true;  // 故意开启，验证 step_cfg.use_custom_rounds=false 覆盖
    base_cfg.custom_rounds = 50;
    base_cfg.max_rounds = 99;
    base_cfg.recipe = "绝不应该被重选的旧菜"; // 故意设置，验证 step_cfg.recipe.clear()
    base_cfg.settle_s = 0.0;
    base_cfg.double_check_s = 0.0;
    base_cfg.poll_s = 0.01;
    base_cfg.stage2_poll_s = 0.01;
    base_cfg.start_wait_s = 0.5;
    base_cfg.post_click_timeout_s = 2.0;
    base_cfg.round_clear_timeout_s = 5.0;

    petit::CookingPlanSpec two_round_spec{};
    two_round_spec.fallback_to_selected = false;
    two_round_spec.entries.push_back(petit::CookingPlanEntry{
        "tomato_egg", "番茄炒蛋", "pot", "simple", 2, false, true, false, {{"番茄", 2}}, {}, {}
    });

    const auto plan_res = petit::run_cooking_plan(ctx, two_round_spec, base_cfg, &real_vision);
    EXPECT_TRUE(plan_res.ok);
    EXPECT_EQ(plan_res.stop_reason, std::string("plan_completed"));
    EXPECT_EQ(plan_res.recipes_attempted, 1);
    EXPECT_EQ(plan_res.dishes_completed, 2);
    EXPECT_EQ(touch_backend.start_btn_clicks, 2);
    EXPECT_EQ(plan_res.cooked_counts.at("tomato_egg"), 2);
    EXPECT_EQ(plan_res.consumed_ingredients.at("番茄"), 4);
}

PETIT_TEST(Wave4B_FishReservesGroupsCrabGuardAndStarredWriteback) {
    // 1. #1494 多鱼分星级保留策略（all_fish 3★=-1 全部保留，2★留 3；单鱼 1★留 2，2★留 1 -> 合并后 1★留 2、2★留 3、3★禁用）
    petit::IngredientReserve own{};
    own.keep = {0, 2, 1, 0};
    petit::IngredientReserve all_fish{};
    all_fish.keep = {0, 0, 3, petit::kCookKeepAll};

    const auto fish_merged = petit::merge_fish_reserve(own, all_fish, true);
    EXPECT_TRUE(fish_merged.is_keep_all(3));
    EXPECT_FALSE(fish_merged.allows(3, 3));
    EXPECT_EQ(fish_merged.kept(2), 3);
    EXPECT_EQ(fish_merged.kept(1), 2);

    const auto non_fish_merged = petit::merge_fish_reserve(own, all_fish, false);
    EXPECT_FALSE(non_fish_merged.is_keep_all(3));
    EXPECT_EQ(non_fish_merged.kept(2), 1);

    const auto budget = petit::evaluate_ingredient_stock(
        {{1, 0, 5}, {2, 0, 4}, {3, 0, 20}}, 1, 3, fish_merged);
    EXPECT_TRUE(budget.problem.empty());
    EXPECT_EQ(budget.usable, 4); // 1★: 5-2=3, 2★: 4-3=1, 3★: excluded => 4

    // 2. #1446 食材分组展开与去重（保留紧束 max_stars）
    std::map<std::string, petit::IngredientGroupDef> custom_groups;
    custom_groups["u-fish"] = {"u-fish", "便宜鱼", {{"41002", 2}, {"41003", std::nullopt}}};
    std::map<std::string, std::vector<std::string>> presets;
    presets["freshwater_fish"] = {"41002", "41004"};
    const auto expanded = petit::expand_slot_materials(
        {"group:u-fish", "group:freshwater_fish", "41005"}, custom_groups, presets);
    EXPECT_EQ(expanded.size(), std::size_t{4});
    EXPECT_EQ(expanded[0].material_id, std::string("41002"));
    EXPECT_TRUE(expanded[0].max_stars.has_value() && *expanded[0].max_stars == 2);
    EXPECT_EQ(expanded[2].material_id, std::string("41004"));
    EXPECT_EQ(expanded[3].material_id, std::string("41005"));

    // 3. #1601 螃蟹防误烧护栏与库存扫描抗遮挡
    EXPECT_TRUE(petit::is_crab_material_token("crab"));
    EXPECT_TRUE(petit::is_crab_material_token("梭子蟹"));
    EXPECT_TRUE(petit::is_crab_material_token("43065"));
    EXPECT_FALSE(petit::is_crab_material_token("草鱼"));
    // 泛用槽位开启护栏 -> 拦截螃蟹；显式蟹槽 -> 放行；榨汁机 -> 永禁
    EXPECT_FALSE(petit::is_ingredient_allowed_for_slot("梭子蟹", "pot", true, false, true));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_slot("梭子蟹", "pot", true, true, true));
    EXPECT_TRUE(petit::is_ingredient_allowed_for_slot("梭子蟹", "pot", true, false, false));
    EXPECT_FALSE(petit::is_ingredient_allowed_for_slot("梭子蟹", "juicer", true, true, false));
    EXPECT_TRUE(petit::is_crab_occluded_disc_present({0.78, 0.05}));
    EXPECT_FALSE(petit::is_crab_occluded_disc_present({0.55, 0.05}));
    EXPECT_TRUE(petit::classify_quantity_digit_ink(3, 90, 60) == petit::QuantityDigitCheck::NoDigit);
    EXPECT_TRUE(petit::classify_quantity_digit_ink(3, 30, 20) == petit::QuantityDigitCheck::Uncertain);
    EXPECT_TRUE(petit::classify_quantity_digit_ink(6, 10, 10) == petit::QuantityDigitCheck::HasDigit);
    EXPECT_TRUE(petit::can_tolerate_single_scan_conflict(true, 1, 6));
    EXPECT_FALSE(petit::can_tolerate_single_scan_conflict(true, 2, 6));

    // 4. #1492 / #1516 增量星级盘点与烹后库存扣减写回
    petit::StarredInventoryRecord rec{};
    rec.partial_coverage = true;
    std::string err;
    EXPECT_TRUE(petit::merge_inventory_levels(rec, {{"41002", {{1, 5}, {2, 0}}}}, &err));
    EXPECT_TRUE(petit::is_inventory_level_verified(rec, "41002", 1));
    EXPECT_TRUE(petit::is_inventory_level_verified(rec, "41002", 2));
    EXPECT_FALSE(petit::is_inventory_level_verified(rec, "41002", 3)); // 3★ 未盘点 != 确认 0
    const auto deducted = petit::consume_starred_inventory(rec, {{"41002", {{1, 2}, {3, 4}}}});
    EXPECT_EQ(deducted.at("41002"), 2); // 仅扣减已核实的 1★，未读的 3★ 不扣减
    EXPECT_EQ(rec.items.at("41002")[0], 3);
    EXPECT_EQ(rec.items.at("41002")[2], 0);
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
