#!/usr/bin/env python3
"""M5/P5 模块化 interface.json 编译器的 100% 语义等价性与守门回归测试。

验证要点：
1. 对比磁盘 `resource/interface.json` 与 `config/interface_src/` 内存编译结果逐字节一致（零漂移、无 BOM）。
2. 校验相对基线 `eabb5a54` 的不可变元数据与未变更任务/选项 100% 深度相等，同时锁定拆分与 8 大分组规整后的
   48 项任务（27 stable / 12 new / 9 experimental）、8 组结构、314 选项、8 套预设与 `manifest.json` 计数一致。
3. 校验 `config/interface_src/` 源码文件编码、单文件 <=800 行纪律与净瘦身 >=40%。
4. 校验 `--check` 零漂移模式（正常返回 0，漂移返回 1）及非法配置报错守门。
"""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import build_interface_json as compiler  # noqa: E402

BASELINE_REV = "eabb5a54"
SRC_DIR = REPO_ROOT / "config" / "interface_src"
I18N_DIR = REPO_ROOT / "config" / "docs_src" / "i18n"
OUT_PATH = REPO_ROOT / "resource" / "interface.json"
LOCALES_DIR = REPO_ROOT / "resource" / "locales"
MANIFEST_PATH = REPO_ROOT / "resource" / "manifest.json"

