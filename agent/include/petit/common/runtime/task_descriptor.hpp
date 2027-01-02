#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"

namespace petit::common {

// 复用 L0 telemetry.hpp 中已定义的 TaskMaturity（Stable / New / Experimental），避免同命名空间重定义。
constexpr std::string_view to_string(TaskMaturity maturity) noexcept {
    return task_maturity_to_string(maturity);
}

// 65 项对外任务的静态只读元数据（对齐 9 业务域与 8 大 PI 分组）。
struct TaskDescriptor {
    std::string_view name;
    std::string_view domain;
    TaskMaturity maturity;
};

inline constexpr std::size_t kTaskDescriptorCount = 65;

inline constexpr std::array<TaskDescriptor, kTaskDescriptorCount> kTaskDescriptors = {{
    // lifecycle (4): 3 stable, 1 experimental
    {"PetitStartApp", "lifecycle", TaskMaturity::Stable},
    {"PetitStopApp", "lifecycle", TaskMaturity::Stable},
    {"PetitAutoRecovery", "lifecycle", TaskMaturity::Stable},
    {"PetitInspectUI", "lifecycle", TaskMaturity::Experimental},

    // fishing (7): 5 stable, 1 new, 1 experimental
    {"PetitFixedFishing", "fishing", TaskMaturity::Stable},
    {"PetitCoastalFishing", "fishing", TaskMaturity::Stable},
    {"PetitRiverFishing", "fishing", TaskMaturity::Stable},
    {"PetitBazaarBridgeFishing", "fishing", TaskMaturity::Stable},
    {"PetitAutoReel", "fishing", TaskMaturity::Stable},
    {"PetitInlandLakeFishing", "fishing", TaskMaturity::New},
    {"PetitSixPondFishing", "fishing", TaskMaturity::Experimental},

    // routine (22): 8 stable, 7 new, 7 experimental
    {"PetitClaimMail", "routine", TaskMaturity::Stable},
    {"PetitClaimEvents", "routine", TaskMaturity::Stable},
    {"PetitClaimFootprints", "routine", TaskMaturity::Stable},
    {"PetitClaimEncyclopedia", "routine", TaskMaturity::Stable},
    {"PetitClaimBazaarDaily", "routine", TaskMaturity::Stable},
    {"PetitVisitStarCode", "routine", TaskMaturity::Stable},
    {"PetitRedeemCodes", "routine", TaskMaturity::Stable},
    {"PetitNpcChat", "routine", TaskMaturity::Stable},
    {"PetitAlbumSync", "routine", TaskMaturity::New},
    {"PetitOpenMeteors", "routine", TaskMaturity::New},
    {"PetitDailyFriendChat", "routine", TaskMaturity::New},
    {"PetitDailyNeighbor", "routine", TaskMaturity::New},
    {"PetitNeighborPreferenceScan", "routine", TaskMaturity::New},
    {"PetitBackpackScan", "routine", TaskMaturity::New},
    {"PetitFurnitureDyeing", "routine", TaskMaturity::New},
    {"PetitExtStarAnchor", "routine", TaskMaturity::Experimental},
    {"PetitExtYunguoCommission", "routine", TaskMaturity::Experimental},
    {"PetitExtCropMarket", "routine", TaskMaturity::Experimental},
    {"PetitExtPhoto78", "routine", TaskMaturity::Experimental},
    {"PetitExtRebelStone", "routine", TaskMaturity::Experimental},
    {"PetitExtNpcGift", "routine", TaskMaturity::Experimental},
    {"PetitExtLucaTree", "routine", TaskMaturity::Experimental},

    // craft_shop (12): 3 stable, 9 new
    {"PetitAutoCooking", "craft_shop", TaskMaturity::Stable},
    {"PetitValueCook", "craft_shop", TaskMaturity::New},
    {"PetitCookingInventoryScan", "craft_shop", TaskMaturity::New},
    {"PetitCookingRecipeScan", "craft_shop", TaskMaturity::New},
    {"PetitRecipeExplore", "craft_shop", TaskMaturity::New},
    {"PetitAssistCrafting", "craft_shop", TaskMaturity::Stable},
    {"PetitCraftQueue", "craft_shop", TaskMaturity::New},
    {"PetitShopBulkBuy", "craft_shop", TaskMaturity::Stable},
    {"PetitShopItemScan", "craft_shop", TaskMaturity::New},
    {"PetitGlenSellDailyFish", "craft_shop", TaskMaturity::New},
    {"PetitGlenSellDishes", "craft_shop", TaskMaturity::New},
    {"PetitStaminaResupply", "craft_shop", TaskMaturity::New},

    // explore (12): 8 stable, 4 new
    {"PetitExplorationAssist", "explore", TaskMaturity::Stable},
    {"PetitAutoPickup", "explore", TaskMaturity::Stable},
    {"PetitAutoBugCatch", "explore", TaskMaturity::Stable},
    {"PetitAutoTongs", "explore", TaskMaturity::Stable},
    {"PetitAutoRhythm", "explore", TaskMaturity::Stable},
    {"PetitAutoEat", "explore", TaskMaturity::Stable},
    {"PetitAutoDialogue", "explore", TaskMaturity::Stable},
    {"PetitAutoNavigate", "explore", TaskMaturity::Stable},
    {"PetitCoastalPickup", "explore", TaskMaturity::New},
    {"PetitCustomSequence", "explore", TaskMaturity::New},
    {"PetitRhythmChallenge", "explore", TaskMaturity::New},
    {"PetitMusicPlay", "explore", TaskMaturity::New},

    // woodcutting (2): 2 new
    {"PetitAutoWoodcutting", "woodcutting", TaskMaturity::New},
    {"PetitWoodcutPickup", "woodcutting", TaskMaturity::New},

    // nav (3): 3 new
    {"PetitIslandMapInit", "nav", TaskMaturity::New},
    {"PetitIslandMapUpdate", "nav", TaskMaturity::New},
    {"PetitIslandHdStitch", "nav", TaskMaturity::New},

    // blueprint (1): 1 experimental
    {"PetitPlanetBlueprintBuild", "blueprint", TaskMaturity::Experimental},

    // flower (2): 2 new
    {"PetitAutoFlowerPicking", "flower", TaskMaturity::New},
    {"PetitFlowerPlacement", "flower", TaskMaturity::New},
}};

// 按 PI 任务名严格查找静态只读描述符；未命中返回 nullptr。
constexpr const TaskDescriptor* find_task_descriptor(std::string_view name) noexcept {
    for (const auto& desc : kTaskDescriptors) {
        if (desc.name == name) {
            return &desc;
        }
    }
    return nullptr;
}

// 共享扩展日常 C++ 执行引擎的兼容描述符：7 项 PetitExt* 复用同一 CustomAction "PetitExtendedDaily"。
inline constexpr TaskDescriptor kLegacyExtendedDailyDescriptor{
    "PetitExtendedDaily",
    "routine",
    TaskMaturity::Experimental,
};

// 按自定义动作名解析任务描述符：优先直接匹配 48 任务主表，
// 对入口名与动作名不同的共享/别名引擎（PetitStartGame / PetitExtendedDaily）做兼容映射。
constexpr const TaskDescriptor* find_task_descriptor_for_action(std::string_view action_name) noexcept {
    if (const auto* direct = find_task_descriptor(action_name); direct != nullptr) {
        return direct;
    }
    if (action_name == "PetitStartGame") {
        return find_task_descriptor("PetitStartApp");
    }
    if (action_name == "PetitExtendedDaily") {
        return &kLegacyExtendedDailyDescriptor;
    }
    if (action_name == "maapetit.flower_placement") {
        return find_task_descriptor("PetitFlowerPlacement");
    }
    if (action_name == "maapetit.shop_item_scan") {
        return find_task_descriptor("PetitShopItemScan");
    }
    if (action_name == "maapetit.dye_furniture") {
        return find_task_descriptor("PetitFurnitureDyeing");
    }
    if (action_name == "maapetit.music_play") {
        return find_task_descriptor("PetitMusicPlay");
    }
    return nullptr;
}

// 向 TASK_RESULT JSON 对象附加只读扩展字段 "domain" 与 "maturity"，保持其余既有键名与结构完全不变。
inline bool attach_task_descriptor_fields(JsonValue& obj, const TaskDescriptor& desc) {
    if (!obj.is_object()) {
        return false;
    }
    obj.set("domain", std::string(desc.domain));
    obj.set("maturity", std::string(to_string(desc.maturity)));
    return true;
}

// 若 action_name（或回落 task_name）命中 48 任务元数据表，则为 TASK_RESULT JSON 附加 "domain" 与 "maturity"。
// 任何未命中或非 JSON 对象输入均原样透传，保证严格向后兼容。
inline std::string enrich_task_result_json_with_descriptor(
    std::string_view json_payload,
    std::string_view action_name,
    std::string_view fallback_task_name = {}) {
    const TaskDescriptor* desc = find_task_descriptor_for_action(action_name);
    if (desc == nullptr && !fallback_task_name.empty()) {
        desc = find_task_descriptor(fallback_task_name);
    }
    if (desc == nullptr) {
        return std::string(json_payload);
    }
    auto parsed = petit::parse_json(json_payload);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return std::string(json_payload);
    }
    attach_task_descriptor_fields(parsed.value, *desc);
    return parsed.value.dump();
}

} // namespace petit::common
