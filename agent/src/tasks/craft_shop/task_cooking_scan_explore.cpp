#include "petit/cooking_scan_explore.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "petit/backpack_scan.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/runtime_file_utils.hpp"
#include "petit/value_cook.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

constexpr int kScanMaxItemCount = 9999;
constexpr std::size_t kScanMaxUnresolved = 128u;
constexpr double kListStationaryDiffMax = 1.5;
constexpr double kRecipeGridStationaryDiffMax = 2.0;

// 720p 烹饪界面标定区域（与 cooking_recipe_selector.cpp / value_cook_task.cpp 保持一致）。
constexpr RoiSpec kAllTabBarRoi720{Anchor::TopLeft, 64.0, 82.0, 360.0, 56.0};
constexpr RoiSpec kIngredientListAreaRoi720{Anchor::TopLeft, 79.0, 136.0, 298.0, 520.0};
constexpr RoiSpec kPickerDetailNameRoi720{Anchor::TopLeft, 422.0, 193.0, 233.0, 38.0};
constexpr RoiSpec kRecipeHeaderLevelRoi720{Anchor::TopLeft, 24.0, 6.0, 270.0, 48.0};
constexpr RoiSpec kRecipeTabCountsRoi720{Anchor::TopLeft, 60.0, 40.0, 430.0, 52.0};
constexpr RoiSpec kRecipeDetailTitleRoi720{Anchor::TopLeft, 520.0, 195.0, 260.0, 62.0};
constexpr RoiSpec kRecipeDetailBadgeRoi720{Anchor::TopLeft, 530.0, 250.0, 240.0, 82.0};
constexpr RoiSpec kRecipeGridAreaRoi720{Anchor::TopLeft, 40.0, 105.0, 445.0, 520.0};

struct RecipeTabDef {
    int index;
    const char* category;
    const char* label;
};

constexpr std::array<RecipeTabDef, 4> kRecipeTabs = {{
    {0, "simple", "简单"},
    {1, "signature", "招牌"},
    {2, "banquet", "宴客"},
    {3, "secret", "秘制"},
}};

std::optional<int> parse_strict_int(const JsonValue& val, int min_v, int max_v) {
    if (val.is_bool()) return std::nullopt;
    if (val.is_number()) {
        const double d = val.as_double(std::numeric_limits<double>::quiet_NaN());
        if (!std::isfinite(d) || std::floor(d) != d) return std::nullopt;
        if (d < static_cast<double>(min_v) || d > static_cast<double>(max_v)) return std::nullopt;
        return static_cast<int>(d);
    }
    if (val.is_string()) {
        const std::string s = common::trim_ascii(val.as_string());
        if (s.empty() || s.size() > 7u) return std::nullopt;
        std::int64_t acc = 0;
        for (char ch : s) {
            if (ch < '0' || ch > '9') return std::nullopt;
            acc = acc * 10 + (ch - '0');
        }
        if (acc < min_v || acc > max_v) return std::nullopt;
        return static_cast<int>(acc);
    }
    return std::nullopt;
}

std::optional<bool> parse_strict_bool(const JsonValue& val) {
    if (val.is_bool()) return val.as_bool();
    if (val.is_string()) {
        const std::string s = common::to_lower_ascii(common::trim_ascii(val.as_string()));
        if (s == "true" || s == "yes" || s == "1") return true;
        if (s == "false" || s == "no" || s == "0") return false;
    }
    return std::nullopt;
}

std::optional<CookMaxQuality> parse_strict_cook_quality(std::string_view raw) {
    const std::string s = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (s == "white" || s == "normal") return CookMaxQuality::White;
    if (s == "blue") return CookMaxQuality::Blue;
    if (s == "purple") return CookMaxQuality::Purple;
    if (s == "gold") return CookMaxQuality::Gold;
    return std::nullopt;
}

int rarity_to_rank(MobileCookSlotRarity rarity) noexcept {
    switch (rarity) {
    case MobileCookSlotRarity::Normal: return 0;
    case MobileCookSlotRarity::Blue: return 1;
    case MobileCookSlotRarity::Purple: return 2;
    case MobileCookSlotRarity::Gold: return 3;
    case MobileCookSlotRarity::Radiant: return 3;
    case MobileCookSlotRarity::Unknown: break;
    }
    return 0;
}

double region_mean_bgr_diff(const ImageView& a,
                            const ImageView& b,
                            const Rect& roi,
                            int step) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return 255.0;
    }
    const Rect r = roi.clamped(a.width(), a.height());
    if (r.empty()) return 255.0;
    const int s = std::max(1, step);
    const int ca = a.channels();
    const int cb = b.channels();
    double sum = 0.0;
    int cnt = 0;
    for (int y = r.y; y < r.bottom(); y += s) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = r.x; x < r.right(); x += s) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(ca);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(cb);
            sum += static_cast<double>(std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                                       std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                                       std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]))) /
                   3.0;
            ++cnt;
        }
    }
    return (cnt > 0) ? (sum / static_cast<double>(cnt)) : 255.0;
}

std::string join_ocr_hits(const std::vector<OcrHit>& hits) {
    std::string out;
    for (const auto& h : hits) {
        if (!h.text.empty()) {
            if (!out.empty()) out.push_back(' ');
            out += h.text;
        }
    }
    return out;
}

