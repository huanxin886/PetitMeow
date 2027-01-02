package com.aliothmoon.maafw.ui.cooking

import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingCategory
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingIngredientPolicy
import com.aliothmoon.maafw.cooking.CookingItemSpec
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.CookingRecipeDetail
import com.aliothmoon.maafw.cooking.IngredientSlot
import com.aliothmoon.maafw.cooking.MAX_COOKING_PLAN_PORTIONS
import com.aliothmoon.maafw.cooking.RecipeValueMetrics
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.creature.MultiNeighborGiftFilter
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import java.util.Locale

/** 菜谱工作台列表排序方式（对齐上游 #1633：默认 / 体力 / 性价比 / 卖出收益）。 */
enum class RecipeSortOrder {
    DEFAULT,
    STAMINA_DESC,
    EFFICIENCY_DESC,
    PROFIT_DESC,
}

/** 菜谱收集状态筛选（对齐上游 PR #1902）。 */
enum class RecipeCollectionFilter {
    ALL,
    COLLECTED,
    UNCOLLECTED,
}

/** 菜谱工作台多维筛选与排序状态（兼容单选旧字段与 PR #1897 多选/反选/多友邻送礼组合）。 */
data class RecipeWorkbenchFilter(
    val query: String = "",
    val appliance: CookingAppliance? = null,
    val category: CookingCategory? = null,
    val quality: CookingQuality? = null,
    val zeroRareOnly: Boolean = false,
    val craftableOnly: Boolean = false,
    val stapleOnly: Boolean = false,
    val collectionFilter: RecipeCollectionFilter = RecipeCollectionFilter.ALL,
    val sortOrder: RecipeSortOrder = RecipeSortOrder.DEFAULT,
    val qualitySelection: HandbookMultiSelection<CookingQuality> = HandbookMultiSelection.empty(),
    val applianceSelection: HandbookMultiSelection<CookingAppliance> = HandbookMultiSelection.empty(),
    val categorySelection: HandbookMultiSelection<CookingCategory> = HandbookMultiSelection.empty(),
    val tagSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val neighborGiftFilter: MultiNeighborGiftFilter = MultiNeighborGiftFilter.EMPTY,
) {
    val effectiveQualities: HandbookMultiSelection<CookingQuality>
        get() = if (!qualitySelection.isEmpty) qualitySelection
        else quality?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    val effectiveAppliances: HandbookMultiSelection<CookingAppliance>
        get() = if (!applianceSelection.isEmpty) applianceSelection
        else appliance?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    val effectiveCategories: HandbookMultiSelection<CookingCategory>
        get() = if (!categorySelection.isEmpty) categorySelection
        else category?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    /** 存在任一非默认搜索、筛选或排序条件时返回 true，用于控制重置按钮显隐。 */
    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            !effectiveAppliances.isEmpty ||
            !effectiveCategories.isEmpty ||
            !effectiveQualities.isEmpty ||
            !tagSelection.isEmpty ||
            neighborGiftFilter.isActive ||
            zeroRareOnly ||
            craftableOnly ||
            stapleOnly ||
            collectionFilter != RecipeCollectionFilter.ALL ||
            sortOrder != RecipeSortOrder.DEFAULT
}

const val RECIPE_CHIP_QUERY: String = "query"
const val RECIPE_CHIP_COLLECTION: String = "collection"
const val RECIPE_CHIP_QUALITY: String = "quality"
const val RECIPE_CHIP_APPLIANCE: String = "appliance"
const val RECIPE_CHIP_CATEGORY: String = "category"
const val RECIPE_CHIP_TAG: String = "tag"
const val RECIPE_CHIP_ZERO_RARE: String = "zeroRare"
const val RECIPE_CHIP_CRAFTABLE: String = "craftable"
const val RECIPE_CHIP_STAPLE: String = "staple"
const val RECIPE_CHIP_SORT: String = "sort"
const val RECIPE_CHIP_NEIGHBOR: String = "neighbor"

