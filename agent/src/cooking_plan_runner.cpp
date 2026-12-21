#include "petit/cooking_plan_runner.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "task_internal.hpp"

namespace petit {

namespace {

constexpr RoiSpec kRecipeListRoi720{Anchor::TopLeft, 48.0, 128.0, 380.0, 520.0};
constexpr RoiSpec kIngredientStockRoi720{Anchor::TopRight, -460.0, 140.0, 420.0, 460.0};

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

std::string trim_copy(std::string_view sv) {
    std::size_t a = 0;
    std::size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a])) != 0) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])) != 0) --b;
    return std::string(sv.substr(a, b - a));
}

bool has_enough_ingredients(const CookingPlanEntry& entry,
                            const CookingInventorySnapshot& inventory) {
    if (!inventory.recognized || inventory.ingredient_counts.empty() || entry.ingredients.empty()) {
        return true;
    }
    for (const auto& req : entry.ingredients) {
        if (req.name.empty() || req.count <= 0) continue;
        const auto it = inventory.ingredient_counts.find(req.name);
        if (it == inventory.ingredient_counts.end() || it->second < req.count) {
            return false;
        }
    }
    return true;
}

int max_batches_for_entry(const CookingPlanEntry& entry,
                          const CookingInventorySnapshot& inventory,
                          int remaining_target) {
    if (remaining_target <= 0) return 0;
    int cap = remaining_target;
    if (inventory.recognized && !inventory.ingredient_counts.empty() && !entry.ingredients.empty()) {
        for (const auto& req : entry.ingredients) {
            if (req.name.empty() || req.count <= 0) continue;
            const auto it = inventory.ingredient_counts.find(req.name);
            if (it == inventory.ingredient_counts.end()) return 0;
            cap = std::min(cap, it->second / req.count);
        }
    }
    return std::max(0, cap);
}

