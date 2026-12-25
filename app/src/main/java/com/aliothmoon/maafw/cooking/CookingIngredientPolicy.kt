package com.aliothmoon.maafw.cooking

import java.util.Locale
import kotlin.math.max

/** 单个星级的库存可用量评估结果（PR #1494）。 */
data class StarLevelStock(
    val starLevel: Int,
    val have: Int,
    val keep: Int,
    val allowed: Boolean,
    val usable: Int,
    val unread: Boolean,
)

/** 单种食材的分星级库存评估汇总（PR #1492/#1494）。 */
data class StarredStockBudget(
    val materialId: String,
    val levels: List<StarLevelStock>,
    val totalUsable: Int,
    val hasUnreadAllowedStar: Boolean,
)

/** 单格槽位的最便宜食材成本明细（PR #1633）。 */
data class SlotCheapestCost(
    val slotIndex: Int,
    val slotLabel: String,
    val minCost: Int,
    val maxResaleAtMinCost: Int,
    val cheapestItems: List<CookingItemSpec>,
)

/** 菜谱的材料成本、性价比与卖出收益汇总（PR #1633）。 */
data class RecipeValueMetrics(
    val cheapestCost: Int,
    val perfectSalePrice: Int,
    val cookingProfit: Int,
    val staminaPerCoin: Double?,
    val slotCosts: List<SlotCheapestCost>,
)

/**
 * 料理工作台与自动做菜策略引擎（纯 JVM 离线逻辑）：
 * - PR #1446：食材分组（预设标签组 + 自定义组展开与去重）
 * - PR #1494：所有鱼类逐星保留策略（`all_fish` 与单项合并、∞ 全部保留与同类槽位跟随）
 * - PR #1601：螃蟹防误烧护栏（泛用槽位与榨汁机拦截）
 * - PR #1633：菜谱材料价、性价比（力气/碎钱）与卖出收益计算
 */
object CookingIngredientPolicy {

    /** PR #1446：预设食材组标签顺序（与上游 `ingredientGroups.ts` 对齐）。 */
    val PRESET_GROUP_TAGS: List<String> = listOf(
        "any_fish",
        "freshwater_fish",
        "sea_fish",
        "any_seafood",
        "crab",
        "shrimp",
        "shellfish",
        "any_veg",
        "any_fruit",
        "any_grain",
        "flower",
    )

    fun isGroupRef(token: String): Boolean = token.trim().startsWith(INGREDIENT_GROUP_PREFIX)

    fun groupRef(groupId: String): String = "$INGREDIENT_GROUP_PREFIX${groupId.trim()}"

    fun groupIdFromRef(ref: String): String? {
        val trimmed = ref.trim()
        if (!trimmed.startsWith(INGREDIENT_GROUP_PREFIX)) return null
        return trimmed.removePrefix(INGREDIENT_GROUP_PREFIX).trim().takeIf { it.isNotEmpty() }
    }

    fun sanitizeGroupName(raw: String): String? {
        val cleaned = raw.replace("\r", "").replace("\n", "").trim()
        if (cleaned.isEmpty()) return null
        return cleaned.take(MAX_INGREDIENT_GROUP_NAME_LENGTH)
    }

    /** 校验并裁剪自定义食材组列表（最多 50 组，组 ID 去重，单成员星级夹紧至 1..3）。 */
    fun sanitizeCustomGroups(groups: List<IngredientGroup>): List<IngredientGroup> {
        val seenIds = LinkedHashSet<String>()
        val result = ArrayList<IngredientGroup>(groups.size.coerceAtMost(MAX_INGREDIENT_GROUPS))
        for (group in groups) {
            if (result.size >= MAX_INGREDIENT_GROUPS) break
            val id = group.id.trim()
            val name = sanitizeGroupName(group.name) ?: continue
            if (id.isEmpty() || !seenIds.add(id)) continue
            val seenItems = LinkedHashMap<String, Int?>()
            for (item in group.items) {
                val itemId = item.id.trim()
                if (itemId.isEmpty()) continue
                val star = item.maxStars?.takeIf { it in 1..3 }
                val prev = seenItems[itemId]
                seenItems[itemId] = when {
                    itemId !in seenItems -> star
                    prev == null -> star
                    star == null -> prev
                    else -> minOf(prev, star)
                }
            }
            result.add(
                IngredientGroup(
                    id = id,
                    name = name,
                    items = seenItems.map { (itemId, star) -> IngredientGroupItem(itemId, star) },
                ),
            )
        }
        return result
    }

