#include "petit/maa_agent_runtime.hpp"

#include <cmath>
#include <iterator>
#include <string>
#include <string_view>

#include "petit/blueprint/task_blueprint_build.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/cooking_task.hpp"
#include "petit/flower_placement.hpp"
#include "petit/glen_sell.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/pond.hpp"
#include "petit/portable_appliance.hpp"
#include "petit/shop_craft.hpp"
#include "petit/stamina_resupply.hpp"
#include "petit/task_album_sync.hpp"
#include "petit/task_custom_sequence.hpp"
#include "petit/task_open_meteors.hpp"
#include "petit/tasks.hpp"
#include "petit/task_routine_ext.hpp"
#include "petit/task_star_visit.hpp"
#include "petit/tasks_v2.hpp"
#include "tasks/lifecycle/recovery_in_place.hpp"
#include "tasks/lifecycle/recovery_star_code.hpp"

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
    const auto r = petit::run_auto_cook_task(ctx, petit::AutoCookTaskConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_assist_crafting, "PetitAssistCrafting", true, {
    const auto r = petit::run_assist_crafting(ctx, petit::AssistCraftingConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_shop_bulk_buy, "PetitShopBulkBuy", true, {
    const auto r = petit::run_shop_bulk_buy(ctx, petit::ShopBulkBuyConfig::from_json(p));
    rt->log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_glen_sell_daily_fish, "PetitGlenSellDailyFish", true, {
    const auto r = petit::run_glen_sell_daily_fish(ctx, petit::GlenSellConfig::from_json(p));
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
DEFINE_ACTION(act_auto_woodcutting, "PetitAutoWoodcutting", true, {
    return petit::run_auto_woodcutting(ctx, petit::nav::AutoWoodcuttingConfig::from_json(p));
})
DEFINE_ACTION(act_auto_flower_picking, "PetitAutoFlowerPicking", true, {
    return petit::run_auto_flower_picking(ctx, petit::nav::AutoFlowerPickingConfig::from_json(p));
})
DEFINE_ACTION(act_coastal_micro_step, "PetitCoastalMicroStep", true, {
    const auto r = petit::coastal::run_coastal_micro_slice(
        ctx, petit::coastal::CoastalMicroConfig::from_json(p));
    const std::string line = std::string("海岸短周期步进 [") +
                             petit::coastal::coastal_micro_outcome_to_string(r.outcome) + "]：" +
                             r.message + "（ticks=" + std::to_string(r.ticks_executed) +
                             "，钳子=" + std::to_string(r.tongs_caught) +
                             "，抛竿=" + std::to_string(r.casts_released) +
                             "，绕障=" + std::to_string(r.obstacle_bypasses) +
                             "，掉头=" + std::to_string(r.turnarounds) + "）";
    rt->log_user(r.ok ? "INFO" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_planet_blueprint_build, "PetitPlanetBlueprintBuild", false, {
    // DEFINE_ACTION 已通过 run_guarded_action 自动执行 S1 通用配置回执，
    // 此处仅执行严格只读蓝图加载、BPP 快照差分预演与 B1/B3 实机标定门禁拦截（零盲点落指）。
    const auto cfg = petit::blueprint::BlueprintBuildConfig::from_json(p);
    petit::blueprint::BlueprintBuildContext bp_ctx{};
    if (ctx.resolver != nullptr) {
        bp_ctx.overrides_dir = ctx.resolver->overrides_root();
    }
    bp_ctx.is_stopping = ctx.is_stopping;
    bp_ctx.log = ctx.log;
    const auto r = petit::blueprint::run_planet_blueprint_build(bp_ctx, cfg);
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
    {"maapetit.open_meteors", act_open_meteors},
    {"PetitNpcChat", act_npc_chat},
    {"PetitFixedFishing", act_fixed_fishing},
    {"PetitCoastalFishing", act_coastal_fishing},
    {"PetitRiverFishing", act_river_fishing},
    {"PetitInlandLakeFishing", act_pond_fishing},
    {"PetitBazaarBridgeFishing", act_bazaar_bridge_fishing},
    {"PetitCoastalPickup", act_coastal_pickup},
    {"PetitExplorationAssist", act_exploration_assist},
    {"PetitAutoCooking", act_auto_cooking},
    {"PetitAssistCrafting", act_assist_crafting},
    {"PetitShopBulkBuy", act_shop_bulk_buy},
    {"PetitGlenSellDailyFish", act_glen_sell_daily_fish},
    {"PetitPortableApplianceDeploy", act_portable_appliance_deploy},
    {"PetitPortableApplianceStow", act_portable_appliance_stow},
    {"PetitStaminaResupply", act_stamina_resupply},
    {"PetitAutoPickup", act_auto_pickup},
    {"PetitAutoBugCatch", act_auto_bug_catch},
    {"PetitAutoTongs", act_auto_tongs},
    {"PetitAutoRhythm", act_auto_rhythm},
    {"PetitRhythmChallenge", act_rhythm_challenge},
    {"PetitAutoReel", act_auto_reel},
    {"PetitAutoEat", act_auto_eat},
    {"PetitAutoDialogue", act_auto_dialogue},
    {"PetitAutoNavigate", act_auto_navigate},
    {"PetitAutoRecovery", act_auto_recovery},
    {"PetitInspectUI", act_inspect_ui},
    {"PetitIslandMapInit", act_island_map_init},
    {"PetitIslandMapUpdate", act_island_map_update},
    {"PetitAutoWoodcutting", act_auto_woodcutting},
    {"PetitAutoFlowerPicking", act_auto_flower_picking},
    {"PetitCoastalMicroStep", act_coastal_micro_step},
    {"PetitPlanetBlueprintBuild", act_planet_blueprint_build},
    {"PetitCustomSequence", act_custom_sequence},
    {"maapetit.flower_placement", act_flower_placement},
    {"PetitFlowerPlacement", act_flower_placement},
};

} // namespace

const ActionReg* get_registered_actions(std::size_t& out_count) {
    out_count = std::size(kActions);
    return kActions;
}

} // namespace petit::agent_rt
