package com.aliothmoon.maafw.ui.flower

import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerInventory
import com.aliothmoon.maafw.flower.FlowerRecipe
import java.util.Locale

/** 花朵图鉴进度筛选（Wave 4C / #1640）。 */
enum class FlowerProgressFilter {
    ALL,
    COLLECTED,
    UNCOLLECTED,
    IN_STOCK,
}

/** 图鉴页多维筛选条件（搜索 + 收集/库存进度 + 友邻喜好 + 格连商店花）。 */
data class FlowerHandbookFilter(
    val query: String = "",
    val progress: FlowerProgressFilter = FlowerProgressFilter.ALL,
    val neighborId: String? = null,
    val shopOnly: Boolean = false,
) {
    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            progress != FlowerProgressFilter.ALL ||
            neighborId != null ||
            shopOnly
}

/** 配方列表多维筛选与高亮条件（Wave 4C）。 */
data class FlowerRecipeFilter(
    val query: String = "",
    val generation: Int? = null,
    val craftableOnly: Boolean = false,
    val uncollectedTargetOnly: Boolean = false,
    val highlightColor: FlowerColorId? = null,
) {
    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            generation != null ||
            craftableOnly ||
            uncollectedTargetOnly ||
            highlightColor != null
}

/** 配方相对当前高亮花色的关联层级。 */
enum class FlowerRecipeHighlightKind {
    NONE,
    ANCESTOR_PATH,
    DIRECT_MATCH,
}

/** 经筛选并附带高亮/可配对/代数元数据的展示配方项。 */
data class FilteredFlowerRecipeItem(
    val recipe: FlowerRecipe,
    val generation: Int,
    val craftable: Boolean,
    val targetCollected: Boolean,
    val highlightKind: FlowerRecipeHighlightKind,
)

/** 杂交路线图中的单个步骤节点（亲本 A × 亲本 B → 子代）。 */
data class FlowerRoadmapStep(
    val generation: Int,
    val recipe: FlowerRecipe,
    val parentAStock: Int,
    val parentBStock: Int,
    val parentAIsShop: Boolean,
    val parentBIsShop: Boolean,
    val resultStock: Int,
    val resultCollected: Boolean,
    val readyToBreed: Boolean,
    val isFinalTarget: Boolean,
)

/** 单个目标花色的多代杂交路线图（从基础花色到目标花色按代数有序展开）。 */
data class FlowerBreedingRoadmap(
    val family: FlowerFamilyId,
    val targetColor: FlowerColorId,
    val baseColors: List<FlowerColorId>,
    val steps: List<FlowerRoadmapStep>,
    val ancestorColors: Set<FlowerColorId>,
    val relatedRecipeIds: Set<String>,
) {
    val totalGenerations: Int
        get() = steps.maxOfOrNull { it.generation } ?: 0

    val readyStepCount: Int
        get() = steps.count { it.readyToBreed }
}

/** 花朵工作台筛选与目标导航状态容器（纯函数式转换，覆盖 #1640 跳转清筛选语义）。 */
data class FlowerWorkbenchFilterState(
    val selectedFamily: FlowerFamilyId = FlowerFamilyId.DAISY,
    val roadmapTargetColor: FlowerColorId? = defaultRoadmapTargetColor(FlowerFamilyId.DAISY),
    val handbookFilter: FlowerHandbookFilter = FlowerHandbookFilter(),
    val recipeFilter: FlowerRecipeFilter = FlowerRecipeFilter(),
) {
    /** 普通手动切花系：更新花系与默认路线图目标色，保留当前筛选词与筛选开关。 */
    fun selectFamily(family: FlowerFamilyId): FlowerWorkbenchFilterState = copy(
        selectedFamily = family,
        roadmapTargetColor = defaultRoadmapTargetColor(family),
        recipeFilter = recipeFilter.copy(highlightColor = null),
    )

    /**
     * PR #1640：从排阵跳转到图鉴/库存填写时清除全部图鉴筛选（关键词、收集进度、友邻喜好、商店筛选），
     * 若未显式指定目标花色则沿用该花系默认最稀有反查花色。
     */
    fun resetForInventoryJump(
        family: FlowerFamilyId,
        targetColor: FlowerColorId? = null,
    ): FlowerWorkbenchFilterState = copy(
        selectedFamily = family,
        roadmapTargetColor = targetColor ?: defaultRoadmapTargetColor(family),
        handbookFilter = FlowerHandbookFilter(),
    )
}

