#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/backpack_scan.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/cooking_task.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/value_cook.hpp"

namespace fs = std::filesystem;

namespace {

using petit::CookMaxQuality;
using petit::IngredientTierTable;
using petit::ResourceResolver;
using petit::TaskContext;
using petit::ValueCookConfig;
using petit::ValueCookPantrySpec;
using petit::ValueUnit;
using petit::build_value_cook_schedule;
using petit::filter_allowed_by_tier;
using petit::format_value_combo_summary;
using petit::format_value_cook_signed_tenths;
using petit::kValueCookLeastBest;
using petit::kValueCookLeastEven;
using petit::kValueCookLeastGood;
using petit::load_ingredient_tiers_from_resolver;
using petit::load_ingredient_tiers_json;
using petit::parse_json;
using petit::pick_best_value_combo;
using petit::run_value_cook_task;
using petit::validate_value_cook_config;
using petit::value_cook_alone_for_refill;
using petit::value_cook_only_choice;
using petit::value_cook_perfect_sale;
using petit::value_cook_portions;
using petit::value_cook_rounding_tenths;
using petit::value_cook_stays_in_several;

fs::path repo_resource_dir() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path("resource/resource");
#endif
}

const ValueUnit kGrass{14, "草鱼", 1, 1, 0};
const ValueUnit kTilapia{14, "罗非鱼", 1, 1, 0};
const ValueUnit kSalmon{14, "鲑鱼", 1, 1, 0};
const ValueUnit kBlack{16, "青鱼", 1, 1, 0};
const ValueUnit kBlack2{18, "青鱼", 2, 1, 0};
const ValueUnit kCrucian{17, "鲫鱼", 1, 1, 0};

std::vector<ValueUnit> sorted_units(std::vector<ValueUnit> units) {
    std::sort(units.begin(), units.end());
    return units;
}

int solve_two_slot_dp_opt(const std::vector<ValueUnit>& fish,
                          const std::vector<std::vector<ValueUnit>>& slots,
                          const std::vector<int>& counts,
                          int least,
                          bool allow_twice) {
    const std::size_t n = fish.size();
    std::set<ValueUnit> slot0(slots[0].begin(), slots[0].end());
    std::set<ValueUnit> slot1(slots[1].begin(), slots[1].end());

    struct PairMove {
        std::size_t i;
        std::size_t j;
        int gain;
    };
    std::vector<PairMove> moves;
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i; j < n; ++j) {
            if (i == j && !allow_twice) {
                continue;
            }
            const bool fits =
                (slot0.count(fish[i]) != 0 && slot1.count(fish[j]) != 0) ||
                (slot0.count(fish[j]) != 0 && slot1.count(fish[i]) != 0);
            if (!fits) {
                continue;
            }
            const int r = value_cook_rounding_tenths(fish[i].price + fish[j].price);
            if (r >= least) {
                moves.push_back(PairMove{i, j, r});
            }
        }
    }

    // counts[k] in [0..3], n <= 5 -> 最多 4^5 = 1024 状态，直接按 2-bit 打包记忆化。
    const std::size_t total_states = std::size_t{1} << (2u * n);
    std::vector<int> memo(total_states, -1);

    auto encode = [&](const std::vector<int>& st) -> std::size_t {
        std::size_t mask = 0;
        for (std::size_t k = 0; k < n; ++k) {
            mask |= (static_cast<std::size_t>(st[k]) << (2u * k));
        }
        return mask;
    };

    std::function<int(std::vector<int>&)> dfs = [&](std::vector<int>& st) -> int {
        const std::size_t key = encode(st);
        if (memo[key] >= 0) {
            return memo[key];
        }
        int best_gain = 0;
        for (const auto& m : moves) {
            if (m.i == m.j) {
                if (st[m.i] < 2) continue;
                st[m.i] -= 2;
                const int cand = m.gain + dfs(st);
                st[m.i] += 2;
                if (cand > best_gain) best_gain = cand;
            } else {
                if (st[m.i] < 1 || st[m.j] < 1) continue;
                --st[m.i];
                --st[m.j];
                const int cand = m.gain + dfs(st);
                ++st[m.i];
                ++st[m.j];
                if (cand > best_gain) best_gain = cand;
            }
        }
        memo[key] = best_gain;
        return best_gain;
    };

    std::vector<int> init = counts;
    return dfs(init);
}

// 1) sale/rounding 精确值与 mod 5 周期性（0..200）
PETIT_TEST(value_cook_01_sale_rounding_and_mod5_periodicity) {
    const std::array<int, 5> totals{28, 29, 30, 31, 32};
    const std::array<int, 5> expected_sales{34, 35, 36, 37, 38};
    const std::array<int, 5> expected_roundings{4, 2, 0, -2, -4};
    for (std::size_t i = 0; i < totals.size(); ++i) {
        EXPECT_EQ(value_cook_perfect_sale(totals[i]), expected_sales[i]);
        EXPECT_EQ(value_cook_rounding_tenths(totals[i]), expected_roundings[i]);
    }
    for (int total = 0; total <= 200; ++total) {
        EXPECT_EQ(value_cook_rounding_tenths(total), value_cook_rounding_tenths(total + 5));
    }
    EXPECT_EQ(format_value_cook_signed_tenths(4), std::string("+0.4"));
    EXPECT_EQ(format_value_cook_signed_tenths(2), std::string("+0.2"));
    EXPECT_EQ(format_value_cook_signed_tenths(0), std::string("0"));
    EXPECT_EQ(format_value_cook_signed_tenths(-2), std::string("-0.2"));
    EXPECT_EQ(format_value_cook_signed_tenths(-4), std::string("-0.4"));
    EXPECT_EQ(format_value_cook_signed_tenths(88), std::string("+8.8"));
}

// 2) 最优凑整优先、满轮优先于不满一轮、least 阈值过滤、limit 上限截断
PETIT_TEST(value_cook_02_best_rounding_full_round_least_and_limit) {
    const ValueUnit tiger{18, "水虎鱼", 2, 1, 0};
    const std::vector<ValueUnit> fish{kGrass, kTilapia, kBlack, kCrucian, tiger};
    const std::map<ValueUnit, int> stock{
        {kGrass, 4},
        {kTilapia, 9},
        {kBlack, 30},
        {kCrucian, 12},
        {tiger, 7},
    };
    const auto plan = build_value_cook_schedule({fish, fish}, stock, kValueCookLeastGood);
    EXPECT_EQ(plan.size(), std::size_t{3});
    EXPECT_EQ(plan[0].total_price(), 33);
    EXPECT_EQ(plan[0].rounding(), 4);
    EXPECT_EQ(plan[0].portions, 12);
    EXPECT_EQ(plan[1].total_price(), 28);
    EXPECT_EQ(plan[1].rounding(), 4);
    EXPECT_EQ(plan[1].portions, 4);
    EXPECT_EQ(plan[2].total_price(), 34);
    EXPECT_EQ(plan[2].rounding(), 2);
    EXPECT_EQ(plan[2].portions, 7);

    const auto best_only = build_value_cook_schedule({fish, fish}, stock, kValueCookLeastBest);
    EXPECT_EQ(best_only.size(), std::size_t{2});
    EXPECT_EQ(best_only[0], plan[0]);
    EXPECT_EQ(best_only[1], plan[1]);

    const auto capped = build_value_cook_schedule({fish, fish}, stock, kValueCookLeastGood, {}, 14);
    EXPECT_EQ(capped.size(), std::size_t{2});
    EXPECT_EQ(capped[0].portions, 12);
    EXPECT_EQ(capped[1].portions, 2);

    // 独立验证不满一轮（4 份）让位于满一轮（5 份），以及 value_cook_portions 多格共享平分与 even(0) 阈值
    const std::vector<ValueUnit> four_fish{kGrass, kTilapia, kBlack, kCrucian};
    const std::map<ValueUnit, int> sub_stock{
        {kGrass, 4}, {kTilapia, 4}, {kBlack, 5}, {kCrucian, 5}};
    const auto pick = pick_best_value_combo({four_fish, four_fish}, sub_stock, kValueCookLeastBest);
    EXPECT_TRUE(pick.has_value());
    EXPECT_EQ(pick->total_price(), 33);
    EXPECT_EQ(value_cook_portions({kGrass, kGrass}, {{kGrass, 9}}), 4);
    const auto even_pick = pick_best_value_combo(
        {{kGrass, kBlack}, {kGrass, kBlack}}, {{kGrass, 5}, {kBlack, 5}}, kValueCookLeastEven);
    EXPECT_TRUE(even_pick.has_value());
    EXPECT_EQ(even_pick->rounding(), 0);
}

