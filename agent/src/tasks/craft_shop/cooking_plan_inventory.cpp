#include "petit/cooking_plan_runner.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/runtime_file_utils.hpp"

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

// ---- #955 / #1494 按星级保留数量、所有鱼类逐星保留与食材预算计算 ----

bool IngredientReserve::by_star() const {
    if (stars.has_value()) return true;
    for (int v : keep) {
        if (v > 0 || v == kCookKeepAll) return true;
    }
    return false;
}

bool IngredientReserve::empty() const {
    return !by_star() && total <= 0;
}

bool IngredientReserve::is_keep_all(int star_level) const {
    if (star_level >= 0 && star_level < static_cast<int>(keep.size())) {
        return keep[static_cast<std::size_t>(star_level)] == kCookKeepAll;
    }
    return false;
}

bool IngredientReserve::allows(int star_level, int max_stars) const {
    if (is_keep_all(star_level)) {
        return false;
    }
    if (!by_star()) {
        return star_level <= max_stars;
    }
    if (star_level == 0) {
        const bool any_star_keep =
            keep[1] != 0 || keep[2] != 0 || keep[3] != 0;
        return !stars.has_value() && !any_star_keep;
    }
    if (stars.has_value()) {
        return std::find(stars->begin(), stars->end(), star_level) != stars->end();
    }
    return star_level <= max_stars;
}

int IngredientReserve::kept(int star_level) const {
    if (star_level >= 0 && star_level < static_cast<int>(keep.size())) {
        const int v = keep[static_cast<std::size_t>(star_level)];
        if (v == kCookKeepAll) return kCookKeepAll;
        return std::max(0, v);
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
        const int v = keep[static_cast<std::size_t>(s)];
        if (v == 0) continue;
        if (!kept_part.empty()) kept_part += "、";
        const std::string qty_desc = (v == kCookKeepAll) ? std::string("全部保留") : ("留 " + std::to_string(v) + " 个");
        if (s > 0) {
            kept_part += std::to_string(s) + "★ " + qty_desc;
        } else {
            kept_part += qty_desc;
        }
    }
    if (!kept_part.empty()) {
        if (!out.empty()) out += "，";
        out += kept_part;
    }
    return out;
}

IngredientReserve merge_fish_reserve(const IngredientReserve& own,
                                     const IngredientReserve& all_fish,
                                     bool is_fish) {
    if (!is_fish || all_fish.empty()) {
        return own;
    }
    IngredientReserve merged = own;
    if (!merged.stars.has_value() && all_fish.stars.has_value()) {
        merged.stars = all_fish.stars;
    }
    for (std::size_t s = 0; s < merged.keep.size(); ++s) {
        const int own_v = own.keep[s];
        const int shared_v = all_fish.keep[s];
        if (own_v == kCookKeepAll || shared_v == kCookKeepAll) {
            merged.keep[s] = kCookKeepAll;
        } else {
            merged.keep[s] = std::max(std::max(0, own_v), std::max(0, shared_v));
        }
    }
    if (!merged.by_star()) {
        merged.total = std::max(std::max(0, own.total), std::max(0, all_fish.total));
    }
    return merged;
}

std::vector<IngredientGroupMember> expand_slot_materials(
    const std::vector<std::string>& slot_refs,
    const std::map<std::string, IngredientGroupDef>& custom_groups,
    const std::map<std::string, std::vector<std::string>>& preset_tag_members) {
    std::vector<IngredientGroupMember> out;
    std::map<std::string, std::size_t> index_by_id;

    auto append_member = [&](const std::string& raw_id, std::optional<int> max_stars) {
        const std::string id = common::trim_ascii(raw_id);
        if (id.empty()) return;
        std::optional<int> safe_stars;
        if (max_stars.has_value() && *max_stars >= 1 && *max_stars <= 3) {
            safe_stars = *max_stars;
        }
        const auto it = index_by_id.find(id);
        if (it == index_by_id.end()) {
            index_by_id[id] = out.size();
            out.push_back(IngredientGroupMember{id, safe_stars});
        } else if (safe_stars.has_value()) {
            auto& existing = out[it->second].max_stars;
            existing = existing.has_value() ? std::min(*existing, *safe_stars) : safe_stars;
        }
    };

    for (const auto& raw_ref : slot_refs) {
        const std::string ref = common::trim_ascii(raw_ref);
        if (ref.empty()) continue;
        if (ref.rfind(kCookGroupRefPrefix, 0) == 0) {
            const std::string gid = ref.substr(kCookGroupRefPrefix.size());
            if (const auto cit = custom_groups.find(gid); cit != custom_groups.end()) {
                for (const auto& member : cit->second.items) {
                    append_member(member.material_id, member.max_stars);
                }
            } else if (const auto pit = preset_tag_members.find(gid); pit != preset_tag_members.end()) {
                for (const auto& mat_id : pit->second) {
                    append_member(mat_id, std::nullopt);
                }
            }
        } else {
            append_member(ref, std::nullopt);
        }
    }
    return out;
}