/** 按单颗芯片标识从 [RecipeWorkbenchFilter] 移除对应筛选条件（#1897 逐项 × 清除）。 */
fun removeRecipeFilterChip(
    filter: RecipeWorkbenchFilter,
    chip: HandbookActiveFilterChip,
): RecipeWorkbenchFilter = when (chip.groupKey) {
    RECIPE_CHIP_QUERY -> filter.copy(query = "")
    RECIPE_CHIP_COLLECTION -> filter.copy(collectionFilter = RecipeCollectionFilter.ALL)
    RECIPE_CHIP_ZERO_RARE -> filter.copy(zeroRareOnly = false)
    RECIPE_CHIP_CRAFTABLE -> filter.copy(craftableOnly = false)
    RECIPE_CHIP_STAPLE -> filter.copy(stapleOnly = false)
    RECIPE_CHIP_SORT -> filter.copy(sortOrder = RecipeSortOrder.DEFAULT)
    RECIPE_CHIP_QUALITY -> CookingQuality.entries.firstOrNull { it.name == chip.itemKey }?.let { q ->
        filter.copy(quality = null, qualitySelection = filter.effectiveQualities.remove(q))
    } ?: filter
    RECIPE_CHIP_APPLIANCE -> CookingAppliance.entries.firstOrNull { it.name == chip.itemKey }?.let { a ->
        filter.copy(appliance = null, applianceSelection = filter.effectiveAppliances.remove(a))
    } ?: filter
    RECIPE_CHIP_CATEGORY -> CookingCategory.entries.firstOrNull { it.name == chip.itemKey }?.let { c ->
        filter.copy(category = null, categorySelection = filter.effectiveCategories.remove(c))
    } ?: filter
    RECIPE_CHIP_TAG -> filter.copy(tagSelection = filter.tagSelection.remove(chip.itemKey))
    RECIPE_CHIP_NEIGHBOR -> filter.copy(neighborGiftFilter = filter.neighborGiftFilter.removeNeighbor(chip.itemKey))
    else -> filter
}

/** 计算单道菜谱针对某友邻的所有送礼反应集合。 */
fun recipeNeighborReactions(entry: RecipeCatalogEntry, neighborId: String): Set<GiftReaction> {
    val cleanNb = neighborId.trim()
    val detail = entry.detail ?: return emptySet()
    val result = LinkedHashSet<GiftReaction>()
    for (gr in detail.giftReactions) {
        if (!gr.neighborId.equals(cleanNb, ignoreCase = true)) continue
        for (rule in gr.rules) {
            when (parseGiftReactionKind(rule.response)) {
                GiftReactionKind.LOVE -> result.add(GiftReaction.LOVE)
                GiftReactionKind.LIKE -> result.add(GiftReaction.LIKE)
                GiftReactionKind.DISLIKE -> result.add(GiftReaction.DISLIKE)
                GiftReactionKind.OTHER -> Unit
            }
        }
    }
    return result
}

/** 校验单道菜谱是否满足多位友邻组合送礼筛选（同友邻正选任一命中、跨友邻 ANY/ALL、反选始终生效）。 */
fun matchesRecipeNeighborGiftFilter(
    entry: RecipeCatalogEntry,
    filter: MultiNeighborGiftFilter,
): Boolean {
    if (!filter.isActive) return true
    val active = filter.activeCriteria
    for (criterion in active) {
        if (criterion.excludeReactions.isNotEmpty()) {
            val reactions = recipeNeighborReactions(entry, criterion.neighborId)
            if (reactions.any { it in criterion.excludeReactions }) return false
        }
    }
    val includeCriteria = active.filter { it.includeReactions.isNotEmpty() }
    if (includeCriteria.isEmpty()) return true
    return when (filter.combinator) {
        MultiNeighborCombinator.ANY -> includeCriteria.any { criterion ->
            val reactions = recipeNeighborReactions(entry, criterion.neighborId)
            reactions.any { it in criterion.includeReactions }
        }
        MultiNeighborCombinator.ALL -> includeCriteria.all { criterion ->
            val reactions = recipeNeighborReactions(entry, criterion.neighborId)
            reactions.any { it in criterion.includeReactions }
        }
    }
}