std::string compact_ocr_text(std::string_view raw) {
    std::string out;
    const std::string simp = to_simplified(raw);
    out.reserve(simp.size());
    for (unsigned char ch : simp) {
        if (ch <= ' ') continue;
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

// ---- 离线目录轻量读取（backpack_item_catalog.json & cuisine_recipes.json） ----

struct MaterialCatalogIndex {
    std::unordered_map<std::string, std::string> name_to_id;
    std::unordered_map<std::string, std::string> norm_to_id;
    std::unordered_map<std::string, bool> id_starred;

    [[nodiscard]] bool loaded() const noexcept { return !id_starred.empty(); }

    [[nodiscard]] std::string resolve_id(std::string_view name_or_id,
                                         const BackpackPrototypeBank* bank = nullptr) const {
        const std::string trimmed = common::trim_ascii(name_or_id);
        if (trimmed.empty()) return {};
        bool all_digits = trimmed.size() >= 4u;
        for (unsigned char ch : trimmed) {
            if (ch < '0' || ch > '9') {
                all_digits = false;
                break;
            }
        }
        if (all_digits) return trimmed;
        if (const auto it = name_to_id.find(trimmed); it != name_to_id.end()) {
            return it->second;
        }
        const std::string norm = BackpackPrototypeBank::normalize_item_name(trimmed);
        if (!norm.empty()) {
            if (const auto it = norm_to_id.find(norm); it != norm_to_id.end()) {
                return it->second;
            }
        }
        if (bank != nullptr && bank->has_catalog()) {
            const std::string alias = bank->resolve_alias(trimmed);
            if (!alias.empty() && alias != trimmed) {
                if (const auto it = name_to_id.find(alias); it != name_to_id.end()) {
                    return it->second;
                }
            }
        }
        return {};
    }

    [[nodiscard]] bool is_starred_id(const std::string& mat_id) const {
        const auto it = id_starred.find(mat_id);
        return it != id_starred.end() && it->second;
    }
};

MaterialCatalogIndex load_material_catalog_index(const ResourceResolver* resolver) {
    MaterialCatalogIndex out{};
    if (resolver == nullptr) return out;
    const auto path = resolver->resolve_model("mobile_exp/backpack_item_catalog.json");
    if (!path.has_value()) return out;
    std::string content;
    if (!common::read_bounded_file(*path, 16u * 1024u * 1024u, content)) return out;
    const auto parsed = parse_json(content);
    if (!parsed.ok() || !parsed.value.is_object()) return out;
    const auto& root = parsed.value;
    if (const auto* ids = root.find("cooking_material_ids"); ids != nullptr && ids->is_object()) {
        for (const auto& [name, val] : ids->as_object()) {
            if (!val.is_string() || val.as_string().empty()) continue;
            out.name_to_id[name] = val.as_string();
            const std::string norm = BackpackPrototypeBank::normalize_item_name(name);
            if (!norm.empty()) out.norm_to_id[norm] = val.as_string();
        }
    }
    if (const auto* starred = root.find("cooking_material_starred");
        starred != nullptr && starred->is_object()) {
        for (const auto& [mat_id, val] : starred->as_object()) {
            if (mat_id.empty()) continue;
            if (val.is_bool()) {
                out.id_starred[mat_id] = val.as_bool(true);
            } else if (val.is_number()) {
                out.id_starred[mat_id] = (val.as_int(1) != 0);
            }
        }
    }
    return out;
}

struct OfflineRecipeSlotInfo {
    std::vector<std::string> accepts;
    std::string label;
    std::string quality = "normal";
    bool is_category = false;
};

struct OfflineRecipeInfo {
    std::string id;
    std::string name;
    std::string appliance;
    std::string category;
    std::string quality = "normal";
    std::vector<OfflineRecipeSlotInfo> slots;
};

struct OfflineRecipeCatalog {
    std::vector<OfflineRecipeInfo> recipes;
    std::map<std::string, std::vector<std::string>> by_category;
    std::unordered_map<std::string, std::size_t> by_key;

    [[nodiscard]] const OfflineRecipeInfo* find(std::string_view key) const {
        const std::string trimmed = common::trim_ascii(key);
        if (trimmed.empty()) return nullptr;
        if (const auto it = by_key.find(trimmed); it != by_key.end()) {
            return &recipes[it->second];
        }
        const std::string resolved = resolve_cooking_recipe_name(trimmed);
        if (!resolved.empty()) {
            if (const auto it = by_key.find(resolved); it != by_key.end()) {
                return &recipes[it->second];
            }
        }
        return nullptr;
    }
};

OfflineRecipeCatalog load_offline_recipe_catalog(const ResourceResolver* resolver) {
    OfflineRecipeCatalog cat{};
    if (resolver == nullptr) return cat;
    const auto path = resolver->resolve_data("cuisine_recipes.json");
    if (!path.has_value()) return cat;
    std::string content;
    if (!common::read_bounded_file(*path, 8u * 1024u * 1024u, content)) return cat;
    const auto parsed = parse_json(content);
    if (!parsed.ok()) return cat;
    const JsonValue* arr = nullptr;
    if (parsed.value.is_array()) {
        arr = &parsed.value;
    } else if (parsed.value.is_object()) {
        if (const auto* r = parsed.value.find("recipes"); r != nullptr && r->is_array()) {
            arr = r;
        }
    }
    if (arr == nullptr) return cat;

    cat.recipes.reserve(arr->as_array().size());
    for (const auto& item : arr->as_array()) {
        if (!item.is_object()) continue;
        OfflineRecipeInfo rec{};
        if (const auto* v = item.find("id"); v != nullptr && v->is_string()) {
            rec.id = common::trim_ascii(v->as_string());
        }
        if (const auto* v = item.find("name"); v != nullptr && v->is_string()) {
            rec.name = common::trim_ascii(v->as_string());
        }
        if (rec.id.empty() && rec.name.empty()) continue;
        if (rec.id.empty()) rec.id = rec.name;
        if (rec.name.empty()) rec.name = rec.id;
        if (const auto* v = item.find("appliance"); v != nullptr && v->is_string()) {
            rec.appliance = common::trim_ascii(v->as_string());
        }
        if (const auto* v = item.find("category"); v != nullptr && v->is_string()) {
            rec.category = common::to_lower_ascii(common::trim_ascii(v->as_string()));
        }
        if (const auto* v = item.find("quality"); v != nullptr && v->is_string()) {
            rec.quality = common::to_lower_ascii(common::trim_ascii(v->as_string()));
        }
        if (const auto* ings = item.find("ingredients"); ings != nullptr && ings->is_array()) {
            for (const auto& s : ings->as_array()) {
                if (!s.is_object()) continue;
                OfflineRecipeSlotInfo slot{};
                if (const auto* l = s.find("label"); l != nullptr && l->is_string()) {
                    slot.label = common::trim_ascii(l->as_string());
                }
                if (const auto* q = s.find("quality"); q != nullptr && q->is_string()) {
                    slot.quality = common::to_lower_ascii(common::trim_ascii(q->as_string()));
                }
                if (const auto* ic = s.find("isCategory"); ic != nullptr && ic->is_bool()) {
                    slot.is_category = ic->as_bool(false);
                }
                if (const auto* acc = s.find("accepts"); acc != nullptr && acc->is_array()) {
                    for (const auto& a : acc->as_array()) {
                        if (a.is_string() && !a.as_string().empty()) {
                            slot.accepts.push_back(common::trim_ascii(a.as_string()));
                        }
                    }
                }
                rec.slots.push_back(std::move(slot));
            }
        }
        const std::size_t idx = cat.recipes.size();
        cat.by_key.emplace(rec.id, idx);
        cat.by_key.emplace(rec.name, idx);
        if (!rec.category.empty()) {
            cat.by_category[rec.category].push_back(rec.id);
        }
        cat.recipes.push_back(std::move(rec));
    }
    return cat;
}

MobileCookSlotRarity recipe_slot_quality_to_rarity(std::string_view quality) noexcept {
    const std::string q = common::to_lower_ascii(common::trim_ascii_view(quality));
    if (q == "gold") return MobileCookSlotRarity::Gold;
    if (q == "purple") return MobileCookSlotRarity::Purple;
    if (q == "blue") return MobileCookSlotRarity::Blue;
    return MobileCookSlotRarity::Normal;
}

// 计算两屏局部网格行之间的行位移，用于翻页去重拼接（无法对齐时按可见行数推进）。
int estimate_page_row_shift(
    const std::map<std::pair<int, int>, std::string>& prev_sig,
    const std::map<std::pair<int, int>, std::string>& cur_sig,
    int prev_max_local_row) {
    // 任意尺寸页面（含单格列表）与上一屏签名完全一致时直接短路返回 0，
    // 避免 overlap < 2 误判成翻页推进并清空 stationary_count 导致同一格被重复累加。
    if (!cur_sig.empty() && cur_sig == prev_sig) {
        return 0;
    }
    if (prev_sig.empty() || cur_sig.empty()) {
        return std::max(1, prev_max_local_row + 1);
    }
    int best_shift = -1;
    int best_matches = 0;
    const int max_shift = std::max(1, prev_max_local_row + 1);
    for (int shift = 0; shift <= max_shift; ++shift) {
        int overlap = 0;
        int matches = 0;
        for (const auto& [rc, sig] : cur_sig) {
            const int prev_r = rc.first + shift;
            if (prev_r > prev_max_local_row) continue;
            const auto pit = prev_sig.find({prev_r, rc.second});
            if (pit != prev_sig.end()) {
                ++overlap;
                if (pit->second == sig) {
                    ++matches;
                }
            }
        }
        if (overlap >= 2 && matches * 2 >= overlap && matches > best_matches) {
            best_matches = matches;
            best_shift = shift;
        }
    }
    if (best_shift >= 0) {
        return best_shift;
    }
    return std::max(1, prev_max_local_row + 1);
}

std::string build_cell_signature(const InventoryScanCell& cell) {
    std::string sig = std::to_string(cell.rank) + "|" + std::to_string(cell.stars) + "|";
    if (cell.name.has_value()) sig += *cell.name;
    sig += "|";
    if (cell.count.has_value()) sig += std::to_string(*cell.count);
    return sig;
}

bool point_in_rect(const Point& p, const Rect& r) noexcept {
    return !r.empty() && p.x >= r.x && p.x < r.right() && p.y >= r.y && p.y < r.bottom();
}

RecipeExploreHintItem build_hint_for_recipe(const OfflineRecipeInfo& rec,
                                            const RecipeExploreConfig& cfg,
                                            const std::string& status) {
    RecipeExploreHintItem item{};
    item.recipe_id = rec.id;
    item.recipe_name = rec.name;
    item.appliance = rec.appliance;
    item.category = rec.category;
    item.quality = rec.quality.empty() ? std::string("normal") : rec.quality;
    item.status = status;

    if (rec.category == "miracle" || rec.category == "mysterious") {
        item.explorable = false;
        item.missing_or_blocked.push_back("not_explorable_category");
        item.note = "此类菜谱不可直接通过自由烹饪或探索菜肴解锁，已跳过。";
        return item;
    }

    bool blocked = false;
    for (std::size_t idx = 0; idx < rec.slots.size(); ++idx) {
        const auto& sl = rec.slots[idx];
        const std::string label = !sl.label.empty()
                                      ? sl.label
                                      : (!sl.accepts.empty() ? sl.accepts.front() : ("槽位" + std::to_string(idx + 1)));
        item.recommended_slots.push_back(label);

        const MobileCookSlotRarity slot_rarity = recipe_slot_quality_to_rarity(sl.quality);
        if (!is_slot_rarity_allowed(slot_rarity, cfg.max_quality)) {
            blocked = true;
            item.missing_or_blocked.push_back("quality_cap:" + label);
        }
        // 校验禁用物品清单（显式单品槽命中即提示阻断）。
        if (!cfg.excluded_items.empty() && !sl.is_category) {
            for (const auto& acc : sl.accepts) {
                for (const auto& ex : cfg.excluded_items) {
                    if (common::to_lower_ascii(acc) == common::to_lower_ascii(ex) ||
                        label == ex) {
                        blocked = true;
                        item.missing_or_blocked.push_back("excluded:" + label);
                        break;
                    }
                }
            }
        }
        // 榨汁机禁忌与螃蟹护栏提醒（非显式蟹类菜谱泛用槽不推荐蟹类）。
        if (cfg.crab_guard_enabled && sl.is_category && sl.accepts.size() == 1u &&
            is_crab_material_token(sl.accepts.front())) {
            blocked = true;
            item.missing_or_blocked.push_back("crab_guard:" + label);
        }
    }

    if (status == "already_learned") {
        item.explorable = false;
        item.note = "当前菜谱已掌握，无需再次探索。";
    } else if (blocked) {
        item.explorable = false;
        item.note = "部分食材槽位超出当前品质上限或命中保护规则，请按需放宽或手动确认。";
    } else {
        item.explorable = true;
        item.note = "符合当前品质与保留护栏，可在「探索菜肴」页尝试解锁（hint 模式未消耗任何食材）。";
    }
    return item;
}

} // namespace

// ============================================================================
// 1. PetitCookingInventoryScan 实现
// ============================================================================

CookingInventoryScanConfig CookingInventoryScanConfig::from_json(std::string_view json_text) {
    CookingInventoryScanConfig cfg{};
    const std::string trimmed = common::trim_ascii(json_text);
    if (trimmed.empty()) return cfg;
    const auto parsed = parse_json(trimmed);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "invalid_json";
        return cfg;
    }
    const auto& o = parsed.value;
    auto fail = [&](std::string reason) {
        if (cfg.valid) {
            cfg.valid = false;
            cfg.invalid_reason = std::move(reason);
        }
    };

    if (const auto* v = o.find("session"); v != nullptr) {
        if (v->is_string()) cfg.session = common::trim_ascii(v->as_string());
        else fail("invalid_session");
    }
    if (const auto* v = o.find("account_key"); v != nullptr) {
        if (v->is_string()) cfg.account_key = common::trim_ascii(v->as_string());
        else fail("invalid_account_key");
    }
    const JsonValue* max_pages = o.find("max_scroll_pages");
    if (max_pages == nullptr) max_pages = o.find("max_pages");
    if (max_pages != nullptr) {
        const auto parsed_pages = parse_strict_int(*max_pages, 1, kCookingScanMaxScrollPagesHardCap);
        if (!parsed_pages.has_value()) fail("invalid_max_scroll_pages");
        else cfg.max_scroll_pages = *parsed_pages;
    }
    if (const auto* v = o.find("columns"); v != nullptr) {
        const auto parsed_cols = parse_strict_int(*v, 1, 8);
        if (!parsed_cols.has_value()) fail("invalid_columns");
        else cfg.columns = *parsed_cols;
    }
    const JsonValue* card_ocr = o.find("read_unknown_card_ocr");
    if (card_ocr == nullptr) card_ocr = o.find("card_ocr");
    if (card_ocr != nullptr) {
        const auto b = parse_strict_bool(*card_ocr);
        if (!b.has_value()) fail("invalid_read_unknown_card_ocr");
        else cfg.read_unknown_card_ocr = *b;
    }
    if (const auto* v = o.find("allow_all_tab_click"); v != nullptr) {
        const auto b = parse_strict_bool(*v);
        if (!b.has_value()) fail("invalid_allow_all_tab_click");
        else cfg.allow_all_tab_click = *b;
    }
    if (const auto* v = o.find("end_repeats"); v != nullptr) {
        const auto er = parse_strict_int(*v, 1, 10);
        if (!er.has_value()) fail("invalid_end_repeats");
        else cfg.end_repeats = *er;
    }
    if (const auto* v = o.find("emit_metric"); v != nullptr) {
        const auto b = parse_strict_bool(*v);
        if (!b.has_value()) fail("invalid_emit_metric");
        else cfg.emit_metric = *b;
    }
    return cfg;
}

JsonValue build_cooking_inventory_scan_result_json(const CookingInventoryScanResult& result) {
    JsonValue obj = JsonValue::object();
    obj.set("schema_version", kCookingScanExploreSchemaVersion);
    obj.set("task", "PetitCookingInventoryScan");
    obj.set("phase", std::string(kCookingInventoryScanResultPhase));
    if (!result.session.empty()) obj.set("session", result.session);
    if (!result.account_key.empty()) obj.set("account_key", result.account_key);
    obj.set("complete", result.complete);
    obj.set("truncated", result.truncated);
    obj.set("pages_scanned", std::max(0, result.pages_scanned));
    obj.set("named_stacks", std::max(0, result.named_stacks));
    obj.set("unresolved_count", static_cast<int>(result.unresolved.size()));

    JsonValue items_obj = JsonValue::object();
    for (const auto& [mat_id, counts] : result.items) {
        if (mat_id.empty() || (counts.size() != 1u && counts.size() != 3u)) continue;
        JsonValue arr = JsonValue::array();
        bool valid = true;
        for (int c : counts) {
            if (c < 0) {
                valid = false;
                break;
            }
            arr.push_back(std::clamp(c, 0, kScanMaxItemCount));
        }
        if (valid) {
            items_obj.set(mat_id, std::move(arr));
        }
    }
    obj.set("items", std::move(items_obj));

    JsonValue unres_arr = JsonValue::array();
    const std::size_t n_unres = std::min(result.unresolved.size(), kScanMaxUnresolved);
    for (std::size_t i = 0; i < n_unres; ++i) {
        const auto& u = result.unresolved[i];
        JsonValue uo = JsonValue::object();
        uo.set("material_id", u.material_id);
        uo.set("name", u.name);
        if (u.rank.has_value()) {
            uo.set("rank", *u.rank);
        } else {
            uo.set("rank", JsonValue(nullptr));
        }
        uo.set("stars", std::clamp(u.stars, 0, 3));
        uo.set("row", std::max(0, u.row));
        uo.set("col", std::max(0, u.col));
        if (u.count.has_value()) {
            uo.set("count", std::clamp(*u.count, 0, kScanMaxItemCount));
        } else {
            uo.set("count", JsonValue(nullptr));
        }
        uo.set("reason", u.reason);
        unres_arr.push_back(std::move(uo));
    }
    obj.set("unresolved", std::move(unres_arr));

    JsonValue warn_arr = JsonValue::array();
    for (const auto& w : result.warnings) {
        if (!w.empty()) warn_arr.push_back(w);
    }
    obj.set("warnings", std::move(warn_arr));
    return obj;
}