std::optional<Point> locate_recipe_in_list(TaskContext& ctx,
                                           const ImageView& frame_bgr,
                                           std::string_view recipe_name) {
    if (!ctx.ocr || !ctx.mapper || frame_bgr.empty() || recipe_name.empty()) {
        return std::nullopt;
    }
    const Rect roi = ctx.mapper->map_roi(kRecipeListRoi720);
    if (roi.empty()) return std::nullopt;
    const auto ocr_res = ctx.ocr->recognize(frame_bgr, roi);
    for (const auto& box : ocr_res) {
        if (box.text.find(recipe_name) != std::string::npos) {
            return box.box.center();
        }
    }
    return std::nullopt;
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

bool is_ingredient_allowed_for_appliance(std::string_view tag_or_category,
                                         std::string_view appliance) {
    if (appliance == "juicer") {
        if (tag_or_category == "aquatic" ||
            tag_or_category == "any_fish" ||
            tag_or_category == "freshwater_fish" ||
            tag_or_category == "sea_fish" ||
            tag_or_category == "any_seafood" ||
            tag_or_category == "crab" ||
            tag_or_category == "shrimp" ||
            tag_or_category == "lobster" ||
            tag_or_category == "sea_urchin" ||
            tag_or_category == "meat") {
            return false;
        }
    }
    return true;
}

bool is_material_allowed_for_appliance(std::string_view category,
                                       const std::vector<std::string>& cooking_tags,
                                       std::string_view appliance) {
    if (appliance != "juicer") return true;
    if (category == "aquatic") return false;
    bool has_shellfish = false;
    for (const auto& tag : cooking_tags) {
        if (tag == "shellfish") {
            has_shellfish = true;
            break;
        }
    }
    if (has_shellfish) return true;
    for (const auto& tag : cooking_tags) {
        if (!is_ingredient_allowed_for_appliance(tag, appliance)) {
            return false;
        }
    }
    return true;
}

std::vector<int> inventory_tabs_for_slot(const std::vector<std::string>& accepts,
                                         std::string_view appliance) {
    bool is_mixed = false;
    for (const auto& tag : accepts) {
        if (tag == "veg_dish" || tag == "meat_dish") {
            is_mixed = true;
            break;
        }
    }
    if (is_mixed) {
        if (appliance == "juicer") {
            return {1, 5, 6, 2, 7, 4};
        }
        return {1, 5, 6, 2, 7, 4, 3};
    }

    // 与上游 INVENTORY_TABS 保持一致：1=果蔬/水果, 2=肉蛋奶, 3=鱼类, 4=贝类海产, 5=蘑菇, 6=花卉, 7=谷物/调料
    std::vector<int> tabs;
    auto push_unique = [&](int idx) {
        if (appliance == "juicer" && idx == 3) return;
        if (std::find(tabs.begin(), tabs.end(), idx) == tabs.end()) {
            tabs.push_back(idx);
        }
    };
    for (const auto& tag : accepts) {
        if (!is_ingredient_allowed_for_appliance(tag, appliance)) {
            continue;
        }
        if (tag == "any_fish" || tag == "freshwater_fish" || tag == "sea_fish" || tag == "aquatic") {
            push_unique(3);
        } else if (tag == "shellfish" || tag == "coastal" || tag == "any_seafood" ||
                   tag == "crab" || tag == "shrimp" || tag == "lobster" || tag == "sea_urchin") {
            push_unique(4);
        } else if (tag == "mushroom") {
            push_unique(5);
        } else if (tag == "flower") {
            push_unique(6);
        } else if (tag == "any_fruit" || tag == "apple" || tag == "vegetable") {
            push_unique(1);
        } else if (tag == "meat" || tag == "egg" || tag == "milk") {
            push_unique(2);
        } else if (!tag.empty()) {
            push_unique(7);
        }
    }
    return tabs;
}

FreeCookPlanDecision evaluate_free_cook_entry(const CookingPlanEntry& entry,
                                              bool in_handbook_collection,
                                              bool handbook_collection_synced) {
    FreeCookPlanDecision out{};
    out.is_free_only = (entry.category == "free");
    if (!out.is_free_only) {
        out.can_cook = true;
        return out;
    }
    if (handbook_collection_synced && !in_handbook_collection) {
        out.can_cook = false;
        out.skip_reason = "not_explored";
        return out;
    }
    out.can_cook = true;
    return out;
}

ExploreCandidateCheck evaluate_explore_candidate(const CookingPlanEntry& entry,
                                                 int max_quality_rank,
                                                 int required_slot_max_rank,
                                                 bool already_learned_or_collected,
                                                 const CookingInventorySnapshot& inventory) {
    ExploreCandidateCheck out{};
    out.free_only = (entry.category == "free");
    if (already_learned_or_collected) {
        out.explorable = false;
        out.skip_reason = "already_learned";
        return out;
    }
    if (required_slot_max_rank > max_quality_rank) {
        out.explorable = false;
        out.skip_reason = "quality_above_cap";
        return out;
    }
    for (const auto& req : entry.ingredients) {
        if (!is_ingredient_allowed_for_appliance(req.name, entry.appliance)) {
            out.explorable = false;
            out.skip_reason = "insufficient_ingredients";
            return out;
        }
    }
    if (!has_enough_ingredients(entry, inventory)) {
        out.explorable = false;
        out.skip_reason = "insufficient_ingredients";
        return out;
    }
    out.explorable = true;
    return out;
}

std::map<std::string, int> consume_unlock_ingredients(
    CookingInventorySnapshot& inventory,
    const FreeCookUnlockOutcome& outcome,
    std::string* log_summary_out) {
    std::map<std::string, int> totals;
    if (outcome.used.empty()) {
        if (log_summary_out) log_summary_out->clear();
        return totals;
    }

    std::vector<std::string> order;
    for (const auto& u : outcome.used) {
        if (u.name.empty() || u.units <= 0) continue;
        if (totals.find(u.name) == totals.end()) {
            order.push_back(u.name);
        }
        totals[u.name] += u.units;
        auto it = inventory.ingredient_counts.find(u.name);
        if (it != inventory.ingredient_counts.end()) {
            it->second = std::max(0, it->second - u.units);
        }
    }

    if (log_summary_out) {
        if (order.empty()) {
            log_summary_out->clear();
        } else {
            std::string summary = "库存记录已扣掉解锁用掉的：";
            for (std::size_t i = 0; i < order.size(); ++i) {
                if (i > 0) summary += "、";
                summary += order[i] + " " + std::to_string(totals[order[i]]) + " 个";
            }
            summary += "。";
            *log_summary_out = std::move(summary);
        }
    }
    return totals;
}

Result<CookingPlanSpec> parse_cooking_plan_json(std::string_view json_text) {
    CookingPlanSpec spec{};
    const std::string trimmed = trim_copy(json_text);
    if (trimmed.empty()) {
        return Result<CookingPlanSpec>::success(std::move(spec));
    }
    auto parsed = parse_json(trimmed);
    if (!parsed.ok()) {
        return Result<CookingPlanSpec>::failure("cooking plan json parse error: " + parsed.error);
    }
    const JsonValue& root = parsed.value;
    if (root.is_object()) {
        if (const auto* fb = root.find("fallback_to_selected"); fb && fb->is_bool()) {
            spec.fallback_to_selected = fb->as_bool(true);
        }
        if (const auto* ex = root.find("explore_unmastered"); ex && ex->is_bool()) {
            spec.explore_unmastered = ex->as_bool(false);
        }
        if (const auto* em = root.find("explore"); em && em->is_bool()) {
            spec.explore_mode = em->as_bool(false);
        }
        if (const auto* ms = root.find("max_stars"); ms && ms->is_number()) {
            spec.max_stars = std::clamp(static_cast<int>(ms->as_int(3)), 1, 3);
        }
        if (const auto* res = root.find("reserves"); res && res->is_object()) {
            for (const auto& [mat_id, val] : res->as_object()) {
                IngredientReserve r{};
                if (val.is_number()) {
                    const int t = static_cast<int>(val.as_int(-1));
                    if (t < 0) {
                        return Result<CookingPlanSpec>::failure("invalid negative reserve for " + mat_id);
                    }
                    r.total = t;
                } else if (val.is_object()) {
                    if (const auto* st = val.find("stars"); st && st->is_array()) {
                        std::vector<int> allowed_stars;
                        for (const auto& sv : st->as_array()) {
                            const int s = static_cast<int>(sv.as_int(-1));
                            if (s < 1 || s > 3) {
                                return Result<CookingPlanSpec>::failure("invalid reserve star level for " + mat_id);
                            }
                            allowed_stars.push_back(s);
                        }
                        if (allowed_stars.empty()) {
                            return Result<CookingPlanSpec>::failure("empty reserve star range for " + mat_id);
                        }
                        r.stars = std::move(allowed_stars);
                    }
                    if (const auto* kp = val.find("keep"); kp && kp->is_object()) {
                        for (const auto& [sk, sv] : kp->as_object()) {
                            if (sk.size() != 1 || sk[0] < '0' || sk[0] > '3') {
                                return Result<CookingPlanSpec>::failure("invalid reserve keep key for " + mat_id);
                            }
                            const int cnt = static_cast<int>(sv.as_int(-1));
                            if (cnt < 0) {
                                return Result<CookingPlanSpec>::failure("invalid negative reserve keep for " + mat_id);
                            }
                            r.keep[static_cast<std::size_t>(sk[0] - '0')] = cnt;
                        }
                    }
                } else {
                    return Result<CookingPlanSpec>::failure("invalid reserve entry for " + mat_id);
                }
                spec.reserves[mat_id] = std::move(r);
            }
        }
        const JsonValue* arr = root.find("entries");
        if (!arr) arr = root.find("recipes");
        if (arr && arr->is_array()) {
            for (const auto& item : arr->as_array()) {
                if (!item.is_object()) continue;
                CookingPlanEntry e{};
                if (const auto* id = item.find("recipe_id"); id) e.recipe_id = id->as_string();
                if (const auto* nm = item.find("recipe_name"); nm) e.recipe_name = nm->as_string();
                if (const auto* ap = item.find("appliance"); ap) e.appliance = ap->as_string();
                if (const auto* cat = item.find("category"); cat) e.category = cat->as_string();
                if (e.recipe_name.empty()) {
                    if (const auto* nm2 = item.find("name"); nm2) e.recipe_name = nm2->as_string();
                }
                if (e.recipe_id.empty()) e.recipe_id = e.recipe_name;
                if (const auto* tc = item.find("target_count"); tc) e.target_count = static_cast<int>(tc->as_int(0));
                if (e.target_count == 0) {
                    if (const auto* pt = item.find("portions"); pt) e.target_count = static_cast<int>(pt->as_int(0));
                }
                if (e.target_count == 0) {
                    if (const auto* c2 = item.find("count"); c2) e.target_count = static_cast<int>(c2->as_int(0));
                }
                if (e.target_count < 0) {
                    return Result<CookingPlanSpec>::failure("negative portion count for " + e.recipe_name);
                }
                e.target_count = std::min(e.target_count, kCookMaxPortions);
                if (const auto* m = item.find("mastered"); m && m->is_bool()) e.mastered = m->as_bool(false);
                if (const auto* uf = item.find("unlock_first"); uf && uf->is_bool()) e.unlock_first = uf->as_bool(false);
                if (!e.unlock_first) {
                    if (const auto* ul = item.find("unlock"); ul && ul->is_bool()) e.unlock_first = ul->as_bool(false);
                }
                if (const auto* ings = item.find("ingredients"); ings && ings->is_array()) {
                    for (const auto& ing : ings->as_array()) {
                        if (!ing.is_object()) continue;
                        PlanIngredientReq req{};
                        if (const auto* iname = ing.find("name"); iname) req.name = iname->as_string();
                        if (const auto* icnt = ing.find("count"); icnt) req.count = static_cast<int>(icnt->as_int(1));
                        if (!req.name.empty() && req.count > 0) {
                            e.ingredients.push_back(std::move(req));
                        }
                    }
                }
                if (!e.recipe_name.empty() && e.target_count > 0) {
                    spec.entries.push_back(std::move(e));
                }
            }
        }
    }
    return Result<CookingPlanSpec>::success(std::move(spec));
}

std::map<std::string, int> parse_inventory_counts_from_texts(const std::vector<std::string>& lines) {
    std::map<std::string, int> out;
    for (const auto& raw : lines) {
        const std::string line = trim_copy(raw);
        if (line.empty()) continue;

        // 提取末尾或 'x'/'×' 后的非负整数（如 "番茄 x12" / "鸡蛋×5" / "牛奶 8/10"）。
        std::size_t num_start = std::string::npos;
        std::size_t num_end = std::string::npos;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (std::isdigit(static_cast<unsigned char>(line[i])) != 0) {
                num_start = i;
                std::size_t j = i;
                while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j])) != 0) ++j;
                num_end = j;
                break;
            }
        }
        if (num_start == std::string::npos || num_start == 0) continue;

        int val = 0;
        for (std::size_t k = num_start; k < num_end; ++k) {
            val = val * 10 + (line[k] - '0');
            if (val > 99999) break;
        }
        std::string name = line.substr(0, num_start);
        // 去除尾部 'x'/'X'/'×'（UTF-8 \xC3\x97）和空白
        while (!name.empty()) {
            if (name.size() >= 2 &&
                static_cast<unsigned char>(name[name.size() - 2]) == 0xC3 &&
                static_cast<unsigned char>(name[name.size() - 1]) == 0x97) {
                name.resize(name.size() - 2);
                continue;
            }
            const char c = name.back();
            if (c == ' ' || c == '\t' || c == 'x' || c == 'X' || c == ':' || c == '*') {
                name.pop_back();
                continue;
            }
            break;
        }
        name = trim_copy(name);
        if (!name.empty()) {
            out[name] = val;
        }
    }
    return out;
}

