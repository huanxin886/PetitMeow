package com.aliothmoon.maafw.neighbor

/** 优化目标：省钱优先（[COST]）或少跑商店优先（[VISITS]）。 */
enum class PlanObjective {
    COST,
    VISITS,
}

/** 礼物来源及其便捷度权重（背包 > 烹饪/制作 > 商店购买）。 */
enum class GiftSource(val handyWeight: Double) {
    BAG(2.0),
    COOK(1.0),
    CRAFT(1.0),
    SHOP(0.0),
}

/** 友邻对单件物品的综合态度（点名最喜爱优先于反感分类标签；一般喜欢与反感同时命中时为 [MIXED]，游戏中按反感退回）。 */
enum class GiftOpinion {
    LOVE,
    LIKE,
    DISLIKE,
    MIXED,
    UNKNOWN,
}

/** 双标签重叠时的实测归因记录（PR #1884/#1904）。 */
data class ObservedCreditRecord(
    val neighborId: String,
    val itemName: String,
    val credited: String,
    val other: String,
)

/** 针对单名友邻与单件物品的实测归因结果（与调用方当前查看的标签无关）。 */
data class ObservedCredit(
    val credited: String,
    val other: String,
)

/** 仅当 `possibleTags` 同时仍包含实测的 `credited` 与 `other` 两条标签时生效的重叠命中对。 */
data class ObservedOverlap(
    val credited: GiftLike,
    val other: GiftLike,
)

/** 友邻的一条喜爱/最喜爱偏好（点名物品或标签）。 */
data class GiftLike(
    val reaction: GiftReaction,
    val key: String,
    val name: String,
    val found: Boolean = false,
    val unsure: Boolean = false,
    val items: Set<String> = emptySet(),
    val inferred: Set<String> = emptySet(),
) {
    init {
        require(reaction == GiftReaction.LOVE || reaction == GiftReaction.LIKE) {
            "GiftLike reaction must be LOVE or LIKE, got $reaction"
        }
    }
}

/** 友邻的一条不喜欢偏好。 */
data class GiftDislike(
    val key: String,
    val name: String,
    val found: Boolean = false,
    val items: Set<String> = emptySet(),
)

/** 参与礼物规划的单名友邻视图。 */
data class GiftReceiver(
    val id: String,
    val likes: List<GiftLike> = emptyList(),
    val dislikes: List<GiftDislike> = emptyList(),
    val skipped: Set<String> = emptySet(),
)

/** 当前库存可制作的料理或家具候选。 */
data class MadeGift(
    val source: GiftSource,
    val materials: Map<String, Int>,
    val value: Double?,
    val untried: Boolean = false,
) {
    init {
        require(source == GiftSource.COOK || source == GiftSource.CRAFT) {
            "MadeGift source must be COOK or CRAFT, got $source"
        }
    }
}

/** 背包内现成的可赠物品。 */
data class HeldGift(
    val id: String,
    val count: Int?,
    val read: Int? = null,
    val value: Double?,
    val keepLast: Boolean = false,
    val outfit: Boolean = false,
)

/** 规划当日礼物时的全部供给快照（背包成品、可做料理/家具、共享材料库存、商店货源与剩余购买额度）。 */
data class GiftSupply(
    val ids: Map<String, String> = emptyMap(),
    val bag: Map<String, HeldGift> = emptyMap(),
    val made: Map<String, MadeGift> = emptyMap(),
    val materials: Map<String, Int> = emptyMap(),
    val shop: Map<String, Double> = emptyMap(),
    val purchases: Int = 5,
)

/** 赠礼预期命中的目标喜好及不确定性标记。 */
data class HopedMatch(
    val match: GiftLike,
    val fresh: Boolean,
    val doubtful: Boolean,
    val lowerPriority: Boolean,
)

/** 单名友邻的推荐送礼方案。 */
data class GiftChoice(
    val id: String?,
    val name: String,
    val source: GiftSource,
    val cost: Double?,
    val match: GiftLike,
    val fresh: Boolean,
    val doubtful: Boolean,
    val untried: Boolean,
)

/** 全体友邻当日送礼规划结果。 */
data class GiftPlan(
    val gifts: Map<String, GiftChoice>,
    val cost: Double,
    val visits: Int,
)

/** 用于试探未解锁「不喜欢」的背包候选（被退回且不消耗当日送礼次数）。 */
data class DislikeTest(
    val key: String,
    val name: String,
    val item: String,
)

/** 偏好清单排序输入项。 */
data class PreferenceItemCandidate(
    val name: String,
    val hint: GiftUnlockHint?,
    val stocked: Boolean,
    val price: Double?,
    val isSuggested: Boolean = false,
)

