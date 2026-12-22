#include "petit/stamina_resupply.hpp"

#include <algorithm>
#include <string>

#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/shop_craft.hpp"
#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

Result<int> default_buy_ingredients(TaskContext& ctx, const StaminaResupplyConfig& cfg) {
    ShopBulkBuyConfig shop_cfg{};
    const std::string& items_spec = cfg.shop_items.empty() ? std::string("肉类,鸡蛋") : cfg.shop_items;
    shop_cfg.items = ShopBulkBuyConfig::parse_items_spec(items_spec);
    shop_cfg.max_batch = true;
    shop_cfg.loops = std::clamp(cfg.shop_loops, 1, 50);
    shop_cfg.auto_close = true;
    shop_cfg.auto_navigate = true;
    shop_cfg.shop_npc_name = "格连";

    const ShopBulkBuyResult shop_res = run_shop_bulk_buy(ctx, shop_cfg);
    if (!shop_res.ok) {
        return Result<int>::failure(shop_res.message.empty() ? "格连商店批量采购食材失败。" : shop_res.message);
    }
    return Result<int>::success(shop_res.loops);
}

Result<bool> default_ensure_outdoors(TaskContext& /*ctx*/) {
    // 移动端格连摊位位于室外露天区域，默认直接放行；室内场景可通过 hook 或前置导航退出。
    return Result<bool>::success(true);
}

Result<bool> default_quick_eat(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        return Result<bool>::failure("快捷进食缺少必要运行依赖。");
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        return Result<bool>::failure("快捷进食截屏失败。");
    }
    services::ServiceContext sctx = detail::make_service_context(ctx);
    perception::FramePerception fp;
    fp.reset_for_frame(cap.value.view(), 1);
    services::AutoEatService eat_svc{};
    const services::GuardPolicy policy = services::GuardPolicy::standard();
    const auto eat_res = eat_svc.execute_eat(sctx, fp, policy, ctx.clock->now_s(), /*force_attempt=*/true);
    if (eat_res.outcome == services::EatOutcome::AteRestored ||
        eat_res.outcome == services::EatOutcome::OvereatDismissed) {
        return Result<bool>::success(true);
    }
    if (eat_res.outcome == services::EatOutcome::NotNeeded) {
        return Result<bool>::success(false);
    }
    return Result<bool>::failure(eat_res.message.empty() ? "快捷进食失败。" : eat_res.message);
}

Result<bool> default_return_to_coast(TaskContext& ctx) {
    AutoNavigateConfig nav_cfg{};
    nav_cfg.target_name = "海岸";
    const AutoNavigateResult nav_res = run_auto_navigate(ctx, nav_cfg);
    if (!nav_res.arrived) {
        return Result<bool>::failure(nav_res.message.empty() ? "自动返回海边未到达目标点。" : nav_res.message);
    }
    return Result<bool>::success(true);
}

}  // namespace

StaminaResupplyConfig StaminaResupplyConfig::from_json(std::string_view json_text) {
    StaminaResupplyConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    if (const auto* v = o.find("recipe"); v && v->is_string() && !v->as_string().empty()) {
        cfg.recipe = resolve_cooking_recipe_name(v->as_string());
    } else if (const auto* v2 = o.find("resupply_recipe"); v2 && v2->is_string() && !v2->as_string().empty()) {
        cfg.recipe = resolve_cooking_recipe_name(v2->as_string());
    }
    if (const auto* v = o.find("shop_items"); v && v->is_string() && !v->as_string().empty()) {
        cfg.shop_items = v->as_string();
    }
    if (const auto* v = o.find("shop_loops"); v && v->is_number()) {
        cfg.shop_loops = std::clamp(v->as_int(10), 1, 50);
    } else if (const auto* v2 = o.find("resupply_shop_loops"); v2 && v2->is_number()) {
        cfg.shop_loops = std::clamp(v2->as_int(10), 1, 50);
    }
    if (const auto* v = o.find("max_quality"); v && v->is_string() && !v->as_string().empty()) {
        cfg.max_quality = v->as_string();
    } else if (const auto* v2 = o.find("resupply_max_quality"); v2 && v2->is_string() && !v2->as_string().empty()) {
        cfg.max_quality = v2->as_string();
    }
    if (const auto* v = o.find("cook_max_rounds"); v && v->is_number()) {
        cfg.cook_max_rounds = std::clamp(v->as_int(20), 1, 200);
    }
    if (const auto* v = o.find("buy_ingredients"); v && v->is_bool()) {
        cfg.buy_ingredients = v->as_bool();
    }
    if (const auto* v = o.find("deploy_appliance"); v && v->is_bool()) {
        cfg.deploy_appliance = v->as_bool();
    }
    if (const auto* v = o.find("quick_eat_after"); v && v->is_bool()) {
        cfg.quick_eat_after = v->as_bool();
    }
    if (const auto* v = o.find("return_to_coast"); v && v->is_bool()) {
        cfg.return_to_coast = v->as_bool();
    }
    if (const auto* v = o.find("appliance_kind"); v && v->is_string()) {
        cfg.appliance_kind = parse_appliance_kind(v->as_string());
    } else if (const auto* v2 = o.find("target"); v2 && v2->is_string()) {
        cfg.appliance_kind = parse_appliance_kind(v2->as_string());
    }
    return cfg;
}