/** 合并基础菜谱、补充详情、各槽位候选食材、材料价/收益与库存可做份数后的只读展示条目。 */
data class RecipeCatalogEntry(
    val recipe: CookingRecipe,
    val detail: CookingRecipeDetail?,
    val slotCandidates: List<List<CookingItemSpec>>,
    val zeroRareIngredients: Boolean,
    val originalIndex: Int,
    val valueMetrics: RecipeValueMetrics? = null,
    val craftableDishes: Int? = null,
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

    val unitCookingCost: Int
        get() = selectedItem?.cookingCostForStar(star) ?: 0
}

/** 互动售价试算器聚合结果（PR #1633：同时区分回收价基数与含商店买价的材料成本/净收益）。 */
data class RecipeSaleEstimate(
    val rawIngredientTotal: Int,
    val perfectSalePrice: Int,
    val profitDelta: Int,
    val pricedSlotCount: Int,
    val totalSlotCount: Int,
    val cookingCostTotal: Int = rawIngredientTotal,
    val netProfit: Int = perfectSalePrice - cookingCostTotal,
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

/** `cuisine_recipes.json` 中的原始菜品风味/类型标签（使用 Unicode 转义，避免 UI 源码残留原始中文字面量）。 */
const val RECIPE_TAG_STAPLE: String = "\u4E3B\u98DF"
private const val RECIPE_TAG_SOUP: String = "\u6C64\u7FB9"
private const val RECIPE_TAG_STIR_FRY: String = "\u7092\u83DC"
private const val RECIPE_TAG_STEW: String = "\u7096\u83DC"
private const val RECIPE_TAG_FRIED: String = "\u70B8\u7269"
private const val RECIPE_TAG_GRILL: String = "\u70E7\u70E4"
private const val RECIPE_TAG_DESSERT: String = "\u751C\u70B9"
private const val RECIPE_TAG_VEGGIE: String = "\u7D20\u83DC"
private const val RECIPE_TAG_MIXED: String = "\u8364\u7D20\u83DC"
private const val RECIPE_TAG_MEAT: String = "\u8364\u83DC"
private const val RECIPE_TAG_DRINK: String = "\u996E\u54C1"

/** 判断菜谱是否包含「主食」标签。 */
fun isStapleRecipe(recipe: CookingRecipe): Boolean = RECIPE_TAG_STAPLE in recipe.tags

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

/** 将离线菜谱目录与详情/价格目录聚合为工作台检索条目列表（同步计算 #1633 材料价、性价比与收益）。 */
fun buildRecipeEntries(
    recipes: List<CookingRecipe>,
    detailsCatalog: CookingDetailsCatalog,
    usableInventory: Map<String, Int> = emptyMap(),
    crabGuardEnabled: Boolean = true,
): List<RecipeCatalogEntry> {
    val hasInventory = usableInventory.isNotEmpty()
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
        val valueMetrics = CookingIngredientPolicy.computeRecipeValue(
            recipe = recipe,
            slotCandidates = candidates,
            crabGuardEnabled = crabGuardEnabled,
        )
        val craftable = if (hasInventory && recipe.ingredients.isNotEmpty()) {
            evaluateCraftableFromCandidates(recipe, candidates, usableInventory, crabGuardEnabled)
        } else {
            null
        }
        RecipeCatalogEntry(
            recipe = recipe,
            detail = detail,
            slotCandidates = candidates,
            zeroRareIngredients = isZeroRareRecipe(recipe),
            originalIndex = index,
            valueMetrics = valueMetrics,
            craftableDishes = craftable,
        )
    }
}

private fun evaluateCraftableFromCandidates(
    recipe: CookingRecipe,
    slotCandidates: List<List<CookingItemSpec>>,
    usableInventory: Map<String, Int>,
    crabGuardEnabled: Boolean,
): Int {
    val stock = usableInventory.mapValues { it.value.coerceAtLeast(0) }.toMutableMap()
    return consumeCraftableDishesFromStock(
        recipe = recipe,
        slotCandidates = slotCandidates,
        remainingStock = stock,
        crabGuardEnabled = crabGuardEnabled,
        maxDishes = MAX_COOKING_PLAN_PORTIONS,
    )
}

/**
 * 尝试按单道菜谱的槽位候选与可用库存扣减最多 [maxDishes] 份食材，返回实际可制作的份数并就地扣减 [remainingStock]。
 *
 * 与 `usableStockMap` 双键（ID + 中文名）契约配套：命中具体 [CookingItemSpec] 时取双键最大值并成对同步扣减，
 * 避免 `item.id` 耗尽后落入 `item.name` 再次扣减造成可做份数 2× 膨胀。
 */
