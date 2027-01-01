package com.aliothmoon.maafw.cooking

import java.util.Locale

const val COOKING_PLAN_OPTION: String = "Cooking_Plan"
const val COOKING_PLAN_FIELD_NAME: String = "cooking_plan"
const val COOKING_PLAN_SCHEMA_VERSION: Int = 1
const val MAX_COOKING_PLAN_ENTRIES: Int = 30
const val MAX_COOKING_PLAN_ROUNDS: Int = 99
const val MAX_COOKING_PLAN_PORTIONS: Int = 999
const val MAX_RECIPE_NAME_LENGTH: Int = 48

/** PR #1494：统一表示 ∞（份数为做到材料用完；星级保留为该星级全部保留）。 */
const val COOKING_UNLIMITED_PORTIONS: Int = -1
const val COOKING_KEEP_ALL: Int = -1
const val ALL_FISH_RESERVE_KEY: String = "all_fish"
const val NO_STAR_LEVEL: Int = 0

/** PR #1446：食材组引用前缀与数量上限。 */
const val INGREDIENT_GROUP_PREFIX: String = "group:"
const val MAX_INGREDIENT_GROUPS: Int = 50
const val MAX_INGREDIENT_GROUP_NAME_LENGTH: Int = 24

/** 烹饪厨具类型，与 `cuisine_recipes.json` 的 `appliance` 字段一一对应。 */
enum class CookingAppliance(val id: String) {
    POT("pot"),
    OVEN("oven"),
    JUICER("juicer"),
    ANY("any"),
    ;

    companion object {
        fun fromRaw(raw: String?): CookingAppliance {
            return when (raw?.trim()?.lowercase(Locale.ROOT).orEmpty()) {
                "pot" -> POT
                "oven" -> OVEN
                "juicer" -> JUICER
                else -> ANY
            }
        }
    }
}

/** 菜谱分类，与 `cuisine_recipes.json` 的 `category` 字段对应。 */
enum class CookingCategory(val id: String) {
    SIMPLE("simple"),
    SIGNATURE("signature"),
    BANQUET("banquet"),
    MIRACLE("miracle"),
    MYSTERIOUS("mysterious"),
    SECRET("secret"),
    FREE("free"),
    ;

    companion object {
        fun fromRaw(raw: String?): CookingCategory {
            return entries.firstOrNull {
                it.id.equals(raw?.trim().orEmpty(), ignoreCase = true)
            } ?: SIMPLE
        }
    }
}

/** 菜谱品质等级，[rank] 越大品质越高。 */
enum class CookingQuality(val id: String, val rank: Int) {
    NORMAL("normal", 0),
    PURPLE("purple", 1),
    GOLD("gold", 2),
    ;

    companion object {
        fun fromRaw(raw: String?): CookingQuality {
            return when (raw?.trim()?.lowercase(Locale.ROOT).orEmpty()) {
                "gold" -> GOLD
                "purple" -> PURPLE
                else -> NORMAL
            }
        }
    }
}

/** 单格食材槽要求，[accepts] 为可接受的食材 ID 或大类标签列表。 */
data class IngredientSlot(
    val accepts: List<String>,
    val label: String,
    val quality: String = "normal",
    val isCategory: Boolean = false,
)

/** 单道菜谱静态数据模型（离线加载自 `resource/data/cuisine_recipes.json`）。 */
data class CookingRecipe(
    val id: String,
    val name: String,
    val category: CookingCategory,
    val appliance: CookingAppliance,
    val quality: CookingQuality,
    val stamina: Int,
    val ingredients: List<IngredientSlot>,
    val tags: List<String> = emptyList(),
    val buffFamily: String = "none",
    val buffLabel: String = "",
    val unlockCondition: String = "",
)

/** 烹饪计划条目的显式食材消耗声明（对齐 C++ `PlanIngredientReq`：`{name, count}`）。 */
@kotlinx.serialization.Serializable
data class CookingPlanIngredient(
    val name: String,
    val count: Int = 1,
)

/** 烹饪计划中的单条执行项（P1-01 JSON 真源 + #1408/#1446/#1494 槽位食材组、跟随与 ∞ 份数）。 */
data class CookingPlanEntry(
    val recipeId: String,
    val appliance: CookingAppliance = CookingAppliance.ANY,
    val rounds: Int = 1,
    val recipeName: String = recipeId,
    val category: String = "",
    val slotMaterials: List<List<String>> = emptyList(),
    val followPrevious: List<Int> = emptyList(),
    val unlockFirst: Boolean = false,
    val unlimited: Boolean = rounds == COOKING_UNLIMITED_PORTIONS,
    val ingredients: List<CookingPlanIngredient> = emptyList(),
    val mastered: Boolean? = null,
)

/** PR #1446：食材组中的单个食材成员与可选星级上限（1..3）。 */
@kotlinx.serialization.Serializable
data class IngredientGroupItem(
    val id: String,
    val maxStars: Int? = null,
)