/** 偏好清单排序输出项。 */
data class OrderedPreferenceItem(
    val name: String,
    val hint: GiftUnlockHint?,
    val unlockRank: Int,
    val stocked: Boolean,
    val price: Double?,
    val isSuggested: Boolean,
)

/** 需要预先收集普通款以解锁友邻衣橱版本的服饰准备项（PR #1682/#1904）。 */
data class OutfitToPrepare(
    val gift: String,
    val item: LivingItem,
    val owned: Boolean,
)

/**
 * 友邻礼物推荐与双标签实测归因引擎（上游 PR #1682 + #1873 + #1884 + #1904）。
 *
 * 优先级层级（低阶总和无法越过高阶）：
 * 发现新喜好（[FRESH]）> 有礼物可送（[GIVEN]）> 不确定性/未收集扣分（[DOUBT]）
 * > 主目标（[VISIT_VISITS] 或 [COIN]）> 次目标 > 最喜爱（[LOVED]）> 现成便捷度（[HANDY]）。
 *
 * 求解策略：
 * - 单批最多 [MAX_BATCH_NEIGHBORS]（12）位友邻使用位掩码动态规划求精确全局最优（无重复分配）；
 * - 背包成品与可制作物优先；商店货源按同品合并成单次串门并受当日 `purchases` 上限约束；
 * - 若多份制作/原料直赠共享材料超额，按迭代冲突消解逐一削减冲突方对紧缺材料的用量，保留总分最高方案。
 */
object NeighborGiftPlanEngine {

    const val FRESH: Double = 1e13
    const val GIVEN: Double = 1e12
    const val DOUBT: Double = 6e10
    const val VISIT_COST: Double = 1e2
    const val VISIT_VISITS: Double = 1e10
    const val COIN: Double = 1e3
    const val LOVED: Double = 4.0
    const val UNKNOWN_COST: Double = 1e5
    const val MAX_BATCH_NEIGHBORS: Int = 12

    val HANDY: Map<GiftSource, Double> = mapOf(
        GiftSource.BAG to 2.0,
        GiftSource.COOK to 1.0,
        GiftSource.CRAFT to 1.0,
        GiftSource.SHOP to 0.0,
    )

    /**
     * 8 条游戏内双标签赠送实测记录（PR #1884 + #1904）。
     * 每条仅描述该友邻收到该具体物品当次的结算去向，不跨友邻、不跨物品外推标签优先级。
     */
    val OBSERVED_CREDITS: List<ObservedCreditRecord> = listOf(
        ObservedCreditRecord("tika", "拾穗丰收谷仓", credited = "木制", other = "农牧装饰"),
        ObservedCreditRecord("tika", "白色编织挂毯", credited = "木制", other = "毛线"),
        ObservedCreditRecord("manna", "黑色暖绒拖鞋", credited = "黑色", other = "拖鞋"),
        ObservedCreditRecord("heyu", "蓝色拼花瓷浴缸", credited = "白色", other = "浴缸"),
        ObservedCreditRecord("heyu", "沐芒浴缸", credited = "白色", other = "浴缸"),
        ObservedCreditRecord("heyu", "不知寒梅浴桶", credited = "浴缸", other = "白色"),
        ObservedCreditRecord("medowlyn", "冬日雪宴裙", credited = "连衣裙", other = "蓝色"),
        ObservedCreditRecord("harpeno", "映央小圆桌", credited = "木制", other = "彩色"),
    )

    private val observedCreditsByKey: Map<Pair<String, String>, ObservedCredit> =
        OBSERVED_CREDITS.associate { record ->
            (record.neighborId to record.itemName) to ObservedCredit(
                credited = record.credited,
                other = record.other,
            )
        }

    /** 按 `(neighborId, itemName)` 检索实测归因（与调用方查看的标签无关，PR #1904）。 */
    fun observedGiftCredit(neighborId: String, itemName: String): ObservedCredit? =
        observedCreditsByKey[neighborId to itemName]

    /**
     * 仅当候选匹配标签数 >= 2 且实测的 `credited` 与 `other` 两条标签当前均在 `possibleTags` 中时生效。
     */
    fun observedOverlap(
        neighborId: String,
        itemName: String,
        possibleTags: List<GiftLike>,
    ): ObservedOverlap? {
        if (possibleTags.size < 2) return null
        val seen = observedGiftCredit(neighborId, itemName) ?: return null
        val credited = possibleTags.firstOrNull { it.key == "#${seen.credited}" } ?: return null
        val other = possibleTags.firstOrNull { it.key == "#${seen.other}" } ?: return null
        return ObservedOverlap(credited = credited, other = other)
    }