// 3) 有星级鱼类严禁同种入两格（含 1★ + 2★ 不同星级）
PETIT_TEST(value_cook_03_fish_never_paired_with_itself_across_stars) {
    const std::vector<ValueUnit> fish{kGrass, kBlack, kBlack2};
    const std::map<ValueUnit, int> stock{{kGrass, 99}, {kBlack, 99}, {kBlack2, 99}};
    const auto empty_plan = build_value_cook_schedule({fish, fish}, stock, kValueCookLeastGood);
    EXPECT_TRUE(empty_plan.empty());

    const ValueUnit other{18, "水虎鱼", 2, 1, 0};
    const std::vector<ValueUnit> fish_more{kGrass, kBlack, kBlack2, other};
    const std::map<ValueUnit, int> stock2{{kBlack, 99}, {kBlack2, 99}, {other, 10}};
    const auto pick = pick_best_value_combo({fish_more, fish_more}, stock2, kValueCookLeastGood);
    EXPECT_TRUE(pick.has_value());
    EXPECT_EQ(pick->key(), sorted_units({kBlack, other}));
    EXPECT_EQ(pick->portions, 10);
}

// 4) only_choice：珍蟹腌笃鲜两格唯一可选「竹笋」允许共享
PETIT_TEST(value_cook_04_only_choice_shares_sole_ingredient) {
    const auto sole = value_cook_only_choice({{"竹笋"}, {"青蟹", "花蟹"}, {"竹笋", "竹笋"}});
    EXPECT_EQ(sole, (std::set<std::string>{"竹笋"}));

    const auto not_sole = value_cook_only_choice({{"竹笋"}, {"青蟹", "竹笋"}});
    EXPECT_TRUE(not_sole.empty());

    const ValueUnit shoot{9, "竹笋", 0, 1, 0};
    const ValueUnit crab{15, "青蟹", 1, 1, 0};
    const ValueUnit crab2{20, "青蟹", 2, 1, 0};
    const std::vector<std::vector<ValueUnit>> slots{{shoot}, {crab, crab2}, {shoot}};
    const std::map<ValueUnit, int> stock{{shoot, 21}, {crab, 4}, {crab2, 30}};

    EXPECT_TRUE(build_value_cook_schedule(slots, stock, kValueCookLeastBest).empty());

    const auto plan = build_value_cook_schedule(slots, stock, kValueCookLeastBest, {"竹笋"});
    EXPECT_EQ(plan.size(), std::size_t{1});
    EXPECT_EQ(plan[0].units, (std::vector<ValueUnit>{shoot, crab2, shoot}));
    EXPECT_EQ(plan[0].portions, 10);
}

// 5) PR #1879：stays_in_several 无星级水果先异种 (李子,芒果) 再同种 (芒果,芒果) 再 (苹果,苹果)，及 alone_for_refill
PETIT_TEST(value_cook_05_pr1879_starless_stays_in_several_and_alone_for_refill) {
    EXPECT_TRUE(value_cook_stays_in_several(false));
    EXPECT_FALSE(value_cook_stays_in_several(true));

    EXPECT_TRUE(value_cook_alone_for_refill({0}, "草鱼", {{"草鱼", "芒果"}, {"芒果"}}));
    EXPECT_FALSE(value_cook_alone_for_refill({0}, "草鱼", {{"草鱼"}, {"芒果", "草鱼"}}));
    EXPECT_FALSE(value_cook_alone_for_refill({0}, "草鱼", {}));
    EXPECT_TRUE(value_cook_alone_for_refill({0, 1}, "芒果", {{"芒果"}, {"芒果"}, {"草鱼"}}));
    EXPECT_FALSE(value_cook_alone_for_refill({0, 1}, "芒果", {{"芒果"}, {"芒果"}, {"草鱼", "芒果"}}));

    const ValueUnit mango{2, "芒果", 0, 1, 0};
    const ValueUnit plum{2, "李子", 0, 1, 0};
    const ValueUnit apple{2, "苹果", 0, 2, 0};
    const std::vector<ValueUnit> fruit{mango, plum, apple};
    const std::map<ValueUnit, int> stock{{mango, 100}, {plum, 30}, {apple, 41}};
    const std::set<std::string> twice{"芒果", "李子", "苹果"};

    const auto plan = build_value_cook_schedule({fruit, fruit}, stock, kValueCookLeastGood, twice);
    EXPECT_EQ(plan.size(), std::size_t{3});
    EXPECT_EQ(plan[0].key(), sorted_units({plum, mango}));
    EXPECT_EQ(plan[0].portions, 30);
    EXPECT_EQ(plan[1].key(), (std::vector<ValueUnit>{mango, mango}));
    EXPECT_EQ(plan[1].portions, 35);
    EXPECT_EQ(plan[2].key(), (std::vector<ValueUnit>{apple, apple}));
    EXPECT_EQ(plan[2].portions, 20);

    // 低档食材同种双格优先于拉入高档食材异种配对
    const auto easy_double = pick_best_value_combo(
        {fruit, fruit}, {{mango, 20}, {apple, 20}}, kValueCookLeastGood, {"芒果"});
    EXPECT_TRUE(easy_double.has_value());
    EXPECT_EQ(easy_double->key(), (std::vector<ValueUnit>{mango, mango}));

    // 凑整仅 +0.2，要求 +0.4 时为空
    const auto none_best = pick_best_value_combo(
        {fruit, fruit}, stock, kValueCookLeastBest, twice);
    EXPECT_FALSE(none_best.has_value());
}

// 6) _room 防落单：三种等量鱼 (100,100,100) 拆成 3 组共 150 份；稀有鱼不拖累易得鱼
PETIT_TEST(value_cook_06_room_anti_orphan_and_rare_non_waiting) {
    const std::vector<ValueUnit> fish{kGrass, kTilapia, kSalmon};

    const auto plan_uneven = build_value_cook_schedule(
        {fish, fish}, {{kGrass, 300}, {kTilapia, 40}, {kSalmon, 280}}, kValueCookLeastBest);
    EXPECT_FALSE(plan_uneven.empty());
    EXPECT_EQ(plan_uneven[0].key(), sorted_units({kGrass, kSalmon}));
    int total_uneven = 0;
    for (const auto& c : plan_uneven) total_uneven += c.portions;
    EXPECT_EQ(total_uneven, 310);

    const auto plan_equal = build_value_cook_schedule(
        {fish, fish}, {{kGrass, 100}, {kTilapia, 100}, {kSalmon, 100}}, kValueCookLeastBest);
    EXPECT_EQ(plan_equal.size(), std::size_t{3});
    int total_equal = 0;
    for (const auto& c : plan_equal) total_equal += c.portions;
    EXPECT_EQ(total_equal, 150);

    const ValueUnit winter{14, "银鱼", 1, 4, 0};
    const std::vector<ValueUnit> fish_rare{kGrass, kTilapia, winter};
    const auto plan_rare = build_value_cook_schedule(
        {fish_rare, fish_rare}, {{kGrass, 300}, {kTilapia, 40}, {winter, 280}}, kValueCookLeastBest);
    EXPECT_EQ(plan_rare.size(), std::size_t{2});
    EXPECT_EQ(plan_rare[0].key(), sorted_units({kTilapia, kGrass}));
    EXPECT_EQ(plan_rare[0].portions, 40);
    EXPECT_EQ(plan_rare[1].key(), sorted_units({kGrass, winter}));
    EXPECT_EQ(plan_rare[1].portions, 260);
}

// 7) _seated 槽位对齐：已在槽位中的食材尽量留在原位，且绝不违背槽位准入约束
PETIT_TEST(value_cook_07_seated_preserves_current_slots) {
    const std::vector<ValueUnit> fish{kGrass, kTilapia, kSalmon};
    const std::map<ValueUnit, int> stock{{kGrass, 30}, {kTilapia, 50}, {kSalmon, 60}};

    const auto stay_left = pick_best_value_combo(
        {fish, fish}, stock, kValueCookLeastBest, {}, {kSalmon, kGrass});
    EXPECT_TRUE(stay_left.has_value());
    EXPECT_EQ(stay_left->units, (std::vector<ValueUnit>{kSalmon, kTilapia}));

    const auto stay_right = pick_best_value_combo(
        {fish, fish}, stock, kValueCookLeastBest, {}, {kGrass, kSalmon});
    EXPECT_TRUE(stay_right.has_value());
    EXPECT_EQ(stay_right->units, (std::vector<ValueUnit>{kTilapia, kSalmon}));

    const auto constrained = pick_best_value_combo(
        {{kGrass}, fish}, stock, kValueCookLeastBest, {}, {kTilapia, kGrass});
    EXPECT_TRUE(constrained.has_value());
    EXPECT_EQ(constrained->units, (std::vector<ValueUnit>{kGrass, kSalmon}));
}

// 8) narrower 窄槽保护：宽槽位让出窄槽位专属所需食材
PETIT_TEST(value_cook_08_narrower_slot_protection) {
    const ValueUnit river{16, "青鱼", 1, 1, 0};
    const ValueUnit sea{17, "弓纹刺盖鱼", 1, 1, 0};
    const ValueUnit both{17, "鲫鱼", 1, 1, 0};
    const std::map<ValueUnit, int> stock{{river, 10}, {sea, 10}, {both, 10}};

    const auto plan = build_value_cook_schedule(
        {{river, both}, {river, both, sea}}, stock, kValueCookLeastBest);
    EXPECT_EQ(plan.size(), std::size_t{1});
    EXPECT_EQ(plan[0].units, (std::vector<ValueUnit>{river, sea}));
    EXPECT_EQ(plan[0].portions, 10);
}