bool emit_cooking_inventory_scan_result_metric(TaskContext& ctx,
                                               const CookingInventoryScanResult& result) {
    if (!ctx.log) return false;
    detail::emit_metric_json(ctx, build_cooking_inventory_scan_result_json(result));
    return true;
}

CookingInventoryScanResult run_cooking_inventory_scan(
    TaskContext& ctx,
    const CookingInventoryScanConfig& cfg,
    const BackpackItemRecognizer* recognizer_override) {
    CookingInventoryScanResult res{};
    res.session = cfg.session;
    res.account_key = cfg.account_key;

    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "扫描料理库存未启动：配置非法（" + cfg.invalid_reason + "）。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.stopped = true;
        res.stop_reason = "manual_stop";
        res.message = "扫描料理库存已停止。";
        return res;
    }
    if (ctx.frames == nullptr || ctx.mapper == nullptr || ctx.clock == nullptr) {
        res.ok = false;
        res.stop_reason = "missing_context";
        res.message = "扫描料理库存启动失败：缺少截帧、坐标映射或时钟上下文。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    const BackpackItemRecognizer* bp = recognizer_override;
    if (bp == nullptr && ctx.coastal_ai != nullptr) {
        bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    }
    const BackpackPrototypeBank* bank = (bp != nullptr && bp->bank_ready()) ? &bp->bank() : nullptr;
    const MaterialCatalogIndex catalog = load_material_catalog_index(ctx.resolver);

    const int max_pages = std::clamp(cfg.max_scroll_pages, 1, kCookingScanMaxScrollPagesHardCap);
    const int cols = std::clamp(cfg.columns, 1, 8);
    const int end_repeats = std::clamp(cfg.end_repeats, 1, 10);

    // 严格保护区域：绝不触碰右下角「开始烹饪 / 探索菜肴」按钮带。
    const Rect forbidden_fire_roi = ctx.mapper->map_roi(MobileCookingVision::kStartBtnRoi720);
    const Rect list_area_roi = ctx.mapper->map_roi(kIngredientListAreaRoi720);
    const Point scroll_from = ctx.mapper->map_point({Anchor::TopLeft, 238.0, 540.0});
    const Point scroll_to = ctx.mapper->map_point({Anchor::TopLeft, 238.0, 220.0});

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok() || cap0.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "扫描料理库存失败：初始截帧失败。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    Image cur_frame = std::move(cap0.value);

    // 若左侧分类栏出现「全部」页签且允许切换，点一次确保覆盖全部烹饪食材。
    if (cfg.allow_all_tab_click && ctx.touch != nullptr && ctx.ocr != nullptr) {
        const Rect tab_roi = ctx.mapper->map_roi(kAllTabBarRoi720)
                                 .clamped(cur_frame.width(), cur_frame.height());
        if (!tab_roi.empty()) {
            const auto hits = ctx.ocr->recognize(cur_frame.view(), tab_roi);
            for (const auto& h : hits) {
                if (zh_text_matches(h.text, "全部") && !h.box.empty() &&
                    !point_in_rect(h.box.center(), forbidden_fire_roi)) {
                    (void)ctx.touch->click(h.box.center().x, h.box.center().y);
                    ctx.clock->sleep_s(cfg.tap_settle_s);
                    if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
                        cur_frame = std::move(after.value);
                    }
                    break;
                }
            }
        }
    }

    InventoryScanTally tally{};
    std::map<std::pair<int, int>, std::string> slot_material_ids;
    std::map<int, std::pair<int, int>> page_row_spans;
    std::map<std::pair<int, int>, std::string> prev_page_sig;
    int prev_max_local_row = -1;
    int global_row_offset = 0;
    int stationary_count = 0;
    bool reached_end = false;

    for (int page = 0; page < max_pages && !ctx.should_stop(); ++page) {
        res.pages_scanned = page + 1;

        // 1. 优先使用 4 列自由烹饪/选格列表检测器（复用品质底环 + 奶油星标 + 堆叠数字 + 神经识别）。
        auto picker_cells = scan_value_cook_picker_page(ctx, cur_frame.view(), *ctx.mapper, bp);

        InventoryScanPageReading reading{};
        reading.page = page + 1;
        std::map<std::pair<int, int>, std::string> cur_page_sig;
        int cur_max_local_row = -1;
        std::vector<std::pair<std::pair<int, int>, std::string>> page_mat_ids;

        if (!picker_cells.empty()) {
            for (auto& cell : picker_cells) {
                if (ctx.should_stop()) break;
                // 若图标未识别且开启只读卡片名补读：安全点选读名称，随后立刻退槽防残留，绝不触碰烹饪按钮。
                if (cell.name.empty() && cfg.read_unknown_card_ocr &&
                    ctx.touch != nullptr && ctx.ocr != nullptr &&
                    !point_in_rect(cell.center, forbidden_fire_roi)) {
                    (void)ctx.touch->click(cell.center.x, cell.center.y);
                    ctx.clock->sleep_s(cfg.tap_settle_s);
                    if (auto card_cap = ctx.frames->capture(); card_cap.ok() && !card_cap.value.empty()) {
                        const Rect name_roi = ctx.mapper->map_roi(kPickerDetailNameRoi720)
                                                  .clamped(card_cap.value.width(), card_cap.value.height());
                        if (!name_roi.empty()) {
                            const std::string raw_name = join_ocr_hits(ctx.ocr->recognize(card_cap.value.view(), name_roi));
                            const std::string clean = normalize_backpack_card_text(raw_name);
                            if (!clean.empty()) {
                                cell.name = clean;
                            }
                        }
                        // 立刻尝试点回格位右上角去料「-」角标，保持完全只读、零食材残留托盘。
                        const auto refreshed = scan_value_cook_picker_page(ctx, card_cap.value.view(), *ctx.mapper, nullptr);
                        for (const auto& rc : refreshed) {
                            if (rc.row == cell.row && rc.col == cell.col && rc.has_minus_badge &&
                                !point_in_rect(rc.minus_pt, forbidden_fire_roi)) {
                                (void)ctx.touch->click(rc.minus_pt.x, rc.minus_pt.y);
                                ctx.clock->sleep_s(cfg.tap_settle_s);
                                break;
                            }
                        }
                        if (auto restore = ctx.frames->capture(); restore.ok() && !restore.value.empty()) {
                            cur_frame = std::move(restore.value);
                        }
                    }
                }

                InventoryScanCell sc{};
                sc.rank = rarity_to_rank(cell.rarity);
                sc.stars = std::clamp(cell.stars, 0, 3);
                if (!cell.name.empty()) sc.name = cell.name;
                sc.count = cell.count;
                const std::pair<int, int> local_slot{cell.row, cell.col};
                cur_page_sig[local_slot] = build_cell_signature(sc);
                cur_max_local_row = std::max(cur_max_local_row, cell.row);
                reading.cells.push_back(std::move(sc));
                reading.slots.push_back(local_slot);
                if (cell.item_id > 0) {
                    page_mat_ids.emplace_back(local_slot, std::to_string(cell.item_id));
                }
            }
        } else {
            // 2. 回退：兼容 4×4 右侧选料网格识别与扁平库存 OCR（如离线测试或单页文字列表）。
            CookingInventorySnapshot snap{};
            if (bp != nullptr && bp->ready() && !bp->circuit_open()) {
                (void)scan_cooking_inventory_grid(ctx, cur_frame.view(), *bp, snap, cols, 4);
            }
            if (snap.ingredient_counts.empty() && ctx.ocr != nullptr) {
                const Rect fallback_roi = list_area_roi.clamped(cur_frame.width(), cur_frame.height());
                std::vector<std::string> lines;
                for (const auto& h : ctx.ocr->recognize(cur_frame.view(), fallback_roi)) {
                    if (!h.text.empty()) lines.push_back(h.text);
                }
                if (lines.empty()) {
                    const Rect right_roi = ctx.mapper->map_roi({Anchor::TopRight, -460.0, 140.0, 420.0, 460.0})
                                               .clamped(cur_frame.width(), cur_frame.height());
                    for (const auto& h : ctx.ocr->recognize(cur_frame.view(), right_roi)) {
                        if (!h.text.empty()) lines.push_back(h.text);
                    }
                }
                snap.ingredient_counts = parse_inventory_counts_from_texts(lines);
            }
            int idx = 0;
            for (const auto& [name, count] : snap.ingredient_counts) {
                const int r = idx / cols;
                const int c = idx % cols;
                ++idx;
                InventoryScanCell sc{};
                sc.rank = 0;
                sc.stars = 0;
                sc.name = name;
                sc.count = count;
                const std::pair<int, int> local_slot{r, c};
                cur_page_sig[local_slot] = build_cell_signature(sc);
                cur_max_local_row = std::max(cur_max_local_row, r);
                reading.cells.push_back(std::move(sc));
                reading.slots.push_back(local_slot);
                if (const auto mit = snap.name_to_material_id.find(name);
                    mit != snap.name_to_material_id.end()) {
                    page_mat_ids.emplace_back(local_slot, mit->second);
                }
            }
        }

        if (page > 0) {
            const int shift = estimate_page_row_shift(prev_page_sig, cur_page_sig, prev_max_local_row);
            if (shift == 0 && !cur_page_sig.empty() && cur_page_sig == prev_page_sig) {
                if (++stationary_count >= end_repeats) {
                    reached_end = true;
                    break;
                }
            } else {
                global_row_offset += shift;
                stationary_count = 0;
            }
        }

        if (!reading.slots.empty()) {
            int min_global_r = std::numeric_limits<int>::max();
            int max_global_r = -1;
            for (auto& slot : reading.slots) {
                slot.first += global_row_offset;
                min_global_r = std::min(min_global_r, slot.first);
                max_global_r = std::max(max_global_r, slot.first);
            }
            page_row_spans[reading.page] = {min_global_r, max_global_r};
            for (const auto& [local_rc, mid] : page_mat_ids) {
                slot_material_ids[{local_rc.first + global_row_offset, local_rc.second}] = mid;
            }
            const auto failures = tally.add(reading);
            for (const auto& f : failures) {
                detail::emit_warn(ctx, "第 " + std::to_string(reading.page) + " 屏：" + f.label);
            }
        }

        prev_page_sig = std::move(cur_page_sig);
        prev_max_local_row = cur_max_local_row;

        if (page + 1 >= max_pages) {
            break;
        }
        if (ctx.touch == nullptr) {
            reached_end = true;
            break;
        }

        const Image before_scroll = cur_frame.clone();
        if (!ctx.touch->swipe(scroll_from.x, scroll_from.y, scroll_to.x, scroll_to.y, 320)) {
            res.warnings.push_back("翻页滑动失败，提前结束扫描");
            break;
        }
        ctx.clock->sleep_s(cfg.scroll_settle_s);
        auto next_cap = ctx.frames->capture();
        if (!next_cap.ok() || next_cap.value.empty()) {
            res.warnings.push_back("翻页后截帧失败，提前结束扫描");
            break;
        }
        const double diff = region_mean_bgr_diff(before_scroll.view(), next_cap.value.view(), list_area_roi, 4);
        cur_frame = std::move(next_cap.value);
        if (diff <= kListStationaryDiffMax) {
            if (++stationary_count >= end_repeats) {
                reached_end = true;
                break;
            }
        } else {
            stationary_count = 0;
        }
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.stopped = true;
        res.stop_reason = "manual_stop";
        res.message = "扫描料理库存已手动停止。";
        return res;
    }

    res.truncated = (!reached_end && res.pages_scanned >= max_pages);

    // 3. 汇总堆叠、冲突与缺漏行诊断（对齐 PC InventoryTally.items()）。
    std::map<std::string, std::vector<std::pair<std::pair<int, int>, const InventoryScanStack*>>> grouped;
    int conflict_count = 0;
    int unnamed_count = 0;
    int uncounted_count = 0;

    for (const auto& [slot, stack] : tally.stacks) {
        std::string mat_id;
        if (const auto it = slot_material_ids.find(slot); it != slot_material_ids.end()) {
            mat_id = it->second;
        }
        if (mat_id.empty() && stack.name.has_value()) {
            mat_id = catalog.resolve_id(*stack.name, bank);
        }

        if (!stack.conflict.empty()) {
            ++conflict_count;
            res.unresolved.push_back(CookingInventoryScanUnresolved{
                mat_id, stack.name.value_or(""), stack.rank, std::clamp(stack.stars, 0, 3),
                slot.first, slot.second, std::nullopt, "conflict"});
            continue;
        }
        if (!stack.name.has_value()) {
            ++unnamed_count;
            res.unresolved.push_back(CookingInventoryScanUnresolved{
                mat_id, "", stack.rank, std::clamp(stack.stars, 0, 3),
                slot.first, slot.second, stack.count, "icon_unrecognized"});
            continue;
        }
        if (!stack.count.has_value()) {
            ++uncounted_count;
            res.unresolved.push_back(CookingInventoryScanUnresolved{
                mat_id, *stack.name, stack.rank, std::clamp(stack.stars, 0, 3),
                slot.first, slot.second, std::nullopt, "count_unreadable"});
            continue;
        }

        std::string key = mat_id;
        if (key.empty()) {
            if (catalog.loaded()) {
                res.unresolved.push_back(CookingInventoryScanUnresolved{
                    "", *stack.name, stack.rank, std::clamp(stack.stars, 0, 3),
                    slot.first, slot.second, stack.count, "unknown_material_id"});
                continue;
            }
            key = *stack.name;
        }
        ++res.named_stacks;
        grouped[key].emplace_back(slot, &stack);
    }

    for (const auto& [key, entries] : grouped) {
        bool has_any_stars = catalog.is_starred_id(key);
        for (const auto& [slot, st] : entries) {
            (void)slot;
            if (st->stars > 0) {
                has_any_stars = true;
                break;
            }
        }
        if (!has_any_stars) {
            int sum = 0;
            for (const auto& [slot, st] : entries) {
                (void)slot;
                sum = std::min(kScanMaxItemCount, sum + std::max(0, st->count.value_or(0)));
            }
            res.items[key] = {sum};
            continue;
        }
        std::vector<int> star_counts(3, 0);
        bool any_starred_written = false;
        for (const auto& [slot, st] : entries) {
            if (st->stars >= 1 && st->stars <= 3) {
                const std::size_t idx = static_cast<std::size_t>(st->stars - 1);
                star_counts[idx] = std::min(kScanMaxItemCount,
                                            star_counts[idx] + std::max(0, st->count.value_or(0)));
                any_starred_written = true;
            } else {
                res.unresolved.push_back(CookingInventoryScanUnresolved{
                    key, st->name.value_or(""), st->rank, 0,
                    slot.first, slot.second, st->count, "star_unverified"});
            }
        }
        if (any_starred_written) {
            res.items[key] = std::move(star_counts);
        }
    }

    const auto gaps = tally.gaps(cols);
    for (const auto& gap : gaps) {
        res.unresolved.push_back(CookingInventoryScanUnresolved{
            "", "", std::nullopt, 0, gap.first, gap.second, std::nullopt, "gap"});
    }
    for (const auto& line : explain_inventory_scan_gaps(gaps, page_row_spans)) {
        res.warnings.push_back(line);
    }

    if (unnamed_count > 0) {
        res.warnings.push_back(std::to_string(unnamed_count) + " 格食材图标未识别，记为未知");
    }
    if (uncounted_count > 0) {
        res.warnings.push_back(std::to_string(uncounted_count) + " 格食材数量未读清，记为未知");
    }
    if (conflict_count > 0) {
        if (can_tolerate_single_scan_conflict(true, conflict_count, res.named_stacks)) {
            res.warnings.push_back("检测到 1 格相邻屏读数冲突，已容忍并记为未知");
        } else {
            res.warnings.push_back(std::to_string(conflict_count) + " 格相邻屏读数冲突，记为未知");
        }
    }
    if (res.truncated) {
        res.warnings.push_back("已达到最大翻页上限（" + std::to_string(max_pages) + " 页），列表可能未完整覆盖");
    }

    if (res.items.empty() && res.unresolved.empty()) {
        res.ok = false;
        res.complete = false;
        res.stop_reason = "no_cells_detected";
        res.message = "扫描料理库存未完成：当前画面未检测到任何烹饪食材格位。";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    res.complete = reached_end && !res.truncated && !res.items.empty();
    res.ok = true;
    res.stop_reason = res.complete ? "scan_completed" : (res.truncated ? "max_pages_reached" : "partial_scan");
    res.message = "扫描料理库存完成：共扫描 " + std::to_string(res.pages_scanned) +
                  " 页，识别 " + std::to_string(res.items.size()) +
                  " 种食材，未识别/待核实槽位 " + std::to_string(res.unresolved.size()) + " 个。";
    detail::emit_info(ctx, res.message);

    if (cfg.emit_metric) {
        (void)emit_cooking_inventory_scan_result_metric(ctx, res);
    }
    return res;
}

