#include "petit/cooking_plan_runner.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

constexpr RoiSpec kRecipeListRoi720{Anchor::TopLeft, 48.0, 128.0, 380.0, 520.0};
constexpr RoiSpec kIngredientStockRoi720{Anchor::TopRight, -460.0, 140.0, 420.0, 460.0};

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
    read_count_field("target_count");
    read_count_field("portions");
    read_count_field("rounds");
    read_count_field("count");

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
    } else if (const auto* cg2 = root.find("crabGuardEnabled"); cg2 && cg2->is_bool()) {
        spec.crab_guard_enabled = cg2->as_bool(true);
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
    const std::map<std::string, int>& cooked_counts,
    const std::set<std::string>& skipped_recipes) {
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
            if (!unmastered || !has_enough_ingredients(e, inventory)) continue;
            const int batch = max_batches_for_entry(e, inventory, rem);
            if (batch > 0) {
                return CookingPlanStepChoice{e.recipe_id, e.recipe_name, batch, true};
            }
        }
    }

    // 2. 按计划顺序挑选下一道尚未完成且库存充足的菜谱。
    for (const auto& e : spec.entries) {
        const int rem = remaining_for(e);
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
    std::set<std::string> skipped_recipes;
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
        const auto choice = select_next_planned_recipe(spec, inv, cooked_counts, skipped_recipes);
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

        // P1-01：计划步进显式设定 max_rounds 并清空 recipe，防止被 base_cfg 覆盖或重复切菜。
        AutoCookTaskConfig step_cfg = base_cfg;
        step_cfg.use_custom_rounds = false;
        step_cfg.max_rounds = choice->batch_count;
        step_cfg.has_explicit_max_rounds = true;
        step_cfg.recipe.clear();

        const AutoCookTaskResult step_res = run_auto_cook_task(ctx, step_cfg, vision_override);
        ++out.recipes_attempted;

        // 仅按真实产出累加 cooked_counts 与消耗账本，绝不以 std::max(1, ...) 假记完成。
        const int actual_dishes = std::max(0, step_res.dishes_completed);
        if (actual_dishes > 0) {
            out.dishes_completed += actual_dishes;
            cooked_counts[choice->recipe_id] += actual_dishes;
            out.cooked_counts[choice->recipe_id] += actual_dishes;
            for (const auto& entry : spec.entries) {
                if (entry.recipe_id == choice->recipe_id) {
                    for (const auto& req : entry.ingredients) {
                        if (!req.name.empty() && req.count > 0) {
                            out.consumed_ingredients[req.name] += req.count * actual_dishes;
                        }
                    }
                    break;
                }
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
            if (++consecutive_quality_blocks >= kCookQualityBlockLimit) {
                out.ok = true;
                out.stop_reason = step_res.stop_reason;
                out.message = "连续 3 道菜触发品质上限保护，结束烹饪计划";
                return out;
            }
            continue;
        }
        consecutive_quality_blocks = 0;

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
        if (step_res.stop_reason == "backpack_full" ||
            step_res.stop_reason == "daily_proficiency_full") {
            out.ok = step_res.ok;
            out.stop_reason = step_res.stop_reason;
            out.message = step_res.message;
            return out;
        }
        if (step_res.stop_reason == "ingredients_exhausted") {
            skipped_recipes.insert(choice->recipe_id);
        }
    }

    out.stop_reason = ctx.should_stop() ? "manual_stop" : "plan_completed";
    out.message = "烹饪计划执行结束";
    return out;
}

AutoCookingActionResult run_auto_cooking_action(TaskContext& ctx,
                                                std::string_view action_param_json,
                                                const MobileCookingVision* vision_override) {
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
    if (pi_crab_guard.has_value()) {
        spec.crab_guard_enabled = *pi_crab_guard;
    }

    const CookingPlanRunResult pr = run_cooking_plan(ctx, spec, base_cfg, vision_override);
    AutoCookingActionResult out{};
    out.ok = pr.ok;
    out.used_plan_runner = true;
    out.used_fallback = pr.used_fallback;
    out.recipes_attempted = pr.recipes_attempted;
    out.rounds_completed = pr.dishes_completed;
    out.dishes_completed = pr.dishes_completed;
    out.cooked_counts = pr.cooked_counts;
    out.consumed_ingredients = pr.consumed_ingredients;
    out.stop_reason = pr.stop_reason;
    out.message = pr.message;
    return out;
}

} // namespace petit