// 9) 分档优先级 + 凑整收益高于分档 + 单格被迫低档不连带放开他格 + filter_allowed_by_tier
PETIT_TEST(value_cook_09_tier_priority_rounding_beats_tier_and_forced_slot) {
    const ValueUnit plum{2, "李子", 0, 1, 0};
    const ValueUnit mango{2, "芒果", 0, 1, 0};
    const ValueUnit apple{2, "苹果", 0, 2, 0};
    const ValueUnit berry{2, "瘦小蓝莓", 0, 5, 0};
    const std::vector<ValueUnit> fruit{berry, apple, mango, plum};
    const std::map<ValueUnit, int> stock{
        {plum, 3}, {mango, 20}, {apple, 40}, {berry, 300}, {kBlack, 500}};

    const auto plan = build_value_cook_schedule({fruit, {kBlack}}, stock, kValueCookLeastBest);
    EXPECT_EQ(plan.size(), std::size_t{4});
    EXPECT_EQ(plan[0].units[0], mango);
    EXPECT_EQ(plan[0].portions, 20);
    EXPECT_EQ(plan[1].units[0], plum);
    EXPECT_EQ(plan[1].portions, 3);
    EXPECT_EQ(plan[2].units[0], apple);
    EXPECT_EQ(plan[2].portions, 40);
    EXPECT_EQ(plan[3].units[0], berry);
    EXPECT_EQ(plan[3].portions, 300);

    // 凑整收益高于档位：6 + 17 = 23 (+0.4) 优先于 2 + 17 = 19 (+0.2)
    const ValueUnit dear{6, "蓝莓", 0, 5, 0};
    const auto beat_tier = pick_best_value_combo(
        {{dear, plum}, {kCrucian}}, {{dear, 9}, {plum, 9}, {kCrucian, 9}}, kValueCookLeastGood);
    EXPECT_TRUE(beat_tier.has_value());
    EXPECT_EQ(beat_tier->units, (std::vector<ValueUnit>{dear, kCrucian}));
    EXPECT_EQ(beat_tier->rounding(), 4);

    // 组合稀有度由其中最难得的一格决定
    const ValueUnit winter{16, "写鲤", 1, 4, 0};
    const ValueUnit islet{16, "三色锦鲤", 1, 3, 0};
    const ValueUnit crop{2, "瘦小草莓", 0, 3, 0};
    const auto rarest_decides = pick_best_value_combo(
        {{plum, crop}, {winter, islet}},
        {{winter, 90}, {islet, 9}, {plum, 90}, {crop, 90}},
        kValueCookLeastBest);
    EXPECT_TRUE(rarest_decides.has_value());
    EXPECT_EQ(rarest_decides->units, (std::vector<ValueUnit>{plum, islet}));

    // 单格只收蓝莓（tier 5）不会连带放开第二格的写鲤（tier 4）
    const auto forced_slot = build_value_cook_schedule(
        {{berry}, {winter, kBlack}}, {{berry, 60}, {winter, 50}, {kBlack, 20}}, kValueCookLeastBest);
    EXPECT_EQ(forced_slot.size(), std::size_t{2});
    EXPECT_EQ(forced_slot[0].units[1], kBlack);
    EXPECT_EQ(forced_slot[0].portions, 20);
    EXPECT_EQ(forced_slot[1].units[1], winter);
    EXPECT_EQ(forced_slot[1].portions, 40);

    // filter_allowed_by_tier：正常过滤、被迫取最低档（forced=true）、商店无档位食材原样返回
    const auto tiers_res = load_ingredient_tiers_json(R"({
        "version": 1,
        "kinds": {
            "fruit": [
                {"id": "tree", "names": ["李子", "芒果"]},
                {"id": "islet_tree", "names": ["苹果"]},
                {"id": "limited", "names": ["瘦小蓝莓", "蓝莓"]}
            ]
        }
    })");
    EXPECT_TRUE(tiers_res.ok());
    const std::map<std::string, int> limits{{"fruit", 1}};

    const auto f_normal = filter_allowed_by_tier({"李子", "苹果", "蓝莓"}, tiers_res.value, limits);
    EXPECT_FALSE(f_normal.forced);
    EXPECT_EQ(f_normal.names, (std::vector<std::string>{"李子"}));

    const auto f_forced = filter_allowed_by_tier({"瘦小蓝莓", "蓝莓"}, tiers_res.value, limits);
    EXPECT_TRUE(f_forced.forced);
    EXPECT_EQ(f_forced.names, (std::vector<std::string>{"瘦小蓝莓", "蓝莓"}));

    const auto f_shop = filter_allowed_by_tier({"肉", "蛋", "奶"}, tiers_res.value, limits);
    EXPECT_FALSE(f_shop.forced);
    EXPECT_EQ(f_shop.names, (std::vector<std::string>{"肉", "蛋", "奶"}));
}

// 10) 商店购入食材「蛋」（卖 2 / 买 10）：跳过亏本组合、保留盈利组合并输出买价说明
PETIT_TEST(value_cook_10_shop_bought_profit_gate_and_summary) {
    const ValueUnit egg{2, "蛋", 0, 1, 10};
    std::vector<ValueUnit> cheap;
    cheap.reserve(12);
    for (int i = 0; i < 12; ++i) {
        cheap.push_back(ValueUnit{11 + 5 * (i % 5), "便宜" + std::to_string(i), 0, 1, 0});
    }
    const ValueUnit dear{41, "丰硕番茄", 0, 4, 0};

    std::vector<ValueUnit> slot1 = cheap;
    slot1.push_back(dear);
    std::map<ValueUnit, int> stock{{egg, 99}, {dear, 8}};
    for (const auto& u : cheap) stock[u] = 50;

    const auto plan = build_value_cook_schedule({{egg}, slot1}, stock, kValueCookLeastBest);
    EXPECT_EQ(plan.size(), std::size_t{1});
    EXPECT_EQ(plan[0].units, (std::vector<ValueUnit>{egg, dear}));
    EXPECT_EQ(plan[0].portions, 8);
    EXPECT_EQ(plan[0].sale() - plan[0].total_cost(), 1);
    EXPECT_EQ(format_value_combo_summary(plan[0]),
              std::string("蛋 + 丰硕番茄（2 + 41 = 43，卖 52，凑整 +0.4，蛋买来要 10，多赚 1）"));

    // 3 格场景：两格较贵食材合力覆盖蛋的买价成本
    std::vector<ValueUnit> fish;
    fish.reserve(13);
    for (int i = 0; i < 12; ++i) {
        fish.push_back(ValueUnit{3 + 5 * (i % 3), "小鱼" + std::to_string(i), 1, 1, 0});
    }
    fish.push_back(ValueUnit{28, "大鱼", 1, 1, 0});

    std::map<ValueUnit, int> stock3{{egg, 99}};
    for (const auto& u : cheap) stock3[u] = 50;
    for (const auto& u : fish) stock3[u] = 50;

    const auto profitable3 = pick_best_value_combo({{egg}, slot1, fish}, stock3, -4);
    EXPECT_TRUE(profitable3.has_value());
    EXPECT_TRUE(profitable3->sale() > profitable3->total_cost());

    // 仅有廉价食材时全部亏本，返回空
    const auto losing_only = pick_best_value_combo({{egg}, cheap}, stock, -4);
    EXPECT_FALSE(losing_only.has_value());
}

// 11) skipped 组合排除：依次跳过全部 3 组无序两两搭配后耗尽
PETIT_TEST(value_cook_11_skipped_combos_excluded) {
    const std::vector<ValueUnit> fish{kGrass, kTilapia, kSalmon};
    const std::map<ValueUnit, int> stock{{kGrass, 50}, {kTilapia, 50}, {kSalmon, 50}};

    std::set<std::vector<ValueUnit>> skip;
    while (true) {
        const auto combo = pick_best_value_combo({fish, fish}, stock, kValueCookLeastBest, {}, {}, skip);
        if (!combo.has_value()) {
            break;
        }
        const auto k = combo->key();
        EXPECT_TRUE(skip.count(k) == 0);
        skip.insert(k);
    }

    const std::set<std::vector<ValueUnit>> expected{
        sorted_units({kGrass, kTilapia}),
        sorted_units({kGrass, kSalmon}),
        sorted_units({kTilapia, kSalmon}),
    };
    EXPECT_EQ(skip, expected);
}

