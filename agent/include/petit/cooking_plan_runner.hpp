#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/cooking_task.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"

namespace petit {

struct PlanIngredientReq {
    std::string name;
    int count = 1;
};

struct CookingPlanEntry {
    std::string recipe_id;
    std::string recipe_name;
    int target_count = 0; // 0 表示不限/跳过
    bool mastered = false;
    std::vector<PlanIngredientReq> ingredients;
};

struct CookingPlanSpec {
    std::vector<CookingPlanEntry> entries;
    bool fallback_to_selected = true;
    bool explore_unmastered = false;
};

struct CookingInventorySnapshot {
    std::map<std::string, int> ingredient_counts;
    std::map<std::string, int> proficiency_levels;
    std::vector<std::string> unmastered_recipes;
    bool recognized = false;
};

struct CookingPlanStepChoice {
    std::string recipe_id;
    std::string recipe_name;
    int batch_count = 0;
    bool is_unmastered_explore = false;
};

struct CookingPlanRunResult {
    bool ok = true;
    bool used_fallback = false;
    int recipes_attempted = 0;
    int dishes_completed = 0;
    std::string stop_reason;
    std::string message;
};

// 解析 Cooking_Plan JSON 字符串（空串返回空计划）。
Result<CookingPlanSpec> parse_cooking_plan_json(std::string_view json_text);

// 从 OCR 文本行解析食材库存数量（支持 "番茄 x12" / "番茄 12" / "12/99" 等常见格式）。
std::map<std::string, int> parse_inventory_counts_from_texts(const std::vector<std::string>& lines);

// 从 OCR 文本行解析熟练度与未熟练菜谱列表。
void parse_proficiency_from_texts(const std::vector<std::string>& lines,
                                  std::map<std::string, int>& proficiency_out,
                                  std::vector<std::string>& unmastered_out);

// 通过当前画面 OCR 识别食材库存与菜谱熟练度（无 OCR 或非烹饪界面时优雅降级返回 recognized=false）。
CookingInventorySnapshot recognize_inventory_and_proficiency(TaskContext& ctx,
                                                           const ImageView& frame_bgr);

// 根据计划、库存与已完成计数，挑选下一道可执行菜谱。
std::optional<CookingPlanStepChoice> select_next_planned_recipe(
    const CookingPlanSpec& spec,
    const CookingInventorySnapshot& inventory,
    const std::map<std::string, int>& cooked_counts);

// 执行多菜谱烹饪计划；识别/切菜失败时按 fallback_to_selected 决定是否回退到当前选中菜谱。
CookingPlanRunResult run_cooking_plan(TaskContext& ctx,
                                      const CookingPlanSpec& spec,
                                      const AutoCookTaskConfig& base_cfg,
                                      const MobileCookingVision* vision_override = nullptr);

} // namespace petit
