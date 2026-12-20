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
        const JsonValue* arr = root.find("entries");
        if (!arr) arr = root.find("recipes");
        if (arr && arr->is_array()) {
            for (const auto& item : arr->as_array()) {
                if (!item.is_object()) continue;
                CookingPlanEntry e{};
                if (const auto* id = item.find("recipe_id"); id) e.recipe_id = id->as_string();
                if (const auto* nm = item.find("recipe_name"); nm) e.recipe_name = nm->as_string();
                if (e.recipe_name.empty()) {
                    if (const auto* nm2 = item.find("name"); nm2) e.recipe_name = nm2->as_string();
                }
                if (e.recipe_id.empty()) e.recipe_id = e.recipe_name;
                if (const auto* tc = item.find("target_count"); tc) e.target_count = static_cast<int>(tc->as_int(0));
                if (e.target_count == 0) {
                    if (const auto* c2 = item.find("count"); c2) e.target_count = static_cast<int>(c2->as_int(0));
                }
                if (const auto* m = item.find("mastered"); m && m->is_bool()) e.mastered = m->as_bool(false);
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
        if (!step_res.ok) {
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