// 12) 两格小库存最优性对比（暴力记忆化 DP 上界，覆盖 twice=empty 与 twice=all）
PETIT_TEST(value_cook_12_two_slot_optimality_vs_dp) {
    std::mt19937 rng(11);
    constexpr int kBags = 150;
    const std::array<int, 3> least_choices{4, 2, 0};

    int total_evals = 0;
    int optimal_or_better = 0;

    for (int bag = 0; bag < kBags; ++bag) {
        const int n = 2 + static_cast<int>(rng() % 4u); // 2..5
        std::vector<ValueUnit> fish;
        fish.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            const int price = 1 + static_cast<int>(rng() % 39u); // 1..39
            fish.push_back(ValueUnit{price, "鱼" + std::to_string(i), 1, 1, 0});
        }

        const int cut = 1 + static_cast<int>(rng() % static_cast<unsigned>(n - 1));
        const std::vector<ValueUnit> prefix(fish.begin(), fish.begin() + cut);
        const std::vector<ValueUnit> suffix(fish.begin() + cut, fish.end());
        const unsigned layout = rng() % 3u;
        std::vector<std::vector<ValueUnit>> slots;
        if (layout == 0u) {
            slots = {fish, fish};
        } else if (layout == 1u) {
            slots = {fish, prefix};
        } else {
            slots = {prefix, suffix};
        }

        std::vector<int> tens(static_cast<std::size_t>(n), 0);
        std::map<ValueUnit, int> stock;
        for (int i = 0; i < n; ++i) {
            tens[static_cast<std::size_t>(i)] = static_cast<int>(rng() % 4u); // 0..3
            stock[fish[static_cast<std::size_t>(i)]] = 10 * tens[static_cast<std::size_t>(i)];
        }
        const int least = least_choices[rng() % 3u];

        std::set<std::string> all_names;
        for (const auto& u : fish) all_names.insert(u.name);

        for (int mode = 0; mode < 2; ++mode) {
            const bool allow_twice = (mode == 1);
            const std::set<std::string> twice = allow_twice ? all_names : std::set<std::string>{};

            const auto plan = build_value_cook_schedule(slots, stock, least, twice);

            // 严格验证库存守恒、凑整下限与同种入两格规则
            std::map<ValueUnit, int> used;
            int greedy_gain = 0;
            for (const auto& combo : plan) {
                EXPECT_EQ(combo.units.size(), std::size_t{2});
                EXPECT_TRUE(combo.portions > 0);
                EXPECT_TRUE(combo.rounding() >= least);
                if (!allow_twice) {
                    EXPECT_TRUE(combo.units[0].name != combo.units[1].name);
                }
                for (const auto& u : combo.units) {
                    used[u] += combo.portions;
                }
                greedy_gain += combo.rounding() * combo.portions;
            }
            for (int i = 0; i < n; ++i) {
                const auto& u = fish[static_cast<std::size_t>(i)];
                EXPECT_TRUE(used[u] <= 10 * tens[static_cast<std::size_t>(i)]);
            }

            const int dp_opt = 10 * solve_two_slot_dp_opt(fish, slots, tens, least, allow_twice);
            ++total_evals;
            if (greedy_gain >= dp_opt) {
                ++optimal_or_better;
            } else {
                // 上游统计约 0.2% 极小袋存在轻微次优，绝不允许大幅偏离
                EXPECT_TRUE(dp_opt - greedy_gain <= 40);
            }
        }
    }

    EXPECT_EQ(total_evals, kBags * 2);
    EXPECT_TRUE(optimal_or_better >= total_evals - 6);
}

// 13) 加载真实 resource/resource/data/ingredient_tiers.json 校验分档表完整性、配置解析与任务预览/闭合失败
PETIT_TEST(value_cook_13_real_ingredient_tiers_json_and_task_runtime) {
    const fs::path res_root = repo_resource_dir();
    const ResourceResolver resolver(res_root, {});
    const auto loaded = load_ingredient_tiers_from_resolver(&resolver);
    EXPECT_TRUE(loaded.ok());

    const IngredientTierTable& table = loaded.value;
    EXPECT_EQ(table.version, 1);
    EXPECT_EQ(table.by_kind.size(), std::size_t{4});

    const std::map<std::string, std::size_t> expected_kind_counts{
        {"fruit", 5},
        {"vegetable", 4},
        {"fish", 4},
        {"flower", 4},
    };
    std::size_t total_listed = 0;
    for (const auto& [kind, expected_n] : expected_kind_counts) {
        const auto it = table.by_kind.find(kind);
        EXPECT_TRUE(it != table.by_kind.end());
        const auto& steps = it->second;
        EXPECT_EQ(steps.size(), expected_n);
        std::set<std::string> seen_ids;
        for (std::size_t i = 0; i < steps.size(); ++i) {
            EXPECT_EQ(steps[i].kind, kind);
            EXPECT_EQ(steps[i].level, static_cast<int>(i + 1));
            EXPECT_TRUE(seen_ids.insert(steps[i].id).second);
            EXPECT_FALSE(steps[i].names.empty());
            total_listed += steps[i].names.size();
        }
    }
    EXPECT_EQ(total_listed, table.by_name.size());

    // 商店食材 肉/蛋/奶 不入分档表
    EXPECT_TRUE(table.find("肉") == nullptr);
    EXPECT_TRUE(table.find("蛋") == nullptr);
    EXPECT_TRUE(table.find("奶") == nullptr);

    // 抽样校验四类代表性条目
    const auto* plum = table.find("李子");
    EXPECT_TRUE(plum != nullptr);
    EXPECT_EQ(plum->kind, std::string("fruit"));
    EXPECT_EQ(plum->level, 1);
    EXPECT_EQ(plum->tier_name, std::string("tree"));

    const auto* blueberry = table.find("瘦小蓝莓");
    EXPECT_TRUE(blueberry != nullptr);
    EXPECT_EQ(blueberry->kind, std::string("fruit"));
    EXPECT_EQ(blueberry->level, 5);
    EXPECT_EQ(blueberry->tier_name, std::string("limited"));

    const auto* bamboo = table.find("竹笋");
    EXPECT_TRUE(bamboo != nullptr);
    EXPECT_EQ(bamboo->kind, std::string("vegetable"));
    EXPECT_EQ(bamboo->level, 1);
    EXPECT_EQ(bamboo->tier_name, std::string("bamboo"));

    const auto* carp = table.find("草鱼");
    EXPECT_TRUE(carp != nullptr);
    EXPECT_EQ(carp->kind, std::string("fish"));
    EXPECT_EQ(carp->level, 1);
    EXPECT_EQ(carp->tier_name, std::string("home"));

    const auto* frost = table.find("寒霜冰凌花");
    EXPECT_TRUE(frost != nullptr);
    EXPECT_EQ(frost->kind, std::string("flower"));
    EXPECT_EQ(frost->level, 4);
    EXPECT_EQ(frost->tier_name, std::string("limited"));

    // 配置解析：默认值与合法自定义值
    const ValueCookConfig def_cfg = ValueCookConfig::from_json("");
    EXPECT_TRUE(def_cfg.valid);
    EXPECT_EQ(def_cfg.least, std::string("best"));
    EXPECT_EQ(def_cfg.max_portions, 0);
    EXPECT_EQ(def_cfg.fruit, std::string("tree"));
    EXPECT_EQ(def_cfg.vegetable, std::string("crop"));
    EXPECT_EQ(def_cfg.fish, std::string("home"));
    EXPECT_EQ(def_cfg.flower, std::string("shop"));
    EXPECT_EQ(def_cfg.max_quality, CookMaxQuality::White);
    EXPECT_EQ(def_cfg.max_stars, 2);
    EXPECT_EQ(def_cfg.keep, 0);
    EXPECT_FALSE(def_cfg.preview);

    const auto parsed_obj = parse_json(R"({
        "least": "good",
        "max_portions": 25,
        "fruit": "islet_tree",
        "vegetable": "mushroom",
        "fish": "islet",
        "flower": "bred",
        "max_quality": "purple",
        "max_stars": 3,
        "keep": 4,
        "preview": true
    })");
    EXPECT_TRUE(parsed_obj.ok());
    const ValueCookConfig custom_cfg = ValueCookConfig::from_json(parsed_obj.value);
    EXPECT_TRUE(custom_cfg.valid);
    EXPECT_EQ(custom_cfg.least, std::string("good"));
    EXPECT_EQ(custom_cfg.max_portions, 25);
    EXPECT_EQ(custom_cfg.fruit, std::string("islet_tree"));
    EXPECT_EQ(custom_cfg.vegetable, std::string("mushroom"));
    EXPECT_EQ(custom_cfg.fish, std::string("islet"));
    EXPECT_EQ(custom_cfg.flower, std::string("bred"));
    EXPECT_EQ(custom_cfg.max_quality, CookMaxQuality::Purple);
    EXPECT_EQ(custom_cfg.max_stars, 3);
    EXPECT_EQ(custom_cfg.keep, 4);
    EXPECT_TRUE(custom_cfg.preview);
    EXPECT_TRUE(validate_value_cook_config(custom_cfg, table));

    // 非法选项均失败闭合
    const std::array<const char*, 8> bad_jsons{
        R"({"keep": -1})",
        R"({"keep": "几个"})",
        R"({"keep": true})",
        R"({"max_portions": -3})",
        R"({"least": "most"})",
        R"({"max_stars": 0})",
        R"({"max_quality": "radiant"})",
        R"({"fish": 4})",
    };
    for (const char* bad : bad_jsons) {
        EXPECT_FALSE(ValueCookConfig::from_json(bad).valid);
    }
    ValueCookConfig bad_tier_cfg = ValueCookConfig::from_json(R"({"fruit": "all"})");
    EXPECT_TRUE(bad_tier_cfg.valid);
    EXPECT_FALSE(validate_value_cook_config(bad_tier_cfg, table));

    // 任务预览路径与失败闭合路径验证
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.resolver = &resolver;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    ValueCookConfig preview_cfg = ValueCookConfig::from_json(R"({"least":"best","keep":2,"preview":true})");
    ValueCookPantrySpec pantry{};
    pantry.dish_name = "时鱼汤";
    pantry.proficiency_tier = 4;
    pantry.units_by_slot = {{kGrass, kTilapia}, {kGrass, kTilapia}};
    pantry.stock = {{kGrass, 12}, {kTilapia, 12}};
    preview_cfg.pantry = pantry;

    const auto prev_res = run_value_cook_task(ctx, preview_cfg);
    EXPECT_TRUE(prev_res.ok);
    EXPECT_TRUE(prev_res.preview_only);
    EXPECT_EQ(prev_res.stop_reason, std::string("preview_done"));
    EXPECT_EQ(prev_res.portions_completed, 10);
    EXPECT_EQ(prev_res.planned_schedule.size(), std::size_t{1});
    EXPECT_TRUE(std::any_of(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("14 + 14 = 28") != std::string::npos;
    }));

    // 非完美菜谱拒绝执行
    ValueCookConfig not_perfect = preview_cfg;
    not_perfect.pantry->proficiency_tier = 3;
    const auto np_res = run_value_cook_task(ctx, not_perfect);
    EXPECT_FALSE(np_res.ok);
    EXPECT_EQ(np_res.stop_reason, std::string("not_perfect"));

    // 实时灶台模式缺少帧源/触控时失败闭合
    ValueCookConfig live_cfg = ValueCookConfig::from_json(R"({"preview":false})");
    const auto live_res = run_value_cook_task(ctx, live_cfg);
    EXPECT_FALSE(live_res.ok);
    EXPECT_EQ(live_res.stop_reason, std::string("stove_unavailable"));
}