// ============================================================================
// 2. PetitCookingRecipeScan 实现
// ============================================================================

CookingRecipeScanConfig CookingRecipeScanConfig::from_json(std::string_view json_text) {
    CookingRecipeScanConfig cfg{};
    const std::string trimmed = common::trim_ascii(json_text);
    if (trimmed.empty()) return cfg;
    const auto parsed = parse_json(trimmed);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "invalid_json";
        return cfg;
    }
    const auto& o = parsed.value;
    auto fail = [&](std::string reason) {
        if (cfg.valid) {
            cfg.valid = false;
            cfg.invalid_reason = std::move(reason);
        }
    };

    if (const auto* v = o.find("session"); v != nullptr) {
        if (v->is_string()) cfg.session = common::trim_ascii(v->as_string());
        else fail("invalid_session");
    }
    if (const auto* v = o.find("account_key"); v != nullptr) {
        if (v->is_string()) cfg.account_key = common::trim_ascii(v->as_string());
        else fail("invalid_account_key");
    }
    if (const auto* v = o.find("tabs"); v != nullptr) {
        if (!v->is_array()) {
            fail("invalid_tabs");
        } else {
            std::set<int> seen;
            for (const auto& el : v->as_array()) {
                int tab_idx = -1;
                if (el.is_number()) {
                    const auto parsed_idx = parse_strict_int(el, 0, 3);
                    if (!parsed_idx.has_value()) {
                        fail("invalid_tab_index");
                        break;
                    }
                    tab_idx = *parsed_idx;
                } else if (el.is_string()) {
                    const std::string s = common::to_lower_ascii(common::trim_ascii(el.as_string()));
                    if (s == "0" || s == "simple" || s == "简单" || s == "簡單") tab_idx = 0;
                    else if (s == "1" || s == "signature" || s == "招牌") tab_idx = 1;
                    else if (s == "2" || s == "banquet" || s == "宴客") tab_idx = 2;
                    else if (s == "3" || s == "secret" || s == "秘制" || s == "秘製") tab_idx = 3;
                    else {
                        fail("unknown_tab:" + el.as_string());
                        break;
                    }
                } else {
                    fail("invalid_tab_entry");
                    break;
                }
                if (seen.insert(tab_idx).second) {
                    cfg.tabs.push_back(tab_idx);
                }
            }
        }
    }
    const JsonValue* max_pages = o.find("max_scroll_pages_per_tab");
    if (max_pages == nullptr) max_pages = o.find("max_scroll_pages");
    if (max_pages != nullptr) {
        const auto p = parse_strict_int(*max_pages, 1, kRecipeScanMaxScrollPagesHardCap);
        if (!p.has_value()) fail("invalid_max_scroll_pages_per_tab");
        else cfg.max_scroll_pages_per_tab = *p;
    }
    if (const auto* v = o.find("emit_metric"); v != nullptr) {
        const auto b = parse_strict_bool(*v);
        if (!b.has_value()) fail("invalid_emit_metric");
        else cfg.emit_metric = *b;
    }
    return cfg;
}

std::optional<int> parse_recipe_proficiency_tier(std::string_view text) {
    if (text.empty()) return std::nullopt;
    const std::string c = compact_ocr_text(text);
    if (c.empty()) return std::nullopt;
    if (c.find("未解锁") != std::string::npos || c.find("locked") != std::string::npos) {
        return std::nullopt;
    }
    if (c.find("待掌握") != std::string::npos || c.find("未掌握") != std::string::npos ||
        c.find("未熟练") != std::string::npos || c.find("pending") != std::string::npos ||
        c.find("unmastered") != std::string::npos) {
        return kRecipePendingProficiency;
    }
    if (c.find("完美") != std::string::npos || c.find("perfect") != std::string::npos) {
        return 4;
    }
    if (c.find("精通") != std::string::npos || c.find("expert") != std::string::npos ||
        c.find("master") != std::string::npos) {
        return 3;
    }
    if (c.find("熟练") != std::string::npos || c.find("skilled") != std::string::npos ||
        c.find("proficient") != std::string::npos) {
        return 2;
    }
    if (c.find("入门") != std::string::npos || c.find("初学") != std::string::npos ||
        c.find("novice") != std::string::npos || c.find("beginner") != std::string::npos ||
        c.find("已掌握") != std::string::npos) {
        return 1;
    }
    return std::nullopt;
}

std::optional<int> parse_cooking_level_from_ocr(std::string_view text) {
    if (text.empty()) return std::nullopt;
    const std::string c = compact_ocr_text(text);
    if (c.empty()) return std::nullopt;

    // 匹配 "lv.7" / "lv7" / "等级7" / "7级"（严格 1..99）。
    auto extract_digits_at = [&](std::size_t pos) -> std::optional<int> {
        while (pos < c.size() && (c[pos] == '.' || c[pos] == ':' || c[pos] == '-')) ++pos;
        if (pos >= c.size() || c[pos] < '0' || c[pos] > '9') return std::nullopt;
        int val = 0;
        int len = 0;
        while (pos < c.size() && c[pos] >= '0' && c[pos] <= '9' && len < 3) {
            val = val * 10 + (c[pos] - '0');
            ++pos;
            ++len;
        }
        if (val >= 1 && val <= 99) return val;
        return std::nullopt;
    };

    for (const std::string_view marker : {"lv", "等级", "烹饪能力", "level"}) {
        if (const auto pos = c.find(marker); pos != std::string::npos) {
            if (const auto lvl = extract_digits_at(pos + marker.size()); lvl.has_value()) {
                return lvl;
            }
        }
    }
    if (const auto pos = c.find("级"); pos != std::string::npos && pos > 0) {
        std::size_t start = pos;
        while (start > 0 && c[start - 1] >= '0' && c[start - 1] <= '9') --start;
        if (start < pos) {
            return extract_digits_at(start);
        }
    }
    return std::nullopt;
}

std::optional<std::pair<int, int>> parse_recipe_tab_counts_from_ocr(std::string_view text) {
    if (text.empty()) return std::nullopt;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '/') continue;
        std::size_t l = i;
        while (l > 0 && text[l - 1] == ' ') --l;
        std::size_t l_start = l;
        while (l_start > 0 && text[l_start - 1] >= '0' && text[l_start - 1] <= '9') --l_start;

        std::size_t r = i + 1;
        while (r < text.size() && text[r] == ' ') ++r;
        std::size_t r_end = r;
        while (r_end < text.size() && text[r_end] >= '0' && text[r_end] <= '9') ++r_end;

        if (l_start < l && r < r_end && (l - l_start) <= 3u && (r_end - r) <= 3u) {
            int num = 0;
            for (std::size_t k = l_start; k < l; ++k) num = num * 10 + (text[k] - '0');
            int den = 0;
            for (std::size_t k = r; k < r_end; ++k) den = den * 10 + (text[k] - '0');
            if (den > 0 && num >= 0 && num <= den) {
                return std::make_pair(num, den);
            }
        }
    }
    return std::nullopt;
}