internal fun consumeCraftableDishesFromStock(
    recipe: CookingRecipe,
    slotCandidates: List<List<CookingItemSpec>>,
    remainingStock: MutableMap<String, Int>,
    crabGuardEnabled: Boolean,
    maxDishes: Int = MAX_COOKING_PLAN_PORTIONS,
): Int {
    if (recipe.ingredients.isEmpty() || maxDishes <= 0) return 0
    var made = 0
    while (made < maxDishes) {
        val snapshot = remainingStock.toMutableMap()
        var ok = true
        for (idx in recipe.ingredients.indices) {
            val slot = recipe.ingredients[idx]
            val allowedCands = slotCandidates.getOrNull(idx).orEmpty().filter { item ->
                CookingIngredientPolicy.isCandidateAllowedForSlot(item, slot, recipe.appliance, crabGuardEnabled)
            }
            var bestItem: CookingItemSpec? = null
            var bestTokenKey: String? = null
            var bestQty = 0
            for (item in allowedCands) {
                val qty = maxOf(snapshot[item.id] ?: 0, snapshot[item.name] ?: 0)
                if (qty > bestQty) {
                    bestQty = qty
                    bestItem = item
                }
            }
            if (bestItem == null) {
                for (tok in slot.accepts) {
                    if (!CookingPlanner.isIngredientAllowedForAppliance(tok, recipe.appliance)) continue
                    if (crabGuardEnabled && slot.isCategory && CookingIngredientPolicy.isCrabToken(tok) &&
                        "crab" !in slot.accepts
                    ) {
                        continue
                    }
                    val qty = snapshot[tok] ?: 0
                    if (qty > bestQty) {
                        bestQty = qty
                        bestTokenKey = tok
                    }
                }
            }
            if (bestItem != null) {
                snapshot[bestItem.id]?.let { snapshot[bestItem.id] = (it - 1).coerceAtLeast(0) }
                if (bestItem.name.isNotBlank() && bestItem.name != bestItem.id) {
                    snapshot[bestItem.name]?.let { snapshot[bestItem.name] = (it - 1).coerceAtLeast(0) }
                }
            } else if (bestTokenKey != null) {
                snapshot[bestTokenKey] = ((snapshot[bestTokenKey] ?: 0) - 1).coerceAtLeast(0)
                if (slot.accepts.size == 1 &&
                    slot.label.isNotBlank() && slot.label != bestTokenKey
                ) {
                    snapshot[slot.label]?.let { snapshot[slot.label] = (it - 1).coerceAtLeast(0) }
                }
            } else {
                ok = false
                break
            }
        }
        if (!ok) break
        remainingStock.clear()
        remainingStock.putAll(snapshot)
        made++
    }
    return made
}

/**
 * 按关键词（多词空格组合，匹配中文名/英文名/繁体名/食材名/Buff/标签/解锁来源）、
 * 厨具、分类、品质、零稀有食材、仅看可做、主食与收集状态筛选菜谱，并按指定顺序稳定排序（含 #1633 性价比与卖出收益）。
 */