EXPECTED_EXT_DAILY_TASKS = {
    "PetitExtStarAnchor",
    "PetitExtYunguoCommission",
    "PetitExtCropMarket",
    "PetitExtPhoto78",
    "PetitExtRebelStone",
    "PetitExtNpcGift",
    "PetitExtLucaTree",
}
EXPECTED_EXPERIMENTAL = EXPECTED_EXT_DAILY_TASKS | {
    "PetitPlanetBlueprintBuild",
    "PetitInspectUI",
    "PetitSixPondFishing",
}
EXPECTED_NEW = {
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
}
EXPECTED_REMOVED_TASKS = {
    "PetitExtendedDaily",
}
EXPECTED_ADDED_TASKS = {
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
    "PetitRhythmChallenge",
    "PetitMusicPlay",
    "PetitWoodcutPickup",
    "PetitIslandHdStitch",
    "PetitAutoFlowerPicking",
    "PetitFlowerPlacement",
    "PetitSixPondFishing",
} | EXPECTED_EXT_DAILY_TASKS
EXPECTED_LABEL_CHANGES = {
    "PetitPlanetBlueprintBuild": ("星球蓝图自动建设（实验性）", "星球蓝图自动建设"),
}
EXPECTED_GROUPS = [
    ("game_control", "游戏启停", True),
    ("routine", "日常领取", True),
    ("periodic", "自动钓鱼", True),
    ("gathering", "采集与赶海", True),
    ("crafting", "制作与演奏", True),
    ("mapping", "地图与实用工具", True),
    ("assist", "常驻探索辅助", True),
    ("developer", "开发与调试", False),
]
EXPECTED_GROUP_TASKS: dict[str, list[str]] = {
    "game_control": ["PetitStartApp", "PetitStopApp"],
    "routine": [
        "PetitClaimMail",
        "PetitClaimEvents",
        "PetitClaimFootprints",
        "PetitClaimEncyclopedia",
        "PetitAlbumSync",
        "PetitClaimBazaarDaily",
        "PetitVisitStarCode",
        "PetitRedeemCodes",
        "PetitOpenMeteors",
        "PetitDailyFriendChat",
        "PetitDailyNeighbor",
        "PetitNeighborPreferenceScan",
        "PetitBackpackScan",
        "PetitFurnitureDyeing",
        "PetitNpcChat",
        "PetitShopBulkBuy",
        "PetitShopItemScan",
        "PetitGlenSellDailyFish",
        "PetitGlenSellDishes",
        "PetitStaminaResupply",
    ],
    "periodic": [
        "PetitFixedFishing",
        "PetitCoastalFishing",
        "PetitRiverFishing",
        "PetitInlandLakeFishing",
        "PetitBazaarBridgeFishing",
        "PetitSixPondFishing",
    ],
    "gathering": [
        "PetitCoastalPickup",
        "PetitAutoTongs",
        "PetitAutoBugCatch",
        "PetitAutoPickup",
        "PetitAutoWoodcutting",
        "PetitWoodcutPickup",
        "PetitAutoFlowerPicking",
        "PetitFlowerPlacement",
    ],
    "crafting": [
        "PetitAutoCooking",
        "PetitValueCook",
        "PetitCookingInventoryScan",
        "PetitCookingRecipeScan",
        "PetitRecipeExplore",
        "PetitAssistCrafting",
        "PetitCraftQueue",
        "PetitAutoRhythm",
        "PetitRhythmChallenge",
        "PetitMusicPlay",
    ],
    "mapping": [
        "PetitIslandMapInit",
        "PetitIslandMapUpdate",
        "PetitIslandHdStitch",
        "PetitPlanetBlueprintBuild",
        "PetitAutoNavigate",
        "PetitAutoRecovery",
        "PetitCustomSequence",
    ],
    "assist": [
        "PetitExplorationAssist",
        "PetitAutoReel",
        "PetitAutoEat",
        "PetitAutoDialogue",
    ],
    "developer": [
        "PetitInspectUI",
        "PetitExtStarAnchor",
        "PetitExtYunguoCommission",
        "PetitExtCropMarket",
        "PetitExtPhoto78",
        "PetitExtRebelStone",
        "PetitExtNpcGift",
        "PetitExtLucaTree",
    ],
}
EXPECTED_GROUP_BY_TASK: dict[str, str] = {
    tname: gname for gname, tasks in EXPECTED_GROUP_TASKS.items() for tname in tasks
}
EXPECTED_TASK_ORDER: list[str] = [
    tname for gname, _, _ in EXPECTED_GROUPS for tname in EXPECTED_GROUP_TASKS[gname]
]
EXPECTED_MIGRATED_BASELINE_TASKS = {
    "PetitAlbumSync",
    "PetitClaimBazaarDaily",
    "PetitFixedFishing",
    "PetitCoastalFishing",
    "PetitRiverFishing",
    "PetitInlandLakeFishing",
    "PetitBazaarBridgeFishing",
    "PetitCoastalPickup",
    "PetitAutoBugCatch",
    "PetitAutoTongs",
    "PetitAutoNavigate",
    "PetitNpcChat",
    "PetitExplorationAssist",
    "PetitAutoReel",
    "PetitShopBulkBuy",
    "PetitAutoRhythm",
    "PetitAutoWoodcutting",
    "PetitAutoCooking",
}
EXPECTED_REMOVED_OPTIONS = {
    "Wood_SpeciesMode",
    "Wood_MaxTrees",
    "Wood_ChopMode",
    "Wood_HitsPerTree",
    "Wood_NavTimeoutPerTreeS",
    "Wood_MaxTotalMinutes",
    "TreeChopping_LineDetector",
    "Explore_BlockSnowball",
    "Pickup_BlockSnowball",
    "Wood_CustomStop",
    "Wood_CustomStopLimits",
    "Wood_AutoJump",
    "MapInit_RunAutoCalibration",
    # PetitExtendedDaily 拆分为 7 项独立任务后移除旧合集开关选项
    "DailyExt_StarAnchorLimit",
    "DailyExt_YunguoCommission",
    "DailyExt_CropMarketMinRatio",
    "DailyExt_Photo78",
    "DailyExt_RebelStone",
    "DailyExt_NpcGift",
    "DailyExt_LucaTree",
    # 统一导航架构与停止条件瘦身：移除旧地图开关与钓鱼目标数量/最长巡逻时长（由自定义停止条件与地图寻路到开始点替代）
    "CoastalFish_UseMap",
    "CoastalFish_UseCachedMap",
    "CoastalFish_MaxCatches",
    "CoastalFish_PatrolMinutes",
    "RiverFish_UseCachedMap",
    "RiverFish_MaxCatches",
    "RiverFish_PatrolMinutes",
    "PondFish_MaxCatches",
    "PondFish_PatrolMinutes",
    "BazaarFish_UseCachedMap",
    "BazaarFish_MaxCatches",
    "BazaarFish_PatrolMinutes",
    "CoastalPickup_UseCachedMap",
    "BugCatch_UseCachedMap",
    "Tongs_UseCachedMap",
    "Nav_UseCachedMap",
    "NpcChat_UseCachedMap",
}
EXPECTED_MODIFIED_OPTIONS = {
    "Global_FootprintsUnifiedPolicy",
    "AlbumSync_Categories",
    "Fishing_CastStrategy",
    "Fishing_FootprintsTriggerMode",
    "CoastalFish_CastStrategy",
    "CoastalFish_FootprintsTriggerMode",
    "CoastalFish_AutoNavToCoast",
    "CoastalFish_CustomStop",
    "RiverFish_CastStrategy",
    "RiverFish_FootprintsTriggerMode",
    "RiverFish_CustomStop",
    "BazaarFish_CastStrategy",
    "Wood_SunHours",
    "Wood_HoldChopSeconds",
    "Wood_AutoEat",
    "PondFish_CastStrategy",
    "PondFish_EnableSprint",
    "PondFish_AutoJump",
    "PondFish_FootprintsTriggerMode",
    "PondFish_PatrolSource",
    "PondFish_LineModel",
    "PondFish_CustomStop",
    "CoastalPickup_FilterMode",
    "CoastalPickup_AutoNavToCoast",
    "Nav_AllowJump",
    # Phase H3：7 大日常任务切为 MaaFramework 声明式 Pipeline 后，对应选项的 pipeline_override 绑定目标同步升级
    "Mail_DeleteRead",
    "Events_MaxRounds",
    "Footprints_Scope",
    "Footprints_MaxRounds",
    "Encyclopedia_MaxRounds",
    "BazaarDaily_MaxRounds",
    "StarVisit_Code",
    "StarVisit_SkipAnimation",
    # Phase H4：兑换码与图鉴同步切为混合声明式入口后，对应选项的 pipeline_override 目标迁至执行子节点
    "AlbumSync_Speed",
    "AlbumSync_Overwrite",
    "Redeem_UseBuiltin",
    "Redeem_CustomCodes",
    # 清理咬钩前黄圈/金光残留文案，统一描述为黄钩咬钩图标
    "Fishing_BiteTimeoutS",
    "CoastalFish_BiteTimeoutS",
    "RiverFish_BiteTimeoutS",
    "PondFish_BiteTimeoutS",
    "BazaarFish_BiteTimeoutS",
    "Explore_EnableAutoReel",
    # b0ba34eb：6 个基线钓鱼自动吃食选项的 on 分支挂载对应 *_AutoRefillFoodBag 子开关
    "AutoReel_AutoEat",
    "BazaarFish_AutoEat",
    "CoastalFish_AutoEat",
    "Fishing_AutoEat",
    "PondFish_AutoEat",
    "RiverFish_AutoEat",
    # PR #1794：NPC 对话新增 250 轮与自定义 1–999 轮
    "NpcChat_Rounds",
    # PR #1907：合规默认关闭游戏本地缓存地形读取，建图/更新默认切回 a_only
    "MapInit_TerrainSource",
    "MapUpdate_TerrainSource",
}
EXPECTED_ADDED_OPTIONS = {
    "AllowGameCacheRead",
    "Global_FootprintsUnifiedPeriodicInterval",
    "SixPond_AutoClaimFootprints",
    "SixPond_FootprintsUseUnifiedTime",
    "SixPond_FootprintsTriggerMode",
    "SixPond_FootprintsScheduleTime",
    "SixPond_FootprintsPeriodicInterval",
    "SixPond_FootprintsIntervalMin",
    "SixPond_FootprintsScope",
    "SixPond_FootprintsIdlePolicy",
    "SixPond_RadiantScreenshot",
    "SixPond_RadiantScreenshotDir",
    "SixPond_RadiantScreenshotMaskUid",
    "Meteor_Types",
    "Meteor_MaxOpen",
    "FriendChat_FilterEnabled",
    "FriendChat_FilterMode",
    "FriendChat_FilterNames",
    "FriendChat_EmojiMode",
    "FriendChat_FixedEmoji",
    "FriendChat_CustomEmojiPos",
    "DailyNeighbor_Plan",
    "DailyNeighbor_PreferFavorite",
    "DailyNeighbor_GiftCategory",
    "DailyNeighbor_GiftItems",
    "DailyNeighbor_NavTimeout",
    "Fishing_FootprintsPeriodicInterval",
    "Fishing_UseKnockAudio",
    "CoastalFish_FootprintsPeriodicInterval",
    "CoastalFish_UseKnockAudio",
    "CoastalFish_NavMode",
    "CoastalFish_MapNavToStart",
    "CoastalFish_CheckpointDensity",
    "CoastalFish_MapNavTimeoutS",
    "CoastalFish_InitStartPoint",
    "RiverFish_CheckpointDensity",
    "RiverFish_MapNavTimeoutS",
    "PondFish_CheckpointDensity",
    "PondFish_MapNavTimeoutS",
    "CoastalPickup_CheckpointDensity",
    "CoastalPickup_MapNavTimeoutS",
    "CoastalPickup_AutoSprint",
    "Wood_CheckpointDensity",
    "Wood_MapNavTimeoutS",
    "Flower_CheckpointDensity",
    "Flower_MapNavTimeoutS",
    "Nav_CheckpointDensity",
    "CoastalFish_RouteMaterial",
    "CoastalFish_SunHours",
    "CoastalFish_CustomHSV",
    "RiverFish_FootprintsPeriodicInterval",
    "RiverFish_UseKnockAudio",
    "RiverFish_NavMode",
    "RiverFish_MapNavToStart",
    "RiverFish_InitStartPoint",
    "RiverFish_RouteMaterial",
    "RiverFish_SunHours",
    "RiverFish_CustomHSV",
    "BazaarFish_UseKnockAudio",
    "BazaarFish_CustomStop",
    "BazaarFish_CustomStopLimits",
    "CoastalPickup_NavMode",
    "CoastalPickup_AutoHybridRoute",
    "CoastalPickup_MapNavToStart",
    "CoastalPickup_InitStartPoint",
    "CoastalPickup_RouteMaterial",
    "CoastalPickup_SunHours",
    "CoastalPickup_CustomHSV",
    "Explore_EnableRhythmAudio",
    "RhythmChallenge_Rounds",
    "RhythmChallenge_Interval",
    "Rhythm_EnableAudio",
    "Wood_AutoPickup",
    "Wood_RouteStyle",
    "Wood_OrchardCode",
    "Wood_OrchardHeading",
    "Wood_OrchardFast",
    "Wood_LineWalk",
    "Wood_LowAnglePitchU",
    "Wood_MapNavToStart",
    "Wood_InitStartPoint",
    "PondFish_FootprintsPeriodicInterval",
    "PondFish_UseKnockAudio",
    "PondFish_FastBite",
    "PondFish_AutoAcceptVisit",
    "PondFish_VisitWhitelist",
    "PondFish_NnWhiteLineFastPath",
    "PondFish_NavMode",
    "PondFish_MapNavToStart",
    "PondFish_InitStartPoint",
    "SixPond_RouteOnly",
    "SixPond_StopLimits",
    "SixPond_AutoEat",
    "SixPond_TravelFood",
    "SixPond_TurboCastV4",
    "SixPond_AimJudgements",
    "SixPond_CastStrategy",
    "SixPond_TargetQuality",
    "SixPond_FastBite",
    "SixPond_BiteTimeoutS",
    "SixPond_ReelTimeoutS",
    "SixPond_EnableSprint",
    "SixPond_UseKnockAudio",
    "SixPond_UseOnnx",
    "SixPond_Debug",
    "AutoReel_UseKnockAudio",
    "Explore_AutoReelUseKnockAudio",
    "ShopBuy_AutoNavigate",
    "GlenSell_QuotaMode",
    "GlenSell_ExcludeUndonated",
    "GlenSell_ExcludeRadiant",
    "GlenSell_ReserveCount",
    "Flower_NavMode",
    "Flower_MapNavToStart",
    "Flower_InitStartPoint",
    "Flower_PatrolOnly",
    "Flower_LineDetector",
    "Flower_HarvestSides",
    "Flower_StepsPerStop",
    "Flower_HoldPickupSeconds",
    "Flower_DeadEndMode",
    "Flower_MaxTotalMinutes",
    "Flower_AutoJump",
    # 7 项拆分扩展日常实验任务的 4 个精炼参数选项
    "ExtStarAnchor_Limit",
    "ExtYunguo_MaxOrders",
    "ExtCropMarket_MinRatio",
    "ExtPhoto78_BrowseCount",
    # 7 个钓鱼任务自动从便携包补满食物槽开关（b0ba34eb）
    "AutoReel_AutoRefillFoodBag",
    "BazaarFish_AutoRefillFoodBag",
    "CoastalFish_AutoRefillFoodBag",
    "Fishing_AutoRefillFoodBag",
    "PondFish_AutoRefillFoodBag",
    "RiverFish_AutoRefillFoodBag",
    "SixPond_AutoRefillFoodBag",
    # PR #1794：NPC 对话自定义轮数输入（1-999）
    "NpcChat_CustomRounds",
    # PR #1689/#1881：自动烹饪「今日熟练度已满时停止」开关
    "Cooking_StopWhenDailyFull",
    # PR #1871：常驻探索辅助自动赠礼（友情惊喜礼盒）
    "Explore_EnablePlanetGift",
    # Wave 1：补齐 0 选项任务、PetitFlowerPlacement 与高频选项
    "ValueCook_Least",
    "ValueCook_MaxPortions",
    "ValueCook_FruitTier",
    "ValueCook_VegetableTier",
    "ValueCook_FishTier",
    "ValueCook_FlowerTier",
    "ValueCook_MaxQuality",
    "ValueCook_MaxStars",
    "ValueCook_Keep",
    "ValueCook_Preview",
    "CraftQueue_PlanJson",
    "StaminaResupply_Recipe",
    "StaminaResupply_CookRounds",
    "StaminaResupply_MaxQuality",
    "StaminaResupply_BuyIngredients",
    "StaminaResupply_ReturnToCoast",
    "BackpackScan_Tabs",
    "BackpackScan_AutoOpen",
    "BazaarDaily_AutoReturnHome",
    "WoodcutPickup_WalkMode",
    "WoodcutPickup_MaxMinutes",
    "FlowerPlacement_Mode",
    "FlowerPlacement_PlanJson",
    "Explore_EnableRhythmFreePress",
    "PondFish_NoCatchNotify",
    "SixPond_NoCatchNotify",
    "SixPond_AutoAcceptVisit",
    "SixPond_VisitWhitelist",
    # Wave 2：格连商店物品只读识别任务选项
    "ShopItemScan_Tabs",
    "ShopItemScan_AutoPublishDraft",
    # Wave 3：家具染色、格连料理扫价预选、友邻扩展选项
    "FurnitureDyeing_Rounds",
    "FurnitureDyeing_StartColor",
    "GlenSellDishes_Mode",
    "GlenSellDishes_PlanJson",
    "GlenSellDishes_ProtectBuff",
    "GlenSellDishes_ProtectMiracle",
    "DailyNeighbor_AcceptRequests",
    "DailyNeighbor_UseSpecialAbility",
    "DailyNeighbor_InviteCompanion",
    # Wave 4：独立菜谱探索选项与工作台配置下发
    "RecipeExplore_Mode",
    "RecipeExplore_MaxQuality",
    "RecipeExplore_Reserve",
    "RecipeExplore_MaxRuns",
    "RecipeExplore_ConfirmRare",
    "RecipeExplore_Rescan",
    "RecipeExplore_PlanJson",
    # Wave 5：自动音乐工作台、全岛高清仅拼图与砍树移步顺手拾取选项
    "MusicPlay_PlanJson",
    "HdStitch_Mode",
    "HdStitch_SouthEdgeSupplement",
    "HdStitch_ShareQualityTelemetry",
    "Wood_PickupOnMove",
}


def _load_baseline_bytes() -> bytes:
    return subprocess.check_output(
        ["git", "show", f"{BASELINE_REV}:resource/interface.json"],
        cwd=REPO_ROOT,
    )