    /** 合并同一物品命中的多条反应为综合态度。 */
    fun opinionOf(reactions: Collection<GiftReaction>): GiftOpinion {
        if (reactions.isEmpty()) return GiftOpinion.UNKNOWN
        val hasDislike = GiftReaction.DISLIKE in reactions
        val hasLove = GiftReaction.LOVE in reactions
        val hasLike = GiftReaction.LIKE in reactions
        return when {
            hasDislike && (hasLove || hasLike) -> GiftOpinion.MIXED
            hasDislike -> GiftOpinion.DISLIKE
            hasLove -> GiftOpinion.LOVE
            hasLike -> GiftOpinion.LIKE
            else -> GiftOpinion.UNKNOWN
        }
    }

    /**
     * 仅点名最喜爱（`reaction == LOVE`、非 `#` 分类标签且明确位于 `items`）可压过反感分类标签（PR #1952）。
     * 绝不从宽泛标签或花色推测外推点名最爱（如缇卡点名最爱「果果乐实验箱」优先于反感标签 `#学术用品`）。
     */
    fun namedFavorite(likes: List<GiftLike>, itemName: String): GiftLike? =
        likes.firstOrNull { it.reaction == GiftReaction.LOVE && !it.key.startsWith("#") && itemName in it.items }

    /** 仅当喜爱/最喜爱且不触碰反感时值得作为常规礼物赠送。 */
    fun worthGiving(opinion: GiftOpinion): Boolean =
        opinion == GiftOpinion.LOVE || opinion == GiftOpinion.LIKE

    /** 计算友邻对所有涉及物品的综合态度映射（点名最喜爱优先于反感分类标签，PR #1952）。 */
    fun opinionsOf(receiver: GiftReceiver): Map<String, GiftOpinion> {
        val reactions = LinkedHashMap<String, MutableSet<GiftReaction>>()
        for (like in receiver.likes) {
            for (item in like.items) {
                reactions.getOrPut(item) { LinkedHashSet() }.add(like.reaction)
            }
            for (item in like.inferred) {
                reactions.getOrPut(item) { LinkedHashSet() }.add(like.reaction)
            }
        }
        for (dislike in receiver.dislikes) {
            for (item in dislike.items) {
                reactions.getOrPut(item) { LinkedHashSet() }.add(GiftReaction.DISLIKE)
            }
        }
        val result = LinkedHashMap<String, GiftOpinion>(reactions.size)
        for ((item, set) in reactions) {
            val opinion = opinionOf(set)
            result[item] = if (opinion == GiftOpinion.MIXED && namedFavorite(receiver.likes, item) != null) {
                GiftOpinion.LOVE
            } else {
                opinion
            }
        }
        return result
    }

    /**
     * 赠送该物品可能计入的喜爱条目：
     * 点名最喜爱（明确位于 `items`，不含推测花色）优先于一般标签，命中时不与一般喜欢混合。
     */
    fun possibleLikes(likes: List<GiftLike>, itemName: String): List<GiftLike> {
        val loved = likes.filter { it.reaction == GiftReaction.LOVE && itemName in it.items }
        if (loved.isNotEmpty()) return loved
        return likes.filter { itemName in it.items || itemName in it.inferred }
    }

    /**
     * 计算赠送 `itemName` 预期对应的目标喜好与排序降权标志（PR #1904）：
     * - 有实测重叠归因时直接锁定 `seen.credited`，且免除多重匹配的 [DOUBT] 排序扣分（`lowerPriority` 仅保留未知/推测惩罚），
     *   但仍保持 `doubtful = true` 供 UI 提示「可能」并等待送后确认；
     * - 无实测重叠时按 `rank = (found ? 4 : 0) + (!explicitItem ? 2 : 0) + (unsure ? 1 : 0)` 择优。
     */
    fun hopedFor(
        receiver: GiftReceiver,
        itemName: String,
        possibleMatches: List<GiftLike> = possibleLikes(receiver.likes, itemName),
    ): HopedMatch? {
        if (possibleMatches.isEmpty()) return null
        fun rank(like: GiftLike): Int =
            (if (like.found) 4 else 0) +
                (if (itemName !in like.items) 2 else 0) +
                (if (like.unsure) 1 else 0)

        val seen = observedOverlap(receiver.id, itemName, possibleMatches)
        val match = seen?.credited ?: possibleMatches.reduce { best, like ->
            if (rank(like) < rank(best)) like else best
        }
        val fresh = !match.found
        val uncertain = itemName !in match.items || (fresh && match.unsure)
        val overlap = fresh && possibleMatches.size > 1
        return HopedMatch(
            match = match,
            fresh = fresh,
            doubtful = uncertain || overlap,
            lowerPriority = uncertain || (overlap && seen == null),
        )
    }