StaminaResupplyResult run_stamina_resupply(TaskContext& ctx,
                                           const StaminaResupplyConfig& cfg,
                                           const StaminaResupplyHooks* hooks) {
    StaminaResupplyResult res{};
    if (ctx.should_stop()) {
        res.stop_reason = "stopped";
        res.message = "体力补给任务在开始前已被停止。";
        return res;
    }

    // 1. 格连商店采购食材（肉类 + 鸡蛋）
    if (cfg.buy_ingredients) {
        auto buy_r = (hooks && hooks->buy_ingredients_fn)
                         ? hooks->buy_ingredients_fn(ctx, cfg)
                         : default_buy_ingredients(ctx, cfg);
        if (!buy_r.ok()) {
            res.stop_reason = "buy_failed";
            res.message = buy_r.error.empty() ? "采购食材失败。" : buy_r.error;
            detail::emit_warn(ctx, res.message);
            return res;
        }
        res.bought_loops = buy_r.value;
    }

    if (ctx.should_stop()) {
        res.stop_reason = "stopped";
        res.message = "采购完成后收到停止请求，已中止体力补给。";
        return res;
    }

    // 2. 室内检测与退至室外空地
    {
        auto out_r = (hooks && hooks->ensure_outdoors_fn)
                         ? hooks->ensure_outdoors_fn(ctx)
                         : default_ensure_outdoors(ctx);
        if (!out_r.ok() || !out_r.value) {
            res.stop_reason = "indoors_blocked";
            res.message = out_r.error.empty() ? "当前位于室内且无法自动退至室外空地，无法放置便携厨具。" : out_r.error;
            detail::emit_warn(ctx, res.message);
            return res;
        }
    }

    // 3. 从背包放置便携厨具（挂接 RAII 兜底回收，无论后续烹饪结果如何都必收起）
    PortableApplianceConfig app_cfg{};
    app_cfg.target = cfg.appliance_kind;
    PortableApplianceResult deploy_res{};
    if (cfg.deploy_appliance) {
        deploy_res = (hooks && hooks->deploy_fn)
                         ? hooks->deploy_fn(ctx, app_cfg)
                         : deploy_portable_appliance(ctx, app_cfg);
        if (!deploy_res.ok) {
            res.stop_reason = deploy_res.reason.empty() ? "deploy_failed" : deploy_res.reason;
            res.message = deploy_res.message.empty() ? "部署便携厨具失败。" : deploy_res.message;
            detail::emit_warn(ctx, res.message);
            return res;
        }
        res.deployed_from_backpack = deploy_res.placed_from_backpack;
    }

    // 只要本次从背包放出了便携厨具，任何路径退出本作用域前都必须尝试收起（允许在停止信号下以有界超时完成收起）。
    ScopedPortableAppliance stow_guard(res.deployed_from_backpack, [&]() {
        PortableApplianceConfig stow_cfg = app_cfg;
        stow_cfg.ignore_stop = true;
        stow_cfg.ui_timeout_s = std::min(app_cfg.ui_timeout_s, 4.0);
        const PortableApplianceResult stow_res = (hooks && hooks->stow_fn)
                                                     ? hooks->stow_fn(ctx, stow_cfg)
                                                     : stow_portable_appliance(ctx, stow_cfg);
        res.stowed_appliance = stow_res.ok;
        if (!stow_res.ok) {
            detail::emit_warn(ctx, "便携厨具自动收起失败（" + stow_res.reason + "）：" + stow_res.message);
        }
    });

    if (ctx.should_stop()) {
        res.stop_reason = "stopped";
        res.message = "放置便携厨具后收到停止请求，正在收回厨具并中止补给。";
        return res;
    }

    // 4. 自动选中目标菜谱并烹饪
    AutoCookTaskConfig cook_cfg{};
    cook_cfg.mode = CookMode::AutoCook;
    cook_cfg.recipe = resolve_cooking_recipe_name(cfg.recipe.empty() ? "肉饼蒸蛋" : cfg.recipe);
    cook_cfg.max_quality = parse_cook_max_quality(cfg.max_quality);
    cook_cfg.auto_max_batch = true;
    cook_cfg.use_custom_rounds = true;
    cook_cfg.custom_rounds = std::clamp(cfg.cook_max_rounds, 1, 200);
    cook_cfg.skip_animation = true;
    cook_cfg.auto_confirm = true;

    const AutoCookTaskResult cook_res = (hooks && hooks->cook_fn)
                                            ? hooks->cook_fn(ctx, cook_cfg)
                                            : run_auto_cook_task(ctx, cook_cfg);
    res.cooked_rounds = cook_res.rounds_completed;

    // 5. 烹饪结束立即收起便携厨具（先于进食与返程）
    stow_guard.release();

    if (!cook_res.ok && cook_res.rounds_completed <= 0) {
        res.stop_reason = cook_res.stop_reason.empty() ? "cook_failed" : cook_res.stop_reason;
        res.message = cook_res.message.empty() ? "自动烹饪体力食物失败。" : cook_res.message;
        detail::emit_warn(ctx, res.message);
        return res;
    }

    if (ctx.should_stop()) {
        res.stop_reason = "stopped";
        res.message = "烹饪完成并收起厨具后收到停止请求，已中止后续进食与返程。";
        detail::emit_info(ctx, res.message);
        return res;
    }

    // 6. 可选快捷进食（区分真失败与 EatOutcome::NotNeeded 满体力无需进食）
    if (cfg.quick_eat_after) {
        auto eat_r = (hooks && hooks->quick_eat_fn)
                         ? hooks->quick_eat_fn(ctx)
                         : default_quick_eat(ctx);
        if (!eat_r.ok()) {
            res.ate_food = false;
            res.stop_reason = ctx.should_stop() ? "stopped" : "eat_failed";
            res.message = eat_r.error.empty() ? "体力补给后快捷进食失败。" : eat_r.error;
            detail::emit_warn(ctx, res.message);
            return res;
        }
        res.ate_food = eat_r.value;
        if (!res.ate_food) {
            detail::emit_info(ctx, "当前体力充足无需进食，跳过快捷进食并继续后续补给流程。");
        }
    }

    if (ctx.should_stop()) {
        res.stop_reason = "stopped";
        res.message = "进食后收到停止请求，已中止返回海边。";
        detail::emit_info(ctx, res.message);
        return res;
    }

    // 7. 可选返回海边
    if (cfg.return_to_coast) {
        auto nav_r = (hooks && hooks->return_to_coast_fn)
                         ? hooks->return_to_coast_fn(ctx)
                         : default_return_to_coast(ctx);
        res.returned_to_coast = nav_r.ok() && nav_r.value;
        if (!res.returned_to_coast) {
            res.stop_reason = ctx.should_stop() ? "stopped" : "return_to_coast_failed";
            res.message = nav_r.error.empty() ? "体力补给后未能返回海边。" : nav_r.error;
            detail::emit_warn(ctx, res.message);
            return res;
        }
    }

    res.ok = true;
    res.stop_reason = "completed";
    res.message = "体力食物补给完成（烹饪 " + std::to_string(res.cooked_rounds) + " 轮）。";
    detail::emit_info(ctx, res.message);
    return res;
}

}  // namespace petit