bool is_crab_material_token(std::string_view token_or_name) {
    const std::string trimmed = common::trim_ascii(token_or_name);
    if (trimmed.empty()) return false;
    const std::string lower = common::to_lower_ascii(trimmed);
    if (lower == "crab" || lower == "hermit_crab" || lower.find("crab") != std::string::npos) {
        return true;
    }
    if (trimmed.find("蟹") != std::string::npos) {
        return true;
    }
    // 对齐上游 material_prices.json 全部 24 种蟹类 / 寄居蟹物品 ID
    static constexpr std::array<std::string_view, 24> kCrabIds = {
        "43001", "43007", "43020", "43026", "43035", "43036",
        "43037", "43041", "43052", "43060", "43064", "43065",
        "43069", "43072", "43077", "43079", "43090", "43091",
        "43095", "43113", "43116", "43117", "43121", "43133",
    };
    return std::find(kCrabIds.begin(), kCrabIds.end(), trimmed) != kCrabIds.end();
}

bool is_ingredient_allowed_for_slot(std::string_view token_or_name,
                                    std::string_view appliance,
                                    bool is_generic_slot,
                                    bool slot_explicitly_accepts_crab,
                                    bool crab_guard_enabled) {
    if (!is_ingredient_allowed_for_appliance(token_or_name, appliance)) {
        return false;
    }
    if (is_crab_material_token(token_or_name)) {
        if (appliance == "juicer") {
            return false;
        }
        if (crab_guard_enabled && is_generic_slot && !slot_explicitly_accepts_crab) {
            return false;
        }
    }
    return true;
}

bool is_crab_occluded_disc_present(const CrabOccludedDiscMetrics& metrics,
                                   double min_rim_share,
                                   double max_outside_share) {
    return metrics.rim_share >= min_rim_share && metrics.outside_share <= max_outside_share;
}

QuantityDigitCheck classify_quantity_digit_ink(int dark_ink_px, int panel_px, int disc_px) {
    if (dark_ink_px >= 5) {
        return QuantityDigitCheck::HasDigit;
    }
    // #1601：1..4 个深色点可能是蟹钳或鱼尾尖，当底板与圆盘外缘都清晰可见时按无数字（1 个）处理。
    const int need_panel = (dark_ink_px > 0) ? 80 : 20;
    const int need_disc = (dark_ink_px > 0) ? 50 : 15;
    if (panel_px >= need_panel && disc_px >= need_disc) {
        return QuantityDigitCheck::NoDigit;
    }
    return QuantityDigitCheck::Uncertain;
}

bool can_tolerate_single_scan_conflict(bool slider_calibrated,
                                       int conflict_count,
                                       int matching_named_stacks) {
    return slider_calibrated && conflict_count == 1 &&
           matching_named_stacks >= kInventoryConflictEnoughNamed;
}

bool merge_inventory_levels(StarredInventoryRecord& record,
                            const std::map<std::string, std::map<int, int>>& readings,
                            std::string* error_out) {
    if (readings.empty()) return true;
    for (const auto& [material_id, levels] : readings) {
        if (material_id.empty() || levels.empty()) {
            if (error_out) *error_out = "invalid empty material or levels";
            return false;
        }
        const bool unstarred = levels.count(0) > 0;
        const std::size_t expected_size = unstarred ? 1u : 3u;
        for (const auto& [lvl, cnt] : levels) {
            if (cnt < 0 || (unstarred ? (lvl != 0) : (lvl < 1 || lvl > 3))) {
                if (error_out) *error_out = "invalid star level or negative count for " + material_id;
                return false;
            }
        }
        auto it = record.items.find(material_id);
        if (it != record.items.end() && it->second.size() != expected_size) {
            if (error_out) *error_out = "star schema mismatch for " + material_id;
            return false;
        }
        std::set<int> missing = record.unread_levels[material_id];
        if (it == record.items.end()) {
            it = record.items.emplace(material_id, std::vector<int>(expected_size, 0)).first;
            if (record.partial_coverage) {
                if (unstarred) {
                    missing.insert(0);
                } else {
                    missing.insert({1, 2, 3});
                }
            }
        }
        for (const auto& [lvl, cnt] : levels) {
            const std::size_t idx = unstarred ? 0u : static_cast<std::size_t>(lvl - 1);
            it->second[idx] = cnt;
            missing.erase(lvl);
        }
        if (missing.empty()) {
            record.unread_levels.erase(material_id);
        } else {
            record.unread_levels[material_id] = std::move(missing);
        }
    }
    return true;
}

bool is_inventory_level_verified(const StarredInventoryRecord& record,
                                 const std::string& material_id,
                                 int star_level) {
    const auto it = record.items.find(material_id);
    if (it == record.items.end()) {
        return !record.partial_coverage;
    }
    const auto uit = record.unread_levels.find(material_id);
    if (uit != record.unread_levels.end() && uit->second.count(star_level) > 0) {
        return false;
    }
    return true;
}