    /** 求解当日全体友邻的最优无冲突送礼方案（位掩码 DP + 共享材料冲突迭代退让）。 */
    fun solveGiftPlan(
        receivers: List<GiftReceiver>,
        supply: GiftSupply,
        objective: PlanObjective = PlanObjective.COST,
    ): GiftPlan {
        if (receivers.isEmpty()) {
            return GiftPlan(gifts = emptyMap(), cost = 0.0, visits = 0)
        }
        val chosen = LinkedHashMap<String, GiftChoice>(receivers.size)
        val waiting: List<GiftReceiver> = if (receivers.size > MAX_BATCH_NEIGHBORS) {
            val bestScore = HashMap<String, Double>(receivers.size)
            for (receiver in receivers) {
                bestScore[receiver.id] = options(receiver, supply).firstOrNull()?.value ?: Double.NEGATIVE_INFINITY
            }
            receivers.sortedByDescending { bestScore[it.id] ?: Double.NEGATIVE_INFINITY }
        } else {
            receivers
        }

        var remainingSupply = supply
        var offset = 0
        while (offset < waiting.size) {
            val end = minOf(offset + MAX_BATCH_NEIGHBORS, waiting.size)
            val batch = waiting.subList(offset, end)
            val batchGifts = planTogether(batch, remainingSupply, objective)
            chosen.putAll(batchGifts)
            remainingSupply = leftAfter(batchGifts.values.toList(), remainingSupply)
            offset = end
        }

        val orderedGifts = LinkedHashMap<String, GiftChoice>(chosen.size)
        for (receiver in receivers) {
            chosen[receiver.id]?.let { orderedGifts[receiver.id] = it }
        }
        val shopNames = HashSet<String>()
        var totalCost = 0.0
        for (choice in orderedGifts.values) {
            totalCost += choice.cost ?: 0.0
            if (choice.source == GiftSource.SHOP) {
                shopNames.add(choice.name)
            }
        }
        return GiftPlan(
            gifts = orderedGifts,
            cost = totalCost,
            visits = shopNames.size,
        )
    }

    /** 计算解锁提示对应的排序档位：`0 = clear/hit`，`1 = inferred/possible`，`2 = miss/blocked`。 */
    fun unlockRank(hint: GiftUnlockHint?): Int = when (hint) {
        is GiftUnlockHint.Clear -> 0
        is GiftUnlockHint.Inferred -> 1
        is GiftUnlockHint.Possible -> when (hint.observed) {
            ObservedCreditOutcome.HIT -> 0
            ObservedCreditOutcome.MISS -> 2
            null -> 1
        }
        is GiftUnlockHint.Blocked, null -> 2
    }

    /**
     * 偏好清单排序（PR #1884/#1904）：
     * `unlockRank asc` -> `stocked desc` -> `price asc (null last)` -> `isSuggested desc`。
     */
    fun orderPreferenceItems(
        items: List<PreferenceItemCandidate>,
        applyHints: Boolean = true,
    ): List<OrderedPreferenceItem> = items
        .map { candidate ->
            OrderedPreferenceItem(
                name = candidate.name,
                hint = candidate.hint,
                unlockRank = if (applyHints) unlockRank(candidate.hint) else 0,
                stocked = candidate.stocked,
                price = candidate.price,
                isSuggested = candidate.isSuggested,
            )
        }
        .sortedWith(
            compareBy<OrderedPreferenceItem> { it.unlockRank }
                .thenByDescending { it.stocked }
                .thenBy { it.price ?: Double.POSITIVE_INFINITY }
                .thenByDescending { it.isSuggested },
        )

    /** 便捷重载：直接根据物品名称列表、提示映射与库存/价格查询器排序。 */
    fun orderPreferenceItems(
        items: List<String>,
        hints: Map<String, GiftUnlockHint>?,
        stockedLookup: (String) -> Boolean,
        priceLookup: (String) -> Double?,
        suggested: String? = null,
    ): List<OrderedPreferenceItem> = orderPreferenceItems(
        items = items.map { name ->
            PreferenceItemCandidate(
                name = name,
                hint = hints?.get(name),
                stocked = stockedLookup(name),
                price = priceLookup(name),
                isSuggested = name == suggested,
            )
        },
        applyHints = hints != null,
    )