void parse_proficiency_from_texts(const std::vector<std::string>& lines,
                                  std::map<std::string, int>& proficiency_out,
                                  std::vector<std::string>& unmastered_out) {
    for (const auto& raw : lines) {
        const std::string line = trim_copy(raw);
        if (line.empty()) continue;
        const bool is_unmastered =
            line.find("未熟练") != std::string::npos ||
            line.find("未掌握") != std::string::npos ||
            line.find("Unmastered") != std::string::npos;
        const bool is_mastered =
            !is_unmastered && (line.find("已熟练") != std::string::npos ||
                               line.find("Mastered") != std::string::npos);
        if (!is_unmastered && !is_mastered) continue;

        std::string name = line;
        for (const char* tok : {"未熟练", "未掌握", "已熟练", "Unmastered", "Mastered", ":", "："}) {
            if (const auto pos = name.find(tok); pos != std::string::npos) {
                name.erase(pos);
            }
        }
        name = trim_copy(name);
        if (name.empty()) continue;
        if (is_mastered) {
            proficiency_out[name] = 100;
        } else {
            proficiency_out[name] = 0;
            if (std::find(unmastered_out.begin(), unmastered_out.end(), name) == unmastered_out.end()) {
                unmastered_out.push_back(name);
            }
        }
    }
}