/** 返回指定花系默认用于杂交路线图反查的最稀有目标花色（代数最高、列表中最后一项）。 */
fun defaultRoadmapTargetColor(family: FlowerFamilyId): FlowerColorId? {
    val tiers = FlowerCatalog.getFamilyColorTiers(family)
    val maxGen = tiers.maxOfOrNull { it.second } ?: return null
    return tiers.lastOrNull { it.second == maxGen }?.first
}

/**
 * 构建指定 `(family, targetColor)` 的多代杂交路线图：
 * 按代数升序列出从基础花色到目标花色的全部前置杂交步骤，关联库存、格连商店无限供应与图鉴收集状态。
 */
fun buildBreedingRoadmap(
    family: FlowerFamilyId,
    targetColor: FlowerColorId,
    inventory: FlowerInventory,
    collected: Set<String>,
    shopFlowerKeys: Set<String> = emptySet(),
): FlowerBreedingRoadmap {
    val effectiveStock = FlowerBoardAndJournal.withShopFlowers(inventory, shopFlowerKeys)
    val tiers = FlowerCatalog.getFamilyColorTiers(family).toMap()
    val tree = FlowerCatalog.buildBreedingTree(family, targetColor)

    val stepByRecipeId = LinkedHashMap<String, FlowerRoadmapStep>()
    val baseColors = LinkedHashSet<FlowerColorId>()
    val ancestorColors = LinkedHashSet<FlowerColorId>()

    fun visit(node: com.aliothmoon.maafw.flower.BreedingTreeNode) {
        ancestorColors.add(node.color)
        if (node.isBase || node.recipes.isEmpty()) {
            baseColors.add(node.color)
            return
        }
        for (edge in node.recipes) {
            visit(edge.parentA)
            visit(edge.parentB)
            val r = edge.recipe
            if (r.id in stepByRecipeId) continue
            val keyA = FlowerCatalog.flowerKey(r.family, r.parentA)
            val keyB = FlowerCatalog.flowerKey(r.family, r.parentB)
            val keyRes = FlowerCatalog.flowerKey(r.family, r.result)
            val aIsShop = keyA in shopFlowerKeys
            val bIsShop = keyB in shopFlowerKeys
            val aStock = inventory[keyA] ?: 0
            val bStock = inventory[keyB] ?: 0
            val ready = FlowerBoardAndJournal.parentNeeds(r, effectiveStock).all { it.missing == 0 }
            val gen = tiers[r.result] ?: 1
            stepByRecipeId[r.id] = FlowerRoadmapStep(
                generation = gen,
                recipe = r,
                parentAStock = aStock,
                parentBStock = bStock,
                parentAIsShop = aIsShop,
                parentBIsShop = bIsShop,
                resultStock = inventory[keyRes] ?: 0,
                resultCollected = keyRes in collected,
                readyToBreed = ready,
                isFinalTarget = r.result == targetColor,
            )
        }
    }

    visit(tree)
    val orderedSteps = stepByRecipeId.values.sortedWith(
        compareBy<FlowerRoadmapStep> { it.generation }
            .thenBy { it.isFinalTarget }
            .thenBy { it.recipe.id },
    )
    return FlowerBreedingRoadmap(
        family = family,
        targetColor = targetColor,
        baseColors = baseColors.toList(),
        steps = orderedSteps,
        ancestorColors = ancestorColors,
        relatedRecipeIds = stepByRecipeId.keys,
    )
}