    /**
     * 筛出确定未解锁且仅能靠友邻服饰解锁的准备清单（PR #1682/#1904）：
     * - 跳过实测归因到其他标签的服饰（`seen?.other === like`）；
     * - 实测命中本标签的服饰与单一匹配同档（`doubtful = possible.size > 1 && seen?.credited !== like`）；
     * - 背包已有无歧义/实测命中友邻版时无需再准备；否则按 `doubtful asc` -> `owned desc` -> `cost asc` -> `itemId asc` 挑最优。
     */
    fun outfitsToPrepare(
        receiver: GiftReceiver,
        supply: GiftSupply,
        livingByName: Map<String, LivingEntry>,
        ownedClothingIds: Set<Long>,
    ): List<OutfitToPrepare> {
        val results = ArrayList<OutfitToPrepare>()
        for (like in receiver.likes) {
            if (like.found || like.unsure || like.inferred.isNotEmpty() || like.items.isEmpty()) continue
            if (like.items.any { livingByName[it]?.catalogKind != LivingCatalogKind.CLOTHING }) continue

            val candidates = ArrayList<OutfitCandidate>()
            for (outfitName in like.items) {
                val possible = possibleLikes(receiver.likes, outfitName)
                if (possible.none { it === like }) continue
                if (namedFavorite(receiver.likes, outfitName) == null &&
                    receiver.dislikes.any { outfitName in it.items }
                ) {
                    continue
                }
                val seen = observedOverlap(receiver.id, outfitName, possible)
                if (seen?.other === like) continue

                val item = livingByName[outfitName]?.item ?: continue
                val owned = item.id in ownedClothingIds
                val doubtful = possible.size > 1 && seen?.credited !== like
                val cost = (item.neighborPrice?.toDouble() ?: Double.POSITIVE_INFINITY) +
                    if (owned) 0.0 else (item.glenn?.toDouble() ?: Double.POSITIVE_INFINITY)
                candidates += OutfitCandidate(
                    item = item,
                    held = outfitName in supply.bag,
                    doubtful = doubtful,
                    owned = owned,
                    cost = cost,
                )
            }
            if (candidates.any { it.held && !it.doubtful }) continue
            val best = candidates
                .filterNot { it.held }
                .minWithOrNull(
                    compareBy<OutfitCandidate> { it.doubtful }
                        .thenByDescending { it.owned }
                        .thenBy { it.cost }
                        .thenBy { it.item.id },
                )
            if (best != null) {
                results += OutfitToPrepare(gift = like.name, item = best.item, owned = best.owned)
            }
        }
        return results
    }

    /** 列出未解锁「不喜欢」的背包试探候选：排除点名最喜爱（会被直接收下），优先未同时命中喜爱的低价物品。 */
    fun dislikeTests(receiver: GiftReceiver, supply: GiftSupply): List<DislikeTest> {
        val liked = HashSet<String>()
        for (like in receiver.likes) {
            liked.addAll(like.items)
            liked.addAll(like.inferred)
        }
        val tests = ArrayList<DislikeTest>()
        for (dislike in receiver.dislikes) {
            if (dislike.found) continue
            val bestItem = dislike.items
                .filter { it in supply.bag && namedFavorite(receiver.likes, it) == null }
                .minWithOrNull(
                    compareBy<String> { it in liked }
                        .thenBy { supply.bag[it]?.value ?: UNKNOWN_COST }
                        .thenBy { it },
                )
            if (bestItem != null) {
                tests += DislikeTest(key = dislike.key, name = dislike.name, item = bestItem)
            }
        }
        return tests
    }

    /** 送出单份礼物将从背包中消耗的物品 ID 与数量（料理食材由自动烹饪扣减，不重复计入）。 */
    fun takenBy(choice: GiftChoice, supply: GiftSupply): Map<String, Int> = when (choice.source) {
        GiftSource.CRAFT -> supply.made[choice.name]?.materials.orEmpty()
        GiftSource.BAG -> supply.bag[choice.name]?.let { mapOf(it.id to 1) }.orEmpty()
        GiftSource.COOK, GiftSource.SHOP -> emptyMap()
    }

    /** 从供给中移除指定物品 ID（含直赠与依赖该材料的制作项）。 */
    fun withoutThings(supply: GiftSupply, excludedIds: Set<String>): GiftSupply {
        if (excludedIds.isEmpty()) return supply
        return supply.copy(
            bag = supply.bag.filterValues { it.id !in excludedIds },
            made = supply.made.filterValues { made -> made.materials.keys.none { it in excludedIds } },
        )
    }

    /** 统计整份方案中某来源的同一物品共分配了多少份。 */
    fun giftPieces(plan: GiftPlan, itemName: String, source: GiftSource): Int =
        plan.gifts.values.count { it.name == itemName && it.source == source }

    /** 计算背包某物品实际可送出的余量（受 `keepLast` 保留最后一件约束）。 */
    fun spareCount(held: HeldGift): Int =
        maxOf(0, (held.count ?: held.read ?: 1) - if (held.keepLast) 1 else 0)

    private data class PlanOption(
        val id: String?,
        val name: String,
        val source: GiftSource,
        val cost: Double?,
        val match: GiftLike,
        val fresh: Boolean,
        val doubtful: Boolean,
        val untried: Boolean,
        val count: Int,
        val value: Double,
    ) {
        fun toChoice(): GiftChoice = GiftChoice(
            id = id,
            name = name,
            source = source,
            cost = cost,
            match = match,
            fresh = fresh,
            doubtful = doubtful,
            untried = untried,
        )
    }

