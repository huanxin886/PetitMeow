#include "petit/value_cook.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/runtime_file_utils.hpp"

namespace petit {

namespace {

constexpr std::size_t kMaxTierFileBytes = 1024u * 1024u;

int stock_of(const std::map<ValueUnit, int>& stock, const ValueUnit& unit) noexcept {
    const auto it = stock.find(unit);
    if (it == stock.end() || it->second <= 0) {
        return 0;
    }
    return it->second;
}

int mod5_non_negative(int value) noexcept {
    const int rem = value % 5;
    return rem < 0 ? (rem + 5) : rem;
}

// 槽位内按出现顺序去重，避免重复候选污染 narrower 规模或 _room 计数。
std::vector<ValueUnit> deduplicate_slot(const std::vector<ValueUnit>& slot) {
    std::vector<ValueUnit> out;
    out.reserve(slot.size());
    std::set<ValueUnit> seen;
    for (const auto& u : slot) {
        if (seen.insert(u).second) {
            out.push_back(u);
        }
    }
    return out;
}

struct SlotRemainderClasses {
    std::vector<int> remainder_order;
    std::map<int, std::vector<ValueUnit>> groups;
};

// 仅保留本槽位满足 need 份的前 count 个候选；当菜谱含商店买价食材（肉/蛋/奶）时，
// 额外并入最贵的 count 个候选，防止便宜食材排在前面导致所有组合都卖不过成本。
std::vector<ValueUnit> select_first_candidates(const std::vector<ValueUnit>& units,
                                               const std::map<ValueUnit, int>& stock,
                                               int need,
                                               int count,
                                               bool has_bought) {
    std::vector<ValueUnit> there;
    there.reserve(units.size());
    for (const auto& unit : units) {
        if (stock_of(stock, unit) >= need) {
            there.push_back(unit);
        }
    }
    std::set<ValueUnit> dearest;
    if (has_bought && count > 0 && !there.empty()) {
        std::vector<ValueUnit> by_price = there;
        std::stable_sort(by_price.begin(), by_price.end(),
                         [](const ValueUnit& a, const ValueUnit& b) {
                             return a.price > b.price;
                         });
        const std::size_t take = std::min(by_price.size(), static_cast<std::size_t>(count));
        for (std::size_t i = 0; i < take; ++i) {
            dearest.insert(by_price[i]);
        }
    }
    std::vector<ValueUnit> out;
    out.reserve(there.size());
    for (std::size_t i = 0; i < there.size(); ++i) {
        if (static_cast<int>(i) < count || dearest.count(there[i]) != 0) {
            out.push_back(there[i]);
        }
    }
    return out;
}

bool is_valid_fill_candidate(const std::vector<ValueUnit>& units,
                             const std::map<ValueUnit, int>& stock,
                             int need,
                             const std::set<std::string>& twice,
                             const std::set<std::vector<ValueUnit>>& skipped,
                             bool& all_distinct_names_out) {
    if (value_cook_portions(units, stock) < need) {
        return false;
    }

    std::vector<ValueUnit> sorted_key = units;
    std::sort(sorted_key.begin(), sorted_key.end());
    if (skipped.count(sorted_key) != 0) {
        return false;
    }

    std::map<std::string, int> name_counts;
    std::map<ValueUnit, int> unit_counts;
    int total_price = 0;
    int total_cost = 0;
    for (const auto& u : units) {
        ++name_counts[u.name];
        ++unit_counts[u];
        total_price += u.price;
        total_cost += u.cost();
    }

    // 盈利门控：成品售价必须严格大于总成本（肉/蛋/奶按买价计入成本）。
    if (value_cook_perfect_sale(total_price) <= total_cost) {
        return false;
    }

    // 重复食材规则（#1753 + #1879）：
    // - 不在 twice 中的食材（如鱼类）每格必须不同，即便星级不同也不允许共处两格；
    // - 在 twice 中的食材（唯一选择或无星级水果/蔬菜/花）允许多格复用，但必须为同一星级堆。
    for (const auto& u : units) {
        const int expected_name_count = (twice.count(u.name) != 0) ? unit_counts[u] : 1;
        if (name_counts[u.name] != expected_name_count) {
            return false;
        }
    }

    all_distinct_names_out = (name_counts.size() == units.size());
    return true;
}

// 递归枚举各槽位候选列表的笛卡尔积（对齐 itertools.product 词典序）：
// 优先返回首个各格食材名互异的合法组合；若不存在，则回退首个合法的 twice 复用组合（#1879）。
bool search_fill_product(const std::vector<std::vector<ValueUnit>>& lists,
                         std::size_t slot_idx,
                         std::vector<ValueUnit>& current,
                         const std::map<ValueUnit, int>& stock,
                         int need,
                         const std::set<std::string>& twice,
                         const std::set<std::vector<ValueUnit>>& skipped,
                         std::optional<std::vector<ValueUnit>>& distinct_match,
                         std::optional<std::vector<ValueUnit>>& repeat_fallback) {
    if (slot_idx == lists.size()) {
        bool all_distinct = false;
        if (is_valid_fill_candidate(current, stock, need, twice, skipped, all_distinct)) {
            if (all_distinct) {
                distinct_match = current;
                return true;
            }
            if (!repeat_fallback.has_value()) {
                repeat_fallback = current;
            }
        }
        return false;
    }
    for (const auto& u : lists[slot_idx]) {
        current[slot_idx] = u;
        if (search_fill_product(lists, slot_idx + 1, current, stock, need, twice, skipped,
                                distinct_match, repeat_fallback)) {
            return true;
        }
    }
    return false;
}

std::optional<std::vector<ValueUnit>> fill_slot_lists(
    const std::vector<std::vector<ValueUnit>>& lists,
    const std::map<ValueUnit, int>& stock,
    int need,
    const std::set<std::string>& twice,
    const std::set<std::vector<ValueUnit>>& skipped) {
    if (lists.empty()) {
        return std::nullopt;
    }
    for (const auto& lst : lists) {
        if (lst.empty()) {
            return std::nullopt;
        }
    }
    std::vector<ValueUnit> current(lists.size());
    std::optional<std::vector<ValueUnit>> distinct_match;
    std::optional<std::vector<ValueUnit>> repeat_fallback;
    (void)search_fill_product(lists, 0, current, stock, need, twice, skipped,
                              distinct_match, repeat_fallback);
    if (distinct_match.has_value()) {
        return distinct_match;
    }
    return repeat_fallback;
}

// 两格菜防落单余量计算（#1753 + #1879）：
// 扣除本组后剩余库存仍能凑出最大对数（排除 twice 食材，因其可自配不会落单）。
int compute_two_slot_room(const std::vector<ValueUnit>& units,
                          const std::vector<std::vector<ValueUnit>>& lists,
                          const std::map<ValueUnit, int>& stock,
                          const std::set<std::string>& twice) {
    std::set<ValueUnit> unique_units;
    for (const auto& lst : lists) {
        for (const auto& u : lst) {
            unique_units.insert(u);
        }
    }
    std::map<std::string, int> held;
    int total = 0;
    for (const auto& u : unique_units) {
        const int cnt = stock_of(stock, u);
        held[u.name] += cnt;
        total += cnt;
    }

    int max_single = 0;
    for (const auto& [name, cnt] : held) {
        if (twice.count(name) == 0 && cnt > max_single) {
            max_single = cnt;
        }
    }

    int pairs = std::min(total / 2, total - max_single);
    for (const auto& lst : lists) {
        int list_sum = 0;
        for (const auto& u : lst) {
            list_sum += stock_of(stock, u);
        }
        pairs = std::min(pairs, list_sum);
    }

    std::set<std::string> chosen_names;
    for (const auto& u : units) {
        chosen_names.insert(u.name);
    }
    int max_other_single = 0;
    for (const auto& [name, cnt] : held) {
        if (twice.count(name) == 0 && chosen_names.count(name) == 0 && cnt > max_other_single) {
            max_other_single = cnt;
        }
    }
    return total - pairs - max_other_single;
}

// 槽位对齐（_seated）：在保持各槽位合法的前提下，尽量让上一轮已在槽位中的食材留在原位以减少换料。
std::vector<ValueUnit> seat_units(const std::vector<ValueUnit>& units,
                                  const std::vector<std::set<ValueUnit>>& slot_sets,
                                  const std::vector<ValueUnit>& current) {
    if (current.empty() || units.size() <= 1 || units.size() > 8) {
        return units;
    }
    std::vector<std::size_t> perm(units.size());
    std::iota(perm.begin(), perm.end(), std::size_t{0});

    std::vector<ValueUnit> best_way = units;
    int best_mismatches = std::numeric_limits<int>::max();
    const std::size_t cmp_len = std::min(units.size(), current.size());

    do {
        bool valid = true;
        for (std::size_t i = 0; i < units.size(); ++i) {
            if (slot_sets[i].count(units[perm[i]]) == 0) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            continue;
        }
        int mismatches = 0;
        for (std::size_t i = 0; i < cmp_len; ++i) {
            if (units[perm[i]] != current[i]) {
                ++mismatches;
            }
        }
        if (mismatches < best_mismatches) {
            best_mismatches = mismatches;
            for (std::size_t i = 0; i < units.size(); ++i) {
                best_way[i] = units[perm[i]];
            }
            if (best_mismatches == 0) {
                break;
            }
        }
    } while (std::next_permutation(perm.begin(), perm.end()));

    return best_way;
}

void enumerate_remainder_ways(const std::vector<SlotRemainderClasses>& classes,
                              std::size_t slot_idx,
                              std::vector<int>& current_rems,
                              std::map<int, std::vector<std::vector<int>>>& ways_out) {
    if (slot_idx == classes.size()) {
        int sum_rem = 0;
        for (int r : current_rems) {
            sum_rem += r;
        }
        ways_out[value_cook_rounding_tenths(sum_rem)].push_back(current_rems);
        return;
    }
    for (int rem : classes[slot_idx].remainder_order) {
        current_rems[slot_idx] = rem;
        enumerate_remainder_ways(classes, slot_idx + 1, current_rems, ways_out);
    }
}

struct ComboRankKey {
    std::vector<int> rare; // 按 (unit.tier - easiest[slot]) 降序排列
    int again = 0;         // 重复食材格数（#1879：0 表示各格互异，优于重复）
    bool sub_round = false; // made < kValueCookBatch（满轮优先于不满一轮）
    int taken = 0;         // 占用更窄槽位所需食材的格数（越小越好）
    int neg_made = 0;      // -made（可连做份数越多越好）
    std::vector<ValueUnit> key; // 规范排序后的组合键，保证确定性决胜

