#include "petit/cooking_plan_runner.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/runtime_file_utils.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

constexpr RoiSpec kRecipeListRoi720{Anchor::TopLeft, 48.0, 128.0, 380.0, 520.0};
constexpr RoiSpec kIngredientStockRoi720{Anchor::TopRight, -460.0, 140.0, 420.0, 460.0};
constexpr int kMetricMaxItemCount = 9999;
constexpr std::size_t kMetricMaxUnresolvedSlots = 128u;

bool is_numeric_material_id(std::string_view s) noexcept {
    if (s.size() < 4u) return false;
    for (unsigned char ch : s) {
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

bool is_fish_material_key(std::string_view key) {
    const std::string trimmed = common::trim_ascii(key);
    if (trimmed.empty()) return false;
    if (is_numeric_material_id(trimmed) && trimmed.size() == 5u && trimmed[0] == '4' && trimmed[1] == '1') {
        return true;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    if (low == "any_fish" || low == "freshwater_fish" || low == "sea_fish" ||
        low == "aquatic" || low.find("fish") != std::string::npos) {
        return true;
    }
    static constexpr std::array<std::string_view, 18> kFishChars = {
        "鱼", "鲑", "鳟", "鲈", "鲷", "鲭", "鳕", "鲨", "鳐",
        "鳗", "鳅", "鲏", "鲀", "鲱", "鲽", "鲆", "鳎", "鲔",
    };
    for (std::string_view tok : kFishChars) {
        if (trimmed.find(tok) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 从 mobile_exp/backpack_item_catalog.json 懒加载烹饪食材 ID、星级属性与单品词元真源表（无文件时优雅保持空表 fail-closed）。
struct CookingMaterialCatalogMeta {
    std::unordered_map<std::string, std::string> exact_name_to_id;
    std::unordered_map<std::string, std::string> norm_name_to_id;
    std::unordered_map<std::string, std::string> id_to_name;
    std::unordered_map<std::string, bool> id_is_starred;
    std::unordered_map<std::string, std::vector<std::string>> token_to_names;

    [[nodiscard]] bool loaded() const noexcept { return !id_is_starred.empty(); }

    [[nodiscard]] std::string resolve_name_by_id(std::string_view mat_id) const {
        const auto it = id_to_name.find(std::string(common::trim_ascii_view(mat_id)));
        return (it != id_to_name.end()) ? it->second : std::string();
    }

    [[nodiscard]] std::string resolve_material_id(std::string_view key,
                                                  const CookingInventorySnapshot* inv = nullptr,
                                                  const BackpackPrototypeBank* bank = nullptr) const {
        const std::string trimmed = common::trim_ascii(key);
        if (trimmed.empty()) return {};
        if (is_numeric_material_id(trimmed)) {
            return trimmed;
        }
        if (inv != nullptr) {
            if (const auto it = inv->name_to_material_id.find(trimmed); it != inv->name_to_material_id.end()) {
                return it->second;
            }
        }
        if (const auto it = exact_name_to_id.find(trimmed); it != exact_name_to_id.end()) {
            return it->second;
        }
        const std::string norm = BackpackPrototypeBank::normalize_item_name(trimmed);
        if (!norm.empty()) {
            if (const auto it = norm_name_to_id.find(norm); it != norm_name_to_id.end()) {
                return it->second;
            }
        }
        if (bank != nullptr && bank->has_catalog()) {
            const std::string alias = bank->resolve_alias(trimmed);
            if (!alias.empty() && alias != trimmed) {
                if (const auto it = exact_name_to_id.find(alias); it != exact_name_to_id.end()) {
                    return it->second;
                }
                const std::string alias_norm = BackpackPrototypeBank::normalize_item_name(alias);
                if (!alias_norm.empty()) {
                    if (const auto it = norm_name_to_id.find(alias_norm); it != norm_name_to_id.end()) {
                        return it->second;
                    }
                }
            }
        }
        return {};
    }

    // 解析仅对应单一具体食材的英文 accepts 词元（如 apple -> 苹果、egg -> 蛋）；
    // 多品/多规格或大类词元返回空串，由调用方落入 slot_materials 保持 cooking_consumed 失败闭合。
    [[nodiscard]] std::string single_item_name_for_token(std::string_view raw_token) const {
        const std::string tok = common::to_lower_ascii(common::trim_ascii(raw_token));
        if (tok.empty()) return {};
        if (!token_to_names.empty()) {
            if (const auto it = token_to_names.find(tok); it != token_to_names.end()) {
                if (it->second.size() == 1u && !it->second[0].empty()) {
                    return it->second[0];
                }
                return {};
            }
        }
        // 目录未加载时的保底静态表：严格对应 backpack_item_catalog.json 中唯一单品映射的 9 项食材。
        static constexpr std::array<std::pair<std::string_view, std::string_view>, 9> kConcreteSingleTokens = {{
            {"apple", "苹果"},
            {"avocado", "牛油果"},
            {"bamboo_shoot", "竹笋"},
            {"cactus_fruit", "仙人掌果"},
            {"egg", "蛋"},
            {"mango", "芒果"},
            {"meat", "肉"},
            {"milk", "奶"},
            {"plum", "李子"},
        }};
        for (const auto& [k, v] : kConcreteSingleTokens) {
            if (tok == k) return std::string(v);
        }
        return {};
    }

    // 失败闭合：仅当目录明确标定该 material_id 为无星级（0）时才返回 true。
    [[nodiscard]] bool is_known_unstarred(std::string_view mat_id) const {
        const auto it = id_is_starred.find(std::string(mat_id));
        return it != id_is_starred.end() && !it->second;
    }

    [[nodiscard]] bool is_known_starred(std::string_view mat_id) const {
        const auto it = id_is_starred.find(std::string(mat_id));
        return it != id_is_starred.end() && it->second;
    }

    // 当目录已加载时用于过滤非烹饪食材（如成品菜肴/家具/杂物），防止误把成品菜写入食材库存。
    [[nodiscard]] bool is_known_cooking_material(std::string_view mat_id) const {
        return id_is_starred.find(std::string(mat_id)) != id_is_starred.end();
    }
};

struct CachedFileStamp {
    std::uintmax_t size = 0;
    std::filesystem::file_time_type mtime{};

    bool operator==(const CachedFileStamp& other) const noexcept {
        return size == other.size && mtime == other.mtime;
    }
};

bool read_file_stamp(const std::filesystem::path& path, CachedFileStamp& stamp_out) noexcept {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) return false;
    const auto mt = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    stamp_out.size = sz;
    stamp_out.mtime = mt;
    return true;
}

std::shared_ptr<const CookingMaterialCatalogMeta> load_cooking_material_meta_cached(
    const ResourceResolver* resolver) {
    static const auto kEmpty = std::make_shared<const CookingMaterialCatalogMeta>();
    if (resolver == nullptr) {
        return kEmpty;
    }
    const auto path = resolver->resolve_model("mobile_exp/backpack_item_catalog.json");
    if (!path.has_value()) {
        return kEmpty;
    }
    CachedFileStamp stamp{};
    const bool has_stamp = read_file_stamp(*path, stamp);
    const std::string key = path->string();

    struct CacheEntry {
        CachedFileStamp stamp{};
        bool has_stamp = false;
        std::shared_ptr<const CookingMaterialCatalogMeta> meta;
    };
    static std::mutex cache_mu;
    static std::unordered_map<std::string, CacheEntry> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        if (const auto it = cache.find(key); it != cache.end() &&
                                             it->second.has_stamp == has_stamp &&
                                             (!has_stamp || it->second.stamp == stamp)) {
            return it->second.meta;
        }
    }

    constexpr std::size_t kMaxCatalogBytes = 16u * 1024u * 1024u;
    std::string content;
    if (!common::read_bounded_file(*path, kMaxCatalogBytes, content)) {
        return kEmpty;
    }
    const auto parsed = parse_json(content);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return kEmpty;
    }
    auto meta = std::make_shared<CookingMaterialCatalogMeta>();
    const JsonValue& root = parsed.value;
    if (const auto* ids = root.find("cooking_material_ids"); ids != nullptr && ids->is_object()) {
        for (const auto& [name, val] : ids->as_object()) {
            if (!val.is_string() || val.as_string().empty()) continue;
            meta->exact_name_to_id[name] = val.as_string();
            meta->id_to_name.emplace(val.as_string(), name);
            const std::string norm = BackpackPrototypeBank::normalize_item_name(name);
            if (!norm.empty()) {
                meta->norm_name_to_id[norm] = val.as_string();
            }
        }
    }
    if (const auto* starred = root.find("cooking_material_starred"); starred != nullptr && starred->is_object()) {
        for (const auto& [mat_id, val] : starred->as_object()) {
            if (mat_id.empty()) continue;
            if (val.is_bool()) {
                meta->id_is_starred[mat_id] = val.as_bool(true);
            } else if (val.is_number()) {
                meta->id_is_starred[mat_id] = (val.as_int(1) != 0);
            }
        }
    }
    if (const auto* tokens = root.find("ingredient_tokens"); tokens != nullptr && tokens->is_object()) {
        for (const auto& [tok, arr] : tokens->as_object()) {
            if (tok.empty() || !arr.is_array()) continue;
            std::vector<std::string> names;
            names.reserve(arr.as_array().size());
            for (const auto& nv : arr.as_array()) {
                if (nv.is_string() && !nv.as_string().empty()) {
                    names.push_back(nv.as_string());
                }
            }
            if (!names.empty()) {
                meta->token_to_names[common::to_lower_ascii(common::trim_ascii(tok))] = std::move(names);
            }
        }
    }
    std::shared_ptr<const CookingMaterialCatalogMeta> result = std::move(meta);
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        cache[key] = CacheEntry{stamp, has_stamp, result};
    }
    return result;
}

struct CuisineRecipeSlotMeta {
    std::vector<std::string> accepts;
    bool is_category = false;
};

struct CuisineRecipeMeta {
    std::string id;
    std::string name;
    std::string appliance;
    std::string category;
    std::string quality;
    std::vector<CuisineRecipeSlotMeta> slots;
    bool uses_crab = false;
};

struct CuisineRecipeCatalog {
    std::vector<CuisineRecipeMeta> recipes;
    std::unordered_map<std::string, std::size_t> by_key;
    std::unordered_map<std::string, std::size_t> by_norm;

    [[nodiscard]] const CuisineRecipeMeta* find(std::string_view id_or_name) const {
        const std::string trimmed = common::trim_ascii(id_or_name);
        if (trimmed.empty()) return nullptr;
        if (const auto it = by_key.find(trimmed); it != by_key.end()) {
            return &recipes[it->second];
        }
        const std::string resolved = resolve_cooking_recipe_name(trimmed);
        if (!resolved.empty() && resolved != trimmed) {
            if (const auto it = by_key.find(resolved); it != by_key.end()) {
                return &recipes[it->second];
            }
        }
        const std::string norm = BackpackPrototypeBank::normalize_item_name(resolved.empty() ? trimmed : resolved);
        if (!norm.empty()) {
            if (const auto it = by_norm.find(norm); it != by_norm.end()) {
                return &recipes[it->second];
            }
        }
        return nullptr;
    }
};

std::shared_ptr<const CuisineRecipeCatalog> load_cuisine_recipe_catalog_cached(
    const ResourceResolver* resolver) {
    if (resolver == nullptr) {
        return nullptr;
    }
    const auto path = resolver->resolve_data("cuisine_recipes.json");
    if (!path.has_value()) {
        return nullptr;
    }
    CachedFileStamp stamp{};
    const bool has_stamp = read_file_stamp(*path, stamp);
    const std::string key = path->string();

    struct CacheEntry {
        CachedFileStamp stamp{};
        bool has_stamp = false;
        std::shared_ptr<const CuisineRecipeCatalog> catalog;
    };
    static std::mutex cache_mu;
    static std::unordered_map<std::string, CacheEntry> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        if (const auto it = cache.find(key); it != cache.end() &&
                                             it->second.has_stamp == has_stamp &&
                                             (!has_stamp || it->second.stamp == stamp)) {
            return it->second.catalog;
        }
    }

    constexpr std::size_t kMaxRecipesBytes = 8u * 1024u * 1024u;
    std::string content;
    if (!common::read_bounded_file(*path, kMaxRecipesBytes, content)) {
        return nullptr;
    }
    const auto parsed = parse_json(content);
    if (!parsed.ok()) {
        return nullptr;
    }
    const JsonValue* arr = nullptr;
    if (parsed.value.is_array()) {
        arr = &parsed.value;
    } else if (parsed.value.is_object()) {
        if (const auto* r = parsed.value.find("recipes"); r != nullptr && r->is_array()) {
            arr = r;
        }
    }
    if (arr == nullptr) {
        return nullptr;
    }

    auto cat = std::make_shared<CuisineRecipeCatalog>();
    cat->recipes.reserve(arr->as_array().size());
    for (const auto& item : arr->as_array()) {
        if (!item.is_object()) continue;
        CuisineRecipeMeta rec{};
        if (const auto* id = item.find("id"); id != nullptr && id->is_string()) {
            rec.id = common::trim_ascii(id->as_string());
        }
        if (const auto* nm = item.find("name"); nm != nullptr && nm->is_string()) {
            rec.name = common::trim_ascii(nm->as_string());
        }
        if (rec.id.empty() && rec.name.empty()) continue;
        if (rec.id.empty()) rec.id = rec.name;
        if (rec.name.empty()) rec.name = rec.id;
        if (const auto* ap = item.find("appliance"); ap != nullptr && ap->is_string()) {
            rec.appliance = common::trim_ascii(ap->as_string());
        }
        if (const auto* cg = item.find("category"); cg != nullptr && cg->is_string()) {
            rec.category = common::trim_ascii(cg->as_string());
        }
        if (const auto* ql = item.find("quality"); ql != nullptr && ql->is_string()) {
            rec.quality = common::to_lower_ascii(common::trim_ascii(ql->as_string()));
        }
        if (const auto* ings = item.find("ingredients"); ings != nullptr && ings->is_array()) {
            for (const auto& s : ings->as_array()) {
                if (!s.is_object()) continue;
                CuisineRecipeSlotMeta slot{};
                if (const auto* ic = s.find("isCategory"); ic != nullptr && ic->is_bool()) {
                    slot.is_category = ic->as_bool(false);
                }
                if (const auto* acc = s.find("accepts"); acc != nullptr && acc->is_array()) {
                    for (const auto& av : acc->as_array()) {
                        if (!av.is_string()) continue;
                        const std::string tok = common::trim_ascii(av.as_string());
                        if (tok.empty()) continue;
                        if (common::to_lower_ascii(tok) == "crab") {
                            rec.uses_crab = true;
                        }
                        slot.accepts.push_back(tok);
                    }
                }
                if (!slot.accepts.empty()) {
                    rec.slots.push_back(std::move(slot));
                }
            }
        }
        const std::size_t idx = cat->recipes.size();
        auto reg_key = [&](const std::string& k) {
            if (k.empty()) return;
            cat->by_key.emplace(k, idx);
            const std::string norm = BackpackPrototypeBank::normalize_item_name(k);
            if (!norm.empty()) {
                cat->by_norm.emplace(norm, idx);
            }
        };
        reg_key(rec.id);
        reg_key(rec.name);
        cat->recipes.push_back(std::move(rec));
    }

    std::shared_ptr<const CuisineRecipeCatalog> result = std::move(cat);
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        cache[key] = CacheEntry{stamp, has_stamp, result};
    }
    return result;
}