    private data class OptionKey(
        val source: GiftSource,
        val name: String,
    )

    private data class HomeUnit(
        val count: Int,
        val values: LinkedHashMap<Int, PlanOption>,
    )

    private data class HomeDpResult(
        val best: DoubleArray,
        private val pieces: List<List<Pair<Int, PlanOption>>>,
        private val given: Array<IntArray>,
    ) {
        fun take(group: Int): List<Pair<Int, PlanOption>> {
            val taken = ArrayList<Pair<Int, PlanOption>>()
            var left = group
            var piece = pieces.lastIndex
            while (piece >= 0 && left != 0) {
                val person = given[piece][left]
                if (person >= 0) {
                    val option = pieces[piece].first { it.first == person }.second
                    taken += person to option
                    left = left xor (1 shl person)
                }
                piece--
            }
            return taken
        }
    }

    private data class ShopDpResult(
        val best: DoubleArray,
        private val first: IntArray,
        private val where: Array<Map<Int, PlanOption>?>,
    ) {
        fun take(group: Int): List<Pair<Int, PlanOption>> {
            val taken = ArrayList<Pair<Int, PlanOption>>()
            var left = group
            while (left != 0) {
                val part = first[left]
                val shop = where[part] ?: break
                var bits = part
                while (bits != 0) {
                    val person = Integer.numberOfTrailingZeros(bits)
                    taken += person to shop.getValue(person)
                    bits = bits and (bits - 1)
                }
                left = left xor part
            }
            return taken
        }
    }

    private data class Assignment(
        val gifts: Map<Int, PlanOption>,
        val value: Double,
    )

    private data class MaterialShortage(
        val materialId: String,
        val users: List<Pair<Int, Int>>,
    )

    private data class OutfitCandidate(
        val item: LivingItem,
        val held: Boolean,
        val doubtful: Boolean,
        val owned: Boolean,
        val cost: Double,
    )

    private fun cheaper(a: Double?, b: Double?): Double? = when {
        a == null -> b
        b != null && b < a -> b
        else -> a
    }

    /** 为单名友邻生成全部可行赠礼选项（按综合分降序、名称升序排列）。 */
    private fun options(receiver: GiftReceiver, supply: GiftSupply): List<PlanOption> {
        val opinions = opinionsOf(receiver)
        val found = ArrayList<PlanOption>()

        for ((name, opinion) in opinions) {
            if (!worthGiving(opinion) || name in receiver.skipped) continue
            val hoped = hopedFor(receiver, name) ?: continue
            val base = GIVEN +
                (if (hoped.fresh) FRESH else 0.0) -
                (if (hoped.lowerPriority) DOUBT else 0.0) +
                (if (hoped.match.reaction == GiftReaction.LOVE) LOVED else 0.0)

            fun add(
                source: GiftSource,
                cost: Double?,
                count: Int,
                untried: Boolean = false,
                weight: Double? = cost,
            ) {
                if (count <= 0) return
                val effectiveWeight = minOf(UNKNOWN_COST, weight ?: UNKNOWN_COST)
                val score = base -
                    (if (untried) DOUBT else 0.0) +
                    (HANDY[source] ?: 0.0) -
                    COIN * effectiveWeight
                found += PlanOption(
                    id = supply.ids[name],
                    name = name,
                    source = source,
                    cost = cost,
                    match = hoped.match,
                    fresh = hoped.fresh,
                    doubtful = hoped.doubtful,
                    untried = untried,
                    count = count,
                    value = score,
                )
            }

            val held = supply.bag[name]
            val made = supply.made[name]
            if (held != null) {
                val cost = if (made != null && !made.untried) cheaper(held.value, made.value) else held.value
                val available = spareCount(held)
                val weight = if (held.outfit && hoped.fresh) 0.0 else cost
                add(GiftSource.BAG, cost, available, untried = false, weight = weight)
            }
            if (made != null) {
                val makeCount = if (made.materials.isEmpty()) {
                    Int.MAX_VALUE
                } else {
                    made.materials.entries.minOf { (matId, need) ->
                        if (need <= 0) Int.MAX_VALUE else (supply.materials[matId] ?: 0) / need
                    }
                }
                add(made.source, made.value, makeCount, untried = made.untried)
            }
            val shopPrice = supply.shop[name]
            if (shopPrice != null) {
                add(GiftSource.SHOP, shopPrice, Int.MAX_VALUE)
            }
        }
        found.sortWith(compareByDescending<PlanOption> { it.value }.thenBy { it.name })
        return found
    }

