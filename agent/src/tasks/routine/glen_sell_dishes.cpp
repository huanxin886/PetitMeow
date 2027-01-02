#include "petit/glen_sell_dishes.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/network_recovery.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/shop_craft.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

constexpr int kMinSliderSteps = 12;
constexpr int kMaxSliderStepsCap = 100;
constexpr int kMaxReasonableDishPrice = 1000000;
constexpr int kMaxReasonableDishStamina = 5000;
constexpr int kMaxReasonableSellCount = 9999;

bool parse_exact_int_in_range(const JsonValue& v, int min_val, int max_val, int& out) noexcept {
    if (!v.is_number()) return false;
    const double d = v.as_double(0.0);
    if (!std::isfinite(d) || std::floor(d) != d) return false;
    if (d < static_cast<double>(min_val) || d > static_cast<double>(max_val)) return false;
    out = static_cast<int>(d);
    return true;
}

bool has_multiple_distinct_prices(const std::vector<int>& prices) noexcept {
    if (prices.size() < 2u) return false;
    const int first = prices.front();
    for (std::size_t i = 1; i < prices.size(); ++i) {
        if (prices[i] != first) return true;
    }
    return false;
}

std::optional<std::string> read_text_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) return std::nullopt;
    return oss.str();
}

std::string make_default_scan_id(const IClock* clock) {
    const std::int64_t ts_ms =
        (clock != nullptr)
            ? static_cast<std::int64_t>(std::llround(clock->now_s() * 1000.0))
            : std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    return "dish_scan_" + std::to_string(std::max<std::int64_t>(0, ts_ms));
}

// 提取字符串中的首个正整数（允许千分位逗号如 "1,250" 与前后货币/单位标签）。
std::optional<int> extract_first_positive_int(std::string_view raw, int max_val) {
    std::string digits;
    digits.reserve(10);
    bool collecting = false;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch >= '0' && ch <= '9') {
            collecting = true;
            digits.push_back(ch);
            if (digits.size() > 8) return std::nullopt;
        } else if (collecting && ch == ',' && i + 1 < raw.size() &&
                   raw[i + 1] >= '0' && raw[i + 1] <= '9') {
            continue;
        } else if (collecting) {
            break;
        }
    }
    if (digits.empty()) return std::nullopt;
    const auto parsed = common::parse_int(digits);
    if (!parsed.has_value() || *parsed <= 0 || *parsed > max_val) {
        return std::nullopt;
    }
    return parsed;
}

bool contains_stamina_keyword(std::string_view text) {
    const std::string lower = common::to_lower_ascii(to_simplified(text));
    return lower.find("体力") != std::string::npos ||
           lower.find("力气") != std::string::npos ||
           lower.find("energy") != std::string::npos ||
           lower.find("stamina") != std::string::npos;
}

bool contains_price_exclusion_keyword(std::string_view text) {
    const std::string lower = common::to_lower_ascii(to_simplified(text));
    return lower.find("体力") != std::string::npos ||
           lower.find("力气") != std::string::npos ||
           lower.find("energy") != std::string::npos ||
           lower.find("stamina") != std::string::npos ||
           lower.find('/') != std::string::npos;
}

bool parse_plan_item_obj(const JsonValue& obj, DishPreselectItem& out, std::string& out_error) {
    if (!obj.is_object()) {
        out_error = "invalid_plan_item";
        return false;
    }
    const JsonValue* name_v = obj.find("name");
    if (!name_v || !name_v->is_string()) {
        out_error = "invalid_plan_item";
        return false;
    }
    out.name = common::trim_ascii(name_v->as_string());
    if (out.name.empty()) {
        out_error = "invalid_plan_item";
        return false;
    }

    const JsonValue* price_v = obj.find("unit_price");
    if (!price_v) price_v = obj.find("price");
    if (!price_v || !parse_exact_int_in_range(*price_v, 1, kMaxReasonableDishPrice, out.unit_price)) {
        out_error = "invalid_plan_item";
        return false;
    }

    const JsonValue* sell_v = obj.find("sell_count");
    if (!sell_v) sell_v = obj.find("count");
    if (!sell_v || !parse_exact_int_in_range(*sell_v, 0, kMaxReasonableSellCount, out.sell_count)) {
        out_error = "invalid_sell_count";
        return false;
    }

    if (const JsonValue* slot_v = obj.find("slot_index"); slot_v != nullptr) {
        if (!parse_exact_int_in_range(*slot_v, -1, 100000, out.slot_index)) {
            out_error = "invalid_plan_item";
            return false;
        }
    }
    if (const JsonValue* mp_v = obj.find("mixed_price"); mp_v != nullptr) {
        if (!mp_v->is_bool()) {
            out_error = "invalid_plan_item";
            return false;
        }
        out.mixed_price = mp_v->as_bool(false);
    }
    if (const JsonValue* exp_v = obj.find("expected_unit_prices"); exp_v != nullptr) {
        if (!exp_v->is_array()) {
            out_error = "invalid_expected_unit_prices";
            return false;
        }
        out.expected_unit_prices.clear();
        out.expected_unit_prices.reserve(exp_v->as_array().size());
        for (const auto& p : exp_v->as_array()) {
            int pv = 0;
            // 严格拒收 <= 0、超上限或非整数元素，防止静默丢弃元素破坏逐份顺序校验
            if (!parse_exact_int_in_range(p, 1, kMaxReasonableDishPrice, pv)) {
                out_error = "invalid_expected_unit_prices";
                return false;
            }
            out.expected_unit_prices.push_back(pv);
        }
    }
    return true;
}

bool parse_plan_container(const JsonValue& root, GlenSellDishesConfig& cfg) {
    if (root.is_array()) {
        for (const auto& item_v : root.as_array()) {
            DishPreselectItem item{};
            std::string err;
            if (!parse_plan_item_obj(item_v, item, err)) {
                cfg.valid = false;
                cfg.invalid_reason = err.empty() ? "invalid_plan_item" : err;
                return false;
            }
            if (item.sell_count > 0) {
                cfg.plan_items.push_back(std::move(item));
            }
        }
        return true;
    }
    if (!root.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "invalid_plan_json";
        return false;
    }

    if (const JsonValue* ac = root.find("auto_confirm_sell"); ac && ac->is_bool() && ac->as_bool(false)) {
        cfg.valid = false;
        cfg.auto_confirm_sell = false;
        cfg.invalid_reason = "auto_confirm_sell_forbidden";
        return false;
    }
    if (const JsonValue* pb = root.find("protect_buff"); pb && pb->is_bool()) {
        cfg.protect_buff = pb->as_bool(true);
    }
    if (const JsonValue* pm = root.find("protect_miracle"); pm && pm->is_bool()) {
        cfg.protect_miracle = pm->as_bool(true);
    }
    if (const JsonValue* sid = root.find("scan_id"); sid && sid->is_string() && cfg.scan_id.empty()) {
        cfg.scan_id = common::trim_ascii(sid->as_string());
    }

    const JsonValue* items_v = root.find("items");
    if (!items_v) items_v = root.find("dishes");
    if (items_v != nullptr) {
        if (!items_v->is_array()) {
            cfg.valid = false;
            cfg.invalid_reason = "invalid_plan_json";
            return false;
        }
        for (const auto& item_v : items_v->as_array()) {
            DishPreselectItem item{};
            std::string err;
            if (!parse_plan_item_obj(item_v, item, err)) {
                cfg.valid = false;
                cfg.invalid_reason = err.empty() ? "invalid_plan_item" : err;
                return false;
            }
            if (item.sell_count > 0) {
                cfg.plan_items.push_back(std::move(item));
            }
        }
        return true;
    }
    return true;
}

// 构造预选模式下的剩余需求表项
struct PreselectTargetState {
    std::string canonical_name;
    std::string display_name;
    int unit_price = 0;
    int remaining_sell = 0;
    int slot_index = -1;
    std::vector<int> expected_unit_prices;
    bool mixed_price = false;
};