IngredientReserve resolve_effective_reserve(const CookingPlanSpec& spec,
                                            const CookingInventorySnapshot& inventory,
                                            const std::string& ing_key) {
    IngredientReserve own{};
    if (const auto it = spec.reserves.find(ing_key); it != spec.reserves.end()) {
        own = it->second;
    } else if (const auto mit = inventory.name_to_material_id.find(ing_key);
               mit != inventory.name_to_material_id.end()) {
        if (const auto rit = spec.reserves.find(mit->second); rit != spec.reserves.end()) {
            own = rit->second;
        }
    }
    if (const auto fit = spec.reserves.find(std::string(kCookAllFishReserveKey));
        fit != spec.reserves.end()) {
        const std::string& id_check =
            (inventory.name_to_material_id.count(ing_key) > 0) ? inventory.name_to_material_id.at(ing_key) : ing_key;
        const bool is_fish = is_fish_material_key(ing_key) || is_fish_material_key(id_check);
        return merge_fish_reserve(own, fit->second, is_fish);
    }
    return own;
}

// 复用 cooking_plan_inventory.cpp 的 evaluate_ingredient_stock 计算单种食材扣除保留数后的可用数量。
// 返回 std::nullopt 表示该食材未出现在当前库存快照中。
std::optional<int> usable_stock_for_ingredient(const CookingPlanSpec& spec,
                                               const CookingInventorySnapshot& inventory,
                                               const std::string& ing_key,
                                               std::optional<int> member_max_stars = std::nullopt) {
    const int eff_max_stars = member_max_stars.has_value()
                                  ? std::clamp(std::min(spec.max_stars, *member_max_stars), 1, 3)
                                  : std::clamp(spec.max_stars, 1, 3);
    const IngredientReserve reserve = resolve_effective_reserve(spec, inventory, ing_key);

    // 1. 优先使用已核实分星级库存，精确调用 evaluate_ingredient_stock。
    auto find_starred_key = [&]() -> std::optional<std::string> {
        if (inventory.starred_inventory.items.count(ing_key) > 0) return ing_key;
        if (const auto mit = inventory.name_to_material_id.find(ing_key);
            mit != inventory.name_to_material_id.end() &&
            inventory.starred_inventory.items.count(mit->second) > 0) {
            return mit->second;
        }
        return std::nullopt;
    };
    if (const auto sk = find_starred_key(); sk.has_value()) {
        const auto& vec = inventory.starred_inventory.items.at(*sk);
        std::vector<IngredientStackSpec> stacks;
        if (vec.size() == 1u) {
            if (is_inventory_level_verified(inventory.starred_inventory, *sk, 0)) {
                stacks.push_back(IngredientStackSpec{0, 0, std::max(0, vec[0])});
            }
        } else if (vec.size() == 3u) {
            for (int s = 1; s <= 3; ++s) {
                if (is_inventory_level_verified(inventory.starred_inventory, *sk, s)) {
                    stacks.push_back(IngredientStackSpec{s, 0, std::max(0, vec[static_cast<std::size_t>(s - 1)])});
                }
            }
        }
        if (!stacks.empty()) {
            const auto budget = evaluate_ingredient_stock(stacks, /*max_rank=*/3, eff_max_stars, reserve);
            return budget.problem.empty() ? budget.usable : 0;
        }
    }

    // 2. 回退扁平库存计数，同时仍经由 evaluate_ingredient_stock 落实保留数量约束。
    std::optional<int> raw_count;
    if (const auto it = inventory.ingredient_counts.find(ing_key); it != inventory.ingredient_counts.end()) {
        raw_count = std::max(0, it->second);
    } else if (const auto mit = inventory.name_to_material_id.find(ing_key);
               mit != inventory.name_to_material_id.end()) {
        if (const auto it2 = inventory.ingredient_counts.find(mit->second);
            it2 != inventory.ingredient_counts.end()) {
            raw_count = std::max(0, it2->second);
        }
    }
    if (!raw_count.has_value()) {
        return std::nullopt;
    }
    if (reserve.empty()) {
        return *raw_count;
    }
    if (!reserve.by_star()) {
        const auto budget = evaluate_ingredient_stock(
            {IngredientStackSpec{0, 0, *raw_count}}, /*max_rank=*/3, eff_max_stars, reserve);
        return budget.problem.empty() ? budget.usable : 0;
    }
    // 无星级全保留规则（keep["0"] == -1 且无分星级约束）直接返回 0，防止被 1..3★ 放行分支穿透。
    if (reserve.is_keep_all(0) && !reserve.stars.has_value() &&
        reserve.keep[1] == 0 && reserve.keep[2] == 0 && reserve.keep[3] == 0) {
        return 0;
    }
    // 扁平计数缺少分星级明细时保守汇总保留数：若全部允许星级均被禁用/全保留则可用为 0，
    // 否则将各星级有限保留数之和作为扁平总保留交由 evaluate_ingredient_stock 扣减。
    bool any_star_allowed = reserve.allows(0, eff_max_stars);
    for (int s = 1; s <= eff_max_stars; ++s) {
        if (reserve.allows(s, eff_max_stars)) {
            any_star_allowed = true;
            break;
        }
    }
    if (!any_star_allowed) {
        return 0;
    }
    IngredientReserve flat_res{};
    int sum_keep = 0;
    for (int s = 0; s <= 3; ++s) {
        const int k = reserve.kept(s);
        if (k > 0) sum_keep += k;
    }
    flat_res.total = sum_keep;
    const auto budget = evaluate_ingredient_stock(
        {IngredientStackSpec{0, 0, *raw_count}}, /*max_rank=*/3, eff_max_stars, flat_res);
    return budget.problem.empty() ? budget.usable : 0;
}

bool entry_explicitly_uses_crab(const CookingPlanSpec& spec,
                                const CookingPlanEntry& entry,
                                const ResourceResolver* resolver = nullptr) {
    if (recipe_explicitly_uses_crab(entry.recipe_id, resolver) ||
        recipe_explicitly_uses_crab(entry.recipe_name, resolver)) {
        return true;
    }
    for (const auto& req : entry.ingredients) {
        if (is_crab_material_token(req.name)) {
            return true;
        }
    }
    for (const auto& slot_refs : entry.slot_materials) {
        if (slot_refs.size() == 1u &&
            slot_refs[0].rfind(kCookGroupRefPrefix, 0) != 0 &&
            is_crab_material_token(slot_refs[0])) {
            return true;
        }
        const auto expanded = expand_slot_materials(slot_refs, spec.ingredient_groups, {});
        if (slot_refs.size() == 1u &&
            slot_refs[0].rfind(kCookGroupRefPrefix, 0) != 0 &&
            expanded.size() == 1u &&
            is_crab_material_token(expanded[0].material_id)) {
            return true;
        }
    }
    return false;
}