    /** 站内供给（背包/烹饪/制作）位掩码 DP：同一件库存最多分给一位友邻。 */
    private fun atHome(menus: List<List<PlanOption>>): HomeDpResult {
        val people = menus.size
        val units = LinkedHashMap<OptionKey, HomeUnit>()
        menus.forEachIndexed { person, menu ->
            var left = people
            for (option in menu) {
                if (option.source == GiftSource.SHOP) continue
                if (left <= 0) break
                left = if (option.count >= left) 0 else left - option.count
                val unitKey = OptionKey(option.source, option.name)
                val unit = units.getOrPut(unitKey) {
                    HomeUnit(count = minOf(option.count, people), values = LinkedHashMap())
                }
                unit.values[person] = option
            }
        }

        val pieces = ArrayList<List<Pair<Int, PlanOption>>>()
        for (unit in units.values) {
            val entries = unit.values.entries.map { it.key to it.value }
            repeat(unit.count) {
                pieces += entries
            }
        }

        val size = 1 shl people
        val best = DoubleArray(size) { Double.NEGATIVE_INFINITY }
        best[0] = 0.0
        val given = Array(pieces.size) { IntArray(size) { -1 } }

        for (pieceIndex in pieces.indices) {
            val values = pieces[pieceIndex]
            for (group in size - 1 downTo 1) {
                for ((person, option) in values) {
                    val bit = 1 shl person
                    if ((group and bit) == 0) continue
                    val before = best[group xor bit]
                    if (before == Double.NEGATIVE_INFINITY) continue
                    val candidate = before + option.value
                    if (candidate > best[group]) {
                        best[group] = candidate
                        given[pieceIndex][group] = person
                    }
                }
            }
        }
        return HomeDpResult(best = best, pieces = pieces, given = given)
    }

    /** 商店购买位掩码子集划分 DP：同一种家具视为同一家店，串门次数按不同家具数计。 */
    private fun atShops(
        menus: List<List<PlanOption>>,
        limit: Int,
        visitPenalty: Double,
    ): ShopDpResult {
        val peopleCount = menus.size
        val size = 1 shl peopleCount
        val shops = LinkedHashMap<String, LinkedHashMap<Int, PlanOption>>()
        if (limit > 0) {
            menus.forEachIndexed { person, menu ->
                for (option in menu) {
                    if (option.source != GiftSource.SHOP) continue
                    shops.getOrPut(option.name) { LinkedHashMap() }[person] = option
                }
            }
        }

        val together = DoubleArray(size) { Double.NEGATIVE_INFINITY }
        val where = arrayOfNulls<Map<Int, PlanOption>>(size)
        for (shop in shops.values) {
            val shopPeople = shop.keys.toIntArray()
            fun extend(group: Int, value: Double, from: Int, more: Int) {
                for (next in from until shopPeople.size) {
                    val person = shopPeople[next]
                    val larger = group or (1 shl person)
                    val worth = value + shop.getValue(person).value
                    if (worth > together[larger]) {
                        together[larger] = worth
                        where[larger] = shop
                    }
                    if (more > 1) {
                        extend(larger, worth, next + 1, more - 1)
                    }
                }
            }
            if (limit > 0 && shopPeople.isNotEmpty()) {
                extend(0, -visitPenalty, 0, minOf(limit, shopPeople.size))
            }
        }

        val best = DoubleArray(size) { Double.NEGATIVE_INFINITY }
        best[0] = 0.0
        val first = IntArray(size)
        val counts = IntArray(size)
        for (group in 1 until size) {
            counts[group] = counts[group and (group - 1)] + 1
            if (counts[group] > limit) continue
            val lowest = group and -group
            var part = group
            while (part != 0) {
                if ((part and lowest) != 0) {
                    val t = together[part]
                    val r = best[group xor part]
                    if (t != Double.NEGATIVE_INFINITY && r != Double.NEGATIVE_INFINITY) {
                        val candidate = t + r
                        if (candidate > best[group]) {
                            best[group] = candidate
                            first[group] = part
                        }
                    }
                }
                part = (part - 1) and group
            }
        }
        return ShopDpResult(best = best, first = first, where = where)
    }