int find_matching_pure_target_index(const std::vector<PreselectTargetState>& targets,
                                    std::string_view canonical_name,
                                    int slot_price,
                                    int slot_index,
                                    const std::vector<int>& portion_prices) {
    // 1. 优先精确命中同槽位 + 同菜名（即使单价或逐份顺序已变，也由后续 mismatch 校验捕获）
    if (slot_index >= 0) {
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (targets[i].remaining_sell > 0 &&
                targets[i].slot_index == slot_index &&
                targets[i].canonical_name == canonical_name) {
                return static_cast<int>(i);
            }
        }
    }
    // 2. 次优匹配无槽位绑定且逐份价格完全一致的目标项（避免多格同价但堆叠数不同误撞）
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].remaining_sell > 0 &&
            !targets[i].mixed_price &&
            targets[i].slot_index < 0 &&
            targets[i].canonical_name == canonical_name &&
            targets[i].unit_price == slot_price &&
            GlenDishVision::verify_portion_price_order(portion_prices, targets[i].expected_unit_prices)) {
            return static_cast<int>(i);
        }
    }
    // 3. 容忍槽位因手动变动/翻页轻微偏移：仅在逐份价格精确一致时复用其他槽位目标
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].remaining_sell > 0 &&
            !targets[i].mixed_price &&
            targets[i].canonical_name == canonical_name &&
            targets[i].unit_price == slot_price &&
            !targets[i].expected_unit_prices.empty() &&
            GlenDishVision::verify_portion_price_order(portion_prices, targets[i].expected_unit_prices)) {
            return static_cast<int>(i);
        }
    }
    // 4. 兜底匹配无槽位绑定的同菜名 + 同单价项（交由后续逐份顺序校验捕获真实失配）
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].remaining_sell > 0 &&
            !targets[i].mixed_price &&
            targets[i].slot_index < 0 &&
            targets[i].canonical_name == canonical_name &&
            targets[i].unit_price == slot_price) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int find_matching_explicit_mixed_target_index(const std::vector<PreselectTargetState>& targets,
                                              std::string_view canonical_name,
                                              int slot_index,
                                              const std::vector<int>& portion_prices) {
    if (slot_index >= 0) {
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (targets[i].remaining_sell > 0 &&
                targets[i].mixed_price &&
                targets[i].slot_index == slot_index &&
                targets[i].canonical_name == canonical_name) {
                return static_cast<int>(i);
            }
        }
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].remaining_sell > 0 &&
            targets[i].mixed_price &&
            targets[i].canonical_name == canonical_name &&
            !targets[i].expected_unit_prices.empty() &&
            GlenDishVision::verify_portion_price_order(portion_prices, targets[i].expected_unit_prices)) {
            return static_cast<int>(i);
        }
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].remaining_sell > 0 &&
            targets[i].mixed_price &&
            targets[i].slot_index < 0 &&
            targets[i].canonical_name == canonical_name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool has_remaining_targets(const std::vector<PreselectTargetState>& targets) noexcept {
    for (const auto& t : targets) {
        if (t.remaining_sell > 0) return true;
    }
    return false;
}

} // namespace

// ============================================================================
// GlenDishMode & GlenSellDishesConfig
// ============================================================================

std::optional<GlenDishMode> parse_glen_dish_mode(std::string_view raw) noexcept {
    const std::string lower = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (lower.empty() || lower == "scan") return GlenDishMode::Scan;
    if (lower == "preselect" || lower == "select") return GlenDishMode::Preselect;
    return std::nullopt;
}

const char* glen_dish_mode_to_id(GlenDishMode mode) noexcept {
    switch (mode) {
    case GlenDishMode::Scan: return "scan";
    case GlenDishMode::Preselect: return "preselect";
    }
    return "scan";
}

GlenSellDishesConfig GlenSellDishesConfig::from_json(std::string_view json_text) {
    GlenSellDishesConfig cfg{};
    if (common::trim_ascii_view(json_text).empty()) {
        return cfg;
    }
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "invalid_json";
        return cfg;
    }
    const JsonValue& root = parsed.value;

    // 绝对硬锁：禁止开启 auto_confirm_sell
    if (const JsonValue* ac = root.find("auto_confirm_sell"); ac && ac->is_bool() && ac->as_bool(false)) {
        cfg.valid = false;
        cfg.auto_confirm_sell = false;
        cfg.invalid_reason = "auto_confirm_sell_forbidden";
        return cfg;
    }
    cfg.auto_confirm_sell = false;

    if (const JsonValue* mv = root.find("mode"); mv && mv->is_string()) {
        const auto m = parse_glen_dish_mode(mv->as_string());
        if (!m.has_value()) {
            cfg.valid = false;
            cfg.invalid_reason = "invalid_mode";
            return cfg;
        }
        cfg.mode = *m;
    }

    if (const JsonValue* pb = root.find("protect_buff"); pb && pb->is_bool()) {
        cfg.protect_buff = pb->as_bool(true);
    }
    if (const JsonValue* pm = root.find("protect_miracle"); pm && pm->is_bool()) {
        cfg.protect_miracle = pm->as_bool(true);
    }
    if (const JsonValue* sid = root.find("scan_id"); sid && sid->is_string()) {
        cfg.scan_id = common::trim_ascii(sid->as_string());
    }
    if (const JsonValue* mp = root.find("max_scroll_pages"); mp && mp->is_number()) {
        cfg.max_scroll_pages = std::clamp(mp->as_int(8), 1, 20);
    }
    if (const JsonValue* mr = root.find("max_slot_retries"); mr && mr->is_number()) {
        cfg.max_slot_retries = std::clamp(mr->as_int(2), 0, 5);
    }
    if (const JsonValue* ft = root.find("fresh_frame_timeout_s"); ft && ft->is_number()) {
        cfg.fresh_frame_timeout_s = std::clamp(ft->as_double(1.2), 0.1, 10.0);
    }
    if (const JsonValue* fp = root.find("fresh_frame_poll_s"); fp && fp->is_number()) {
        cfg.fresh_frame_poll_s = std::clamp(fp->as_double(0.04), 0.005, 1.0);
    }
    if (const JsonValue* cs = root.find("click_sleep_s"); cs && cs->is_number()) {
        cfg.click_sleep_s = std::clamp(cs->as_double(0.28), 0.0, 3.0);
    }
    if (const JsonValue* as = root.find("adj_sleep_s"); as && as->is_number()) {
        cfg.adj_sleep_s = std::clamp(as->as_double(0.14), 0.0, 3.0);
    }
    if (const JsonValue* ds = root.find("deselect_sleep_s"); ds && ds->is_number()) {
        cfg.deselect_sleep_s = std::clamp(ds->as_double(0.22), 0.0, 3.0);
    }

    // 解析预选计划：支持 plan_json（JSON 字符串）、plan（对象/数组）或顶层 items 数组
    if (const JsonValue* pj = root.find("plan_json"); pj != nullptr) {
        if (!pj->is_string()) {
            cfg.valid = false;
            cfg.invalid_reason = "invalid_plan_json";
            return cfg;
        }
        cfg.plan_json = pj->as_string();
        if (!common::trim_ascii_view(cfg.plan_json).empty()) {
            auto sub = parse_json(cfg.plan_json);
            if (!sub.ok()) {
                cfg.valid = false;
                cfg.invalid_reason = "invalid_plan_json";
                return cfg;
            }
            if (!parse_plan_container(sub.value, cfg)) {
                return cfg;
            }
        }
    } else if (const JsonValue* plan_v = root.find("plan"); plan_v != nullptr) {
        if (!parse_plan_container(*plan_v, cfg)) {
            return cfg;
        }
    } else if (root.contains("items")) {
        if (!parse_plan_container(root, cfg)) {
            return cfg;
        }
    }

    return cfg;
}

// ============================================================================
// DishCatalog
// ============================================================================

