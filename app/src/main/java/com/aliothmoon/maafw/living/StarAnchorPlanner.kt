package com.aliothmoon.maafw.living

import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import java.util.Locale

/** 星锚规划七大收集目标分类（对齐上游 MaaPetit Open #1874）。 */
enum class StarAnchorTargetCategory(val wireId: String, val repeatable: Boolean) {
    FLOWER_FAMILY("flower_family", repeatable = true),
    SPECIALTY("specialty", repeatable = true),
    INSECT("insect", repeatable = false),
    SHORE("shore", repeatable = false),
    RIVER_FISH("river_fish", repeatable = false),
    SEA_FISH("sea_fish", repeatable = false),
    CHEST_CARD("chest_card", repeatable = false),
}

/** 星锚规划中可供用户勾选的单个目标项（花卉家族 / 特产 / 生物 / 创想卡）。 */
data class StarAnchorTarget(
    val key: String,
    val category: StarAnchorTargetCategory,
    val displayName: String,
    val canonicalNameZh: String,
    val searchTerms: List<String>,
    /**
     * 收集/开启状态：
     * - 可反复采集的花卉家族与特产恒为 `null`（不受「仅看未收集」过滤影响）；
     * - 账号进度不可用时生物与创想卡亦为 `null`，避免将整本图鉴误报为未收集；
     * - 进度可用时 `true` 表示已收集/已开箱，`false` 表示尚未获得。
     */
    val collected: Boolean? = null,
    val creatureId: String? = null,
    val isletId: String? = null,
) {
    val repeatable: Boolean get() = category.repeatable
}

/** 星屿内单个生物的展示条目（用于置顶手选目标与展开其余未收集生物清单）。 */
data class StarAnchorCreatureItem(
    val creatureId: String,
    val category: StarAnchorTargetCategory,
    val displayName: String,
    val canonicalNameZh: String,
    val collected: Boolean? = null,
)

/**
 * 单座星屿的星锚推荐结果：
 * - [missingPinnedCreatureCount] 与 [missingExtraCreatureCount] 对应「缺 X+Y 种」：
 *   `X` 为用户置顶手选的具体生物中尚未收集的数量，`Y` 为该岛其余顺带可补的未收集生物数量；
 * - 当 `collectedCreatureIds == null`（无法读取账号图鉴记录）时三项缺口计数均为 `null`，界面不虚报缺口。
 */
data class StarAnchorIsletRecommendation(
    val islet: StarseaIslet,
    val matchedTargets: List<StarAnchorTarget>,
    val comboKey: String,
    val pinnedCreatures: List<StarAnchorCreatureItem>,
    val extraMissingCreatures: List<StarAnchorCreatureItem>,
    val missingPinnedCreatureCount: Int?,
    val missingExtraCreatureCount: Int?,
    val totalMissingCreatureCount: Int?,
    val hasChest: Boolean,
    val chestCardName: String?,
    val chestOpened: Boolean?,
    val visited: Boolean?,
)

/** 命中完全相同目标组合的星屿分组，界面共用同一组合标题展示。 */
data class StarAnchorComboGroup(
    val comboKey: String,
    val matchedTargets: List<StarAnchorTarget>,
    val recommendations: List<StarAnchorIsletRecommendation>,
)

/** 星锚规划输出结果。 */
data class StarAnchorPlanResult(
    val selectedTargets: List<StarAnchorTarget>,
    val recommendations: List<StarAnchorIsletRecommendation>,
    val comboGroups: List<StarAnchorComboGroup>,
)

/**
 * 星锚规划纯逻辑引擎（上游 Open PR #1874）。
 *
 * 核心不变量：
 * 1. 支持七类目标多选筛选：花卉家族、特产（植物/矿石/基础作物）、昆虫、海鲜（赶海）、河鱼、海鱼、丰饶宝箱创想卡；
 * 2. 花色变体名（如黄小丽花）与作物变体名（如奇异大蒜）归入对应家族/基础作物的检索词，输入变体也能选中目标；
 * 3. 「仅看未收集」仅过滤已收集生物与已开箱创想卡，绝不隐藏可反复采集的花卉家族与特产；
 * 4. 推荐排序优先命中更多目标，其次按「缺 X+Y 种」总缺口降序、置顶缺口降序、未开宝箱优先与基础岛优先；
 * 5. 预留 [textMatcher] 参数以解耦拼音搜索模块，合并后可直接注入 `PinyinSearch::matches`。
 */