    /** 联合合并站内最优子集与商店购买划分，返回单批全局最优分配。 */
    private fun assign(
        menus: List<List<PlanOption>>,
        objective: PlanObjective,
        purchases: Int,
    ): Assignment {
        val size = 1 shl menus.size
        val home = atHome(menus)
        val served = IntArray(size) { it }
        val reach = home.best.copyOf()
        for (group in 0 until size) {
            var bits = group
            while (bits != 0) {
                val bit = bits and -bits
                val less = group xor bit
                if (reach[less] > reach[group]) {
                    reach[group] = reach[less]
                    served[group] = served[less]
                }
                bits = bits xor bit
            }
        }

        val visitPenalty = if (objective == PlanObjective.VISITS) VISIT_VISITS else VISIT_COST
        val shops = atShops(menus, purchases, visitPenalty)
        var buying = 0
        var bestValue = shops.best[0] + reach[size - 1]
        for (group in 1 until size) {
            val shopScore = shops.best[group]
            if (shopScore == Double.NEGATIVE_INFINITY) continue
            val candidate = shopScore + reach[(size - 1) xor group]
            if (candidate > bestValue) {
                bestValue = candidate
                buying = group
            }
        }

        val gifts = LinkedHashMap<Int, PlanOption>()
        for ((person, option) in home.take(served[(size - 1) xor buying])) {
            gifts[person] = option
        }
        for ((person, option) in shops.take(buying)) {
            gifts[person] = option
        }
        return Assignment(gifts = gifts, value = bestValue)
    }

    private fun usedMaterial(
        name: String,
        source: GiftSource,
        materialId: String,
        supply: GiftSupply,
    ): Int = when (source) {
        GiftSource.SHOP -> 0
        GiftSource.BAG -> if (supply.bag[name]?.id == materialId) 1 else 0
        GiftSource.COOK, GiftSource.CRAFT -> supply.made[name]?.materials?.get(materialId) ?: 0
    }

    private fun shortage(gifts: Map<Int, PlanOption>, supply: GiftSupply): MaterialShortage? {
        val materialIds = LinkedHashSet<String>()
        for (option in gifts.values) {
            if (option.source == GiftSource.COOK || option.source == GiftSource.CRAFT) {
                supply.made[option.name]?.materials?.keys?.let { materialIds.addAll(it) }
            }
        }
        for (materialId in materialIds) {
            val users = ArrayList<Pair<Int, Int>>()
            var total = 0
            for ((person, option) in gifts) {
                val need = usedMaterial(option.name, option.source, materialId, supply)
                if (need > 0) {
                    users += person to need
                    total += need
                }
            }
            if (total > (supply.materials[materialId] ?: 0)) {
                return MaterialShortage(materialId = materialId, users = users)
            }
        }
        return null
    }

    /** 迭代消解共享材料冲突：每轮枚举扣减任一冲突方对该材料的消耗，保留总分最高分配。 */
    private fun planTogether(
        receivers: List<GiftReceiver>,
        supply: GiftSupply,
        objective: PlanObjective,
    ): Map<String, GiftChoice> {
        var menus = receivers.map { options(it, supply) }
        var result = assign(menus, objective, supply.purchases)
        while (true) {
            val conflict = shortage(result.gifts, supply) ?: break
            var nextMenus = menus
            var bestCandidate: Assignment? = null
            for ((person, need) in conflict.users) {
                val reducedMenus = menus.mapIndexed { index, menu ->
                    if (index == person) {
                        menu.filter { opt ->
                            usedMaterial(opt.name, opt.source, conflict.materialId, supply) < need
                        }
                    } else {
                        menu
                    }
                }
                val candidate = assign(reducedMenus, objective, supply.purchases)
                if (bestCandidate == null || candidate.value > bestCandidate.value) {
                    nextMenus = reducedMenus
                    bestCandidate = candidate
                }
            }
            menus = nextMenus
            result = bestCandidate ?: break
        }
        val mapped = LinkedHashMap<String, GiftChoice>(result.gifts.size)
        for ((person, option) in result.gifts) {
            mapped[receivers[person].id] = option.toChoice()
        }
        return mapped
    }

    /** 扣减本批方案实际消耗的背包物品、共享材料与当日商店购买次数，供后续批次继续规划。 */
    private fun leftAfter(gifts: List<GiftChoice>, supply: GiftSupply): GiftSupply {
        if (gifts.isEmpty()) return supply
        fun gone(id: String): Int =
            gifts.sumOf { gift -> usedMaterial(gift.name, gift.source, id, supply) }

        val nextBag = LinkedHashMap<String, HeldGift>(supply.bag.size)
        for ((name, held) in supply.bag) {
            val consumed = gone(held.id)
            nextBag[name] = if (held.count == null) {
                held.copy(read = (held.read ?: 1) - consumed)
            } else {
                held.copy(count = held.count - consumed)
            }
        }
        val nextMaterials = LinkedHashMap<String, Int>(supply.materials.size)
        for ((id, count) in supply.materials) {
            nextMaterials[id] = count - gone(id)
        }
        val shopBought = gifts.count { it.source == GiftSource.SHOP }
        return supply.copy(
            bag = nextBag,
            materials = nextMaterials,
            purchases = maxOf(0, supply.purchases - shopBought),
        )
    }
}
