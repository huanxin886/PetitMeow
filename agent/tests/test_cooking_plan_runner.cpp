#include "petit/coastal_ai.hpp"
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
    EXPECT_TRUE(petit::classify_cook_stop_reason("radiant_confirm_modal") == petit::CookPlanOutcome::Skipped);
    EXPECT_TRUE(petit::classify_cook_stop_reason("cook_start_unknown") == petit::CookPlanOutcome::Unknown);
    EXPECT_TRUE(petit::classify_cook_stop_reason("round_timeout") == petit::CookPlanOutcome::Failed);
    EXPECT_TRUE(petit::is_quality_cap_stop("gold_slot"));
    EXPECT_TRUE(petit::is_quality_cap_stop("radiant_confirm_modal"));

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

namespace {

void append_le16_plan(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

void append_le32_plan(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

std::vector<std::uint8_t> build_plan_test_bpbk(const std::vector<std::array<float, 128>>& rows) {
    std::vector<std::uint8_t> out;
    out.push_back('B');
    out.push_back('P');
    out.push_back('B');
    out.push_back('K');
    append_le32_plan(out, 1u);
    append_le32_plan(out, static_cast<std::uint32_t>(rows.size()));
    append_le32_plan(out, 128u);
    append_le32_plan(out, 0u);
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16_plan(out, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    return out;
}

std::array<float, 128> plan_basis_128(int axis) {
    std::array<float, 128> v{};
    v[static_cast<std::size_t>(axis)] = 1.0f;
    return v;
}

void draw_plan_textured_patch(petit::Image& img,
                              int cx,
                              int cy,
                              int half_w,
                              std::uint8_t b0,
                              std::uint8_t g0,
                              std::uint8_t r0) {
    for (int dy = -half_w; dy <= half_w; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -half_w; dx <= half_w; ++dx) {
            const int x = cx + dx;
            if (x < 0 || x >= img.width()) continue;
            const bool hi = (((dx / 4) + (dy / 4)) & 1) == 0;
            img.set_bgr(x, y,
                        hi ? b0 : static_cast<std::uint8_t>(b0 / 3),
                        hi ? g0 : static_cast<std::uint8_t>(g0 / 3),
                        hi ? r0 : static_cast<std::uint8_t>(r0 / 3));
        }
    }
}

petit::JsonValue parse_emitted_metric_line(std::string_view line) {
    constexpr std::string_view kPrefix = "@@PETIT:METRIC@@ ";
    EXPECT_TRUE(line.rfind(kPrefix, 0) == 0);
    const auto parsed = petit::parse_json(line.substr(kPrefix.size()));
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.is_object());
    return parsed.value;
}

} // namespace

PETIT_TEST(P2_WorkbenchMetricJsonContractExact474) {
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    // 1. cooking_inventory_sync (mode="replace") 严格对齐 #474 协议字段与类型
    {
        petit::CookingInventorySyncPayload p{};
        p.mode = petit::CookingInventorySyncMode::Replace;
        p.complete = true;
        p.items["41002"] = {10, 4, 2};
        p.items["30161"] = {8};
        p.items["bad_len"] = {1, 2};       // 非法长度 2 必须过滤
        p.items["bad_neg"] = {-1};         // 非法负数必须过滤
        p.unresolved.push_back({"41002", 1, 0, 2, "uncertain"});

        EXPECT_TRUE(petit::emit_cooking_inventory_sync_metric(ctx, p));
        EXPECT_EQ(logs.size(), std::size_t{1});
        const auto obj = parse_emitted_metric_line(logs.back());
        EXPECT_EQ(obj.find("phase")->as_string(), std::string("cooking_inventory_sync"));
        EXPECT_EQ(obj.find("mode")->as_string(), std::string("replace"));
        EXPECT_TRUE(obj.find("complete")->as_bool(false));

        const auto* items = obj.find("items");
        EXPECT_TRUE(items != nullptr && items->is_object());
        EXPECT_EQ(items->as_object().size(), std::size_t{2});
        const auto* fish = items->find("41002");
        EXPECT_TRUE(fish != nullptr && fish->is_array() && fish->as_array().size() == 3u);
        EXPECT_EQ(fish->as_array()[0].as_int(-1), 10);
        EXPECT_EQ(fish->as_array()[1].as_int(-1), 4);
        EXPECT_EQ(fish->as_array()[2].as_int(-1), 2);
        const auto* apple = items->find("30161");
        EXPECT_TRUE(apple != nullptr && apple->is_array() && apple->as_array().size() == 1u);
        EXPECT_EQ(apple->as_array()[0].as_int(-1), 8);

        const auto* unres = obj.find("unresolved");
        EXPECT_TRUE(unres != nullptr && unres->is_array() && unres->as_array().size() == 1u);
        const auto& u0 = unres->as_array()[0];
        EXPECT_EQ(u0.find("material_id")->as_string(), std::string("41002"));
        EXPECT_EQ(u0.find("stars")->as_int(-1), 1);
        EXPECT_EQ(u0.find("row")->as_int(-1), 0);
        EXPECT_EQ(u0.find("col")->as_int(-1), 2);
        EXPECT_EQ(u0.find("reason")->as_string(), std::string("uncertain"));
    }

    // 2. replace 模式无有效条目 -> fail-closed 拒发，绝不误清空背包存储
    {
        petit::CookingInventorySyncPayload empty_replace{};
        empty_replace.mode = petit::CookingInventorySyncMode::Replace;
        empty_replace.complete = true;
        EXPECT_FALSE(petit::emit_cooking_inventory_sync_metric(ctx, empty_replace));
        EXPECT_EQ(logs.size(), std::size_t{1});
    }

    // 3. cooking_inventory_sync (mode="merge")：合法星级合并 + 混用 "0" 与 "1..3" 严格丢弃该项
    {
        petit::CookingInventorySyncPayload m{};
        m.mode = petit::CookingInventorySyncMode::Merge;
        m.readings["41002"] = {{1, 5}, {2, 2}};
        m.readings["30161"] = {{0, 10}};
        m.readings["mixed_bad"] = {{0, 3}, {1, 2}}; // 禁止混用 "0" 与 "1..3"

        EXPECT_TRUE(petit::emit_cooking_inventory_sync_metric(ctx, m));
        EXPECT_EQ(logs.size(), std::size_t{2});
        const auto obj = parse_emitted_metric_line(logs.back());
        EXPECT_EQ(obj.find("phase")->as_string(), std::string("cooking_inventory_sync"));
        EXPECT_EQ(obj.find("mode")->as_string(), std::string("merge"));
        const auto* readings = obj.find("readings");
        EXPECT_TRUE(readings != nullptr && readings->is_object());
        EXPECT_EQ(readings->as_object().size(), std::size_t{2});
        EXPECT_TRUE(readings->find("mixed_bad") == nullptr);
        EXPECT_EQ(readings->find("41002")->find("1")->as_int(-1), 5);
        EXPECT_EQ(readings->find("41002")->find("2")->as_int(-1), 2);
        EXPECT_EQ(readings->find("30161")->find("0")->as_int(-1), 10);
    }

    // 4. cooking_consumed：严格对齐 #474，零成菜/空消耗/混星 fail-closed 拒发
    {
        EXPECT_FALSE(petit::emit_cooking_consumed_metric(ctx, "tomato_egg", 0, {{"30161", {{0, 5}}}}));
        EXPECT_FALSE(petit::emit_cooking_consumed_metric(ctx, "tomato_egg", 3, {{"bad", {{0, 1}, {1, 2}}}}));
        EXPECT_EQ(logs.size(), std::size_t{2});

        EXPECT_TRUE(petit::emit_cooking_consumed_metric(
            ctx, "tomato_egg", 5, {{"41002", {{1, 5}}}, {"30161", {{0, 5}}}}));
        EXPECT_EQ(logs.size(), std::size_t{3});
        const auto obj = parse_emitted_metric_line(logs.back());
        EXPECT_EQ(obj.find("phase")->as_string(), std::string("cooking_consumed"));
        EXPECT_EQ(obj.find("recipe_id")->as_string(), std::string("tomato_egg"));
        EXPECT_EQ(obj.find("dishes")->as_int(-1), 5);
        const auto* used = obj.find("used");
        EXPECT_TRUE(used != nullptr && used->is_object());
        EXPECT_EQ(used->find("41002")->find("1")->as_int(-1), 5);
        EXPECT_EQ(used->find("30161")->find("0")->as_int(-1), 5);
    }
}

PETIT_TEST(P2_ReservesCrabGuardGridScanAndPlanSyncEndToEnd) {
    // 1. select_next_planned_recipe 复用 reserves / ingredient_groups / crab_guard_enabled 规则
    {
        const std::string plan_json = R"({
            "max_stars": 2,
            "crab_guard_enabled": true,
            "reserves": {
                "all_fish": {"keep": {"1": 2, "2": -1, "3": -1}},
                "30161": {"keep": {"0": 3}}
            },
            "ingredient_groups": [
                {"id": "u-crab-only", "name": "纯蟹组", "items": [{"id": "43065"}]}
            ],
            "entries": [
                {
                    "recipe_id": "crab_generic",
                    "recipe_name": "泛用蟹菜",
                    "appliance": "pot",
                    "target_count": 3,
                    "mastered": true,
                    "slot_materials": [["group:u-crab-only"]]
                },
                {
                    "recipe_id": "fish_apple",
                    "recipe_name": "鱼果炖",
                    "appliance": "pot",
                    "target_count": 10,
                    "mastered": true,
                    "ingredients": [
                        {"name": "41002", "count": 1},
                        {"name": "30161", "count": 2}
                    ]
                }
            ]
        })";
        const auto parsed = petit::parse_cooking_plan_json(plan_json);
        EXPECT_TRUE(parsed.ok());