// 合成灶台画面与轻量桩：用于验证非预览 fail-closed（零触控）与实时灶台神经槽位预检。
class CountingTouchBackend final : public petit::ITouchBackend {
public:
    int total_ops = 0;

    bool touch_down(int, int, int, int) override {
        ++total_ops;
        return true;
    }
    bool touch_move(int, int, int, int) override {
        ++total_ops;
        return true;
    }
    bool touch_up(int) override {
        ++total_ops;
        return true;
    }
    bool click(int, int, int, int) override {
        ++total_ops;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++total_ops;
        return true;
    }
};

class StaticClock final : public petit::IClock {
public:
    double t = 10.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class StaticFrameSource final : public petit::IFrameSource {
public:
    explicit StaticFrameSource(petit::Image img) : frame_(std::move(img)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(frame_.clone());
    }

private:
    petit::Image frame_;
};

void blit_bgr_or_bgra(petit::Image& dst, const petit::Image& src, int dst_x, int dst_y) {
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
            }
        }
    }
}

void draw_test_cook_slot(petit::Image& img,
                         double cx,
                         double cy,
                         const std::array<double, 3>& bg_bgr) {
    constexpr int kRad = 44;
    const int icx = static_cast<int>(std::lround(cx));
    const int icy = static_cast<int>(std::lround(cy));
    const auto b = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[0]), 0L, 255L));
    const auto g = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[1]), 0L, 255L));
    const auto r = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[2]), 0L, 255L));
    for (int dy = -kRad; dy <= kRad; ++dy) {
        const int y = icy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -kRad; dx <= kRad; ++dx) {
            const int x = icx + dx;
            if (x < 0 || x >= img.width()) continue;
            const double dist = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            if (dist >= 37.0 && dist <= 42.0) {
                img.set_bgr(x, y, 245, 248, 250);
            } else if (dist < 37.0) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

petit::Image make_live_stove_frame(const ResourceResolver& resolver,
                                   const std::array<double, 3>& slot_bgr) {
    const auto btn_path = resolver.resolve_image("exploration/cook_start_btn.png");
    EXPECT_TRUE(btn_path.has_value());
    const auto start_btn = petit::load_png_file(*btn_path);
    EXPECT_TRUE(start_btn.ok());

    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(46, 52, 58);
    blit_bgr_or_bgra(frame, start_btn.value, 1052, 632);
    draw_test_cook_slot(frame, 1194.5, 316.5, slot_bgr);
    draw_test_cook_slot(frame, 1194.5, 423.5, slot_bgr);
    return frame;
}

std::vector<std::uint8_t> build_single_class_bpbk() {
    std::vector<std::uint8_t> out;
    auto push_u16 = [&](std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    };
    auto push_u32 = [&](std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
    };
    out.push_back('B');
    out.push_back('P');
    out.push_back('B');
    out.push_back('K');
    push_u32(1u);
    push_u32(1u);
    push_u32(128u);
    push_u32(0u);
    for (int i = 0; i < 128; ++i) {
        push_u16(petit::BackpackPrototypeBank::fp32_to_fp16(i == 0 ? 1.0f : 0.0f));
    }
    return out;
}

void draw_picker_cell(petit::Image& img,
                      int cx,
                      int cy,
                      const std::array<double, 3>& bg_bgr,
                      int stars,
                      int count,
                      bool greyed = false,
                      bool orange_minus = false) {
    const auto b = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[0]), 0L, 255L));
    const auto g = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[1]), 0L, 255L));
    const auto r = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[2]), 0L, 255L));
    petit::Image cell(petit::kBagCellSize, petit::kBagCellSize, petit::PixelFormat::BGR24, 0);
    cell.fill_bgr(212, 234, 236);
    const int mid = petit::kBagCellSize / 2;
    for (int y = 0; y < petit::kBagCellSize; ++y) {
        for (int x = 0; x < petit::kBagCellSize; ++x) {
            const double d = std::hypot(static_cast<double>(x - mid), static_cast<double>(y - mid));
            if (d <= 30.0) {
                cell.set_bgr(x, y, b, g, r);
            }
            // 中央绘制高对比食材纹理（非灰显时 V 标准差 > 50；灰显时保持平灰 V 标准差 < 10）。
            if (d <= 16.0) {
                if (greyed) {
                    cell.set_bgr(x, y, 162, 164, 166);
                } else {
                    const bool stripe = ((x + y) % 4) < 2;
                    cell.set_bgr(x, y, stripe ? 35 : 235, stripe ? 45 : 230, stripe ? 55 : 225);
                }
            }
        }
    }
    for (int s = 0; s < std::clamp(stars, 0, 3); ++s) {
        const auto [ox, oy] = petit::kBagCreatureStars[static_cast<std::size_t>(s)];
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                const int px = mid + ox + dx;
                const int py = mid + oy + dy;
                if (px >= 0 && px < cell.width() && py >= 0 && py < cell.height()) {
                    cell.set_bgr(px, py, 210, 240, 250); // 奶油星标 BGR
                }
            }
        }
    }
    if (count >= 2) {
        petit::render_bag_number_glyph_for_test(cell, count);
    }
    blit_bgr_or_bgra(img, cell, cx - mid, cy - mid);
    if (orange_minus) {
        const int bx = cx + 13;
        const int by = cy - 24;
        for (int dy = -7; dy <= 7; ++dy) {
            for (int dx = -7; dx <= 7; ++dx) {
                if (dx * dx + dy * dy <= 49) {
                    img.set_bgr(bx + dx, by + dy, 25, 130, 245); // 橙色去料角标
                }
            }
        }
    }
}

std::vector<std::uint8_t> build_three_class_bpbk() {
    std::vector<std::uint8_t> out;
    auto push_u16 = [&](std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    };
    auto push_u32 = [&](std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
    };
    out.push_back('B');
    out.push_back('P');
    out.push_back('B');
    out.push_back('K');
    push_u32(1u);
    push_u32(3u);
    push_u32(128u);
    push_u32(0u);
    for (int cls = 0; cls < 3; ++cls) {
        for (int i = 0; i < 128; ++i) {
            push_u16(petit::BackpackPrototypeBank::fp32_to_fp16(i == cls ? 1.0f : 0.0f));
        }
    }
    return out;
}