std::map<std::string, int> consume_starred_inventory(
    StarredInventoryRecord& record,
    const std::map<std::string, std::map<int, int>>& used) {
    std::map<std::string, int> deducted;
    for (const auto& [material_id, levels] : used) {
        auto it = record.items.find(material_id);
        if (it == record.items.end()) continue;
        const bool unstarred = (it->second.size() == 1u);
        for (const auto& [lvl, units] : levels) {
            if (units <= 0) continue;
            if (!is_inventory_level_verified(record, material_id, lvl)) continue;
            if (unstarred && lvl != 0) continue;
            if (!unstarred && (lvl < 1 || lvl > 3)) continue;
            const std::size_t idx = unstarred ? 0u : static_cast<std::size_t>(lvl - 1);
            const int before = it->second[idx];
            const int take = std::min(before, units);
            it->second[idx] = std::max(0, before - units);
            if (take > 0) {
                deducted[material_id] += take;
            }
        }
    }
    return deducted;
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
        stop_reason == "radiant_confirm_modal" ||
        stop_reason == "blue_slot" ||
        stop_reason == "purple_slot" ||
        stop_reason == "gold_slot" ||
        stop_reason == "radiant_slot" ||
        stop_reason == "crab_slot" ||
        stop_reason == "excluded_item_slot" ||
        stop_reason == "no_slots" ||
        stop_reason == "unknown_slot" ||
        stop_reason == "ingredient_choice_failed" ||
        stop_reason == "free_cook_skipped" ||
        stop_reason == "not_explored") {
        return CookPlanOutcome::Skipped;
    }
    // 注：excluded_item_model_unavailable 归为 Failed，立即中止整套计划防止连续白跑后续菜谱。
    return CookPlanOutcome::Failed;
}

bool is_daily_proficiency_full_text(std::string_view text) {
    if (text.empty()) return false;
    std::string compact;
    compact.reserve(text.size());
    for (unsigned char ch : text) {
        if (ch <= ' ' || ch == '\'' || ch == '"' || ch == '.' || ch == ',' || ch == ':' || ch == '!') {
            continue;
        }
        if (ch >= 'A' && ch <= 'Z') {
            compact.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            compact.push_back(static_cast<char>(ch));
        }
    }
    return compact.find("今日熟练度已满") != std::string::npos ||
           compact.find("今日熟練度已滿") != std::string::npos ||
           compact.find("熟练度已满") != std::string::npos ||
           compact.find("熟練度已滿") != std::string::npos ||
           compact.find("todaysproficiencyisfull") != std::string::npos ||
           compact.find("dailyproficiencyisfull") != std::string::npos ||
           compact.find("proficiencyisfull") != std::string::npos;
}

DailyProficiencyTable load_daily_proficiency_table(const ResourceResolver* resolver) {
    DailyProficiencyTable out{};
    if (resolver == nullptr) return out;
    const auto path = resolver->resolve_data("cuisine_proficiency.json");
    if (!path.has_value()) return out;
    std::string content;
    if (!common::read_bounded_file(*path, 64u * 1024u, content)) return out;
    const auto parsed = parse_json(content);
    if (!parsed.ok() || !parsed.value.is_object()) return out;
    const auto& obj = parsed.value;
    auto read_opt = [&](const char* key, std::optional<int>& dst) {
        const auto* v = obj.find(key);
        if (v == nullptr) return;
        if (v->is_null()) {
            dst = std::nullopt;
        } else if (v->is_number()) {
            const int n = v->as_int(0);
            dst = (n > 0) ? std::optional<int>(n) : std::nullopt;
        }
    };
    read_opt("normal", out.normal);
    read_opt("purple", out.purple);
    read_opt("gold", out.gold);
    return out;
}

int resolve_daily_proficiency_portions(std::string_view recipe_quality,
                                       const DailyProficiencyTable& table) {
    const std::string q = common::to_lower_ascii(common::trim_ascii(recipe_quality));
    if (q == "normal") return table.normal.has_value() ? *table.normal : -1;
    if (q == "gold") return table.gold.has_value() ? *table.gold : -1;
    if (q == "purple") return table.purple.has_value() ? *table.purple : -1;
    return -1;
}

std::optional<int> compute_daily_proficiency_cap(int daily_portions, int done_portions) {
    if (daily_portions == 0) return std::nullopt;
    if (daily_portions < 0) return 1;
    return std::max(1, daily_portions - std::max(0, done_portions));
}

bool is_daily_proficiency_unconfirmed(int daily_portions, int done_portions) {
    return daily_portions > 0 && (std::max(0, done_portions) - daily_portions) >= kDailyMakeUpPortions;
}

bool is_quality_cap_stop(std::string_view stop_reason) {
    return stop_reason == "hq_warning_modal" ||
           stop_reason == "radiant_confirm_modal" ||
           stop_reason == "blue_slot" ||
           stop_reason == "purple_slot" ||
           stop_reason == "gold_slot" ||
           stop_reason == "radiant_slot" ||
           stop_reason == "excluded_item_slot";
}

} // namespace petit