std::string DishCatalog::normalize_dish_key(std::string_view raw) {
    const std::string simp = normalize_zh_recipe_name(raw);
    std::string out;
    out.reserve(simp.size());
    for (unsigned char ch : simp) {
        if (common::is_ascii_space(ch)) continue;
        if (ch == ':' || ch == ',' || ch == '.' || ch == '-' || ch == '_' ||
            ch == '(' || ch == ')' || ch == '[' || ch == ']') {
            continue;
        }
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

bool DishCatalog::looks_like_miracle_name(std::string_view raw) {
    const std::string lower = common::to_lower_ascii(to_simplified(raw));
    return lower.find("奇迹盛宴") != std::string::npos ||
           lower.find("奇迹的盛宴") != std::string::npos ||
           lower.find("miracle feast") != std::string::npos ||
           lower.find("miracle") != std::string::npos;
}

bool DishCatalog::looks_like_rejected_item_text(std::string_view raw) {
    const std::string lower = common::to_lower_ascii(to_simplified(raw));
    static constexpr std::string_view kRejectNeedles[] = {
        "不可出售", "无法出售", "不能出售", "禁止出售",
        "任务物品", "关键道具", "工具", "家具", "图纸", "服饰",
        "鱼饵", "种子", "肥料", "矿石", "原木", "木材", "杂草",
        "cannot be sold", "unsellable", "quest item", "furniture", "blueprint",
        "bait", "seed", "fertilizer", "ore", "wood", "log",
    };
    for (const auto needle : kRejectNeedles) {
        if (lower.find(needle) != std::string::npos) return true;
    }
    return false;
}

void DishCatalog::add_dish_alias(std::string_view alias, std::size_t index) {
    const std::string key = normalize_dish_key(alias);
    if (!key.empty()) {
        dish_by_norm_key_.try_emplace(key, index);
        // 若同名材料曾误入材料表，料理目录具有更高权威性
        known_materials_.erase(key);
    }
}

void DishCatalog::register_dish_entry(DishCatalogEntry entry, const std::vector<std::string>& aliases) {
    if (entry.name.empty()) return;
    if (entry.id.empty()) entry.id = entry.name;
    if (!entry.is_miracle && (common::ieq_ascii(entry.category, "miracle") || looks_like_miracle_name(entry.name))) {
        entry.is_miracle = true;
    }
    const std::size_t idx = dishes_.size();
    dishes_.push_back(std::move(entry));
    add_dish_alias(dishes_[idx].name, idx);
    add_dish_alias(dishes_[idx].id, idx);
    for (const auto& a : aliases) {
        add_dish_alias(a, idx);
    }
}

void DishCatalog::register_material_name(std::string_view raw_name) {
    const std::string key = normalize_dish_key(raw_name);
    if (key.empty()) return;
    if (dish_by_norm_key_.find(key) != dish_by_norm_key_.end()) return;
    known_materials_.insert(key);
}

void DishCatalog::register_material_names(const HarvestCatalog& harvest_catalog) {
    for (const auto& sp : harvest_catalog.all()) {
        register_material_name(sp.name);
        register_material_name(sp.name_tw);
        register_material_name(sp.name_en);
        for (const auto& alias : sp.aliases) {
            register_material_name(alias);
        }
    }
}

Result<bool> DishCatalog::load_recipes_json(std::string_view recipes_json) {
    auto parsed = parse_json(recipes_json);
    if (!parsed.ok() || !parsed.value.is_array()) {
        return Result<bool>::failure("invalid_cuisine_recipes_json");
    }
    for (const auto& item : parsed.value.as_array()) {
        if (!item.is_object()) continue;
        const JsonValue* name_v = item.find("name");
        const JsonValue* id_v = item.find("id");
        std::string name = (name_v && name_v->is_string()) ? common::trim_ascii(name_v->as_string()) : "";
        std::string id = (id_v && id_v->is_string()) ? common::trim_ascii(id_v->as_string()) : name;
        if (name.empty()) name = id;
        if (name.empty()) continue;

        DishCatalogEntry entry{};
        entry.id = std::move(id);
        entry.name = std::move(name);
        if (const JsonValue* cat_v = item.find("category"); cat_v && cat_v->is_string()) {
            entry.category = common::trim_ascii(cat_v->as_string());
        }
        if (const JsonValue* st_v = item.find("stamina"); st_v && st_v->is_number()) {
            entry.stamina = std::max(0, st_v->as_int(0));
        }
        const JsonValue* bf_v = item.find("buffFamily");
        const JsonValue* bl_v = item.find("buffLabel");
        const bool has_buff_family = bf_v && bf_v->is_string() &&
                                     !common::trim_ascii_view(bf_v->as_string()).empty() &&
                                     !common::ieq_ascii(common::trim_ascii_view(bf_v->as_string()), "none");
        const bool has_buff_label = bl_v && bl_v->is_string() &&
                                    !common::trim_ascii_view(bl_v->as_string()).empty();
        entry.is_buff = has_buff_family || has_buff_label;
        entry.is_miracle = common::ieq_ascii(entry.category, "miracle") || looks_like_miracle_name(entry.name);
        register_dish_entry(std::move(entry));
    }
    return Result<bool>::success(!dishes_.empty());
}

Result<bool> DishCatalog::load_details_json(std::string_view cooking_details_json) {
    auto parsed = parse_json(cooking_details_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<bool>::failure("invalid_cooking_details_json");
    }
    // 1. 补充英文名/繁中名到料理别名索引
    if (const JsonValue* recipes = parsed.value.find("recipes"); recipes && recipes->is_object()) {
        for (const auto& [zh_name, detail_v] : recipes->as_object()) {
            if (!detail_v.is_object()) continue;
            const std::string key = normalize_dish_key(zh_name);
            const auto it = dish_by_norm_key_.find(key);
            if (it == dish_by_norm_key_.end()) continue;
            const std::size_t idx = it->second;
            if (const JsonValue* en = detail_v.find("enName"); en && en->is_string()) {
                add_dish_alias(en->as_string(), idx);
            }
            if (const JsonValue* tw = detail_v.find("twName"); tw && tw->is_string()) {
                add_dish_alias(tw->as_string(), idx);
            }
        }
    }
    // 2. 补充全部食材/鱼类/作物中英文名到已知非料理材料表（含英文材料名防误判未知）
    if (const JsonValue* items = parsed.value.find("items"); items && items->is_object()) {
        for (const auto& [item_id, item_v] : items->as_object()) {
            (void)item_id;
            if (!item_v.is_object()) continue;
            if (const JsonValue* nm = item_v.find("name"); nm && nm->is_string()) {
                register_material_name(nm->as_string());
            }
            if (const JsonValue* en = item_v.find("enName"); en && en->is_string()) {
                register_material_name(en->as_string());
            }
        }
    }
    return Result<bool>::success(true);
}

Result<bool> DishCatalog::load_default(const ResourceResolver& resolver) {
    bool loaded_any = false;
    if (const auto recipes_path = resolver.resolve_data("cuisine_recipes.json"); recipes_path.has_value()) {
        if (const auto text = read_text_file(*recipes_path); text.has_value()) {
            auto r = load_recipes_json(*text);
            if (r.ok() && r.value) loaded_any = true;
        }
    }
    if (const auto details_path = resolver.resolve_data("cooking_details.json"); details_path.has_value()) {
        if (const auto text = read_text_file(*details_path); text.has_value()) {
            (void)load_details_json(*text);
        }
    }
    HarvestCatalog harvest;
    if (harvest.load_default(resolver).ok() && !harvest.empty()) {
        register_material_names(harvest);
    }
    if (!loaded_any) {
        return Result<bool>::failure("dish_catalog_unavailable");
    }
    return Result<bool>::success(true);
}

const DishCatalogEntry* DishCatalog::find_dish(std::string_view raw_name) const {
    const std::string key = normalize_dish_key(raw_name);
    if (key.empty()) return nullptr;
    const auto it = dish_by_norm_key_.find(key);
    if (it != dish_by_norm_key_.end()) {
        return &dishes_[it->second];
    }
    return nullptr;
}

DishNameClass DishCatalog::classify(std::string_view raw_name, const DishCatalogEntry** out_entry) const {
    if (out_entry != nullptr) *out_entry = nullptr;
    const std::string trimmed = common::trim_ascii(raw_name);
    if (trimmed.empty()) return DishNameClass::Unknown;

    if (const DishCatalogEntry* dish = find_dish(trimmed); dish != nullptr) {
        if (out_entry != nullptr) *out_entry = dish;
        return DishNameClass::KnownDish;
    }

    const std::string key = normalize_dish_key(trimmed);
    if (!key.empty() && known_materials_.find(key) != known_materials_.end()) {
        return DishNameClass::KnownMaterial;
    }
    if (looks_like_rejected_item_text(trimmed)) {
        return DishNameClass::RejectedItem;
    }
    return DishNameClass::Unknown;
}

// ============================================================================
// GlenDishFrameStream（输入时间戳防旧帧）
// ============================================================================

void GlenDishFrameStream::seed_from_stamp(const FrameStamp& stamp) noexcept {
    if (!stamp.is_known()) return;
    record_accepted(stamp);
}

void GlenDishFrameStream::mark_input_submitted(const IClock* clock) noexcept {
    const std::int64_t clock_ns =
        (clock != nullptr)
            ? static_cast<std::int64_t>(std::llround(clock->now_s() * 1e9))
            : -1;
    // 取时钟纳秒与上一帧时间戳+1 的较大值，确保输入提交后必须等到严格更新的帧
    std::int64_t threshold = clock_ns;
    if (last_frame_ns_ >= 0) {
        threshold = std::max(threshold, last_frame_ns_ + 1);
    }
    if (threshold >= 0) {
        last_input_ns_ = threshold;
    }
}

bool GlenDishFrameStream::accept_stamp(const FrameStamp& stamp, bool require_after_input) const noexcept {
    if (!stamp.is_known()) return true;
    if (stamp.blank_seeded) return false;
    if (min_generation_ >= 0 && stamp.generation >= 0 && stamp.generation < min_generation_) {
        return false;
    }
    if (require_after_input) {
        if (last_input_ns_ >= 0 && stamp.monotonic_ns < last_input_ns_) {
            return false;
        }
        if (last_frame_seq_ >= 0 && stamp.frame_seq >= 0 && stamp.frame_seq <= last_frame_seq_) {
            return false;
        }
    }
    return true;
}

void GlenDishFrameStream::record_accepted(const FrameStamp& stamp) noexcept {
    if (!stamp.is_known()) return;
    if (stamp.generation >= 0) {
        min_generation_ = std::max(min_generation_, stamp.generation);
    }
    if (stamp.monotonic_ns >= 0) {
        last_frame_ns_ = std::max(last_frame_ns_, stamp.monotonic_ns);
    }
    if (stamp.frame_seq >= 0) {
        last_frame_seq_ = std::max(last_frame_seq_, stamp.frame_seq);
    }
}

Result<StampedFrame> GlenDishFrameStream::capture_initial(TaskContext& ctx,
                                                          double timeout_s,
                                                          double poll_s) {
    if (!ctx.frames || !ctx.clock) {
        return Result<StampedFrame>::failure("missing_frame_source");
    }
    const double start_s = ctx.clock->now_s();
    const double deadline_s = start_s + std::max(0.05, timeout_s);
    const double step_s = std::clamp(poll_s, 0.005, 0.5);

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture_stamped();
        if (!cap.ok()) return cap;
        if (!cap.value.stamp.is_known()) {
            return cap;
        }
        if (accept_stamp(cap.value.stamp, /*require_after_input=*/false)) {
            record_accepted(cap.value.stamp);
            return cap;
        }
        ++stale_rejected_;
        if (ctx.clock->now_s() >= deadline_s) {
            return Result<StampedFrame>::failure("stale_frame_timeout");
        }
        ctx.clock->sleep_s(step_s);
    }
    return Result<StampedFrame>::failure("manual_stop");
}

Result<StampedFrame> GlenDishFrameStream::capture_after_input(TaskContext& ctx,
                                                              double legacy_settle_s,
                                                              double timeout_s,
                                                              double poll_s) {
    if (!ctx.frames || !ctx.clock) {
        return Result<StampedFrame>::failure("missing_frame_source");
    }

    // 先做一次即时采样判断帧源是否支持版本化 FrameStamp
    auto first = ctx.frames->capture_stamped();
    if (!first.ok()) return first;
    if (!first.value.stamp.is_known()) {
        // 旧端/无时间戳源向后兼容：按 settle 等待后再捕一帧作为响应画面
        if (legacy_settle_s > 0.0 && !ctx.should_stop()) {
            ctx.clock->sleep_s(legacy_settle_s);
        }
        if (ctx.should_stop()) {
            return Result<StampedFrame>::failure("manual_stop");
        }
        return ctx.frames->capture_stamped();
    }

    if (accept_stamp(first.value.stamp, /*require_after_input=*/true)) {
        record_accepted(first.value.stamp);
        return first;
    }
    ++stale_rejected_;

    const double deadline_s = ctx.clock->now_s() + std::max(0.05, timeout_s);
    const double step_s = std::clamp(poll_s, 0.005, 0.5);
    while (!ctx.should_stop()) {
        if (ctx.clock->now_s() >= deadline_s) {
            return Result<StampedFrame>::failure("stale_frame_timeout");
        }
        ctx.clock->sleep_s(step_s);
        if (ctx.should_stop()) {
            return Result<StampedFrame>::failure("manual_stop");
        }
        auto cap = ctx.frames->capture_stamped();
        if (!cap.ok()) return cap;
        if (!cap.value.stamp.is_known()) {
            return cap;
        }
        if (accept_stamp(cap.value.stamp, /*require_after_input=*/true)) {
            record_accepted(cap.value.stamp);
            return cap;
        }
        ++stale_rejected_;
    }
    return Result<StampedFrame>::failure("manual_stop");
}

// ============================================================================
// GlenDishVision
// ============================================================================

Rect GlenDishVision::bubble_price_roi(const CoordMapper& mapper, const GlenSellProfile*) {
    return detail::map_720(mapper, 540.0, 240.0, 310.0, 90.0);
}

Rect GlenDishVision::bubble_stamina_roi(const CoordMapper& mapper, const GlenSellProfile*) {
    return detail::map_720(mapper, 540.0, 195.0, 310.0, 65.0);
}

Rect GlenDishVision::per_portion_list_roi(const CoordMapper& mapper, const GlenSellProfile*) {
    return detail::map_720(mapper, 280.0, 140.0, 600.0, 440.0);
}

bool GlenDishVision::safe_click(TaskContext& ctx,
                                Point pt,
                                GlenDishFrameStream* stream,
                                const GlenSellProfile* profile) {
    // 严格复用 GlenSellVision 硬禁区校验，绝不点击「出售」按钮
    if (!GlenSellVision::safe_glen_click(ctx, pt, profile)) {
        return false;
    }
    if (stream != nullptr) {
        stream->mark_input_submitted(ctx.clock);
    }
    return true;
}

bool GlenDishVision::safe_swipe(TaskContext& ctx,
                                Point from,
                                Point to,
                                int duration_ms,
                                GlenDishFrameStream* stream,
                                const GlenSellProfile* profile) {
    if (!GlenSellVision::safe_glen_swipe(ctx, from, to, duration_ms, profile)) {
        return false;
    }
    if (stream != nullptr) {
        stream->mark_input_submitted(ctx.clock);
    }
    return true;
}

std::optional<int> GlenDishVision::parse_unit_price_hits(const std::vector<OcrHit>& hits) {
    std::optional<int> best_price;
    double best_score = -1.0;
    for (const auto& h : hits) {
        const std::string t = common::trim_ascii(h.text);
        if (t.empty() || contains_price_exclusion_keyword(t)) continue;
        const auto val = extract_first_positive_int(t, kMaxReasonableDishPrice);
        if (!val.has_value()) continue;
        if (!best_price.has_value() || h.score > best_score) {
            best_score = h.score;
            best_price = *val;
        }
    }
    return best_price;
}

std::optional<int> GlenDishVision::parse_stamina_hits(const std::vector<OcrHit>& hits) {
    // 优先匹配显式带体力/力气关键词的行
    for (const auto& h : hits) {
        const std::string t = common::trim_ascii(h.text);
        if (t.empty() || !contains_stamina_keyword(t)) continue;
        if (auto val = extract_first_positive_int(t, kMaxReasonableDishStamina); val.has_value()) {
            return val;
        }
    }
    // 次优匹配形如 "+30" 的显式恢复值
    for (const auto& h : hits) {
        const std::string t = common::trim_ascii(h.text);
        if (t.size() >= 2 && t[0] == '+') {
            if (auto val = extract_first_positive_int(t, kMaxReasonableDishStamina); val.has_value()) {
                return val;
            }
        }
    }
    return std::nullopt;
}

std::vector<int> GlenDishVision::parse_portion_prices_hits(const std::vector<OcrHit>& hits) {
    // 按行（y 坐标分桶 16px）再按列（x 坐标）稳定排序，确保逐份价格顺序与画面一致
    std::vector<const OcrHit*> ordered;
    ordered.reserve(hits.size());
    for (const auto& h : hits) {
        if (!common::trim_ascii_view(h.text).empty()) {
            ordered.push_back(&h);
        }
    }
    std::sort(ordered.begin(), ordered.end(), [](const OcrHit* a, const OcrHit* b) {
        const int row_a = a->box.y / 16;
        const int row_b = b->box.y / 16;
        if (row_a != row_b) return row_a < row_b;
        return a->box.x < b->box.x;
    });

    std::vector<int> prices;
    prices.reserve(ordered.size());
    for (const OcrHit* h : ordered) {
        if (contains_price_exclusion_keyword(h->text)) continue;
        if (auto val = extract_first_positive_int(h->text, kMaxReasonableDishPrice); val.has_value()) {
            prices.push_back(*val);
        }
    }
    return prices;
}

bool GlenDishVision::detect_buff_hits(const std::vector<OcrHit>& hits) {
    static constexpr std::string_view kBuffNeedles[] = {
        "增益", "大力", "快速", "移速", "幸运", "效率", "暴击", "垂钓", "伐木", "挖矿",
        "翻土", "播洒", "加速", "持续", "一阶", "二阶", "三阶",
        "buff", "boost", "bonus", "speed", "luck",
    };
    for (const auto& h : hits) {
        const std::string lower = common::to_lower_ascii(to_simplified(h.text));
        for (const auto needle : kBuffNeedles) {
            if (lower.find(needle) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

bool GlenDishVision::detect_miracle_detail(std::string_view name, const std::vector<OcrHit>& hits) {
    if (DishCatalog::looks_like_miracle_name(name)) return true;
    for (const auto& h : hits) {
        if (DishCatalog::looks_like_miracle_name(h.text)) return true;
    }
    return false;
}

bool GlenDishVision::verify_portion_price_order(const std::vector<int>& observed,
                                                const std::vector<int>& expected) noexcept {
    if (expected.empty()) return true;
    if (observed.size() != expected.size()) return false;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (observed[i] != expected[i]) return false;
    }
    return true;
}

std::vector<ScannedDishEntry> GlenDishVision::split_slot_by_unit_price(
    std::string_view canonical_name,
    int stamina,
    bool is_buff,
    bool is_miracle,
    int slot_index,
    const std::vector<int>& portion_prices) {
    std::vector<ScannedDishEntry> out;
    if (canonical_name.empty() || portion_prices.empty()) return out;

    // 按首次出现顺序汇总各单价档的份数，同时保留完整原格逐份顺序以便规划器与预选安全前缀核验
    std::vector<int> valid_prices;
    valid_prices.reserve(portion_prices.size());
    std::vector<int> price_order;
    std::map<int, int> counts_by_price;
    for (int p : portion_prices) {
        if (p <= 0) continue;
        valid_prices.push_back(p);
        if (counts_by_price.find(p) == counts_by_price.end()) {
            price_order.push_back(p);
        }
        ++counts_by_price[p];
    }

    const bool is_mixed = (price_order.size() > 1u);
    out.reserve(price_order.size());
    for (int price : price_order) {
        const int cnt = counts_by_price[price];
        ScannedDishEntry entry{};
        entry.name = std::string(canonical_name);
        entry.unit_price = price;
        entry.stamina = std::max(0, stamina);
        entry.count = cnt;
        entry.is_buff = is_buff;
        entry.is_miracle = is_miracle;
        entry.slot_index = slot_index;
        entry.mixed_price = is_mixed;
        entry.slot_unit_prices = valid_prices;
        // 单档单价时完整保存有序逐份价格；多档单价时 unit_prices 为本档同价数组，slot_unit_prices 保留整格真序
        if (!is_mixed) {
            entry.unit_prices = valid_prices;
        } else {
            entry.unit_prices.assign(static_cast<std::size_t>(cnt), price);
        }
        out.push_back(std::move(entry));
    }
    return out;
}

// ============================================================================
// Metric JSON 构建
// ============================================================================

JsonValue build_glen_dish_scan_metric_json(const GlenSellDishesResult& result) {
    JsonValue obj = JsonValue::object();
    obj.set("task", "PetitGlenSellDishes");
    obj.set("phase", "glen_dish_scan_result");
    obj.set("schema_version", 1);
    obj.set("scan_id", result.scan_id);
    obj.set("skipped_count", result.skipped_non_dish);
    obj.set("truncated", result.truncated);

    JsonValue arr = JsonValue::array();
    for (const auto& d : result.scanned_dishes) {
        JsonValue item = JsonValue::object();
        item.set("name", d.name);
        item.set("unit_price", d.unit_price);
        item.set("stamina", d.stamina);
        item.set("count", d.count);
        item.set("is_buff", d.is_buff);
        item.set("is_miracle", d.is_miracle);
        item.set("slot_index", d.slot_index);
        item.set("mixed_price", d.mixed_price);
        if (!d.unit_prices.empty()) {
            JsonValue prices = JsonValue::array();
            for (int p : d.unit_prices) {
                prices.push_back(p);
            }
            item.set("unit_prices", std::move(prices));
        }
        if (!d.slot_unit_prices.empty()) {
            JsonValue slot_prices = JsonValue::array();
            for (int p : d.slot_unit_prices) {
                slot_prices.push_back(p);
            }
            item.set("slot_unit_prices", std::move(slot_prices));
        }
        arr.push_back(std::move(item));
    }
    obj.set("dishes", std::move(arr));
    return obj;
}

JsonValue build_glen_dish_preselect_metric_json(const GlenSellDishesResult& result) {
    JsonValue obj = JsonValue::object();
    obj.set("task", "PetitGlenSellDishes");
    obj.set("phase", "glen_dish_preselect_result");
    obj.set("scan_id", result.scan_id);
    obj.set("selected_slots", result.selected_slots);
    obj.set("selected_portions", result.selected_portions);
    obj.set("estimated_coins", result.estimated_coins);
    obj.set("skipped_protected", result.skipped_protected);
    obj.set("skipped_mismatch", result.skipped_mismatch);
    obj.set("skipped_mixed_price_manual", result.skipped_mixed_price_manual);
    obj.set("sold_clicked", false);
    return obj;
}

// ============================================================================
// run_glen_sell_dishes
// ============================================================================

GlenSellDishesResult run_glen_sell_dishes(TaskContext& ctx,
                                          const GlenSellDishesConfig& cfg,
                                          const DishCatalog* injected_catalog) {
    GlenSellDishesResult res{};
    res.mode = cfg.mode;
    res.sold_clicked = false;
    res.scan_id = cfg.scan_id.empty() ? make_default_scan_id(ctx.clock) : cfg.scan_id;

    // 1. 安全硬锁与配置校验
    if (cfg.auto_confirm_sell) {
        res.ok = false;
        res.stop_reason = "auto_confirm_sell_forbidden";
        res.message = "格连料理处置安全拦截：禁止开启 auto_confirm_sell";
        return res;
    }
    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = cfg.invalid_reason.empty() ? "invalid_config" : cfg.invalid_reason;
        res.message = "格连料理处置配置非法：" + res.stop_reason;
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_dependencies";
        res.message = "格连料理处置缺少必要运行依赖";
        return res;
    }
    if (ctx.ocr == nullptr) {
        res.ok = false;
        res.stop_reason = "ocr_unavailable";
        res.message = "格连料理处置依赖 OCR 引擎，当前未初始化";
        return res;
    }

    // Preselect 模式下空计划直接零点击结束
    std::vector<PreselectTargetState> preselect_targets;
    if (cfg.mode == GlenDishMode::Preselect) {
        for (const auto& item : cfg.plan_items) {
            if (item.sell_count <= 0 || item.unit_price <= 0 || item.name.empty()) continue;
            PreselectTargetState st{};
            st.canonical_name = DishCatalog::normalize_dish_key(item.name);
            st.display_name = item.name;
            st.unit_price = item.unit_price;
            st.remaining_sell = item.sell_count;
            st.slot_index = item.slot_index;
            st.expected_unit_prices = item.expected_unit_prices;
            st.mixed_price = item.mixed_price;
            preselect_targets.push_back(std::move(st));
        }
        if (preselect_targets.empty()) {
            res.ok = true;
            res.stop_reason = "empty_plan";
            res.message = "料理预选计划为空，已零点击安全结束";
            detail::emit_metric_json(ctx, build_glen_dish_preselect_metric_json(res));
            return res;
        }
    }

    // 2. 加载料理与非料理目录
    DishCatalog owned_catalog;
    const DishCatalog* catalog = injected_catalog;
    if (catalog == nullptr) {
        if (ctx.resolver != nullptr) {
            (void)owned_catalog.load_default(*ctx.resolver);
        }
        catalog = &owned_catalog;
    }
    if (catalog->empty()) {
        res.ok = false;
        res.stop_reason = "dish_catalog_unavailable";
        res.message = "未加载料理菜谱目录（cuisine_recipes.json），已安全中止";
        return res;
    }

    const GlenSellProfile profile = GlenSellProfile::load(ctx.resolver);
    GlenDishFrameStream frame_stream;

    auto cap0 = frame_stream.capture_initial(ctx, cfg.fresh_frame_timeout_s, cfg.fresh_frame_poll_s);
    if (!cap0.ok()) {
        res.ok = false;
        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
        res.stop_reason = (cap0.error == "stale_frame_timeout") ? "stale_frame_timeout" : "capture_failed";
        res.message = "格连料理处置首帧截屏失败：" + cap0.error;
        return res;
    }
    Image cur_frame = std::move(cap0.value.image);

    NetworkReconnectGuard net_guard;
    auto check_net = [&](const ImageView& frame) -> bool {
        const auto nr = net_guard.check_throttled(ctx, frame, nullptr, 2.0, true, 8.0);
        if (nr.outcome == NetworkRecoveryOutcome::Fatal) {
            res.ok = false;
            res.stop_reason = nr.error_code.empty() ? "network_fatal" : nr.error_code;
            res.message = nr.message.empty() ? "检测到网络或弹窗异常，已安全中止" : nr.message;
            return false;
        }
        if (nr.outcome == NetworkRecoveryOutcome::Stopped) {
            res.ok = false;
            res.stop_reason = "manual_stop";
            res.message = "任务已中止";
            return false;
        }
        if (nr.recovered()) {
            res.ok = false;
            res.stop_reason = "network_reconnected_left_glen";
            res.message = "断线重连后已离开格连出售页，安全中止";
            return false;
        }
        return true;
    };

    auto is_on_overworld = [&](const ImageView& frame) -> bool {
        const Rect hud_roi = GlenSellVision::overworld_hud_roi(*ctx.mapper, &profile)
                                 .clamped(frame.width(), frame.height());
        const auto hud_hits = detail::ocr_roi(ctx, frame, hud_roi);
        for (const auto& h : hud_hits) {
            if (is_shop_overworld_hud_text(h.text)) return true;
        }
        return false;
    };

    if (!check_net(cur_frame.view())) {
        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
        return res;
    }
    if (is_on_overworld(cur_frame.view())) {
        res.ok = false;
        res.stop_reason = "not_on_glen_sell_screen";
        res.message = "检测到当前处于大世界界面而非格连出售页，已零点击安全中止";
        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
        return res;
    }

    auto read_slider_qty_pair = [&](const ImageView& frame_view) -> std::optional<GlenSliderQty> {
        const Rect qty_roi = GlenSellVision::slider_qty_roi(*ctx.mapper, &profile);
        const auto fast_hits = detail::ocr_roi(ctx, frame_view, qty_roi, OcrOptions{.only_rec = true});
        if (auto pair = GlenSellVision::parse_slider_qty_pair(fast_hits, *ctx.mapper, &profile); pair.has_value()) {
            return pair;
        }
        const auto fallback_hits = detail::ocr_roi(ctx, frame_view, qty_roi);
        return GlenSellVision::parse_slider_qty_pair(fallback_hits, *ctx.mapper, &profile);
    };

    // 安全反选并校验勾选徽章已消失（绝不点击出售禁区）
    auto deselect_tile_safely = [&](const Rect& tile) -> bool {
        const Point deselect_pt{tile.x + tile.w * 84 / 100, tile.y + tile.h * 16 / 100};
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                return true;
            }
            if (!GlenDishVision::safe_click(ctx, deselect_pt, &frame_stream, &profile)) {
                return false;
            }
            auto cap_d = frame_stream.capture_after_input(
                ctx, cfg.deselect_sleep_s, cfg.fresh_frame_timeout_s, cfg.fresh_frame_poll_s);
            if (!cap_d.ok()) {
                res.stop_reason = (cap_d.error == "stale_frame_timeout") ? "stale_frame_timeout" : "capture_failed";
                res.message = "反选后取新帧失败：" + cap_d.error;
                return false;
            }
            cur_frame = std::move(cap_d.value.image);
            if (!GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                return true;
            }
        }
        return !GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper);
    };

    detail::emit_info(ctx, std::string("格连料理处置启动：模式=") + glen_dish_mode_to_id(cfg.mode) +
                               "，保护增益=" + (cfg.protect_buff ? "开" : "关") +
                               "，保护奇迹=" + (cfg.protect_miracle ? "开" : "关") +
                               "（严禁自动点击出售）");

    const auto slot_rects = GlenSellVision::compute_grid_slot_rects(*ctx.mapper, &profile);
    int global_slot_index = 0;

    for (int page = 0; page < cfg.max_scroll_pages && !ctx.should_stop(); ++page) {
        PETIT_OP_ROUND(ctx);
        if (!check_net(cur_frame.view())) {
            res.stale_frames_rejected = frame_stream.stale_frames_rejected();
            return res;
        }
        if (is_on_overworld(cur_frame.view())) {
            res.ok = false;
            res.stop_reason = "not_on_glen_sell_screen";
            res.message = "翻页期间检测到离开格连出售页，已安全中止";
            res.stale_frames_rejected = frame_stream.stale_frames_rejected();
            return res;
        }

        const Image prev_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper, &profile);

        for (std::size_t local_idx = 0; local_idx < slot_rects.size(); ++local_idx) {
            if (ctx.should_stop()) break;
            if (cfg.mode == GlenDishMode::Preselect && !has_remaining_targets(preselect_targets)) {
                break;
            }

            const Rect& tile = slot_rects[local_idx];
            if (!GlenSellVision::is_tile_occupied(cur_frame.view(), tile)) {
                continue;
            }
            const int cur_slot_idx = global_slot_index++;
            ++res.slots_inspected;

            // 若格子已预先勾选，先跳过避免污染玩家原有手动选择
            if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                continue;
            }

            // 读取该格详情：空读/未知名称按 max_slot_retries 安全重试，防止死循环与漏读
            DishNameClass name_cls = DishNameClass::Unknown;
            const DishCatalogEntry* dish_entry = nullptr;
            std::string observed_name;
            std::optional<int> unit_price;
            std::optional<int> observed_stamina;
            std::optional<GlenSliderQty> slider_pair;
            std::vector<int> portion_prices;
            bool observed_buff = false;
            bool observed_miracle = false;

            const int max_attempts = cfg.max_slot_retries + 1;
            for (int attempt = 0; attempt < max_attempts && !ctx.should_stop(); ++attempt) {
                if (!GlenDishVision::safe_click(ctx, tile.center(), &frame_stream, &profile)) {
                    res.ok = false;
                    res.stop_reason = "forbidden_sell_zone_blocked";
                    res.message = "触控落点命中出售按钮禁区，已安全中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }

                auto cap_b = frame_stream.capture_after_input(
                    ctx, cfg.click_sleep_s, cfg.fresh_frame_timeout_s, cfg.fresh_frame_poll_s);
                if (!cap_b.ok()) {
                    res.ok = false;
                    res.stop_reason =
                        (cap_b.error == "stale_frame_timeout") ? "stale_frame_timeout" : "capture_failed";
                    res.message = "点击料理格后等待新帧失败：" + cap_b.error;
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                cur_frame = std::move(cap_b.value.image);

                const auto name_hits =
                    detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::bubble_name_roi(*ctx.mapper, &profile));
                const auto price_hits =
                    detail::ocr_roi(ctx, cur_frame.view(), GlenDishVision::bubble_price_roi(*ctx.mapper, &profile));
                const auto stamina_hits =
                    detail::ocr_roi(ctx, cur_frame.view(), GlenDishVision::bubble_stamina_roi(*ctx.mapper, &profile));
                slider_pair = read_slider_qty_pair(cur_frame.view());

                observed_name.clear();
                double best_name_score = -1.0;
                for (const auto& h : name_hits) {
                    const std::string t = common::trim_ascii(h.text);
                    if (t.empty()) continue;
                    if (observed_name.empty() || h.score > best_name_score) {
                        observed_name = t;
                        best_name_score = h.score;
                    }
                }

                name_cls = catalog->classify(observed_name, &dish_entry);
                if (name_cls == DishNameClass::KnownMaterial || name_cls == DishNameClass::RejectedItem) {
                    break;
                }

                if (name_cls == DishNameClass::KnownDish && dish_entry != nullptr) {
                    unit_price = GlenDishVision::parse_unit_price_hits(price_hits);
                    observed_stamina = GlenDishVision::parse_stamina_hits(stamina_hits);
                    observed_buff = dish_entry->is_buff || GlenDishVision::detect_buff_hits(name_hits) ||
                                    GlenDishVision::detect_buff_hits(stamina_hits);
                    observed_miracle = dish_entry->is_miracle ||
                                       GlenDishVision::detect_miracle_detail(dish_entry->name, name_hits);

                    const int stack_count =
                        slider_pair.has_value()
                            ? std::max(1, slider_pair->total.value_or(slider_pair->selected))
                            : 1;

                    // 多份堆叠时顺带检查逐份价格明细区，若读出等长逐份价格则保留逐份顺序
                    portion_prices.clear();
                    if (stack_count > 1) {
                        const auto list_hits = detail::ocr_roi(
                            ctx, cur_frame.view(), GlenDishVision::per_portion_list_roi(*ctx.mapper, &profile));
                        const auto parsed_list = GlenDishVision::parse_portion_prices_hits(list_hits);
                        if (static_cast<int>(parsed_list.size()) == stack_count) {
                            portion_prices = parsed_list;
                            if (!unit_price.has_value()) {
                                unit_price = portion_prices.front();
                            }
                        }
                    }
                    if (unit_price.has_value() && portion_prices.empty()) {
                        portion_prices.assign(static_cast<std::size_t>(stack_count), *unit_price);
                    }
                    if (unit_price.has_value()) {
                        break;
                    }
                }

                // 未知名称或未能读全单价：先安全反选恢复再决定是否重试
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "未知料理格安全反选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
            }

            if (ctx.should_stop()) break;

            // 确认的非料理材料或明确拒收物：安全反选跳过
            if (name_cls == DishNameClass::KnownMaterial || name_cls == DishNameClass::RejectedItem) {
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "非料理材料格反选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                ++res.skipped_non_dish;
                continue;
            }

            // 空读、未知名称或单价读不出且重试耗尽：安全恢复并中止，绝不发布缺项扫描结果
            if (name_cls != DishNameClass::KnownDish || dish_entry == nullptr || !unit_price.has_value()) {
                (void)deselect_tile_safely(tile);
                res.ok = false;
                res.stop_reason = "unreadable_dish_slot";
                res.message = "第 " + std::to_string(cur_slot_idx) +
                              " 格无法确认料理名称或售价（原文=" +
                              (observed_name.empty() ? std::string("<空>") : observed_name) +
                              "），重试耗尽已安全中止（未发布缺项结果）";
                res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                return res;
            }

            const int final_stamina =
                (observed_stamina.has_value() && *observed_stamina > 0) ? *observed_stamina : dish_entry->stamina;

            if (cfg.mode == GlenDishMode::Scan) {
                // 扫描阶段只读取不留勾选：必须先安全反选，确认无残余勾选后再入表
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "扫描完成后取消勾选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                auto split_entries = GlenDishVision::split_slot_by_unit_price(
                    dish_entry->name,
                    final_stamina,
                    observed_buff,
                    observed_miracle,
                    cur_slot_idx,
                    portion_prices);
                for (auto& e : split_entries) {
                    res.scanned_dishes.push_back(std::move(e));
                }

                // 发射轻量扫描进度事件
                JsonValue prog = JsonValue::object();
                prog.set("task", "PetitGlenSellDishes");
                prog.set("phase", "glen_dish_scan_progress");
                prog.set("scan_id", res.scan_id);
                prog.set("page", page + 1);
                prog.set("slots_scanned", res.slots_inspected);
                prog.set("dishes_found", static_cast<int>(res.scanned_dishes.size()));
                prog.set("skipped_count", res.skipped_non_dish);
                detail::emit_metric_json(ctx, prog);
                continue;
            }

            // -------- Preselect 模式 --------
            // 硬保护校验：增益菜 / 奇迹盛宴默认绝不勾选
            if ((cfg.protect_buff && observed_buff) || (cfg.protect_miracle && observed_miracle)) {
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "受保护料理反选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                ++res.skipped_protected;
                continue;
            }

            const std::string norm_dish_key = DishCatalog::normalize_dish_key(dish_entry->name);
            const int available_count =
                slider_pair.has_value()
                    ? std::max(1, slider_pair->total.value_or(slider_pair->selected))
                    : static_cast<int>(portion_prices.size());

            // 调整滑块数量并二次核对（所有点击经 safe_click 拦截出售禁区）；
            // 返回 1=成功到达目标数量，0=滑块不匹配已反选，-1=严重错误需立即中止整个任务
            auto adjust_slider_to_target = [&](int target_qty) -> int {
                std::optional<int> cur_qty =
                    slider_pair.has_value() ? std::optional<int>(slider_pair->selected) : std::optional<int>(1);
                const int max_steps =
                    cur_qty.has_value()
                        ? std::clamp(std::abs(*cur_qty - target_qty) + 4, kMinSliderSteps, kMaxSliderStepsCap)
                        : kMinSliderSteps;

                for (int step = 0; step < max_steps && cur_qty.has_value() && *cur_qty != target_qty && !ctx.should_stop();
                     ++step) {
                    const Point adj_pt = (*cur_qty > target_qty)
                                             ? GlenSellVision::slider_minus_point(*ctx.mapper, &profile)
                                             : GlenSellVision::slider_plus_point(*ctx.mapper, &profile);
                    if (!GlenDishVision::safe_click(ctx, adj_pt, &frame_stream, &profile)) {
                        res.ok = false;
                        res.stop_reason = "forbidden_sell_zone_blocked";
                        res.message = "滑块调整落点命中出售禁区，已安全中止";
                        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                        return -1;
                    }
                    auto cap_q = frame_stream.capture_after_input(
                        ctx, cfg.adj_sleep_s, cfg.fresh_frame_timeout_s, cfg.fresh_frame_poll_s);
                    if (!cap_q.ok()) {
                        res.ok = false;
                        res.stop_reason =
                            (cap_q.error == "stale_frame_timeout") ? "stale_frame_timeout" : "capture_failed";
                        res.message = "滑块调整后等待新帧失败：" + cap_q.error;
                        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                        return -1;
                    }
                    cur_frame = std::move(cap_q.value.image);
                    const auto qpair = read_slider_qty_pair(cur_frame.view());
                    cur_qty = qpair.has_value() ? std::optional<int>(qpair->selected) : std::nullopt;
                }

                if (!cur_qty.has_value() || *cur_qty != target_qty) {
                    (void)deselect_tile_safely(tile);
                    ++res.skipped_mismatch;
                    return 0;
                }
                return 1;
            };

            const bool is_mixed_slot = has_multiple_distinct_prices(portion_prices);
            if (!is_mixed_slot) {
                const int slot_price = !portion_prices.empty() ? portion_prices.front() : *unit_price;
                const int target_idx = find_matching_pure_target_index(
                    preselect_targets, norm_dish_key, slot_price, cur_slot_idx, portion_prices);
                if (target_idx < 0) {
                    if (!deselect_tile_safely(tile)) {
                        res.ok = false;
                        if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                        if (res.message.empty()) res.message = "非计划料理反选失败，已中止";
                        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                        return res;
                    }
                    continue;
                }

                PreselectTargetState& target = preselect_targets[static_cast<std::size_t>(target_idx)];
                // 单价纯格核验：单价一致且逐份价格数组与长度完全一致
                const bool price_mismatch = (target.mixed_price || target.unit_price != slot_price);
                const bool order_mismatch =
                    !target.expected_unit_prices.empty() &&
                    !GlenDishVision::verify_portion_price_order(portion_prices, target.expected_unit_prices);
                if (price_mismatch || order_mismatch) {
                    if (!deselect_tile_safely(tile)) {
                        res.ok = false;
                        if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                        if (res.message.empty()) res.message = "单价顺序不符反选失败，已中止";
                        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                        return res;
                    }
                    ++res.skipped_mismatch;
                    detail::emit_warn(ctx, "第 " + std::to_string(cur_slot_idx) + " 格「" + dish_entry->name +
                                               "」逐份单价或顺序与方案不一致，已取消勾选跳过");
                    continue;
                }

                const int target_qty = std::min(target.remaining_sell, std::max(1, available_count));
                const int adj_rc = adjust_slider_to_target(target_qty);
                if (adj_rc < 0) return res;
                if (adj_rc == 0) continue;

                target.remaining_sell -= target_qty;
                ++res.selected_slots;
                res.selected_portions += target_qty;
                res.estimated_coins +=
                    static_cast<std::int64_t>(target_qty) * static_cast<std::int64_t>(slot_price);
                continue;
            }

            // -------- 同格混价格安全前缀校验 --------
            // 游戏出售页滑块只能按格内原顺序逐份出售、无法跳过前档单独卖后档；
            // 仅当整格 slot_unit_prices 一致且规划目标覆盖安全前缀时预选，否则安全跳过标记 skipped_mixed_price_manual。
            const int mixed_target_idx = find_matching_explicit_mixed_target_index(
                preselect_targets, norm_dish_key, cur_slot_idx, portion_prices);
            if (mixed_target_idx >= 0) {
                PreselectTargetState& target = preselect_targets[static_cast<std::size_t>(mixed_target_idx)];
                if (target.expected_unit_prices.empty()) {
                    if (!deselect_tile_safely(tile)) {
                        res.ok = false;
                        if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                        if (res.message.empty()) res.message = "混价格反选失败，已中止";
                        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                        return res;
                    }
                    ++res.skipped_mixed_price_manual;
                    if (target.slot_index == cur_slot_idx) target.remaining_sell = 0;
                    detail::emit_warn(ctx, "第 " + std::to_string(cur_slot_idx) + " 格「" + dish_entry->name +
                                               "」为混价格且缺少完整 expected_unit_prices，已按 skipped_mixed_price_manual 跳过");
                    continue;
                }
                if (!GlenDishVision::verify_portion_price_order(portion_prices, target.expected_unit_prices)) {
                    if (!deselect_tile_safely(tile)) {
                        res.ok = false;
                        if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                        if (res.message.empty()) res.message = "混价格顺序不符反选失败，已中止";
                        res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                        return res;
                    }
                    ++res.skipped_mismatch;
                    detail::emit_warn(ctx, "第 " + std::to_string(cur_slot_idx) + " 格「" + dish_entry->name +
                                               "」混价格逐份顺序与方案不一致，已取消勾选跳过");
                    continue;
                }

                const int max_safe_qty = std::min(available_count, static_cast<int>(portion_prices.size()));
                const int target_qty = std::min(target.remaining_sell, std::max(1, max_safe_qty));
                const int adj_rc = adjust_slider_to_target(target_qty);
                if (adj_rc < 0) return res;
                if (adj_rc == 0) continue;

                target.remaining_sell -= target_qty;
                ++res.selected_slots;
                res.selected_portions += target_qty;
                for (int i = 0; i < target_qty && i < static_cast<int>(portion_prices.size()); ++i) {
                    res.estimated_coins += static_cast<std::int64_t>(portion_prices[static_cast<std::size_t>(i)]);
                }
                continue;
            }

            // 未显式标记 mixed_price 时，聚合该格适用的全部单价档目标并计算格内安全前缀
            std::vector<std::size_t> slot_pinned;
            for (std::size_t i = 0; i < preselect_targets.size(); ++i) {
                const auto& t = preselect_targets[i];
                if (t.remaining_sell > 0 && !t.mixed_price && t.canonical_name == norm_dish_key &&
                    t.slot_index == cur_slot_idx) {
                    slot_pinned.push_back(i);
                }
            }
            std::vector<std::size_t> candidates = slot_pinned;
            if (candidates.empty()) {
                for (std::size_t i = 0; i < preselect_targets.size(); ++i) {
                    const auto& t = preselect_targets[i];
                    if (t.remaining_sell > 0 && !t.mixed_price && t.canonical_name == norm_dish_key &&
                        t.slot_index < 0 &&
                        std::find(portion_prices.begin(), portion_prices.end(), t.unit_price) != portion_prices.end()) {
                        candidates.push_back(i);
                    }
                }
            }
            if (candidates.empty()) {
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "非计划混价格反选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                continue;
            }

            bool order_mismatch = false;
            bool any_price_present = false;
            for (std::size_t idx : candidates) {
                const auto& t = preselect_targets[idx];
                if (!t.expected_unit_prices.empty() &&
                    !GlenDishVision::verify_portion_price_order(portion_prices, t.expected_unit_prices)) {
                    order_mismatch = true;
                    break;
                }
                if (std::find(portion_prices.begin(), portion_prices.end(), t.unit_price) != portion_prices.end()) {
                    any_price_present = true;
                }
            }
            if (order_mismatch || !any_price_present) {
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "混价格顺序不符反选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                ++res.skipped_mismatch;
                detail::emit_warn(ctx, "第 " + std::to_string(cur_slot_idx) + " 格「" + dish_entry->name +
                                           "」逐份单价或顺序与方案不一致，已取消勾选跳过");
                continue;
            }

            std::vector<int> work_rem(candidates.size(), 0);
            std::vector<int> consumed(candidates.size(), 0);
            for (std::size_t c = 0; c < candidates.size(); ++c) {
                work_rem[c] = preselect_targets[candidates[c]].remaining_sell;
            }
            int safe_prefix_qty = 0;
            for (int p : portion_prices) {
                bool matched_portion = false;
                for (std::size_t c = 0; c < candidates.size(); ++c) {
                    if (work_rem[c] > 0 && preselect_targets[candidates[c]].unit_price == p) {
                        --work_rem[c];
                        ++consumed[c];
                        ++safe_prefix_qty;
                        matched_portion = true;
                        break;
                    }
                }
                if (!matched_portion) {
                    break; // 遇到未授权/保留份即止步，绝不越过受保护份
                }
            }

            if (safe_prefix_qty <= 0) {
                if (!deselect_tile_safely(tile)) {
                    res.ok = false;
                    if (res.stop_reason.empty()) res.stop_reason = "deselect_failed";
                    if (res.message.empty()) res.message = "混价格安全跳过反选失败，已中止";
                    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
                    return res;
                }
                ++res.skipped_mixed_price_manual;
                for (std::size_t idx : slot_pinned) {
                    preselect_targets[idx].remaining_sell = 0;
                }
                detail::emit_warn(ctx, "第 " + std::to_string(cur_slot_idx) + " 格「" + dish_entry->name +
                                           "」首份为保留价档、无法跳过前档预选，已标记 skipped_mixed_price_manual 跳过");
                continue;
            }

            const int target_qty = std::min(safe_prefix_qty, std::max(1, available_count));
            const int adj_rc = adjust_slider_to_target(target_qty);
            if (adj_rc < 0) return res;
            if (adj_rc == 0) continue;

            // 按实际勾选的 target_qty 精确扣减各档剩余额度并累加真实逐份碎钱
            int left_to_deduct = target_qty;
            for (int i = 0; i < target_qty && i < static_cast<int>(portion_prices.size()) && left_to_deduct > 0; ++i) {
                const int p = portion_prices[static_cast<std::size_t>(i)];
                for (std::size_t c = 0; c < candidates.size(); ++c) {
                    if (consumed[c] > 0 && preselect_targets[candidates[c]].unit_price == p) {
                        --consumed[c];
                        --preselect_targets[candidates[c]].remaining_sell;
                        --left_to_deduct;
                        break;
                    }
                }
                res.estimated_coins += static_cast<std::int64_t>(p);
            }
            bool has_blocked_pinned_tail = false;
            for (std::size_t idx : slot_pinned) {
                if (preselect_targets[idx].remaining_sell > 0) {
                    has_blocked_pinned_tail = true;
                    preselect_targets[idx].remaining_sell = 0;
                }
            }
            if (has_blocked_pinned_tail) {
                ++res.skipped_mixed_price_manual;
                detail::emit_warn(ctx, "第 " + std::to_string(cur_slot_idx) + " 格「" + dish_entry->name +
                                           "」仅预选安全前缀 " + std::to_string(target_qty) +
                                           " 份，后段受保留档阻隔已标记 skipped_mixed_price_manual");
            }
            ++res.selected_slots;
            res.selected_portions += target_qty;
        }

        if (ctx.should_stop()) break;
        if (cfg.mode == GlenDishMode::Preselect && !has_remaining_targets(preselect_targets)) {
            break;
        }
        if (page + 1 >= cfg.max_scroll_pages) {
            res.truncated = true;
            break;
        }

        const Rect groi = GlenSellVision::bag_grid_roi(*ctx.mapper, &profile);
        const int sx = groi.x + groi.w / 2;
        const int y_low = groi.y + static_cast<int>(std::lround(groi.h * 0.78));
        const int y_high = groi.y + static_cast<int>(std::lround(groi.h * 0.24));
        if (!GlenDishVision::safe_swipe(ctx, Point{sx, y_low}, Point{sx, y_high}, 320, &frame_stream, &profile)) {
            res.ok = false;
            res.stop_reason = "forbidden_sell_zone_blocked";
            res.message = "翻页滑动轨迹穿越出售按钮禁区，已中止";
            res.stale_frames_rejected = frame_stream.stale_frames_rejected();
            return res;
        }
        auto next_cap = frame_stream.capture_after_input(
            ctx, 0.45, cfg.fresh_frame_timeout_s, cfg.fresh_frame_poll_s);
        if (!next_cap.ok()) {
            res.ok = false;
            res.stop_reason =
                (next_cap.error == "stale_frame_timeout") ? "stale_frame_timeout" : "capture_failed";
            res.message = "翻页后等待新帧失败：" + next_cap.error;
            res.stale_frames_rejected = frame_stream.stale_frames_rejected();
            return res;
        }
        cur_frame = std::move(next_cap.value.image);
        const Image next_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper, &profile);
        if (ShopVision::is_same_grid_signature(prev_sig.view(), next_sig.view())) {
            break;
        }
    }

    res.stale_frames_rejected = frame_stream.stale_frames_rejected();
    res.sold_clicked = false;
    if (ctx.should_stop()) {
        res.ok = false;
        res.stop_reason = "manual_stop";
        res.message = "格连料理处置已人工停止（未点击出售）";
        return res;
    }

    if (cfg.mode == GlenDishMode::Scan) {
        detail::emit_metric_json(ctx, build_glen_dish_scan_metric_json(res));
        res.scan_metric_emitted = true;
        res.ok = true;
        res.message = "格连料理扫价完成（未点击出售）：识别 " +
                      std::to_string(res.scanned_dishes.size()) + " 组料理，跳过 " +
                      std::to_string(res.skipped_non_dish) + " 格非料理";
        return res;
    }

    detail::emit_metric_json(ctx, build_glen_dish_preselect_metric_json(res));
    res.ok = true;
    res.message = "格连料理预选完成（未自动出售，请人工核对后点击出售）：已勾选 " +
                  std::to_string(res.selected_slots) + " 格共 " +
                  std::to_string(res.selected_portions) + " 份，预估 " +
                  std::to_string(res.estimated_coins) + " 碎钱";
    return res;
}

} // namespace petit