    /**
     * PR #1446：按槽位声明顺序展开单品与 `group:<id>` 食材组，去重并保留紧束 `maxStars`。
     */
    fun expandSlotReferences(
        slotRefs: List<String>,
        customGroups: List<IngredientGroup>,
        presetTagMembers: Map<String, List<String>> = emptyMap(),
    ): List<IngredientGroupItem> {
        val groupById = customGroups.associateBy { it.id }
        val order = ArrayList<String>()
        val starsById = LinkedHashMap<String, Int?>()

        fun addItem(rawId: String, maxStars: Int?) {
            val id = rawId.trim()
            if (id.isEmpty()) return
            val safeStar = maxStars?.takeIf { it in 1..3 }
            if (id !in starsById) {
                order.add(id)
                starsById[id] = safeStar
            } else if (safeStar != null) {
                val prev = starsById[id]
                starsById[id] = if (prev == null) safeStar else minOf(prev, safeStar)
            }
        }

        for (raw in slotRefs) {
            val token = raw.trim()
            if (token.isEmpty()) continue
            val gid = groupIdFromRef(token)
            if (gid != null) {
                val custom = groupById[gid]
                if (custom != null) {
                    custom.items.forEach { addItem(it.id, it.maxStars) }
                } else {
                    presetTagMembers[gid].orEmpty().forEach { addItem(it, null) }
                }
            } else {
                addItem(token, null)
            }
        }
        return order.map { id -> IngredientGroupItem(id = id, maxStars = starsById[id]) }
    }

    /** PR #1494：查找当前槽位之前候选集合完全相同的最近槽位索引（用于同类槽位持续跟随）。 */
    fun previousMatchingSlot(slotCandidates: List<List<String>>, slotIndex: Int): Int {
        val current = slotCandidates.getOrNull(slotIndex)?.toSet().orEmpty()
        if (current.isEmpty()) return -1
        for (i in (slotIndex - 1) downTo 0) {
            val earlier = slotCandidates[i].toSet()
            if (earlier.size == current.size && earlier == current) {
                return i
            }
        }
        return -1
    }

    /**
     * PR #1494：合并单种鱼类与 `all_fish` 的逐星保留规则。
     * 任一侧为 [COOKING_KEEP_ALL] (-1) 即全保留该星级，否则取两侧保留数较大值。
     */
    fun mergeFishReserve(
        own: IngredientReserveRule?,
        allFish: IngredientReserveRule?,
        isFish: Boolean,
    ): IngredientReserveRule {
        val base = own ?: IngredientReserveRule()
        if (!isFish || allFish == null || allFish.isEmpty) return base
        val mergedKeep = LinkedHashMap<Int, Int>()
        val keys = (base.keep.keys + allFish.keep.keys).sorted()
        for (lvl in keys) {
            val ownV = base.keep[lvl] ?: 0
            val sharedV = allFish.keep[lvl] ?: 0
            val combined = when {
                ownV == COOKING_KEEP_ALL || sharedV == COOKING_KEEP_ALL -> COOKING_KEEP_ALL
                else -> max(ownV.coerceAtLeast(0), sharedV.coerceAtLeast(0))
            }
            if (combined != 0) {
                mergedKeep[lvl] = combined
            }
        }
        val mergedStars = base.stars ?: allFish.stars
        val mergedLegacy = if (mergedKeep.isEmpty() && mergedStars == null) {
            max(base.legacyTotal.coerceAtLeast(0), allFish.legacyTotal.coerceAtLeast(0))
        } else {
            0
        }
        return IngredientReserveRule(
            keep = mergedKeep,
            stars = mergedStars,
            legacyTotal = mergedLegacy,
        )
    }

    /**
     * PR #1492 / #1494：按分星级库存、未读星级与逐星保留策略（含 `all_fish`）核算可用库存。
     */
    fun evaluateStarredUsableStock(
        materialId: String,
        rawCounts: List<Int>,
        unreadLevels: Set<Int>,
        isFish: Boolean,
        reserves: Map<String, IngredientReserveRule>,
        maxStars: Int = 3,
    ): StarredStockBudget {
        val effectiveReserve = mergeFishReserve(
            own = reserves[materialId],
            allFish = reserves[ALL_FISH_RESERVE_KEY],
            isFish = isFish,
        )
        val starred = rawCounts.size >= 3
        val levels = ArrayList<StarLevelStock>(if (starred) 3 else 1)
        var totalUsable = 0
        var hasUnreadAllowed = false

        if (starred) {
            for (star in 1..3) {
                val have = rawCounts.getOrElse(star - 1) { 0 }.coerceAtLeast(0)
                val keep = effectiveReserve.keepAt(star)
                val allowed = effectiveReserve.allowsStar(star, maxStars)
                val unread = star in unreadLevels
                if (allowed && unread) hasUnreadAllowed = true
                val usable = if (!allowed || unread || keep == COOKING_KEEP_ALL) {
                    0
                } else {
                    (have - keep).coerceAtLeast(0)
                }
                totalUsable += usable
                levels.add(StarLevelStock(star, have, keep, allowed, usable, unread))
            }
        } else {
            val have = rawCounts.firstOrNull()?.coerceAtLeast(0) ?: 0
            val keep = if (effectiveReserve.isByStar) {
                effectiveReserve.keepAt(NO_STAR_LEVEL)
            } else {
                effectiveReserve.legacyTotal.coerceAtLeast(0)
            }
            val allowed = effectiveReserve.allowsStar(NO_STAR_LEVEL, maxStars)
            val unread = NO_STAR_LEVEL in unreadLevels
            if (allowed && unread) hasUnreadAllowed = true
            val usable = if (!allowed || unread || keep == COOKING_KEEP_ALL) {
                0
            } else {
                (have - keep).coerceAtLeast(0)
            }
            totalUsable = usable
            levels.add(StarLevelStock(NO_STAR_LEVEL, have, keep, allowed, usable, unread))
        }
        return StarredStockBudget(
            materialId = materialId,
            levels = levels,
            totalUsable = totalUsable,
            hasUnreadAllowedStar = hasUnreadAllowed,
        )
    }