        petit::CookingInventorySnapshot inv{};
        inv.recognized = true;
        EXPECT_TRUE(petit::merge_inventory_levels(inv.starred_inventory, {
            {"41002", {{1, 5}, {2, 20}}}, // 1★留2 -> 可用3，2★全部保留 -> 0
            {"30161", {{0, 7}}},          // 0★留3 -> 可用4 -> 除以2份=2批
        }));

        // crab_guard_enabled=true 时跳过泛用蟹槽，命中 fish_apple 且批次受 reserves 精算限制为 min(3, 2) = 2
        const auto c1 = petit::select_next_planned_recipe(parsed.value, inv, {});
        EXPECT_TRUE(c1.has_value());
        EXPECT_EQ(c1->recipe_id, std::string("fish_apple"));
        EXPECT_EQ(c1->batch_count, 2);

        // 关闭 crab_guard_enabled 时泛用蟹槽允许放行
        auto spec_no_guard = parsed.value;
        spec_no_guard.crab_guard_enabled = false;
        const auto c2 = petit::select_next_planned_recipe(spec_no_guard, inv, {});
        EXPECT_TRUE(c2.has_value());
        EXPECT_EQ(c2->recipe_id, std::string("crab_generic"));
    }

    // 2. scan_cooking_inventory_grid 神经网格识别 + only_rec 数字 OCR + 食材词元展开 + unresolved 留痕
    petit::BackpackPrototypeBank bank;
    const auto bpbk = build_plan_test_bpbk({plan_basis_128(0), plan_basis_128(1)});
    EXPECT_TRUE(bank.load_bank_bytes(bpbk).ok());
    const std::string cat_json = R"({
        "version": 1,
        "items": [
            {"id": 30161, "n": "苹果", "t": "Consumables", "c": 0},
            {"id": 2010024, "n": "和煦花果茶_可以喝", "t": "Consumables", "c": 0}
        ],
        "aliases": {"和煦花果茶_可以喝": "和煦花果茶"},
        "ingredient_tokens": {"apple": ["苹果"], "any_fruit": ["苹果"]}
    })";
    EXPECT_TRUE(bank.load_catalog_json(cat_json).ok());

    petit::BackpackItemRecognizer rec;
    rec.set_bank(std::move(bank));
    rec.set_infer_hook_for_test([](const float* nchw,
                                   std::vector<float>& emb,
                                   std::vector<float>& quality,
                                   std::vector<float>& state,
                                   std::string&) {
        constexpr int kPix = 96 * 96;
        double sum_r = 0.0;
        double sum_g = 0.0;
        double sum_b = 0.0;
        for (int i = 0; i < kPix; ++i) {
            sum_r += static_cast<double>(nchw[i]);
            sum_g += static_cast<double>(nchw[kPix + i]);
            sum_b += static_cast<double>(nchw[2 * kPix + i]);
        }
        emb.assign(128, 0.0f);
        if (sum_g > sum_r && sum_g > sum_b) {
            emb[0] = 1.0f; // 绿色 -> 苹果 (30161)
        } else if (sum_r > sum_b) {
            emb[1] = 1.0f; // 红色 -> 和煦花果茶_可以喝
        } else {
            // 蓝色 -> 未知轴 (Uncertain)
            emb[2] = 1.0f;
        }
        quality = {3.0f, 0.0f, 0.0f, 0.0f, -5.0f};
        state = {-5.0f, -5.0f, -5.0f, -5.0f};
        return true;
    });

    {
        petit::ResourceResolver resolver(locate_resource_dir(), {});
        petit::CoordMapper mapper(1280, 720);
        petit::Image grid_frame(1280, 720, petit::PixelFormat::BGR24, 0);
        grid_frame.fill_bgr(215, 224, 232);
        // stock_roi = {820, 140, 420, 460}, 4x4 格：cell(0,0) 中心约 (872, 190)，cell(0,1) 中心约 (977, 190)
        draw_plan_textured_patch(grid_frame, 872, 190, 28, 30, 220, 30); // 苹果 (High)
        draw_plan_textured_patch(grid_frame, 977, 190, 28, 220, 30, 30); // 未知 (Uncertain)

        struct GridCountOcr final : petit::IOcrProvider {
            int only_rec_calls = 0;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
                return {};
            }
            std::vector<petit::OcrHit> recognize(const petit::ImageView&,
                                                 const petit::Rect& roi,
                                                 const petit::OcrOptions& opts) override {
                if (opts.only_rec) ++only_rec_calls;
                if (roi.x < 925 && roi.y < 260) {
                    return {{"x12", roi, 0.96}};
                }
                return {};
            }
        } grid_ocr;

        petit::TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.ocr = &grid_ocr;
        ctx.resolver = &resolver;

        const auto snap = petit::recognize_inventory_and_proficiency(ctx, grid_frame.view(), &rec);
        EXPECT_TRUE(snap.recognized);
        EXPECT_TRUE(snap.grid_scanned);
        EXPECT_TRUE(grid_ocr.only_rec_calls >= 1);
        EXPECT_EQ(snap.ingredient_counts.at("苹果"), 12);
        EXPECT_EQ(snap.ingredient_counts.at("apple"), 12);
        EXPECT_EQ(snap.ingredient_counts.at("any_fruit"), 12);
        EXPECT_EQ(snap.name_to_material_id.at("苹果"), std::string("30161"));
        // 30161 在真实目录中为无星级(0)，因此自动进入已核实 starred_inventory
        EXPECT_TRUE(petit::is_inventory_level_verified(snap.starred_inventory, "30161", 0));
        EXPECT_EQ(snap.starred_inventory.items.at("30161")[0], 12);
        EXPECT_EQ(snap.unresolved_slots.size(), std::size_t{1});
        EXPECT_EQ(snap.unresolved_slots[0].reason, std::string("uncertain"));
    }

    // 3. 端到端 run_cooking_plan：多页委托 select_cooking_recipe（快路径与 nullptr 回退）、库存缓存免重复全屏 OCR、
    //    且实发 cooking_inventory_sync（仅无星级 30161，跳过未核实星级的鱼 41002）与 cooking_consumed！
    petit::ResourceResolver resolver(locate_resource_dir(), {});
    petit::MobileCookingVision real_vision{};
    EXPECT_TRUE(real_vision.load_from_resolver(resolver).ok());
    const auto start_path = resolver.resolve_image("exploration/cook_start_btn.png");
    EXPECT_TRUE(start_path.has_value());
    const auto start_img = petit::load_png_file(*start_path);
    EXPECT_TRUE(start_img.ok());

    auto run_e2e_plan = [&](const petit::BackpackItemRecognizer* override_rec,
                            int& stock_ocr_calls_out,
                            int& catalog_clicks_out,
                            std::vector<std::string>& metric_lines_out) {
        PlanFakeClock clock;
        PlanFakeTouch touch_backend;
        petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        petit::Image menu(1280, 720, petit::PixelFormat::BGR24, 28);
        const int btn_x = 1052;
        const int btn_y = 632;
        blit_bgr_image(menu, start_img.value, btn_x, btn_y);
        draw_white_cook_slot(menu, 1194.5, 316.5);
        draw_white_cook_slot(menu, 1194.5, 423.5);
        // 在实测 3×3 菜谱网格第 7 格 (263, 541) 绘制红色图标（和煦花果茶_可以喝）
        draw_plan_textured_patch(menu, 263, 541, 32, 30, 60, 220);

        PlanFakeScreen screen;
        screen.menu_frame = menu;
        screen.cooking_frame = petit::Image(1280, 720, petit::PixelFormat::BGR24, 18);

        bool recipe_card_clicked = false;
        touch_backend.start_btn_box = petit::Rect{btn_x, btn_y, start_img.value.width(), start_img.value.height()};
        touch_backend.on_start_click = [&]() { screen.cooking_frames_left = 2; };

        struct E2EOcr final : petit::IOcrProvider {
            bool* selected_flag = nullptr;
            int stock_calls = 0;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                // 仅对整块库存面板 ROI (w>=300) 返回文本库存；小格 count_roi 不返回以模拟非网格界面回退。
                if (roi.x > 600 && roi.w >= 300) {
                    ++stock_calls;
                    // 返回一个无星级材料（苹果=30161）和一个有星级材料（草鱼=41002），检验 fail-closed 仅发 30161！
                    return {{"苹果 x6", roi, 0.96}, {"草鱼 x4", roi, 0.96}};
                }
                // 详情标题框 (x>=440) 仅在点中 (229,470) 后返回「和煦花果茶」；列表框故意不命中以触发 select_cooking_recipe 委托
                if (roi.x >= 440 && roi.y < 220 && selected_flag != nullptr && *selected_flag) {
                    return {{"和煦花果茶", roi, 0.98}};
                }
                return {};
            }
        } ocr;
        ocr.selected_flag = &recipe_card_clicked;

        struct TrackingTouch final : petit::ITouchBackend {
            PlanFakeTouch* inner = nullptr;
            bool* selected_flag = nullptr;
            int catalog_clicks = 0;
            bool touch_down(int x, int y, int id, int p) override { return inner->touch_down(x, y, id, p); }
            bool touch_move(int x, int y, int id, int p) override { return inner->touch_move(x, y, id, p); }
            bool touch_up(int id) override { return inner->touch_up(id); }
            bool click(int x, int y, int dur, int id) override {
                if (x < 495) {
                    ++catalog_clicks;
                    if (std::abs(x - 263) <= 20 && std::abs(y - 541) <= 20) {
                        *selected_flag = true;
                    }
                }
                return inner->click(x, y, dur, id);
            }
            bool swipe(int x1, int y1, int x2, int y2, int d, int s, int id) override {
                return inner->swipe(x1, y1, x2, y2, d, s, id);
            }
        } wrap_touch;
        wrap_touch.inner = &touch_backend;
        wrap_touch.selected_flag = &recipe_card_clicked;
        petit::TouchGuard wrap_guard(wrap_touch, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::TaskContext ctx{};
        ctx.frames = &screen;
        ctx.touch = &wrap_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.log = [&](std::string_view line) {
            if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0) {
                metric_lines_out.emplace_back(line);
            }
        };

        petit::AutoCookTaskConfig cfg{};
        cfg.auto_max_batch = false;
        cfg.settle_s = 0.0;
        cfg.double_check_s = 0.0;
        cfg.poll_s = 0.01;
        cfg.stage2_poll_s = 0.01;
        cfg.start_wait_s = 0.5;
        cfg.post_click_timeout_s = 2.0;
        cfg.round_clear_timeout_s = 5.0;

        petit::CookingPlanSpec spec{};
        spec.fallback_to_selected = false;
        spec.entries.push_back(petit::CookingPlanEntry{
            "warm_fruit_tea", "和煦花果茶", "pot", "simple", 2, false, true, false,
            {{"苹果", 2}, {"草鱼", 1}}, {}, {}
        });

        const auto res = petit::run_cooking_plan(ctx, spec, cfg, &real_vision, override_rec);
        stock_ocr_calls_out = ocr.stock_calls;
        catalog_clicks_out = wrap_touch.catalog_clicks;
        return res;
    };

    int fast_stock_ocr = 0;
    int fast_cat_clicks = 0;
    std::vector<std::string> fast_metrics;
    const auto fast_plan = run_e2e_plan(&rec, fast_stock_ocr, fast_cat_clicks, fast_metrics);
    EXPECT_TRUE(fast_plan.ok);
    EXPECT_EQ(fast_plan.stop_reason, std::string("plan_completed"));
    EXPECT_EQ(fast_plan.dishes_completed, 2);
    EXPECT_EQ(fast_stock_ocr, 1);    // 仅首轮扫一次库存，后续复用缓存不重复全屏 OCR
    EXPECT_EQ(fast_cat_clicks, 1);   // 委托 select_cooking_recipe 快路径 1 次点击命中第 7 格
    EXPECT_EQ(fast_metrics.size(), std::size_t{2});

    // 验证发射的 cooking_inventory_sync 仅含已确认无星级的 30161，不含未读清星级的 41002
    const auto sync_obj = parse_emitted_metric_line(fast_metrics[0]);
    EXPECT_EQ(sync_obj.find("phase")->as_string(), std::string("cooking_inventory_sync"));
    EXPECT_EQ(sync_obj.find("mode")->as_string(), std::string("merge"));
    const auto* sync_readings = sync_obj.find("readings");
    EXPECT_TRUE(sync_readings != nullptr && sync_readings->find("30161") != nullptr);
    EXPECT_EQ(sync_readings->find("30161")->find("0")->as_int(-1), 6);
    EXPECT_TRUE(sync_readings->find("41002") == nullptr);

    // 验证发射的 cooking_consumed 同样严格 fail-closed（仅扣减 30161 无星级 4 个，不误扣 41002）
    const auto cons_obj = parse_emitted_metric_line(fast_metrics[1]);
    EXPECT_EQ(cons_obj.find("phase")->as_string(), std::string("cooking_consumed"));
    EXPECT_EQ(cons_obj.find("recipe_id")->as_string(), std::string("warm_fruit_tea"));
    EXPECT_EQ(cons_obj.find("dishes")->as_int(-1), 2);
    const auto* cons_used = cons_obj.find("used");
    EXPECT_TRUE(cons_used != nullptr && cons_used->find("30161") != nullptr);
    EXPECT_EQ(cons_used->find("30161")->find("0")->as_int(-1), 4);
    EXPECT_TRUE(cons_used->find("41002") == nullptr);

    // recognizer == nullptr 回退路径同样经 select_cooking_recipe 翻查成功，产出与指标完全一致
    int fb_stock_ocr = 0;
    int fb_cat_clicks = 0;
    std::vector<std::string> fb_metrics;
    const auto fb_plan = run_e2e_plan(nullptr, fb_stock_ocr, fb_cat_clicks, fb_metrics);
    EXPECT_TRUE(fb_plan.ok);
    EXPECT_EQ(fb_plan.stop_reason, std::string("plan_completed"));
    EXPECT_EQ(fb_plan.dishes_completed, 2);
    EXPECT_EQ(fb_stock_ocr, 1);
    EXPECT_EQ(fb_cat_clicks, 8);
    EXPECT_EQ(fb_metrics.size(), std::size_t{2});
}

