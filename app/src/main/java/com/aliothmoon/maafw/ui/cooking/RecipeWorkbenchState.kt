package com.aliothmoon.maafw.ui.cooking

import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingCategory
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingItemSpec
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.CookingRecipeDetail
import com.aliothmoon.maafw.cooking.IngredientSlot
import java.util.Locale

/** 菜谱工作台列表排序方式。 */
enum class RecipeSortOrder {
    DEFAULT,
    STAMINA_DESC,
}

/** 菜谱工作台多维筛选与排序状态。 */
data class RecipeWorkbenchFilter(
    val query: String = "",
    val appliance: CookingAppliance? = null,
    val category: CookingCategory? = null,
    val quality: CookingQuality? = null,
    val zeroRareOnly: Boolean = false,
    val sortOrder: RecipeSortOrder = RecipeSortOrder.DEFAULT,
) {
    /** 存在任一非默认搜索、筛选或排序条件时返回 true，用于控制重置按钮显隐。 */
    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            appliance != null ||
            category != null ||
            quality != null ||
            zeroRareOnly ||
            sortOrder != RecipeSortOrder.DEFAULT
}

/** 合并基础菜谱、补充详情与各槽位候选食材后的只读展示条目。 */
data class RecipeCatalogEntry(
    val recipe: CookingRecipe,
    val detail: CookingRecipeDetail?,
    val slotCandidates: List<List<CookingItemSpec>>,
    val zeroRareIngredients: Boolean,
    val originalIndex: Int,
)

/** 单个食材槽位在互动售价试算器中的当前选择。 */
data class RecipeSlotSaleSelection(
    val slotIndex: Int,
    val slotLabel: String,
    val slotQuality: CookingQuality,
    val candidates: List<CookingItemSpec>,
    val selectedIndex: Int = 0,
    val star: Int = 1,
) {
    val selectedItem: CookingItemSpec?
        get() = candidates.getOrNull(selectedIndex)

    val unitPrice: Int
        get() = selectedItem?.priceForStar(star) ?: 0
}

/** 互动售价试算器聚合结果。 */
data class RecipeSaleEstimate(
    val rawIngredientTotal: Int,
    val perfectSalePrice: Int,
    val profitDelta: Int,
    val pricedSlotCount: Int,
    val totalSlotCount: Int,
) {
    val hasPricingData: Boolean get() = pricedSlotCount > 0
}

/** 友邻赠礼反应语义枚举，避免 UI 层直接比较中文原始串。 */
enum class GiftReactionKind {
    LOVE,
    LIKE,
    DISLIKE,
    OTHER,
}

private const val RAW_REACTION_LOVE = "\u559C\u7231"
private const val RAW_REACTION_LIKE = "\u597D\u611F"
private const val RAW_REACTION_DISLIKE = "\u53CD\u611F"
private val INTERNAL_ASCII_ENUM_TOKEN_REGEX = Regex("^[a-z][a-z0-9_]*$")

/**
 * 解析缺少详细候选食材时的槽位回退展示胶囊：
 * 过滤掉纯 ASCII snake_case 内部枚举 token（如 `any_fruit` / `any_fish` / `any_grain` / `shellfish`）
 * 以及与 [IngredientSlot.label] 重复的条目；若全部被过滤则温和回退至本地化的 [IngredientSlot.label]。
 */
internal fun resolveFallbackSlotLabels(slot: IngredientSlot): List<String> {
    val label = slot.label.trim()
    val readableTokens = slot.accepts
        .asSequence()
        .map { it.trim() }
        .filter { token ->
            token.isNotEmpty() &&
                token != label &&
                !INTERNAL_ASCII_ENUM_TOKEN_REGEX.matches(token)
        }
        .distinct()
        .toList()
    if (readableTokens.isNotEmpty()) return readableTokens
    return if (label.isNotEmpty() && !INTERNAL_ASCII_ENUM_TOKEN_REGEX.matches(label)) {
        listOf(label)
    } else {
        emptyList()
    }
}

