package com.aliothmoon.maafw.cooking

import java.util.Locale

const val COOKING_PLAN_OPTION: String = "Cooking_Plan"
const val COOKING_PLAN_FIELD_NAME: String = "cooking_plan"
const val MAX_COOKING_PLAN_ENTRIES: Int = 30
const val MAX_COOKING_PLAN_ROUNDS: Int = 99
const val MAX_RECIPE_NAME_LENGTH: Int = 48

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
                "pot", "砂锅", "灶台" -> POT
                "oven", "烤箱", "烧烤" -> OVEN
                "juicer", "榨汁机", "饮品" -> JUICER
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
                "gold", "金色" -> GOLD
                "purple", "紫色" -> PURPLE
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

/** 烹饪计划中的单条执行项。 */
data class CookingPlanEntry(
    val recipeId: String,
    val appliance: CookingAppliance = CookingAppliance.ANY,
    val rounds: Int = 1,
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