JsonValue build_cooking_recipe_scan_result_json(const CookingRecipeScanResult& result) {
    JsonValue obj = JsonValue::object();
    obj.set("schema_version", kCookingScanExploreSchemaVersion);
    obj.set("task", "PetitCookingRecipeScan");
    obj.set("phase", std::string(kCookingRecipeScanResultPhase));
    if (!result.session.empty()) obj.set("session", result.session);
    if (!result.account_key.empty()) obj.set("account_key", result.account_key);
    if (result.cooking_level.has_value()) {
        obj.set("cooking_level", std::clamp(*result.cooking_level, 1, 99));
    } else {
        obj.set("cooking_level", JsonValue(nullptr));
    }
    obj.set("complete", result.complete);
    obj.set("truncated", result.truncated);

    JsonValue tabs_arr = JsonValue::array();
    for (const auto& tab : result.tabs_scanned) tabs_arr.push_back(tab);
    obj.set("tabs_scanned", std::move(tabs_arr));

    JsonValue unlocked_obj = JsonValue::object();
    for (const auto& [name, tier] : result.unlocked) {
        if (name.empty()) continue;
        if (tier.has_value() && *tier >= 0 && *tier <= 4) {
            unlocked_obj.set(name, *tier);
        } else {
            unlocked_obj.set(name, JsonValue(nullptr));
        }
    }
    obj.set("unlocked", std::move(unlocked_obj));

    JsonValue mastered_arr = JsonValue::array();
    for (const auto& id : result.mastered) mastered_arr.push_back(id);
    obj.set("mastered", std::move(mastered_arr));

    JsonValue pending_arr = JsonValue::array();
    for (const auto& id : result.pending) pending_arr.push_back(id);
    obj.set("pending", std::move(pending_arr));

    JsonValue locked_arr = JsonValue::array();
    for (const auto& id : result.locked) locked_arr.push_back(id);
    obj.set("locked", std::move(locked_arr));

    JsonValue notes_arr = JsonValue::array();
    for (const auto& n : result.notes) {
        if (!n.empty()) notes_arr.push_back(n);
    }
    obj.set("notes", std::move(notes_arr));
    return obj;
}

bool emit_cooking_recipe_scan_result_metric(TaskContext& ctx,
                                            const CookingRecipeScanResult& result) {
    if (!ctx.log) return false;
    detail::emit_metric_json(ctx, build_cooking_recipe_scan_result_json(result));
    return true;
}

CookingRecipeScanResult run_cooking_recipe_scan(
    TaskContext& ctx,
    const CookingRecipeScanConfig& cfg,
    const BackpackItemRecognizer* recognizer_override) {
    (void)recognizer_override;
    CookingRecipeScanResult res{};
    res.session = cfg.session;
    res.account_key = cfg.account_key;

    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "扫描料理菜谱未启动：配置非法（" + cfg.invalid_reason + "）。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.stopped = true;
        res.stop_reason = "manual_stop";
        res.message = "扫描料理菜谱已停止。";
        return res;
    }
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.ocr == nullptr) {
        res.ok = false;
        res.stop_reason = "missing_context";
        res.message = "扫描料理菜谱启动失败：缺少截帧、触控、时钟、映射或 OCR 上下文。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok() || cap0.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "扫描料理菜谱失败：初始截帧失败。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    Image cur_frame = std::move(cap0.value);

    // 尝试读取顶部烹饪等级。
    const Rect level_roi = ctx.mapper->map_roi(kRecipeHeaderLevelRoi720)
                               .clamped(cur_frame.width(), cur_frame.height());
    if (!level_roi.empty()) {
        res.cooking_level = parse_cooking_level_from_ocr(
            join_ocr_hits(ctx.ocr->recognize(cur_frame.view(), level_roi)));
    }

    const OfflineRecipeCatalog catalog = load_offline_recipe_catalog(ctx.resolver);
    const std::vector<int> target_tabs = cfg.tabs.empty()
                                             ? std::vector<int>{0, 1, 2, 3}
                                             : cfg.tabs;
    const int max_pages = std::clamp(cfg.max_scroll_pages_per_tab, 1, kRecipeScanMaxScrollPagesHardCap);
    const Rect detail_title_roi = ctx.mapper->map_roi(kRecipeDetailTitleRoi720);
    const Rect detail_badge_roi = ctx.mapper->map_roi(kRecipeDetailBadgeRoi720);
    const Rect counts_roi = ctx.mapper->map_roi(kRecipeTabCountsRoi720);
    const Rect grid_area_roi = ctx.mapper->map_roi(kRecipeGridAreaRoi720);
    const Rect forbidden_fire_roi = ctx.mapper->map_roi(MobileCookingVision::kStartBtnRoi720);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Point swipe_from = ctx.mapper->map_point({Anchor::TopLeft, 263.0, 560.0});
    const Point swipe_to = ctx.mapper->map_point({Anchor::TopLeft, 263.0, 150.0});

    std::optional<int> active_tab = detect_active_cooking_tab(cur_frame.view(), *ctx.mapper);
    std::vector<int> effective_tabs = target_tabs;
    if (!active_tab.has_value() && effective_tabs.size() > 1u) {
        // 未检测到顶栏 4 类手风琴页签时避免把同一页面重复计入 4 个分类，仅扫描首个目标页签并留痕。
        effective_tabs.resize(1u);
        res.notes.push_back("未检测到顶栏 4 类菜谱页签，仅扫描当前可见页签");
    }
    std::vector<RecipeTabReading> tab_readings;
    tab_readings.reserve(effective_tabs.size());
    bool all_tabs_ended = active_tab.has_value() || target_tabs.size() == 1u;

    for (int tab_idx : effective_tabs) {
        if (ctx.should_stop()) break;
        const RecipeTabDef& tab_def = kRecipeTabs[static_cast<std::size_t>(std::clamp(tab_idx, 0, 3))];
        res.tabs_scanned.push_back(tab_def.category);

        if (active_tab.has_value() && *active_tab != tab_def.index) {
            const Point tab_pt = cooking_tab_click_point(*active_tab, tab_def.index, *ctx.mapper);
            (void)ctx.touch->click(tab_pt.x, tab_pt.y);
            ctx.clock->sleep_s(cfg.tab_settle_s);
            auto cap_t = ctx.frames->capture();
            if (!cap_t.ok() || cap_t.value.empty()) {
                res.notes.push_back("切换至「" + std::string(tab_def.label) + "」页签后截帧失败");
                all_tabs_ended = false;
                continue;
            }
            cur_frame = std::move(cap_t.value);
            active_tab = detect_active_cooking_tab(cur_frame.view(), *ctx.mapper).value_or(tab_def.index);
        }

        RecipeTabReading tab_reading{};
        tab_reading.category = tab_def.category;
        tab_reading.label = tab_def.label;

        const Rect clamped_counts = counts_roi.clamped(cur_frame.width(), cur_frame.height());
        if (!clamped_counts.empty()) {
            tab_reading.counts = parse_recipe_tab_counts_from_ocr(
                join_ocr_hits(ctx.ocr->recognize(cur_frame.view(), clamped_counts)));
        }

        for (int page = 0; page < max_pages && !ctx.should_stop(); ++page) {
            const auto cards = MobileCookingVision::detect_catalog_cards(
                cur_frame.view(), *ctx.mapper, /*include_dimmed=*/true);
            const auto padlocks = MobileCookingVision::detect_locked_padlocks(
                cur_frame.view(), *ctx.mapper);

            for (const auto& card : cards) {
                if (ctx.should_stop()) break;
                bool is_locked_card = false;
                for (const auto& pl : padlocks) {
                    if (point_in_rect(pl, card.box)) {
                        is_locked_card = true;
                        break;
                    }
                }
                if (is_locked_card || point_in_rect(card.center, forbidden_fire_roi)) {
                    continue;
                }

                // 只读点击卡片查看右侧详情，绝不点击任何开始烹饪或探索按钮。
                (void)ctx.touch->click(card.center.x, card.center.y);
                ctx.clock->sleep_s(cfg.card_tap_settle_s);
                auto cap_c = ctx.frames->capture();
                if (!cap_c.ok() || cap_c.value.empty()) {
                    ++tab_reading.missed;
                    continue;
                }
                cur_frame = std::move(cap_c.value);

                const Rect t_roi = detail_title_roi.clamped(cur_frame.width(), cur_frame.height());
                const std::string raw_title = t_roi.empty()
                                                  ? std::string()
                                                  : join_ocr_hits(ctx.ocr->recognize(cur_frame.view(), t_roi));
                const std::string dish_name = resolve_cooking_recipe_name(raw_title);
                if (dish_name.empty()) {
                    ++tab_reading.missed;
                    continue;
                }

                const Rect b_roi = detail_badge_roi.clamped(cur_frame.width(), cur_frame.height());
                const std::string badge_text = b_roi.empty()
                                                   ? std::string()
                                                   : join_ocr_hits(ctx.ocr->recognize(cur_frame.view(), b_roi));
                if (compact_ocr_text(badge_text).find("未解锁") != std::string::npos) {
                    continue;
                }

                int tier = -1;
                if (card.pending) {
                    tier = kRecipePendingProficiency;
                } else if (const auto parsed_tier = parse_recipe_proficiency_tier(badge_text);
                           parsed_tier.has_value()) {
                    tier = *parsed_tier;
                }

                const auto prev_it = tab_reading.tiers.find(dish_name);
                if (prev_it == tab_reading.tiers.end() || (prev_it->second < 0 && tier >= 0)) {
                    tab_reading.tiers[dish_name] = tier;
                }
            }

            if (page + 1 >= max_pages) {
                break;
            }
            const Image before_swipe = cur_frame.clone();
            (void)ctx.touch->swipe(swipe_from.x, swipe_from.y, swipe_to.x, swipe_to.y, 350);
            ctx.clock->sleep_s(cfg.scroll_settle_s);
            auto cap_n = ctx.frames->capture();
            if (!cap_n.ok() || cap_n.value.empty()) {
                break;
            }
            const int step = std::max(4, static_cast<int>(std::lround(10.0 * s)));
            const double diff = region_mean_bgr_diff(before_swipe.view(), cap_n.value.view(), grid_area_roi, step);
            cur_frame = std::move(cap_n.value);
            if (diff < kRecipeGridStationaryDiffMax) {
                tab_reading.ended = true;
                break;
            }
        }

        if (!tab_reading.ended) {
            all_tabs_ended = false;
            res.truncated = true;
        }
        int mastered_in_tab = 0;
        for (const auto& [name, tier] : tab_reading.tiers) {
            (void)name;
            if (tier >= 1) ++mastered_in_tab;
        }
        tab_reading.mastered = mastered_in_tab;
        tab_readings.push_back(std::move(tab_reading));
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.stopped = true;
        res.stop_reason = "manual_stop";
        res.message = "扫描料理菜谱已手动停止。";
        return res;
    }

    const RecipeScanChanges changes = compute_recipe_scan_changes(tab_readings, catalog.by_category);
    for (const auto& [name, tier] : changes.unlocked) {
        if (tier >= 0 && tier <= 4) {
            res.unlocked[name] = tier;
            if (tier >= 1) res.mastered.push_back(name);
            else res.pending.push_back(name);
        } else {
            res.unlocked[name] = std::nullopt;
        }
    }
    res.locked = changes.locked;
    res.notes.insert(res.notes.end(), changes.notes.begin(), changes.notes.end());
    res.complete = all_tabs_ended && !res.truncated;
    res.ok = !res.unlocked.empty() || !res.locked.empty() || res.cooking_level.has_value();
    res.stop_reason = res.ok ? (res.complete ? "scan_completed" : "partial_scan") : "no_recipes_detected";
    res.message = res.ok
                      ? ("扫描料理菜谱完成：已解锁 " + std::to_string(res.unlocked.size()) +
                         " 道（已掌握 " + std::to_string(res.mastered.size()) +
                         " / 待掌握 " + std::to_string(res.pending.size()) +
                         "），确认未解锁 " + std::to_string(res.locked.size()) + " 道。")
                      : "扫描料理菜谱未完成：未识别到任何菜谱卡片。";
    detail::emit_info(ctx, res.message);

    if (cfg.emit_metric && res.ok) {
        (void)emit_cooking_recipe_scan_result_metric(ctx, res);
    }
    return res;
}

