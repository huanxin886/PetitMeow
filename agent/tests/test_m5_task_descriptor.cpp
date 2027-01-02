#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>

// 物理验证 task_descriptor.hpp 归属 L0 petit_common（本单测仅链接 petit_common，零上层依赖）。
#include "petit/common/runtime/task_descriptor.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"

namespace {

using petit::common::TaskDescriptor;
using petit::common::TaskMaturity;

// 编译期守门：锁定 65 项表大小与核心字符串转换常量表达式能力。
static_assert(petit::common::kTaskDescriptors.size() == 65u, "任务表必须精确包含 65 项任务");
static_assert(petit::common::to_string(TaskMaturity::Stable) == "stable");
static_assert(petit::common::to_string(TaskMaturity::New) == "new");
static_assert(petit::common::to_string(TaskMaturity::Experimental) == "experimental");
static_assert(petit::common::find_task_descriptor("PetitPlanetBlueprintBuild") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitPlanetBlueprintBuild")->maturity ==
              TaskMaturity::Experimental);
static_assert(petit::common::find_task_descriptor("PetitExtStarAnchor") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitExtStarAnchor")->domain == "routine");
static_assert(petit::common::find_task_descriptor("PetitExtStarAnchor")->maturity == TaskMaturity::Experimental);
static_assert(petit::common::find_task_descriptor("PetitExtLucaTree") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitExtendedDaily") == nullptr);
static_assert(petit::common::find_task_descriptor_for_action("PetitExtendedDaily") != nullptr);
static_assert(petit::common::find_task_descriptor_for_action("PetitExtendedDaily")->domain == "routine");
static_assert(petit::common::find_task_descriptor_for_action("PetitExtendedDaily")->maturity ==
              TaskMaturity::Experimental);
static_assert(petit::common::find_task_descriptor("PetitInlandLakeFishing")->domain == "fishing");
static_assert(petit::common::find_task_descriptor("PetitSixPondFishing") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitSixPondFishing")->domain == "fishing");
static_assert(petit::common::find_task_descriptor("PetitSixPondFishing")->maturity == TaskMaturity::Experimental);
static_assert(petit::common::find_task_descriptor("PetitSixPondCalibrate") == nullptr);
static_assert(petit::common::find_task_descriptor("PetitAutoFlowerPicking") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitAutoFlowerPicking")->domain == "flower");
static_assert(petit::common::find_task_descriptor("PetitAutoFlowerPicking")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitFlowerPlacement") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitFlowerPlacement")->domain == "flower");
static_assert(petit::common::find_task_descriptor("PetitFlowerPlacement")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.flower_placement") != nullptr);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.flower_placement")->domain == "flower");
static_assert(petit::common::find_task_descriptor("PetitOpenMeteors")->domain == "routine");
static_assert(petit::common::find_task_descriptor("PetitDailyFriendChat") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitDailyFriendChat")->domain == "routine");
static_assert(petit::common::find_task_descriptor("PetitDailyFriendChat")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitDailyNeighbor") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitDailyNeighbor")->domain == "routine");
static_assert(petit::common::find_task_descriptor("PetitDailyNeighbor")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitNeighborPreferenceScan") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitNeighborPreferenceScan")->domain == "routine");
static_assert(petit::common::find_task_descriptor("PetitNeighborPreferenceScan")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitFurnitureDyeing") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitFurnitureDyeing")->domain == "routine");
static_assert(petit::common::find_task_descriptor("PetitFurnitureDyeing")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.dye_furniture") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitGlenSellDailyFish")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitGlenSellDishes") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitGlenSellDishes")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitGlenSellDishes")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitCookingInventoryScan") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitCookingInventoryScan")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitCookingInventoryScan")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitCookingRecipeScan") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitCookingRecipeScan")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitCookingRecipeScan")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitRecipeExplore") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitRecipeExplore")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitRecipeExplore")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitShopItemScan") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitShopItemScan")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitShopItemScan")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.shop_item_scan") != nullptr);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.shop_item_scan")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitStaminaResupply")->domain == "craft_shop");
static_assert(petit::common::find_task_descriptor("PetitRhythmChallenge")->domain == "explore");
static_assert(petit::common::find_task_descriptor("PetitMusicPlay") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitMusicPlay")->domain == "explore");
static_assert(petit::common::find_task_descriptor("PetitMusicPlay")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.music_play") != nullptr);
static_assert(petit::common::find_task_descriptor_for_action("maapetit.music_play")->name == "PetitMusicPlay");
static_assert(petit::common::find_task_descriptor("PetitIslandHdStitch") != nullptr);
static_assert(petit::common::find_task_descriptor("PetitIslandHdStitch")->domain == "nav");
static_assert(petit::common::find_task_descriptor("PetitIslandHdStitch")->maturity == TaskMaturity::New);
static_assert(petit::common::find_task_descriptor("PetitUnknownTask") == nullptr);

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void expect_eq_sv(std::string_view got, std::string_view want, const char* msg) {
    if (got != want) {
        std::cerr << "[FAIL] " << msg << ": got=\"" << got << "\" want=\"" << want << "\"\n";
        ++g_failures;
    }
}

void test_descriptor_table_integrity_and_distribution() {
    std::set<std::string_view> seen_names;
    std::map<std::string_view, int> domain_counts;
    int stable_count = 0;
    int new_count = 0;
    int exp_count = 0;

    std::set<std::string_view> new_names;
    std::set<std::string_view> exp_names;

    for (const TaskDescriptor& d : petit::common::kTaskDescriptors) {
        expect_true(!d.name.empty(), "task name must be non-empty");
        expect_true(!d.domain.empty(), "task domain must be non-empty");
        expect_true(seen_names.insert(d.name).second, "task name must be unique");
        domain_counts[d.domain] += 1;

        switch (d.maturity) {
        case TaskMaturity::Stable:
            ++stable_count;
            break;
        case TaskMaturity::New:
            ++new_count;
            new_names.insert(d.name);
            break;
        case TaskMaturity::Experimental:
            ++exp_count;
            exp_names.insert(d.name);
            break;
        }

        // 查找往返一致性
        const TaskDescriptor* found = petit::common::find_task_descriptor(d.name);
        expect_true(found != nullptr, "find_task_descriptor must hit every table entry");
        if (found != nullptr) {
            expect_eq_sv(found->name, d.name, "found.name");
            expect_eq_sv(found->domain, d.domain, "found.domain");
            expect_true(found->maturity == d.maturity, "found.maturity");
        }
    }

    expect_true(seen_names.size() == 65u, "exactly 65 unique tasks");
    expect_true(stable_count == 27, "exactly 27 stable tasks");
    expect_true(new_count == 28, "exactly 28 new tasks");
    expect_true(exp_count == 10, "exactly 10 experimental tasks");

    const std::set<std::string_view> expected_exp = {
        "PetitExtStarAnchor",
        "PetitExtYunguoCommission",
        "PetitExtCropMarket",
        "PetitExtPhoto78",
        "PetitExtRebelStone",
        "PetitExtNpcGift",
        "PetitExtLucaTree",
        "PetitPlanetBlueprintBuild",
        "PetitInspectUI",
        "PetitSixPondFishing",
    };
    const std::set<std::string_view> expected_new = {
        "PetitInlandLakeFishing",
        "PetitAlbumSync",
        "PetitOpenMeteors",
        "PetitDailyFriendChat",
        "PetitDailyNeighbor",
        "PetitNeighborPreferenceScan",
        "PetitBackpackScan",
        "PetitFurnitureDyeing",
        "PetitValueCook",
        "PetitCookingInventoryScan",
        "PetitCookingRecipeScan",
        "PetitRecipeExplore",
        "PetitCraftQueue",
        "PetitShopItemScan",
        "PetitGlenSellDailyFish",
        "PetitGlenSellDishes",
        "PetitStaminaResupply",
        "PetitCoastalPickup",
        "PetitCustomSequence",
        "PetitRhythmChallenge",
        "PetitMusicPlay",
        "PetitAutoWoodcutting",
        "PetitWoodcutPickup",
        "PetitIslandMapInit",
        "PetitIslandMapUpdate",
        "PetitIslandHdStitch",
        "PetitAutoFlowerPicking",
        "PetitFlowerPlacement",
    };
    expect_true(exp_names == expected_exp, "experimental task set matches 9-task table");
    expect_true(new_names == expected_new, "new task set matches 14-task table");

    // 9 业务域精确计数（与 65 任务模块化域对齐）
    const std::map<std::string_view, int> expected_domains = {
        {"lifecycle", 4},
        {"fishing", 7},
        {"routine", 22},
        {"craft_shop", 12},
        {"explore", 12},
        {"woodcutting", 2},
        {"nav", 3},
        {"blueprint", 1},
        {"flower", 2},
    };
    expect_true(domain_counts == expected_domains, "9 domain counts match 48-task table");

    // 与 L0 telemetry::action_maturity 交叉核对，防止双表漂移
    for (const TaskDescriptor& d : petit::common::kTaskDescriptors) {
        expect_true(petit::common::action_maturity(d.name) == d.maturity,
                    "action_maturity must agree with kTaskDescriptors");
    }
    expect_true(petit::common::action_maturity("PetitStartGame") == TaskMaturity::Stable,
                "PetitStartGame maturity agrees with PetitStartApp");
    expect_true(petit::common::action_maturity("PetitExtendedDaily") == TaskMaturity::Experimental,
                "PetitExtendedDaily shared C++ action keeps Experimental maturity");
}

void test_lookup_and_task_result_enrichment() {
    expect_true(petit::common::find_task_descriptor("") == nullptr, "empty lookup returns nullptr");
    expect_true(petit::common::find_task_descriptor("PetitNonExistent") == nullptr, "unknown returns nullptr");
    expect_true(petit::common::find_task_descriptor("PetitUnknownInternalAction") == nullptr,
                "internal micro action is not in 42 user task table");

    const TaskDescriptor* flower_desc = petit::common::find_task_descriptor("PetitAutoFlowerPicking");
    expect_true(flower_desc != nullptr, "PetitAutoFlowerPicking resolves");
    if (flower_desc != nullptr) {
        expect_eq_sv(flower_desc->domain, "flower", "flower task domain");
        expect_true(flower_desc->maturity == TaskMaturity::New, "flower task maturity");
    }

    const TaskDescriptor* start_desc = petit::common::find_task_descriptor_for_action("PetitStartGame");
    expect_true(start_desc != nullptr, "PetitStartGame resolves via action alias");
    if (start_desc != nullptr) {
        expect_eq_sv(start_desc->name, "PetitStartApp", "start alias task name");
        expect_eq_sv(start_desc->domain, "lifecycle", "start alias domain");
        expect_true(start_desc->maturity == TaskMaturity::Stable, "start alias maturity");
    }

    // 验证通用 TASK_RESULT 序列化附加 "domain" 与 "maturity" 且保留全部既有字段
    petit::common::TaskResultPayload payload{};
    payload.execution_id = "exec-m5";
    payload.task_instance_id = "inst-m5";
    payload.task_attempt = 2;
    payload.display_generation = 9;
    payload.action = "PetitInlandLakeFishing";
    payload.ok = true;
    payload.outcome = "SUCCEEDED";
    payload.stage = "completed";
    payload.detail = "done";
    payload.elapsed_ms = 1234;
    payload.is_fallback = false;

    const std::string base_json = petit::common::format_task_result_json(payload);
    const std::string enriched_json =
        petit::common::enrich_task_result_json_with_descriptor(base_json, payload.action);
    const auto parsed = petit::parse_json(enriched_json);
    expect_true(parsed.ok() && parsed.value.is_object(), "enriched TASK_RESULT is valid JSON object");
    if (parsed.ok() && parsed.value.is_object()) {
        const auto& o = parsed.value;
        expect_eq_sv(o.find("action") ? o.find("action")->as_string() : "", "PetitInlandLakeFishing", "action kept");
        expect_eq_sv(o.find("executionId") ? o.find("executionId")->as_string() : "", "exec-m5", "executionId kept");
        expect_true(o.find("ok") != nullptr && o.find("ok")->as_bool(false), "ok kept");
        expect_true(o.find("success") != nullptr && o.find("success")->as_bool(false), "success kept");
        expect_eq_sv(o.find("outcome") ? o.find("outcome")->as_string() : "", "SUCCEEDED", "outcome kept");
        expect_eq_sv(o.find("domain") ? o.find("domain")->as_string() : "", "fishing", "domain attached");
        expect_eq_sv(o.find("maturity") ? o.find("maturity")->as_string() : "", "new", "maturity attached");
    }

    // 验证实验任务与 PetitStartGame 别名透传
    const std::string exp_enriched = petit::common::enrich_task_result_json_with_descriptor(
        R"({"action":"PetitPlanetBlueprintBuild","ok":true})", "PetitPlanetBlueprintBuild");
    const auto exp_parsed = petit::parse_json(exp_enriched);
    expect_true(exp_parsed.ok() && exp_parsed.value.is_object(), "experimental enriched JSON valid");
    if (exp_parsed.ok() && exp_parsed.value.is_object()) {
        expect_eq_sv(exp_parsed.value.find("domain")->as_string(), "blueprint", "blueprint domain");
        expect_eq_sv(exp_parsed.value.find("maturity")->as_string(), "experimental", "blueprint maturity");
    }

    const std::string start_enriched = petit::common::enrich_task_result_json_with_descriptor(
        R"({"action":"PetitStartGame","ok":true,"worldReady":true})", "PetitStartGame");
    const auto start_parsed = petit::parse_json(start_enriched);
    expect_true(start_parsed.ok() && start_parsed.value.is_object(), "start game enriched JSON valid");
    if (start_parsed.ok() && start_parsed.value.is_object()) {
        expect_eq_sv(start_parsed.value.find("domain")->as_string(), "lifecycle", "start game domain");
        expect_eq_sv(start_parsed.value.find("maturity")->as_string(), "stable", "start game maturity");
        expect_true(start_parsed.value.find("worldReady")->as_bool(false), "worldReady preserved");
    }

    const std::string flower_enriched = petit::common::enrich_task_result_json_with_descriptor(
        R"({"action":"PetitAutoFlowerPicking","ok":true})", "PetitAutoFlowerPicking");
    const auto flower_parsed = petit::parse_json(flower_enriched);
    expect_true(flower_parsed.ok() && flower_parsed.value.is_object(), "flower enriched JSON valid");
    if (flower_parsed.ok() && flower_parsed.value.is_object()) {
        expect_eq_sv(flower_parsed.value.find("domain")->as_string(), "flower", "flower domain");
        expect_eq_sv(flower_parsed.value.find("maturity")->as_string(), "new", "flower maturity");
    }

    const std::string ext_action_enriched = petit::common::enrich_task_result_json_with_descriptor(
        R"({"action":"PetitExtendedDaily","ok":true})", "PetitExtendedDaily", "PetitExtStarAnchor");
    const auto ext_action_parsed = petit::parse_json(ext_action_enriched);
    expect_true(ext_action_parsed.ok() && ext_action_parsed.value.is_object(), "shared extended daily enriched JSON valid");
    if (ext_action_parsed.ok() && ext_action_parsed.value.is_object()) {
        expect_eq_sv(ext_action_parsed.value.find("domain")->as_string(), "routine", "extended daily domain");
        expect_eq_sv(ext_action_parsed.value.find("maturity")->as_string(), "experimental", "extended daily maturity");
    }

    // 未命中动作与非法 JSON 安全原样透传
    const std::string passthrough = petit::common::enrich_task_result_json_with_descriptor(
        R"({"action":"PetitUnknownInternalAction","ok":true})", "PetitUnknownInternalAction");
    expect_eq_sv(passthrough, R"({"action":"PetitUnknownInternalAction","ok":true})", "unknown action passthrough");

    const std::string malformed = petit::common::enrich_task_result_json_with_descriptor(
        "not-json", "PetitClaimMail");
    expect_eq_sv(malformed, "not-json", "malformed payload passthrough");
}

} // namespace

int main() {
    test_descriptor_table_integrity_and_distribution();
    test_lookup_and_task_result_enrichment();
    if (g_failures != 0) {
        std::cerr << "[FAIL] test_m5_task_descriptor: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "[PASS] test_m5_task_descriptor: 65 descriptors (27 stable / 28 new / 10 experimental) verified\n";
    return 0;
}