CookingInventorySnapshot recognize_inventory_and_proficiency(TaskContext& ctx,
                                                           const ImageView& frame_bgr) {
    CookingInventorySnapshot snap{};
    if (!ctx.ocr || !ctx.mapper || frame_bgr.empty()) {
        return snap;
    }

    const Rect stock_roi = ctx.mapper->map_roi(kIngredientStockRoi720);
    if (!stock_roi.empty()) {
        const auto r = ctx.ocr->recognize(frame_bgr, stock_roi);
        std::vector<std::string> lines;
        lines.reserve(r.size());
        for (const auto& b : r) lines.push_back(b.text);
        snap.ingredient_counts = parse_inventory_counts_from_texts(lines);
    }

    const Rect list_roi = ctx.mapper->map_roi(kRecipeListRoi720);
    if (!list_roi.empty()) {
        const auto r = ctx.ocr->recognize(frame_bgr, list_roi);
        std::vector<std::string> lines;
        lines.reserve(r.size());
        for (const auto& b : r) lines.push_back(b.text);
        parse_proficiency_from_texts(lines, snap.proficiency_levels, snap.unmastered_recipes);
    }

    snap.recognized = !snap.ingredient_counts.empty() || !snap.proficiency_levels.empty();
    return snap;
}

std::optional<CookingPlanStepChoice> select_next_planned_recipe(
    const CookingPlanSpec& spec,
    const CookingInventorySnapshot& inventory,
    const std::map<std::string, int>& cooked_counts) {
    // 1. 若开启 explore_unmastered，优先挑选计划中未熟练且库存足够的菜谱。
    if (spec.explore_unmastered) {
        for (const auto& e : spec.entries) {
            const int done = cooked_counts.count(e.recipe_id) ? cooked_counts.at(e.recipe_id) : 0;
            const int rem = e.target_count - done;
            if (rem <= 0) continue;
            const bool unmastered = !e.mastered ||
                std::find(inventory.unmastered_recipes.begin(),
                          inventory.unmastered_recipes.end(),
                          e.recipe_name) != inventory.unmastered_recipes.end();
            if (!unmastered || !has_enough_ingredients(e, inventory)) continue;
            const int batch = max_batches_for_entry(e, inventory, rem);
            if (batch > 0) {
                return CookingPlanStepChoice{e.recipe_id, e.recipe_name, batch, true};
            }
        }
    }

    // 2. 按计划顺序挑选下一道尚未完成且库存充足的菜谱。
    for (const auto& e : spec.entries) {
        const int done = cooked_counts.count(e.recipe_id) ? cooked_counts.at(e.recipe_id) : 0;
        const int rem = e.target_count - done;
        if (rem <= 0) continue;
        if (!has_enough_ingredients(e, inventory)) continue;
        const int batch = max_batches_for_entry(e, inventory, rem);
        if (batch > 0) {
            return CookingPlanStepChoice{e.recipe_id, e.recipe_name, batch, false};
        }
    }
    return std::nullopt;
}

