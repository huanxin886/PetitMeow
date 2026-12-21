#include "petit/cooking_plan_runner.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace petit {

namespace {

const char* rank_colour_label(int rank) {
    static constexpr const char* kColours[4] = {"白", "蓝", "紫", "金"};
    if (rank < 0 || rank >= 4) return "未知";
    return kColours[rank];
}

std::string stars_label(int stars) {
    return stars > 0 ? (std::to_string(stars) + " 星") : std::string();
}

std::string join_ints_cn(const std::vector<int>& vals) {
    std::string out;
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (i > 0) out += "、";
        out += std::to_string(vals[i]);
    }
    return out;
}

} // namespace

// ---- #954 / #1225 料理库存扫描与行级缺漏诊断 ----

void InventoryScanStack::merge(const InventoryScanCell& cell) {
    if (cell.rank != rank) {
        conflict = "品质不同";
    }
    if (!name.has_value()) {
        name = cell.name;
    } else if (cell.name.has_value() && *cell.name != *name) {
        conflict = "名字不同（" + *name + " / " + *cell.name + "）";
    }
    if (stars == 0) {
        stars = cell.stars;
    } else if (cell.stars != 0 && cell.stars != stars) {
        conflict = "星级不同（" + std::to_string(stars) + " / " + std::to_string(cell.stars) + "）";
    }
    if (!count.has_value()) {
        count = cell.count;
    } else if (cell.count.has_value() && *cell.count != *count) {
        conflict = "数量不同（" + std::to_string(*count) + " / " + std::to_string(*cell.count) + "）";
    }
}

bool InventoryScanStack::is_read() const {
    return conflict.empty() && name.has_value() && count.has_value();
}

std::vector<InventoryScanFailure> InventoryScanTally::add(const InventoryScanPageReading& reading) {
    pages = std::max(pages, reading.page);
    std::vector<InventoryScanFailure> failures;
    const std::size_t n = std::min(reading.cells.size(), reading.slots.size());
    for (std::size_t i = 0; i < n; ++i) {
        const auto& cell = reading.cells[i];
        const auto& slot = reading.slots[i];
        auto it = stacks.find(slot);
        if (it == stacks.end()) {
            InventoryScanStack s{};
            s.rank = cell.rank;
            s.stars = cell.stars;
            s.name = cell.name;
            s.count = cell.count;
            it = stacks.emplace(slot, std::move(s)).first;
        } else {
            it->second.merge(cell);
        }
        const auto& stack = it->second;
        if (stack.is_read() || reported.count(slot) > 0) continue;
        reported.insert(slot);

        std::string detail = std::string(rank_colour_label(stack.rank)) + "底";
        if (const std::string sl = stars_label(stack.stars); !sl.empty()) {
            detail += "、" + sl;
        }
        if (!stack.conflict.empty()) {
            failures.push_back(InventoryScanFailure{
                "count", slot, "一格食材两次读到的" + stack.conflict + "（" + detail + "）"});
        } else if (!stack.name.has_value()) {
            const std::string cnt = stack.count.has_value()
                ? ("，数量 " + std::to_string(*stack.count))
                : std::string();
            failures.push_back(InventoryScanFailure{
                "icon", slot, "一格食材图标没认出（" + detail + cnt + "）"});
        } else {
            const std::string sl = stars_label(stack.stars);
            const std::string sp = sl.empty() ? std::string() : ("（" + sl + "）");
            failures.push_back(InventoryScanFailure{
                "count", slot, *stack.name + sp + "的数量没读清"});
        }
    }
    return failures;
}

std::vector<std::pair<int, int>> InventoryScanTally::gaps(int columns) const {
    std::vector<std::pair<int, int>> out;
    if (stacks.empty() || columns <= 0) return out;
    int max_row = 0;
    for (const auto& [slot, _] : stacks) {
        max_row = std::max(max_row, slot.first);
    }
    for (int r = 0; r <= max_row; ++r) {
        int last_col = columns - 1;
        if (r == max_row) {
            last_col = -1;
            for (const auto& [slot, _] : stacks) {
                if (slot.first == r) last_col = std::max(last_col, slot.second);
            }
        }
        for (int c = 0; c <= last_col; ++c) {
            if (stacks.find({r, c}) == stacks.end()) {
                out.emplace_back(r, c);
            }
        }
    }
    return out;
}