    bool operator<(const ComboRankKey& other) const {
        return std::tie(rare, again, sub_round, taken, neg_made, key) <
               std::tie(other.rare, other.again, other.sub_round, other.taken, other.neg_made, other.key);
    }
};

} // namespace

// ---- 1. 凑整数学 ----

int value_cook_perfect_sale(int total_price) noexcept {
    const std::int64_t num = 12LL * static_cast<std::int64_t>(total_price) + 5LL;
    std::int64_t q = num / 10LL;
    const std::int64_t r = num % 10LL;
    if (r < 0) {
        --q;
    }
    return static_cast<int>(q);
}

int value_cook_rounding_tenths(int total_price) noexcept {
    const std::int64_t sale_price = static_cast<std::int64_t>(value_cook_perfect_sale(total_price));
    return static_cast<int>(sale_price * 10LL - 12LL * static_cast<std::int64_t>(total_price));
}

std::string format_value_cook_signed_tenths(int tenths) {
    if (tenths == 0) {
        return "0";
    }
    const bool neg = tenths < 0;
    const std::int64_t abs_val = neg ? -static_cast<std::int64_t>(tenths)
                                     : static_cast<std::int64_t>(tenths);
    const std::int64_t whole = abs_val / 10LL;
    const std::int64_t frac = abs_val % 10LL;
    return std::string(neg ? "-" : "+") + std::to_string(whole) + "." + std::to_string(frac);
}

// ---- 2. 自动续料规则（PR #1879） ----

bool value_cook_stays_in_several(bool starred) noexcept {
    return !starred;
}

std::set<std::string> value_cook_only_choice(
    const std::vector<std::vector<std::string>>& slot_accepts) {
    std::map<std::string, int> sole_counts;
    for (const auto& accepts : slot_accepts) {
        if (accepts.empty()) {
            continue;
        }
        const std::string& first = accepts.front();
        bool all_same = true;
        for (std::size_t i = 1; i < accepts.size(); ++i) {
            if (accepts[i] != first) {
                all_same = false;
                break;
            }
        }
        if (all_same) {
            ++sole_counts[first];
        }
    }
    std::set<std::string> result;
    for (const auto& [name, count] : sole_counts) {
        if (count > 1) {
            result.insert(name);
        }
    }
    return result;
}

bool value_cook_alone_for_refill(const std::vector<int>& shared_indices,
                                 const std::string& name,
                                 const std::vector<std::vector<std::string>>& slot_accepts) {
    if (slot_accepts.empty()) {
        return false;
    }
    const std::set<int> shared(shared_indices.begin(), shared_indices.end());
    for (std::size_t i = 0; i < slot_accepts.size(); ++i) {
        if (shared.count(static_cast<int>(i)) != 0) {
            continue;
        }
        const auto& accepts = slot_accepts[i];
        if (std::find(accepts.begin(), accepts.end(), name) != accepts.end()) {
            return false;
        }
    }
    return true;
}

// ---- 3. 食材分档表加载与过滤 ----

const IngredientTierInfo* IngredientTierTable::find(std::string_view name) const {
    const auto it = by_name.find(std::string(name));
    return (it == by_name.end()) ? nullptr : &it->second;
}

std::optional<int> IngredientTierTable::resolve_kind_limit(std::string_view kind,
                                                           std::string_view tier_id) const {
    const auto it = by_kind.find(std::string(kind));
    if (it == by_kind.end()) {
        return std::nullopt;
    }
    for (const auto& step : it->second) {
        if (step.id == tier_id) {
            return step.level;
        }
    }
    return std::nullopt;
}

Result<IngredientTierTable> load_ingredient_tiers_json(std::string_view json_text) {
    // 兼容可能带 UTF-8 BOM 的配置文件，对齐上游 utf-8-sig 读取语义。
    if (json_text.size() >= 3 &&
        static_cast<unsigned char>(json_text[0]) == 0xEFu &&
        static_cast<unsigned char>(json_text[1]) == 0xBBu &&
        static_cast<unsigned char>(json_text[2]) == 0xBFu) {
        json_text.remove_prefix(3);
    }

    auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::TaskInvalidConfig, "ingredient_tiers.json parse failed: " + parsed.error);
    }
    if (!parsed.value.is_object()) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::TaskInvalidConfig, "ingredient_tiers.json root must be an object");
    }

    IngredientTierTable table{};
    if (const auto* ver = parsed.value.find("version"); ver != nullptr && ver->is_number()) {
        table.version = ver->as_int(0);
    }

    const auto* kinds_val = parsed.value.find("kinds");
    if (kinds_val == nullptr || !kinds_val->is_object()) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::TaskInvalidConfig, "ingredient_tiers.json missing object field 'kinds'");
    }

    for (const auto& [kind, steps_val] : kinds_val->as_object()) {
        if (!steps_val.is_array()) {
            return Result<IngredientTierTable>::failure(
                ErrorCode::TaskInvalidConfig, "ingredient_tiers.json kind '" + kind + "' must be array");
        }
        std::vector<IngredientTierStep> steps;
        std::set<std::string> seen_tier_ids;
        int level = 0;
        for (const auto& tier_val : steps_val.as_array()) {
            if (!tier_val.is_object()) {
                return Result<IngredientTierTable>::failure(
                    ErrorCode::TaskInvalidConfig, "ingredient_tiers.json tier entry must be object");
            }
            const auto* id_val = tier_val.find("id");
            const auto* names_val = tier_val.find("names");
            if (id_val == nullptr || !id_val->is_string() || id_val->as_string().empty() ||
                names_val == nullptr || !names_val->is_array()) {
                return Result<IngredientTierTable>::failure(
                    ErrorCode::TaskInvalidConfig, "ingredient_tiers.json tier missing valid 'id'/'names'");
            }
            const std::string& tier_id = id_val->as_string();
            if (!seen_tier_ids.insert(tier_id).second) {
                return Result<IngredientTierTable>::failure(
                    ErrorCode::TaskInvalidConfig,
                    "ingredient_tiers.json duplicate tier id '" + tier_id + "' in kind '" + kind + "'");
            }
            ++level;
            IngredientTierStep step{};
            step.kind = kind;
            step.id = tier_id;
            step.level = level;
            step.names.reserve(names_val->as_array().size());
            for (const auto& name_val : names_val->as_array()) {
                if (!name_val.is_string() || name_val.as_string().empty()) {
                    return Result<IngredientTierTable>::failure(
                        ErrorCode::TaskInvalidConfig, "ingredient_tiers.json contains non-string name");
                }
                const std::string& item_name = name_val.as_string();
                if (table.by_name.find(item_name) != table.by_name.end()) {
                    return Result<IngredientTierTable>::failure(
                        ErrorCode::TaskInvalidConfig,
                        "ingredient_tiers.json duplicate ingredient '" + item_name + "'");
                }
                step.names.push_back(item_name);
                table.by_name.emplace(item_name, IngredientTierInfo{kind, level, tier_id});
            }
            steps.push_back(std::move(step));
        }
        table.by_kind.emplace(kind, std::move(steps));
    }

    if (table.by_kind.empty() || table.by_name.empty()) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::TaskInvalidConfig, "ingredient_tiers.json has no tiers");
    }
    return Result<IngredientTierTable>::success(std::move(table));
}