/** 按关键词、收集/库存进度、友邻喜好与商店花条件筛选指定花系的图鉴花色列表。 */
fun filterHandbookVariants(
    family: FlowerFamilyId,
    inventory: FlowerInventory,
    collected: Set<String>,
    details: Map<String, FlowerDetailEntry>,
    filter: FlowerHandbookFilter,
): List<Pair<FlowerColorId, Int>> {
    val tiers = FlowerCatalog.getFamilyColorTiers(family)
    val q = filter.query.trim().lowercase(Locale.ROOT)
    val neighbor = filter.neighborId?.trim()?.lowercase(Locale.ROOT)?.takeIf { it.isNotEmpty() }
    val shopKeys = FlowerCatalog.shopFlowerKeys(details)

    return tiers.filter { (color, _) ->
        val key = FlowerCatalog.flowerKey(family, color)
        val isCollected = key in collected
        val qty = inventory[key] ?: 0
        when (filter.progress) {
            FlowerProgressFilter.ALL -> Unit
            FlowerProgressFilter.COLLECTED -> if (!isCollected) return@filter false
            FlowerProgressFilter.UNCOLLECTED -> if (isCollected) return@filter false
            FlowerProgressFilter.IN_STOCK -> if (qty <= 0) return@filter false
        }
        if (filter.shopOnly && key !in shopKeys) return@filter false
        val detail = FlowerCatalog.lookupDetail(details, family, color)
        if (neighbor != null) {
            val matchesNeighbor = detail != null && (
                detail.giftLoveNeighborIds.any { it.equals(neighbor, ignoreCase = true) } ||
                    detail.giftLikeNeighborIds.any { it.equals(neighbor, ignoreCase = true) }
                )
            if (!matchesNeighbor) return@filter false
        }
        if (q.isNotEmpty()) {
            val zhColor = FlowerCatalog.getFlowerZhColorName(family, color)
            val fullName = FlowerCatalog.getFlowerIconName(family, color)
            val fields = listOfNotNull(
                zhColor,
                fullName,
                family.zhName,
                color.id,
                detail?.name,
                detail?.description,
            )
            if (fields.none { it.lowercase(Locale.ROOT).contains(q) }) return@filter false
        }
        true
    }
}

/** 按关键词、代数、可配对状态、未收集目标筛选配方，并依据 [FlowerRecipeFilter.highlightColor] 计算路线图高亮层级。 */
fun filterAndHighlightRecipes(
    family: FlowerFamilyId,
    recipes: List<FlowerRecipe>,
    inventory: FlowerInventory,
    collected: Set<String>,
    shopFlowerKeys: Set<String>,
    filter: FlowerRecipeFilter,
): List<FilteredFlowerRecipeItem> {
    val tiers = FlowerCatalog.getFamilyColorTiers(family).toMap()
    val effectiveStock = FlowerBoardAndJournal.withShopFlowers(inventory, shopFlowerKeys)
    val q = filter.query.trim().lowercase(Locale.ROOT)
    val highlight = filter.highlightColor
    val roadmapRecipeIds = if (highlight != null) {
        buildBreedingRoadmap(family, highlight, inventory, collected, shopFlowerKeys).relatedRecipeIds
    } else {
        emptySet()
    }

    return recipes.mapNotNull { recipe ->
        val gen = tiers[recipe.result] ?: 1
        val craftable = FlowerBoardAndJournal.parentNeeds(recipe, effectiveStock).all { it.missing == 0 }
        val targetCollected = FlowerCatalog.flowerKey(recipe.family, recipe.result) in collected

        if (filter.generation != null && gen != filter.generation) return@mapNotNull null
        if (filter.craftableOnly && !craftable) return@mapNotNull null
        if (filter.uncollectedTargetOnly && targetCollected) return@mapNotNull null
        if (q.isNotEmpty()) {
            val pA = FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.parentA)
            val pB = FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.parentB)
            val res = FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.result)
            val hay = listOf(pA, pB, res, recipe.parentA.id, recipe.parentB.id, recipe.result.id)
            if (hay.none { it.lowercase(Locale.ROOT).contains(q) }) return@mapNotNull null
        }

        val highlightKind = when {
            highlight == null -> FlowerRecipeHighlightKind.NONE
            recipe.result == highlight || recipe.parentA == highlight || recipe.parentB == highlight ->
                FlowerRecipeHighlightKind.DIRECT_MATCH
            recipe.id in roadmapRecipeIds -> FlowerRecipeHighlightKind.ANCESTOR_PATH
            else -> FlowerRecipeHighlightKind.NONE
        }
        FilteredFlowerRecipeItem(
            recipe = recipe,
            generation = gen,
            craftable = craftable,
            targetCollected = targetCollected,
            highlightKind = highlightKind,
        )
    }
}