std::vector<std::string> explain_inventory_scan_gaps(
    const std::vector<std::pair<int, int>>& gaps,
    const std::map<int, std::pair<int, int>>& spans) {
    std::map<int, std::vector<int>> by_row;
    for (const auto& [row, col] : gaps) {
        by_row[row].push_back(col + 1);
    }
    std::vector<std::string> lines;
    lines.reserve(by_row.size());
    for (auto& [row, cols] : by_row) {
        std::sort(cols.begin(), cols.end());
        const std::string where =
            "第 " + std::to_string(row + 1) + " 行第 " + join_ints_cn(cols) + " 格没有找到格子";
        std::vector<int> covering_pages;
        for (const auto& [page, range] : spans) {
            if (range.first <= row && row <= range.second) {
                covering_pages.push_back(page);
            }
        }
        std::sort(covering_pages.begin(), covering_pages.end());
        if (!covering_pages.empty()) {
            lines.push_back(where + "：第 " + join_ints_cn(covering_pages) +
                            " 屏认出的行范围包括这一行，可能是格子的外圈没认出来。");
        } else {
            lines.push_back(
                where +
                "：没有哪一屏认出的行范围包括这一行，可能是翻页时行数算错了，也可能是某一屏首尾整行都没认出来。");
        }
    }
    return lines;
}

// ---- #954 菜谱目录扫描完整性校验 ----

bool RecipeTabReading::complete() const {
    return ended && counts.has_value() && missed == 0 && mastered >= counts->first;
}

RecipeScanChanges compute_recipe_scan_changes(
    const std::vector<RecipeTabReading>& readings,
    const std::map<std::string, std::vector<std::string>>& categories) {
    RecipeScanChanges out{};
    for (const auto& r : readings) {
        for (const auto& [name, tier] : r.tiers) {
            out.unlocked[name] = tier;
        }
        if (r.complete()) {
            if (const auto it = categories.find(r.category); it != categories.end()) {
                for (const auto& name : it->second) {
                    if (r.tiers.find(name) == r.tiers.end()) {
                        out.locked.push_back(name);
                    }
                }
            }
        } else if (!r.ended) {
            out.notes.push_back("「" + r.label + "」没有翻到列表底部，未读到的菜不改记录");
        } else if (!r.counts.has_value()) {
            out.notes.push_back("「" + r.label + "」没有显示收集数，未读到的菜不改记录");
        } else {
            out.notes.push_back("「" + r.label + "」已掌握 " + std::to_string(r.mastered) + "/" +
                                std::to_string(r.counts->first) + "，有 " + std::to_string(r.missed) +
                                " 张没读出菜名，未读到的菜不改记录");
        }
    }
    return out;
}

// ---- #955 按星级保留数量与食材预算计算 ----

bool IngredientReserve::by_star() const {
    if (stars.has_value()) return true;
    for (int v : keep) {
        if (v > 0) return true;
    }
    return false;
}

bool IngredientReserve::empty() const {
    return !by_star() && total <= 0;
}

bool IngredientReserve::allows(int star_level, int max_stars) const {
    if (!by_star()) {
        return star_level <= max_stars;
    }
    if (star_level == 0) {
        const bool any_star_keep = keep[1] > 0 || keep[2] > 0 || keep[3] > 0;
        return !stars.has_value() && !any_star_keep;
    }
    if (stars.has_value()) {
        return std::find(stars->begin(), stars->end(), star_level) != stars->end();
    }
    return star_level <= max_stars;
}

int IngredientReserve::kept(int star_level) const {
    if (star_level >= 0 && star_level < static_cast<int>(keep.size())) {
        return std::max(0, keep[static_cast<std::size_t>(star_level)]);
    }
    return 0;
}

std::string IngredientReserve::describe() const {
    if (!by_star()) {
        return total > 0 ? ("所有星级合计留 " + std::to_string(total) + " 个") : std::string();
    }
    std::string out;
    if (stars.has_value() && !stars->empty()) {
        out += "只用 ";
        for (std::size_t i = 0; i < stars->size(); ++i) {
            if (i > 0) out += "、";
            out += std::to_string((*stars)[i]) + "★";
        }
    }
    std::string kept_part;
    for (int s = 0; s < 4; ++s) {
        if (keep[static_cast<std::size_t>(s)] <= 0) continue;
        if (!kept_part.empty()) kept_part += "、";
        if (s > 0) {
            kept_part += std::to_string(s) + "★ 留 " + std::to_string(keep[static_cast<std::size_t>(s)]) + " 个";
        } else {
            kept_part += "留 " + std::to_string(keep[static_cast<std::size_t>(s)]) + " 个";
        }
    }
    if (!kept_part.empty()) {
        if (!out.empty()) out += "，";
        out += kept_part;
    }
    return out;
}

std::string IngredientPoolBudget::describe() const {
    const std::string level = (stars.has_value() && *stars > 0)
        ? (std::to_string(*stars) + "★ ")
        : std::string();
    if (keep > 0 && total.has_value()) {
        return level + "共 " + std::to_string(*total) + " 个、留 " + std::to_string(keep) +
               " 个、可用 " + std::to_string(usable) + " 个";
    }
    return level + "可用 " + std::to_string(usable) + " 个";
}