CookingPlanRunResult run_cooking_plan(TaskContext& ctx,
                                      const CookingPlanSpec& spec,
                                      const AutoCookTaskConfig& base_cfg,
                                      const MobileCookingVision* vision_override) {
    CookingPlanRunResult out{};
    if (spec.entries.empty()) {
        const AutoCookTaskResult r = run_auto_cook_task(ctx, base_cfg, vision_override);
        out.ok = r.ok;
        out.used_fallback = true;
        out.dishes_completed = r.dishes_completed;
        out.stop_reason = r.stop_reason;
        out.message = r.message;
        return out;
    }

    std::map<std::string, int> cooked_counts;
    int guard_loops = 0;
    int consecutive_quality_blocks = 0;
    constexpr int kMaxPlanLoops = 32;

    while (!ctx.should_stop() && guard_loops++ < kMaxPlanLoops) {
        const auto frame = ctx.frames ? ctx.frames->capture() : Result<Image>::failure("no screen");
        if (!frame.ok()) {
            out.ok = false;
            out.stop_reason = "capture_failed";
            out.message = "烹饪计划截屏失败";
            return out;
        }
        const CookingInventorySnapshot inv = recognize_inventory_and_proficiency(ctx, frame.value.view());
        const auto choice = select_next_planned_recipe(spec, inv, cooked_counts);
        if (!choice.has_value()) {
            if (out.recipes_attempted == 0 && spec.fallback_to_selected) {
                detail::emit_warn(ctx, "烹饪计划未匹配到可执行菜谱，回退至当前选中菜谱。");
                const AutoCookTaskResult fb = run_auto_cook_task(ctx, base_cfg, vision_override);
                out.ok = fb.ok;
                out.used_fallback = true;
                out.dishes_completed += fb.dishes_completed;
                out.stop_reason = fb.stop_reason;
                out.message = fb.message;
                return out;
            }
            out.stop_reason = "plan_completed";
            out.message = "烹饪计划已完成";
            return out;
        }

        const auto pt = locate_recipe_in_list(ctx, frame.value.view(), choice->recipe_name);
        if (!pt.has_value()) {
            if (spec.fallback_to_selected) {
                detail::emit_warn(ctx, "未在菜谱列表中识别到「" + choice->recipe_name + "」，回退至当前选中菜谱。");
                const AutoCookTaskResult fb = run_auto_cook_task(ctx, base_cfg, vision_override);
                out.ok = fb.ok;
                out.used_fallback = true;
                out.dishes_completed += fb.dishes_completed;
                out.stop_reason = fb.stop_reason;
                out.message = fb.message;
                return out;
            }
            out.ok = false;
            out.stop_reason = "recipe_not_found";
            out.message = "未识别到目标菜谱：" + choice->recipe_name;
            return out;
        }

        if (ctx.touch) {
            (void)ctx.touch->click(pt->x, pt->y);
        }
        if (ctx.clock) {
            ctx.clock->sleep_s(0.35);
        }

        AutoCookTaskConfig step_cfg = base_cfg;
        step_cfg.max_dishes = choice->batch_count;
        const AutoCookTaskResult step_res = run_auto_cook_task(ctx, step_cfg, vision_override);
        ++out.recipes_attempted;
        out.dishes_completed += step_res.dishes_completed;
        cooked_counts[choice->recipe_id] += std::max(1, step_res.dishes_completed);
        const CookPlanOutcome outcome = classify_cook_stop_reason(step_res.stop_reason);
        if (outcome == CookPlanOutcome::Unknown) {
            out.ok = false;
            out.stop_reason = step_res.stop_reason;
            out.message = step_res.message;
            return out;
        }
        if (is_quality_cap_stop(step_res.stop_reason)) {
            if (++consecutive_quality_blocks >= kCookQualityBlockLimit) {
                out.ok = true;
                out.stop_reason = step_res.stop_reason;
                out.message = "连续 3 道菜触发品质上限保护，结束烹饪计划";
                return out;
            }
            continue;
        }
        consecutive_quality_blocks = 0;
        if (!step_res.ok && outcome == CookPlanOutcome::Failed) {
            out.ok = false;
            out.stop_reason = step_res.stop_reason;
            out.message = step_res.message;
            return out;
        }
    }

    out.stop_reason = ctx.should_stop() ? "manual_stop" : "plan_completed";
    out.message = "烹饪计划执行结束";
    return out;
}

} // namespace petit