    /** PR #1601：按标签、英文名或物品 ID 判断是否为螃蟹/寄居蟹。 */
    fun isCrabToken(tokenOrId: String): Boolean {
        val trimmed = tokenOrId.trim()
        if (trimmed.isEmpty()) return false
        if (trimmed in CookingDetailsCatalog.CRAB_ITEM_IDS) return true
        val lower = trimmed.lowercase(Locale.ROOT)
        return lower == "crab" || lower == "hermit_crab" || "crab" in lower
    }

    /**
     * PR #1601 / #1317：螃蟹防误烧护栏与榨汁机准入校验。
     * - 榨汁机永禁鱼类与蟹类；
     * - 开启 [crabGuardEnabled] 时，泛用大类槽位（未显式指定 `crab`）自动拦截蟹类防误烧；
     * - 明确要求蟹类的槽位或关闭护栏时放行（非榨汁机）。
     */
    fun isCandidateAllowedForSlot(
        item: CookingItemSpec,
        slot: IngredientSlot,
        appliance: CookingAppliance,
        crabGuardEnabled: Boolean = true,
    ): Boolean {
        if (appliance == CookingAppliance.JUICER) {
            if (item.isFish || item.isCrab) return false
        }
        if (item.isCrab && crabGuardEnabled) {
            val explicitlyAcceptsCrab = !slot.isCategory ||
                slot.accepts.any { token ->
                    val norm = token.trim().lowercase(Locale.ROOT)
                    norm == "crab" || norm == item.id || norm == item.enName.lowercase(Locale.ROOT)
                }
            if (!explicitlyAcceptsCrab) return false
        }
        return true
    }

    /**
     * PR #1633：计算单道菜谱的最低材料价、完美熟练度卖价、卖出收益与性价比（力气/碎钱）。
     * - 无固定槽位的菜（奇迹盛宴、神秘料理）返回 null；
     * - 排除减产「瘦小」作物；肉/蛋/奶按买价 10 碎钱算材料价、按回收价 2 碎钱算卖价；
     * - 同样最便宜的候选食材若回收价不同，卖价取最高回收价以对齐上游 `recipeValue.ts`。
     */
    fun computeRecipeValue(
        recipe: CookingRecipe,
        slotCandidates: List<List<CookingItemSpec>>,
        crabGuardEnabled: Boolean = true,
    ): RecipeValueMetrics? {
        if (recipe.ingredients.isEmpty()) return null
        val slotCosts = ArrayList<SlotCheapestCost>(recipe.ingredients.size)
        var totalCost = 0
        val resalePerSlot = ArrayList<Int>(recipe.ingredients.size)

        for (idx in recipe.ingredients.indices) {
            val slot = recipe.ingredients[idx]
            val rawCandidates = slotCandidates.getOrNull(idx).orEmpty()
            val eligible = rawCandidates.filter { item ->
                !item.isStuntedCrop &&
                    item.cookingCostForStar(1) > 0 &&
                    isCandidateAllowedForSlot(item, slot, recipe.appliance, crabGuardEnabled)
            }
            if (eligible.isEmpty()) return null
            val minCost = eligible.minOf { it.cookingCostForStar(1) }
            val cheapest = eligible.filter { it.cookingCostForStar(1) == minCost }
            val maxResale = cheapest.maxOf { it.priceForStar(1) }
            totalCost += minCost
            resalePerSlot.add(maxResale)
            slotCosts.add(
                SlotCheapestCost(
                    slotIndex = idx,
                    slotLabel = slot.label,
                    minCost = minCost,
                    maxResaleAtMinCost = maxResale,
                    cheapestItems = cheapest,
                ),
            )
        }
        if (totalCost <= 0) return null
        val perfectSale = CookingDetailsCatalog.computePerfectSalePrice(resalePerSlot)
        val profit = perfectSale - totalCost
        val efficiency = if (recipe.stamina > 0) recipe.stamina.toDouble() / totalCost.toDouble() else null
        return RecipeValueMetrics(
            cheapestCost = totalCost,
            perfectSalePrice = perfectSale,
            cookingProfit = profit,
            staminaPerCoin = efficiency,
            slotCosts = slotCosts,
        )
    }
}
