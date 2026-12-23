#pragma once

// 体力食物全自动补给链（上游 PR #933）：
// 1) 格伦商店批量采购肉类 + 鸡蛋（默认 shop_loops=10，约 100 份）
// 2) 室内检测并退至室外空地
// 3) 从背包部署便携厨具（带 RAII 必然回收护栏）
// 4) 自动选中目标菜谱（默认「肉饼蒸蛋」，品质上限 blue）并烹饪
// 5) 无论烹饪成功/失败/中断，必定收回便携厨具
// 6) 可选快捷进食 + 自动返回海边继续巡逻钓鱼

#include <functional>
#include <string>
#include <string_view>

#include "petit/cooking_task.hpp"
#include "petit/portable_appliance.hpp"
#include "petit/tasks.hpp"

namespace petit {

struct StaminaResupplyConfig {
    std::string recipe = "肉饼蒸蛋";
    std::string shop_items = "肉类,鸡蛋";
    bool has_explicit_recipe = false;
    bool has_explicit_shop_items = false;
    int shop_loops = 10;              // [1, 50]
    std::string max_quality = "blue"; // "normal" | "blue" | "purple" | "gold"
    int cook_max_rounds = 20;         // [1, 200]
    bool buy_ingredients = true;
    bool deploy_appliance = true;
    bool quick_eat_after = false;
    bool return_to_coast = false;
    ApplianceKind appliance_kind = ApplianceKind::Any;

    static StaminaResupplyConfig from_json(std::string_view json_text);
};

struct StaminaResupplyHooks {
    std::function<Result<int>(TaskContext&, const StaminaResupplyConfig&)> buy_ingredients_fn;
    std::function<Result<bool>(TaskContext&)> ensure_outdoors_fn;
    std::function<PortableApplianceResult(TaskContext&, const PortableApplianceConfig&)> deploy_fn;
    std::function<AutoCookTaskResult(TaskContext&, const AutoCookTaskConfig&)> cook_fn;
    std::function<PortableApplianceResult(TaskContext&, const PortableApplianceConfig&)> stow_fn;
    std::function<Result<bool>(TaskContext&)> quick_eat_fn;
    std::function<Result<bool>(TaskContext&)> return_to_coast_fn;
};

struct StaminaResupplyResult {
    bool ok = false;
    int bought_loops = 0;
    bool deployed_from_backpack = false;
    bool stowed_appliance = false;
    int cooked_rounds = 0;
    bool ate_food = false;
    bool returned_to_coast = false;
    std::string stop_reason;
    std::string message;
};

StaminaResupplyResult run_stamina_resupply(TaskContext& ctx,
                                           const StaminaResupplyConfig& cfg,
                                           const StaminaResupplyHooks* hooks = nullptr);

}  // namespace petit