// ============================================================================
// 3. PetitRecipeExplore 实现
// ============================================================================

const char* recipe_explore_mode_to_string(RecipeExploreMode mode) noexcept {
    switch (mode) {
    case RecipeExploreMode::Hint: return "hint";
    case RecipeExploreMode::Current: return "current";
    case RecipeExploreMode::Pending: return "pending";
    case RecipeExploreMode::Catalog: return "catalog";
    }
    return "hint";
}

std::optional<RecipeExploreMode> parse_recipe_explore_mode(std::string_view raw) {
    const std::string s = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (s == "hint") return RecipeExploreMode::Hint;
    if (s == "current") return RecipeExploreMode::Current;
    if (s == "pending") return RecipeExploreMode::Pending;
    if (s == "catalog") return RecipeExploreMode::Catalog;
    return std::nullopt;
}

int RecipeExploreConfig::effective_max_runs() const noexcept {
    const int capped = std::clamp(max_runs, 1, kRecipeExploreMaxRunsHardCap);
    if (mode == RecipeExploreMode::Current || one_dish) {
        return 1;
    }
    return capped;
}

RecipeExploreConfig RecipeExploreConfig::from_json(std::string_view json_text) {
    RecipeExploreConfig cfg{};
    const std::string trimmed = common::trim_ascii(json_text);
    if (trimmed.empty()) return cfg;
    const auto parsed = parse_json(trimmed);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "invalid_json";
        return cfg;
    }
    const auto& root = parsed.value;
    auto fail = [&](std::string reason) {
        if (cfg.valid) {
            cfg.valid = false;
            cfg.invalid_reason = std::move(reason);
        }
    };

    auto apply_fields = [&](const JsonValue& o) {
        if (const auto* v = o.find("mode"); v != nullptr) {
            if (!v->is_string()) {
                fail("invalid_mode");
            } else {
                const auto m = parse_recipe_explore_mode(v->as_string());
                if (!m.has_value()) fail("unknown_mode:" + v->as_string());
                else cfg.mode = *m;
            }
        }
        if (const auto* v = o.find("max_quality"); v != nullptr) {
            if (!v->is_string()) {
                fail("invalid_max_quality");
            } else {
                const auto q = parse_strict_cook_quality(v->as_string());
                if (!q.has_value()) fail("unknown_max_quality:" + v->as_string());
                else cfg.max_quality = *q;
            }
        }
        if (const auto* v = o.find("reserve"); v != nullptr) {
            const auto r = parse_strict_int(*v, 0, kRecipeExploreMaxReserveHardCap);
            if (!r.has_value()) fail("invalid_reserve");
            else cfg.reserve = *r;
        }
        if (const auto* v = o.find("max_runs"); v != nullptr) {
            const auto mr = parse_strict_int(*v, 1, kRecipeExploreMaxRunsHardCap);
            if (!mr.has_value()) fail("invalid_max_runs");
            else cfg.max_runs = *mr;
        }
        if (const auto* v = o.find("confirm_rare"); v != nullptr) {
            const auto b = parse_strict_bool(*v);
            if (!b.has_value()) fail("invalid_confirm_rare");
            else cfg.confirm_rare = *b;
        }
        if (const auto* v = o.find("one_dish"); v != nullptr) {
            const auto b = parse_strict_bool(*v);
            if (!b.has_value()) fail("invalid_one_dish");
            else cfg.one_dish = *b;
        }
        if (const auto* v = o.find("rescan"); v != nullptr) {
            const auto b = parse_strict_bool(*v);
            if (!b.has_value()) fail("invalid_rescan");
            else cfg.rescan = *b;
        }
        const JsonValue* crab = o.find("crab_guard_enabled");
        if (crab == nullptr) crab = o.find("crabGuardEnabled");
        if (crab != nullptr) {
            const auto b = parse_strict_bool(*crab);
            if (!b.has_value()) fail("invalid_crab_guard_enabled");
            else cfg.crab_guard_enabled = *b;
        }
        if (const auto* v = o.find("max_scroll_pages_per_tab"); v != nullptr) {
            const auto p = parse_strict_int(*v, 1, kRecipeScanMaxScrollPagesHardCap);
            if (!p.has_value()) fail("invalid_max_scroll_pages_per_tab");
            else cfg.max_scroll_pages_per_tab = *p;
        }
        if (const auto* v = o.find("target_recipe"); v != nullptr) {
            if (v->is_string()) cfg.target_recipe = resolve_cooking_recipe_name(v->as_string());
            else fail("invalid_target_recipe");
        }
        const JsonValue* ex = o.find("excluded_items");
        if (ex == nullptr) ex = o.find("excludedItems");
        if (ex != nullptr) {
            if (!ex->is_array()) {
                fail("invalid_excluded_items");
            } else {
                std::vector<std::string> raw;
                raw.reserve(ex->as_array().size());
                for (const auto& item : ex->as_array()) {
                    if (item.is_string()) raw.push_back(item.as_string());
                    else if (item.is_number()) {
                        const int id = item.as_int(0);
                        if (id > 0) raw.push_back(std::to_string(id));
                    }
                }
                cfg.excluded_items = sanitize_excluded_items(raw);
            }
        }
        if (const auto* v = o.find("emit_metric"); v != nullptr) {
            const auto b = parse_strict_bool(*v);
            if (!b.has_value()) fail("invalid_emit_metric");
            else cfg.emit_metric = *b;
        }
    };

    // 先解析顶层任务选项字段，再若携带非空 plan_json（来自菜谱工作台 CookingExplorePanel 下发）则以其覆写。
    apply_fields(root);
    if (const auto* pj = root.find("plan_json"); pj != nullptr && !pj->is_null()) {
        if (pj->is_string()) {
            const std::string inner = common::trim_ascii(pj->as_string());
            if (!inner.empty()) {
                const auto inner_parsed = parse_json(inner);
                if (!inner_parsed.ok() || !inner_parsed.value.is_object()) {
                    fail("invalid_plan_json");
                } else {
                    apply_fields(inner_parsed.value);
                }
            }
        } else if (pj->is_object()) {
            apply_fields(*pj);
        } else {
            fail("invalid_plan_json");
        }
    }

    if (cfg.mode == RecipeExploreMode::Current) {
        cfg.one_dish = true;
    }
    return cfg;
}

bool is_explore_slot_safe(MobileCookSlotRarity rarity,
                          CookMaxQuality max_quality,
                          std::optional<int> stock_count,
                          int reserve,
                          std::string* blocked_reason_out) noexcept {
    auto block = [&](const char* reason) -> bool {
        if (blocked_reason_out != nullptr) *blocked_reason_out = reason;
        return false;
    };
    // 硬红线 1：炫彩/焕彩与未知品质食材绝对禁止消耗。
    if (rarity == MobileCookSlotRarity::Radiant) return block("radiant_slot");
    if (rarity == MobileCookSlotRarity::Unknown) return block("unknown_slot");
    // 硬红线 2：严格执行品质上限。
    if (!is_slot_rarity_allowed(rarity, max_quality)) {
        switch (rarity) {
        case MobileCookSlotRarity::Gold: return block("gold_slot");
        case MobileCookSlotRarity::Purple: return block("purple_slot");
        case MobileCookSlotRarity::Blue: return block("blue_slot");
        default: return block("unknown_slot");
        }
    }
    // 硬红线 3：保留件数守卫（reserve > 0 时必须正向确认库存 > reserve，未读出数量按 fail-closed 拦截）。
    if (reserve > 0) {
        if (!stock_count.has_value()) return block("reserve_unreadable");
        if (*stock_count <= reserve) return block("reserve_guard");
    }
    return true;
}

bool can_confirm_explore_modal(CookConfirmModalKind kind,
                               CookMaxQuality max_quality,
                               bool confirm_rare,
                               std::string* deny_reason_out) noexcept {
    auto deny = [&](const char* reason) -> bool {
        if (deny_reason_out != nullptr) *deny_reason_out = reason;
        return false;
    };
    // 绝对不可突破红线：无论 confirm_rare 与 max_quality 如何设置，炫彩生物与未知弹窗永禁自动确认。
    if (kind == CookConfirmModalKind::RadiantCreature) {
        return deny("radiant_confirm_modal");
    }
    if (kind == CookConfirmModalKind::Unknown) {
        return deny("unknown_confirm_modal");
    }
    if (!confirm_rare) {
        return deny("confirm_rare_disabled");
    }
    if (max_quality != CookMaxQuality::Purple && max_quality != CookMaxQuality::Gold) {
        return deny("quality_cap_blocks_confirm");
    }
    return true;
}

JsonValue build_recipe_explore_hint_json(const RecipeExploreResult& result) {
    JsonValue obj = JsonValue::object();
    obj.set("schema_version", kCookingScanExploreSchemaVersion);
    obj.set("task", "PetitRecipeExplore");
    obj.set("phase", std::string(kRecipeExploreHintPhase));
    obj.set("mode", std::string(recipe_explore_mode_to_string(result.mode)));
    obj.set("max_quality", std::string(cook_max_quality_to_string(result.max_quality)));
    obj.set("reserve", std::max(0, result.reserve));
    obj.set("confirm_rare", result.confirm_rare);
    obj.set("zero_consumption", result.zero_consumption);
    obj.set("total_hints", static_cast<int>(result.hints.size()));

    JsonValue arr = JsonValue::array();
    for (const auto& h : result.hints) {
        JsonValue ho = JsonValue::object();
        ho.set("recipe_id", h.recipe_id);
        ho.set("recipe_name", h.recipe_name);
        ho.set("appliance", h.appliance);
        ho.set("category", h.category);
        ho.set("quality", h.quality);
        ho.set("status", h.status);
        ho.set("explorable", h.explorable);
        ho.set("note", h.note);

        JsonValue slots = JsonValue::array();
        for (const auto& s : h.recommended_slots) slots.push_back(s);
        ho.set("recommended_slots", std::move(slots));

        JsonValue blocked = JsonValue::array();
        for (const auto& b : h.missing_or_blocked) blocked.push_back(b);
        ho.set("missing_or_blocked", std::move(blocked));

        arr.push_back(std::move(ho));
    }
    obj.set("hints", std::move(arr));
    return obj;
}

bool emit_recipe_explore_hint_metric(TaskContext& ctx, const RecipeExploreResult& result) {
    if (!ctx.log) return false;
    detail::emit_metric_json(ctx, build_recipe_explore_hint_json(result));
    return true;
}