/** 判断菜谱是否仅依赖普通品质食材槽位（排除无固定槽位的奇迹盛宴与神秘失败菜）。 */
fun isZeroRareRecipe(recipe: CookingRecipe): Boolean {
    if (recipe.ingredients.isEmpty()) return false
    return recipe.ingredients.all { CookingQuality.fromRaw(it.quality) == CookingQuality.NORMAL }
}

/** 将离线菜谱目录与详情/价格目录聚合为工作台检索条目列表。 */
fun buildRecipeEntries(
    recipes: List<CookingRecipe>,
    detailsCatalog: CookingDetailsCatalog,
): List<RecipeCatalogEntry> {
    return recipes.mapIndexed { index, recipe ->
        val detail = detailsCatalog.detailForRecipe(recipe.name)
        val detailSlots = detailsCatalog.slotItemSpecs(recipe.name)
        val slotCount = maxOf(recipe.ingredients.size, detailSlots.size)
        val candidates = (0 until slotCount).map { slotIdx ->
            val fromDetail = detailSlots.getOrNull(slotIdx).orEmpty().distinctBy { it.id }
            if (fromDetail.isNotEmpty()) {
                fromDetail
            } else {
                val slot = recipe.ingredients.getOrNull(slotIdx)
                slot?.accepts.orEmpty()
                    .mapNotNull { token -> detailsCatalog.findItem(token) }
                    .distinctBy { it.id }
            }
        }
        RecipeCatalogEntry(
            recipe = recipe,
            detail = detail,
            slotCandidates = candidates,
            zeroRareIngredients = isZeroRareRecipe(recipe),
            originalIndex = index,
        )
    }
}

/**
 * 按关键词（多词空格组合，匹配中文名/英文名/繁体名/食材名/Buff/标签/解锁来源）、
 * 厨具、分类、品质、零稀有食材开关筛选菜谱，并按指定顺序稳定排序。
 */
fun filterAndSortRecipes(
    entries: List<RecipeCatalogEntry>,
    filter: RecipeWorkbenchFilter,
): List<RecipeCatalogEntry> {
    val tokens = filter.query
        .trim()
        .lowercase(Locale.ROOT)
        .split(Regex("\\s+"))
        .filter { it.isNotEmpty() }

    val filtered = entries.filter { entry ->
        val recipe = entry.recipe
        if (filter.appliance != null && recipe.appliance != filter.appliance) return@filter false
        if (filter.category != null && recipe.category != filter.category) return@filter false
        if (filter.quality != null && recipe.quality != filter.quality) return@filter false
        if (filter.zeroRareOnly && !entry.zeroRareIngredients) return@filter false
        if (tokens.isNotEmpty() && !matchesQueryTokens(entry, tokens)) return@filter false
        true
    }

    return when (filter.sortOrder) {
        RecipeSortOrder.DEFAULT -> filtered.sortedBy { it.originalIndex }
        RecipeSortOrder.STAMINA_DESC -> filtered.sortedWith(
            compareByDescending<RecipeCatalogEntry> { it.recipe.stamina }
                .thenByDescending { it.recipe.quality.rank }
                .thenBy { it.originalIndex },
        )
    }
}

private fun matchesQueryTokens(entry: RecipeCatalogEntry, tokens: List<String>): Boolean {
    val recipe = entry.recipe
    val detail = entry.detail
    val fields = buildList {
        add(recipe.name)
        add(recipe.id)
        if (recipe.buffLabel.isNotBlank()) add(recipe.buffLabel)
        if (recipe.unlockCondition.isNotBlank()) add(recipe.unlockCondition)
        recipe.tags.forEach { add(it) }
        recipe.ingredients.forEach { slot ->
            add(slot.label)
            slot.accepts.forEach { add(it) }
        }
        if (detail != null) {
            if (detail.enName.isNotBlank()) add(detail.enName)
            if (detail.twName.isNotBlank()) add(detail.twName)
            if (!detail.unlockSource.isNullOrBlank()) add(detail.unlockSource)
        }
        entry.slotCandidates.forEach { list ->
            list.forEach { item ->
                add(item.name)
                if (item.enName.isNotBlank()) add(item.enName)
            }
        }
    }.map { it.lowercase(Locale.ROOT) }

    return tokens.all { token -> fields.any { field -> field.contains(token) } }
}

