#include "petit/h3_pipeline_leaves.hpp"
#include "petit/maa_agent_runtime.hpp"

#include <cmath>
#include <iterator>
#include <string>
#include <string_view>

#include "petit/backpack_scan.hpp"
#include "petit/blueprint/blueprint_live_runner.hpp"
#include "petit/blueprint/task_blueprint_build.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/cooking_plan_runner.hpp"
#include "petit/cooking_scan_explore.hpp"
#include "petit/cooking_task.hpp"
#include "petit/craft_queue.hpp"
#include "petit/flower_placement.hpp"
#include "petit/furniture_dyeing.hpp"
#include "petit/glen_sell.hpp"
#include "petit/glen_sell_dishes.hpp"
#include "petit/hd_stitch_only.hpp"
#include "petit/json_lite.hpp"
#include "petit/music_play.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/neighbor_ext.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/pond.hpp"
#include "petit/portable_appliance.hpp"
#include "petit/six_pond.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/services/phone_menu.hpp"
#include "petit/shop_craft.hpp"
#include "petit/shop_item_scan.hpp"
#include "petit/stamina_resupply.hpp"
#include "petit/task_album_sync.hpp"
#include "petit/task_custom_sequence.hpp"
#include "petit/task_daily_friend_chat.hpp"
#include "petit/task_daily_neighbor.hpp"
#include "petit/task_open_meteors.hpp"
#include "petit/task_woodcut_pickup.hpp"
#include "petit/tasks.hpp"
#include "petit/task_routine_ext.hpp"
#include "petit/task_star_visit.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/value_cook.hpp"
#include "tasks/lifecycle/recovery_in_place.hpp"
#include "tasks/lifecycle/recovery_star_code.hpp"
#include "tasks/routine/routine_common.hpp"
#include "tasks/task_internal.hpp"