namespace {

enum class SingleExploreStatus {
    Explored,
    AlreadyLearned,
    InsufficientOrNotReady,
    SafetyBlocked,
    HardSafetyStop,
    StoppedOrError,
};

struct SingleExploreOutcome {
    SingleExploreStatus status = SingleExploreStatus::InsufficientOrNotReady;
    std::string reason;
    bool fired_cook = false;
};

SingleExploreOutcome execute_single_dish_explore(TaskContext& ctx,
                                                 const RecipeExploreConfig& cfg,
                                                 const MobileCookingVision& vision,
                                                 const BackpackItemRecognizer* bp,
                                                 const ImageView& initial_frame,
                                                 const std::string& dish_label) {
    SingleExploreOutcome out{};
    const auto explore_btn = vision.detect_explore_button(initial_frame, *ctx.mapper);
    const auto start_btn = vision.detect_cook_button(initial_frame, *ctx.mapper);

    // 已经学会的菜谱不再显示「探索菜肴」，而是直接显示「开始烹饪」或「食材不足」。
    if (!explore_btn.has_value()) {
        if (start_btn.has_value()) {
            out.status = SingleExploreStatus::AlreadyLearned;
            out.reason = "already_learned";
            return out;
        }
        out.status = SingleExploreStatus::InsufficientOrNotReady;
        out.reason = "explore_button_not_found";
        return out;
    }

    const bool effective_crab_guard =
        cfg.crab_guard_enabled &&
        (dish_label.empty() || !recipe_explicitly_uses_crab(dish_label, ctx.resolver));

    // 1. 进入探索页前，先核验当前画面可见的右侧食材槽位安全（如有槽位且超限/炫彩/禁用则直接拦截，零触控）。
    const auto pre_slots = MobileCookingVision::inspect_slots(
        initial_frame, *ctx.mapper, cfg.max_quality, std::nullopt, bp, effective_crab_guard, cfg.excluded_items);
    if (!pre_slots.slots.empty() && !pre_slots.allowed) {
        out.reason = pre_slots.blocked_reason;
        out.status = (pre_slots.blocked_reason == "radiant_slot" ||
                      pre_slots.blocked_reason == "excluded_item_model_unavailable")
                         ? SingleExploreStatus::HardSafetyStop
                         : SingleExploreStatus::SafetyBlocked;
        return out;
    }

    // 2. 点击「探索菜肴」进入该菜专属探索页（或直接触发探索烹饪）。
    if (!ctx.touch->click(explore_btn->click_pt.x, explore_btn->click_pt.y)) {
        out.status = SingleExploreStatus::StoppedOrError;
        out.reason = "touch_failed";
        return out;
    }
    ctx.clock->sleep_s(cfg.settle_s);
    if (ctx.should_stop()) {
        out.status = SingleExploreStatus::StoppedOrError;
        out.reason = "manual_stop";
        return out;
    }

    auto cap1 = ctx.frames->capture();
    if (!cap1.ok() || cap1.value.empty()) {
        out.status = SingleExploreStatus::StoppedOrError;
        out.reason = "capture_failed";
        return out;
    }
    Image work_frame = std::move(cap1.value);

    // 3. 若点开后先看到二次探索页（带「开始烹饪」与右侧槽位），再次执行严格槽位品质 + 保留件数护栏核验。
    if (const auto page_cook_btn = vision.detect_cook_button(work_frame.view(), *ctx.mapper);
        page_cook_btn.has_value()) {
        if (!page_cook_btn->enabled) {
            out.status = SingleExploreStatus::InsufficientOrNotReady;
            out.reason = "ingredients_exhausted";
            return out;
        }
        const auto page_slots = MobileCookingVision::inspect_slots(
            work_frame.view(), *ctx.mapper, cfg.max_quality, page_cook_btn, bp,
            effective_crab_guard, cfg.excluded_items);
        if (!page_slots.allowed) {
            out.reason = page_slots.blocked_reason;
            out.status = (page_slots.blocked_reason == "radiant_slot" ||
                          page_slots.blocked_reason == "excluded_item_model_unavailable")
                             ? SingleExploreStatus::HardSafetyStop
                             : SingleExploreStatus::SafetyBlocked;
            return out;
        }
        // 核验实际装入灶台槽位的食材保留件数护栏（fail-closed：抽屉未展开、未见已选角标、
        // 任一已选格位余量不足/数量未读清、或已核验选中格数少于右侧已装槽数，一律阻断开火）。
        if (cfg.reserve > 0) {
            const auto picker_cells = scan_value_cook_picker_page(ctx, work_frame.view(), *ctx.mapper, bp);
            if (picker_cells.empty()) {
                out.status = SingleExploreStatus::SafetyBlocked;
                out.reason = "reserve_unreadable";
                return out;
            }
            std::vector<const ValueCookPickerCell*> selected_cells;
            selected_cells.reserve(picker_cells.size());
            for (const auto& cell : picker_cells) {
                if (cell.has_minus_badge) {
                    selected_cells.push_back(&cell);
                }
            }
            if (selected_cells.empty()) {
                out.status = SingleExploreStatus::SafetyBlocked;
                out.reason = "reserve_unreadable";
                return out;
            }
            for (const auto* cell : selected_cells) {
                std::string reason;
                if (!is_explore_slot_safe(cell->rarity, cfg.max_quality, cell->count, cfg.reserve, &reason)) {
                    out.status = (reason == "radiant_slot")
                                     ? SingleExploreStatus::HardSafetyStop
                                     : SingleExploreStatus::SafetyBlocked;
                    out.reason = reason;
                    return out;
                }
            }
            if (selected_cells.size() < page_slots.slots.size()) {
                out.status = SingleExploreStatus::SafetyBlocked;
                out.reason = "reserve_unreadable";
                return out;
            }
        }
        if (!ctx.touch->click(page_cook_btn->click_pt.x, page_cook_btn->click_pt.y)) {
            out.status = SingleExploreStatus::StoppedOrError;
            out.reason = "touch_failed";
            return out;
        }
        ctx.clock->sleep_s(cfg.settle_s);
        if (auto after_fire = ctx.frames->capture(); after_fire.ok() && !after_fire.value.empty()) {
            work_frame = std::move(after_fire.value);
        }
    }

    // 4. 监视确认弹窗（严防炫彩与未知弹窗）+ 跳过动画 + 结算确认。
    const double deadline = ctx.clock->now_s() + std::max(0.5, cfg.round_timeout_s);
    bool confirmed_hq = false;
    while (!ctx.should_stop() && ctx.clock->now_s() <= deadline) {
        if (const auto hq = vision.detect_high_quality_warning(
                work_frame.view(), *ctx.mapper, /*allow_structural_fallback=*/true, ctx.ocr);
            hq.has_value()) {
            std::string deny_reason;
            if (!can_confirm_explore_modal(hq->kind, cfg.max_quality, cfg.confirm_rare, &deny_reason)) {
                (void)ctx.touch->click(hq->cancel_pt.x, hq->cancel_pt.y);
                ctx.clock->sleep_s(cfg.settle_s);
                out.reason = deny_reason;
                out.status = (hq->kind == CookConfirmModalKind::RadiantCreature ||
                              hq->kind == CookConfirmModalKind::Unknown)
                                 ? SingleExploreStatus::HardSafetyStop
                                 : SingleExploreStatus::SafetyBlocked;
                return out;
            }
            if (!confirmed_hq) {
                if (!ctx.touch->click(hq->confirm_pt.x, hq->confirm_pt.y)) {
                    out.status = SingleExploreStatus::StoppedOrError;
                    out.reason = "touch_failed";
                    return out;
                }
                confirmed_hq = true;
                // 确认高品质弹窗即已触发实际开火消耗，同步置位防止后续超时误报 zero_consumption=true。
                out.fired_cook = true;
                ctx.clock->sleep_s(cfg.settle_s);
            }
        } else if (const auto skip = vision.detect_skip(work_frame.view(), *ctx.mapper); skip.has_value()) {
            out.fired_cook = true;
            (void)ctx.touch->click(skip->click_pt.x, skip->click_pt.y);
            ctx.clock->sleep_s(cfg.poll_s);
        } else if (const auto reward = vision.detect_reward(work_frame.view(), *ctx.mapper); reward.has_value()) {
            out.fired_cook = true;
            (void)ctx.touch->click(reward->click_pt.x, reward->click_pt.y);
            ctx.clock->sleep_s(cfg.settle_s);
            out.status = SingleExploreStatus::Explored;
            out.reason = "explored";
            return out;
        } else if (const auto showcase = vision.detect_showcase(work_frame.view(), *ctx.mapper);
                   showcase.has_value()) {
            out.fired_cook = true;
            (void)ctx.touch->click(showcase->click_pt.x, showcase->click_pt.y);
            ctx.clock->sleep_s(cfg.settle_s);
            out.status = SingleExploreStatus::Explored;
            out.reason = "explored";
            return out;
        } else {
            ctx.clock->sleep_s(cfg.poll_s);
        }

        if (ctx.should_stop() || ctx.clock->now_s() > deadline) break;
        auto next_cap = ctx.frames->capture();
        if (!next_cap.ok() || next_cap.value.empty()) {
            out.status = SingleExploreStatus::StoppedOrError;
            out.reason = "capture_failed";
            return out;
        }
        work_frame = std::move(next_cap.value);
    }

    if (ctx.should_stop()) {
        out.status = SingleExploreStatus::StoppedOrError;
        out.reason = "manual_stop";
        return out;
    }
    out.status = out.fired_cook ? SingleExploreStatus::Explored : SingleExploreStatus::InsufficientOrNotReady;
    out.reason = out.fired_cook ? "explored_timeout_settled" : "round_timeout";
    return out;
}

} // namespace