/** 为详情弹窗构建各食材槽位的初始售价试算状态（默认选首位候选食材与 1★）。 */
fun buildInitialSaleSelections(entry: RecipeCatalogEntry): List<RecipeSlotSaleSelection> {
    val slotCount = maxOf(entry.recipe.ingredients.size, entry.slotCandidates.size)
    if (slotCount == 0) return emptyList()
    return (0 until slotCount).map { idx ->
        val slot = entry.recipe.ingredients.getOrNull(idx)
        val candidates = entry.slotCandidates.getOrNull(idx).orEmpty()
        RecipeSlotSaleSelection(
            slotIndex = idx,
            slotLabel = slot?.label?.ifBlank { slot.accepts.firstOrNull().orEmpty() }
                ?: candidates.firstOrNull()?.name.orEmpty(),
            slotQuality = CookingQuality.fromRaw(slot?.quality),
            candidates = candidates,
            selectedIndex = 0,
            star = 1,
        )
    }
}

/** 切换指定槽位的候选食材，自动夹紧索引并保留合法星级。 */
fun updateSaleSelectionItem(
    selections: List<RecipeSlotSaleSelection>,
    slotIndex: Int,
    candidateIndex: Int,
): List<RecipeSlotSaleSelection> {
    return selections.map { sel ->
        if (sel.slotIndex != slotIndex || sel.candidates.isEmpty()) {
            sel
        } else {
            val safeIdx = candidateIndex.coerceIn(0, sel.candidates.lastIndex)
            sel.copy(selectedIndex = safeIdx)
        }
    }
}

/** 切换指定槽位的食材星级（夹紧至 1..3★）。 */
fun updateSaleSelectionStar(
    selections: List<RecipeSlotSaleSelection>,
    slotIndex: Int,
    star: Int,
): List<RecipeSlotSaleSelection> {
    val safeStar = star.coerceIn(1, 3)
    return selections.map { sel ->
        if (sel.slotIndex == slotIndex) sel.copy(star = safeStar) else sel
    }
}

/** 按当前所选食材与星级实时聚合原始原料总价与上游 `CookingSale` 完美熟练度售价。 */
fun computeSaleEstimate(selections: List<RecipeSlotSaleSelection>): RecipeSaleEstimate {
    if (selections.isEmpty()) {
        return RecipeSaleEstimate(
            rawIngredientTotal = 0,
            perfectSalePrice = 0,
            profitDelta = 0,
            pricedSlotCount = 0,
            totalSlotCount = 0,
        )
    }
    val pricedSlots = selections.filter { it.selectedItem != null }
    val prices = pricedSlots.map { it.unitPrice }
    val rawTotal = prices.sum()
    val perfect = CookingDetailsCatalog.computePerfectSalePrice(prices)
    return RecipeSaleEstimate(
        rawIngredientTotal = rawTotal,
        perfectSalePrice = perfect,
        profitDelta = (perfect - rawTotal).coerceAtLeast(0),
        pricedSlotCount = pricedSlots.size,
        totalSlotCount = selections.size,
    )
}

/**
 * 解析槽位在图鉴图标表中的代表名称：优先具体候选首位（100% 命中 `wiki_icons.json`），
 * 缺失时依次回退至槽位标签与首个可接受标识。
 */