object StarAnchorPlanner {

    /** 海鱼与河鱼在 `starsea.json` 中的 ID 分界兜底（无 `HarvestCatalog` 时使用：河鱼 41001..41107，海鱼 41255..41329）。 */
    private const val SEA_FISH_ID_FALLBACK_THRESHOLD = 41_250

    private val FLOWER_LINK_PREFIX_TO_FAMILY: Map<String, FlowerFamilyId> = mapOf(
        "dahlia" to FlowerFamilyId.DAHLIA,
        "campanula" to FlowerFamilyId.BELLFLOWER,
        "stock" to FlowerFamilyId.VIOLET,
        "canna" to FlowerFamilyId.CANNA,
        "portulaca" to FlowerFamilyId.PORTULACA,
        "agapanthus" to FlowerFamilyId.AGAPANTHUS,
        "adonis" to FlowerFamilyId.WINTER_ADONIS,
    )

    private val FLOWER_FAMILY_EN_NAMES: Map<FlowerFamilyId, String> = mapOf(
        FlowerFamilyId.DAHLIA to "Dwarf Dahlia",
        FlowerFamilyId.BELLFLOWER to "Bellflower",
        FlowerFamilyId.VIOLET to "Stock",
        FlowerFamilyId.CANNA to "Canna",
        FlowerFamilyId.PORTULACA to "Moss Rose",
        FlowerFamilyId.AGAPANTHUS to "Agapanthus",
        FlowerFamilyId.WINTER_ADONIS to "Winter Adonis",
    )

    /** 默认纯文本匹配器（大小写不敏感子串），后续可直接替换为拼音匹配器。 */
    fun defaultTextMatcher(candidate: String, query: String): Boolean {
        val needle = query.trim()
        if (needle.isEmpty()) return true
        return candidate.contains(needle, ignoreCase = true)
    }

    /** 将 `starsea.json` 中花朵特产 `link.id`（如 `stock-zi`、`adonis-bai`）解析为标准 [FlowerFamilyId]。 */
    fun flowerFamilyFromLinkId(linkId: String?): FlowerFamilyId? {
        val prefix = linkId?.trim()?.substringBefore('-')?.lowercase(Locale.ROOT).orEmpty()
        return FLOWER_LINK_PREFIX_TO_FAMILY[prefix]
    }

    /** 判定星屿鱼类 ID 是否属于海鱼（优先依据 [HarvestCatalog] 的 `habitat == "sea"`，缺省按 ID 区间回落）。 */
    fun isSeaFish(fishId: Int, harvestCatalog: HarvestCatalog?): Boolean {
        val spec = harvestCatalog?.byId?.get(fishId.toString())
        if (spec != null) {
            return spec.habitat.equals("sea", ignoreCase = true)
        }
        return fishId >= SEA_FISH_ID_FALLBACK_THRESHOLD
    }

    fun flowerTargetKey(family: FlowerFamilyId): String = "flower:${family.id}"

    fun cropSpecialtyTargetKey(cropLinkId: String): String = "specialty:crop:$cropLinkId"

    fun itemSpecialtyTargetKey(itemId: Int): String = "specialty:item:$itemId"

    fun creatureTargetKey(category: StarAnchorTargetCategory, creatureId: Int): String =
        "${category.wireId}:$creatureId"

    fun chestCardTargetKey(isletId: String): String = "chest_card:$isletId"