namespace petit::agent_rt {

namespace {

std::string format_fishing_summary_cn(const char* title, const petit::FixedFishingResult& r) {
    std::string s = std::string(title) + "结束（" +
                    (r.message.empty() ? std::string("已结束") : r.message) +
                    "）：抛竿 " + std::to_string(r.casts_attempted) +
                    "，上鱼 " + std::to_string(r.total_catches) +
                    "（新图鉴 " + std::to_string(r.new_catches) + "）" +
                    "，等咬超时 " + std::to_string(r.bite_timeouts) +
                    "，收线超时 " + std::to_string(r.reel_timeouts) +
                    "，断线脱钩 " + std::to_string(r.escaped) +
                    "，取消 " + std::to_string(r.cancelled_casts) +
                    "，红线 " + std::to_string(r.red_events) +
                    "，补食 " + std::to_string(r.eat_attempts);
    if (r.footprints_claimed > 0) s += "，顺手领足迹 " + std::to_string(r.footprints_claimed) + " 项";
    if (!r.summary.empty()) s += "｜" + r.summary;
    return s;
}

std::string format_patrol_summary_cn(const char* title, const petit::PatrolFishingResult& r) {
    std::string s = std::string(title) + "结束（" +
                    (r.message.empty() ? std::string("已结束") : r.message) +
                    "）：上鱼 " + std::to_string(r.total_catches) +
                    "（新图鉴 " + std::to_string(r.new_catches) + "）" +
                    "，发现鱼影 " + std::to_string(r.fish_sighted) +
                    "，抛竿 " + std::to_string(r.casts_attempted) +
                    "，等咬超时 " + std::to_string(r.bite_timeouts) +
                    "，收线超时 " + std::to_string(r.reel_timeouts) +
                    "，断线脱钩 " + std::to_string(r.escaped) +
                    "，掉头/换点 " + std::to_string(r.turnarounds) +
                    "，绕障 " + std::to_string(r.obstacle_bypasses) +
                    "，竞争避让 " + std::to_string(r.competitor_switches) +
                    "，红线 " + std::to_string(r.red_events) +
                    "，补食 " + std::to_string(r.eat_attempts);
    if (r.footprints_claimed > 0) s += "，顺手领足迹 " + std::to_string(r.footprints_claimed) + " 项";
    if (!r.summary.empty()) s += "｜" + r.summary;
    return s;
}

std::string format_claim_summary_cn(const char* title, const petit::ClaimTaskResult& r) {
    std::string s = std::string(title) + "：" +
                    (r.message.empty() ? std::string(r.ok ? "完成" : "失败") : r.message) +
                    "（巡检页签 " + std::to_string(r.tabs_visited) +
                    "，领取 " + std::to_string(r.claimed_count) +
                    "，关弹窗 " + std::to_string(r.popups_dismissed);
    if (r.skipped_forbidden > 0) {
        s += "，跳过消费/跳转项 " + std::to_string(r.skipped_forbidden);
    }
    s += "）";
    return s;
}

MaaBool MAA_CALL act_start_game(MaaContext* context,
                                MaaTaskId,
                                const char*,
                                const char*,
                                const char* param,
                                MaaRecoId,
                                const MaaRect*,
                                void* trans_arg) {
    return run_start_game_action(context, param, trans_arg);
}

#define DEFINE_ACTION(fn_name, action_label, need_v2, body)                                            \
    MaaBool MAA_CALL fn_name(MaaContext* context, MaaTaskId, const char*,                              \
                             const char* custom_action_name,                                           \
                             const char* param, MaaRecoId, const MaaRect*, void* trans_arg) {          \
        const auto* rt = static_cast<const AgentRuntime*>(trans_arg);                                  \
        const char* effective_label =                                                                  \
            (custom_action_name != nullptr && custom_action_name[0] != '\0') ? custom_action_name      \
                                                                             : action_label;           \
        return run_guarded_action(context, param, trans_arg, effective_label, need_v2,                 \
                                  [rt](petit::TaskContext& ctx, std::string_view p) -> bool {          \
                                      (void)rt;                                                        \
                                      body                                                             \
                                  });                                                                  \
    }

DEFINE_ACTION(act_claim_mail, "PetitClaimMail", true, {
    const auto r = petit::run_claim_mail(ctx, petit::ClaimMailConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("飞件箱", r));
    return r.ok;
})
DEFINE_ACTION(act_claim_events, "PetitClaimEvents", true, {
    const auto r = petit::run_claim_events(ctx, petit::ClaimEventsConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("活动中心", r));
    return r.ok;
})
DEFINE_ACTION(act_claim_footprints, "PetitClaimFootprints", true, {
    const auto r = petit::run_claim_footprints(ctx, petit::ClaimFootprintsConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("络米足迹", r));
    return r.ok;
})
DEFINE_ACTION(act_claim_encyclopedia, "PetitClaimEncyclopedia", true, {
    const auto r = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("万象收藏", r));
    return r.ok;
})
DEFINE_ACTION(act_album_sync, "PetitAlbumSync", true, {
    const auto r = petit::run_album_sync(ctx, petit::AlbumSyncConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_claim_bazaar_daily, "PetitClaimBazaarDaily", true, {
    const auto r = petit::run_claim_bazaar_daily(ctx, petit::ClaimBazaarDailyConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("街市每日交游", r));
    return r.ok;
})
DEFINE_ACTION(act_extended_daily, "PetitExtendedDaily", true, {
    const auto r = petit::run_extended_daily(ctx, petit::ExtendedDailyConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_visit_star_code, "PetitVisitStarCode", true, {
    const auto r = petit::run_star_code_visit(ctx, petit::StarVisitConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_redeem_codes, "PetitRedeemCodes", true, {
    const auto r = petit::run_redeem_codes(ctx, petit::RedeemCodesConfig::from_json(p));
    const char* lvl = r.ok ? (r.retryable_errors > 0 ? "WARN" : "OK") : (ctx.should_stop() ? "WARN" : "ERR");
    rt->log_user(lvl, r.message);
    return r.ok;
})
DEFINE_ACTION(act_npc_chat, "PetitNpcChat", true, {
    const auto r = petit::run_npc_chat(ctx, petit::NpcChatConfig::from_json(p));
    const std::string line = "友邻聊天：" + r.message + "（完成 " + std::to_string(r.rounds_completed) +
                             " 轮，取消输入弹窗 " + std::to_string(r.text_modals_cancelled) +
                             " 次，信标寻路 " + std::to_string(r.nav_attempts) + " 次）";
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_daily_friend_chat, "PetitDailyFriendChat", true, {
    const auto r = petit::run_daily_friend_chat(ctx, petit::DailyFriendChatConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_daily_neighbor, "PetitDailyNeighbor", true, {
    const auto r = petit::run_daily_neighbor_ext(ctx, petit::NeighborExtConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_neighbor_pref_scan, "PetitNeighborPreferenceScan", true, {
    const auto r = petit::run_neighbor_pref_scan(ctx, petit::NeighborPrefScanConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_furniture_dyeing, "PetitFurnitureDyeing", true, {
    const auto cfg = petit::FurnitureDyeingConfig::from_json(p);
    const auto r = petit::run_furniture_dyeing_detailed(ctx, cfg);
    const char* lvl = r.ok ? (r.insufficient_cans ? "WARN" : "OK")
                           : (ctx.should_stop() ? "WARN" : "ERR");
    rt->log_user(lvl, r.message);
    return r.ok;
})
DEFINE_ACTION(act_backpack_scan, "PetitBackpackScan", true, {
    const auto r = petit::run_backpack_scan(ctx, petit::BackpackScanConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_fixed_fishing, "PetitFixedFishing", true, {
    const auto r = petit::run_fixed_fishing(ctx, petit::FixedFishingConfig::from_json(p));
    const bool failed = petit::fishing_stop_reason_is_fatal(r.reason);
    const char* lvl = (!failed && ctx.should_stop()) ? "WARN" : petit::fishing_stop_reason_log_level(r.reason);
    rt->log_user(lvl, format_fishing_summary_cn("定点钓鱼", r));
    return !failed && !ctx.should_stop();
})

MaaBool MAA_CALL act_coastal_fishing(MaaContext* context,
                                     MaaTaskId,
                                     const char*,
                                     const char*,
                                     const char* param,
                                     MaaRecoId,
                                     const MaaRect*,
                                     void* trans_arg) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    return run_guarded_action(
        context, param, trans_arg, "PetitCoastalFishing", true,
        [rt](petit::TaskContext& ctx, std::string_view p) -> bool {
            const auto parsed_cfg = petit::PatrolFishingConfig::from_json(p, 165.0);
            petit::PatrolConfigRuntimeMeta meta{};
            meta.coastal_seg_ready = (rt != nullptr && rt->coastal_ai.segmenter.ready());
            // 按解析后的 shore_mode 回填实际离岸偏移，不再硬编码 50。
            const double eff_offset = (parsed_cfg.shore_mode == "legacy_1d")
                                          ? parsed_cfg.offset_px_720
                                          : parsed_cfg.contour_offset_px_720;
            meta.contour_offset_px_720 = static_cast<int>(std::lround(eff_offset));
            meta.touch_backend =
                (rt != nullptr) ? petit::backend_mode_to_string(rt->capability.mode) : std::string("unknown");
            const auto r = petit::run_coastal_fishing_from_json(ctx, p, 165.0, "PetitCoastalFishing", &meta);
            if (rt != nullptr) {
                rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"),
                             format_patrol_summary_cn("海岸巡海钓鱼", r));
            }
            return r.ok;
        },
        /*emit_generic_ack=*/false);
}

DEFINE_ACTION(act_river_fishing, "PetitRiverFishing", true, {
    const auto r = petit::run_river_fishing(ctx, petit::PatrolFishingConfig::from_json(p, 120.0));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("河流巡逻钓鱼", r));
    return r.ok;
})
DEFINE_ACTION(act_pond_fishing, "PetitInlandLakeFishing", true, {
    const auto r = petit::run_pond_fishing(ctx, petit::PondFishingConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("沿线鱼塘钓鱼", r));
    return r.ok && !ctx.should_stop();
})
DEFINE_ACTION(act_six_pond_fishing, "PetitSixPondFishing", true, {
    const auto r = petit::run_six_pond_fishing(ctx, petit::SixPondFishingConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"),
                 petit::format_six_pond_fishing_summary_cn(r));
    return r.ok && !ctx.should_stop();
})
DEFINE_ACTION(act_bazaar_bridge_fishing, "PetitBazaarBridgeFishing", true, {
    const auto r = petit::run_bazaar_bridge_fishing(ctx, petit::PatrolFishingConfig::from_json(p, 140.0));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("街市绕桥钓鱼", r));
    return r.ok;
})
DEFINE_ACTION(act_coastal_pickup, "PetitCoastalPickup", true, {
    const auto r = petit::run_coastal_pickup(ctx, petit::CoastalPickupConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_exploration_assist, "PetitExplorationAssist", true, {
    const auto r = petit::run_exploration_assist(ctx, petit::ExplorationAssistConfig::from_json(p));
    const std::string line = "探索辅助（" + r.message + "）：拾取 " + std::to_string(r.pickups) +
                             "（拒收 " + std::to_string(r.pickups_rejected) + "），跳跃 " +
                             std::to_string(r.jumps) + "，钳子 " + std::to_string(r.tongs_caught) +
                             "，捕虫 " + std::to_string(r.bugs_caught) + "，收鱼 " +
                             std::to_string(r.fish_caught) + "，对话 " + std::to_string(r.dialogue_actions) +
                             "，补食 " + std::to_string(r.eat_actions) + "，烹饪 " +
                             std::to_string(r.cook_actions) + "，演奏 " + std::to_string(r.rhythm_songs) +
                             "，足迹 " + std::to_string(r.footprints_claimed) + "，收藏 " +
                             std::to_string(r.encyclopedia_claimed) +
                             (r.auto_sprint_taps > 0
                                  ? ("，疾跑 " + std::to_string(r.auto_sprint_taps))
                                  : std::string());
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_cooking, "PetitAutoCooking", true, {
    const auto r = petit::run_auto_cooking_action(ctx, p);
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_value_cook, "PetitValueCook", true, {
    const auto r = petit::run_value_cook_task(ctx, petit::ValueCookConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_cooking_inventory_scan, "PetitCookingInventoryScan", true, {
    const auto r = petit::run_cooking_inventory_scan(ctx, petit::CookingInventoryScanConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_cooking_recipe_scan, "PetitCookingRecipeScan", true, {
    const auto r = petit::run_cooking_recipe_scan(ctx, petit::CookingRecipeScanConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_recipe_explore, "PetitRecipeExplore", true, {
    const auto r = petit::run_recipe_explore(ctx, petit::RecipeExploreConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_assist_crafting, "PetitAssistCrafting", true, {
    const auto r = petit::run_assist_crafting(ctx, petit::AssistCraftingConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_craft_queue, "PetitCraftQueue", true, {
    const auto r = petit::run_craft_queue(ctx, petit::CraftQueueConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_shop_bulk_buy, "PetitShopBulkBuy", true, {
    const auto r = petit::run_shop_bulk_buy(ctx, petit::ShopBulkBuyConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_shop_item_scan, "PetitShopItemScan", true, {
    const auto r = petit::run_shop_item_scan(ctx, petit::ShopItemScanConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_glen_sell_daily_fish, "PetitGlenSellDailyFish", true, {
    const auto r = petit::run_glen_sell_daily_fish(ctx, petit::GlenSellConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_glen_sell_dishes, "PetitGlenSellDishes", true, {
    const auto r = petit::run_glen_sell_dishes(ctx, petit::GlenSellDishesConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_portable_appliance_deploy, "PetitPortableApplianceDeploy", true, {
    const auto r = petit::deploy_portable_appliance(ctx, petit::PortableApplianceConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_portable_appliance_stow, "PetitPortableApplianceStow", true, {
    const auto r = petit::stow_portable_appliance(ctx, petit::PortableApplianceConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_stamina_resupply, "PetitStaminaResupply", true, {
    const auto r = petit::run_stamina_resupply(ctx, petit::StaminaResupplyConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_auto_pickup, "PetitAutoPickup", true, {
    const auto r = petit::run_auto_pickup(ctx, petit::AutoPickupConfig::from_json(p));
    const std::string line = "自动拾取（" + r.message + "）：拾取 " + std::to_string(r.pickups) +
                             "，拒收/拦截 " + std::to_string(r.pickups_rejected);
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_bug_catch, "PetitAutoBugCatch", true, {
    const auto r = petit::run_auto_bug_catch(ctx, petit::YellowCatchTaskConfig::from_json(p));
    const std::string line = "自动捕虫（" + r.message + "）：捕获 " + std::to_string(r.bugs_caught) +
                             "，补食 " + std::to_string(r.eat_actions);
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_tongs, "PetitAutoTongs", true, {
    const auto r = petit::run_auto_tongs(ctx, petit::YellowCatchTaskConfig::from_json(p));
    const std::string line = "自动赶海钳（" + r.message + "）：捕获 " + std::to_string(r.tongs_caught) +
                             "，补食 " + std::to_string(r.eat_actions);
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_rhythm, "PetitAutoRhythm", true, {
    const auto r = petit::run_auto_rhythm(ctx, petit::AutoRhythmConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_rhythm_challenge, "PetitRhythmChallenge", true, {
    std::string err;
    const auto cfg = petit::RhythmChallengeConfig::from_json(p, &err);
    if (!err.empty()) {
        rt->log_user("ERR", "循环节奏挑战参数错误：" + err);
        return false;
    }
    const auto r = petit::run_rhythm_challenge(ctx, cfg);
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_music_play, "PetitMusicPlay", true, {
    const auto r = petit::run_music_play_json(ctx, p);
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_auto_reel, "PetitAutoReel", false, {
    const auto r = petit::run_auto_reel(ctx, petit::AutoReelConfig::from_json(p));
    const bool stopped = (r.reason == petit::FishingStopReason::Stopped);
    const bool failed = (r.reason == petit::FishingStopReason::CaptureFailed ||
                         r.reason == petit::FishingStopReason::NetworkFatal);
    rt->log_user(failed ? "ERR" : (stopped ? "WARN" : "OK"), format_fishing_summary_cn("自动提竿收线", r));
    return !failed && !ctx.should_stop();
})
DEFINE_ACTION(act_auto_eat, "PetitAutoEat", false, {
    const auto r = petit::run_auto_eat(ctx, petit::AutoEatConfig::from_json(p), false);
    const bool ok = (r.outcome != petit::EatOutcome::CaptureFailed && !ctx.should_stop());
    const std::string line = "自动补食：尝试 " + std::to_string(r.attempts) + " 次，过饱取消 " +
                             std::string(r.overeat_cancelled ? "是" : "否") + "，" + r.message;
    rt->log_user(ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return ok;
})
DEFINE_ACTION(act_auto_dialogue, "PetitAutoDialogue", false, {
    const auto r = petit::run_auto_dialogue(ctx, petit::AutoDialogueConfig::from_json(p));
    const bool ok = (r.reason != petit::DialogueStopReason::CaptureFailed && !ctx.should_stop());
    const std::string line = "自动对话：点击 " + std::to_string(r.taps) + " 次，等待省略号 " +
                             std::to_string(r.waiting_dots_polls) + " 次，" + r.message;
    rt->log_user(ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return ok;
})
DEFINE_ACTION(act_auto_navigate, "PetitAutoNavigate", true, {
    const auto r = petit::run_auto_navigate(ctx, petit::AutoNavigateConfig::from_json(p));
    const std::string line = "信标寻路：" + r.message + "（耗时 " +
                             std::to_string(static_cast<int>(r.elapsed_s)) + "s，命中信标 " +
                             std::to_string(r.beacon_hits) + "，跳跃 " + std::to_string(r.jumps) +
                             "，绕行 " + std::to_string(r.flank_unsticks) + "，反转俯仰 " +
                             std::to_string(r.pitch_inversions) + "）";
    rt->log_user((r.ok && r.arrived) ? "OK" : (ctx.should_stop() ? "WARN" : (r.ok ? "WARN" : "ERR")), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_recovery, "PetitAutoRecovery", true, {
    const auto flow_cfg = petit::AutoRecoveryConfig::from_json(p);
    if (flow_cfg.ok() && flow_cfg.value.flow == petit::AutoRecoveryFlow::InPlaceMove) {
        const auto r = petit::run_auto_recovery(ctx, flow_cfg.value);
        const char* lvl = r.ok ? "OK"
                               : (((!r.network_fatal && ctx.should_stop()) || r.stalled_early_stop || r.precheck_failed)
                                      ? "WARN"
                                      : "ERR");
        rt->log_user(lvl, r.summary.empty() ? r.message : r.summary);
        return r.ok;
    }
    const auto star_cfg = petit::AutoRecoveryStarCodeConfig::from_json(p);
    if (star_cfg.use_star_code) {
        const auto r = petit::run_auto_recovery_with_star_code(ctx, star_cfg);
        rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.summary);
        return r.ok;
    }
    const auto r = petit::run_auto_recovery(ctx, p);
    const char* lvl = r.ok ? "OK"
                           : (((!r.network_fatal && ctx.should_stop()) || r.stalled_early_stop || r.precheck_failed)
                                  ? "WARN"
                                  : "ERR");
    rt->log_user(lvl, r.summary.empty() ? r.message : r.summary);
    return r.ok;
})
DEFINE_ACTION(act_inspect_ui, "PetitInspectUI", false, {
    const auto r = petit::run_inspect_ui(ctx, petit::InspectUiConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : "ERR", "界面诊断（OCR " + std::to_string(r.ocr_hits_total) + " 条）：" + r.message);
    return r.ok;
})
DEFINE_ACTION(act_island_map_init, "PetitIslandMapInit", true, {
    return petit::run_island_map_init(ctx, petit::nav::IslandMapInitConfig::from_json(p));
})
DEFINE_ACTION(act_island_map_update, "PetitIslandMapUpdate", true, {
    return petit::run_island_map_update(ctx, petit::nav::IslandMapUpdateConfig::from_json(p));
})
DEFINE_ACTION(act_island_hd_stitch, "PetitIslandHdStitch", true, {
    return petit::run_island_hd_stitch_only(ctx, p);
})
DEFINE_ACTION(act_auto_woodcutting, "PetitAutoWoodcutting", true, {
    return petit::run_auto_woodcutting(ctx, petit::nav::AutoWoodcuttingConfig::from_json(p));
})
DEFINE_ACTION(act_woodcut_pickup, "PetitWoodcutPickup", true, {
    const auto r = petit::run_woodcut_pickup_task(ctx, petit::WoodcutPickupConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_auto_flower_picking, "PetitAutoFlowerPicking", true, {
    return petit::run_auto_flower_picking(ctx, petit::nav::AutoFlowerPickingConfig::from_json(p));
})
DEFINE_ACTION(act_planet_blueprint_build, "PetitPlanetBlueprintBuild", false, {
    // 先执行 L0 只读蓝图加载、KEEP 保护核验、BPP/UBLK 三方差分与 RoadBuildPlan 编译；
    // dry_run 模式严格零触控返回；verified_batch 模式仅在无 KEEP 冲突/无未确认流水且具备实机视觉触控时
    // 移交 L3 BlueprintLiveRunner 做移动端实机 B1/B3 标定与分批核验自动建设。
    const auto cfg = petit::blueprint::BlueprintBuildConfig::from_json(p);
    petit::blueprint::BlueprintBuildContext bp_ctx{};
    if (ctx.resolver != nullptr) {
        bp_ctx.overrides_dir = ctx.resolver->overrides_root();
    }
    bp_ctx.is_stopping = ctx.is_stopping;
    bp_ctx.log = ctx.log;
    const auto r = petit::blueprint::run_planet_blueprint_build(bp_ctx, cfg);
    const bool allow_live_handoff =
        cfg.execution_mode == petit::blueprint::BlueprintExecutionMode::VerifiedBatch &&
        !r.has_conflicts &&
        !r.has_unconfirmed_journal &&
        r.progress.keep_violations == 0u &&
        ctx.frames != nullptr &&
        ctx.touch != nullptr &&
        (r.calibration_gate_blocked ||
         (r.snapshot_status == "MISSING_WORLD_SNAPSHOT" &&
          !cfg.verify_island_match &&
          cfg.conflict_policy == petit::blueprint::BlueprintConflictPolicy::SkipUnknownSafeOnly &&
          !r.pack_id.empty()));
    if (allow_live_handoff) {
        const auto live = petit::blueprint::run_blueprint_live_construction(ctx, cfg, r);
        const char* lvl = live.ok ? "OK" : ((ctx.should_stop() || !live.calibration_passed) ? "WARN" : "ERR");
        rt->log_user(lvl, petit::blueprint::format_blueprint_live_summary_cn(live));
        return live.ok;
    }
    const char* lvl = r.ok ? "OK" : ((ctx.should_stop() || r.calibration_gate_blocked) ? "WARN" : "ERR");
    rt->log_user(lvl, petit::blueprint::format_blueprint_build_summary_cn(r));
    return r.ok;
})
DEFINE_ACTION(act_custom_sequence, "PetitCustomSequence", true, {
    const auto parsed = petit::CustomSequenceConfig::from_json(p);
    if (!parsed.ok()) {
        rt->log_user("ERR", std::string("自定义动作序列配置非法：") + parsed.error);
        return false;
    }
    const auto r = petit::run_custom_sequence(ctx, parsed.value);
    const char* lvl = r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR");
    const std::string line = std::string("自定义动作序列 [") +
                             petit::custom_step_outcome_to_string(r.final_outcome) + "]：" +
                             r.message + "（步骤=" + std::to_string(r.steps_executed) +
                             "，移动=" + std::to_string(r.moves_executed) +
                             "，点击=" + std::to_string(r.taps_sent) +
                             "，跳过=" + std::to_string(r.ocr_skipped) + "）";
    rt->log_user(lvl, line);
    return r.ok;
})
DEFINE_ACTION(act_flower_placement, "maapetit.flower_placement", false, {
    const auto r = petit::run_flower_placement(ctx, p);
    const char* lvl = r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR");
    rt->log_user(lvl, r.message);
    return r.ok;
})
DEFINE_ACTION(act_open_meteors, "PetitOpenMeteors", false, {
    const auto parsed = petit::parse_json(p);
    const auto cfg = parsed.ok() ? petit::OpenMeteorsConfig::from_json(parsed.value)
                                 : petit::OpenMeteorsConfig{};
    const auto r = petit::run_open_meteors(ctx, cfg);
    const char* lvl = r.succeeded ? "OK" : (ctx.should_stop() ? "WARN" : "ERR");
    rt->log_user(lvl, r.message);
    return r.succeeded;
})
#define DEFINE_LEAF_ACTION(fn_name, action_label, need_v2, body)                                       \
    MaaBool MAA_CALL fn_name(MaaContext* context, MaaTaskId, const char*,                              \
                             const char* custom_action_name,                                           \
                             const char* param, MaaRecoId, const MaaRect*, void* trans_arg) {          \
        const auto* rt = static_cast<const AgentRuntime*>(trans_arg);                                  \
        const char* effective_label =                                                                  \
            (custom_action_name != nullptr && custom_action_name[0] != '\0') ? custom_action_name      \
                                                                             : action_label;           \
        return run_guarded_action(context, param, trans_arg, effective_label, need_v2,                 \
                                  [rt](petit::TaskContext& ctx, std::string_view p) -> bool {          \
                                      (void)rt;                                                        \
                                      body                                                             \
                                  },                                                                   \
                                  /*emit_generic_ack=*/false, /*is_leaf_action=*/true);                \
    }

DEFINE_LEAF_ACTION(act_guard_interrupt, "PetitGuardInterruptAction", true, {
    return run_guard_interrupt_action(ctx, p);
})
DEFINE_LEAF_ACTION(act_masked_input, "PetitMaskedInputAction", false, {
    return run_masked_input_action(ctx, p);
})

#undef DEFINE_LEAF_ACTION
#undef DEFINE_ACTION

const ActionReg kActions[] = {
    {"PetitStartGame", act_start_game},
    {"PetitClaimMail", act_claim_mail},
    {"PetitClaimEvents", act_claim_events},
    {"PetitClaimFootprints", act_claim_footprints},
    {"PetitClaimEncyclopedia", act_claim_encyclopedia},
    {"PetitAlbumSync", act_album_sync},
    {"PetitClaimBazaarDaily", act_claim_bazaar_daily},
    {"PetitExtendedDaily", act_extended_daily},
    {"PetitVisitStarCode", act_visit_star_code},
    {"PetitRedeemCodes", act_redeem_codes},
    {"PetitOpenMeteors", act_open_meteors},
    {"PetitDailyFriendChat", act_daily_friend_chat},
    {"PetitDailyNeighbor", act_daily_neighbor},
    {"PetitNeighborPreferenceScan", act_neighbor_pref_scan},
    {"PetitBackpackScan", act_backpack_scan},
    {"PetitFurnitureDyeing", act_furniture_dyeing},
    {"PetitNpcChat", act_npc_chat},
    {"PetitFixedFishing", act_fixed_fishing},
    {"PetitCoastalFishing", act_coastal_fishing},
    {"PetitRiverFishing", act_river_fishing},
    {"PetitInlandLakeFishing", act_pond_fishing},
    {"PetitSixPondFishing", act_six_pond_fishing},
    {"PetitBazaarBridgeFishing", act_bazaar_bridge_fishing},
    {"PetitCoastalPickup", act_coastal_pickup},
    {"PetitExplorationAssist", act_exploration_assist},
    {"PetitAutoCooking", act_auto_cooking},
    {"PetitValueCook", act_value_cook},
    {"PetitCookingInventoryScan", act_cooking_inventory_scan},
    {"PetitCookingRecipeScan", act_cooking_recipe_scan},
    {"PetitRecipeExplore", act_recipe_explore},
    {"PetitAssistCrafting", act_assist_crafting},
    {"PetitCraftQueue", act_craft_queue},
    {"PetitShopBulkBuy", act_shop_bulk_buy},
    {"PetitShopItemScan", act_shop_item_scan},
    {"PetitGlenSellDailyFish", act_glen_sell_daily_fish},
    {"PetitGlenSellDishes", act_glen_sell_dishes},
    {"PetitPortableApplianceDeploy", act_portable_appliance_deploy},
    {"PetitPortableApplianceStow", act_portable_appliance_stow},
    {"PetitStaminaResupply", act_stamina_resupply},
    {"PetitAutoPickup", act_auto_pickup},
    {"PetitAutoBugCatch", act_auto_bug_catch},
    {"PetitAutoTongs", act_auto_tongs},
    {"PetitAutoRhythm", act_auto_rhythm},
    {"PetitRhythmChallenge", act_rhythm_challenge},
    {"PetitMusicPlay", act_music_play},
    {"PetitAutoReel", act_auto_reel},
    {"PetitAutoEat", act_auto_eat},
    {"PetitAutoDialogue", act_auto_dialogue},
    {"PetitAutoNavigate", act_auto_navigate},
    {"PetitAutoRecovery", act_auto_recovery},
    {"PetitInspectUI", act_inspect_ui},
    {"PetitIslandMapInit", act_island_map_init},
    {"PetitIslandMapUpdate", act_island_map_update},
    {"PetitIslandHdStitch", act_island_hd_stitch},
    {"PetitAutoWoodcutting", act_auto_woodcutting},
    {"PetitWoodcutPickup", act_woodcut_pickup},
    {"PetitAutoFlowerPicking", act_auto_flower_picking},
    {"PetitPlanetBlueprintBuild", act_planet_blueprint_build},
    {"PetitCustomSequence", act_custom_sequence},
    {"maapetit.flower_placement", act_flower_placement},
    {"PetitGuardInterruptAction", act_guard_interrupt},
    {"PetitMaskedInputAction", act_masked_input},
};

} // namespace

std::string validate_and_normalize_masked_star_code(std::string_view raw) {
    const std::string trimmed = petit::common::trim_ascii(raw);
    if (trimmed.empty() || trimmed.size() > 64u) {
        return {};
    }
    std::string out;
    out.reserve(trimmed.size());
    for (unsigned char ch : trimmed) {
        if (ch == '-') {
            continue;
        }
        if (ch >= '0' && ch <= '9') {
            out.push_back(static_cast<char>(ch));
        } else if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch));
        } else if (ch >= 'a' && ch <= 'z') {
            out.push_back(static_cast<char>(ch - 'a' + 'A'));
        } else {
            return {};
        }
    }
    if (out.size() < 4u || out.size() > 32u) {
        return {};
    }
    return out;
}

bool is_left_tracker_only_payment_false_positive(
    bool is_main_world_hud,
    const std::vector<OcrHit>& modal_hits,
    const std::vector<OcrHit>& prompt_hits,
    const CoordMapper& mapper,
    const perception::UiLexicon* lexicon) {
    if (!is_main_world_hud) {
        return false;
    }
    // 排除主世界最左侧任务追踪栏（720p 基准 x <= 340，按 safe_rect 与 scale 自动适配宽屏与安全区）；
    // 空 box 无法确认位置，保守保留不放过。
    const int left_tracker_edge = mapper.map_pt_720(340.0, 0.0).x;
    std::vector<std::string> core_texts;
    core_texts.reserve(modal_hits.size() + prompt_hits.size());
    for (const auto& h : modal_hits) {
        if (h.text.empty()) continue;
        if (h.box.empty() || h.box.right() > left_tracker_edge) {
            core_texts.push_back(h.text);
        }
    }
    for (const auto& h : prompt_hits) {
        if (!h.text.empty()) {
            core_texts.push_back(h.text);
        }
    }
    if (core_texts.empty()) {
        return true;
    }
    const perception::UiLexicon& active_lex =
        (lexicon != nullptr) ? *lexicon : perception::default_ui_lexicon();
    const perception::BattlePassVerdict bp = active_lex.evaluate_battle_pass(core_texts);
    const std::vector<std::string> pay_check =
        bp.is_battle_pass ? core_texts : filter_daily_card_low_days_renewal_lines(core_texts);
    const bool core_has_risk =
        has_blocking_overlay_forbid_texts(core_texts) ||
        active_lex.has_exit_forbid(core_texts) ||
        active_lex.has_payment_or_forbid_risk(pay_check) ||
        active_lex.contains_any(pay_check, perception::LexiconCategory::BattlePassPayForbid) ||
        (bp.is_battle_pass && bp.blocked_by_pay_forbid);
    return !core_has_risk;
}

bool run_guard_interrupt_action(TaskContext& ctx, std::string_view param_json) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }

    petit::routine::sync_claim_vision_from_resolver(ctx.resolver);

    std::string mode = "guard_all";
    std::string custom_reason;
    if (!petit::common::is_whitespace_only(param_json)) {
        const auto parsed = petit::parse_json(param_json);
        if (parsed.ok() && parsed.value.is_object()) {
            if (const auto* mv = parsed.value.find("mode"); mv != nullptr && mv->is_string()) {
                const std::string trimmed =
                    petit::common::to_lower_ascii(petit::common::trim_ascii(mv->as_string()));
                if (!trimmed.empty()) {
                    mode = trimmed;
                }
            }
            if (const auto* rv = parsed.value.find("reason"); rv != nullptr && rv->is_string()) {
                custom_reason = petit::common::trim_ascii(rv->as_string());
            }
        }
    }

    petit::services::ServiceContext sctx = petit::detail::make_service_context(ctx);
    petit::services::GuardPolicy policy = petit::services::GuardPolicy::standard();
    policy.release_joystick_before_act = false;
    petit::perception::FramePerception fp;

    if (mode == "dismiss_reward") {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        const ImageView fv = cap.value.view();
        if (ctx.ocr != nullptr) {
            std::vector<std::string> texts;
            for (const auto& roi_name : {"reward_prompt", "reward_title", "center_dialog"}) {
                const Rect r = ctx.mapper->roi(roi_name).clamped(fv.width(), fv.height());
                for (const auto& h : petit::detail::ocr_roi(ctx, fv, r)) {
                    if (!h.text.empty()) texts.push_back(h.text);
                }
            }
            if (!petit::routine::is_popup_texts_payment_or_exit_safe(texts)) {
                petit::detail::emit_warn(
                    ctx, "[GUARD_PAYMENT_RISK_BLOCKED] dismiss_reward 命中付费或退出风险词，已零点击安全阻断");
                return false;
            }
        }
        const int dismissed = petit::routine::dismiss_reward_popup(ctx, 4, /*assume_clicked=*/false);
        if (dismissed < 0) {
            petit::detail::emit_warn(ctx, "dismiss_reward 清理领奖弹窗受阻或触发安全拦截");
            return false;
        }
        return true;
    }

    if (mode == "open_phone") {
        const auto res = petit::services::PhoneMenuService::open_phone_menu(sctx, fp, policy);
        if (!res.ok) {
            petit::detail::emit_warn(ctx, "PetitGuardInterruptAction(open_phone) 未能打开手机菜单: " + res.message);
        }
        return res.ok;
    }

    if (mode == "return_hud") {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        fp.reset_for_frame(cap.value.view(), 1);
        if (petit::services::PhoneMenuService::is_main_world_hud(sctx, fp)) {
            return true;
        }
        if (petit::services::PhoneMenuService::is_phone_menu_open(sctx, fp)) {
            return petit::services::PhoneMenuService::close_phone_menu(sctx, fp, policy).ok;
        }

        petit::services::OverlayGuard guard{};
        petit::services::OverlayEvalOptions opts{};
        opts.check_network_modal = true;
        opts.check_blocking_overlays = true;
        opts.check_friend_summary = true;
        opts.check_incoming_call = true;
        const auto verdict = guard.evaluate_overlay(fp, sctx, policy, ctx.clock->now_s(), opts);
        if (verdict.kind == petit::services::OverlayKind::PaymentRiskBlocked) {
            petit::detail::emit_warn(
                ctx, "[GUARD_PAYMENT_RISK_BLOCKED] return_hud 命中付费/退出风险弹窗，已零点击阻断");
            return false;
        }
        if (verdict.kind == petit::services::OverlayKind::NetworkFatalRisk) {
            (void)guard.handle_overlay(sctx, fp, verdict, policy);
            ctx.post_stop();
            return false;
        }
        if (verdict.requires_stop) {
            ctx.post_stop();
            return false;
        }
        if (verdict.detected() && !verdict.safe_to_act) {
            return false;
        }
        if (verdict.detected() && verdict.safe_to_act) {
            const auto handled = guard.handle_overlay(sctx, fp, verdict, policy);
            if (handled.blocked_unsafe || handled.requires_stop) {
                if (handled.requires_stop) ctx.post_stop();
                return false;
            }
        }

        petit::services::PhoneExitOptions exit_opts{};
        exit_opts.close_phone_if_open = true;
        exit_opts.close_x_threshold = 0.78;
        exit_opts.wait_timeout_s = 2.0;
        const auto still_in_subapp = [&ctx](const ImageView& fv) -> bool {
            if (petit::detail::is_main_world_hud(ctx, fv) ||
                petit::detail::is_phone_menu_open(ctx, fv) ||
                petit::routine::has_reward_popup_overlay(ctx, fv)) {
                return false;
            }
            if (ctx.ocr != nullptr && ctx.mapper != nullptr) {
                const Rect modal_roi = ctx.mapper->roi("center_dialog").clamped(fv.width(), fv.height());
                const auto texts = petit::perception::extract_ocr_texts(petit::detail::ocr_roi(ctx, fv, modal_roi));
                if (petit::perception::UiLexicon::instance().has_panel_close_forbid(texts) ||
                    petit::perception::UiLexicon::instance().has_exit_forbid(texts)) {
                    return false;
                }
            }
            return true;
        };
        return petit::services::PhoneMenuService::close_subapp_and_phone_to_world(
                   sctx, fp, guard, still_in_subapp, policy, exit_opts)
            .ok;
    }

    if (mode == "guard_all") {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        const ImageView fv = cap.value.view();
        fp.reset_for_frame(fv, 1);
        petit::services::OverlayGuard guard{};
        petit::services::OverlayEvalOptions opts{};
        opts.check_network_modal = true;
        opts.check_blocking_overlays = true;
        opts.check_friend_summary = true;
        opts.check_incoming_call = true;
        const auto verdict = guard.evaluate_overlay(fp, sctx, policy, ctx.clock->now_s(), opts);
        if (!verdict.detected()) {
            return true;
        }
        if (verdict.kind == petit::services::OverlayKind::PaymentRiskBlocked) {
            petit::detail::emit_warn(
                ctx, "[GUARD_PAYMENT_RISK_BLOCKED] guard_all 命中付费/退出风险词，已零点击安全阻断");
            return false;
        }
        if (verdict.kind == petit::services::OverlayKind::NetworkDisconnect) {
            petit::NetworkReconnectGuard net_guard{};
            const auto nr = net_guard.check_and_recover(ctx, fv, nullptr, /*require_visual_hint=*/false);
            if (nr.is_fatal()) {
                ctx.post_stop();
            }
            return nr.ok_to_continue();
        }
        const auto handled = guard.handle_overlay(sctx, fp, verdict, policy);
        if (handled.requires_stop) {
            ctx.post_stop();
        }
        if (handled.blocked_unsafe || handled.requires_stop || handled.circuit_open) {
            return false;
        }
        return handled.cleared || handled.handled;
    }

    if (mode == "abort_after_guard") {
        // 声明式 Pipeline 终态失败兜底：检查是否命中阻断/断网弹窗并按需停机，但始终返回 false，
        // 严禁把入口/关键步骤失败静默记为 SUCCEEDED。
        if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
            const ImageView fv = cap.value.view();
            fp.reset_for_frame(fv, 1);
            petit::services::OverlayGuard guard{};
            petit::services::OverlayEvalOptions opts{};
            opts.check_network_modal = true;
            opts.check_blocking_overlays = true;
            opts.check_friend_summary = true;
            opts.check_incoming_call = true;
            const auto verdict = guard.evaluate_overlay(fp, sctx, policy, ctx.clock->now_s(), opts);
            if (verdict.kind == petit::services::OverlayKind::PaymentRiskBlocked) {
                bool left_tracker_false_positive = false;
                if (sctx.ocr.valid() && petit::services::PhoneMenuService::is_main_world_hud(sctx, fp)) {
                    const auto mres = fp.get_ocr_roi(sctx.ocr, ctx.mapper->roi("blocking_modal"));
                    const auto pres = fp.get_ocr_roi(sctx.ocr, ctx.mapper->roi("blocking_prompt"));
                    if (mres.ok() && pres.ok()) {
                        left_tracker_false_positive = is_left_tracker_only_payment_false_positive(
                            /*is_main_world_hud=*/true,
                            mres.value,
                            pres.value,
                            *ctx.mapper,
                            &sctx.active_lexicon());
                    }
                }
                if (left_tracker_false_positive) {
                    PETIT_DBG_LOG(ctx, "[ABORT_AFTER_GUARD] 忽略主世界左侧任务追踪栏付费词误命中");
                } else {
                    petit::detail::emit_warn(
                        ctx, "[GUARD_PAYMENT_RISK_BLOCKED] 失败兜底检测到付费/退出风险词，已零点击阻断");
                }
            } else if (verdict.requires_stop || verdict.kind == petit::services::OverlayKind::NetworkFatalRisk) {
                ctx.post_stop();
            }
        }
        if (!custom_reason.empty()) {
            petit::detail::emit_warn(ctx, "[PIPELINE_ABORT_AFTER_GUARD] " + custom_reason);
        } else {
            petit::detail::emit_warn(ctx, "[PIPELINE_ABORT_AFTER_GUARD] 声明式节点关键路径未命中，已终止并上报失败");
        }
        return false;
    }

    petit::detail::emit_warn(ctx, "PetitGuardInterruptAction 收到未知 mode: " + mode);
    return false;
}

bool run_masked_input_action(TaskContext& ctx, std::string_view param_json) {
    std::string raw_star_code;
    std::optional<Rect> input_roi;
    if (!petit::common::is_whitespace_only(param_json)) {
        const auto parsed = petit::parse_json(param_json);
        if (parsed.ok() && parsed.value.is_object()) {
            if (const auto* cv = parsed.value.find("star_code"); cv != nullptr && cv->is_string()) {
                raw_star_code = cv->as_string();
            }
            if (ctx.mapper != nullptr) {
                if (const auto* rv = parsed.value.find("input_roi_720");
                    rv != nullptr && rv->is_array() && rv->as_array().size() >= 4u) {
                    const auto& a = rv->as_array();
                    if (a[0].is_number() && a[1].is_number() && a[2].is_number() && a[3].is_number()) {
                        const double x = a[0].as_double(), y = a[1].as_double();
                        const double w = a[2].as_double(), h = a[3].as_double();
                        if (std::isfinite(x) && std::isfinite(y) && std::isfinite(w) && std::isfinite(h) &&
                            w > 0.0 && h > 0.0) {
                            input_roi = ctx.mapper->map_720(x, y, w, h);
                        }
                    }
                }
            }
        }
    }

    const std::string normalized = validate_and_normalize_masked_star_code(raw_star_code);
    if (normalized.empty()) {
        // 严禁在日志中回显原始星码字符串，仅报告格式校验失败。
        petit::detail::emit_err(ctx, "星码为空或格式非法（需 4–32 位字母数字或连字符），已拦截输入");
        return false;
    }

    const std::string masked = petit::mask_star_code(normalized);
    if (!ctx.touch || !ctx.text_input || !ctx.mapper || ctx.should_stop()) {
        petit::detail::emit_warn(ctx, "脱敏星码输入 [" + masked + "] 缺少触控/文本输入上下文或任务已停止");
        return false;
    }

    std::optional<Point> click_pt;
    if (input_roi.has_value()) {
        click_pt = input_roi->center();
    }
    if (ctx.frames != nullptr && ctx.ocr != nullptr) {
        if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
            const ImageView fv = cap.value.view();
            const Rect search_roi =
                input_roi.has_value()
                    ? input_roi->clamped(fv.width(), fv.height())
                    : Rect{0, 0, fv.width(), fv.height()};
            if (!search_roi.empty()) {
                if (auto hit = petit::detail::find_ocr_roi(
                        ctx, fv, search_roi, {"输入星空码", "星空码", "输入星码", "拜访码", "请输入", "搜索"});
                    hit.has_value() && !hit->box.empty()) {
                    click_pt = hit->box.center();
                }
            }
        }
    }
    if (!click_pt.has_value()) {
        // 严禁在未确认星码输入框的未知界面盲点固定坐标注入敏感星码。
        petit::detail::emit_warn(ctx, "脱敏星码输入 [" + masked + "] 未定位到星码输入框，已安全拦截输入");
        return false;
    }

    if (!ctx.touch->click(click_pt->x, click_pt->y)) {
        petit::detail::emit_warn(ctx, "脱敏星码输入 [" + masked + "] 点击输入框失败");
        return false;
    }
    if (ctx.clock != nullptr) {
        ctx.clock->sleep_s(0.35);
    }
    if (ctx.should_stop()) {
        return false;
    }
    if (!ctx.text_input->input_text(normalized)) {
        petit::detail::emit_warn(ctx, "脱敏星码输入 [" + masked + "] 文本注入失败");
        return false;
    }
    petit::detail::emit_info(ctx, "已完成脱敏星码输入 [" + masked + "]");
    return true;
}

const ActionReg* get_registered_actions(std::size_t& out_count) {
    out_count = std::size(kActions);
    return kActions;
}

} // namespace petit::agent_rt