// 14) 移动端灶台选格实跑链路：自动换料、旧角标清空、品质/星级/保留件数守卫、无星级续料保护与打不开选格器闭合失败
PETIT_TEST(value_cook_14_mobile_slot_picker_live_execution_and_guards) {
    const ResourceResolver resolver(repo_resource_dir(), {});
    petit::CoordMapper mapper(1280, 720);

    // 14A) 守卫纯逻辑校验：白/蓝/紫/金/炫彩/灰显/星级上限/保留件数
    {
        const ValueCookConfig strict_cfg =
            ValueCookConfig::from_json(R"({"max_quality":"white","max_stars":2,"keep":5,"preview":false})");
        std::string reason;
        petit::ValueCookPickerCell ok_cell{};
        ok_cell.rarity = petit::MobileCookSlotRarity::Normal;
        ok_cell.stars = 2;
        ok_cell.count = 10;
        EXPECT_TRUE(petit::value_cook_picker_cell_allowed(ok_cell, strict_cfg, 1, &reason));

        petit::ValueCookPickerCell gold_cell = ok_cell;
        gold_cell.rarity = petit::MobileCookSlotRarity::Gold;
        EXPECT_FALSE(petit::value_cook_picker_cell_allowed(gold_cell, strict_cfg, 1, &reason));
        EXPECT_EQ(reason, std::string("gold_slot"));

        petit::ValueCookPickerCell radiant_cell = ok_cell;
        radiant_cell.rarity = petit::MobileCookSlotRarity::Radiant;
        EXPECT_FALSE(petit::value_cook_picker_cell_allowed(radiant_cell, strict_cfg, 1, &reason));
        EXPECT_EQ(reason, std::string("radiant_slot"));

        petit::ValueCookPickerCell star3_cell = ok_cell;
        star3_cell.stars = 3;
        EXPECT_FALSE(petit::value_cook_picker_cell_allowed(star3_cell, strict_cfg, 1, &reason));
        EXPECT_EQ(reason, std::string("star_limit_exceeded"));

        petit::ValueCookPickerCell low_keep_cell = ok_cell;
        low_keep_cell.count = 5;
        EXPECT_FALSE(petit::value_cook_picker_cell_allowed(low_keep_cell, strict_cfg, 1, &reason));
        EXPECT_EQ(reason, std::string("keep_reserve_guard"));

        petit::ValueCookPickerCell grey_cell = ok_cell;
        grey_cell.greyed = true;
        EXPECT_FALSE(petit::value_cook_picker_cell_allowed(grey_cell, strict_cfg, 1, &reason));
        EXPECT_EQ(reason, std::string("greyed_slot"));
    }

    // 14B) 选格器无法打开时必须 fail-closed（slot_picker_open_failed），绝不盲点「开始烹饪」
    {
        StaticFrameSource static_stove(make_live_stove_frame(resolver, petit::CookingDetector::kSlotSwatchNormalBgr));
        CountingTouchBackend touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        StaticClock clock;
        TaskContext ctx{};
        ctx.frames = &static_stove;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;

        const ValueCookConfig live_cfg = ValueCookConfig::from_json(R"({"preview":false,"max_portions":10})");
        const auto fail_res = run_value_cook_task(ctx, live_cfg);
        EXPECT_FALSE(fail_res.ok);
        EXPECT_EQ(fail_res.stop_reason, std::string("slot_picker_open_failed"));
        EXPECT_EQ(fail_res.portions_completed, 0);
        EXPECT_EQ(fail_res.rounds_completed, 0);
    }

    // 14C) 交互式灶台 + 选格器实跑：完成 2 批共 10 份（含旧角标清除、换料、关闭选格器、自动烹饪结算）与无星级续料保护
    petit::CoastalAiBundle bundle{};
    petit::BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(build_three_class_bpbk()).ok());
    EXPECT_TRUE(bank.load_catalog_json(R"({
        "items": [
            {"id": 41002, "n": "草鱼", "t": "Creatures", "c": 0},
            {"id": 41005, "n": "罗非鱼", "t": "Creatures", "c": 0},
            {"id": 30101, "n": "芒果", "t": "Consumables", "c": 0}
        ]
    })").ok());
    bundle.backpack_item_ai.set_bank(std::move(bank));

    int next_picker_class = 0;
    bundle.backpack_item_ai.set_infer_hook_for_test(
        [&](const float*, std::vector<float>& emb, std::vector<float>& quality,
            std::vector<float>& state, std::string&) {
            emb.assign(128, 0.0f);
            emb[static_cast<std::size_t>(next_picker_class % 3)] = 1.0f;
            quality = {5.0f, -5.0f, -5.0f, -5.0f, -5.0f}; // Normal
            state = {-5.0f, -5.0f, -5.0f, -5.0f};
            return true;
        });

    enum class MockScreen { Stove, Picker, CookingAnim };
    struct MockKitchenState {
        MockScreen screen = MockScreen::Stove;
        bool has_old_badge = true;
        int cook_anim_left = 0;
        int slot_opens = 0;
        int badge_clears = 0;
        int cell_picks = 0;
        int back_clicks = 0;
        int cook_clicks = 0;
        int picker_mode = 0; // 0: 鱼类 (草鱼/罗非鱼 1★ x12), 1: 无星级水果 (芒果 0★ x12)
    } st;

    petit::Image stove_base = make_live_stove_frame(resolver, petit::CookingDetector::kSlotSwatchNormalBgr);
    // 在 720p 灶台数量滑块上方绘制黄色份数气泡 (x=[910..936], y=[612..632])，供 read_batch_quantity 读取 5 份批次。
    for (int y = 612; y < 632; ++y) {
        std::uint8_t* row = stove_base.row(y);
        for (int x = 910; x < 936; ++x) {
            row[x * 3 + 0] = 30;
            row[x * 3 + 1] = 220;
            row[x * 3 + 2] = 250;
        }
    }
    petit::Image anim_frame(1280, 720, petit::PixelFormat::BGR24, 0);
    anim_frame.fill_bgr(20, 24, 30);

    auto render_picker_frame = [&]() {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        img.fill_bgr(212, 234, 236);
        if (st.picker_mode == 0) {
            // col 0: 草鱼 1★ x12 (正常白底); col 1: 罗非鱼 1★ x12 (带旧橙色去料角标); col 2: 3★ 应被 max_stars 拦截
            draw_picker_cell(img, 136, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 1, 12, false, false);
            draw_picker_cell(img, 204, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 1, 12, false, st.has_old_badge);
            draw_picker_cell(img, 272, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 3, 12, false, false);
        } else {
            draw_picker_cell(img, 136, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 0, 12, false, false);
        }
        return img;
    };

    class InteractiveKitchenBackend final : public petit::ITouchBackend {
    public:
        MockKitchenState& s;
        explicit InteractiveKitchenBackend(MockKitchenState& state) : s(state) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (s.screen == MockScreen::Stove) {
                if (x >= 1140 && y >= 260 && y <= 480) {
                    s.screen = MockScreen::Picker;
                    ++s.slot_opens;
                } else if (x >= 1040 && y >= 610) {
                    s.screen = MockScreen::CookingAnim;
                    s.cook_anim_left = 1;
                    ++s.cook_clicks;
                }
            } else if (s.screen == MockScreen::Picker) {
                if (x >= 1180 && y <= 80) {
                    s.screen = MockScreen::Stove;
                    ++s.back_clicks;
                } else if (std::abs(x - 217) <= 18 && std::abs(y - 147) <= 18 && s.has_old_badge) {
                    s.has_old_badge = false;
                    ++s.badge_clears;
                } else if (x >= 100 && x <= 380 && y >= 130 && y <= 220) {
                    ++s.cell_picks;
                }
            }
            return true;
        }
    };

    class InteractiveFrameSource final : public petit::IFrameSource {
    public:
        MockKitchenState& s;
        const petit::Image& stove;
        const petit::Image& anim;
        std::function<petit::Image()> picker_fn;
        InteractiveFrameSource(MockKitchenState& state,
                               const petit::Image& stv,
                               const petit::Image& anm,
                               std::function<petit::Image()> pfn)
            : s(state), stove(stv), anim(anm), picker_fn(std::move(pfn)) {}
        petit::Result<petit::Image> capture() override {
            if (s.screen == MockScreen::Picker) {
                return petit::Result<petit::Image>::success(picker_fn());
            }
            if (s.screen == MockScreen::CookingAnim) {
                if (s.cook_anim_left > 0) {
                    --s.cook_anim_left;
                    return petit::Result<petit::Image>::success(anim.clone());
                }
                s.screen = MockScreen::Stove;
            }
            return petit::Result<petit::Image>::success(stove.clone());
        }
    };

    // 区分 4 列中不同格位的神经类别映射：利用按顺序扫描格位 + 详情卡 OCR 双轨均畅通。
    class MockPickerOcr final : public petit::IOcrProvider {
    public:
        MockKitchenState& s;
        explicit MockPickerOcr(MockKitchenState& state) : s(state) {}
        std::vector<petit::OcrHit> recognize(const petit::ImageView&,
                                             const petit::Rect& roi) override {
            if (s.screen == MockScreen::Picker && roi.x < 200 && roi.y < 100) {
                return {{"需放入鱼类", {110, 30, 120, 28}, 0.99}};
            }
            if (s.screen == MockScreen::Stove && roi.x >= 640 && roi.x <= 980 && roi.y >= 590 && roi.y <= 660) {
                return {{"5", roi, 0.99}};
            }
            return {};
        }
    };

    // 使用确定性的列感知神经推理钩子（col0 -> 草鱼, col1 -> 罗非鱼, 芒果模式 -> 芒果）。
    int scan_slot_counter = 0;
    bundle.backpack_item_ai.set_infer_hook_for_test(
        [&](const float*, std::vector<float>& emb, std::vector<float>& quality,
            std::vector<float>& state, std::string&) {
            emb.assign(128, 0.0f);
            if (st.picker_mode == 1) {
                emb[2] = 1.0f; // 芒果
            } else if (st.screen == MockScreen::Picker) {
                const int idx = scan_slot_counter % 3;
                ++scan_slot_counter;
                emb[idx == 0 ? 0 : 1] = 1.0f; // col0=草鱼, col1/col2=罗非鱼
            } else {
                emb[0] = 1.0f;
            }
            quality = {5.0f, -5.0f, -5.0f, -5.0f, -5.0f}; // Normal
            state = {-5.0f, -5.0f, -5.0f, -5.0f};
            return true;
        });

    InteractiveKitchenBackend kitchen_touch(st);
    petit::TouchGuard kitchen_guard(kitchen_touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
    InteractiveFrameSource kitchen_frames(st, stove_base, anim_frame, render_picker_frame);
    MockPickerOcr kitchen_ocr(st);
    StaticClock kitchen_clock;
    std::vector<std::string> kitchen_logs;

    TaskContext kctx{};
    kctx.frames = &kitchen_frames;
    kctx.touch = &kitchen_guard;
    kctx.ocr = &kitchen_ocr;
    kctx.clock = &kitchen_clock;
    kctx.mapper = &mapper;
    kctx.resolver = &resolver;
    kctx.coastal_ai = &bundle;
    kctx.log = [&](std::string_view line) { kitchen_logs.emplace_back(line); };

    // (1) 非预览库存快照实跑：10 份 = 2 批，且有星级鱼每批之间强制重开选格器校验（不盲信自动续料）
    ValueCookConfig fish_cfg = ValueCookConfig::from_json(R"({"least":"best","keep":2,"max_stars":2,"preview":false})");
    ValueCookPantrySpec fish_pantry{};
    fish_pantry.dish_name = "时鱼汤";
    fish_pantry.proficiency_tier = 4;
    fish_pantry.units_by_slot = {{kGrass, kTilapia}, {kGrass, kTilapia}};
    fish_pantry.stock = {{kGrass, 12}, {kTilapia, 12}};
    fish_cfg.pantry = fish_pantry;

    const auto fish_res = run_value_cook_task(kctx, fish_cfg);
    EXPECT_TRUE(fish_res.ok);
    EXPECT_FALSE(fish_res.preview_only);
    EXPECT_EQ(fish_res.portions_completed, 10);
    EXPECT_EQ(fish_res.rounds_completed, 2);
    EXPECT_EQ(fish_res.total_cost, 280);
    EXPECT_EQ(fish_res.total_sale, 340);
    EXPECT_EQ(fish_res.total_rounding_tenths, 40);
    EXPECT_TRUE(st.slot_opens >= 4); // 两批各 2 格均执行选格（有星级鱼不盲信跨轮自动续料）
    EXPECT_TRUE(st.badge_clears >= 1);
    EXPECT_TRUE(st.cell_picks >= 4);
    EXPECT_TRUE(st.back_clicks >= 4);
    EXPECT_EQ(st.cook_clicks, 2);

    // (2) 无星级独占续料保护：两格均只收芒果（无星级 + alone_for_refill），第 2 批直接留位无需重复开选格器！
    st = MockKitchenState{};
    st.picker_mode = 1;
    st.has_old_badge = false;
    ValueCookConfig mango_cfg = ValueCookConfig::from_json(R"({"least":"good","keep":2,"preview":false})");
    const ValueUnit mango{2, "芒果", 0, 1, 0};
    ValueCookPantrySpec mango_pantry{};
    mango_pantry.dish_name = "芒果汁";
    mango_pantry.proficiency_tier = 4;
    mango_pantry.slot_accepts = {{"芒果"}, {"芒果"}};
    mango_pantry.units_by_slot = {{mango}, {mango}};
    mango_pantry.stock = {{mango, 22}}; // 可用 20 个 -> 10 份 = 2 批（5+5）
    mango_cfg.pantry = mango_pantry;

    const auto mango_res = run_value_cook_task(kctx, mango_cfg);
    EXPECT_TRUE(mango_res.ok);
    EXPECT_EQ(mango_res.portions_completed, 10);
    EXPECT_EQ(mango_res.rounds_completed, 2);
    EXPECT_EQ(st.slot_opens, 2); // 仅第 1 批开 2 格，第 2 批信任无星级独占续料直接留位！
    EXPECT_EQ(st.cook_clicks, 2);
}