    /** 从星海目录与生物目录构建完整的七类星锚目标候选列表。 */
    fun buildTargetCatalog(
        starsea: StarseaCatalog,
        harvestCatalog: HarvestCatalog? = null,
        languageTag: String = "zh-CN",
        collectedCreatureIds: Set<String>? = null,
        openedChestIsletIds: Set<String>? = null,
        includeEncounter: Boolean = false,
    ): List<StarAnchorTarget> {
        val islets = candidateIslets(starsea, regionFilter = null, includeEncounter = includeEncounter)
        val targets = LinkedHashMap<String, StarAnchorTarget>()

        // 1. 花卉家族（自动聚合各花色变体名作为搜索词）
        val flowerTermsByFamily = LinkedHashMap<FlowerFamilyId, LinkedHashSet<String>>()
        val flowerCanonicalIconByFamily = HashMap<FlowerFamilyId, String>()
        for (islet in islets) {
            for (spec in islet.specialties) {
                if (spec.kind != "flower") continue
                val family = flowerFamilyFromLinkId(spec.link?.id) ?: continue
                val terms = flowerTermsByFamily.getOrPut(family) { LinkedHashSet() }
                terms.add(family.zhName)
                FLOWER_FAMILY_EN_NAMES[family]?.let { terms.add(it) }
                starsea.items[spec.itemId.toString()]?.values?.forEach { terms.add(it) }
                if (family !in flowerCanonicalIconByFamily) {
                    flowerCanonicalIconByFamily[family] =
                        starsea.items[spec.itemId.toString()]?.get("zh-CN") ?: family.zhName
                }
            }
        }
        for ((family, terms) in flowerTermsByFamily) {
            val key = flowerTargetKey(family)
            val display = if (isEnglishLocale(languageTag)) {
                FLOWER_FAMILY_EN_NAMES[family] ?: family.zhName
            } else {
                family.zhName
            }
            targets[key] = StarAnchorTarget(
                key = key,
                category = StarAnchorTargetCategory.FLOWER_FAMILY,
                displayName = display,
                canonicalNameZh = flowerCanonicalIconByFamily[family] ?: family.zhName,
                searchTerms = terms.toList(),
                collected = null,
            )
        }

        // 2. 特产（基础作物按 link.id 聚合全部变体搜索词，植物与矿石按 itemId 建项）
        val cropTermsByLink = LinkedHashMap<String, LinkedHashSet<String>>()
        val cropBaseItemByLink = HashMap<String, Int>()
        val itemSpecialtyIds = LinkedHashSet<Int>()
        for (islet in islets) {
            for (spec in islet.specialties) {
                when (spec.kind) {
                    "flower" -> Unit
                    "crop" -> {
                        val linkId = spec.link?.id?.trim().orEmpty()
                        if (linkId.isNotEmpty()) {
                            val terms = cropTermsByLink.getOrPut(linkId) { LinkedHashSet() }
                            terms.add(linkId)
                            starsea.items[spec.itemId.toString()]?.values?.forEach { terms.add(it) }
                            val existing = cropBaseItemByLink[linkId]
                            if (existing == null || spec.itemId < existing) {
                                cropBaseItemByLink[linkId] = spec.itemId
                            }
                        } else {
                            itemSpecialtyIds.add(spec.itemId)
                        }
                    }
                    else -> itemSpecialtyIds.add(spec.itemId)
                }
            }
        }
        for ((cropLinkId, terms) in cropTermsByLink) {
            val baseItemId = cropBaseItemByLink[cropLinkId]
            val itemNames = baseItemId?.let { starsea.items[it.toString()] }.orEmpty()
            val key = cropSpecialtyTargetKey(cropLinkId)
            targets[key] = StarAnchorTarget(
                key = key,
                category = StarAnchorTargetCategory.SPECIALTY,
                displayName = resolveLocalizedMap(itemNames, languageTag, cropLinkId),
                canonicalNameZh = itemNames["zh-CN"] ?: cropLinkId,
                searchTerms = terms.toList(),
                collected = null,
            )
        }
        for (itemId in itemSpecialtyIds) {
            val itemNames = starsea.items[itemId.toString()].orEmpty()
            val key = itemSpecialtyTargetKey(itemId)
            targets[key] = StarAnchorTarget(
                key = key,
                category = StarAnchorTargetCategory.SPECIALTY,
                displayName = resolveLocalizedMap(itemNames, languageTag, itemId.toString()),
                canonicalNameZh = itemNames["zh-CN"] ?: itemId.toString(),
                searchTerms = itemNames.values.distinct().ifEmpty { listOf(itemId.toString()) },
                collected = null,
            )
        }

        // 3~6. 昆虫 / 海鲜 / 河鱼 / 海鱼
        val insects = LinkedHashSet<Int>()
        val shores = LinkedHashSet<Int>()
        val riverFish = LinkedHashSet<Int>()
        val seaFish = LinkedHashSet<Int>()
        for (islet in islets) {
            insects.addAll(islet.creatures.insects)
            shores.addAll(islet.creatures.shore)
            for (fishId in islet.creatures.fish) {
                if (isSeaFish(fishId, harvestCatalog)) {
                    seaFish.add(fishId)
                } else {
                    riverFish.add(fishId)
                }
            }
        }
        fun addCreatures(category: StarAnchorTargetCategory, ids: Set<Int>) {
            for (id in ids) {
                val idStr = id.toString()
                val key = creatureTargetKey(category, id)
                val spec = harvestCatalog?.byId?.get(idStr)
                val itemNames = starsea.items[idStr].orEmpty()
                val display = resolveCreatureDisplayName(spec, itemNames, languageTag, idStr)
                val canonicalZh = spec?.name?.takeIf { it.isNotBlank() }
                    ?: itemNames["zh-CN"]
                    ?: idStr
                val terms = LinkedHashSet<String>()
                if (spec != null) {
                    if (spec.name.isNotBlank()) terms.add(spec.name)
                    if (spec.nameTw.isNotBlank()) terms.add(spec.nameTw)
                    if (spec.nameEn.isNotBlank()) terms.add(spec.nameEn)
                    spec.aliases.filter { it.isNotBlank() }.forEach { terms.add(it) }
                }
                itemNames.values.filter { it.isNotBlank() }.forEach { terms.add(it) }
                terms.add("#$idStr")
                targets[key] = StarAnchorTarget(
                    key = key,
                    category = category,
                    displayName = display,
                    canonicalNameZh = canonicalZh,
                    searchTerms = terms.toList(),
                    collected = collectedCreatureIds?.let { idStr in it },
                    creatureId = idStr,
                )
            }
        }
        addCreatures(StarAnchorTargetCategory.INSECT, insects)
        addCreatures(StarAnchorTargetCategory.SHORE, shores)
        addCreatures(StarAnchorTargetCategory.RIVER_FISH, riverFish)
        addCreatures(StarAnchorTargetCategory.SEA_FISH, seaFish)

        // 7. 丰饶宝箱创想卡（32 张）
        for (islet in islets) {
            val cardName = starsea.getIsletChestCard(islet.id) ?: continue
            val key = chestCardTargetKey(islet.id)
            val terms = LinkedHashSet<String>()
            terms.add(cardName)
            islet.names.values.filter { it.isNotBlank() }.forEach { terms.add(it) }
            targets[key] = StarAnchorTarget(
                key = key,
                category = StarAnchorTargetCategory.CHEST_CARD,
                displayName = cardName,
                canonicalNameZh = cardName,
                searchTerms = terms.toList(),
                collected = openedChestIsletIds?.let { islet.id in it },
                isletId = islet.id,
            )
        }

        return targets.values.toList()
    }