// 判断计划中的单个食材名/ID/单品词元是否命中用户配置的禁用物品清单。
// 大类槽位词元（如 any_fruit）不会因单品禁用（如 30161 苹果）被前置误杀，交由运行时视觉槽位最终把关；
// 仅当禁用清单本身包含该大类词元，或该具体单品命中 item_id/规范名/别名/词元时返回 true。
bool is_material_excluded(std::string_view token_or_name,
                          const std::vector<std::string>& excluded_items,
                          const CookingMaterialCatalogMeta* mat_meta = nullptr,
                          const BackpackPrototypeBank* bank = nullptr,
                          std::string* matched_rule_out = nullptr,
                          const CookingInventorySnapshot* inv = nullptr) {
    if (excluded_items.empty()) {
        return false;
    }
    const std::string key = common::trim_ascii(token_or_name);
    if (key.empty()) {
        return false;
    }

    const std::string key_lower = common::to_lower_ascii(key);
    const std::string key_norm = BackpackPrototypeBank::normalize_item_name(key);

    // 解析规范名称与规范 item_id（支持数字 ID / 中文名 / 别名 / 单品英文词元互转）。
    std::string key_name = key;
    std::string key_id;
    if (is_numeric_material_id(key)) {
        key_id = key;
        if (mat_meta != nullptr) {
            if (const std::string resolved = mat_meta->resolve_name_by_id(key); !resolved.empty()) {
                key_name = resolved;
            }
        }
        if (key_name == key && inv != nullptr) {
            for (const auto& [inv_name, inv_id] : inv->name_to_material_id) {
                if (inv_id == key && !inv_name.empty()) {
                    key_name = inv_name;
                    break;
                }
            }
        }
        if (key_name == key && bank != nullptr && bank->has_catalog()) {
            for (int idx = 0; idx < bank->num_classes(); ++idx) {
                const auto* e = bank->entry(idx);
                if (e != nullptr && e->item_id > 0 && std::to_string(e->item_id) == key &&
                    !e->canonical_name.empty()) {
                    key_name = e->canonical_name;
                    break;
                }
            }
        }
    } else {
        if (mat_meta != nullptr) {
            if (const std::string single = mat_meta->single_item_name_for_token(key); !single.empty()) {
                key_name = single;
            }
            key_id = mat_meta->resolve_material_id(key_name, inv, bank);
        }
        if (key_id.empty() && inv != nullptr) {
            if (const auto it = inv->name_to_material_id.find(key_name); it != inv->name_to_material_id.end()) {
                key_id = it->second;
            } else if (const auto it2 = inv->name_to_material_id.find(key); it2 != inv->name_to_material_id.end()) {
                key_id = it2->second;
            }
        }
        if (key_id.empty() && bank != nullptr && bank->has_catalog()) {
            const std::string alias = bank->resolve_alias(key_name);
            for (int idx = 0; idx < bank->num_classes(); ++idx) {
                const auto* e = bank->entry(idx);
                if (e != nullptr && e->item_id > 0 && !e->canonical_name.empty() &&
                    bank->names_match(e->canonical_name, alias)) {
                    key_id = std::to_string(e->item_id);
                    key_name = e->canonical_name;
                    break;
                }
            }
        }
    }

    const std::string key_name_norm = BackpackPrototypeBank::normalize_item_name(key_name);
    std::vector<std::string> key_tokens;
    if (bank != nullptr && bank->has_catalog() && !key_name.empty()) {
        key_tokens = bank->resolve_ingredient_tokens(key_name);
    }

    for (const auto& raw_rule : excluded_items) {
        const std::string rule = common::trim_ascii(raw_rule);
        if (rule.empty()) continue;
        const std::string rule_lower = common::to_lower_ascii(rule);
        const std::string rule_norm = BackpackPrototypeBank::normalize_item_name(rule);

        bool matched = false;
        if (rule == key || rule_lower == key_lower ||
            (!rule_norm.empty() && (rule_norm == key_norm || rule_norm == key_name_norm))) {
            matched = true;
        }
        if (!matched && !key_id.empty()) {
            if (rule == key_id) {
                matched = true;
            } else if (mat_meta != nullptr) {
                std::string rule_lookup = rule;
                if (const std::string single = mat_meta->single_item_name_for_token(rule); !single.empty()) {
                    rule_lookup = single;
                }
                const std::string rule_id = mat_meta->resolve_material_id(rule_lookup, inv, bank);
                if (!rule_id.empty() && rule_id == key_id) {
                    matched = true;
                }
            } else if (inv != nullptr) {
                if (const auto it = inv->name_to_material_id.find(rule);
                    it != inv->name_to_material_id.end() && it->second == key_id) {
                    matched = true;
                }
            }
        }
        if (!matched && bank != nullptr && bank->has_catalog()) {
            if (bank->names_match(key_name, rule) || bank->names_match(key, rule)) {
                matched = true;
            } else {
                for (const auto& tok : key_tokens) {
                    if (common::to_lower_ascii(common::trim_ascii_view(tok)) == rule_lower) {
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (matched) {
            if (matched_rule_out != nullptr) {
                *matched_rule_out = rule;
            }
            return true;
        }
    }
    return false;
}

// 校验厨具禁忌（如榨汁机禁鱼/肉/蟹）、螃蟹防误烧护栏与禁用物品清单（复用 cooking_plan_inventory.cpp）。
bool entry_passes_slot_and_crab_guards(const CookingPlanSpec& spec,
                                       const CookingPlanEntry& entry,
                                       const CookingMaterialCatalogMeta* mat_meta = nullptr,
                                       const BackpackPrototypeBank* bank = nullptr,
                                       std::string* excluded_blocked_out = nullptr,
                                       const CookingInventorySnapshot* inv = nullptr) {
    for (const auto& req : entry.ingredients) {
        if (req.name.empty()) continue;
        if (!is_ingredient_allowed_for_appliance(req.name, entry.appliance)) {
            return false;
        }
        if (!spec.excluded_items.empty()) {
            std::string rule;
            if (is_material_excluded(req.name, spec.excluded_items, mat_meta, bank, &rule, inv)) {
                if (excluded_blocked_out != nullptr) {
                    *excluded_blocked_out = req.name + "（规则：" + rule + "）";
                }
                return false;
            }
        }
    }
    for (const auto& slot_refs : entry.slot_materials) {
        const auto expanded = expand_slot_materials(slot_refs, spec.ingredient_groups, {});
        if (expanded.empty()) continue;
        const bool is_single_explicit_ref =
            (slot_refs.size() == 1u) && (slot_refs[0].rfind(kCookGroupRefPrefix, 0) != 0);
        const bool explicit_crab =
            is_single_explicit_ref && expanded.size() == 1u && is_crab_material_token(expanded[0].material_id);
        const bool is_generic_slot = !is_single_explicit_ref || expanded.size() > 1u;

        bool any_allowed = false;
        bool any_excluded = false;
        std::string first_excluded_desc;
        for (const auto& member : expanded) {
            if (!is_ingredient_allowed_for_slot(
                    member.material_id, entry.appliance, is_generic_slot, explicit_crab, spec.crab_guard_enabled)) {
                continue;
            }
            if (!spec.excluded_items.empty()) {
                std::string rule;
                if (is_material_excluded(member.material_id, spec.excluded_items, mat_meta, bank, &rule, inv)) {
                    if (!any_excluded) {
                        any_excluded = true;
                        first_excluded_desc = member.material_id + "（规则：" + rule + "）";
                    }
                    continue;
                }
            }
            any_allowed = true;
            break;
        }
        if (!any_allowed) {
            if (any_excluded && excluded_blocked_out != nullptr) {
                *excluded_blocked_out = first_excluded_desc;
            }
            return false;
        }
    }
    return true;
}

// 计算在当前库存快照与保留规则约束下，单道菜最多可做的份数；
// 返回 std::nullopt 表示快照未覆盖该菜谱任何食材（无库存上限约束），返回 0 表示已被护栏拦截或库存不足。
std::optional<int> max_usable_portions_for_entry(const CookingPlanSpec& spec,
                                                 const CookingPlanEntry& entry,
                                                 const CookingInventorySnapshot& inventory,
                                                 const CookingMaterialCatalogMeta* mat_meta = nullptr,
                                                 const BackpackPrototypeBank* bank = nullptr) {
    if (!entry_passes_slot_and_crab_guards(spec, entry, mat_meta, bank, nullptr, &inventory)) {
        return 0;
    }
    if (!inventory.recognized ||
        (inventory.ingredient_counts.empty() && inventory.starred_inventory.items.empty())) {
        return std::nullopt;
    }

    bool constrained = false;
    int cap = kCookMaxPortions;

    if (!entry.ingredients.empty()) {
        for (const auto& req : entry.ingredients) {
            if (req.name.empty() || req.count <= 0) continue;
            const auto usable = usable_stock_for_ingredient(spec, inventory, req.name);
            if (!usable.has_value()) {
                return 0;
            }
            constrained = true;
            cap = std::min(cap, *usable / req.count);
        }
    }

    // 同时校验 slot_materials（如工作台食材组或离线菜谱回填的大类槽位），并对相同候选池的多槽位按需量整除。
    if (!entry.slot_materials.empty()) {
        std::map<std::vector<std::string>, int> slot_multiplicity;
        for (const auto& slot_refs : entry.slot_materials) {
            if (!slot_refs.empty()) {
                ++slot_multiplicity[slot_refs];
            }
        }
        for (const auto& [slot_refs, slot_need] : slot_multiplicity) {
            const auto expanded = expand_slot_materials(slot_refs, spec.ingredient_groups, {});
            if (expanded.empty()) continue;
            const bool is_single_explicit_ref =
                (slot_refs.size() == 1u) && (slot_refs[0].rfind(kCookGroupRefPrefix, 0) != 0);
            const bool explicit_crab =
                is_single_explicit_ref && expanded.size() == 1u && is_crab_material_token(expanded[0].material_id);
            const bool is_generic_slot = !is_single_explicit_ref || expanded.size() > 1u;

            bool any_tracked = false;
            int slot_usable = 0;
            for (const auto& member : expanded) {
                if (!is_ingredient_allowed_for_slot(
                        member.material_id, entry.appliance, is_generic_slot, explicit_crab,
                        spec.crab_guard_enabled)) {
                    continue;
                }
                if (!spec.excluded_items.empty() &&
                    is_material_excluded(member.material_id, spec.excluded_items, mat_meta, bank, nullptr, &inventory)) {
                    continue;
                }
                if (const auto u = usable_stock_for_ingredient(
                        spec, inventory, member.material_id, member.max_stars);
                    u.has_value()) {
                    any_tracked = true;
                    slot_usable += *u;
                }
            }
            if (any_tracked) {
                constrained = true;
                cap = std::min(cap, slot_usable / std::max(1, slot_need));
            }
        }
    }

    if (!constrained) {
        return std::nullopt;
    }
    return std::max(0, cap);
}

bool has_enough_ingredients(const CookingPlanSpec& spec,
                            const CookingPlanEntry& entry,
                            const CookingInventorySnapshot& inventory,
                            const CookingMaterialCatalogMeta* mat_meta = nullptr,
                            const BackpackPrototypeBank* bank = nullptr) {
    const auto usable_portions = max_usable_portions_for_entry(spec, entry, inventory, mat_meta, bank);
    return !usable_portions.has_value() || *usable_portions >= 1;
}

int max_batches_for_entry(const CookingPlanSpec& spec,
                          const CookingPlanEntry& entry,
                          const CookingInventorySnapshot& inventory,
                          int remaining_target,
                          const CookingMaterialCatalogMeta* mat_meta = nullptr,
                          const BackpackPrototypeBank* bank = nullptr) {
    if (remaining_target <= 0) {
        return 0;
    }
    const auto usable_portions = max_usable_portions_for_entry(spec, entry, inventory, mat_meta, bank);
    if (!usable_portions.has_value()) {
        return remaining_target;
    }
    return std::max(0, std::min(remaining_target, *usable_portions));
}

std::optional<CookingPlanStepChoice> select_next_planned_recipe_impl(
    const CookingPlanSpec& spec,
    const CookingInventorySnapshot& inventory,
    const std::map<std::string, int>& cooked_counts,
    const std::set<std::string>& skipped_recipes,
    const CookingMaterialCatalogMeta* mat_meta,
    const BackpackPrototypeBank* bank) {
    auto remaining_for = [&](const CookingPlanEntry& e) -> int {
        if (skipped_recipes.count(e.recipe_id) > 0) return 0;
        const int done = cooked_counts.count(e.recipe_id) ? cooked_counts.at(e.recipe_id) : 0;
        const int target = e.unlimited ? kCookMaxPortions : e.target_count;
        return target - done;
    };

    // 1. 若开启 explore_unmastered，优先挑选计划中未熟练且库存足够的菜谱。
    if (spec.explore_unmastered) {
        for (const auto& e : spec.entries) {
            const int rem = remaining_for(e);
            if (rem <= 0) continue;
            const bool unmastered = !e.mastered ||
                std::find(inventory.unmastered_recipes.begin(),
                          inventory.unmastered_recipes.end(),
                          e.recipe_name) != inventory.unmastered_recipes.end();
            if (!unmastered || !has_enough_ingredients(spec, e, inventory, mat_meta, bank)) continue;
            const int batch = max_batches_for_entry(spec, e, inventory, rem, mat_meta, bank);
            if (batch > 0) {
                return CookingPlanStepChoice{e.recipe_id, e.recipe_name, batch, true};
            }
        }
    }

    // 2. 按计划顺序挑选下一道尚未完成且库存充足的菜谱。
    for (const auto& e : spec.entries) {
        const int rem = remaining_for(e);
        if (rem <= 0) continue;
        if (!has_enough_ingredients(spec, e, inventory, mat_meta, bank)) continue;
        const int batch = max_batches_for_entry(spec, e, inventory, rem, mat_meta, bank);
        if (batch > 0) {
            return CookingPlanStepChoice{e.recipe_id, e.recipe_name, batch, false};
        }
    }
    return std::nullopt;
}

std::optional<int> parse_grid_cell_count_ocr(const std::vector<OcrHit>& hits) {
    for (const auto& h : hits) {
        const std::string s = common::trim_ascii(h.text);
        if (s.empty()) continue;
        // 仅取斜杠前或首个连续数字段（如 "12"、"x12"、"×5"、"8/99" -> 8）。
        std::size_t i = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) == 0) {
            if (s[i] == '/') break;
            ++i;
        }
        if (i >= s.size() || std::isdigit(static_cast<unsigned char>(s[i])) == 0) continue;
        int val = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0) {
            val = val * 10 + (s[i] - '0');
            if (val > kMetricMaxItemCount) {
                val = kMetricMaxItemCount;
                break;
            }
            ++i;
        }
        return val;
    }
    return std::nullopt;
}

void maybe_emit_verified_inventory_sync(TaskContext& ctx,
                                        const CookingInventorySnapshot& inv,
                                        const CookingMaterialCatalogMeta& meta,
                                        const BackpackPrototypeBank* bank) {
    if (!inv.recognized || !ctx.log) return;
    CookingInventorySyncPayload payload{};
    payload.mode = CookingInventorySyncMode::Merge;

    // 1. 优先汇总已经过星级校验的 starred_inventory 条目。
    for (const auto& [mat_id, vec] : inv.starred_inventory.items) {
        if (mat_id.empty()) continue;
        if (vec.size() == 1u) {
            if (is_inventory_level_verified(inv.starred_inventory, mat_id, 0)) {
                payload.readings[mat_id][0] = std::clamp(vec[0], 0, kMetricMaxItemCount);
            }
        } else if (vec.size() == 3u) {
            for (int s = 1; s <= 3; ++s) {
                if (is_inventory_level_verified(inv.starred_inventory, mat_id, s)) {
                    payload.readings[mat_id][s] =
                        std::clamp(vec[static_cast<std::size_t>(s - 1)], 0, kMetricMaxItemCount);
                }
            }
        }
    }

    // 2. 对扁平 OCR 读数：严格 fail-closed，仅对目录明确标定为无星级（"0"）的食材发射，绝不污染分星级库存。
    if (meta.loaded()) {
        for (const auto& [name, count] : inv.ingredient_counts) {
            if (count < 0) continue;
            const std::string mat_id = meta.resolve_material_id(name, &inv, bank);
            if (mat_id.empty() || !meta.is_known_unstarred(mat_id)) continue;
            if (payload.readings.count(mat_id) == 0) {
                payload.readings[mat_id][0] = std::clamp(count, 0, kMetricMaxItemCount);
            }
        }
    }

    (void)emit_cooking_inventory_sync_metric(ctx, payload);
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

// ---- #1277 / #1317 榨汁机混合饮品排除鱼类、肉与非贝类海鲜 ----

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

// ---- #1264 / #1233 / #1303 自由烹饪、批量探索与解锁扣库存 ----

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
    const CookingPlanSpec empty_spec{};
    if (!has_enough_ingredients(empty_spec, entry, inventory)) {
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

// ---- Cooking_Plan JSON / 兼容紧凑串 / OCR 解析与多菜执行状态机 ----

namespace {

bool parse_plan_entry_object(const JsonValue& item,
                             CookingPlanEntry& e,
                             std::string& error_out) {
    if (!item.is_object()) return false;
    if (const auto* id = item.find("recipe_id"); id && id->is_string()) e.recipe_id = id->as_string();
    if (e.recipe_id.empty()) {
        if (const auto* id2 = item.find("recipeId"); id2 && id2->is_string()) e.recipe_id = id2->as_string();
    }
    if (const auto* nm = item.find("recipe_name"); nm && nm->is_string()) e.recipe_name = nm->as_string();
    if (e.recipe_name.empty()) {
        if (const auto* nm2 = item.find("recipeName"); nm2 && nm2->is_string()) e.recipe_name = nm2->as_string();
    }
    if (e.recipe_name.empty()) {
        if (const auto* nm3 = item.find("name"); nm3 && nm3->is_string()) e.recipe_name = nm3->as_string();
    }
    if (e.recipe_name.empty()) {
        if (const auto* nm4 = item.find("recipe"); nm4 && nm4->is_string()) e.recipe_name = nm4->as_string();
    }
    if (e.recipe_id.empty()) e.recipe_id = e.recipe_name;
    if (e.recipe_name.empty()) e.recipe_name = e.recipe_id;

    if (const auto* ap = item.find("appliance"); ap && ap->is_string()) e.appliance = ap->as_string();
    if (const auto* cat = item.find("category"); cat && cat->is_string()) e.category = cat->as_string();

    bool count_specified = false;
    int raw_count = 0;
    const bool has_rounds_key = (item.find("rounds") != nullptr);
    const bool has_portions_key = (item.find("portions") != nullptr);
    auto read_count_field = [&](std::string_view key) {
        if (count_specified) return;
        if (const auto* v = item.find(key); v != nullptr) {
            if (v->is_number()) {
                raw_count = static_cast<int>(v->as_int(0));
                count_specified = true;
            } else if (v->is_string()) {
                const std::string low = common::to_lower_ascii(common::trim_ascii(v->as_string()));
                if (low == "inf" || low == "unlimited" || low == "∞") {
                    raw_count = kCookUnlimitedPortions;
                    count_specified = true;
                }
            }
        }
    };
    // Kotlin 端会同时输出 "rounds" 与 "target_count"（轮数语义），C++ 份数计划输出 "portions" 或仅 "target_count"。
    if (has_portions_key) {
        read_count_field("portions");
        e.target_is_rounds = false;
    } else if (has_rounds_key) {
        read_count_field("rounds");
        read_count_field("target_count");
        e.target_is_rounds = true;
    } else {
        read_count_field("target_count");
        read_count_field("count");
        e.target_is_rounds = false;
    }

    if (!count_specified) {
        raw_count = 1;
    }
    if (raw_count == kCookUnlimitedPortions) {
        e.unlimited = true;
        e.target_count = kCookMaxPortions;
    } else if (raw_count < kCookUnlimitedPortions) {
        error_out = "negative portion count for " + e.recipe_name;
        return false;
    } else {
        e.target_count = std::min(raw_count, kCookMaxPortions);
    }

    if (const auto* m = item.find("mastered"); m && m->is_bool()) e.mastered = m->as_bool(false);
    if (const auto* uf = item.find("unlock_first"); uf && uf->is_bool()) e.unlock_first = uf->as_bool(false);
    if (!e.unlock_first) {
        if (const auto* uf2 = item.find("unlockFirst"); uf2 && uf2->is_bool()) e.unlock_first = uf2->as_bool(false);
    }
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
    const JsonValue* mats = item.find("slot_materials");
    if (!mats) mats = item.find("slotMaterials");
    if (!mats) mats = item.find("materials");
    if (mats && mats->is_array()) {
        for (const auto& slot_val : mats->as_array()) {
            std::vector<std::string> refs;
            if (slot_val.is_string() && !slot_val.as_string().empty()) {
                refs.push_back(slot_val.as_string());
            } else if (slot_val.is_array()) {
                for (const auto& rv : slot_val.as_array()) {
                    if (rv.is_string() && !rv.as_string().empty()) {
                        refs.push_back(rv.as_string());
                    }
                }
            }
            e.slot_materials.push_back(std::move(refs));
        }
    }
    const JsonValue* fp = item.find("follow_previous");
    if (!fp) fp = item.find("followPrevious");
    if (fp && fp->is_array()) {
        for (const auto& idx_val : fp->as_array()) {
            if (idx_val.is_number()) {
                const int idx = idx_val.as_int(-1);
                if (idx >= 0) e.follow_previous.push_back(idx);
            }
        }
    }
    return true;
}

bool parse_reserve_keep_value(const JsonValue& sv, int& out_cnt) {
    if (sv.is_number()) {
        const int cnt = static_cast<int>(sv.as_int(-2));
        if (cnt == kCookKeepAll) {
            out_cnt = kCookKeepAll;
            return true;
        }
        if (cnt < 0) return false;
        out_cnt = cnt;
        return true;
    }
    if (sv.is_string()) {
        const std::string low = common::to_lower_ascii(common::trim_ascii(sv.as_string()));
        if (low == "inf" || low == "all" || low == "∞") {
            out_cnt = kCookKeepAll;
            return true;
        }
    }
    return false;
}

} // namespace

Result<CookingPlanSpec> parse_cooking_plan_json(std::string_view json_text) {
    CookingPlanSpec spec{};
    const std::string trimmed = common::trim_ascii(json_text);
    if (trimmed.empty()) {
        return Result<CookingPlanSpec>::success(std::move(spec));
    }
    auto parsed = parse_json(trimmed);
    if (!parsed.ok()) {
        return Result<CookingPlanSpec>::failure("cooking plan json parse error: " + parsed.error);
    }
    const JsonValue& root = parsed.value;
    if (root.is_array()) {
        for (const auto& item : root.as_array()) {
            if (!item.is_object()) continue;
            CookingPlanEntry e{};
            std::string err;
            if (!parse_plan_entry_object(item, e, err)) {
                return Result<CookingPlanSpec>::failure(err.empty() ? "invalid cooking plan entry" : err);
            }
            if (!e.recipe_name.empty() && (e.unlimited || e.target_count > 0)) {
                spec.entries.push_back(std::move(e));
            }
        }
        return Result<CookingPlanSpec>::success(std::move(spec));
    }
    if (!root.is_object()) {
        return Result<CookingPlanSpec>::failure("cooking plan json root must be object or array");
    }

    if (const auto* fb = root.find("fallback_to_selected"); fb && fb->is_bool()) {
        spec.fallback_to_selected = fb->as_bool(true);
        spec.has_fallback_to_selected = true;
    } else if (const auto* fb2 = root.find("fallbackToSelected"); fb2 && fb2->is_bool()) {
        spec.fallback_to_selected = fb2->as_bool(true);
        spec.has_fallback_to_selected = true;
    }
    if (const auto* ex = root.find("explore_unmastered"); ex && ex->is_bool()) {
        spec.explore_unmastered = ex->as_bool(false);
        spec.has_explore_unmastered = true;
    } else if (const auto* ex2 = root.find("exploreUnmastered"); ex2 && ex2->is_bool()) {
        spec.explore_unmastered = ex2->as_bool(false);
        spec.has_explore_unmastered = true;
    }
    if (const auto* em = root.find("explore"); em && em->is_bool()) {
        spec.explore_mode = em->as_bool(false);
    }
    if (const auto* cg = root.find("crab_guard_enabled"); cg && cg->is_bool()) {
        spec.crab_guard_enabled = cg->as_bool(true);
        spec.has_crab_guard_enabled = true;
    } else if (const auto* cg2 = root.find("crabGuardEnabled"); cg2 && cg2->is_bool()) {
        spec.crab_guard_enabled = cg2->as_bool(true);
        spec.has_crab_guard_enabled = true;
    }
    const JsonValue* ex_items = root.find("excluded_items");
    if (ex_items == nullptr) ex_items = root.find("excludedItems");
    if (ex_items != nullptr && ex_items->is_array()) {
        spec.has_excluded_items = true;
        std::vector<std::string> raw_excluded;
        raw_excluded.reserve(ex_items->as_array().size());
        for (const auto& item : ex_items->as_array()) {
            if (item.is_string()) {
                raw_excluded.push_back(item.as_string());
            } else if (item.is_number()) {
                const int id = static_cast<int>(item.as_int(0));
                if (id > 0) raw_excluded.push_back(std::to_string(id));
            }
        }
        spec.excluded_items = sanitize_excluded_items(raw_excluded);
    }
    if (const auto* ms = root.find("max_stars"); ms && ms->is_number()) {
        spec.max_stars = std::clamp(static_cast<int>(ms->as_int(3)), 1, 3);
    } else if (const auto* ms2 = root.find("maxStars"); ms2 && ms2->is_number()) {
        spec.max_stars = std::clamp(static_cast<int>(ms2->as_int(3)), 1, 3);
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
                        int cnt = 0;
                        if (!parse_reserve_keep_value(sv, cnt)) {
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
    const JsonValue* groups = root.find("ingredient_groups");
    if (!groups) groups = root.find("ingredientGroups");
    if (groups && groups->is_array()) {
        for (const auto& g : groups->as_array()) {
            if (!g.is_object()) continue;
            IngredientGroupDef def{};
            if (const auto* gid = g.find("id"); gid && gid->is_string()) def.id = gid->as_string();
            if (const auto* gname = g.find("name"); gname && gname->is_string()) def.name = gname->as_string();
            if (def.id.empty()) continue;
            if (const auto* items = g.find("items"); items && items->is_array()) {
                for (const auto& iv : items->as_array()) {
                    if (iv.is_string() && !iv.as_string().empty()) {
                        def.items.push_back(IngredientGroupMember{iv.as_string(), std::nullopt});
                    } else if (iv.is_object()) {
                        const auto* mid = iv.find("id");
                        if (!mid || !mid->is_string() || mid->as_string().empty()) continue;
                        std::optional<int> ms_val;
                        const JsonValue* msv = iv.find("max_stars");
                        if (!msv) msv = iv.find("maxStars");
                        if (msv && msv->is_number()) {
                            const int s = msv->as_int(0);
                            if (s >= 1 && s <= 3) ms_val = s;
                        }
                        def.items.push_back(IngredientGroupMember{mid->as_string(), ms_val});
                    }
                }
            }
            spec.ingredient_groups[def.id] = std::move(def);
        }
    }
    const JsonValue* arr = root.find("entries");
    if (!arr) arr = root.find("recipes");
    if (arr && arr->is_array()) {
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) continue;
            CookingPlanEntry e{};
            std::string err;
            if (!parse_plan_entry_object(item, e, err)) {
                return Result<CookingPlanSpec>::failure(err.empty() ? "invalid cooking plan entry" : err);
            }
            if (!e.recipe_name.empty() && (e.unlimited || e.target_count > 0)) {
                spec.entries.push_back(std::move(e));
            }
        }
    }
    return Result<CookingPlanSpec>::success(std::move(spec));
}

Result<CookingPlanSpec> parse_cooking_plan(std::string_view raw_plan) {
    const std::string trimmed = common::trim_ascii(raw_plan);
    if (trimmed.empty()) {
        return Result<CookingPlanSpec>::success(CookingPlanSpec{});
    }
    // 标准 JSON 真源（对象或数组）：遇到非法 JSON 严格 fail-closed，不静默降级为紧凑串。
    if (trimmed.front() == '{' || trimmed.front() == '[') {
        return parse_cooking_plan_json(trimmed);
    }

    // 向后兼容旧版紧凑格式：`pot:和煦花果茶:3,oven:麦烘蛋糕:2`
    CookingPlanSpec spec{};
    std::size_t pos = 0;
    while (pos < trimmed.size()) {
        std::size_t end = trimmed.find_first_of(",;\n", pos);
        if (end == std::string::npos) end = trimmed.size();
        const std::string token = common::trim_ascii(std::string_view(trimmed).substr(pos, end - pos));
        pos = (end < trimmed.size()) ? (end + 1) : trimmed.size();
        if (token.empty()) continue;

        std::vector<std::string> segs;
        std::size_t s_pos = 0;
        while (s_pos <= token.size()) {
            const std::size_t colon = token.find(':', s_pos);
            if (colon == std::string::npos) {
                segs.push_back(common::trim_ascii(std::string_view(token).substr(s_pos)));
                break;
            }
            segs.push_back(common::trim_ascii(std::string_view(token).substr(s_pos, colon - s_pos)));
            s_pos = colon + 1;
        }

        auto parse_pos_int = [](const std::string& s, int& out) -> bool {
            if (s.empty()) return false;
            int v = 0;
            for (unsigned char ch : s) {
                if (!std::isdigit(ch)) return false;
                v = v * 10 + (ch - '0');
                if (v > kCookMaxPortions) v = kCookMaxPortions;
            }
            out = v;
            return true;
        };

        CookingPlanEntry entry{};
        entry.target_is_rounds = true;
        if (segs.size() == 1) {
            entry.recipe_id = segs[0];
            entry.recipe_name = segs[0];
            entry.appliance = "any";
            entry.target_count = 1;
        } else if (segs.size() == 2) {
            int parsed_rounds = 0;
            if (parse_pos_int(segs[1], parsed_rounds)) {
                entry.recipe_id = segs[0];
                entry.recipe_name = segs[0];
                entry.appliance = "any";
                entry.target_count = std::clamp(parsed_rounds, 1, kCookMaxPortions);
            } else {
                entry.appliance = segs[0];
                entry.recipe_id = segs[1];
                entry.recipe_name = segs[1];
                entry.target_count = 1;
            }
        } else {
            entry.appliance = segs[0];
            entry.recipe_id = segs[1];
            entry.recipe_name = segs[1];
            int parsed_rounds = 1;
            if (parse_pos_int(segs[2], parsed_rounds)) {
                entry.target_count = std::clamp(parsed_rounds, 1, kCookMaxPortions);
            } else {
                entry.target_count = 1;
            }
        }
        if (!entry.recipe_name.empty()) {
            spec.entries.push_back(std::move(entry));
        }
    }
    return Result<CookingPlanSpec>::success(std::move(spec));
}

std::map<std::string, int> parse_inventory_counts_from_texts(const std::vector<std::string>& lines) {
    std::map<std::string, int> out;
    for (const auto& raw : lines) {
        const std::string line = common::trim_ascii(raw);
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
        name = common::trim_ascii(name);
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
        const std::string line = common::trim_ascii(raw);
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
        name = common::trim_ascii(name);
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

std::optional<JsonValue> build_cooking_inventory_sync_metric_json(
    const CookingInventorySyncPayload& payload) {
    if (payload.mode == CookingInventorySyncMode::Replace) {
        JsonValue items_obj = JsonValue::object();
        for (const auto& [raw_id, counts] : payload.items) {
            const std::string mat_id = common::trim_ascii(raw_id);
            if (mat_id.empty() || (counts.size() != 1u && counts.size() != 3u)) {
                continue;
            }
            bool valid = true;
            JsonValue arr = JsonValue::array();
            for (int c : counts) {
                if (c < 0) {
                    valid = false;
                    break;
                }
                arr.push_back(std::clamp(c, 0, kMetricMaxItemCount));
            }
            if (!valid) continue;
            items_obj.set(mat_id, std::move(arr));
        }
        // 失败闭合：replace 模式下若无任何合法条目则拒绝发射，防止误清空 Android 背包存储。
        if (items_obj.as_object().empty()) {
            return std::nullopt;
        }
        JsonValue unresolved_arr = JsonValue::array();
        const std::size_t n_unres = std::min(payload.unresolved.size(), kMetricMaxUnresolvedSlots);
        for (std::size_t i = 0; i < n_unres; ++i) {
            const auto& u = payload.unresolved[i];
            JsonValue uo = JsonValue::object();
            uo.set("material_id", u.material_id);
            uo.set("stars", std::clamp(u.stars, 0, 3));
            uo.set("row", std::max(0, u.row));
            uo.set("col", std::max(0, u.col));
            uo.set("reason", u.reason);
            unresolved_arr.push_back(std::move(uo));
        }
        JsonValue obj = JsonValue::object();
        obj.set("phase", "cooking_inventory_sync");
        obj.set("mode", "replace");
        obj.set("complete", payload.complete);
        obj.set("items", std::move(items_obj));
        obj.set("unresolved", std::move(unresolved_arr));
        return obj;
    }

    // Merge 模式：仅允许合法星级键（"0" 或 "1".."3" 子集，严禁同一食材混用 "0" 与 "1".."3"）。
    JsonValue readings_obj = JsonValue::object();
    for (const auto& [raw_id, levels] : payload.readings) {
        const std::string mat_id = common::trim_ascii(raw_id);
        if (mat_id.empty() || levels.empty()) continue;
        bool has_zero = false;
        bool has_starred = false;
        bool valid = true;
        for (const auto& [star, cnt] : levels) {
            if (star < 0 || star > 3 || cnt < 0) {
                valid = false;
                break;
            }
            if (star == 0) has_zero = true;
            else has_starred = true;
        }
        if (!valid || (has_zero && has_starred)) continue;

        JsonValue lv_obj = JsonValue::object();
        for (const auto& [star, cnt] : levels) {
            lv_obj.set(std::to_string(star), std::clamp(cnt, 0, kMetricMaxItemCount));
        }
        readings_obj.set(mat_id, std::move(lv_obj));
    }
    if (readings_obj.as_object().empty()) {
        return std::nullopt;
    }
    JsonValue obj = JsonValue::object();
    obj.set("phase", "cooking_inventory_sync");
    obj.set("mode", "merge");
    obj.set("readings", std::move(readings_obj));
    return obj;
}

bool emit_cooking_inventory_sync_metric(TaskContext& ctx,
                                        const CookingInventorySyncPayload& payload) {
    if (!ctx.log) return false;
    const auto obj = build_cooking_inventory_sync_metric_json(payload);
    if (!obj.has_value()) return false;
    detail::emit_metric_json(ctx, *obj);
    return true;
}

std::optional<JsonValue> build_cooking_consumed_metric_json(
    std::string_view recipe_id,
    int actual_dishes,
    const std::map<std::string, std::map<int, int>>& used_by_mat_star) {
    if (actual_dishes <= 0 || used_by_mat_star.empty()) {
        return std::nullopt;
    }
    JsonValue used_obj = JsonValue::object();
    for (const auto& [raw_id, levels] : used_by_mat_star) {
        const std::string mat_id = common::trim_ascii(raw_id);
        if (mat_id.empty() || levels.empty()) continue;
        bool has_zero = false;
        bool has_starred = false;
        bool valid = true;
        for (const auto& [star, units] : levels) {
            if (star < 0 || star > 3) {
                valid = false;
                break;
            }
            if (units <= 0) continue;
            if (star == 0) has_zero = true;
            else has_starred = true;
        }
        if (!valid || (has_zero && has_starred) || (!has_zero && !has_starred)) continue;

        JsonValue lv_obj = JsonValue::object();
        for (const auto& [star, units] : levels) {
            if (units <= 0) continue;
            lv_obj.set(std::to_string(star), units);
        }
        if (!lv_obj.as_object().empty()) {
            used_obj.set(mat_id, std::move(lv_obj));
        }
    }
    if (used_obj.as_object().empty()) {
        return std::nullopt;
    }
    JsonValue obj = JsonValue::object();
    obj.set("phase", "cooking_consumed");
    const std::string rid = common::trim_ascii(recipe_id);
    if (!rid.empty()) {
        obj.set("recipe_id", rid);
    }
    obj.set("dishes", actual_dishes);
    obj.set("used", std::move(used_obj));
    return obj;
}

bool emit_cooking_consumed_metric(TaskContext& ctx,
                                  std::string_view recipe_id,
                                  int actual_dishes,
                                  const std::map<std::string, std::map<int, int>>& used_by_mat_star) {
    if (!ctx.log) return false;
    const auto obj = build_cooking_consumed_metric_json(recipe_id, actual_dishes, used_by_mat_star);
    if (!obj.has_value()) return false;
    detail::emit_metric_json(ctx, *obj);
    return true;
}

bool scan_cooking_inventory_grid(TaskContext& ctx,
                                 const ImageView& frame_bgr,
                                 const BackpackItemRecognizer& recognizer,
                                 CookingInventorySnapshot& snapshot_out,
                                 int cols,
                                 int rows) {
    if (!ctx.mapper || frame_bgr.empty() || cols <= 0 || rows <= 0 ||
        !recognizer.ready() || recognizer.circuit_open()) {
        return false;
    }
    const Rect stock_roi = ctx.mapper->map_roi(kIngredientStockRoi720)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (stock_roi.w < cols * 16 || stock_roi.h < rows * 16) {
        return false;
    }

    const int cell_w = stock_roi.w / cols;
    const int cell_h = stock_roi.h / rows;
    std::vector<Rect> icon_rois;
    std::vector<Rect> count_rois;
    std::vector<std::pair<int, int>> grid_coords;
    icon_rois.reserve(static_cast<std::size_t>(cols * rows));
    count_rois.reserve(static_cast<std::size_t>(cols * rows));
    grid_coords.reserve(static_cast<std::size_t>(cols * rows));

    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const Rect cell{
                stock_roi.x + c * cell_w,
                stock_roi.y + r * cell_h,
                cell_w,
                cell_h,
            };
            icon_rois.push_back(BackpackItemRecognizer::make_square_icon_crop(cell, 0.44, 0.78)
                                    .clamped(frame_bgr.width(), frame_bgr.height()));
            const int cnt_y = cell.y + (cell.h * 62) / 100;
            count_rois.push_back(Rect{cell.x, cnt_y, cell.w, std::max(1, cell.bottom() - cnt_y)}
                                     .clamped(frame_bgr.width(), frame_bgr.height()));
            grid_coords.emplace_back(r, c);
        }
    }

    BackpackScanOptions scan_opts{};
    scan_opts.tabs = {"Consumables", "Planting", "Creatures"};
    scan_opts.exclude_cards = true;
    const auto preds = recognizer.scan_slots(frame_bgr, icon_rois, scan_opts);
    if (!preds.has_value() || preds->size() != icon_rois.size()) {
        return false;
    }

    const auto meta_ptr = load_cooking_material_meta_cached(ctx.resolver);
    const CookingMaterialCatalogMeta& meta = *meta_ptr;
    int recognized_cells = 0;

    for (std::size_t i = 0; i < preds->size(); ++i) {
        const auto& pred = (*preds)[i];
        const auto [row, col] = grid_coords[i];
        if (pred.is_empty()) continue;

        if (!pred.is_high_confidence()) {
            snapshot_out.unresolved_slots.push_back(
                CookingInventoryUnresolvedSlot{"", 0, row, col, "uncertain"});
            continue;
        }

        const std::string resolved_name = recognizer.bank().resolve_alias(pred.canonical_name);
        const std::string canon = resolved_name.empty() ? pred.canonical_name : resolved_name;
        const std::string mat_id = (pred.item_id > 0)
                                       ? std::to_string(pred.item_id)
                                       : meta.resolve_material_id(canon, &snapshot_out, &recognizer.bank());

        // 若已加载烹饪食材目录，则跳过非食材物品（如成品菜肴或界面其他图标），避免污染食材库存并阻断 OCR 回退。
        if (meta.loaded() && (mat_id.empty() || !meta.is_known_cooking_material(mat_id))) {
            continue;
        }

        std::optional<int> count;
        if (ctx.ocr != nullptr && !count_rois[i].empty()) {
            // 紧致格位角标数字：优先 only_rec 跳过检测，未解析出数字时回落 det+rec 保零退化。
            count = parse_grid_cell_count_ocr(
                ctx.ocr->recognize(frame_bgr, count_rois[i], OcrOptions{.only_rec = true}));
            if (!count.has_value()) {
                count = parse_grid_cell_count_ocr(ctx.ocr->recognize(frame_bgr, count_rois[i]));
            }
        }
        if (!count.has_value()) {
            snapshot_out.unresolved_slots.push_back(
                CookingInventoryUnresolvedSlot{mat_id.empty() ? canon : mat_id, 0, row, col, "count_unreadable"});
            continue;
        }

        ++recognized_cells;
        if (!canon.empty()) {
            snapshot_out.ingredient_counts[canon] += *count;
            if (!mat_id.empty()) {
                snapshot_out.name_to_material_id[canon] = mat_id;
            }
            for (const auto& tok : recognizer.bank().resolve_ingredient_tokens(canon)) {
                if (!tok.empty() && tok != canon) {
                    snapshot_out.ingredient_counts[tok] += *count;
                }
            }
        } else if (!mat_id.empty()) {
            snapshot_out.ingredient_counts[mat_id] += *count;
        }

        if (!mat_id.empty()) {
            if (meta.is_known_unstarred(mat_id)) {
                const int total_for_mat = !canon.empty()
                                              ? snapshot_out.ingredient_counts[canon]
                                              : snapshot_out.ingredient_counts[mat_id];
                (void)merge_inventory_levels(snapshot_out.starred_inventory,
                                             {{mat_id, {{0, std::clamp(total_for_mat, 0, kMetricMaxItemCount)}}}});
            } else if (meta.is_known_starred(mat_id)) {
                snapshot_out.unresolved_slots.push_back(
                    CookingInventoryUnresolvedSlot{mat_id, 0, row, col, "star_unverified"});
            }
        }
    }

    snapshot_out.grid_scanned = (recognized_cells > 0);
    return recognized_cells > 0;
}

bool recipe_explicitly_uses_crab(std::string_view id_or_name,
                                 const ResourceResolver* resolver) {
    const auto catalog = load_cuisine_recipe_catalog_cached(resolver);
    if (!catalog) {
        return false;
    }
    const auto* rec = catalog->find(id_or_name);
    return rec != nullptr && rec->uses_crab;
}

void hydrate_cooking_plan_entry(CookingPlanEntry& entry, const ResourceResolver* resolver) {
    if (!entry.ingredients.empty() || !entry.slot_materials.empty() || resolver == nullptr) {
        return;
    }
    const auto catalog = load_cuisine_recipe_catalog_cached(resolver);
    if (!catalog) {
        return;
    }
    const CuisineRecipeMeta* rec = catalog->find(entry.recipe_id);
    if (rec == nullptr && entry.recipe_name != entry.recipe_id) {
        rec = catalog->find(entry.recipe_name);
    }
    if (rec == nullptr) {
        return;
    }
    if ((entry.appliance.empty() || entry.appliance == "any") && !rec->appliance.empty()) {
        entry.appliance = rec->appliance;
    }
    if (entry.category.empty() && !rec->category.empty()) {
        entry.category = rec->category;
    }

    const auto meta_ptr = load_cooking_material_meta_cached(resolver);
    const CookingMaterialCatalogMeta& meta = *meta_ptr;

    for (const auto& slot : rec->slots) {
        if (slot.accepts.empty()) continue;
        std::string concrete_name;
        if (slot.accepts.size() == 1u && !slot.is_category) {
            concrete_name = meta.single_item_name_for_token(slot.accepts[0]);
        }
        if (!concrete_name.empty()) {
            auto it = std::find_if(entry.ingredients.begin(), entry.ingredients.end(),
                                   [&](const PlanIngredientReq& r) { return r.name == concrete_name; });
            if (it != entry.ingredients.end()) {
                ++it->count;
            } else {
                entry.ingredients.push_back(PlanIngredientReq{std::move(concrete_name), 1});
            }
        } else {
            entry.slot_materials.push_back(slot.accepts);
        }
    }
}

CookingInventorySnapshot recognize_inventory_and_proficiency(
    TaskContext& ctx,
    const ImageView& frame_bgr,
    const BackpackItemRecognizer* recognizer_override,
    bool allow_grid_scan) {
    CookingInventorySnapshot snap{};
    if (!ctx.mapper || frame_bgr.empty()) {
        return snap;
    }

    if (allow_grid_scan) {
        const BackpackItemRecognizer* bp = recognizer_override;
        if (bp == nullptr && ctx.coastal_ai != nullptr) {
            bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
        }

        if (bp != nullptr && bp->ready() && !bp->circuit_open()) {
            (void)scan_cooking_inventory_grid(ctx, frame_bgr, *bp, snap);
        }
    }

    if (snap.ingredient_counts.empty() && ctx.ocr != nullptr) {
        const Rect stock_roi = ctx.mapper->map_roi(kIngredientStockRoi720);
        if (!stock_roi.empty()) {
            const auto r = ctx.ocr->recognize(frame_bgr, stock_roi);
            std::vector<std::string> lines;
            lines.reserve(r.size());
            for (const auto& b : r) lines.push_back(b.text);
            snap.ingredient_counts = parse_inventory_counts_from_texts(lines);
        }
    }

    if (ctx.ocr != nullptr) {
        const Rect list_roi = ctx.mapper->map_roi(kRecipeListRoi720);
        if (!list_roi.empty()) {
            const auto r = ctx.ocr->recognize(frame_bgr, list_roi);
            std::vector<std::string> lines;
            lines.reserve(r.size());
            for (const auto& b : r) lines.push_back(b.text);
            parse_proficiency_from_texts(lines, snap.proficiency_levels, snap.unmastered_recipes);
        }
    }

    snap.recognized = !snap.ingredient_counts.empty() || !snap.proficiency_levels.empty();
    return snap;
}

std::optional<CookingPlanStepChoice> select_next_planned_recipe(
    const CookingPlanSpec& spec,
    const CookingInventorySnapshot& inventory,
    const std::map<std::string, int>& cooked_counts,
    const std::set<std::string>& skipped_recipes) {
    return select_next_planned_recipe_impl(
        spec, inventory, cooked_counts, skipped_recipes, nullptr, nullptr);
}

CookingPlanRunResult run_cooking_plan(TaskContext& ctx,
                                      const CookingPlanSpec& spec,
                                      const AutoCookTaskConfig& base_cfg,
                                      const MobileCookingVision* vision_override,
                                      const BackpackItemRecognizer* recognizer_override) {
    CookingPlanRunResult out{};
    // 统一合并并清洗禁用物品清单：计划显式声明（含显式空数组）优先，否则回落到 base_cfg。
    std::vector<std::string> effective_excluded =
        spec.has_excluded_items ? sanitize_excluded_items(spec.excluded_items)
                                : (!spec.excluded_items.empty()
                                       ? sanitize_excluded_items(spec.excluded_items)
                                       : sanitize_excluded_items(base_cfg.excluded_items));
    if (spec.entries.empty()) {
        AutoCookTaskConfig fb_cfg = base_cfg;
        fb_cfg.excluded_items = std::move(effective_excluded);
        const AutoCookTaskResult r = run_auto_cook_task(ctx, fb_cfg, vision_override);
        out.ok = r.ok;
        out.used_fallback = true;
        out.rounds_completed = r.rounds_completed;
        out.dishes_completed = r.dishes_completed;
        out.stop_reason = r.stop_reason;
        out.message = r.message;
        return out;
    }

    // 离线菜谱元数据回填：仅对 ingredients 与 slot_materials 同时为空的条目生效，绝不覆写调用方显式食材配置。
    CookingPlanSpec effective_spec = spec;
    effective_spec.excluded_items = std::move(effective_excluded);
    for (auto& entry : effective_spec.entries) {
        hydrate_cooking_plan_entry(entry, ctx.resolver);
    }

    const BackpackItemRecognizer* slot_bp =
        ctx.coastal_ai ? ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver) : nullptr;
    const BackpackItemRecognizer* bp = recognizer_override ? recognizer_override : slot_bp;
    // Fail-Closed 红线：计划配置了非空禁用物品但槽位识别模型未就绪/已熔断，直接停下整套计划避免连续白跑后续菜谱。
    if (!effective_spec.excluded_items.empty() &&
        (slot_bp == nullptr || !slot_bp->ready() || !slot_bp->bank_ready() ||
         !slot_bp->bank().has_catalog() || slot_bp->circuit_open())) {
        out.ok = false;
        out.stop_reason = "excluded_item_model_unavailable";
        out.message = "已配置禁用物品但物品识别模型未就绪/已熔断，为防止误耗已停止烹饪计划。";
        detail::emit_err(ctx, out.message);
        return out;
    }
    const BackpackPrototypeBank* bank = (bp != nullptr && bp->bank_ready()) ? &bp->bank() : nullptr;
    const auto mat_meta_ptr = load_cooking_material_meta_cached(ctx.resolver);
    const CookingMaterialCatalogMeta& mat_meta = *mat_meta_ptr;

    // 区分轮数进度（round-based 条目）与份数进度（portion-based 条目），避免 5 连拉满时把份数与轮数混算。
    std::map<std::string, int> progress_counts;
    std::map<std::string, int> cooked_rounds;
    std::map<std::string, int> cooked_dishes;
    std::set<std::string> attempted_recipe_ids;
    std::set<std::string> skipped_recipes;

    // 规划期前置跳过：显式依赖已被禁用食材的计划条目提前标记跳过并打印告警，同时保留运行时视觉槽位硬防线。
    if (!effective_spec.excluded_items.empty()) {
        for (const auto& entry : effective_spec.entries) {
            std::string blocked_item;
            if (!entry_passes_slot_and_crab_guards(
                    effective_spec, entry, &mat_meta, bank, &blocked_item) &&
                !blocked_item.empty()) {
                skipped_recipes.insert(entry.recipe_id);
                detail::emit_warn(ctx, "菜谱「" + entry.recipe_name + "」显式依赖禁用物品「" +
                                           blocked_item + "」，已前置跳过。");
            }
        }
    }
    CookingInventorySnapshot cached_inv{};
    bool need_inventory_scan = true;
    Image last_frame;
    bool has_frame = false;
    int guard_loops = 0;
    int consecutive_quality_blocks = 0;
    bool consecutive_block_had_excluded = false;
    constexpr int kMaxPlanLoops = 32;

    while (!ctx.should_stop() && guard_loops++ < kMaxPlanLoops) {
        if (need_inventory_scan) {
            const auto frame = ctx.frames ? ctx.frames->capture() : Result<Image>::failure("no screen");
            if (!frame.ok()) {
                out.ok = false;
                out.stop_reason = "capture_failed";
                out.message = "烹饪计划截屏失败";
                return out;
            }
            last_frame = frame.value.clone();
            has_frame = true;
            // 烹饪主界面右侧为 3D 场景与单列圆弧，并非 4x4 选料抽屉，禁用网格扫槽避免误识别 3D 背景污染库存同步。
            cached_inv = recognize_inventory_and_proficiency(
                ctx, last_frame.view(), bp, /*allow_grid_scan=*/false);
            if (mat_meta.loaded()) {
                for (const auto& [name, _] : cached_inv.ingredient_counts) {
                    if (cached_inv.name_to_material_id.count(name) > 0) continue;
                    const std::string mat_id = mat_meta.resolve_material_id(name, &cached_inv, bank);
                    if (!mat_id.empty()) {
                        cached_inv.name_to_material_id[name] = mat_id;
                    }
                }
                for (const auto& entry : effective_spec.entries) {
                    for (const auto& req : entry.ingredients) {
                        if (req.name.empty() || cached_inv.name_to_material_id.count(req.name) > 0) continue;
                        const std::string mat_id = mat_meta.resolve_material_id(req.name, &cached_inv, bank);
                        if (!mat_id.empty()) {
                            cached_inv.name_to_material_id[req.name] = mat_id;
                        }
                    }
                }
            }
            need_inventory_scan = false;
            maybe_emit_verified_inventory_sync(ctx, cached_inv, mat_meta, bank);
        }

        const auto choice = select_next_planned_recipe_impl(
            effective_spec, cached_inv, progress_counts, skipped_recipes, &mat_meta, bank);
        if (!choice.has_value()) {
            if (out.recipes_attempted == 0 && effective_spec.fallback_to_selected) {
                detail::emit_warn(ctx, "烹饪计划未匹配到可执行菜谱，回退至当前选中菜谱。");
                AutoCookTaskConfig fb_cfg = base_cfg;
                fb_cfg.excluded_items = effective_spec.excluded_items;
                const AutoCookTaskResult fb = run_auto_cook_task(ctx, fb_cfg, vision_override);
                out.ok = fb.ok;
                out.used_fallback = true;
                out.rounds_completed += fb.rounds_completed;
                out.dishes_completed += fb.dishes_completed;
                out.stop_reason = fb.stop_reason;
                out.message = fb.message;
                return out;
            }
            out.stop_reason = "plan_completed";
            out.message = "烹饪计划已完成";
            return out;
        }

        if (!has_frame) {
            const auto frame = ctx.frames ? ctx.frames->capture() : Result<Image>::failure("no screen");
            if (!frame.ok()) {
                out.ok = false;
                out.stop_reason = "capture_failed";
                out.message = "烹饪计划截屏失败";
                return out;
            }
            last_frame = frame.value.clone();
            has_frame = true;
        }

        bool recipe_selected = false;
        if (const auto pt = locate_recipe_in_list(ctx, last_frame.view(), choice->recipe_name); pt.has_value()) {
            if (ctx.touch) {
                (void)ctx.touch->click(pt->x, pt->y);
            }
            if (ctx.clock) {
                ctx.clock->sleep_s(0.35);
            }
            recipe_selected = true;
        } else {
            // 委托 select_cooking_recipe（覆盖已选中详情卡直通、3×3 大卡神经网络秒定位、滚动到底早停与跨 4 类页签扫描）。
            const auto sel = select_cooking_recipe(ctx, choice->recipe_name, /*max_scroll_pages=*/10, bp);
            if (sel.ok) {
                recipe_selected = true;
            } else if (sel.stop_reason == "stopped") {
                out.ok = false;
                out.stop_reason = "manual_stop";
                out.message = "烹饪计划已手动停止";
                return out;
            } else if (sel.stop_reason == "capture_failed") {
                out.ok = false;
                out.stop_reason = "capture_failed";
                out.message = "烹饪计划截屏失败";
                return out;
            } else if (sel.stop_reason == "recipe_unmastered") {
                skipped_recipes.insert(choice->recipe_id);
                has_frame = false;
                detail::emit_warn(ctx, "菜谱「" + choice->recipe_name + "」尚未掌握（待掌握），已跳过。");
                if (effective_spec.entries.size() == 1u && !effective_spec.fallback_to_selected) {
                    out.ok = false;
                    out.stop_reason = "recipe_unmastered";
                    out.message = "目标菜谱尚未掌握：" + choice->recipe_name;
                    return out;
                }
                continue;
            }
        }

        if (!recipe_selected) {
            if (effective_spec.fallback_to_selected) {
                detail::emit_warn(ctx, "未在菜谱列表中识别到「" + choice->recipe_name + "」，回退至当前选中菜谱。");
                AutoCookTaskConfig fb_cfg = base_cfg;
                fb_cfg.recipe.clear();
                // 严禁回退时丢失计划轮数上限（避免 max_rounds=0 将停在光标处的任意菜谱烧光库存）。
                if (fb_cfg.max_rounds <= 0) {
                    int planned_cap = 1;
                    for (const auto& entry : effective_spec.entries) {
                        if (entry.recipe_id == choice->recipe_id && entry.target_count > 0) {
                            planned_cap = entry.target_count;
                            break;
                        }
                    }
                    fb_cfg.use_custom_rounds = false;
                    fb_cfg.has_explicit_max_rounds = true;
                    fb_cfg.max_rounds = std::max(1, planned_cap);
                }
                fb_cfg.excluded_items = effective_spec.excluded_items;
                const AutoCookTaskResult fb = run_auto_cook_task(ctx, fb_cfg, vision_override);
                out.used_fallback = true;
                out.rounds_completed += fb.rounds_completed;
                out.dishes_completed += fb.dishes_completed;
                // 若目标菜未找到且回退后 0 轮产出（如光标停在缺料灰卡），必须判定失败而非假成功。
                if (fb.rounds_completed == 0 && out.rounds_completed == 0) {
                    out.ok = false;
                    out.stop_reason = "recipe_not_found";
                    out.message = "未识别到目标菜谱「" + choice->recipe_name + "」，回退烹饪亦无可用产出";
                } else {
                    out.ok = fb.ok;
                    out.stop_reason = fb.stop_reason;
                    out.message = fb.message;
                }
                return out;
            }
            out.ok = false;
            out.stop_reason = "recipe_not_found";
            out.message = "未识别到目标菜谱：" + choice->recipe_name;
            return out;
        }

        const CookingPlanEntry* matched_entry = nullptr;
        for (const auto& entry : effective_spec.entries) {
            if (entry.recipe_id == choice->recipe_id) {
                matched_entry = &entry;
                break;
            }
        }

        // P1-01 + NEW-02 + PR #1689/#1881：根据条目单位、可用库存上限与「今日熟练度已满时停止」拆分 max_rounds / target_batch。
        AutoCookTaskConfig step_cfg = base_cfg;
        step_cfg.use_custom_rounds = false;
        step_cfg.has_explicit_max_rounds = true;
        step_cfg.recipe.clear();
        step_cfg.daily_proficiency_portions = 0;
        step_cfg.daily_prior_portions = 0;
        step_cfg.crab_guard_enabled =
            effective_spec.crab_guard_enabled &&
            (matched_entry == nullptr || !entry_explicitly_uses_crab(effective_spec, *matched_entry, ctx.resolver));
        // 禁用物品清单严格无显式菜谱豁免，直接透传给每道菜的运行时槽位检查。
        step_cfg.excluded_items = effective_spec.excluded_items;

        const bool fill_daily_for_entry =
            base_cfg.stop_when_daily_full &&
            base_cfg.auto_max_batch &&
            base_cfg.target_batch == 0 &&
            matched_entry != nullptr &&
            matched_entry->unlimited;
        if (fill_daily_for_entry) {
            const auto prof_table = load_daily_proficiency_table(ctx.resolver);
            const std::string rec_quality = lookup_recipe_quality(choice->recipe_name, ctx.resolver);
            step_cfg.daily_proficiency_portions = resolve_daily_proficiency_portions(rec_quality, prof_table);
            step_cfg.daily_prior_portions = cooked_dishes[choice->recipe_id];
        }

        const bool want_batch = base_cfg.auto_max_batch || base_cfg.target_batch > 0;
        const int preferred_batch = (base_cfg.target_batch > 0)
                                        ? std::clamp(base_cfg.target_batch, 1, kCookMaxBatch)
                                        : (base_cfg.auto_max_batch ? kCookMaxBatch : 1);
        const std::optional<int> usable_portions =
            (matched_entry != nullptr)
                ? max_usable_portions_for_entry(effective_spec, *matched_entry, cached_inv, &mat_meta, bank)
                : std::nullopt;

        if (fill_daily_for_entry) {
            const int cap_portions = usable_portions.has_value()
                                         ? std::min(kCookMaxPortions, *usable_portions)
                                         : kCookMaxPortions;
            step_cfg.max_rounds = cap_portions;
            if (usable_portions.has_value() && *usable_portions < kCookMaxBatch) {
                step_cfg.target_batch = std::max(1, *usable_portions);
            } else {
                step_cfg.target_batch = 0;
            }
        } else if (matched_entry != nullptr && matched_entry->target_is_rounds) {
            const int rem_rounds = matched_entry->unlimited
                                       ? kCookMaxPortions
                                       : std::max(0, matched_entry->target_count - cooked_rounds[choice->recipe_id]);
            if (!want_batch) {
                step_cfg.max_rounds = usable_portions.has_value()
                                          ? std::min(rem_rounds, *usable_portions)
                                          : rem_rounds;
                step_cfg.target_batch = 0;
            } else if (usable_portions.has_value()) {
                if (*usable_portions < preferred_batch) {
                    step_cfg.max_rounds = 1;
                    step_cfg.target_batch = std::max(1, *usable_portions);
                } else {
                    step_cfg.max_rounds = std::min(rem_rounds, *usable_portions / preferred_batch);
                    step_cfg.target_batch = preferred_batch;
                }
            } else {
                step_cfg.max_rounds = rem_rounds;
                step_cfg.target_batch = base_cfg.target_batch;
            }
        } else {
            const int rem_portions = (matched_entry != nullptr && !matched_entry->unlimited)
                                         ? std::max(0, matched_entry->target_count - cooked_dishes[choice->recipe_id])
                                         : kCookMaxPortions;
            const int cap_portions = usable_portions.has_value()
                                         ? std::min(rem_portions, *usable_portions)
                                         : rem_portions;
            if (!want_batch) {
                step_cfg.max_rounds = cap_portions;
                step_cfg.target_batch = 0;
            } else if (cap_portions < preferred_batch) {
                step_cfg.max_rounds = 1;
                step_cfg.target_batch = std::max(1, cap_portions);
            } else {
                step_cfg.max_rounds = cap_portions / preferred_batch;
                step_cfg.target_batch = preferred_batch;
            }
        }

        if (step_cfg.max_rounds <= 0) {
            skipped_recipes.insert(choice->recipe_id);
            continue;
        }

        const AutoCookTaskResult step_res = run_auto_cook_task(ctx, step_cfg, vision_override);
        has_frame = false;
        if (attempted_recipe_ids.insert(choice->recipe_id).second) {
            ++out.recipes_attempted;
        }

        // 仅按真实产出累加 rounds/dishes、扣减缓存库存并按已核实星级发射 cooking_consumed。
        const int actual_rounds = std::max(0, step_res.rounds_completed);
        const int actual_dishes = std::max(0, step_res.dishes_completed);
        if (actual_dishes > 0) {
            out.rounds_completed += actual_rounds;
            out.dishes_completed += actual_dishes;
            cooked_rounds[choice->recipe_id] += actual_rounds;
            cooked_dishes[choice->recipe_id] += actual_dishes;
            progress_counts[choice->recipe_id] =
                (matched_entry != nullptr && matched_entry->target_is_rounds)
                    ? cooked_rounds[choice->recipe_id]
                    : cooked_dishes[choice->recipe_id];
            out.cooked_counts[choice->recipe_id] += actual_dishes;
            if (matched_entry != nullptr && !matched_entry->ingredients.empty()) {
                std::map<std::string, std::map<int, int>> used_by_mat_star;
                for (const auto& req : matched_entry->ingredients) {
                    if (req.name.empty() || req.count <= 0) continue;
                    const int used_units = req.count * actual_dishes;
                    out.consumed_ingredients[req.name] += used_units;
                    if (auto it = cached_inv.ingredient_counts.find(req.name);
                        it != cached_inv.ingredient_counts.end()) {
                        it->second = std::max(0, it->second - used_units);
                    }

                    // Fail-closed：仅在 material_id 与星级桶均已核实时才写入 cooking_consumed。
                    const std::string mat_id = mat_meta.resolve_material_id(req.name, &cached_inv, bank);
                    if (mat_id.empty()) continue;
                    if (mat_id != req.name) {
                        if (auto it = cached_inv.ingredient_counts.find(mat_id);
                            it != cached_inv.ingredient_counts.end()) {
                            it->second = std::max(0, it->second - used_units);
                        }
                    }

                    if (mat_meta.is_known_unstarred(mat_id)) {
                        used_by_mat_star[mat_id][0] += used_units;
                    } else if (const auto sit = cached_inv.starred_inventory.items.find(mat_id);
                               sit != cached_inv.starred_inventory.items.end()) {
                        if (sit->second.size() == 1u &&
                            is_inventory_level_verified(cached_inv.starred_inventory, mat_id, 0)) {
                            used_by_mat_star[mat_id][0] += used_units;
                        } else if (sit->second.size() == 3u) {
                            const IngredientReserve res_rule =
                                resolve_effective_reserve(effective_spec, cached_inv, req.name);
                            int verified_active_star = -1;
                            int active_count = 0;
                            for (int s = 1; s <= std::clamp(effective_spec.max_stars, 1, 3); ++s) {
                                if (is_inventory_level_verified(cached_inv.starred_inventory, mat_id, s) &&
                                    res_rule.allows(s, effective_spec.max_stars) &&
                                    sit->second[static_cast<std::size_t>(s - 1)] > 0) {
                                    verified_active_star = s;
                                    ++active_count;
                                }
                            }
                            if (active_count == 1 && verified_active_star > 0) {
                                used_by_mat_star[mat_id][verified_active_star] += used_units;
                            }
                        }
                    }
                }
                if (!used_by_mat_star.empty()) {
                    (void)consume_starred_inventory(cached_inv.starred_inventory, used_by_mat_star);
                    (void)emit_cooking_consumed_metric(ctx, choice->recipe_id, actual_dishes, used_by_mat_star);
                }
                if (!matched_entry->slot_materials.empty()) {
                    need_inventory_scan = true;
                }
            } else {
                // 未提供配方原料清单时缓存库存无法精确扣减，下轮重扫。
                need_inventory_scan = true;
            }
        }

        const CookPlanOutcome outcome = classify_cook_stop_reason(step_res.stop_reason);
        if (outcome == CookPlanOutcome::Unknown) {
            out.ok = false;
            out.stop_reason = step_res.stop_reason;
            out.message = step_res.message;
            return out;
        }
        if (is_quality_cap_stop(step_res.stop_reason)) {
            skipped_recipes.insert(choice->recipe_id);
            if (step_res.stop_reason == "excluded_item_slot") {
                consecutive_block_had_excluded = true;
                detail::emit_warn(ctx, "菜谱「" + choice->recipe_name + "」触发禁用物品保护，已跳过并续做下一道：" +
                                           step_res.message);
            }
            if (++consecutive_quality_blocks >= kCookQualityBlockLimit) {
                out.ok = true;
                out.stop_reason = step_res.stop_reason;
                out.message = consecutive_block_had_excluded
                                  ? "连续 3 道菜触发禁用物品/品质上限保护，结束烹饪计划"
                                  : "连续 3 道菜触发品质上限保护，结束烹饪计划";
                return out;
            }
            continue;
        }
        consecutive_quality_blocks = 0;
        consecutive_block_had_excluded = false;

        if (step_res.stop_reason == "crab_slot" ||
            step_res.stop_reason == "daily_proficiency_full" ||
            step_res.stop_reason == "daily_unconfirmed" ||
            step_res.stop_reason == "batch_unsafe") {
            skipped_recipes.insert(choice->recipe_id);
            continue;
        }

        if (ctx.should_stop() || step_res.stop_reason == "manual_stop") {
            out.ok = step_res.ok;
            out.stop_reason = "manual_stop";
            out.message = step_res.message.empty() ? "烹饪计划已手动停止" : step_res.message;
            return out;
        }
        if (actual_dishes == 0) {
            out.ok = false;
            out.stop_reason = step_res.stop_reason.empty() ? "zero_dishes_completed" : step_res.stop_reason;
            out.message = step_res.message.empty()
                              ? ("菜谱「" + choice->recipe_name + "」0 产出，中止烹饪计划")
                              : step_res.message;
            return out;
        }
        if (!step_res.ok && outcome == CookPlanOutcome::Failed) {
            out.ok = false;
            out.stop_reason = step_res.stop_reason;
            out.message = step_res.message;
            return out;
        }
        if (step_res.stop_reason == "backpack_full") {
            out.ok = step_res.ok;
            out.stop_reason = step_res.stop_reason;
            out.message = step_res.message;
            return out;
        }
        if (step_res.stop_reason == "ingredients_exhausted") {
            skipped_recipes.insert(choice->recipe_id);
            need_inventory_scan = true;
        }
    }

    out.stop_reason = ctx.should_stop() ? "manual_stop" : "plan_completed";
    out.message = "烹饪计划执行结束";
    return out;
}

std::string lookup_recipe_quality(std::string_view recipe_name, const ResourceResolver* resolver) {
    if (recipe_name.empty() || resolver == nullptr) return {};
    const auto cat = load_cuisine_recipe_catalog_cached(resolver);
    if (!cat) return {};
    const auto* rec = cat->find(recipe_name);
    return rec != nullptr ? rec->quality : std::string();
}

AutoCookingActionResult run_auto_cooking_action(TaskContext& ctx,
                                                std::string_view action_param_json,
                                                const MobileCookingVision* vision_override,
                                                const BackpackItemRecognizer* recognizer_override) {
    const AutoCookTaskConfig base_cfg = AutoCookTaskConfig::from_json(action_param_json);

    std::string raw_plan;
    std::optional<bool> pi_fallback;
    std::optional<bool> pi_explore_unmastered;
    std::optional<bool> pi_crab_guard;
    if (!action_param_json.empty()) {
        if (auto parsed = parse_json(action_param_json); parsed.ok() && parsed.value.is_object()) {
            const auto& obj = parsed.value;
            if (const auto* plan_val = obj.find("cooking_plan"); plan_val != nullptr) {
                if (plan_val->is_string()) {
                    raw_plan = common::trim_ascii(plan_val->as_string());
                } else if (plan_val->is_object() || plan_val->is_array()) {
                    raw_plan = plan_val->dump();
                }
            }
            if (const auto* fb = obj.find("plan_fallback_to_selected"); fb && fb->is_bool()) {
                pi_fallback = fb->as_bool();
            }
            if (const auto* ex = obj.find("explore_unmastered"); ex && ex->is_bool()) {
                pi_explore_unmastered = ex->as_bool();
            }
            if (const auto* cg = obj.find("crab_guard_enabled"); cg && cg->is_bool()) {
                pi_crab_guard = cg->as_bool();
            }
        }
    }

    if (raw_plan.empty()) {
        const AutoCookTaskResult r = run_auto_cook_task(ctx, base_cfg, vision_override);
        AutoCookingActionResult out{};
        out.ok = r.ok;
        out.used_plan_runner = false;
        out.rounds_completed = r.rounds_completed;
        out.dishes_completed = r.dishes_completed;
        out.stop_reason = r.stop_reason;
        out.message = r.message;
        return out;
    }

    auto plan_res = parse_cooking_plan(raw_plan);
    if (!plan_res.ok()) {
        AutoCookingActionResult out{};
        out.ok = false;
        out.used_plan_runner = true;
        out.stop_reason = "invalid_cooking_plan";
        out.message = "烹饪计划解析失败：" + plan_res.error;
        detail::emit_err(ctx, out.message);
        return out;
    }

    CookingPlanSpec spec = std::move(plan_res.value);
    if (!spec.has_fallback_to_selected && pi_fallback.has_value()) {
        spec.fallback_to_selected = *pi_fallback;
    }
    if (!spec.has_explore_unmastered && pi_explore_unmastered.has_value()) {
        spec.explore_unmastered = *pi_explore_unmastered;
    }
    if (!spec.has_crab_guard_enabled && pi_crab_guard.has_value()) {
        spec.crab_guard_enabled = *pi_crab_guard;
    }
    if (!spec.has_excluded_items && !base_cfg.excluded_items.empty()) {
        spec.excluded_items = base_cfg.excluded_items;
    }

    const CookingPlanRunResult pr = run_cooking_plan(ctx, spec, base_cfg, vision_override, recognizer_override);
    AutoCookingActionResult out{};
    out.ok = pr.ok;
    out.used_plan_runner = true;
    out.used_fallback = pr.used_fallback;
    out.recipes_attempted = pr.recipes_attempted;
    out.rounds_completed = pr.rounds_completed;
    out.dishes_completed = pr.dishes_completed;
    out.cooked_counts = pr.cooked_counts;
    out.consumed_ingredients = pr.consumed_ingredients;
    out.stop_reason = pr.stop_reason;
    out.message = pr.message;
    return out;
}

} // namespace petit