// 15) 预览模式（库存 + 实时灶台）保持成功，且实时灶台槽位预检接入 ctx.coastal_ai 神经品质复核
PETIT_TEST(value_cook_15_preview_and_live_stove_neural_precheck) {
    const ResourceResolver resolver(repo_resource_dir(), {});
    StaticFrameSource frames(make_live_stove_frame(resolver, petit::CookingDetector::kSlotSwatchNormalBgr));
    CountingTouchBackend touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    StaticClock clock;
    petit::CoordMapper mapper(1280, 720);

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.resolver = &resolver;

    // 1) 库存快照预览模式：产出完整方案与凑整统计，零触控
    ValueCookConfig pantry_preview_cfg =
        ValueCookConfig::from_json(R"({"least":"best","keep":2,"preview":true})");
    ValueCookPantrySpec pantry{};
    pantry.dish_name = "时鱼汤";
    pantry.proficiency_tier = 4;
    pantry.units_by_slot = {{kGrass, kTilapia}, {kGrass, kTilapia}};
    pantry.stock = {{kGrass, 12}, {kTilapia, 12}};
    pantry_preview_cfg.pantry = pantry;
    const auto pantry_prev_res = run_value_cook_task(ctx, pantry_preview_cfg);
    EXPECT_TRUE(pantry_prev_res.ok);
    EXPECT_TRUE(pantry_prev_res.preview_only);
    EXPECT_EQ(pantry_prev_res.stop_reason, std::string("preview_done"));
    EXPECT_EQ(pantry_prev_res.portions_completed, 10);
    EXPECT_EQ(pantry_prev_res.total_rounding_tenths, 40);
    EXPECT_EQ(pantry_prev_res.planned_schedule.size(), std::size_t{1});
    EXPECT_EQ(touch_backend.total_ops, 0);

    // 2) 无神经网络时：实时灶台白底槽位预览成功且零触控
    const ValueCookConfig live_preview_cfg =
        ValueCookConfig::from_json(R"({"preview":true,"max_quality":"white"})");
    const auto plain_res = run_value_cook_task(ctx, live_preview_cfg);
    EXPECT_TRUE(plain_res.ok);
    EXPECT_TRUE(plain_res.preview_only);
    EXPECT_EQ(plain_res.stop_reason, std::string("preview_done"));
    EXPECT_EQ(touch_backend.total_ops, 0);

    // 3) 接入 ctx.coastal_ai（神经识别判定普通白品质）：证明 bp 已传入 inspect_slots 且预览放行
    petit::CoastalAiBundle bundle{};
    petit::BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(build_single_class_bpbk()).ok());
    bundle.backpack_item_ai.set_bank(std::move(bank));

    int infer_calls = 0;
    bool report_gold = false;
    bundle.backpack_item_ai.set_infer_hook_for_test(
        [&](const float*, std::vector<float>& emb, std::vector<float>& quality,
            std::vector<float>& state, std::string&) {
            ++infer_calls;
            emb.assign(128, 0.0f);
            emb[0] = 1.0f;
            if (report_gold) {
                quality = {-5.0f, -5.0f, -5.0f, 5.0f, -5.0f}; // Gold 高置信，触发神经上调拦截
            } else {
                quality = {5.0f, -5.0f, -5.0f, -5.0f, -5.0f}; // Normal 高置信
            }
            state = {-5.0f, -5.0f, -5.0f, -5.0f};
            return true;
        });
    ctx.coastal_ai = &bundle;

    const auto neural_ok_res = run_value_cook_task(ctx, live_preview_cfg);
    EXPECT_TRUE(neural_ok_res.ok);
    EXPECT_TRUE(neural_ok_res.preview_only);
    EXPECT_EQ(neural_ok_res.stop_reason, std::string("preview_done"));
    EXPECT_TRUE(infer_calls >= 2);
    EXPECT_EQ(touch_backend.total_ops, 0);

    // 4) 神经网络将白底槽位上调为金色品质：即使像素为白底，preview 预检仍应由神经一票否决
    infer_calls = 0;
    report_gold = true;
    const auto neural_veto_res = run_value_cook_task(ctx, live_preview_cfg);
    EXPECT_FALSE(neural_veto_res.ok);
    EXPECT_EQ(neural_veto_res.stop_reason, std::string("gold_slot"));
    EXPECT_TRUE(infer_calls >= 2);
    EXPECT_EQ(touch_backend.total_ops, 0);
}