    /** 按分类、检索词与「仅看未收集」开关筛选目标候选列表。 */
    fun filterTargets(
        targets: List<StarAnchorTarget>,
        category: StarAnchorTargetCategory? = null,
        query: String = "",
        uncollectedOnly: Boolean = true,
        textMatcher: (candidate: String, query: String) -> Boolean = ::defaultTextMatcher,
    ): List<StarAnchorTarget> {
        val trimmed = query.trim()
        return targets.filter { target ->
            if (category != null && target.category != category) return@filter false
            // 花卉与特产可反复采集，始终展示；仅当明确已收集/已开箱时按开关隐藏
            if (uncollectedOnly && !target.repeatable && target.collected == true) return@filter false
            if (trimmed.isEmpty()) return@filter true
            target.searchTerms.any { term -> textMatcher(term, trimmed) }
        }
    }

    /**
     * 按多选目标推荐星屿、拆分「缺 X+Y 种」并按相同命中组合分组排序。
     */
    fun recommendIslets(
        starsea: StarseaCatalog,
        selectedTargetKeys: Set<String>,
        harvestCatalog: HarvestCatalog? = null,
        languageTag: String = "zh-CN",
        regionFilter: String? = null,
        collectedCreatureIds: Set<String>? = null,
        openedChestIsletIds: Set<String>? = null,
        visitedIsletIds: Set<String>? = null,
        includeEncounter: Boolean = false,
    ): StarAnchorPlanResult {
        if (selectedTargetKeys.isEmpty()) {
            return StarAnchorPlanResult(
                selectedTargets = emptyList(),
                recommendations = emptyList(),
                comboGroups = emptyList(),
            )
        }
        val fullCatalog = buildTargetCatalog(
            starsea = starsea,
            harvestCatalog = harvestCatalog,
            languageTag = languageTag,
            collectedCreatureIds = collectedCreatureIds,
            openedChestIsletIds = openedChestIsletIds,
            includeEncounter = includeEncounter,
        )
        val targetByKey = fullCatalog.associateBy { it.key }
        val selectedTargets = fullCatalog.filter { it.key in selectedTargetKeys }
        if (selectedTargets.isEmpty()) {
            return StarAnchorPlanResult(
                selectedTargets = emptyList(),
                recommendations = emptyList(),
                comboGroups = emptyList(),
            )
        }

        val selectedOrderIndex = selectedTargets.withIndex().associate { (index, target) -> target.key to index }
        val selectedCreatureIds = selectedTargets.mapNotNull { it.creatureId }.toHashSet()
        val islets = candidateIslets(starsea, regionFilter = regionFilter, includeEncounter = includeEncounter)

        val recommendations = ArrayList<StarAnchorIsletRecommendation>()
        for (islet in islets) {
            val isletKeys = targetKeysOfIslet(islet, starsea, harvestCatalog)
            val matchedKeys = isletKeys.filter { it in selectedOrderIndex }
            if (matchedKeys.isEmpty()) continue

            val matchedTargets = matchedKeys
                .sortedBy { selectedOrderIndex[it] ?: Int.MAX_VALUE }
                .mapNotNull { targetByKey[it] }
            val comboKey = matchedTargets.joinToString("|") { it.key }

            val isletCreatures = creatureItemsOfIslet(
                islet = islet,
                starsea = starsea,
                harvestCatalog = harvestCatalog,
                languageTag = languageTag,
                collectedCreatureIds = collectedCreatureIds,
            )
            val pinnedCreatures = isletCreatures.filter { it.creatureId in selectedCreatureIds }
            val nonPinnedCreatures = isletCreatures.filter { it.creatureId !in selectedCreatureIds }

            val extraMissingCreatures: List<StarAnchorCreatureItem>
            val missingPinned: Int?
            val missingExtra: Int?
            val totalMissing: Int?
            if (collectedCreatureIds != null) {
                missingPinned = pinnedCreatures.count { it.collected != true }
                extraMissingCreatures = nonPinnedCreatures.filter { it.collected != true }
                missingExtra = extraMissingCreatures.size
                totalMissing = missingPinned + missingExtra
            } else {
                missingPinned = null
                extraMissingCreatures = emptyList()
                missingExtra = null
                totalMissing = null
            }

            val hasChest = starsea.hasChest(islet.id)
            val chestCardName = starsea.getIsletChestCard(islet.id)
            val chestOpened = if (hasChest && openedChestIsletIds != null) {
                islet.id in openedChestIsletIds
            } else {
                null
            }
            val visited = visitedIsletIds?.let { islet.id in it }

            recommendations += StarAnchorIsletRecommendation(
                islet = islet,
                matchedTargets = matchedTargets,
                comboKey = comboKey,
                pinnedCreatures = pinnedCreatures,
                extraMissingCreatures = extraMissingCreatures,
                missingPinnedCreatureCount = missingPinned,
                missingExtraCreatureCount = missingExtra,
                totalMissingCreatureCount = totalMissing,
                hasChest = hasChest,
                chestCardName = chestCardName,
                chestOpened = chestOpened,
                visited = visited,
            )
        }

        val sorted = recommendations.sortedWith(
            compareByDescending<StarAnchorIsletRecommendation> { it.matchedTargets.size }
                .thenByDescending { it.totalMissingCreatureCount ?: -1 }
                .thenByDescending { it.missingPinnedCreatureCount ?: -1 }
                .thenByDescending { if (it.hasChest && it.chestOpened == false) 1 else 0 }
                .thenBy { it.islet.plus }
                .thenBy { it.islet.id },
        )

        val groupedMap = LinkedHashMap<String, MutableList<StarAnchorIsletRecommendation>>()
        for (rec in sorted) {
            groupedMap.getOrPut(rec.comboKey) { ArrayList() }.add(rec)
        }
        val comboGroups = groupedMap.entries.map { (comboKey, recs) ->
            StarAnchorComboGroup(
                comboKey = comboKey,
                matchedTargets = recs.first().matchedTargets,
                recommendations = recs,
            )
        }

        return StarAnchorPlanResult(
            selectedTargets = selectedTargets,
            recommendations = sorted,
            comboGroups = comboGroups,
        )
    }