IngredientStockBudget evaluate_ingredient_stock(
    const std::vector<IngredientStackSpec>& stacks,
    int max_rank,
    int max_stars,
    const IngredientReserve& reserve) {
    IngredientStockBudget out{};
    if (stacks.empty()) {
        out.problem = "out_of_range";
        return out;
    }

    // 1. 筛选允许使用的堆叠（品质 <= max_rank 且星级被 reserve 允许），按星级升序排列。
    for (const auto& s : stacks) {
        if (s.rank <= max_rank && reserve.allows(s.stars, max_stars)) {
            out.allowed.push_back(s);
        }
    }
    std::stable_sort(out.allowed.begin(), out.allowed.end(),
                     [](const IngredientStackSpec& a, const IngredientStackSpec& b) {
                         return a.stars < b.stars;
                     });
    if (out.allowed.empty()) {
        out.problem = "out_of_range";
        return out;
    }

    // 2. 允许范围内的任何堆叠数量未读清 → unreadable。
    for (const auto& s : out.allowed) {
        if (!s.units.has_value()) {
            out.problem = "unreadable";
            return out;
        }
        out.in_range += std::max(0, *s.units);
    }

    // 3. 按星级池或旧版全星级合计计算保留数量。
    if (!reserve.by_star()) {
        const int keep = std::max(0, reserve.total);
        std::optional<int> tot;
        if (keep > 0) {
            int sum = 0;
            for (const auto& s : stacks) {
                if (!s.units.has_value()) {
                    out.problem = "reserve_unreadable";
                    return out;
                }
                sum += std::max(0, *s.units);
            }
            tot = sum;
        }
        const int usable = (keep > 0 && tot.has_value())
            ? std::max(0, std::min(out.in_range, *tot - keep))
            : out.in_range;
        out.total = tot;
        out.usable = usable;
        out.pools.push_back(IngredientPoolBudget{std::nullopt, out.in_range, tot, keep, usable});
        return out;
    }

    // 按星级分池：每个出现于 allowed 的星级单独扣减其 keep。
    std::set<int> pool_stars;
    for (const auto& s : out.allowed) pool_stars.insert(s.stars);
    for (int st : pool_stars) {
        int in_range = 0;
        for (const auto& s : out.allowed) {
            if (s.stars == st) in_range += std::max(0, *s.units);
        }
        const int keep = reserve.kept(st);
        std::optional<int> tot;
        if (keep > 0) {
            int sum = 0;
            for (const auto& s : stacks) {
                if (s.stars != st) continue;
                if (!s.units.has_value()) {
                    out.problem = "reserve_unreadable";
                    return out;
                }
                sum += std::max(0, *s.units);
            }
            tot = sum;
        }
        const int usable = (keep > 0 && tot.has_value())
            ? std::max(0, std::min(in_range, *tot - keep))
            : in_range;
        out.usable += usable;
        out.pools.push_back(IngredientPoolBudget{st, in_range, tot, keep, usable});
    }
    return out;
}

std::vector<int> split_portions_to_batches(int portions, int max_batch) {
    std::vector<int> batches;
    if (portions <= 0 || max_batch <= 0) return batches;
    int rem = portions;
    while (rem > 0) {
        const int take = std::min(rem, max_batch);
        batches.push_back(take);
        rem -= take;
    }
    return batches;
}

CookPlanOutcome classify_cook_stop_reason(std::string_view stop_reason) {
    if (stop_reason == "cook_start_unknown" ||
        stop_reason == "cook_other_dish" ||
        stop_reason == "cook_unverified") {
        return CookPlanOutcome::Unknown;
    }
    if (stop_reason.empty() ||
        stop_reason == "portions_reached" ||
        stop_reason == "max_rounds_reached" ||
        stop_reason == "ingredients_exhausted" ||
        stop_reason == "daily_proficiency_full" ||
        stop_reason == "backpack_full" ||
        stop_reason == "plan_completed" ||
        stop_reason == "manual_stop") {
        return CookPlanOutcome::Done;
    }
    if (stop_reason == "hq_warning_modal" ||
        stop_reason == "blue_slot" ||
        stop_reason == "purple_slot" ||
        stop_reason == "gold_slot" ||
        stop_reason == "radiant_slot" ||
        stop_reason == "no_slots" ||
        stop_reason == "unknown_slot" ||
        stop_reason == "ingredient_choice_failed" ||
        stop_reason == "free_cook_skipped" ||
        stop_reason == "not_explored") {
        return CookPlanOutcome::Skipped;
    }
    return CookPlanOutcome::Failed;
}

bool is_quality_cap_stop(std::string_view stop_reason) {
    return stop_reason == "hq_warning_modal" ||
           stop_reason == "blue_slot" ||
           stop_reason == "purple_slot" ||
           stop_reason == "gold_slot" ||
           stop_reason == "radiant_slot";
}

} // namespace petit