class TestBuildInterfaceJson(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.baseline_bytes = _load_baseline_bytes()
        cls.baseline_text = cls.baseline_bytes.decode("utf-8")
        cls.baseline = json.loads(cls.baseline_text)
        cls.compiled, cls.zh_locale, cls.en_locale = compiler.build_interface_bundle(
            SRC_DIR,
            i18n_dir=I18N_DIR,
        )
        cls.rendered = compiler.render_interface_json(cls.compiled)
        cls.disk_bytes = OUT_PATH.read_bytes()
        cls.disk_raw_data = json.loads(cls.disk_bytes.decode("utf-8"))
        if cls.zh_locale is not None:
            cls.disk_zh_locale = json.loads((LOCALES_DIR / "zh-cn.json").read_text(encoding="utf-8"))
            cls.disk_en_locale = json.loads((LOCALES_DIR / "en.json").read_text(encoding="utf-8"))
            cls.disk_data = compiler.resolve_interface_locale(cls.disk_raw_data, cls.disk_zh_locale)
        else:
            cls.disk_zh_locale = None
            cls.disk_en_locale = None
            cls.disk_data = cls.disk_raw_data
        cls.manifest_data = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))

    @staticmethod
    def _strip_p2_case_descriptions(opt_def: dict) -> dict:
        cleaned = copy.deepcopy(opt_def)
        for case in cleaned.get("cases", []):
            case.pop("description", None)
        return cleaned

    def test_disk_file_matches_compiler_byte_for_byte(self) -> None:
        self.assertFalse(self.disk_bytes.startswith(b"\xef\xbb\xbf"), "resource/interface.json 严禁含 UTF-8 BOM")
        self.assertTrue(self.rendered.endswith("\n"), "resource/interface.json 必须保留尾部换行")
        # 兼容 Windows worktree core.autocrlf=true 检出的 CRLF，仍严格校验零 BOM 与零内容/空白漂移
        self.assertEqual(self.disk_bytes.replace(b"\r\n", b"\n"), self.rendered.encode("utf-8"))
        if self.zh_locale is not None and self.en_locale is not None:
            for fname, expected_map in (("zh-cn.json", self.zh_locale), ("en.json", self.en_locale)):
                loc_bytes = (LOCALES_DIR / fname).read_bytes()
                self.assertFalse(loc_bytes.startswith(b"\xef\xbb\xbf"), f"locales/{fname} 严禁含 UTF-8 BOM")
                self.assertEqual(
                    loc_bytes.replace(b"\r\n", b"\n"),
                    compiler.render_locale_json(expected_map).encode("utf-8"),
                )
        self.assertEqual(compiler.main(["--check"]), 0)

    def test_immutable_metadata_manifest_and_presets_alignment(self) -> None:
        self.assertEqual(self.disk_data["version"], "0.4.13")
        self.assertEqual(self.manifest_data["version"], "0.4.13")
        self.assertEqual(self.disk_data["interface_version"], 2)

        immutable_keys = [
            "interface_version",
            "name",
            "label",
            "mirrorchyan_rid",
            "mirrorchyan_multiplatform",
            "contact",
            "license",
            "github",
            "telemetry",
            "icon",
            "controller",
            "agent",
        ]
        disk_top_keys = [k for k in self.disk_data.keys() if k != "languages"]
        self.assertEqual(disk_top_keys, list(self.baseline.keys()))
        if "languages" in self.disk_raw_data:
            self.assertEqual(
                self.disk_raw_data["languages"],
                {"zh-CN": "./locales/zh-cn.json", "en": "./locales/en.json"},
            )
        for key in immutable_keys:
            self.assertEqual(
                self.disk_data[key],
                self.baseline[key],
                f"顶层字段 {key} 发生意外变更",
            )
        self.assertEqual(
            self.disk_data["global_option"],
            ["Game_ClientServer", "AllowGameCacheRead", "Global_FootprintsUnifiedPolicy"],
        )

        # welcome 3 段声明：0 段与基线一致；1/2 段校准遥测与模板口径，严守无斜杠与无过期计数契约
        welcome = self.disk_data["welcome"]
        self.assertEqual(len(welcome), 3)
        self.assertEqual(welcome[0], self.baseline["welcome"][0])
        self.assertTrue(welcome[1].startswith("## 独立开源与隐私声明\n"))
        self.assertIn("65 项任务", welcome[1])
        self.assertIn("9 套一键预设", welcome[1])
        self.assertNotIn("37 项任务", welcome[1])
        self.assertIn("基于电脑版 MaaPetit", welcome[1])
        self.assertIn("Aliothmoon", welcome[1])
        self.assertIn("MaaFwApp", welcome[1])
        self.assertIn("无隶属关系", welcome[1])
        self.assertIn("12 类场景", welcome[1])
        self.assertNotIn("<= 250 KiB", welcome[1])
        self.assertNotIn("打 ZIP", welcome[1])
        self.assertTrue(welcome[2].startswith("## 首次使用提示\n"))
        self.assertNotIn("50 组", welcome[2])
        self.assertNotIn("100 张", welcome[2])
        self.assertIn("实机校准模式", welcome[2])
        self.assertIn("overrides", welcome[2])
        for idx, entry in enumerate(welcome):
            self.assertNotIn("/", entry, f"welcome[{idx}] 不得包含 '/' 以兼容 TelemetryBoundaryTest")
            self.assertNotIn("\\", entry, f"welcome[{idx}] 不得包含 '\\\\'")

        # 8 大分组契约校验
        self.assertEqual(
            [(g["name"], g["label"], g["default_expand"]) for g in self.disk_data["group"]],
            EXPECTED_GROUPS,
        )

        # 资源说明与 manifest 计数精确一致（50 模板、48 任务、8 分组、314 选项）
        res_by_name = {r["name"]: r for r in self.disk_data["resource"]}
        self.assertIn("50 张 720P", res_by_name["default"]["description"])
        self.assertIn("ONNX v8", res_by_name["default"]["description"])
        self.assertIn("50 张 1080P", res_by_name["hd_1080p"]["description"])
        self.assertEqual(
            self.manifest_data["tasks"],
            {
                "count": len(self.disk_data["task"]),
                "groups": len(self.disk_data["group"]),
                "presets": len(self.disk_data["preset"]),
                "options": len(self.disk_data["option"]),
            },
        )
        self.assertEqual(self.manifest_data["tasks"], {"count": 65, "groups": 8, "presets": 9, "options": 443})

        # 9 套预设：未变更 2 套与基线完全相等，新增 AutoCook 预设，其余预设已升级至 4.0 默认算法与统一导航/停止条件配置
        base_presets = {p["name"]: p for p in self.baseline["preset"]}
        disk_presets = {p["name"]: p for p in self.disk_data["preset"]}
        self.assertEqual(list(disk_presets.keys()), list(base_presets.keys()) + ["AutoCook"])
        for pname in ("DailyClaims", "ExplorationFull"):
            self.assertEqual(disk_presets[pname], base_presets[pname], f"预设 {pname} 发生意外变更")
        self.assertEqual(disk_presets["FixedFishing"]["task"][0]["option"]["Fishing_UseKnockAudio"], "on")
        self.assertEqual(disk_presets["FixedFishing"]["task"][0]["option"]["Fishing_CastStrategy"], "v040_adaptive")
        coastal_preset_opt = disk_presets["CoastalFishing"]["task"][1]["option"]
        self.assertEqual(coastal_preset_opt["CoastalFish_UseKnockAudio"], "on")
        self.assertEqual(coastal_preset_opt["CoastalFish_CastStrategy"], "v040_adaptive")
        self.assertEqual(coastal_preset_opt["CoastalFish_NavMode"], "coastal_visual")
        self.assertEqual(coastal_preset_opt["CoastalFish_MapNavToStart"], "on")
        self.assertEqual(coastal_preset_opt["CoastalFish_AutoNavToCoast"], "on")
        self.assertNotIn("CoastalFish_UseMap", coastal_preset_opt)
        self.assertNotIn("CoastalFish_UseCachedMap", coastal_preset_opt)
        self.assertNotIn("CoastalFish_MaxCatches", coastal_preset_opt)
        self.assertNotIn("CoastalFish_PatrolMinutes", coastal_preset_opt)
        acc_preset_opt = disk_presets["CoastalPatrolAcceptance"]["task"][1]["option"]
        self.assertEqual(acc_preset_opt["CoastalFish_MapNavToStart"], "off")
        self.assertEqual(acc_preset_opt["CoastalFish_PatrolOnly"], "on")
        self.assertNotIn("CoastalFish_PatrolMinutes", acc_preset_opt)
        pond_preset_opt = disk_presets["InlandLakeFishing"]["task"][0]["option"]
        self.assertEqual(pond_preset_opt["PondFish_CastStrategy"], "v040_adaptive")
        self.assertEqual(pond_preset_opt["PondFish_NavMode"], "white_line")
        self.assertEqual(pond_preset_opt["PondFish_MapNavToStart"], "off")
        self.assertNotIn("PondFish_MaxCatches", pond_preset_opt)
        self.assertNotIn("PondFish_PatrolMinutes", pond_preset_opt)
        wood_preset_opt = disk_presets["AutoWoodcutting"]["task"][0]["option"]
        self.assertEqual(wood_preset_opt["Wood_RouteStyle"], "white_line")
        self.assertEqual(wood_preset_opt["Wood_SunHours"], {"sunrise": "07:00", "sunset": "16:00"})
        self.assertEqual(wood_preset_opt["Wood_PickupOnMove"], "off")
        wood_preset_tasks = [t["name"] for t in disk_presets["AutoWoodcutting"]["task"]]
        self.assertEqual(wood_preset_tasks, ["PetitAutoWoodcutting", "PetitWoodcutPickup", "PetitStopApp"])
        self.assertFalse(disk_presets["AutoWoodcutting"]["task"][1]["enabled"])
        cook_preset_tasks = disk_presets["AutoCook"]["task"]
        self.assertEqual([t["name"] for t in cook_preset_tasks], ["PetitAutoCooking", "PetitStopApp"])
        self.assertTrue(cook_preset_tasks[0]["enabled"])
        self.assertFalse(cook_preset_tasks[1]["enabled"])
        self.assertEqual(cook_preset_tasks[0]["option"]["Cooking_Mode"], "auto_cook")
        self.assertEqual(cook_preset_tasks[0]["option"]["Cooking_MaxBatch"], "Yes")

    def test_top_level_description_whitelisted_update(self) -> None:
        new_desc = self.disk_data["description"]
        self.assertIn("共 65 项任务", new_desc)
        self.assertIn("8 类分组", new_desc)
        self.assertNotIn("共 32 项任务", new_desc)
        self.assertNotIn("共 42 项任务", new_desc)
        self.assertNotIn("（实验性）", new_desc)
        for _, label, _ in EXPECTED_GROUPS:
            self.assertIn(label, new_desc, f"顶层 description 应涵盖分组「{label}」")

    def test_all_314_options_integrity_and_baseline_preservation(self) -> None:
        base_opts = self.baseline["option"]
        disk_opts = self.disk_data["option"]
        self.assertEqual(len(base_opts), 292)
        self.assertEqual(len(disk_opts), 443)
        self.assertEqual(disk_opts["AllowGameCacheRead"]["default_case"], "off")
        self.assertEqual(disk_opts["MapInit_TerrainSource"]["default_case"], "a_only")
        self.assertEqual(disk_opts["MapUpdate_TerrainSource"]["default_case"], "a_only")

        # 清理失效 v4/v6 模型后，PondFish_LineModel 仅保留 v7 与纯视觉 cv
        pond_lm_cases = {c["name"]: c for c in disk_opts["PondFish_LineModel"]["cases"]}
        self.assertEqual(list(pond_lm_cases.keys()), ["v7", "cv"])
        self.assertNotIn("v6", pond_lm_cases)
        self.assertNotIn("v4", pond_lm_cases)
        self.assertEqual(
            pond_lm_cases["cv"]["pipeline_override"]["PetitInlandLakeFishing"]["custom_action_param"],
            {"line_model": "cv", "use_onnx": False},
        )
        self.assertEqual(
            disk_opts["SixPond_AutoAcceptVisit"]["cases"][1]["option"],
            ["SixPond_VisitWhitelist"],
        )

        # 六池 4.0 瞄准判定次数选项契约：默认 2 次，支持 2/3/4/auto(0)
        six_aim_judgements = disk_opts["SixPond_AimJudgements"]
        self.assertEqual(six_aim_judgements["default_case"], "2")
        self.assertEqual(
            {
                c["name"]: c["pipeline_override"]["PetitSixPondFishing"]["custom_action_param"][
                    "six_pond_aim_judgements"
                ]
                for c in six_aim_judgements["cases"]
            },
            {"2": 2, "3": 3, "4": 4, "auto": 0},
        )

        # PR #1794: NpcChat_Rounds supports 150 / 250 / custom (1-999) with conditional NpcChat_CustomRounds
        npc_rounds = disk_opts["NpcChat_Rounds"]
        npc_round_cases = {c["name"]: c for c in npc_rounds["cases"]}
        self.assertIn("rounds_150", npc_round_cases)
        self.assertIn("rounds_250", npc_round_cases)
        self.assertEqual(npc_round_cases["rounds_250"]["pipeline_override"]["PetitNpcChat"]["custom_action_param"]["rounds"], 250)
        self.assertEqual(npc_round_cases["custom"]["option"], ["NpcChat_CustomRounds"])
        self.assertEqual(disk_opts["NpcChat_CustomRounds"]["inputs"][0]["verify"], "^[1-9][0-9]{0,2}$")
        npc_task = next(t for t in self.disk_data["task"] if t["name"] == "PetitNpcChat")
        self.assertNotIn("NpcChat_CustomRounds", npc_task["option"])

        # 赶海三模式 + 兼容白线条件显隐契约：默认 hybrid_pd_map，纯 P/PD 隐藏混合路线与贝壳拾取过滤，FilterMode 含 none
        cp_nav = disk_opts["CoastalPickup_NavMode"]
        self.assertEqual(cp_nav["default_case"], "hybrid_pd_map")
        cp_nav_cases = {c["name"]: c for c in cp_nav["cases"]}
        self.assertEqual(
            list(cp_nav_cases.keys()),
            ["hybrid_pd_map", "coastal_visual", "map_patrol", "white_line"],
        )
        self.assertEqual(
            cp_nav_cases["hybrid_pd_map"]["option"],
            ["CoastalPickup_AutoHybridRoute", "CoastalPickup_FilterMode"],
        )
        self.assertNotIn("option", cp_nav_cases["coastal_visual"])
        self.assertEqual(
            cp_nav_cases["map_patrol"]["option"],
            ["CoastalPickup_AutoHybridRoute", "CoastalPickup_FilterMode"],
        )
        self.assertEqual(
            cp_nav_cases["white_line"]["option"],
            ["CoastalPickup_FilterMode", "CoastalPickup_RouteMaterial", "CoastalPickup_SunHours"],
        )
        self.assertEqual(disk_opts["CoastalPickup_AutoHybridRoute"]["default_case"], "on")
        self.assertIn("none", [c["name"] for c in disk_opts["CoastalPickup_FilterMode"]["cases"]])
        self.assertEqual(set(base_opts.keys()) - set(disk_opts.keys()), EXPECTED_REMOVED_OPTIONS)
        self.assertEqual(set(disk_opts.keys()) - set(base_opts.keys()), EXPECTED_ADDED_OPTIONS)

        # 未变更基线选项必须 100% 深度相等（P2 允许注入 cases[].description，比对基线前仅剥离该新增说明字段）
        unchanged_keys = set(base_opts.keys()) - EXPECTED_REMOVED_OPTIONS - EXPECTED_MODIFIED_OPTIONS
        self.assertEqual(len(unchanged_keys), len(base_opts) - len(EXPECTED_REMOVED_OPTIONS) - len(EXPECTED_MODIFIED_OPTIONS))
        for opt_key in sorted(unchanged_keys):
            self.assertEqual(
                self._strip_p2_case_descriptions(disk_opts[opt_key]),
                base_opts[opt_key],
                f"基线选项 {opt_key} 发生意外漂移",
            )

        # 咬钩图标文案清理后的 6 个选项：仅允许 description 更新为「黄钩咬钩图标」，其余结构逐字段等价
        for opt_key in (
            "Fishing_BiteTimeoutS",
            "CoastalFish_BiteTimeoutS",
            "RiverFish_BiteTimeoutS",
            "PondFish_BiteTimeoutS",
            "BazaarFish_BiteTimeoutS",
            "Explore_EnableAutoReel",
        ):
            self.assertIn("黄钩咬钩图标", disk_opts[opt_key]["description"])
            self.assertNotIn("黄圈", disk_opts[opt_key]["description"])
            self.assertNotIn("咬钩金光", disk_opts[opt_key]["description"])
            reverted_opt = self._strip_p2_case_descriptions(disk_opts[opt_key])
            reverted_opt["description"] = base_opts[opt_key]["description"]
            self.assertEqual(reverted_opt, base_opts[opt_key], f"选项 {opt_key} 非描述字段发生意外漂移")

        # 6 个基线钓鱼 *_AutoEat 选项：仅允许 on 分支新增对应 *_AutoRefillFoodBag 子开关，其余逐字段等价
        for prefix in ("AutoReel", "BazaarFish", "CoastalFish", "Fishing", "PondFish", "RiverFish"):
            opt_key = f"{prefix}_AutoEat"
            sub_opt = f"{prefix}_AutoRefillFoodBag"
            reverted_eat = self._strip_p2_case_descriptions(disk_opts[opt_key])
            on_cases = [c for c in reverted_eat["cases"] if c["name"] == "on"]
            self.assertEqual(len(on_cases), 1)
            self.assertEqual(on_cases[0].pop("option", None), [sub_opt])
            self.assertEqual(reverted_eat, base_opts[opt_key], f"选项 {opt_key} 非子开关字段发生意外漂移")

        # Phase H3/H4 声明式日常选项契约核验：不得退回旧单体自定义壳
        self.assertIn("PetitClaimEvents_ClaimLoop", disk_opts["Events_MaxRounds"]["pipeline_override"])
        self.assertEqual(
            disk_opts["Encyclopedia_MaxRounds"]["pipeline_override"],
            {"PetitClaimEncyclopedia_RunLoop": {"custom_action_param": {"max_rounds": "{max_rounds}"}}},
        )
        self.assertIn("PetitClaimBazaarDaily_ClaimLoop", disk_opts["BazaarDaily_MaxRounds"]["pipeline_override"])
        self.assertIn("PetitVisitStarCode_Input", disk_opts["StarVisit_Code"]["pipeline_override"])
        for case in disk_opts["Redeem_UseBuiltin"]["cases"]:
            self.assertEqual(
                set(case["pipeline_override"].keys()),
                {"PetitRedeemCodes_RunLoop"},
                f"Redeem_UseBuiltin/{case['name']} 必须覆写 PetitRedeemCodes_RunLoop",
            )
        self.assertEqual(
            set(disk_opts["Redeem_CustomCodes"]["pipeline_override"].keys()),
            {"PetitRedeemCodes_RunLoop"},
        )
        for opt_name in ("AlbumSync_Categories", "AlbumSync_Speed", "AlbumSync_Overwrite"):
            for case in disk_opts[opt_name]["cases"]:
                self.assertEqual(
                    set(case["pipeline_override"].keys()),
                    {"PetitAlbumSync_ScanLoop"},
                    f"{opt_name}/{case['name']} 必须覆写 PetitAlbumSync_ScanLoop",
                )
        # 严禁 interface.json 中任何 task/option/case 的 pipeline_override 指向已切为 DoNothing 的入口节点
        forbidden_override_entries = {"PetitClaimEncyclopedia", "PetitRedeemCodes", "PetitAlbumSync"}
        for t in self.disk_data.get("task", []):
            po = t.get("pipeline_override") or {}
            self.assertTrue(
                forbidden_override_entries.isdisjoint(po.keys()),
                f"task[{t.get('name')}] pipeline_override 误指向 DoNothing 入口: {set(po.keys()) & forbidden_override_entries}",
            )
        for opt_name, opt_def in disk_opts.items():
            po = opt_def.get("pipeline_override") or {}
            self.assertTrue(
                forbidden_override_entries.isdisjoint(po.keys()),
                f"option[{opt_name}] pipeline_override 误指向 DoNothing 入口: {set(po.keys()) & forbidden_override_entries}",
            )
            for case in opt_def.get("cases", []):
                cpo = case.get("pipeline_override") or {}
                self.assertTrue(
                    forbidden_override_entries.isdisjoint(cpo.keys()),
                    f"option[{opt_name}].case[{case.get('name')}] pipeline_override 误指向 DoNothing 入口: {set(cpo.keys()) & forbidden_override_entries}",
                )

        # 关键升级/新增选项契约核验（default_case、分支结构与 pipeline_override）
        self.assertEqual(
            [c["name"] for c in disk_opts["Fishing_CastStrategy"]["cases"]],
            ["v034_classic", "mobile_refined", "center_recheck", "flick_cast", "v037_fast_precise", "v040_adaptive"],
        )
        self.assertEqual(disk_opts["Fishing_CastStrategy"]["default_case"], "v040_adaptive")
        self.assertEqual(disk_opts["CoastalFish_CastStrategy"]["default_case"], "v040_adaptive")
        self.assertEqual(disk_opts["RiverFish_CastStrategy"]["default_case"], "v040_adaptive")
        self.assertEqual(disk_opts["PondFish_CastStrategy"]["default_case"], "v040_adaptive")
        self.assertEqual(disk_opts["BazaarFish_CastStrategy"]["default_case"], "v040_adaptive")
        self.assertEqual(
            disk_opts["Fishing_CastStrategy"]["cases"][-1]["pipeline_override"],
            {"PetitFixedFishing": {"custom_action_param": {"cast_strategy": "v040_adaptive"}}},
        )
        self.assertEqual(
            [c["name"] for c in disk_opts["CoastalFish_CastStrategy"]["cases"]],
            [
                "v034_classic",
                "mobile_refined",
                "center_recheck",
                "flick_cast",
                "adaptive_flick",
                "independent_reticle",
                "v037_fast_precise",
                "v040_adaptive",
            ],
        )
        self.assertEqual(
            [c["name"] for c in disk_opts["PondFish_CastStrategy"]["cases"]],
            [c["name"] for c in disk_opts["CoastalFish_CastStrategy"]["cases"]],
        )
        self.assertEqual(
            [c["name"] for c in disk_opts["RiverFish_CastStrategy"]["cases"]],
            [c["name"] for c in disk_opts["Fishing_CastStrategy"]["cases"]],
        )
        self.assertEqual(
            [c["name"] for c in disk_opts["BazaarFish_CastStrategy"]["cases"]],
            [c["name"] for c in disk_opts["Fishing_CastStrategy"]["cases"]],
        )

        # 全局与四钓鱼足迹周期领取策略
        unified_policy = disk_opts["Global_FootprintsUnifiedPolicy"]
        self.assertEqual(unified_policy["default_case"], "scheduled")
        unified_by_name = {c["name"]: c for c in unified_policy["cases"]}
        self.assertEqual(
            unified_by_name["periodic"]["option"],
            ["Global_FootprintsUnifiedPeriodicInterval"],
        )
        self.assertEqual(
            set(unified_by_name["periodic"]["pipeline_override"].keys()),
            {"PetitFixedFishing", "PetitCoastalFishing", "PetitRiverFishing", "PetitInlandLakeFishing"},
        )
        unified_periodic = disk_opts["Global_FootprintsUnifiedPeriodicInterval"]
        self.assertEqual(unified_periodic["default_case"], "hourly")
        self.assertEqual(
            {
                c["name"]: c["pipeline_override"]["PetitFixedFishing"]["custom_action_param"][
                    "unified_footprints_periodic_interval_min"
                ]
                for c in unified_periodic["cases"]
            },
            {"hourly": 60, "half_hourly": 30},
        )
        for prefix, node in (
            ("Fishing", "PetitFixedFishing"),
            ("CoastalFish", "PetitCoastalFishing"),
            ("RiverFish", "PetitRiverFishing"),
            ("PondFish", "PetitInlandLakeFishing"),
        ):
            trig = disk_opts[f"{prefix}_FootprintsTriggerMode"]
            self.assertEqual(trig["default_case"], "interval")
            trig_cases = {c["name"]: c for c in trig["cases"]}
            self.assertEqual(trig_cases["periodic"]["option"], [f"{prefix}_FootprintsPeriodicInterval"])
            self.assertEqual(
                trig_cases["periodic"]["pipeline_override"],
                {node: {"custom_action_param": {"footprints_trigger_mode": "periodic"}}},
            )
            per = disk_opts[f"{prefix}_FootprintsPeriodicInterval"]
            self.assertEqual(per["default_case"], "hourly")
            self.assertEqual(
                {
                    c["name"]: c["pipeline_override"][node]["custom_action_param"]["footprints_periodic_interval_min"]
                    for c in per["cases"]
                },
                {"hourly": 60, "half_hourly": 30},
            )

        # 五钓鱼碰钩声开关 + 鱼塘快咬/四模式巡逻来源
        for prefix, node in (
            ("Fishing", "PetitFixedFishing"),
            ("CoastalFish", "PetitCoastalFishing"),
            ("RiverFish", "PetitRiverFishing"),
            ("PondFish", "PetitInlandLakeFishing"),
            ("BazaarFish", "PetitBazaarBridgeFishing"),
        ):
            knock = disk_opts[f"{prefix}_UseKnockAudio"]
            self.assertEqual(knock["default_case"], "on")
            self.assertEqual(
                {c["name"]: c["pipeline_override"][node]["custom_action_param"]["use_knock_audio"] for c in knock["cases"]},
                {"on": True, "off": False},
            )
        fast_bite = disk_opts["PondFish_FastBite"]
        self.assertEqual(fast_bite["default_case"], "off")
        self.assertEqual(
            {c["name"]: c["pipeline_override"]["PetitInlandLakeFishing"]["custom_action_param"]["fast_bite"] for c in fast_bite["cases"]},
            {"off": False, "on": True},
        )
        pond_sprint = disk_opts["PondFish_EnableSprint"]
        self.assertEqual(pond_sprint["default_case"], "on")
        self.assertEqual(
            {c["name"]: c["pipeline_override"]["PetitInlandLakeFishing"]["custom_action_param"]["enable_sprint"] for c in pond_sprint["cases"]},
            {"off": False, "on": True},
        )
        nn_fast = disk_opts["PondFish_NnWhiteLineFastPath"]
        self.assertEqual(nn_fast["default_case"], "off")
        self.assertEqual(
            {c["name"]: c["pipeline_override"]["PetitInlandLakeFishing"]["custom_action_param"]["nn_white_line_fast_path"] for c in nn_fast["cases"]},
            {"off": False, "on": True},
        )
        self.assertEqual(disk_opts["PondFish_PatrolSource"]["default_case"], "white_line")
        self.assertEqual(
            [c["name"] for c in disk_opts["PondFish_PatrolSource"]["cases"]],
            ["white_line", "white_line_legacy", "water_edge", "inner_bank"],
        )

        # 白线砍树新配置树（路线方案、行走方式、日照时段、长按挥斧、自动拾取/果园/低俯角）
        wood_route = disk_opts["Wood_RouteStyle"]
        self.assertEqual(wood_route["default_case"], "white_line")
        self.assertEqual([c["name"] for c in wood_route["cases"]], ["white_line", "low_angle_backward", "orchard_select"])
        wood_cases = {c["name"]: c for c in wood_route["cases"]}
        self.assertEqual(
            wood_cases["white_line"]["option"],
            ["Wood_LineWalk", "Wood_HoldChopSeconds", "Wood_AutoPickup", "Wood_PickupOnMove", "Wood_AutoEat"],
        )
        self.assertEqual(
            wood_cases["white_line"]["pipeline_override"],
            {
                "PetitAutoWoodcutting": {
                    "custom_action_param": {
                        "route_style": "white_line",
                        "line_detector": "ai",
                        "species_mode": "all",
                        "chop_mode": "hold",
                    }
                }
            },
        )
        self.assertEqual(
            wood_cases["low_angle_backward"]["option"],
            ["Wood_LowAnglePitchU", "Wood_HoldChopSeconds", "Wood_AutoPickup", "Wood_AutoEat"],
        )
        self.assertEqual(
            wood_cases["orchard_select"]["option"],
            ["Wood_OrchardCode", "Wood_OrchardHeading", "Wood_OrchardFast", "Wood_AutoEat"],
        )
        wood_walk = disk_opts["Wood_LineWalk"]
        self.assertEqual(wood_walk["default_case"], "forward")
        walk_cases = {c["name"]: c for c in wood_walk["cases"]}
        self.assertEqual(walk_cases["forward"]["option"], ["Wood_SunHours"])
        self.assertEqual(
            walk_cases["side_left"]["pipeline_override"],
            {"PetitAutoWoodcutting": {"custom_action_param": {"line_walk": "side", "tree_side": "left"}}},
        )
        self.assertEqual(
            [i["name"] for i in disk_opts["Wood_SunHours"]["inputs"]],
            ["sunrise", "sunset"],
        )
        self.assertEqual(
            disk_opts["Wood_SunHours"]["pipeline_override"],
            {"PetitAutoWoodcutting": {"custom_action_param": {"sunrise": "{sunrise}", "sunset": "{sunset}"}}},
        )
        self.assertEqual(
            disk_opts["Wood_HoldChopSeconds"]["pipeline_override"],
            {
                "PetitAutoWoodcutting": {
                    "custom_action_param": {"chop_mode": "hold", "hold_chop_seconds": "{hold_chop_seconds}"}
                }
            },
        )
        self.assertEqual(disk_opts["Wood_AutoPickup"]["default_case"], "on")
        self.assertEqual(disk_opts["Wood_PickupOnMove"]["default_case"], "off")
        self.assertEqual(
            {
                c["name"]: c["pipeline_override"]["PetitAutoWoodcutting"]["custom_action_param"]["pickup_on_move"]
                for c in disk_opts["Wood_PickupOnMove"]["cases"]
            },
            {"off": False, "on": True},
        )
        self.assertEqual(disk_opts["HdStitch_Mode"]["default_case"], "hd_drag")
        self.assertEqual(disk_opts["HdStitch_SouthEdgeSupplement"]["default_case"], "on")
        self.assertEqual(disk_opts["HdStitch_ShareQualityTelemetry"]["default_case"], "off")
        self.assertEqual(disk_opts["MusicPlay_PlanJson"]["inputs"][0]["name"], "plan_json")
        self.assertEqual(disk_opts["Wood_OrchardHeading"]["default_case"], "north")
        self.assertEqual(disk_opts["Wood_OrchardFast"]["default_case"], "off")
        self.assertEqual(disk_opts["Wood_LowAnglePitchU"]["inputs"][0]["pipeline_type"], "string")

        # 图鉴、流星、商店/格连售鱼、节拍音频/挑战与白线采花选项契约
        self.assertEqual(len(disk_opts["AlbumSync_Categories"]["cases"]), 10)
        self.assertEqual(disk_opts["Meteor_Types"]["default_case"], "all")
        self.assertEqual(disk_opts["Meteor_MaxOpen"]["default_case"], "0")
        self.assertEqual(disk_opts["ShopBuy_AutoNavigate"]["default_case"], "No")
        self.assertEqual(
            disk_opts["ShopBuy_AutoNavigate"]["cases"][1]["pipeline_override"],
            {"PetitShopBulkBuy": {"custom_action_param": {"auto_navigate": True}}},
        )
        self.assertEqual(disk_opts["GlenSell_QuotaMode"]["default_case"], "TodayQuota")
        self.assertEqual(
            {
                c["name"]: c["pipeline_override"]["PetitGlenSellDailyFish"]["custom_action_param"]["quota_mode"]
                for c in disk_opts["GlenSell_QuotaMode"]["cases"]
            },
            {"TodayQuota": "today_quota", "Unlimited": "unlimited", "AllSpecies": "all_species"},
        )
        self.assertEqual(disk_opts["GlenSell_ExcludeUndonated"]["default_case"], "Yes")
        self.assertEqual(disk_opts["GlenSell_ExcludeRadiant"]["default_case"], "Yes")
        self.assertEqual(disk_opts["GlenSell_ReserveCount"]["default_case"], "Keep1")
        self.assertEqual(disk_opts["Explore_EnableRhythmAudio"]["default_case"], "on")
        self.assertEqual(disk_opts["Rhythm_EnableAudio"]["default_case"], "on")
        self.assertEqual(disk_opts["RhythmChallenge_Rounds"]["inputs"][0]["default"], "2")
        self.assertEqual(disk_opts["RhythmChallenge_Interval"]["inputs"][0]["default"], "60")
        expected_flower_defaults = {
            "Flower_PatrolOnly": ("off", "patrol_only", False),
            "Flower_LineDetector": ("ai", "line_detector", "ai"),
            "Flower_HarvestSides": ("both", "harvest_sides", "both"),
            "Flower_StepsPerStop": ("2", "steps_per_stop", 2),
            "Flower_HoldPickupSeconds": ("0.85", "hold_pickup_seconds", 0.85),
            "Flower_DeadEndMode": ("stop", "dead_end_mode", "stop"),
            "Flower_MaxTotalMinutes": ("30", "max_total_minutes", 30),
            "Flower_AutoJump": ("no", "auto_jump", False),
        }
        for fopt, (def_case, param_key, def_val) in expected_flower_defaults.items():
            opt_obj = disk_opts[fopt]
            self.assertEqual(opt_obj["default_case"], def_case, f"{fopt} default_case 漂移")
            case_obj = next(c for c in opt_obj["cases"] if c["name"] == def_case)
            self.assertEqual(
                case_obj["pipeline_override"],
                {"PetitAutoFlowerPicking": {"custom_action_param": {param_key: def_val}}},
                f"{fopt} 默认 pipeline_override 漂移",
            )

        # 4 个独立扩展日常参数选项契约
        star_opt = disk_opts["ExtStarAnchor_Limit"]
        self.assertEqual(star_opt["default_case"], "1")
        self.assertEqual(
            {
                c["name"]: c["pipeline_override"]["PetitExtStarAnchor"]["custom_action_param"]
                for c in star_opt["cases"]
            },
            {
                "1": {"star_anchor_enabled": True, "star_anchor_limit": 1},
                "3": {"star_anchor_enabled": True, "star_anchor_limit": 3},
            },
        )
        yunguo_opt = disk_opts["ExtYunguo_MaxOrders"]
        self.assertEqual(yunguo_opt["inputs"][0]["default"], "2")
        self.assertEqual(
            yunguo_opt["pipeline_override"],
            {
                "PetitExtYunguoCommission": {
                    "custom_action_param": {
                        "yunguo_commission_enabled": True,
                        "yunguo_max_orders": "{yunguo_max_orders}",
                    }
                }
            },
        )
        crop_opt = disk_opts["ExtCropMarket_MinRatio"]
        self.assertEqual(crop_opt["default_case"], "150")
        self.assertEqual(
            {
                c["name"]: c["pipeline_override"]["PetitExtCropMarket"]["custom_action_param"]
                for c in crop_opt["cases"]
            },
            {
                "150": {"crop_market_enabled": True, "crop_market_min_ratio": 150},
                "200": {"crop_market_enabled": True, "crop_market_min_ratio": 200},
            },
        )
        photo_opt = disk_opts["ExtPhoto78_BrowseCount"]
        self.assertEqual(photo_opt["inputs"][0]["default"], "5")
        self.assertEqual(
            photo_opt["pipeline_override"],
            {
                "PetitExtPhoto78": {
                    "custom_action_param": {
                        "photo_78_enabled": True,
                        "photo_78_browse_count": "{photo_78_browse_count}",
                    }
                }
            },
        )

    def test_all_48_tasks_maturity_labels_groups_and_semantic_equivalence(self) -> None:
        base_tasks = self.baseline["task"]
        base_by_name = {t["name"]: t for t in base_tasks}
        new_tasks = self.disk_data["task"]
        self.assertEqual(len(base_tasks), 37)
        self.assertEqual(len(new_tasks), 65)
        self.assertEqual(set(base_by_name.keys()) - {t["name"] for t in new_tasks}, EXPECTED_REMOVED_TASKS)
        self.assertEqual({t["name"] for t in new_tasks} - set(base_by_name.keys()), EXPECTED_ADDED_TASKS)

        # 全量 48 任务精确顺序与 8 大分组映射校验
        self.assertEqual([t["name"] for t in new_tasks], EXPECTED_TASK_ORDER)
        actual_by_group: dict[str, list[str]] = {gname: [] for gname, _, _ in EXPECTED_GROUPS}
        for t in new_tasks:
            self.assertEqual(len(t["group"]), 1, f"任务 {t['name']} 应归属唯一主分组")
            actual_by_group[t["group"][0]].append(t["name"])
        self.assertEqual(actual_by_group, EXPECTED_GROUP_TASKS)

        maturity_counts = {"stable": 0, "new": 0, "experimental": 0}
        for new_t in new_tasks:
            name = new_t["name"]
            if name in EXPECTED_EXPERIMENTAL:
                expected_mat = "experimental"
            elif name in EXPECTED_NEW:
                expected_mat = "new"
            else:
                expected_mat = "stable"

            self.assertEqual(new_t.get("maturity"), expected_mat, f"任务 {name} 的 maturity 与分级表不符")
            self.assertEqual(new_t.get("group"), [EXPECTED_GROUP_BY_TASK[name]], f"任务 {name} 分组不符")
            maturity_counts[expected_mat] += 1

            if name in base_by_name and name not in EXPECTED_MIGRATED_BASELINE_TASKS:
                base_t = base_by_name[name]
                reverted = copy.deepcopy(new_t)
                del reverted["maturity"]
                # 8 组规整白名单重分配的 group 还原后再与基线逐字段深度比对
                reverted["group"] = copy.deepcopy(base_t["group"])
                if name in EXPECTED_LABEL_CHANGES:
                    old_lbl, new_lbl = EXPECTED_LABEL_CHANGES[name]
                    self.assertEqual(base_t["label"], old_lbl)
                    self.assertEqual(new_t["label"], new_lbl)
                    reverted["label"] = old_lbl
                self.assertEqual(reverted, base_t, f"未迁移基线任务 {name} 发生意外漂移")

        self.assertEqual(maturity_counts, {"stable": 27, "new": 28, "experimental": 10})

        # 校验 PetitFixedFishing / PetitAutoReel 文案统一为「黄钩咬钩图标」，且 PetitAutoReel 其余字段与基线一致
        tasks_by_name = {t["name"]: t for t in new_tasks}
        for tname in ("PetitFixedFishing", "PetitAutoReel"):
            self.assertIn("黄钩咬钩图标", tasks_by_name[tname]["description"])
            self.assertNotIn("金光咬钩", tasks_by_name[tname]["description"])
        reverted_auto_reel = copy.deepcopy(tasks_by_name["PetitAutoReel"])
        del reverted_auto_reel["maturity"]
        reverted_auto_reel["group"] = copy.deepcopy(base_by_name["PetitAutoReel"]["group"])
        reverted_auto_reel["description"] = base_by_name["PetitAutoReel"]["description"]
        self.assertIn("AutoReel_UseKnockAudio", reverted_auto_reel["option"])
        reverted_auto_reel["option"] = [o for o in reverted_auto_reel["option"] if o != "AutoReel_UseKnockAudio"]
        self.assertEqual(reverted_auto_reel, base_by_name["PetitAutoReel"])

        # 校验原有 5 项新增任务与 7 项拆分扩展日常实验任务的核心结构、标签与选项列表
        expected_added_contracts = {
            "PetitOpenMeteors": ("routine", "new", None, ["Meteor_Types", "Meteor_MaxOpen"]),
            "PetitDailyFriendChat": ("routine", "new", None, ["FriendChat_FilterEnabled", "FriendChat_EmojiMode"]),
            "PetitDailyNeighbor": (
                "routine",
                "new",
                None,
                [
                    "DailyNeighbor_Plan",
                    "DailyNeighbor_PreferFavorite",
                    "DailyNeighbor_GiftCategory",
                    "DailyNeighbor_GiftItems",
                    "DailyNeighbor_NavTimeout",
                    "DailyNeighbor_AcceptRequests",
                    "DailyNeighbor_UseSpecialAbility",
                    "DailyNeighbor_InviteCompanion",
                ],
            ),
            "PetitNeighborPreferenceScan": (
                "routine",
                "new",
                "扫描星湾友邻喜好",
                [],
            ),
            "PetitFurnitureDyeing": (
                "routine",
                "new",
                "家具染色刷络米足迹",
                ["FurnitureDyeing_Rounds", "FurnitureDyeing_StartColor"],
            ),
            "PetitShopItemScan": (
                "routine",
                "new",
                "格连商店物品识别",
                ["ShopItemScan_Tabs", "ShopItemScan_AutoPublishDraft"],
            ),
            "PetitGlenSellDailyFish": (
                "routine",
                "new",
                None,
                ["GlenSell_QuotaMode", "GlenSell_ExcludeUndonated", "GlenSell_ExcludeRadiant", "GlenSell_ReserveCount"],
            ),
            "PetitGlenSellDishes": (
                "routine",
                "new",
                "格连料理逐份扫价与预选",
                [
                    "GlenSellDishes_Mode",
                    "GlenSellDishes_PlanJson",
                    "GlenSellDishes_ProtectBuff",
                    "GlenSellDishes_ProtectMiracle",
                ],
            ),
            "PetitStaminaResupply": (
                "routine",
                "new",
                None,
                [
                    "StaminaResupply_Recipe",
                    "StaminaResupply_CookRounds",
                    "StaminaResupply_MaxQuality",
                    "StaminaResupply_BuyIngredients",
                    "StaminaResupply_ReturnToCoast",
                ],
            ),
            "PetitBackpackScan": ("routine", "new", None, ["BackpackScan_Tabs", "BackpackScan_AutoOpen"]),
            "PetitValueCook": (
                "crafting",
                "new",
                None,
                [
                    "ValueCook_Least",
                    "ValueCook_MaxPortions",
                    "ValueCook_FruitTier",
                    "ValueCook_VegetableTier",
                    "ValueCook_FishTier",
                    "ValueCook_FlowerTier",
                    "ValueCook_MaxQuality",
                    "ValueCook_MaxStars",
                    "ValueCook_Keep",
                    "ValueCook_Preview",
                ],
            ),
            "PetitCookingInventoryScan": ("crafting", "new", "扫描料理库存", []),
            "PetitCookingRecipeScan": ("crafting", "new", "扫描料理菜谱", []),
            "PetitRecipeExplore": (
                "crafting",
                "new",
                "独立菜谱探索",
                [
                    "RecipeExplore_Mode",
                    "RecipeExplore_MaxQuality",
                    "RecipeExplore_Reserve",
                    "RecipeExplore_MaxRuns",
                    "RecipeExplore_ConfirmRare",
                    "RecipeExplore_Rescan",
                    "RecipeExplore_PlanJson",
                ],
            ),
            "PetitCraftQueue": ("crafting", "new", None, ["CraftQueue_PlanJson"]),
            "PetitWoodcutPickup": ("gathering", "new", None, ["WoodcutPickup_WalkMode", "WoodcutPickup_MaxMinutes"]),
            "PetitRhythmChallenge": ("crafting", "new", None, ["RhythmChallenge_Rounds", "RhythmChallenge_Interval"]),
            "PetitMusicPlay": ("crafting", "new", "自动音乐演奏", ["MusicPlay_PlanJson"]),
            "PetitIslandHdStitch": (
                "mapping",
                "new",
                "全岛高清仅拼图",
                ["HdStitch_Mode", "HdStitch_SouthEdgeSupplement", "HdStitch_ShareQualityTelemetry"],
            ),
            "PetitAutoFlowerPicking": (
                "gathering",
                "new",
                None,
                [
                    "Flower_NavMode",
                    "Flower_MapNavToStart",
                    "Flower_PatrolOnly",
                    "Flower_HarvestSides",
                    "Flower_StepsPerStop",
                    "Flower_HoldPickupSeconds",
                    "Flower_MaxTotalMinutes",
                    "Flower_AutoJump",
                ],
            ),
            "PetitFlowerPlacement": (
                "gathering",
                "new",
                "自动花朵摆阵",
                ["FlowerPlacement_Mode", "FlowerPlacement_PlanJson"],
            ),
            "PetitExtStarAnchor": ("developer", "experimental", "星锚每日限购", ["ExtStarAnchor_Limit"]),
            "PetitExtYunguoCommission": ("developer", "experimental", "云果委托交付", ["ExtYunguo_MaxOrders"]),
            "PetitExtCropMarket": ("developer", "experimental", "作物行情高价出售", ["ExtCropMarket_MinRatio"]),
            "PetitExtPhoto78": ("developer", "experimental", "七八照相小角落浏览", ["ExtPhoto78_BrowseCount"]),
            "PetitExtRebelStone": ("developer", "experimental", "反叛石收集", []),
            "PetitExtNpcGift": ("developer", "experimental", "NPC 每日赠礼", []),
            "PetitExtLucaTree": ("developer", "experimental", "露卡树互动", []),
            "PetitSixPondFishing": (
                "periodic",
                "experimental",
                "双排六池顺时针钓鱼",
                [
                    "SixPond_RouteOnly",
                    "SixPond_StopLimits",
                    "SixPond_AutoEat",
                    "SixPond_TravelFood",
                    "SixPond_AutoClaimFootprints",
                    "SixPond_RadiantScreenshot",
                    "SixPond_TurboCastV4",
                    "SixPond_AimJudgements",
                    "SixPond_CastStrategy",
                    "SixPond_TargetQuality",
                    "SixPond_FastBite",
                    "SixPond_BiteTimeoutS",
                    "SixPond_ReelTimeoutS",
                    "SixPond_EnableSprint",
                    "SixPond_NoCatchNotify",
                    "SixPond_AutoAcceptVisit",
                    "SixPond_UseKnockAudio",
                    "SixPond_UseOnnx",
                    "SixPond_Debug",
                ],
            ),
        }
        for tname, (grp, mat, expected_label, opts) in expected_added_contracts.items():
            t = tasks_by_name[tname]
            self.assertEqual(t["entry"], tname)
            self.assertEqual(t["group"], [grp])
            self.assertEqual(t["maturity"], mat)
            if tname in EXPECTED_EXT_DAILY_TASKS:
                self.assertEqual(t["controller"], ["petit_android"])
            self.assertFalse(t["default_check"])
            if expected_label is not None:
                self.assertEqual(t["label"], expected_label)
            self.assertEqual(t.get("option", []), opts, f"新增任务 {tname} 选项列表不匹配")

        # 校验全部迁移基线任务的选项升级
        expected_migrated_deltas = {
            "PetitAlbumSync": ([], None),
            "PetitClaimBazaarDaily": (["BazaarDaily_AutoReturnHome"], None),
            "PetitFixedFishing": (["Fishing_UseKnockAudio"], None),
            "PetitCoastalFishing": (
                None,
                [
                    "CoastalFish_NavMode",
                    "CoastalFish_MapNavToStart",
                    "CoastalFish_CustomStop",
                    "CoastalFish_NoCatchStopMin",
                    "CoastalFish_PatrolMode",
                    "CoastalFish_PatrolOnly",
                    "CoastalFish_ContinuousSprint",
                    "CoastalFish_AutoJump",
                    "CoastalFish_TargetQuality",
                    "CoastalFish_CastStrategy",
                    "CoastalFish_BiteTimeoutS",
                    "CoastalFish_ReelTimeoutS",
                    "CoastalFish_AutoEat",
                    "CoastalFish_AutoClaimFootprints",
                    "CoastalFish_OcrCatchName",
                    "CoastalFish_RadiantScreenshot",
                    "CoastalFish_GentleRedline",
                    "CoastalFish_UseKnockAudio",
                    "CoastalFish_UseOnnx",
                    "CoastalFish_VisitUnstuck",
                    "CoastalFish_VisitStarCode",
                ],
            ),
            "PetitRiverFishing": (
                None,
                [
                    "RiverFish_NavMode",
                    "RiverFish_MapNavToStart",
                    "RiverFish_CustomStop",
                    "RiverFish_PatrolMode",
                    "RiverFish_AutoJump",
                    "RiverFish_CastStrategy",
                    "RiverFish_BiteTimeoutS",
                    "RiverFish_ReelTimeoutS",
                    "RiverFish_AutoEat",
                    "RiverFish_AutoClaimFootprints",
                    "RiverFish_OcrCatchName",
                    "RiverFish_RadiantScreenshot",
                    "RiverFish_GentleRedline",
                    "RiverFish_UseKnockAudio",
                    "RiverFish_UseOnnx",
                ],
            ),
            "PetitInlandLakeFishing": (
                None,
                [
                    "PondFish_NavMode",
                    "PondFish_MapNavToStart",
                    "PondFish_CustomStop",
                    "PondFish_EnableSprint",
                    "PondFish_AutoJump",
                    "PondFish_CastStrategy",
                    "PondFish_TargetQuality",
                    "PondFish_BiteTimeoutS",
                    "PondFish_ReelTimeoutS",
                    "PondFish_AutoEat",
                    "PondFish_AutoClaimFootprints",
                    "PondFish_OcrCatchName",
                    "PondFish_RadiantScreenshot",
                    "PondFish_GentleRedline",
                    "PondFish_UseKnockAudio",
                    "PondFish_FastBite",
                    "PondFish_NoCatchNotify",
                    "PondFish_AutoAcceptVisit",
                    "PondFish_UseOnnx",
                ],
            ),
            "PetitBazaarBridgeFishing": (
                None,
                [
                    "BazaarFish_CustomStop",
                    "BazaarFish_AvoidCompetition",
                    "BazaarFish_CastStrategy",
                    "BazaarFish_BiteTimeoutS",
                    "BazaarFish_ReelTimeoutS",
                    "BazaarFish_AutoEat",
                    "BazaarFish_OcrCatchName",
                    "BazaarFish_GentleRedline",
                    "BazaarFish_UseKnockAudio",
                    "BazaarFish_UseOnnx",
                ],
            ),
            "PetitCoastalPickup": (
                None,
                [
                    "CoastalPickup_NavMode",
                    "CoastalPickup_MapNavToStart",
                    "CoastalPickup_BlockSnowball",
                    "CoastalPickup_PatrolMode",
                    "CoastalPickup_PatrolMinutes",
                    "CoastalPickup_IntervalMinutes",
                    "CoastalPickup_MaxCycles",
                    "CoastalPickup_EnableTongs",
                    "CoastalPickup_AutoEat",
                    "CoastalPickup_AutoSprint",
                    "CoastalPickup_VisitUnstuck",
                    "CoastalPickup_VisitStarCode",
                ],
            ),
            "PetitAutoBugCatch": (None, ["BugCatch_MaxCatches", "BugCatch_AutoEat", "BugCatch_MaxMinutes"]),
            "PetitAutoTongs": (None, ["Tongs_MaxCatches", "Tongs_AutoEat", "Tongs_MaxMinutes"]),
            "PetitAutoNavigate": (None, ["Nav_TargetType", "Nav_TargetName", "Nav_TimeoutS", "Nav_AllowSprint", "Nav_AllowJump", "Nav_CheckpointDensity"]),
            "PetitNpcChat": (None, ["NpcChat_Target", "NpcChat_TargetName", "NpcChat_NavMode", "NpcChat_Rounds"]),
            "PetitExplorationAssist": (
                [
                    "Explore_EnableRhythmAudio",
                    "Explore_EnableRhythmFreePress",
                    "Explore_AutoReelUseKnockAudio",
                    "Explore_EnablePlanetGift",
                ],
                None,
            ),
            "PetitShopBulkBuy": (["ShopBuy_AutoNavigate"], None),
            "PetitAutoRhythm": (["Rhythm_EnableAudio"], None),
            "PetitAutoWoodcutting": (None, ["Wood_RouteStyle", "Wood_MapNavToStart"]),
            "PetitAutoCooking": (["Cooking_StopWhenDailyFull"], None),
        }
        for tname, (added_opts, exact_opts) in expected_migrated_deltas.items():
            cur = tasks_by_name[tname]
            base_t = base_by_name[tname]
            self.assertEqual(cur["entry"], base_t["entry"])
            self.assertEqual(cur["group"], [EXPECTED_GROUP_BY_TASK[tname]])
            if exact_opts is not None:
                self.assertEqual(cur["option"], exact_opts)
                if tname == "PetitAutoWoodcutting":
                    self.assertEqual(cur["label"], "自动砍树")
            else:
                for opt_name in added_opts:
                    self.assertIn(opt_name, cur["option"], f"迁移任务 {tname} 缺少 {opt_name}")
                self.assertEqual(
                    [o for o in cur["option"] if o not in set(added_opts)],
                    base_t["option"],
                    f"迁移任务 {tname} 原有选项顺序漂移",
                )
        self.assertIn("全六大类", tasks_by_name["PetitAlbumSync"]["description"])

    def test_source_tree_line_budget_and_net_reduction(self) -> None:
        src_files = sorted(SRC_DIR.rglob("*.json"))
        self.assertGreaterEqual(len(src_files), 12)
        total_src_lines = 0
        for path in src_files:
            raw = path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"源码文件 {path} 严禁含 UTF-8 BOM")
            line_count = len(raw.decode("utf-8").splitlines())
            self.assertLessEqual(line_count, 800, f"源码文件 {path} 超过 800 行上限（实测 {line_count}）")
            total_src_lines += line_count

        compiled_lines = len(self.rendered.splitlines())
        reduction_ratio = 1.0 - (total_src_lines / compiled_lines)
        self.assertGreaterEqual(
            reduction_ratio,
            0.40,
            f"源码总行数净瘦身不足 40%（源码 {total_src_lines} vs 编译产物 {compiled_lines}，净减 {reduction_ratio:.1%}）",
        )

    def test_check_mode_detects_drift_and_rejects_invalid_maturity(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            drifted = tmp_root / "interface.json"
            with drifted.open("w", encoding="utf-8", newline="\n") as fp:
                fp.write(self.rendered + " ")
            self.assertEqual(
                compiler.main(["--src", str(SRC_DIR), "--out", str(drifted), "--check"]),
                1,
            )

            # 校验非法 maturity 会被编译期拦截
            bad_task_file = tmp_root / "bad_tasks.json"
            bad_task_file.write_text(
                json.dumps([{"name": "PetitBad", "maturity": "beta"}]),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                compiler._compile_tasks(
                    tmp_root,
                    {"task_files": ["bad_tasks.json"], "task_order": ["PetitBad"]},
                )

        with self.assertRaises(ValueError):
            compiler._resolve_option_spec(
                {"$use": "nonexistent_template"},
                {},
                opt_name="Bad_Opt",
            )

    def test_pi_v2_i18n_overlay_and_case_descriptions_sandbox(self) -> None:
        """隔离沙箱验证 PI V2 languages + $key + locales/{zh-cn,en}.json + cases[].description 编译与校验。"""
        base = compiler.build_interface_dict(SRC_DIR)
        synthetic_en: dict = {
            "schema_version": 1,
            "groups": {
                g["name"]: {"label": f"Group {g['name']}", "description": f"Group desc {g['name']}"}
                for g in base["group"]
            },
            "tasks": {
                t["name"]: {"label": f"Task {t['name']}", "description": f"Task desc {t['name']}"}
                for t in base["task"]
            },
            "presets": {
                p["name"]: {"label": f"Preset {p['name']}", "description": f"Preset desc {p['name']}"}
                for p in base["preset"]
            },
            "options": {
                on: {"label": f"Option {on}", "description": f"Option desc {on}"}
                for on in base["option"]
            },
            "case_labels": {},
            "input_labels": {},
        }
        for idx, lbl in enumerate(
            sorted({c.get("label", "") for od in base["option"].values() for c in od.get("cases", []) if c.get("label")})
        ):
            synthetic_en["case_labels"][lbl] = f"CaseLabel{idx}"
        for idx, lbl in enumerate(
            sorted({i.get("label", "") for od in base["option"].values() for i in od.get("inputs", []) if i.get("label")})
        ):
            synthetic_en["input_labels"][lbl] = f"InputLabel{idx}"

        synthetic_case_descs = {
            "schema_version": 1,
            "cases": {
                "Fishing_CastStrategy": {
                    "v040_adaptive": {
                        "zh": "默认全时段自适应策略，自动随昼夜微调抛竿力度。",
                        "en": "Default all-day adaptive cast strategy with automatic day-night scaling.",
                    }
                }
            },
        }

        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            i18n_dir = tmp_root / "i18n"
            i18n_dir.mkdir(parents=True, exist_ok=True)
            (i18n_dir / "en_overlay.json").write_text(
                json.dumps(synthetic_en, ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8",
            )
            (i18n_dir / "case_descriptions.json").write_text(
                json.dumps(synthetic_case_descs, ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8",
            )
            out_iface = tmp_root / "out" / "interface.json"
            out_locales = tmp_root / "out" / "locales"

            rc_build = compiler.main(
                ["--src", str(SRC_DIR), "--out", str(out_iface), "--i18n-dir", str(i18n_dir)]
            )
            self.assertEqual(0, rc_build)
            rc_check = compiler.main(
                ["--src", str(SRC_DIR), "--out", str(out_iface), "--i18n-dir", str(i18n_dir), "--check"]
            )
            self.assertEqual(0, rc_check)

            compiled_doc = json.loads(out_iface.read_text(encoding="utf-8"))
            zh_map = json.loads((out_locales / "zh-cn.json").read_text(encoding="utf-8"))
            en_map = json.loads((out_locales / "en.json").read_text(encoding="utf-8"))

            self.assertEqual(
                {"zh-CN": "./locales/zh-cn.json", "en": "./locales/en.json"},
                compiled_doc["languages"],
            )
            self.assertEqual(set(zh_map.keys()), set(en_map.keys()))
            self.assertEqual(
                "$option.Fishing_CastStrategy.case.v040_adaptive.description",
                compiled_doc["option"]["Fishing_CastStrategy"]["cases"][-1]["description"],
            )
            self.assertEqual(
                "Default all-day adaptive cast strategy with automatic day-night scaling.",
                en_map["option.Fishing_CastStrategy.case.v040_adaptive.description"],
            )
            # welcome 保持直出，兼容 TelemetryBoundaryTest
            self.assertTrue(compiled_doc["welcome"][0].startswith("## 免费开源声明"))
            # 英文 locale 零中文残留且零 URL
            for k, v in en_map.items():
                self.assertIsNone(compiler._CJK_PATTERN.search(v), f"en locale 残留中文: {k}={v!r}")
                self.assertIsNone(compiler._URL_PATTERN.search(v), f"en locale 含 URL: {k}={v!r}")

            # 篡改 locale 文件必须触发 --check 失败
            (out_locales / "en.json").write_text("{}\n", encoding="utf-8")
            self.assertEqual(
                1,
                compiler.main(
                    ["--src", str(SRC_DIR), "--out", str(out_iface), "--i18n-dir", str(i18n_dir), "--check"]
                ),
            )

            # 不存在的选项/分支名必须被编译期拦截
            bad_cases = {"schema_version": 1, "cases": {"NonExistent_Option": {"on": {"zh": "a", "en": "b"}}}}
            (i18n_dir / "case_descriptions.json").write_text(json.dumps(bad_cases), encoding="utf-8")
            with self.assertRaises(ValueError):
                compiler.build_interface_bundle(SRC_DIR, i18n_dir=i18n_dir)

    def test_real_repo_i18n_locales_when_overlay_present(self) -> None:
        if not (I18N_DIR / "en_overlay.json").is_file():
            self.skipTest("config/docs_src/i18n/en_overlay.json not yet populated")
        self.assertIsNotNone(self.disk_zh_locale)
        self.assertIsNotNone(self.disk_en_locale)
        self.assertEqual(set(self.disk_zh_locale.keys()), set(self.disk_en_locale.keys()))
        refs = compiler._collect_dollar_refs(self.disk_raw_data)
        self.assertEqual(refs, set(self.disk_zh_locale.keys()))
        for k, v in self.disk_en_locale.items():
            self.assertIsNone(compiler._CJK_PATTERN.search(v), f"resource/locales/en.json 残留中文: {k}={v!r}")
            self.assertIsNone(compiler._URL_PATTERN.search(v), f"resource/locales/en.json 含 URL: {k}={v!r}")
        for k, v in self.disk_zh_locale.items():
            self.assertIsNone(compiler._URL_PATTERN.search(v), f"resource/locales/zh-cn.json 含 URL: {k}={v!r}")


if __name__ == "__main__":
    unittest.main()