fun resolveSlotIconName(slot: IngredientSlot?, candidates: List<CookingItemSpec>): String {
    candidates.firstOrNull()?.name?.takeIf { it.isNotBlank() }?.let { return it }
    slot?.label?.takeIf { it.isNotBlank() }?.let { return it }
    return slot?.accepts?.firstOrNull().orEmpty()
}

/** 将 `cooking_details.json` 原始反应标签归一为类型安全枚举。 */
fun parseGiftReactionKind(rawResponse: String): GiftReactionKind {
    return when (rawResponse.trim()) {
        RAW_REACTION_LOVE -> GiftReactionKind.LOVE
        RAW_REACTION_LIKE -> GiftReactionKind.LIKE
        RAW_REACTION_DISLIKE -> GiftReactionKind.DISLIKE
        else -> GiftReactionKind.OTHER
    }
}

/** 依据当前界面语言决定具体食材展示名（英文界面优先英文名，其余优先中文名）。 */
fun resolveItemDisplayName(item: CookingItemSpec, languageTag: String): String {
    val isEnglish = languageTag.trim().lowercase(Locale.ROOT).startsWith("en")
    return if (isEnglish) item.enName.ifBlank { item.name } else item.name.ifBlank { item.enName }
}

@StringRes
fun applianceLabelRes(appliance: CookingAppliance): Int = when (appliance) {
    CookingAppliance.POT -> R.string.recipe_workbench_appliance_pot
    CookingAppliance.OVEN -> R.string.recipe_workbench_appliance_oven
    CookingAppliance.JUICER -> R.string.recipe_workbench_appliance_juicer
    CookingAppliance.ANY -> R.string.recipe_workbench_appliance_any
}

@StringRes
fun categoryLabelRes(category: CookingCategory): Int = when (category) {
    CookingCategory.SIMPLE -> R.string.recipe_workbench_category_simple
    CookingCategory.SIGNATURE -> R.string.recipe_workbench_category_signature
    CookingCategory.BANQUET -> R.string.recipe_workbench_category_banquet
    CookingCategory.SECRET -> R.string.recipe_workbench_category_secret
    CookingCategory.FREE -> R.string.recipe_workbench_category_free
    CookingCategory.MIRACLE -> R.string.recipe_workbench_category_miracle
    CookingCategory.MYSTERIOUS -> R.string.recipe_workbench_category_mysterious
}

@StringRes
fun qualityLabelRes(quality: CookingQuality): Int = when (quality) {
    CookingQuality.NORMAL -> R.string.recipe_workbench_quality_normal
    CookingQuality.PURPLE -> R.string.recipe_workbench_quality_purple
    CookingQuality.GOLD -> R.string.recipe_workbench_quality_gold
}

@StringRes
fun giftReactionLabelRes(kind: GiftReactionKind): Int? = when (kind) {
    GiftReactionKind.LOVE -> R.string.recipe_workbench_gift_love
    GiftReactionKind.LIKE -> R.string.recipe_workbench_gift_like
    GiftReactionKind.DISLIKE -> R.string.recipe_workbench_gift_dislike
    GiftReactionKind.OTHER -> null
}

@StringRes
fun neighborNameRes(neighborId: String): Int? = when (neighborId.trim().lowercase(Locale.ROOT)) {
    "dorjelang" -> R.string.recipe_workbench_neighbor_dorjelang
    "harpeno" -> R.string.recipe_workbench_neighbor_harpeno
    "heyu" -> R.string.recipe_workbench_neighbor_heyu
    "isaki" -> R.string.recipe_workbench_neighbor_isaki
    "medowlyn" -> R.string.recipe_workbench_neighbor_medowlyn
    "msafiri" -> R.string.recipe_workbench_neighbor_msafiri
    "rebella" -> R.string.recipe_workbench_neighbor_rebella
    "tika" -> R.string.recipe_workbench_neighbor_tika
    "yunguo" -> R.string.recipe_workbench_neighbor_yunguo
    "manna" -> R.string.recipe_workbench_neighbor_manna
    else -> null
}
