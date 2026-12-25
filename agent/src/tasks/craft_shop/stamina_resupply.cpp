#include "petit/stamina_resupply.hpp"

#include <algorithm>
#include <string>

#include "petit/common/json/json_extract.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/shop_craft.hpp"
#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"
#include "../task_service_bundle.hpp"

namespace petit {

namespace {

struct StaminaResupplyProfile {
    std::string default_shop_items = "肉,蛋";
    std::string shop_npc_name = "格连";
    std::string default_recipe = "肉饼蒸蛋";
    std::string return_target_name = "海岸";

    static StaminaResupplyProfile load(const ResourceResolver* resolver) {
        const auto prof = common::TaskProfile::load(resolver, "task_profiles/craft_shop.json");
        const auto s = prof.root().section("stamina_resupply");
        StaminaResupplyProfile p{};
        p.default_shop_items = s.read_string("default_shop_items", p.default_shop_items);
        p.shop_npc_name = s.read_string("shop_npc_name", p.shop_npc_name);
        p.default_recipe = s.read_string("default_recipe", p.default_recipe);
        p.return_target_name = s.read_string("return_target_name", p.return_target_name);
        return p;
    }
};

Result<int> default_buy_ingredients(TaskContext& ctx,
                                    const StaminaResupplyConfig& cfg,
                                    const StaminaResupplyProfile& profile) {
    ShopBulkBuyConfig shop_cfg{};
    const std::string& items_spec =
        cfg.shop_items.empty() ? profile.default_shop_items : cfg.shop_items;
    shop_cfg.items = ShopBulkBuyConfig::parse_items_spec(items_spec);
    shop_cfg.max_batch = true;
    shop_cfg.loops = std::clamp(cfg.shop_loops, 1, 50);
    shop_cfg.auto_close = true;
    shop_cfg.auto_navigate = true;
    shop_cfg.shop_npc_name = profile.shop_npc_name;

    const ShopBulkBuyResult shop_res = run_shop_bulk_buy(ctx, shop_cfg);
    if (!shop_res.ok) {
        return Result<int>::failure(shop_res.message.empty() ? "格连商店批量采购食材失败。" : shop_res.message);
    }
    if (shop_res.total_deals <= 0) {
        return Result<int>::failure(
            shop_res.message.empty() ? "格连商店批量采购未成交任何食材（0 笔成交）。"
                                     : ("格连商店批量采购未成交任何食材：" + shop_res.message));
    }
    return Result<int>::success(shop_res.total_deals);
}

Result<bool> default_ensure_outdoors(TaskContext& /*ctx*/) {
    // 移动端格连摊位位于室外露天区域，默认直接放行；室内场景可通过 hook 或前置导航退出。
    return Result<bool>::success(true);
}

Result<bool> default_quick_eat(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        return Result<bool>::failure("快捷进食缺少必要运行依赖。");
    }
    detail::TaskServiceBundle bundle(ctx);
    auto cap = bundle.capture_checked();
    if (!cap.has_value()) {
        return Result<bool>::failure("快捷进食截屏失败。");
    }
    const services::GuardPolicy policy = services::GuardPolicy::standard();
    const auto eat_res =
        bundle.execute_eat_synced(cap->view(), policy, bundle.now_s(), /*force_attempt=*/true);
    if (eat_res.outcome == services::EatOutcome::AteRestored ||
        eat_res.outcome == services::EatOutcome::OvereatDismissed) {
        return Result<bool>::success(true);
    }
    if (eat_res.outcome == services::EatOutcome::NotNeeded) {
        return Result<bool>::success(false);
    }
    return Result<bool>::failure(eat_res.message.empty() ? "快捷进食失败。" : eat_res.message);
}

Result<bool> default_return_to_coast(TaskContext& ctx, const StaminaResupplyProfile& profile) {
    AutoNavigateConfig nav_cfg{};
    nav_cfg.target_name = profile.return_target_name;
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

    if (const std::string rec = common::json_string(o, "recipe"); !rec.empty()) {
        cfg.recipe = resolve_cooking_recipe_name(rec);
        cfg.has_explicit_recipe = true;
    } else if (const std::string rec2 = common::json_string(o, "resupply_recipe"); !rec2.empty()) {
        cfg.recipe = resolve_cooking_recipe_name(rec2);
        cfg.has_explicit_recipe = true;
    }
    if (const std::string items = common::json_string(o, "shop_items"); !items.empty()) {
        cfg.shop_items = items;
        cfg.has_explicit_shop_items = true;
    }
    if (o.find("shop_loops") != nullptr) {
        cfg.shop_loops = std::clamp(common::json_int(o, "shop_loops", cfg.shop_loops), 1, 50);
    } else if (o.find("resupply_shop_loops") != nullptr) {
        cfg.shop_loops = std::clamp(common::json_int(o, "resupply_shop_loops", cfg.shop_loops), 1, 50);
    }
    if (const std::string mq = common::json_string(o, "max_quality"); !mq.empty()) {
        cfg.max_quality = mq;
    } else if (const std::string mq2 = common::json_string(o, "resupply_max_quality"); !mq2.empty()) {
        cfg.max_quality = mq2;
    }
    if (o.find("cook_max_rounds") != nullptr) {
        cfg.cook_max_rounds = std::clamp(common::json_int(o, "cook_max_rounds", cfg.cook_max_rounds), 1, 200);
    }
    cfg.buy_ingredients = common::json_bool(o, "buy_ingredients", cfg.buy_ingredients);
    cfg.deploy_appliance = common::json_bool(o, "deploy_appliance", cfg.deploy_appliance);
    cfg.quick_eat_after = common::json_bool(o, "quick_eat_after", cfg.quick_eat_after);
    cfg.return_to_coast = common::json_bool(o, "return_to_coast", cfg.return_to_coast);
    if (const std::string ak = common::json_string_any(o, {"appliance_kind", "target"}); !ak.empty()) {
        cfg.appliance_kind = parse_appliance_kind(ak);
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

    const StaminaResupplyProfile profile = StaminaResupplyProfile::load(ctx.resolver);
    const StaminaResupplyConfig compiled_default{};
    StaminaResupplyConfig eff_cfg = cfg;
    if (!eff_cfg.has_explicit_shop_items &&
        (eff_cfg.shop_items.empty() || eff_cfg.shop_items == compiled_default.shop_items)) {
        eff_cfg.shop_items = profile.default_shop_items;
    }
    if (!eff_cfg.has_explicit_recipe &&
        (eff_cfg.recipe.empty() || eff_cfg.recipe == compiled_default.recipe)) {
        eff_cfg.recipe = profile.default_recipe;
    }

    // 1. 格连商店采购食材（默认肉类 + 鸡蛋，支持热更 profile 覆写未显式指定项）
    if (eff_cfg.buy_ingredients) {
        auto buy_r = (hooks && hooks->buy_ingredients_fn)
                         ? hooks->buy_ingredients_fn(ctx, eff_cfg)
                         : default_buy_ingredients(ctx, eff_cfg, profile);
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
    cook_cfg.recipe = resolve_cooking_recipe_name(
        eff_cfg.recipe.empty() ? profile.default_recipe : eff_cfg.recipe);
    cook_cfg.max_quality = parse_cook_max_quality(eff_cfg.max_quality);
    cook_cfg.auto_max_batch = true;
    cook_cfg.use_custom_rounds = true;
    cook_cfg.custom_rounds = std::clamp(eff_cfg.cook_max_rounds, 1, 200);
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
                         : default_return_to_coast(ctx, profile);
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