    private fun candidateIslets(
        starsea: StarseaCatalog,
        regionFilter: String?,
        includeEncounter: Boolean,
    ): List<StarseaIslet> = starsea.islets.filter { islet ->
        val effectiveRegion = islet.region ?: StarseaCatalog.ENCOUNTER_REGION_ID
        if (!includeEncounter && islet.region.isNullOrBlank()) return@filter false
        regionFilter.isNullOrBlank() || effectiveRegion == regionFilter
    }

    private fun targetKeysOfIslet(
        islet: StarseaIslet,
        starsea: StarseaCatalog,
        harvestCatalog: HarvestCatalog?,
    ): Set<String> {
        val keys = LinkedHashSet<String>()
        for (spec in islet.specialties) {
            when (spec.kind) {
                "flower" -> flowerFamilyFromLinkId(spec.link?.id)?.let { keys.add(flowerTargetKey(it)) }
                "crop" -> {
                    val linkId = spec.link?.id?.trim().orEmpty()
                    if (linkId.isNotEmpty()) {
                        keys.add(cropSpecialtyTargetKey(linkId))
                    } else {
                        keys.add(itemSpecialtyTargetKey(spec.itemId))
                    }
                }
                else -> keys.add(itemSpecialtyTargetKey(spec.itemId))
            }
        }
        for (id in islet.creatures.insects) {
            keys.add(creatureTargetKey(StarAnchorTargetCategory.INSECT, id))
        }
        for (id in islet.creatures.shore) {
            keys.add(creatureTargetKey(StarAnchorTargetCategory.SHORE, id))
        }
        for (id in islet.creatures.fish) {
            val cat = if (isSeaFish(id, harvestCatalog)) {
                StarAnchorTargetCategory.SEA_FISH
            } else {
                StarAnchorTargetCategory.RIVER_FISH
            }
            keys.add(creatureTargetKey(cat, id))
        }
        if (starsea.getIsletChestCard(islet.id) != null) {
            keys.add(chestCardTargetKey(islet.id))
        }
        return keys
    }