PETIT_TEST(New01_OfflineRecipeHydrationAndExplicitCrabAllowance) {
    petit::ResourceResolver resolver(locate_resource_dir(), {});

    // 1. 全部 6 道显式蟹类菜谱放行，非蟹类菜谱与 nullptr 保持失败闭合 (false)
    for (const char* crab_recipe : {
             "炒蟹贝",
             "刺锅海胆蒸蛋",
             "珍蟹腌笃鲜",
             "梦幻蒜辣蟹肉煲",
             "梦幻海贝海鲜烩",
             "梦幻蒜蓉海鲜咖",
         }) {
        EXPECT_TRUE(petit::recipe_explicitly_uses_crab(crab_recipe, &resolver));
        EXPECT_FALSE(petit::recipe_explicitly_uses_crab(crab_recipe, nullptr));
    }
    EXPECT_FALSE(petit::recipe_explicitly_uses_crab("时鱼汤", &resolver));
    EXPECT_FALSE(petit::recipe_explicitly_uses_crab("肉饼蒸蛋", &resolver));
    EXPECT_FALSE(petit::recipe_explicitly_uses_crab("和煦花果茶", &resolver));

    // 2. 离线回填：具体单品槽位落入 ingredients（按中文规范名聚合数量），多品/大类槽位落入 slot_materials
    {
        petit::CookingPlanEntry crab_soup{};
        crab_soup.recipe_id = "珍蟹腌笃鲜";
        crab_soup.recipe_name = "珍蟹腌笃鲜";
        petit::hydrate_cooking_plan_entry(crab_soup, &resolver);
        EXPECT_EQ(crab_soup.appliance, std::string("pot"));
        EXPECT_EQ(crab_soup.ingredients.size(), std::size_t{1});
        EXPECT_EQ(crab_soup.ingredients[0].name, std::string("竹笋"));
        EXPECT_EQ(crab_soup.ingredients[0].count, 2);
        EXPECT_EQ(crab_soup.slot_materials.size(), std::size_t{1});
        EXPECT_EQ(crab_soup.slot_materials[0], std::vector<std::string>({"crab"}));

        petit::CookingPlanEntry steamed_egg{};
        steamed_egg.recipe_id = "肉饼蒸蛋";
        steamed_egg.recipe_name = "肉饼蒸蛋";
        petit::hydrate_cooking_plan_entry(steamed_egg, &resolver);
        EXPECT_EQ(steamed_egg.ingredients.size(), std::size_t{2});
        EXPECT_EQ(steamed_egg.ingredients[0].name, std::string("肉"));
        EXPECT_EQ(steamed_egg.ingredients[1].name, std::string("蛋"));
        EXPECT_TRUE(steamed_egg.slot_materials.empty());

        // 绝不覆写已有的 ingredients；resolver == nullptr 时优雅空操作
        petit::CookingPlanEntry preset{};
        preset.recipe_id = "肉饼蒸蛋";
        preset.recipe_name = "肉饼蒸蛋";
        preset.ingredients = {{"自定义肉", 3}};
        petit::hydrate_cooking_plan_entry(preset, &resolver);
        EXPECT_EQ(preset.ingredients.size(), std::size_t{1});
        EXPECT_EQ(preset.ingredients[0].name, std::string("自定义肉"));

        petit::CookingPlanEntry no_res{};
        no_res.recipe_id = "珍蟹腌笃鲜";
        no_res.recipe_name = "珍蟹腌笃鲜";
        petit::hydrate_cooking_plan_entry(no_res, nullptr);
        EXPECT_TRUE(no_res.ingredients.empty());
        EXPECT_TRUE(no_res.slot_materials.empty());
    }

    // 3. 端到端 run_cooking_plan：crab_guard_enabled=true 时，珍蟹腌笃鲜放行蟹槽且仅对具体单品「竹笋(30268)」发 cooking_consumed，
    //    而非蟹类菜谱「时鱼汤」遇到蟹槽仍被拦截为 crab_slot。
    petit::MobileCookingVision real_vision{};
    EXPECT_TRUE(real_vision.load_from_resolver(resolver).ok());
    const auto start_path = resolver.resolve_image("exploration/cook_start_btn.png");
    EXPECT_TRUE(start_path.has_value());
    const auto start_img = petit::load_png_file(*start_path);
    EXPECT_TRUE(start_img.ok());

    petit::Image menu(1280, 720, petit::PixelFormat::BGR24, 28);
    blit_bgr_image(menu, start_img.value, 1052, 632);
    draw_white_cook_slot(menu, 1194.5, 316.5);
    draw_white_cook_slot(menu, 1194.5, 423.5);

    auto make_crab_bundle = []() {
        auto bundle = std::make_unique<petit::CoastalAiBundle>();
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_plan_test_bpbk({plan_basis_128(0)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [{"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0}],
            "ingredient_tokens": {"crab": ["梭子蟹"]}
        })").ok());
        bundle->backpack_item_ai.set_bank(std::move(bank));
        bundle->backpack_item_ai.set_infer_hook_for_test(
            [](const float*, std::vector<float>& emb, std::vector<float>& q,
               std::vector<float>& st, std::string&) {
                emb.assign(128, 0.0f);
                emb[0] = 1.0f; // 梭子蟹
                q = {3.0f, 0.0f, 0.0f, 0.0f, -5.0f};
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });
        return bundle;
    };

    auto run_crab_plan = [&](const std::string& recipe_name, std::vector<std::string>& metrics_out) {
        PlanFakeClock clock;
        PlanFakeTouch touch_backend;
        petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        PlanFakeScreen screen;
        screen.menu_frame = menu;
        screen.cooking_frame = petit::Image(1280, 720, petit::PixelFormat::BGR24, 18);
        touch_backend.start_btn_box = petit::Rect{1052, 632, start_img.value.width(), start_img.value.height()};
        touch_backend.on_start_click = [&]() { screen.cooking_frames_left = 2; };

        PlanFakeOcr ocr;
        ocr.list_boxes = {{recipe_name, petit::Rect{100, 180, 140, 30}, 0.98}};
        ocr.stock_boxes = {};

        auto bundle = make_crab_bundle();
        petit::TaskContext ctx{};
        ctx.frames = &screen;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.coastal_ai = bundle.get();
        ctx.log = [&](std::string_view line) {
            if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0) metrics_out.emplace_back(line);
        };

        petit::AutoCookTaskConfig cfg{};
        cfg.auto_max_batch = false;
        cfg.settle_s = 0.0;
        cfg.double_check_s = 0.0;
        cfg.poll_s = 0.01;
        cfg.stage2_poll_s = 0.01;
        cfg.start_wait_s = 0.5;
        cfg.post_click_timeout_s = 2.0;
        cfg.round_clear_timeout_s = 5.0;

        petit::CookingPlanSpec spec{};
        spec.crab_guard_enabled = true;
        spec.fallback_to_selected = false;
        petit::CookingPlanEntry entry{};
        entry.recipe_id = recipe_name;
        entry.recipe_name = recipe_name;
        entry.target_count = 1;
        spec.entries.push_back(std::move(entry));
        return petit::run_cooking_plan(ctx, spec, cfg, &real_vision);
    };

    std::vector<std::string> crab_metrics;
    const auto crab_res = run_crab_plan("珍蟹腌笃鲜", crab_metrics);
    EXPECT_TRUE(crab_res.ok);
    EXPECT_EQ(crab_res.rounds_completed, 1);
    EXPECT_EQ(crab_res.dishes_completed, 1);
    EXPECT_EQ(crab_metrics.size(), std::size_t{1});
    const auto cons = parse_emitted_metric_line(crab_metrics[0]);
    EXPECT_EQ(cons.find("phase")->as_string(), std::string("cooking_consumed"));
    EXPECT_EQ(cons.find("dishes")->as_int(-1), 1);
    const auto* used = cons.find("used");
    EXPECT_TRUE(used != nullptr && used->as_object().size() == 1u);
    EXPECT_EQ(used->find("30268")->find("0")->as_int(-1), 2); // 竹笋 x2，不猜蟹 ID

    std::vector<std::string> fish_metrics;
    const auto fish_res = run_crab_plan("时鱼汤", fish_metrics);
    EXPECT_TRUE(fish_res.ok);
    EXPECT_EQ(fish_res.dishes_completed, 0); // 命中 crab_slot 跳过未做
    EXPECT_TRUE(fish_metrics.empty());
}

PETIT_TEST(New02_New03_New05_BatchUnitsReserveSafeNoGridScanAndTriStateCrabGuard) {
    petit::ResourceResolver resolver(locate_resource_dir(), {});
    petit::MobileCookingVision real_vision{};
    EXPECT_TRUE(real_vision.load_from_resolver(resolver).ok());
    const auto start_path = resolver.resolve_image("exploration/cook_start_btn.png");
    EXPECT_TRUE(start_path.has_value());
    const auto start_img = petit::load_png_file(*start_path);
    EXPECT_TRUE(start_img.ok());

    // 1. NEW-05 三态解析：JSON 显式含 crab_guard_enabled 置 has_crab_guard_enabled=true，省略则为 false
    {
        const auto p_explicit_true = petit::parse_cooking_plan_json(
            R"({"crab_guard_enabled": true, "entries": [{"recipe_id": "时鱼汤", "rounds": 1}]})");
        EXPECT_TRUE(p_explicit_true.ok());
        EXPECT_TRUE(p_explicit_true.value.has_crab_guard_enabled);
        EXPECT_TRUE(p_explicit_true.value.crab_guard_enabled);
        EXPECT_TRUE(p_explicit_true.value.entries[0].target_is_rounds);

        const auto p_omitted = petit::parse_cooking_plan_json(
            R"({"entries": [{"recipe_id": "时鱼汤", "portions": 7}]})");
        EXPECT_TRUE(p_omitted.ok());
        EXPECT_FALSE(p_omitted.value.has_crab_guard_enabled);
        EXPECT_TRUE(p_omitted.value.crab_guard_enabled);
        EXPECT_FALSE(p_omitted.value.entries[0].target_is_rounds);
    }

    // 2. NEW-02 + NEW-03 端到端：
    //    - 计划为 Kotlin 轮数格式（rounds: 3, target_count: 3，无 ingredients -> 自动离线回填「树果一号派对」）；
    //    - 苹果(30161) 库存 11、保留 4 -> 可用 7 份，auto_max_batch=true 必须拆成 1 轮×5 份 + 1 轮×2 份（零击穿保留线！）；
    //    - stock_roi 故意绘满 3D 干扰贴图，验证 run_cooking_plan 禁用 4x4 网格扫槽 (0 次网格推理，不发伪造库存同步)。
    {
        PlanFakeClock clock;
        petit::CoordMapper mapper(1280, 720);

        petit::Image menu_base(1280, 720, petit::PixelFormat::BGR24, 28);
        blit_bgr_image(menu_base, start_img.value, 1052, 632);
        draw_white_cook_slot(menu_base, 1194.5, 316.5);
        draw_white_cook_slot(menu_base, 1194.5, 423.5);
        // 黄色份数气泡（x=812..846, y=616..640）供 set_batch_quantity 读数闭环调节 5 份与 2 份尾数
        menu_base.fill_rect_bgr(petit::Rect{812, 616, 34, 24}, 40, 225, 250);
        // 在 stock_roi 区域放置高纹理 3D 背景块：若误开网格扫描将触发大量神经前向
        draw_plan_textured_patch(menu_base, 872, 190, 28, 30, 220, 30);
        draw_plan_textured_patch(menu_base, 977, 190, 28, 220, 30, 30);

        int current_qty = 1;
        int cooking_frames_left = 0;
        std::vector<int> cooked_batch_sizes;
        const petit::Image cooking_frame(1280, 720, petit::PixelFormat::BGR24, 18);

        struct BatchScreen final : petit::IFrameSource {
            petit::Image menu;
            petit::Image cooking;
            int* left = nullptr;
            petit::Result<petit::Image> capture() override {
                if (*left > 0) {
                    --(*left);
                    return petit::Result<petit::Image>::success(cooking.clone());
                }
                return petit::Result<petit::Image>::success(menu.clone());
            }
        } screen;
        screen.menu = menu_base;
        screen.cooking = cooking_frame;
        screen.left = &cooking_frames_left;

        struct BatchTouch final : petit::ITouchBackend {
            int* qty = nullptr;
            int* left = nullptr;
            std::vector<int>* batches = nullptr;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (std::abs(x - 941) <= 30 && std::abs(y - 662) <= 30) {
                    if (*qty < 5) ++(*qty);
                } else if (std::abs(x - 674) <= 30 && std::abs(y - 662) <= 30) {
                    if (*qty > 1) --(*qty);
                } else if (x >= 1052 && x <= 1232 && y >= 632 && y <= 674) {
                    batches->push_back(*qty);
                    *left = 2;
                    *qty = 1;
                }
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } touch_backend;
        touch_backend.qty = &current_qty;
        touch_backend.left = &cooking_frames_left;
        touch_backend.batches = &cooked_batch_sizes;
        petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        struct BatchOcr final : petit::IOcrProvider {
            int* qty = nullptr;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (roi.y >= 600) {
                    return {{std::to_string(*qty), roi, 0.99}};
                }
                if (roi.x > 600 && roi.w >= 300) {
                    return {
                        {"苹果 x11", roi, 0.96},
                        {"芒果 x20", roi, 0.96},
                        {"李子 x20", roi, 0.96},
                        {"牛油果 x20", roi, 0.96},
                    };
                }
                return {{"树果一号派对", petit::Rect{100, 180, 150, 30}, 0.98}};
            }
        } ocr;
        ocr.qty = &current_qty;

        int grid_infer_calls = 0;
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_plan_test_bpbk({plan_basis_128(0)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [{"id": 30161, "n": "苹果", "t": "Consumables", "c": 0}]
        })").ok());
        petit::BackpackItemRecognizer grid_probe_rec;
        grid_probe_rec.set_bank(std::move(bank));
        grid_probe_rec.set_infer_hook_for_test(
            [&](const float*, std::vector<float>& emb, std::vector<float>& q,
                std::vector<float>& st, std::string&) {
                ++grid_infer_calls;
                emb.assign(128, 0.0f);
                emb[0] = 1.0f;
                q = {3.0f, 0.0f, 0.0f, 0.0f, -5.0f};
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        std::vector<std::string> metric_lines;
        petit::TaskContext ctx{};
        ctx.frames = &screen;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.log = [&](std::string_view line) {
            if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0) metric_lines.emplace_back(line);
        };

        const std::string action_json = R"({
            "auto_max_batch": true,
            "cooking_plan": {
                "version": 1,
                "fallback_to_selected": false,
                "reserves": {"30161": {"keep": {"0": 4}}},
                "entries": [
                    {
                        "recipe_id": "树果一号派对",
                        "recipe_name": "树果一号派对",
                        "appliance": "juicer",
                        "target_count": 3,
                        "rounds": 3
                    }
                ]
            }
        })";

        const auto action_res = petit::run_auto_cooking_action(
            ctx, action_json, &real_vision, &grid_probe_rec);
        EXPECT_TRUE(action_res.ok);
        EXPECT_TRUE(action_res.used_plan_runner);
        EXPECT_EQ(action_res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(action_res.rounds_completed, 2);
        EXPECT_EQ(action_res.dishes_completed, 7);
        EXPECT_EQ(cooked_batch_sizes, std::vector<int>({5, 2}));
        EXPECT_EQ(action_res.consumed_ingredients.at("苹果"), 7);
        // NEW-03：run_cooking_plan 在烹饪主界面禁用 4x4 网格扫描，0 次网格推理
        EXPECT_EQ(grid_infer_calls, 0);

        // 统计 cooking_consumed 累计扣减 30161 精确为 5 + 2 = 7 份
        int consumed_dishes_sum = 0;
        int consumed_apple_sum = 0;
        for (const auto& line : metric_lines) {
            const auto obj = parse_emitted_metric_line(line);
            if (obj.find("phase")->as_string() == "cooking_consumed") {
                consumed_dishes_sum += obj.find("dishes")->as_int(0);
                consumed_apple_sum += obj.find("used")->find("30161")->find("0")->as_int(0);
            }
        }
        EXPECT_EQ(consumed_dishes_sum, 7);
        EXPECT_EQ(consumed_apple_sum, 7);
    }

    // 3. NEW-05 端到端：plan 显式写 crab_guard_enabled=true 时不被外层 crab_guard_enabled=false 覆写；
    //    plan 省略该键时正确继承外层 crab_guard_enabled=false。
    {
        auto run_crab_precedence = [&](const std::string& action_param) {
            PlanFakeClock clock;
            PlanFakeTouch touch_backend;
            petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::CoordMapper mapper(1280, 720);
            petit::Image menu(1280, 720, petit::PixelFormat::BGR24, 28);
            blit_bgr_image(menu, start_img.value, 1052, 632);
            draw_white_cook_slot(menu, 1194.5, 316.5);
            draw_white_cook_slot(menu, 1194.5, 423.5);
            PlanFakeScreen screen;
            screen.menu_frame = menu;
            screen.cooking_frame = petit::Image(1280, 720, petit::PixelFormat::BGR24, 18);
            touch_backend.start_btn_box = petit::Rect{1052, 632, start_img.value.width(), start_img.value.height()};
            touch_backend.on_start_click = [&]() { screen.cooking_frames_left = 2; };

            PlanFakeOcr ocr;
            ocr.list_boxes = {{"时鱼汤", petit::Rect{100, 180, 120, 30}, 0.98}};

            petit::CoastalAiBundle bundle{};
            petit::BackpackPrototypeBank bank;
            EXPECT_TRUE(bank.load_bank_bytes(build_plan_test_bpbk({plan_basis_128(0)})).ok());
            EXPECT_TRUE(bank.load_catalog_json(R"({
                "version": 1,
                "items": [{"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0}],
                "ingredient_tokens": {"crab": ["梭子蟹"]}
            })").ok());
            bundle.backpack_item_ai.set_bank(std::move(bank));
            bundle.backpack_item_ai.set_infer_hook_for_test(
                [](const float*, std::vector<float>& emb, std::vector<float>& q,
                   std::vector<float>& st, std::string&) {
                    emb.assign(128, 0.0f);
                    emb[0] = 1.0f;
                    q = {3.0f, 0.0f, 0.0f, 0.0f, -5.0f};
                    st = {-5.0f, -5.0f, -5.0f, -5.0f};
                    return true;
                });

            petit::TaskContext ctx{};
            ctx.frames = &screen;
            ctx.touch = &touch_guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;
            ctx.resolver = &resolver;
            ctx.coastal_ai = &bundle;
            return petit::run_auto_cooking_action(ctx, action_param, &real_vision);
        };

        // plan 显式开启 crab_guard_enabled=true，外层传 false -> 必须保持开启并拦截螃蟹（0 产出）
        const auto keep_guard = run_crab_precedence(R"({
            "auto_max_batch": false,
            "crab_guard_enabled": false,
            "cooking_plan": {
                "crab_guard_enabled": true,
                "fallback_to_selected": false,
                "entries": [{"recipe_id": "时鱼汤", "recipe_name": "时鱼汤", "rounds": 1}]
            }
        })");
        EXPECT_TRUE(keep_guard.ok);
        EXPECT_EQ(keep_guard.dishes_completed, 0);

        // plan 省略 crab_guard_enabled，外层传 false -> 继承关闭并放行完成 1 份
        const auto inherit_off = run_crab_precedence(R"({
            "auto_max_batch": false,
            "crab_guard_enabled": false,
            "cooking_plan": {
                "fallback_to_selected": false,
                "entries": [{"recipe_id": "时鱼汤", "recipe_name": "时鱼汤", "rounds": 1}]
            }
        })");
        EXPECT_TRUE(inherit_off.ok);
        EXPECT_EQ(inherit_off.rounds_completed, 1);
        EXPECT_EQ(inherit_off.dishes_completed, 1);
    }
}