// 16) 回归：烹饪硬停机 stop_reason（radiant_confirm_modal / hq_warning_modal / backpack_full）
//     立即停机不切下一组合 + 实时灶台熟练度 OCR 守卫（非完美拒做、完美放行）。
PETIT_TEST(value_cook_16_hard_stop_reasons_and_live_proficiency_guard) {
    const ResourceResolver resolver(repo_resource_dir(), {});
    petit::CoordMapper mapper(1280, 720);

    auto make_hq_confirm_modal_frame = []() {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        img.fill_bgr(46, 52, 58);
        auto fill_r = [&](int x, int y, int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
            for (int yy = y; yy < y + h; ++yy) {
                for (int xx = x; xx < x + w; ++xx) {
                    img.set_bgr(xx, yy, b, g, r);
                }
            }
        };
        // 严格对齐 MobileCookingVision::match_hq_modal_structure 三组参考色与 720p 几何：
        fill_r(200, 75, 160, 60, 61, 65, 67);   // hdr_l
        fill_r(920, 75, 160, 60, 61, 65, 67);   // hdr_r
        fill_r(260, 450, 760, 110, 212, 234, 236); // body
        fill_r(410, 600, 200, 44, 42, 46, 53);  // left_btn
        fill_r(665, 600, 200, 44, 42, 46, 53);  // right_btn
        return img;
    };

    // 16A) 遇 radiant_confirm_modal / hq_warning_modal / backpack_full 时立即硬停，绝不切到第 2 组搭配
    const std::array<std::pair<const char*, const char*>, 3> modal_cases{{
        {"radiant_confirm_modal", "确认使用焕彩生物进行烹饪？"},
        {"hq_warning_modal", "确认使用高品质的食材进行烹饪？"},
        {"backpack_full", "背包已满"},
    }};

    for (const auto& [expected_reason, trigger_text] : modal_cases) {
        petit::CoastalAiBundle bundle{};
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_three_class_bpbk()).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "items": [
                {"id": 41002, "n": "草鱼", "t": "Creatures", "c": 0},
                {"id": 41005, "n": "罗非鱼", "t": "Creatures", "c": 0},
                {"id": 41006, "n": "鲑鱼", "t": "Creatures", "c": 0}
            ]
        })").ok());
        bundle.backpack_item_ai.set_bank(std::move(bank));

        enum class Phase { Stove, Picker, AfterStart };
        struct CaseState {
            Phase phase = Phase::Stove;
            int cook_clicks = 0;
            int scan_idx = 0;
        } cs;

        bundle.backpack_item_ai.set_infer_hook_for_test(
            [&](const float*, std::vector<float>& emb, std::vector<float>& quality,
                std::vector<float>& state, std::string&) {
                emb.assign(128, 0.0f);
                if (cs.phase == Phase::Picker) {
                    emb[static_cast<std::size_t>(cs.scan_idx % 3)] = 1.0f;
                    ++cs.scan_idx;
                } else {
                    emb[0] = 1.0f;
                }
                quality = {5.0f, -5.0f, -5.0f, -5.0f, -5.0f}; // Normal
                state = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        petit::Image stove_img = make_live_stove_frame(resolver, petit::CookingDetector::kSlotSwatchNormalBgr);
        for (int y = 612; y < 632; ++y) {
            std::uint8_t* row = stove_img.row(y);
            for (int x = 910; x < 936; ++x) {
                row[x * 3 + 0] = 30;
                row[x * 3 + 1] = 220;
                row[x * 3 + 2] = 250;
            }
        }
        petit::Image modal_img = make_hq_confirm_modal_frame();
        petit::Image picker_img(1280, 720, petit::PixelFormat::BGR24, 0);
        picker_img.fill_bgr(212, 234, 236);
        draw_picker_cell(picker_img, 136, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 1, 10);
        draw_picker_cell(picker_img, 204, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 1, 10);
        draw_picker_cell(picker_img, 272, 171, petit::CookingDetector::kSlotSwatchNormalBgr, 1, 10);

        const bool is_backpack_full = (std::string_view(expected_reason) == "backpack_full");

        class HardStopTouch final : public petit::ITouchBackend {
        public:
            CaseState& s;
            explicit HardStopTouch(CaseState& st) : s(st) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (s.phase == Phase::Stove) {
                    if (x >= 1140 && y >= 260 && y <= 480) {
                        s.phase = Phase::Picker;
                    } else if (x >= 1040 && y >= 610) {
                        s.phase = Phase::AfterStart;
                        ++s.cook_clicks;
                    }
                } else if (s.phase == Phase::Picker && x >= 1180 && y <= 80) {
                    s.phase = Phase::Stove;
                } else if (s.phase == Phase::AfterStart && x >= 400 && x <= 620 && y >= 590) {
                    // 取消弹窗后回到灶台
                    s.phase = Phase::Stove;
                }
                return true;
            }
        };

        class HardStopFrames final : public petit::IFrameSource {
        public:
            CaseState& s;
            const petit::Image& stove;
            const petit::Image& picker;
            const petit::Image& modal;
            bool bp_full;
            HardStopFrames(CaseState& st, const petit::Image& sv, const petit::Image& pk,
                           const petit::Image& md, bool bp)
                : s(st), stove(sv), picker(pk), modal(md), bp_full(bp) {}
            petit::Result<petit::Image> capture() override {
                if (s.phase == Phase::Picker) return petit::Result<petit::Image>::success(picker.clone());
                if (s.phase == Phase::AfterStart && !bp_full) {
                    return petit::Result<petit::Image>::success(modal.clone());
                }
                return petit::Result<petit::Image>::success(stove.clone());
            }
        };

        class HardStopOcr final : public petit::IOcrProvider {
        public:
            CaseState& s;
            bool bp_full;
            std::string trig;
            HardStopOcr(CaseState& st, bool bp, std::string t)
                : s(st), bp_full(bp), trig(std::move(t)) {}
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (s.phase == Phase::Picker && roi.x < 200 && roi.y < 100) {
                    return {{"需放入鱼类", {110, 30, 120, 28}, 0.99}};
                }
                if (s.phase == Phase::Stove && roi.x >= 640 && roi.x <= 980 && roi.y >= 590 && roi.y <= 660) {
                    return {{"5", roi, 0.99}};
                }
                if (s.phase == Phase::AfterStart) {
                    if (bp_full && roi.y <= 260 && roi.w >= 400) {
                        return {{trig, roi, 0.99}};
                    }
                    if (!bp_full && roi.y >= 60 && roi.y <= 200) {
                        return {{trig, roi, 0.99}};
                    }
                }
                return {};
            }
        };

        HardStopTouch touch_be(cs);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        HardStopFrames frames(cs, stove_img, picker_img, modal_img, is_backpack_full);
        HardStopOcr ocr(cs, is_backpack_full, trigger_text);
        StaticClock clk;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        ctx.coastal_ai = &bundle;

        // 提供 3 种鱼共 2+ 组可行搭配，验证遇硬停机原因后立刻止损，绝不切换下一搭配再次开火！
        ValueCookConfig cfg = ValueCookConfig::from_json(R"({"least":"best","max_quality":"white","preview":false})");
        ValueCookPantrySpec pantry{};
        pantry.dish_name = "时鱼汤";
        pantry.proficiency_tier = 4;
        pantry.units_by_slot = {{kGrass, kTilapia, kSalmon}, {kGrass, kTilapia, kSalmon}};
        pantry.stock = {{kGrass, 10}, {kTilapia, 10}, {kSalmon, 10}};
        cfg.pantry = pantry;

        const auto out = run_value_cook_task(ctx, cfg);
        EXPECT_FALSE(out.ok);
        EXPECT_EQ(out.stop_reason, std::string(expected_reason));
        EXPECT_EQ(out.portions_completed, 0);
        EXPECT_EQ(cs.cook_clicks, 1);
    }

    // 16B) 实时灶台模式熟练度 OCR 守卫：非完美（待掌握 / 精通 3/5）零点击即拒；完美放行进入选格流程
    {
        StaticFrameSource stove_frames(make_live_stove_frame(resolver, petit::CookingDetector::kSlotSwatchNormalBgr));
        class BadgeOcr final : public petit::IOcrProvider {
        public:
            std::string title_text = "时鱼汤";
            std::string badge_text;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (roi.x >= 500 && roi.x <= 560 && roi.y >= 180 && roi.y <= 220) {
                    return {{title_text, roi, 0.99}};
                }
                if (roi.x >= 510 && roi.x <= 560 && roi.y >= 240 && roi.y <= 280 && !badge_text.empty()) {
                    return {{badge_text, roi, 0.99}};
                }
                return {};
            }
        };

        for (const char* non_perfect_badge : {"待掌握", "精通 3/5"}) {
            CountingTouchBackend touch_be;
            petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            BadgeOcr badge_ocr;
            badge_ocr.badge_text = non_perfect_badge;
            StaticClock clk;

            TaskContext ctx{};
            ctx.frames = &stove_frames;
            ctx.touch = &guard;
            ctx.ocr = &badge_ocr;
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.resolver = &resolver;

            const ValueCookConfig live_cfg = ValueCookConfig::from_json(R"({"preview":false})");
            const auto res = run_value_cook_task(ctx, live_cfg);
            EXPECT_FALSE(res.ok);
            EXPECT_EQ(res.stop_reason, std::string("not_perfect"));
            EXPECT_EQ(touch_be.total_ops, 0);
        }

        // 「完美」徽章确认后不触发 not_perfect，而是正常推进到选格器（静态帧下返回 slot_picker_open_failed）
        CountingTouchBackend touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        BadgeOcr perfect_ocr;
        perfect_ocr.badge_text = "完美";
        StaticClock clk;
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &stove_frames;
        ctx.touch = &guard;
        ctx.ocr = &perfect_ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const ValueCookConfig live_cfg = ValueCookConfig::from_json(R"({"preview":false})");
        const auto res = run_value_cook_task(ctx, live_cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("slot_picker_open_failed"));
        EXPECT_TRUE(std::any_of(logs.begin(), logs.end(), [](const std::string& l) {
            return l.find("已核验当前灶台菜谱") != std::string::npos && l.find("完美") != std::string::npos;
        }));
    }
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_value_cook] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
