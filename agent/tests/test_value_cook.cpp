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

// 14) 非预览模式在实时灶台与库存快照双路径均 fail-closed（零触控、不伪造收益）
PETIT_TEST(value_cook_14_non_preview_fail_closed_live_and_pantry) {
    const ResourceResolver resolver(repo_resource_dir(), {});
    StaticFrameSource frames(make_live_stove_frame(resolver, petit::CookingDetector::kSlotSwatchNormalBgr));
    CountingTouchBackend touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    StaticClock clock;
    petit::CoordMapper mapper(1280, 720);

    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.resolver = &resolver;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    // 1) 实时灶台非预览模式：通过灶台/槽位预检后明确 fail-closed，零触控、零份数、零凑整收益
    const ValueCookConfig live_cfg = ValueCookConfig::from_json(R"({"preview":false,"max_portions":10})");
    const auto live_res = run_value_cook_task(ctx, live_cfg);
    EXPECT_FALSE(live_res.ok);
    EXPECT_FALSE(live_res.preview_only);
    EXPECT_EQ(live_res.stop_reason, std::string("slot_picker_not_implemented"));
    EXPECT_EQ(live_res.rounds_completed, 0);
    EXPECT_EQ(live_res.portions_completed, 0);
    EXPECT_EQ(live_res.total_cost, 0);
    EXPECT_EQ(live_res.total_sale, 0);
    EXPECT_EQ(live_res.total_rounding_tenths, 0);
    EXPECT_FALSE(live_res.used_bought_ingredient);
    EXPECT_EQ(touch_backend.total_ops, 0);
    EXPECT_TRUE(live_res.message.find("preview=true") != std::string::npos);
    EXPECT_TRUE(live_res.message.find("PetitAutoCooking") != std::string::npos);

    // 2) 库存快照非预览模式：保留算出的 planned_schedule，同时 fail-closed 且零触控、不伪造已做份数或凑整收益
    ValueCookConfig pantry_cfg = ValueCookConfig::from_json(R"({"least":"best","keep":2,"preview":false})");
    ValueCookPantrySpec pantry{};
    pantry.dish_name = "时鱼汤";
    pantry.proficiency_tier = 4;
    pantry.units_by_slot = {{kGrass, kTilapia}, {kGrass, kTilapia}};
    pantry.stock = {{kGrass, 12}, {kTilapia, 12}};
    pantry_cfg.pantry = pantry;

    const auto pantry_res = run_value_cook_task(ctx, pantry_cfg);
    EXPECT_FALSE(pantry_res.ok);
    EXPECT_FALSE(pantry_res.preview_only);
    EXPECT_EQ(pantry_res.stop_reason, std::string("slot_picker_not_implemented"));
    EXPECT_EQ(pantry_res.rounds_completed, 0);
    EXPECT_EQ(pantry_res.portions_completed, 0);
    EXPECT_EQ(pantry_res.total_cost, 0);
    EXPECT_EQ(pantry_res.total_sale, 0);
    EXPECT_EQ(pantry_res.total_rounding_tenths, 0);
    EXPECT_FALSE(pantry_res.used_bought_ingredient);
    EXPECT_EQ(pantry_res.planned_schedule.size(), std::size_t{1});
    EXPECT_EQ(pantry_res.planned_schedule[0].portions, 10);
    EXPECT_EQ(touch_backend.total_ops, 0);
    EXPECT_TRUE(std::any_of(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("自动换料尚未标定") != std::string::npos;
    }));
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