RecipeExploreResult run_recipe_explore(
    TaskContext& ctx,
    const RecipeExploreConfig& cfg,
    const MobileCookingVision* vision_override,
    const BackpackItemRecognizer* recognizer_override) {
    RecipeExploreResult res{};
    res.mode = cfg.mode;
    res.max_quality = cfg.max_quality;
    res.reserve = std::max(0, cfg.reserve);
    res.confirm_rare = cfg.confirm_rare;
    res.zero_consumption = true;

    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "菜谱探索未启动：配置非法（" + cfg.invalid_reason + "）。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.stopped = true;
        res.stop_reason = "manual_stop";
        res.message = "菜谱探索已停止。";
        return res;
    }

    const BackpackItemRecognizer* bp = recognizer_override;
    if (bp == nullptr && ctx.coastal_ai != nullptr) {
        bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    }

    const OfflineRecipeCatalog catalog = load_offline_recipe_catalog(ctx.resolver);

    // ---- 模式 A：hint（严格零消耗、零烹饪点击，仅分析并发射 recipe_explore_hint） ----
    if (cfg.mode == RecipeExploreMode::Hint) {
        std::string focused_name = cfg.target_recipe;
        std::string focused_status = "pending";

        if (ctx.frames != nullptr && ctx.mapper != nullptr) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "菜谱探索提示模式失败：截帧失败。";
                detail::emit_err(ctx, res.message);
                return res;
            }
            const ImageView fv = cap.value.view();
            if (focused_name.empty() && ctx.ocr != nullptr) {
                const Rect t_roi = ctx.mapper->map_roi(kRecipeDetailTitleRoi720)
                                       .clamped(fv.width(), fv.height());
                if (!t_roi.empty()) {
                    focused_name = resolve_cooking_recipe_name(join_ocr_hits(ctx.ocr->recognize(fv, t_roi)));
                }
            }
            if (ctx.ocr != nullptr) {
                const Rect b_roi = ctx.mapper->map_roi(kRecipeDetailBadgeRoi720)
                                       .clamped(fv.width(), fv.height());
                if (!b_roi.empty()) {
                    const std::string badge = join_ocr_hits(ctx.ocr->recognize(fv, b_roi));
                    if (const auto tier = parse_recipe_proficiency_tier(badge); tier.has_value()) {
                        focused_status = (*tier >= 1) ? "already_learned" : "pending";
                    }
                }
            }
            if (vision_override != nullptr) {
                if (vision_override->detect_explore_button(fv, *ctx.mapper).has_value()) {
                    focused_status = "pending";
                } else if (vision_override->detect_cook_button(fv, *ctx.mapper).has_value()) {
                    focused_status = "already_learned";
                }
            }
        }

        std::set<std::string> emitted_ids;
        const int hint_cap = cfg.effective_max_runs();
        if (!focused_name.empty()) {
            if (const auto* rec = catalog.find(focused_name); rec != nullptr) {
                res.hints.push_back(build_hint_for_recipe(*rec, cfg, focused_status));
                emitted_ids.insert(rec->id);
            } else {
                RecipeExploreHintItem generic{};
                generic.recipe_id = focused_name;
                generic.recipe_name = focused_name;
                generic.status = focused_status;
                generic.explorable = (focused_status != "already_learned");
                generic.note = "已识别当前界面菜谱（离线目录未收录其槽位明细，hint 模式未消耗任何食材）。";
                res.hints.push_back(std::move(generic));
                emitted_ids.insert(focused_name);
            }
        }

        if (static_cast<int>(res.hints.size()) < hint_cap && cfg.target_recipe.empty()) {
            for (const auto& rec : catalog.recipes) {
                if (static_cast<int>(res.hints.size()) >= hint_cap) break;
                if (rec.category == "miracle" || rec.category == "mysterious") continue;
                if (!emitted_ids.insert(rec.id).second) continue;
                res.hints.push_back(build_hint_for_recipe(rec, cfg, "pending"));
            }
        }

        res.ok = true;
        res.zero_consumption = true;
        res.stop_reason = "hint_emitted";
        res.message = "菜谱探索提示已生成（零消耗）：共输出 " + std::to_string(res.hints.size()) + " 条配方提示。";
        detail::emit_info(ctx, res.message);
        if (cfg.emit_metric) {
            (void)emit_recipe_explore_hint_metric(ctx, res);
        }
        return res;
    }

    // ---- 模式 B：current / pending / catalog 执行探索（严格安全护栏） ----
    if (!cfg.excluded_items.empty() &&
        (bp == nullptr || !bp->ready() || !bp->bank_ready() || !bp->bank().has_catalog() || bp->circuit_open())) {
        res.ok = false;
        res.stop_reason = "excluded_item_model_unavailable";
        res.message = "已配置禁用物品但物品识别模型未就绪/已熔断，为防止误耗已停止菜谱探索。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.ok = false;
        res.stop_reason = "missing_context";
        res.message = "菜谱探索启动失败：缺少截帧、触控、时钟或坐标映射上下文。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    MobileCookingVision owned_vision;
    const MobileCookingVision* vision_ptr = vision_override;
    if (vision_ptr == nullptr) {
        if (ctx.resolver != nullptr) {
            (void)owned_vision.load_from_resolver(*ctx.resolver);
        }
        vision_ptr = &owned_vision;
    }
    const MobileCookingVision& vision = *vision_ptr;

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok() || cap0.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "菜谱探索失败：初始截帧失败。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    Image cur_frame = std::move(cap0.value);

    const auto read_focused_dish_name = [&](const ImageView& fv) -> std::string {
        if (ctx.ocr == nullptr) return cfg.target_recipe;
        const Rect t_roi = ctx.mapper->map_roi(kRecipeDetailTitleRoi720).clamped(fv.width(), fv.height());
        if (t_roi.empty()) return cfg.target_recipe;
        const std::string name = resolve_cooking_recipe_name(join_ocr_hits(ctx.ocr->recognize(fv, t_roi)));
        return name.empty() ? cfg.target_recipe : name;
    };

    // 模式 current（或 one_dish）：仅尝试当前选中的这一道菜。
    if (cfg.mode == RecipeExploreMode::Current || cfg.one_dish) {
        const std::string dish = read_focused_dish_name(cur_frame.view());
        res.runs_attempted = 1;
        const auto outcome = execute_single_dish_explore(ctx, cfg, vision, bp, cur_frame.view(), dish);
        if (outcome.fired_cook) res.zero_consumption = false;
        switch (outcome.status) {
        case SingleExploreStatus::Explored:
            res.ok = true;
            res.explored_count = 1;
            if (!dish.empty()) res.explored_recipes.push_back(dish);
            res.stop_reason = "explored";
            res.message = "当前菜谱探索完成" + (dish.empty() ? std::string() : ("：「" + dish + "」")) + "。";
            break;
        case SingleExploreStatus::AlreadyLearned:
            res.ok = true;
            res.already_learned_count = 1;
            res.stop_reason = "already_learned";
            res.message = "当前菜谱已掌握，无需消耗食材探索。";
            break;
        case SingleExploreStatus::SafetyBlocked:
        case SingleExploreStatus::HardSafetyStop:
            res.ok = false;
            res.safety_blocks = 1;
            res.stop_reason = outcome.reason;
            res.message = "菜谱探索已安全拦截（" + outcome.reason + "），未消耗受保护食材。";
            break;
        case SingleExploreStatus::InsufficientOrNotReady:
            res.ok = false;
            res.skipped_count = 1;
            res.stop_reason = outcome.reason;
            res.message = "当前菜谱未找到可执行探索入口（" + outcome.reason + "）。";
            break;
        case SingleExploreStatus::StoppedOrError:
            res.ok = false;
            res.stopped = (outcome.reason == "manual_stop");
            res.stop_reason = outcome.reason;
            res.message = "菜谱探索中断（" + outcome.reason + "）。";
            break;
        }
        detail::emit_info(ctx, res.message);
        return res;
    }

    // 模式 pending / catalog：遍历菜谱目录页签与卡片，受 max_runs 与 max_scroll_pages_per_tab 约束。
    const int max_runs = cfg.effective_max_runs();
    const int max_pages = std::clamp(cfg.max_scroll_pages_per_tab, 1, kRecipeScanMaxScrollPagesHardCap);
    const Rect grid_area_roi = ctx.mapper->map_roi(kRecipeGridAreaRoi720);
    const Rect forbidden_fire_roi = ctx.mapper->map_roi(MobileCookingVision::kStartBtnRoi720);
    const Point swipe_from = ctx.mapper->map_point({Anchor::TopLeft, 263.0, 560.0});
    const Point swipe_to = ctx.mapper->map_point({Anchor::TopLeft, 263.0, 150.0});
    const double s = std::max(0.25, ctx.mapper->scale());

    std::optional<int> active_tab = detect_active_cooking_tab(cur_frame.view(), *ctx.mapper);
    std::vector<int> tab_order;
    if (!active_tab.has_value()) {
        tab_order = {0};
    } else if (!cfg.rescan) {
        for (int off = 0; off < 4; ++off) {
            tab_order.push_back((*active_tab + off) % 4);
        }
    } else {
        tab_order = {0, 1, 2, 3};
    }

    std::set<std::string> visited_dishes;
    bool hard_stopped = false;

    for (int tab_idx : tab_order) {
        if (ctx.should_stop() || hard_stopped || res.runs_attempted >= max_runs) break;
        if (active_tab.has_value() && *active_tab != tab_idx) {
            const Point tab_pt = cooking_tab_click_point(*active_tab, tab_idx, *ctx.mapper);
            (void)ctx.touch->click(tab_pt.x, tab_pt.y);
            ctx.clock->sleep_s(cfg.settle_s);
            auto cap_t = ctx.frames->capture();
            if (!cap_t.ok() || cap_t.value.empty()) {
                res.stop_reason = "capture_failed";
                hard_stopped = true;
                break;
            }
            cur_frame = std::move(cap_t.value);
            active_tab = detect_active_cooking_tab(cur_frame.view(), *ctx.mapper).value_or(tab_idx);
        }

        for (int page = 0; page < max_pages && !ctx.should_stop() && !hard_stopped &&
                           res.runs_attempted < max_runs;
             ++page) {
            const bool include_dimmed = (cfg.mode == RecipeExploreMode::Catalog);
            const auto cards = MobileCookingVision::detect_catalog_cards(
                cur_frame.view(), *ctx.mapper, include_dimmed);
            const auto padlocks = MobileCookingVision::detect_locked_padlocks(
                cur_frame.view(), *ctx.mapper);

            for (const auto& card : cards) {
                if (ctx.should_stop() || hard_stopped || res.runs_attempted >= max_runs) break;
                if (cfg.mode == RecipeExploreMode::Pending && !card.pending) continue;
                bool is_locked = false;
                for (const auto& pl : padlocks) {
                    if (point_in_rect(pl, card.box)) {
                        is_locked = true;
                        break;
                    }
                }
                if (is_locked || point_in_rect(card.center, forbidden_fire_roi)) continue;

                (void)ctx.touch->click(card.center.x, card.center.y);
                ctx.clock->sleep_s(cfg.settle_s);
                auto cap_c = ctx.frames->capture();
                if (!cap_c.ok() || cap_c.value.empty()) {
                    res.stop_reason = "capture_failed";
                    hard_stopped = true;
                    break;
                }
                cur_frame = std::move(cap_c.value);

                const std::string dish = read_focused_dish_name(cur_frame.view());
                if (!dish.empty() && !visited_dishes.insert(dish).second) {
                    continue;
                }

                ++res.runs_attempted;
                const auto outcome = execute_single_dish_explore(ctx, cfg, vision, bp, cur_frame.view(), dish);
                if (outcome.fired_cook) res.zero_consumption = false;

                if (outcome.status == SingleExploreStatus::Explored) {
                    ++res.explored_count;
                    if (!dish.empty()) res.explored_recipes.push_back(dish);
                } else if (outcome.status == SingleExploreStatus::AlreadyLearned) {
                    ++res.already_learned_count;
                } else if (outcome.status == SingleExploreStatus::SafetyBlocked) {
                    ++res.safety_blocks;
                    ++res.skipped_count;
                    detail::emit_warn(ctx, "跳过菜谱「" + dish + "」：触发安全护栏（" + outcome.reason + "）。");
                } else if (outcome.status == SingleExploreStatus::HardSafetyStop) {
                    ++res.safety_blocks;
                    res.ok = false;
                    res.stop_reason = outcome.reason;
                    res.message = "菜谱探索命中硬安全红线（" + outcome.reason + "），已立即停机。";
                    detail::emit_err(ctx, res.message);
                    hard_stopped = true;
                    break;
                } else if (outcome.status == SingleExploreStatus::StoppedOrError) {
                    res.ok = false;
                    res.stopped = (outcome.reason == "manual_stop");
                    res.stop_reason = outcome.reason;
                    hard_stopped = true;
                    break;
                } else {
                    ++res.skipped_count;
                }

                if (auto after_cap = ctx.frames->capture(); after_cap.ok() && !after_cap.value.empty()) {
                    cur_frame = std::move(after_cap.value);
                }
            }

            if (hard_stopped || res.runs_attempted >= max_runs || page + 1 >= max_pages) {
                break;
            }
            const Image before_swipe = cur_frame.clone();
            (void)ctx.touch->swipe(swipe_from.x, swipe_from.y, swipe_to.x, swipe_to.y, 350);
            ctx.clock->sleep_s(cfg.settle_s);
            auto cap_n = ctx.frames->capture();
            if (!cap_n.ok() || cap_n.value.empty()) {
                break;
            }
            const int step = std::max(4, static_cast<int>(std::lround(10.0 * s)));
            const double diff = region_mean_bgr_diff(before_swipe.view(), cap_n.value.view(), grid_area_roi, step);
            cur_frame = std::move(cap_n.value);
            if (diff < kRecipeGridStationaryDiffMax) {
                break;
            }
        }
    }

    if (hard_stopped) {
        if (res.message.empty()) {
            res.message = "菜谱探索中止（" + res.stop_reason + "）。";
        }
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.stopped = true;
        res.stop_reason = "manual_stop";
        res.message = "菜谱探索已手动停止。";
        return res;
    }

    res.ok = true;
    res.stop_reason = (res.runs_attempted >= max_runs) ? "max_runs_reached" : "catalog_completed";
    res.message = "菜谱探索完成：尝试 " + std::to_string(res.runs_attempted) +
                  " 道，成功解锁 " + std::to_string(res.explored_count) +
                  " 道，已掌握 " + std::to_string(res.already_learned_count) +
                  " 道，安全跳过 " + std::to_string(res.safety_blocks) + " 道。";
    detail::emit_info(ctx, res.message);
    return res;
}

} // namespace petit