    private fun creatureItemsOfIslet(
        islet: StarseaIslet,
        starsea: StarseaCatalog,
        harvestCatalog: HarvestCatalog?,
        languageTag: String,
        collectedCreatureIds: Set<String>?,
    ): List<StarAnchorCreatureItem> {
        val seen = HashSet<String>()
        val result = ArrayList<StarAnchorCreatureItem>()

        fun append(id: Int, category: StarAnchorTargetCategory) {
            val idStr = id.toString()
            if (!seen.add(idStr)) return
            val spec = harvestCatalog?.byId?.get(idStr)
            val itemNames = starsea.items[idStr].orEmpty()
            result += StarAnchorCreatureItem(
                creatureId = idStr,
                category = category,
                displayName = resolveCreatureDisplayName(spec, itemNames, languageTag, idStr),
                canonicalNameZh = spec?.name?.takeIf { it.isNotBlank() } ?: itemNames["zh-CN"] ?: idStr,
                collected = collectedCreatureIds?.let { idStr in it },
            )
        }

        for (id in islet.creatures.fish) {
            val cat = if (isSeaFish(id, harvestCatalog)) {
                StarAnchorTargetCategory.SEA_FISH
            } else {
                StarAnchorTargetCategory.RIVER_FISH
            }
            append(id, cat)
        }
        for (id in islet.creatures.shore) {
            append(id, StarAnchorTargetCategory.SHORE)
        }
        for (id in islet.creatures.insects) {
            append(id, StarAnchorTargetCategory.INSECT)
        }
        return result
    }

    private fun resolveCreatureDisplayName(
        spec: HarvestSpeciesSpec?,
        itemNames: Map<String, String>,
        languageTag: String,
        fallbackId: String,
    ): String {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        if (spec != null) {
            val preferred = when {
                norm.startsWith("en") -> spec.nameEn
                norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> spec.nameTw
                else -> spec.name
            }
            if (preferred.isNotBlank()) return preferred
        }
        return resolveLocalizedMap(itemNames, languageTag, spec?.name?.ifBlank { fallbackId } ?: fallbackId)
    }

    private fun resolveLocalizedMap(
        names: Map<String, String>,
        languageTag: String,
        fallback: String,
    ): String {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        val preferred = when {
            norm.startsWith("en") -> names["en"]
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> names["zh-TW"]
            else -> names["zh-CN"]
        }
        return preferred?.takeIf { it.isNotBlank() }
            ?: names["zh-CN"]?.takeIf { it.isNotBlank() }
            ?: names.values.firstOrNull { it.isNotBlank() }
            ?: fallback
    }

    private fun isEnglishLocale(languageTag: String): Boolean =
        languageTag.trim().lowercase(Locale.ROOT).startsWith("en")
}