fun filterAndSortRecipes(
    entries: List<RecipeCatalogEntry>,
    filter: RecipeWorkbenchFilter,
    collectedIds: Set<String> = emptySet(),
): List<RecipeCatalogEntry> {
    val tokens = filter.query
        .trim()
        .lowercase(Locale.ROOT)
        .split(Regex("\\s+"))
        .filter { it.isNotEmpty() }

    val effectiveAppliances = filter.effectiveAppliances
    val effectiveCategories = filter.effectiveCategories
    val effectiveQualities = filter.effectiveQualities

    val filtered = entries.filter { entry ->
        val recipe = entry.recipe
        if (!effectiveAppliances.matches(recipe.appliance)) return@filter false
        if (!effectiveCategories.matches(recipe.category)) return@filter false
        if (!effectiveQualities.matches(recipe.quality)) return@filter false
        if (!filter.tagSelection.isEmpty && !filter.tagSelection.matchesAny(recipe.tags)) return@filter false
        if (filter.neighborGiftFilter.isActive && !matchesRecipeNeighborGiftFilter(entry, filter.neighborGiftFilter)) {
            return@filter false
        }
        if (filter.zeroRareOnly && !entry.zeroRareIngredients) return@filter false
        if (filter.craftableOnly && (entry.craftableDishes ?: 0) <= 0) return@filter false
        if (filter.stapleOnly && !isStapleRecipe(recipe)) return@filter false
        when (filter.collectionFilter) {
            RecipeCollectionFilter.ALL -> Unit
            RecipeCollectionFilter.COLLECTED -> if (recipe.id !in collectedIds) return@filter false
            RecipeCollectionFilter.UNCOLLECTED -> if (recipe.id in collectedIds) return@filter false
        }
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
        RecipeSortOrder.EFFICIENCY_DESC -> filtered.sortedWith(
            compareByDescending<RecipeCatalogEntry> { it.valueMetrics?.staminaPerCoin ?: Double.NEGATIVE_INFINITY }
                .thenByDescending { it.recipe.stamina }
                .thenBy { it.recipe.ingredients.size }
                .thenBy { it.originalIndex },
        )
        RecipeSortOrder.PROFIT_DESC -> filtered.sortedWith(
            compareByDescending<RecipeCatalogEntry> {
                it.valueMetrics?.cookingProfit?.toDouble() ?: Double.NEGATIVE_INFINITY
            }
                .thenByDescending { it.recipe.stamina }
                .thenBy { it.recipe.ingredients.size }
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

/** 按当前所选食材与星级实时聚合原始原料总价、商店买价材料成本、上游 `CookingSale` 完美售价与净收益。 */
fun computeSaleEstimate(selections: List<RecipeSlotSaleSelection>): RecipeSaleEstimate {
    if (selections.isEmpty()) {
        return RecipeSaleEstimate(
            rawIngredientTotal = 0,
            perfectSalePrice = 0,
            profitDelta = 0,
            pricedSlotCount = 0,
            totalSlotCount = 0,
            cookingCostTotal = 0,
            netProfit = 0,
        )
    }
    val pricedSlots = selections.filter { it.selectedItem != null }
    val prices = pricedSlots.map { it.unitPrice }
    val rawTotal = prices.sum()
    val cookingCostTotal = pricedSlots.sumOf { it.unitCookingCost }
    val perfect = CookingDetailsCatalog.computePerfectSalePrice(prices)
    return RecipeSaleEstimate(
        rawIngredientTotal = rawTotal,
        perfectSalePrice = perfect,
        profitDelta = (perfect - rawTotal).coerceAtLeast(0),
        pricedSlotCount = pricedSlots.size,
        totalSlotCount = selections.size,
        cookingCostTotal = cookingCostTotal,
        netProfit = perfect - cookingCostTotal,
    )
}

/** 奇迹盛宴详情页默认优先展示的低门槛推荐触发菜谱数量（对齐上游 #1678）。 */
const val MIRACLE_FEAST_TOP_COUNT = 6

private val MIRACLE_SOURCE_CATEGORY_RANK: Map<CookingCategory, Int> = mapOf(
    CookingCategory.SIMPLE to 0,
    CookingCategory.SIGNATURE to 1,
    CookingCategory.BANQUET to 2,
    CookingCategory.FREE to 3,
    CookingCategory.SECRET to 4,
)

private val miracleSourceComparator = Comparator<RecipeCatalogEntry> { a, b ->
    val zeroRareDiff = (if (isZeroRareRecipe(a.recipe)) 0 else 1) - (if (isZeroRareRecipe(b.recipe)) 0 else 1)
    if (zeroRareDiff != 0) return@Comparator zeroRareDiff
    val catDiff = (MIRACLE_SOURCE_CATEGORY_RANK[a.recipe.category] ?: 9) -
        (MIRACLE_SOURCE_CATEGORY_RANK[b.recipe.category] ?: 9)
    if (catDiff != 0) return@Comparator catDiff
    val countDiff = a.recipe.ingredients.size - b.recipe.ingredients.size
    if (countDiff != 0) return@Comparator countDiff
    val levelDiff = (a.detail?.level ?: 99) - (b.detail?.level ?: 99)
    if (levelDiff != 0) return@Comparator levelDiff
    val specificA = a.recipe.ingredients.count { !it.isCategory }
    val specificB = b.recipe.ingredients.count { !it.isCategory }
    if (specificA != specificB) return@Comparator specificA - specificB
    b.recipe.stamina - a.recipe.stamina
}

/**
 * PR #1678：返回可概率触发指定奇迹盛宴的常规菜谱列表（按无稀有食材、低解锁门槛与低槽位复杂度优先排序）。
 */
fun miracleFeastSourceRecipes(
    entry: RecipeCatalogEntry,
    allEntries: List<RecipeCatalogEntry>,
): List<RecipeCatalogEntry> {
    if (entry.recipe.category != CookingCategory.MIRACLE) return emptyList()
    val styleTag = entry.recipe.tags.firstOrNull()?.takeIf { it.isNotBlank() } ?: return emptyList()
    return allEntries
        .asSequence()
        .filter { candidate ->
            candidate.recipe.category != CookingCategory.MIRACLE &&
                candidate.recipe.category != CookingCategory.MYSTERIOUS &&
                styleTag in candidate.recipe.tags
        }
        .sortedWith(miracleSourceComparator)
        .toList()
}

/**
 * PR #1678：返回常规菜谱在烹饪 Lv.4+ 时对应可概率触发的奇迹盛宴条目。
 */
fun miracleFeastForRecipe(
    entry: RecipeCatalogEntry,
    allEntries: List<RecipeCatalogEntry>,
): RecipeCatalogEntry? {
    if (entry.recipe.category == CookingCategory.MIRACLE || entry.recipe.category == CookingCategory.MYSTERIOUS) {
        return null
    }
    if (entry.recipe.tags.isEmpty()) return null
    val feastByTag = LinkedHashMap<String, RecipeCatalogEntry>()
    for (candidate in allEntries) {
        if (candidate.recipe.category == CookingCategory.MIRACLE) {
            val styleTag = candidate.recipe.tags.firstOrNull()?.takeIf { it.isNotBlank() }
            if (styleTag != null && styleTag !in feastByTag) {
                feastByTag[styleTag] = candidate
            }
        }
    }
    for (tag in entry.recipe.tags) {
        feastByTag[tag]?.let { return it }
    }
    return null
}

/** 详情双向跳转栈压栈：跳回上一道菜时自动弹栈避免出现冗余返回环。 */
fun pushRecipeDetail(stack: List<String>, recipeId: String): List<String> {
    if (stack.lastOrNull() == recipeId) return stack
    if (stack.size >= 2 && stack[stack.size - 2] == recipeId) return stack.dropLast(1)
    return stack + recipeId
}

/** 详情双向跳转栈返回上一道菜。 */
fun popRecipeDetail(stack: List<String>): List<String> =
    if (stack.size <= 1) emptyList() else stack.dropLast(1)

/** 格式化带正负号的数值（如 `+12` / `-8` / `0`），用于收益指标展示。 */
fun formatSignedCoins(value: Int): String = when {
    value > 0 -> "+$value"
    else -> value.toString()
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
fun recipeTagLabelRes(rawTag: String): Int? = when (rawTag.trim()) {
    RECIPE_TAG_STAPLE -> R.string.recipe_col_tag_staple
    RECIPE_TAG_SOUP -> R.string.recipe_col_tag_soup
    RECIPE_TAG_STIR_FRY -> R.string.recipe_col_tag_stir_fry
    RECIPE_TAG_STEW -> R.string.recipe_col_tag_stew
    RECIPE_TAG_FRIED -> R.string.recipe_col_tag_fried
    RECIPE_TAG_GRILL -> R.string.recipe_col_tag_grill
    RECIPE_TAG_DESSERT -> R.string.recipe_col_tag_dessert
    RECIPE_TAG_VEGGIE -> R.string.recipe_col_tag_veggie
    RECIPE_TAG_MIXED -> R.string.recipe_col_tag_mixed
    RECIPE_TAG_MEAT -> R.string.recipe_col_tag_meat
    RECIPE_TAG_DRINK -> R.string.recipe_col_tag_drink
    else -> null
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