/** PR #1446：多菜可共用的自定义食材组（清单中以 `group:<id>` 引用）。 */
@kotlinx.serialization.Serializable
data class IngredientGroup(
    val id: String,
    val name: String,
    val items: List<IngredientGroupItem> = emptyList(),
)

/**
 * PR #955 / #1494：食材逐星保留规则。
 * - `keep` 键为星级（0=无星级，1..3=对应星级），值 >= 0 为保留个数，[COOKING_KEEP_ALL] (-1) 表示全部保留；
 * - `stars` 为允许使用的星级白名单（null 表示跟随全局 `maxStars`）；
 * - `legacyTotal` 仅用于兼容旧版全星级合计保留数。
 */
@kotlinx.serialization.Serializable
data class IngredientReserveRule(
    val keep: Map<Int, Int> = emptyMap(),
    val stars: List<Int>? = null,
    val legacyTotal: Int = 0,
) {
    val isByStar: Boolean
        get() = stars != null || keep.values.any { it > 0 || it == COOKING_KEEP_ALL }

    val isEmpty: Boolean
        get() = !isByStar && legacyTotal <= 0

    fun isKeepAll(starLevel: Int): Boolean = keep[starLevel] == COOKING_KEEP_ALL

    fun keepAt(starLevel: Int): Int {
        val raw = keep[starLevel] ?: 0
        return if (raw == COOKING_KEEP_ALL) COOKING_KEEP_ALL else raw.coerceAtLeast(0)
    }

    fun allowsStar(starLevel: Int, maxStars: Int = 3): Boolean {
        if (isKeepAll(starLevel)) return false
        if (!isByStar) return starLevel <= maxStars
        if (starLevel == NO_STAR_LEVEL) {
            val hasStarKeep = (1..3).any { (keep[it] ?: 0) != 0 }
            return stars == null && !hasStarKeep
        }
        val explicit = stars
        if (explicit != null) return starLevel in explicit
        return starLevel <= maxStars
    }
}

/** 完整 `Cooking_Plan` JSON 契约文档（Kotlin ↔ C++ 唯一真源）。 */
data class CookingPlanDocument(
    val version: Int = COOKING_PLAN_SCHEMA_VERSION,
    val entries: List<CookingPlanEntry> = emptyList(),
    val reserves: Map<String, IngredientReserveRule> = emptyMap(),
    val ingredientGroups: List<IngredientGroup> = emptyList(),
    val maxStars: Int = 3,
    val crabGuardEnabled: Boolean = true,
    val fallbackToSelected: Boolean? = null,
    val exploreUnmastered: Boolean? = null,
    val explore: Boolean = false,
    /** 区分 JSON 中是否显式声明了 `crab_guard_enabled`：未声明时才允许继承账号背包开关。 */
    val hasExplicitCrabGuard: Boolean = false,
    /** 禁用物品清单（规范烹饪食材 item_id，识别到即停并报告，高优先于品质上限且无菜谱豁免）。 */
    val excludedItems: List<String> = emptyList(),
    /** 区分 JSON 中是否显式声明了 `excluded_items`：未声明时才允许继承账号背包禁用清单。 */
    val hasExplicitExcludedItems: Boolean = false,
)

/** 菜谱筛选条件。 */
data class CookingPlanFilter(
    val appliance: CookingAppliance? = null,
    val category: CookingCategory? = null,
    val maxQuality: CookingQuality? = null,
    val onlyUnmastered: Boolean = false,
    val query: String = "",
)

/** 按当前食材库存反推的菜谱匹配结果。 */
data class InventoryReverseMatch(
    val recipe: CookingRecipe,
    val maxCraftableDishes: Int,
    val missingIngredients: List<String>,
    val proficiencyRemaining: Int,
)

/** 烹饪计划预览汇总（用于 UI 预览与执行前校验）。 */
data class CookingPlanPreview(
    val entries: List<CookingPlanEntry>,
    val totalRounds: Int,
    val estimatedStamina: Int,
    val fallbackToSelectedOnMissing: Boolean = true,
)

/** PR #1690 / #1881：按熟练度与菜谱品质估算轮数的精确程度。 */
enum class RoundBound {
    EXACT,
    MOST,
    ABOUT,
}

/** 单道菜的轮数估算结果。 */
data class RecipeRoundEstimate(
    val rounds: Int,
    val bound: RoundBound,
)

/** PR #1881：与 `cuisine_proficiency.json` 共用的各品质每日熟练度有效份数阈值（null 表示逐份做）。 */
data class CookingProficiencyThresholds(
    val normal: Int? = 5,
    val purple: Int? = null,
    val gold: Int? = 3,
) {
    fun forQuality(quality: CookingQuality): Int? = when (quality) {
        CookingQuality.NORMAL -> normal
        CookingQuality.PURPLE -> purple
        CookingQuality.GOLD -> gold
    }

    companion object {
        val DEFAULT = CookingProficiencyThresholds()
    }
}