PETIT_TEST(ShiftLeft_PlanRunnerSkipsRadiantConfirmModalAndContinuesNextRecipe) {
    petit::ResourceResolver resolver(locate_resource_dir(), {});
    petit::MobileCookingVision real_vision{};
    EXPECT_TRUE(real_vision.load_from_resolver(resolver).ok());

    const auto start_path = resolver.resolve_image("exploration/cook_start_btn.png");
    const auto cancel_path = resolver.resolve_image("exploration/cook_hq_cancel.png");
    const auto confirm_path = resolver.resolve_image("exploration/cook_hq_confirm.png");
    EXPECT_TRUE(start_path.has_value() && cancel_path.has_value() && confirm_path.has_value());
    const auto start_img = petit::load_png_file(*start_path);
    const auto cancel_img = petit::load_png_file(*cancel_path);
    const auto confirm_img = petit::load_png_file(*confirm_path);
    EXPECT_TRUE(start_img.ok() && cancel_img.ok() && confirm_img.ok());

    petit::Image menu_frame(1280, 720, petit::PixelFormat::BGR24, 28);
    blit_bgr_image(menu_frame, start_img.value, 1052, 632);
    draw_white_cook_slot(menu_frame, 1194.5, 316.5);
    draw_white_cook_slot(menu_frame, 1194.5, 423.5);

    petit::Image radiant_modal(1280, 720, petit::PixelFormat::BGR24, 28);
    radiant_modal.fill_rect_bgr({160, 60, 960, 87}, 61, 65, 67);
    radiant_modal.fill_rect_bgr({160, 147, 960, 518}, 212, 234, 236);
    radiant_modal.fill_rect_bgr({390, 593, 243, 59}, 42, 46, 53);
    radiant_modal.fill_rect_bgr({647, 593, 243, 59}, 42, 46, 53);
    blit_bgr_image(radiant_modal, cancel_img.value, 402, 598);
    blit_bgr_image(radiant_modal, confirm_img.value, 659, 598);

    const petit::Image cooking_frame(1280, 720, petit::PixelFormat::BGR24, 18);

    auto run_scenario = [&](const std::vector<petit::CookingPlanEntry>& entries,
                            std::function<bool(const std::string&, int)> should_pop_radiant,
                            int& cancel_clicks_out,
                            int& confirm_clicks_out) {
        PlanFakeClock clock;
        petit::CoordMapper mapper(1280, 720);
        std::string selected_recipe;
        std::map<std::string, int> start_clicks_by_recipe;
        bool modal_open = false;
        int cooking_frames_left = 0;
        cancel_clicks_out = 0;
        confirm_clicks_out = 0;

        struct RadiantPlanScreen final : petit::IFrameSource {
            const petit::Image* menu = nullptr;
            const petit::Image* modal = nullptr;
            const petit::Image* cooking = nullptr;
            bool* modal_open = nullptr;
            int* cooking_left = nullptr;
            petit::Result<petit::Image> capture() override {
                if (*modal_open) {
                    return petit::Result<petit::Image>::success(modal->clone());
                }
                if (*cooking_left > 0) {
                    --(*cooking_left);
                    return petit::Result<petit::Image>::success(cooking->clone());
                }
                return petit::Result<petit::Image>::success(menu->clone());
            }
        } screen;
        screen.menu = &menu_frame;
        screen.modal = &radiant_modal;
        screen.cooking = &cooking_frame;
        screen.modal_open = &modal_open;
        screen.cooking_left = &cooking_frames_left;

        struct RadiantPlanTouch final : petit::ITouchBackend {
            const std::vector<petit::CookingPlanEntry>* entries = nullptr;
            std::string* selected = nullptr;
            std::map<std::string, int>* starts = nullptr;
            bool* modal_open = nullptr;
            int* cooking_left = nullptr;
            int* cancel_clicks = nullptr;
            int* confirm_clicks = nullptr;
            std::function<bool(const std::string&, int)> pop_pred;

            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (*modal_open) {
                    if (std::abs(x - 511) <= 50 && std::abs(y - 622) <= 40) {
                        ++(*cancel_clicks);
                        *modal_open = false;
                    } else if (std::abs(x - 768) <= 50 && std::abs(y - 622) <= 40) {
                        ++(*confirm_clicks);
                        *modal_open = false;
                    }
                    return true;
                }
                if (x >= 1052 && x <= 1232 && y >= 632 && y <= 674) {
                    const int idx = ++((*starts)[*selected]);
                    if (pop_pred(*selected, idx)) {
                        *modal_open = true;
                    } else {
                        *cooking_left = 2;
                    }
                    return true;
                }
                for (std::size_t i = 0; i < entries->size(); ++i) {
                    const int ry = 180 + static_cast<int>(i) * 60;
                    if (x >= 80 && x <= 300 && y >= ry && y <= ry + 40) {
                        *selected = (*entries)[i].recipe_name;
                        return true;
                    }
                }
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } touch_backend;
        touch_backend.entries = &entries;
        touch_backend.selected = &selected_recipe;
        touch_backend.starts = &start_clicks_by_recipe;
        touch_backend.modal_open = &modal_open;
        touch_backend.cooking_left = &cooking_frames_left;
        touch_backend.cancel_clicks = &cancel_clicks_out;
        touch_backend.confirm_clicks = &confirm_clicks_out;
        touch_backend.pop_pred = std::move(should_pop_radiant);
        petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        struct RadiantPlanOcr final : petit::IOcrProvider {
            const std::vector<petit::CookingPlanEntry>* entries = nullptr;
            bool* modal_open = nullptr;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (*modal_open) {
                    return {{"本次烹饪会使用焕彩生物，是否确认？", petit::Rect{460, 104, 350, 20}, 0.99}};
                }
                if (roi.x > 600) {
                    return {};
                }
                std::vector<petit::OcrHit> out;
                for (std::size_t i = 0; i < entries->size(); ++i) {
                    const int ry = 180 + static_cast<int>(i) * 60;
                    out.push_back({(*entries)[i].recipe_name, petit::Rect{100, ry, 140, 30}, 0.98});
                }
                return out;
            }
        } ocr;
        ocr.entries = &entries;
        ocr.modal_open = &modal_open;

        petit::TaskContext ctx{};
        ctx.frames = &screen;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;

        petit::AutoCookTaskConfig cfg{};
        cfg.max_quality = petit::CookMaxQuality::Purple;
        cfg.auto_max_batch = false;
        cfg.settle_s = 0.0;
        cfg.double_check_s = 0.0;
        cfg.poll_s = 0.01;
        cfg.stage2_poll_s = 0.01;
        cfg.start_wait_s = 0.5;
        cfg.post_click_timeout_s = 2.0;
        cfg.round_clear_timeout_s = 5.0;

        petit::CookingPlanSpec spec{};
        spec.fallback_to_selected = false;
        spec.entries = entries;
        return petit::run_cooking_plan(ctx, spec, cfg, &real_vision);
    };

    // 场景 A：第 1 道菜 0 产出触发 radiant_confirm_modal -> 跳过并完成第 2 道菜
    {
        int cancels = 0, confirms = 0;
        const std::vector<petit::CookingPlanEntry> entries{
            {"radiant_soup", "焕彩鱼汤", "pot", "simple", 2, false, true, false, {{"鱼", 2}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 2, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_scenario(
            entries,
            [](const std::string& name, int) { return name == "焕彩鱼汤"; },
            cancels, confirms);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirms, 0);
        EXPECT_EQ(cancels, 1);
        EXPECT_EQ(res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(res.recipes_attempted, 2);
        EXPECT_EQ(res.dishes_completed, 2);
        EXPECT_TRUE(res.cooked_counts.find("radiant_soup") == res.cooked_counts.end());
        EXPECT_EQ(res.cooked_counts.at("tomato_egg"), 2);
    }

    // 场景 B：第 1 道菜先安全完成 1 轮，第 2 轮触发 radiant_confirm_modal -> 保留第 1 轮统计并续做第 2 道菜
    {
        int cancels = 0, confirms = 0;
        const std::vector<petit::CookingPlanEntry> entries{
            {"radiant_soup", "焕彩鱼汤", "pot", "simple", 2, false, true, false, {{"鱼", 2}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 1, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_scenario(
            entries,
            [](const std::string& name, int start_idx) { return name == "焕彩鱼汤" && start_idx >= 2; },
            cancels, confirms);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirms, 0);
        EXPECT_EQ(cancels, 1);
        EXPECT_EQ(res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(res.recipes_attempted, 2);
        EXPECT_EQ(res.dishes_completed, 2);
        EXPECT_EQ(res.cooked_counts.at("radiant_soup"), 1);
        EXPECT_EQ(res.cooked_counts.at("tomato_egg"), 1);
        EXPECT_EQ(res.consumed_ingredients.at("鱼"), 2);
        EXPECT_EQ(res.consumed_ingredients.at("番茄"), 2);
    }

    // 场景 C：连续 3 道菜触发 radiant_confirm_modal -> 命中品质/焕彩上限保护正常结束 (ok == true)
    {
        int cancels = 0, confirms = 0;
        const std::vector<petit::CookingPlanEntry> entries{
            {"rad_1", "焕彩鱼汤一", "pot", "simple", 1, false, true, false, {{"鱼", 1}}, {}, {}},
            {"rad_2", "焕彩鱼汤二", "pot", "simple", 1, false, true, false, {{"鱼", 1}}, {}, {}},
            {"rad_3", "焕彩鱼汤三", "pot", "simple", 1, false, true, false, {{"鱼", 1}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 1, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_scenario(
            entries,
            [](const std::string& name, int) { return name != "番茄炒蛋"; },
            cancels, confirms);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirms, 0);
        EXPECT_EQ(cancels, 3);
        EXPECT_EQ(res.recipes_attempted, 3);
        EXPECT_EQ(res.dishes_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
    }
}

// ---- 禁用物品：结束原因分类、JSON 三态解析与规划器前置过滤 ----
PETIT_TEST(ExcludedItems_ClassificationTriStateParsingAndPreFilter) {
    // 1. classify_cook_stop_reason 与 is_quality_cap_stop 契约校验
    EXPECT_TRUE(petit::classify_cook_stop_reason("excluded_item_slot") == petit::CookPlanOutcome::Skipped);
    EXPECT_TRUE(petit::is_quality_cap_stop("excluded_item_slot"));
    EXPECT_TRUE(petit::classify_cook_stop_reason("excluded_item_model_unavailable") == petit::CookPlanOutcome::Failed);
    EXPECT_FALSE(petit::is_quality_cap_stop("excluded_item_model_unavailable"));

    // 2. parse_cooking_plan_json 三态解析（显式非空 / 显式空数组 / 省略 / 驼峰别名）
    {
        const auto p_nonempty = petit::parse_cooking_plan_json(
            R"({"excluded_items": ["30161", " 41001 ", "30161"], "entries": [{"recipe_id": "时鱼汤", "rounds": 1}]})");
        EXPECT_TRUE(p_nonempty.ok());
        EXPECT_TRUE(p_nonempty.value.has_excluded_items);
        EXPECT_EQ(p_nonempty.value.excluded_items.size(), std::size_t{2});
        EXPECT_EQ(p_nonempty.value.excluded_items[0], std::string("30161"));
        EXPECT_EQ(p_nonempty.value.excluded_items[1], std::string("41001"));

        const auto p_explicit_empty = petit::parse_cooking_plan_json(
            R"({"excludedItems": [], "entries": [{"recipe_id": "时鱼汤", "rounds": 1}]})");
        EXPECT_TRUE(p_explicit_empty.ok());
        EXPECT_TRUE(p_explicit_empty.value.has_excluded_items);
        EXPECT_TRUE(p_explicit_empty.value.excluded_items.empty());

        const auto p_omitted = petit::parse_cooking_plan_json(
            R"({"entries": [{"recipe_id": "时鱼汤", "rounds": 1}]})");
        EXPECT_TRUE(p_omitted.ok());
        EXPECT_FALSE(p_omitted.value.has_excluded_items);
        EXPECT_TRUE(p_omitted.value.excluded_items.empty());
    }

    // 3. select_next_planned_recipe 前置跳过显式依赖禁用食材的条目，顺延选中安全菜谱
    {
        petit::CookingPlanSpec spec{};
        spec.excluded_items = {"苹果"};
        petit::CookingPlanEntry blocked_entry{};
        blocked_entry.recipe_id = "apple_pie";
        blocked_entry.recipe_name = "苹果派";
        blocked_entry.target_count = 1;
        blocked_entry.ingredients = {{"苹果", 2}};
        petit::CookingPlanEntry safe_entry{};
        safe_entry.recipe_id = "tomato_egg";
        safe_entry.recipe_name = "番茄炒蛋";
        safe_entry.target_count = 2;
        safe_entry.ingredients = {{"番茄", 1}};
        spec.entries = {blocked_entry, safe_entry};

        petit::CookingInventorySnapshot inv{};
        inv.recognized = true;
        inv.ingredient_counts = {{"苹果", 10}, {"番茄", 10}};
        const auto choice = petit::select_next_planned_recipe(spec, inv, {}, {});
        EXPECT_TRUE(choice.has_value());
        EXPECT_EQ(choice->recipe_id, std::string("tomato_egg"));
    }

    // 4. P2-3：数字 ID 禁用规则 ["30161"] + 混合槽位 [["苹果", "番茄"]]：
    //    不把苹果库存计入可用量（仅计番茄 3 份），且纯禁用单品槽位被 select_next_planned_recipe 正确过滤
    {
        petit::CookingPlanSpec spec{};
        spec.excluded_items = {"30161"};

        petit::CookingPlanEntry only_apple{};
        only_apple.recipe_id = "only_apple";
        only_apple.recipe_name = "纯苹果汁";
        only_apple.target_count = 5;
        only_apple.slot_materials = {{"苹果"}};

        petit::CookingPlanEntry mixed_dish{};
        mixed_dish.recipe_id = "mixed_salad";
        mixed_dish.recipe_name = "果蔬拼盘";
        mixed_dish.target_count = 10;
        mixed_dish.slot_materials = {{"苹果", "番茄"}};

        spec.entries = {only_apple, mixed_dish};

        petit::CookingInventorySnapshot inv{};
        inv.recognized = true;
        inv.ingredient_counts = {{"苹果", 10}, {"番茄", 3}};
        inv.name_to_material_id = {{"苹果", "30161"}, {"番茄", "30162"}};

        const auto choice = petit::select_next_planned_recipe(spec, inv, {}, {});
        EXPECT_TRUE(choice.has_value());
        EXPECT_EQ(choice->recipe_id, std::string("mixed_salad"));
        EXPECT_EQ(choice->batch_count, 3); // 排除被 30161 禁用的 10 份苹果，仅计番茄 3 份
    }
}

// ---- 禁用物品 2b 端到端：0 产出跳过 / 半途命中保留统计 / 连拦 3 道停机 / 前置告警 / 模型不可用失败 ----
PETIT_TEST(ExcludedItems_Plan2bSkipReportContinueAndFailClosedEndToEnd) {
    petit::ResourceResolver resolver(locate_resource_dir(), {});
    petit::MobileCookingVision real_vision{};
    EXPECT_TRUE(real_vision.load_from_resolver(resolver).ok());
    const auto start_path = resolver.resolve_image("exploration/cook_start_btn.png");
    EXPECT_TRUE(start_path.has_value());
    const auto start_img = petit::load_png_file(*start_path);
    EXPECT_TRUE(start_img.ok());

    petit::Image menu_frame(1280, 720, petit::PixelFormat::BGR24, 28);
    blit_bgr_image(menu_frame, start_img.value, 1052, 632);
    draw_white_cook_slot(menu_frame, 1194.5, 316.5);
    draw_white_cook_slot(menu_frame, 1194.5, 423.5);
    const petit::Image cooking_frame(1280, 720, petit::PixelFormat::BGR24, 18);

    auto make_bank = []() {
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(
                        build_plan_test_bpbk({plan_basis_128(0), plan_basis_128(1), plan_basis_128(2)}))
                        .ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [
                {"id": 41001, "n": "鲤鱼", "t": "Creatures", "c": 0},
                {"id": 41002, "n": "草鱼", "t": "Creatures", "c": 0},
                {"id": 30161, "n": "苹果", "t": "Consumables", "c": 0}
            ],
            "ingredient_tokens": {
                "apple": ["苹果"],
                "any_fish": ["鲤鱼", "草鱼"]
            }
        })").ok());
        return bank;
    };

    auto run_excluded_scenario =
        [&](const std::vector<petit::CookingPlanEntry>& entries,
            const std::vector<std::string>& excluded_items,
            std::function<int(const std::string& recipe_name, int round_done_for_recipe)> class_for_slot,
            std::vector<std::string>& logs_out) {
            PlanFakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            std::string selected_recipe;
            std::map<std::string, int> starts_by_recipe;
            int cooking_frames_left = 0;

            struct ExPlanScreen final : petit::IFrameSource {
                const petit::Image* menu = nullptr;
                const petit::Image* cooking = nullptr;
                int* cooking_left = nullptr;
                petit::Result<petit::Image> capture() override {
                    if (*cooking_left > 0) {
                        --(*cooking_left);
                        return petit::Result<petit::Image>::success(cooking->clone());
                    }
                    return petit::Result<petit::Image>::success(menu->clone());
                }
            } screen;
            screen.menu = &menu_frame;
            screen.cooking = &cooking_frame;
            screen.cooking_left = &cooking_frames_left;

            struct ExPlanTouch final : petit::ITouchBackend {
                const std::vector<petit::CookingPlanEntry>* entries = nullptr;
                std::string* selected = nullptr;
                std::map<std::string, int>* starts = nullptr;
                int* cooking_left = nullptr;
                bool touch_down(int, int, int, int) override { return true; }
                bool touch_move(int, int, int, int) override { return true; }
                bool touch_up(int) override { return true; }
                bool click(int x, int y, int, int) override {
                    if (x >= 1052 && x <= 1232 && y >= 632 && y <= 674) {
                        ++((*starts)[*selected]);
                        *cooking_left = 2;
                        return true;
                    }
                    for (std::size_t i = 0; i < entries->size(); ++i) {
                        const int ry = 180 + static_cast<int>(i) * 60;
                        if (x >= 80 && x <= 300 && y >= ry && y <= ry + 40) {
                            *selected = (*entries)[i].recipe_name;
                            return true;
                        }
                    }
                    return true;
                }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
            } touch_backend;
            touch_backend.entries = &entries;
            touch_backend.selected = &selected_recipe;
            touch_backend.starts = &starts_by_recipe;
            touch_backend.cooking_left = &cooking_frames_left;
            petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

            struct ExPlanOcr final : petit::IOcrProvider {
                const std::vector<petit::CookingPlanEntry>* entries = nullptr;
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (roi.x > 600) return {};
                    std::vector<petit::OcrHit> out;
                    for (std::size_t i = 0; i < entries->size(); ++i) {
                        const int ry = 180 + static_cast<int>(i) * 60;
                        out.push_back({(*entries)[i].recipe_name, petit::Rect{100, ry, 140, 30}, 0.98});
                    }
                    return out;
                }
            } ocr;
            ocr.entries = &entries;

            petit::CoastalAiBundle bundle{};
            bundle.backpack_item_ai.set_bank(make_bank());
            bundle.backpack_item_ai.set_infer_hook_for_test(
                [&](const float*, std::vector<float>& emb, std::vector<float>& q,
                    std::vector<float>& st, std::string&) {
                    const int done = starts_by_recipe[selected_recipe];
                    const int cls = class_for_slot(selected_recipe, done);
                    emb.assign(128, 0.0f);
                    emb[static_cast<std::size_t>(cls)] = 1.0f;
                    q = {3.0f, 0.0f, 0.0f, 0.0f, -5.0f};
                    st = {-5.0f, -5.0f, -5.0f, -5.0f};
                    return true;
                });

            petit::TaskContext ctx{};
            ctx.frames = &screen;
            ctx.touch = &touch_guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;
            ctx.resolver = &resolver;
            ctx.coastal_ai = &bundle;
            ctx.log = [&](std::string_view line) { logs_out.emplace_back(line); };

            petit::AutoCookTaskConfig cfg{};
            cfg.max_quality = petit::CookMaxQuality::Gold;
            cfg.auto_max_batch = false;
            cfg.settle_s = 0.0;
            cfg.double_check_s = 0.0;
            cfg.poll_s = 0.01;
            cfg.stage2_poll_s = 0.01;
            cfg.start_wait_s = 0.5;
            cfg.post_click_timeout_s = 2.0;
            cfg.round_clear_timeout_s = 5.0;

            petit::CookingPlanSpec spec{};
            spec.fallback_to_selected = false;
            spec.excluded_items = excluded_items;
            spec.has_excluded_items = !excluded_items.empty();
            spec.entries = entries;
            return petit::run_cooking_plan(ctx, spec, cfg, &real_vision);
        };

    // 场景 A：菜谱 A 0 产出即命中禁用物品 41001(鲤鱼) -> 告警跳过并顺利完成菜谱 B
    {
        std::vector<std::string> logs;
        const std::vector<petit::CookingPlanEntry> entries{
            {"fish_soup", "时鱼汤", "pot", "simple", 2, false, true, false, {{"鱼", 2}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 2, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_excluded_scenario(
            entries, {"41001"},
            [](const std::string& name, int) { return (name == "时鱼汤") ? 0 : 1; },
            logs);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(res.recipes_attempted, 2);
        EXPECT_EQ(res.dishes_completed, 2);
        EXPECT_TRUE(res.cooked_counts.find("fish_soup") == res.cooked_counts.end());
        EXPECT_EQ(res.cooked_counts.at("tomato_egg"), 2);
        const bool has_skip_log = std::any_of(logs.begin(), logs.end(), [](const std::string& l) {
            return l.find("时鱼汤") != std::string::npos &&
                   l.find("鲤鱼") != std::string::npos &&
                   l.find("41001") != std::string::npos;
        });
        EXPECT_TRUE(has_skip_log);
    }

    // 场景 B：菜谱 A 先安全做完 1 轮（草鱼 41002），第 2 轮切到禁用物品 41001(鲤鱼) -> 保留第 1 轮统计并续做菜谱 B
    {
        std::vector<std::string> logs;
        const std::vector<petit::CookingPlanEntry> entries{
            {"fish_soup", "时鱼汤", "pot", "simple", 2, false, true, false, {{"鱼", 2}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 1, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_excluded_scenario(
            entries, {"41001"},
            [](const std::string& name, int done) {
                if (name == "时鱼汤" && done >= 1) return 0; // 第 2 轮出现禁用鲤鱼
                return 1; // 草鱼（安全）
            },
            logs);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(res.recipes_attempted, 2);
        EXPECT_EQ(res.dishes_completed, 2);
        EXPECT_EQ(res.cooked_counts.at("fish_soup"), 1);
        EXPECT_EQ(res.cooked_counts.at("tomato_egg"), 1);
        EXPECT_EQ(res.consumed_ingredients.at("鱼"), 2);
        EXPECT_EQ(res.consumed_ingredients.at("番茄"), 2);
    }

    // 场景 C：连续 3 道菜命中 excluded_item_slot -> 触发上限保护安全停机，不继续空转第 4 道
    {
        std::vector<std::string> logs;
        const std::vector<petit::CookingPlanEntry> entries{
            {"dish_1", "禁用鱼汤一", "pot", "simple", 1, false, true, false, {{"鱼", 1}}, {}, {}},
            {"dish_2", "禁用鱼汤二", "pot", "simple", 1, false, true, false, {{"鱼", 1}}, {}, {}},
            {"dish_3", "禁用鱼汤三", "pot", "simple", 1, false, true, false, {{"鱼", 1}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 1, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_excluded_scenario(
            entries, {"41001"},
            [](const std::string& name, int) { return (name == "番茄炒蛋") ? 1 : 0; },
            logs);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("excluded_item_slot"));
        EXPECT_EQ(res.recipes_attempted, 3);
        EXPECT_EQ(res.dishes_completed, 0);
    }

    // 场景 D：计划条目显式依赖被禁用食材（苹果 30161）-> 规划期前置跳过并打印告警，直接完成菜谱 B
    {
        std::vector<std::string> logs;
        const std::vector<petit::CookingPlanEntry> entries{
            {"apple_pie", "苹果派", "oven", "simple", 1, false, true, false, {{"苹果", 2}}, {}, {}},
            {"tomato_egg", "番茄炒蛋", "pot", "simple", 1, false, true, false, {{"番茄", 2}}, {}, {}},
        };
        const auto res = run_excluded_scenario(
            entries, {"30161"},
            [](const std::string&, int) { return 1; },
            logs);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(res.recipes_attempted, 1);
        EXPECT_EQ(res.dishes_completed, 1);
        EXPECT_EQ(res.cooked_counts.at("tomato_egg"), 1);
        const bool has_prefilter_warn = std::any_of(logs.begin(), logs.end(), [](const std::string& l) {
            return l.find("苹果派") != std::string::npos && l.find("前置跳过") != std::string::npos;
        });
        EXPECT_TRUE(has_prefilter_warn);
    }

    // 场景 E：配置非空 excluded_items 但模型未就绪（nullptr / 已熔断）-> run_cooking_plan 立即 Failed 停机
    {
        PlanFakeClock clock;
        PlanFakeTouch touch_backend;
        petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        PlanFakeScreen screen;
        screen.menu_frame = menu_frame;
        screen.cooking_frame = cooking_frame;
        PlanFakeOcr ocr;
        ocr.list_boxes = {{"番茄炒蛋", petit::Rect{100, 180, 140, 30}, 0.98}};

        petit::TaskContext ctx{};
        ctx.frames = &screen;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.coastal_ai = nullptr;

        petit::AutoCookTaskConfig cfg{};
        cfg.auto_max_batch = false;
        cfg.settle_s = 0.0;
        cfg.double_check_s = 0.0;
        cfg.poll_s = 0.01;

        petit::CookingPlanSpec spec{};
        spec.fallback_to_selected = false;
        spec.excluded_items = {"30161"};
        spec.has_excluded_items = true;
        spec.entries = {{"tomato_egg", "番茄炒蛋", "pot", "simple", 1, false, true, false, {{"番茄", 1}}, {}, {}}};

        const auto null_res = petit::run_cooking_plan(ctx, spec, cfg, &real_vision);
        EXPECT_FALSE(null_res.ok);
        EXPECT_EQ(null_res.stop_reason, std::string("excluded_item_model_unavailable"));
        EXPECT_EQ(null_res.recipes_attempted, 0);

        // P2-3：slot_bp 已处于 circuit_open() 熔断态时，run_cooking_plan 入口立即 Fail-Closed 停机
        {
            petit::CoastalAiBundle tripped_bundle{};
            tripped_bundle.backpack_item_ai.set_bank(make_bank());
            tripped_bundle.backpack_item_ai.set_infer_hook_for_test(
                [](const float*, std::vector<float>&, std::vector<float>&, std::vector<float>&, std::string& err) {
                    err = "plan_entry_circuit_trip";
                    return false;
                });
            for (int i = 0; i < petit::BackpackItemRecognizer::kCircuitBreakerThreshold; ++i) {
                (void)tripped_bundle.backpack_item_ai.extract_embedding(menu_frame.view(), petit::Rect{0, 0, 64, 64});
            }
            EXPECT_TRUE(tripped_bundle.backpack_item_ai.circuit_open());

            ctx.coastal_ai = &tripped_bundle;
            const auto tripped_res = petit::run_cooking_plan(ctx, spec, cfg, &real_vision);
            EXPECT_FALSE(tripped_res.ok);
            EXPECT_EQ(tripped_res.stop_reason, std::string("excluded_item_model_unavailable"));
            EXPECT_EQ(tripped_res.recipes_attempted, 0);
            ctx.coastal_ai = nullptr;
        }

        // run_auto_cooking_action 三态透传：
        // 1) 空计划 + 顶层 excluded_items + 无模型 -> Fail-Closed
        const auto top_action = petit::run_auto_cooking_action(
            ctx, R"({"mode":"auto_cook","excluded_items":["30161"]})", &real_vision, nullptr);
        EXPECT_FALSE(top_action.ok);
        EXPECT_EQ(top_action.stop_reason, std::string("excluded_item_model_unavailable"));

        // 2) 非空计划显式 excluded_items=[] 覆盖顶层 excluded_items -> 不触发模型不可用，正常执行完成
        touch_backend.start_btn_box = petit::Rect{1052, 632, start_img.value.width(), start_img.value.height()};
        touch_backend.on_start_click = [&]() { screen.cooking_frames_left = 2; };
        const std::string override_action_json = R"({
            "mode": "auto_cook",
            "auto_max_batch": false,
            "excluded_items": ["30161"],
            "cooking_plan": {
                "version": 1,
                "excluded_items": [],
                "fallback_to_selected": false,
                "entries": [{"recipe_id": "tomato_egg", "recipe_name": "番茄炒蛋", "rounds": 1}]
            }
        })";
        const auto override_res = petit::run_auto_cooking_action(
            ctx, override_action_json, &real_vision, nullptr);
        EXPECT_TRUE(override_res.ok);
        EXPECT_EQ(override_res.dishes_completed, 1);
    }

    // 场景 F（P2-1 + P2-3）：端到端 run_cooking_plan 通过 mat_meta/bank 解析数字 ID ["30161"]，
    // 混合槽位 [["苹果", "番茄"]] 在库存 苹果=10、番茄=2 且目标 5 份时，精确排除苹果库存，仅做 2 份即停
    {
        PlanFakeClock clock;
        PlanFakeTouch touch_backend;
        petit::TouchGuard touch_guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        PlanFakeScreen screen;
        screen.menu_frame = menu_frame;
        screen.cooking_frame = cooking_frame;
        int tomato_stock = 2;
        touch_backend.start_btn_box = petit::Rect{1052, 632, start_img.value.width(), start_img.value.height()};
        touch_backend.on_start_click = [&]() {
            if (tomato_stock > 0) --tomato_stock;
            screen.cooking_frames_left = 2;
        };

        struct MixedStockOcr final : petit::IOcrProvider {
            int* tomato = nullptr;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (roi.x > 600) {
                    return {
                        {"苹果 x10", petit::Rect{880, 190, 120, 28}, 0.96},
                        {"番茄 x" + std::to_string(*tomato), petit::Rect{880, 230, 120, 28}, 0.96},
                    };
                }
                return {{"果蔬拼盘", petit::Rect{100, 180, 140, 30}, 0.98}};
            }
        } ocr;
        ocr.tomato = &tomato_stock;

        petit::CoastalAiBundle bundle{};
        bundle.backpack_item_ai.set_bank(make_bank());
        bundle.backpack_item_ai.set_infer_hook_for_test(
            [](const float*, std::vector<float>& emb, std::vector<float>& q,
               std::vector<float>& st, std::string&) {
                emb.assign(128, 0.0f);
                emb[1] = 1.0f; // 安全非禁用物品（草鱼 41002）
                q = {3.0f, 0.0f, 0.0f, 0.0f, -5.0f};
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        petit::TaskContext ctx{};
        ctx.frames = &screen;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.coastal_ai = &bundle;

        petit::AutoCookTaskConfig cfg{};
        cfg.auto_max_batch = false;
        cfg.settle_s = 0.0;
        cfg.double_check_s = 0.0;
        cfg.poll_s = 0.01;
        cfg.stage2_poll_s = 0.01;
        cfg.start_wait_s = 0.5;
        cfg.post_click_timeout_s = 2.0;
        cfg.round_clear_timeout_s = 5.0;

        petit::CookingPlanSpec spec{};
        spec.fallback_to_selected = false;
        spec.excluded_items = {"30161"};
        spec.has_excluded_items = true;
        petit::CookingPlanEntry mixed{};
        mixed.recipe_id = "mixed_salad";
        mixed.recipe_name = "果蔬拼盘";
        mixed.appliance = "pot";
        mixed.category = "simple";
        mixed.target_count = 5;
        mixed.slot_materials = {{"苹果", "番茄"}};
        spec.entries = {mixed};

        const auto mixed_res = petit::run_cooking_plan(ctx, spec, cfg, &real_vision);
        EXPECT_TRUE(mixed_res.ok);
        EXPECT_EQ(mixed_res.stop_reason, std::string("plan_completed"));
        EXPECT_EQ(mixed_res.rounds_completed, 2);
        EXPECT_EQ(mixed_res.dishes_completed, 2);
    }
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