Result<IngredientTierTable> load_ingredient_tiers_file(const std::filesystem::path& path) {
    std::string content;
    if (!common::read_bounded_file(path, kMaxTierFileBytes, content)) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::EnvResourceMissing,
            "failed to read ingredient_tiers.json: " + path.generic_string());
    }
    return load_ingredient_tiers_json(content);
}

Result<IngredientTierTable> load_ingredient_tiers_from_resolver(const ResourceResolver* resolver) {
    if (resolver == nullptr) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::EnvResourceMissing, "ResourceResolver is null");
    }
    const auto resolved = resolver->resolve_data("ingredient_tiers.json");
    if (!resolved.has_value()) {
        return Result<IngredientTierTable>::failure(
            ErrorCode::EnvResourceMissing, "data/ingredient_tiers.json not found in ResourceResolver");
    }
    return load_ingredient_tiers_file(*resolved);
}

TierFilterResult filter_allowed_by_tier(const std::vector<std::string>& names,
                                        const IngredientTierTable& table,
                                        const std::map<std::string, int>& kind_limits) {
    std::vector<std::string> ranked;
    ranked.reserve(names.size());
    std::vector<std::string> within;
    within.reserve(names.size());

    for (const auto& name : names) {
        const IngredientTierInfo* info = table.find(name);
        if (info == nullptr) {
            continue;
        }
        ranked.push_back(name);
        const auto limit_it = kind_limits.find(info->kind);
        const int limit = (limit_it != kind_limits.end()) ? limit_it->second : 0;
        if (info->level <= limit) {
            within.push_back(name);
        }
    }

    if (!within.empty()) {
        return TierFilterResult{std::move(within), false};
    }
    if (ranked.empty()) {
        // 肉、蛋、奶等不在分档表内的商店食材，仅在槽位只收它们时原样放行。
        return TierFilterResult{names, false};
    }

    int easiest = std::numeric_limits<int>::max();
    for (const auto& name : ranked) {
        const IngredientTierInfo* info = table.find(name);
        if (info != nullptr && info->level < easiest) {
            easiest = info->level;
        }
    }
    std::vector<std::string> forced_names;
    for (const auto& name : ranked) {
        const IngredientTierInfo* info = table.find(name);
        if (info != nullptr && info->level == easiest) {
            forced_names.push_back(name);
        }
    }
    return TierFilterResult{std::move(forced_names), true};
}

// ---- 4. ValueCombo 与核心规划算法 ----

int ValueCombo::total_price() const noexcept {
    int sum = 0;
    for (const auto& u : units) {
        sum += u.price;
    }
    return sum;
}

int ValueCombo::total_cost() const noexcept {
    int sum = 0;
    for (const auto& u : units) {
        sum += u.cost();
    }
    return sum;
}

int ValueCombo::sale() const noexcept {
    return value_cook_perfect_sale(total_price());
}

int ValueCombo::rounding() const noexcept {
    return value_cook_rounding_tenths(total_price());
}

std::vector<ValueUnit> ValueCombo::key() const {
    std::vector<ValueUnit> sorted = units;
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

int value_cook_portions(const std::vector<ValueUnit>& units,
                        const std::map<ValueUnit, int>& stock) {
    if (units.empty()) {
        return 0;
    }
    std::map<ValueUnit, int> need_per_portion;
    for (const auto& u : units) {
        ++need_per_portion[u];
    }
    int max_portions = std::numeric_limits<int>::max();
    for (const auto& [unit, count] : need_per_portion) {
        const int avail = stock_of(stock, unit);
        max_portions = std::min(max_portions, avail / count);
    }
    return (max_portions == std::numeric_limits<int>::max()) ? 0 : max_portions;
}

std::optional<ValueCombo> pick_best_value_combo(
    const std::vector<std::vector<ValueUnit>>& slots,
    const std::map<ValueUnit, int>& stock,
    int least,
    const std::set<std::string>& twice,
    const std::vector<ValueUnit>& current,
    const std::set<std::vector<ValueUnit>>& skipped) {
    if (slots.empty()) {
        return std::nullopt;
    }

    const std::size_t slot_count = slots.size();
    std::vector<std::vector<ValueUnit>> unique_slots;
    unique_slots.reserve(slot_count);
    std::vector<std::set<ValueUnit>> slot_sets;
    slot_sets.reserve(slot_count);
    for (const auto& raw_slot : slots) {
        auto dedup = deduplicate_slot(raw_slot);
        if (dedup.empty()) {
            return std::nullopt;
        }
        slot_sets.emplace_back(dedup.begin(), dedup.end());
        unique_slots.push_back(std::move(dedup));
    }

    const int kept = 3 * static_cast<int>(slot_count) - 2 + static_cast<int>(skipped.size());

    // narrower[i] 收集所有比槽位 i 更窄（候选数严格更少）的其他槽位所需食材，避免宽槽位抢占窄槽位口粮。
    std::vector<std::set<ValueUnit>> narrower(slot_count);
    for (std::size_t i = 0; i < slot_count; ++i) {
        for (std::size_t j = 0; j < slot_count; ++j) {
            if (unique_slots[j].size() < unique_slots[i].size()) {
                narrower[i].insert(unique_slots[j].begin(), unique_slots[j].end());
            }
        }
    }

    std::vector<SlotRemainderClasses> classes(slot_count);
    for (std::size_t i = 0; i < slot_count; ++i) {
        auto& cls = classes[i];
        for (const auto& unit : unique_slots[i]) {
            if (stock_of(stock, unit) <= 0) {
                continue;
            }
            const int rem = mod5_non_negative(unit.price);
            auto it = cls.groups.find(rem);
            if (it == cls.groups.end()) {
                cls.remainder_order.push_back(rem);
                it = cls.groups.emplace(rem, std::vector<ValueUnit>{}).first;
            }
            it->second.push_back(unit);
        }
        if (cls.groups.empty()) {
            return std::nullopt;
        }
        for (auto& kv : cls.groups) {
            auto& group = kv.second;
            std::map<std::string, int> held;
            for (const auto& u : group) {
                held[u.name] += stock_of(stock, u);
            }
            const auto& wanted = narrower[i];
            std::sort(group.begin(), group.end(),
                      [&](const ValueUnit& a, const ValueUnit& b) {
                          const bool a_narrow = wanted.count(a) != 0;
                          const bool b_narrow = wanted.count(b) != 0;
                          const int a_held = held.at(a.name);
                          const int b_held = held.at(b.name);
                          const int a_stk = stock_of(stock, a);
                          const int b_stk = stock_of(stock, b);
                          return std::tie(a.tier, a_narrow, b_held, b_stk, a) <
                                 std::tie(b.tier, b_narrow, a_held, a_stk, b);
                      });
        }
    }

    std::map<int, std::vector<std::vector<int>>> ways;
    std::vector<int> current_rems(slot_count, 0);
    enumerate_remainder_ways(classes, 0, current_rems, ways);

    // 每格以自身可选的最低档位作为起点计算相对稀有度，确保单格被迫使用稀有食材时不会连带放开其他槽位。
    std::vector<int> easiest(slot_count, 1);
    std::set<int> step_set;
    bool has_bought = false;
    for (std::size_t i = 0; i < slot_count; ++i) {
        int min_tier = std::numeric_limits<int>::max();
        for (const auto& u : unique_slots[i]) {
            if (u.tier < min_tier) {
                min_tier = u.tier;
            }
            if (u.bought > 0) {
                has_bought = true;
            }
        }
        easiest[i] = (min_tier == std::numeric_limits<int>::max()) ? 1 : min_tier;
        for (const auto& u : unique_slots[i]) {
            step_set.insert(u.tier - easiest[i]);
        }
    }

    std::vector<int> extras;
    for (const auto& kv : ways) {
        if (kv.first >= least) {
            extras.push_back(kv.first);
        }
    }
    std::sort(extras.begin(), extras.end(), std::greater<int>{});

    const std::vector<int> steps(step_set.begin(), step_set.end());
    const int needs[2] = {kValueCookBatch, 1};

    for (int extra : extras) {
        const auto& rem_tuples = ways[extra];
        for (int step : steps) {
            std::optional<std::pair<ComboRankKey, ValueCombo>> best_found;

            for (const auto& remainders : rem_tuples) {
                std::vector<std::vector<ValueUnit>> lists(slot_count);
                for (std::size_t i = 0; i < slot_count; ++i) {
                    const auto& group = classes[i].groups.at(remainders[i]);
                    auto& dst = lists[i];
                    dst.reserve(group.size());
                    for (const auto& u : group) {
                        if (u.tier - easiest[i] <= step) {
                            dst.push_back(u);
                        }
                    }
                }

                for (int need : needs) {
                    std::vector<std::vector<ValueUnit>> candidate_lists(slot_count);
                    for (std::size_t i = 0; i < slot_count; ++i) {
                        candidate_lists[i] =
                            select_first_candidates(lists[i], stock, need, kept, has_bought);
                    }
                    const auto picked = fill_slot_lists(candidate_lists, stock, need, twice, skipped);
                    if (!picked.has_value()) {
                        continue;
                    }

                    const auto& units = *picked;
                    int made = value_cook_portions(units, stock);
                    if (slot_count == 2) {
                        const int room = compute_two_slot_room(units, lists, stock, twice);
                        const int whole_rounds =
                            (room <= 0) ? 1 : std::max(1, (room + kValueCookBatch - 1) / kValueCookBatch);
                        made = std::min(made, whole_rounds * kValueCookBatch);
                    }

                    ValueCombo combo{seat_units(units, slot_sets, current), made};

                    ComboRankKey rank{};
                    rank.rare.reserve(slot_count);
                    std::set<std::string> distinct_names;
                    for (std::size_t i = 0; i < slot_count; ++i) {
                        rank.rare.push_back(units[i].tier - easiest[i]);
                        if (narrower[i].count(units[i]) != 0) {
                            ++rank.taken;
                        }
                        distinct_names.insert(units[i].name);
                    }
                    std::sort(rank.rare.begin(), rank.rare.end(), std::greater<int>{});
                    rank.again = static_cast<int>(slot_count - distinct_names.size());
                    rank.sub_round = (made < kValueCookBatch);
                    rank.neg_made = -made;
                    rank.key = combo.key();

                    if (!best_found.has_value() || rank < best_found->first) {
                        best_found = std::make_pair(std::move(rank), std::move(combo));
                    }
                }
            }

            if (best_found.has_value()) {
                return best_found->second;
            }
        }
    }

    return std::nullopt;
}

std::vector<ValueCombo> build_value_cook_schedule(
    const std::vector<std::vector<ValueUnit>>& slots,
    const std::map<ValueUnit, int>& stock,
    int least,
    const std::set<std::string>& twice,
    int limit) {
    std::map<ValueUnit, int> left = stock;
    std::vector<ValueCombo> plan;
    int made = 0;

    while (limit <= 0 || made < limit) {
        const std::vector<ValueUnit> prev = plan.empty() ? std::vector<ValueUnit>{} : plan.back().units;
        auto combo = pick_best_value_combo(slots, left, least, twice, prev);
        if (!combo.has_value() || combo->portions <= 0) {
            break;
        }
        if (limit > 0) {
            combo->portions = std::min(combo->portions, limit - made);
            if (combo->portions <= 0) {
                break;
            }
        }
        for (const auto& u : combo->units) {
            auto it = left.find(u);
            if (it != left.end()) {
                it->second = std::max(0, it->second - combo->portions);
            }
        }
        made += combo->portions;
        plan.push_back(std::move(*combo));
    }
    return plan;
}

std::string format_value_combo_summary(const ValueCombo& combo) {
    std::string names;
    std::string prices;
    std::string bought_note;
    std::set<ValueUnit> noted_bought;

    for (std::size_t i = 0; i < combo.units.size(); ++i) {
        const auto& u = combo.units[i];
        if (i > 0) {
            names += " + ";
            prices += " + ";
        }
        names += u.display_name();
        prices += std::to_string(u.price);
        if (u.bought > 0 && noted_bought.insert(u).second) {
            bought_note += "，" + u.name + "买来要 " + std::to_string(u.bought);
        }
    }

    const int total = combo.total_price();
    const int sale_val = combo.sale();
    const int round_val = combo.rounding();

    std::string out = names + "（" + prices + " = " + std::to_string(total) +
                      "，卖 " + std::to_string(sale_val) +
                      "，凑整 " + format_value_cook_signed_tenths(round_val) + bought_note;
    if (!bought_note.empty()) {
        out += "，多赚 " + std::to_string(sale_val - combo.total_cost());
    }
    out += "）";
    return out;
}

} // namespace petit
