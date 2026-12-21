package com.aliothmoon.maafw.stats

import android.content.Context

/** 鱼类出没水域键，与 `harvest_catalog.json` 的 `habitat` 字段保持一致。 */
enum class FishHabitatKey(val wire: String) {
    RIVER("river"),
    SEA("sea"),
    LOWLAKE("lowlake"),
    HIGHLAKE("highlake"),
    WATERFALL("waterfall");

    companion object {
        val FRESHWATER: Set<FishHabitatKey> = setOf(RIVER, LOWLAKE, HIGHLAKE, WATERFALL)

        fun fromWire(raw: String?): FishHabitatKey? = when (raw?.trim()?.lowercase()) {
            "river" -> RIVER
            "sea" -> SEA
            "lowlake" -> LOWLAKE
            "highlake" -> HIGHLAKE
            "waterfall" -> WATERFALL
            else -> null
        }
    }
}

/** 钓鱼统计出没地筛选选项（包含淡水快捷项与未分类兜底）。 */
enum class FishHabitatFilter(val wire: String) {
    ALL("all"),
    FRESHWATER("freshwater"),
    RIVER("river"),
    SEA("sea"),
    LOWLAKE("lowlake"),
    HIGHLAKE("highlake"),
    WATERFALL("waterfall"),
    UNCLASSIFIED("unclassified");

    companion object {
        val PRIMARY_OPTIONS: List<FishHabitatFilter> = listOf(
            ALL, FRESHWATER, RIVER, SEA, LOWLAKE, HIGHLAKE, WATERFALL,
        )

        fun fromWire(raw: String?): FishHabitatFilter =
            entries.firstOrNull { it.wire == raw?.trim()?.lowercase() } ?: ALL
    }
}

/** 鱼类出没地区键。 */
enum class FishAreaKey(val wire: String) {
    HEXIA("hexia"),
    TAFA("tafa"),
    STARSEA("starsea"),
    SNOW("snow");

    companion object {
        /** 将 `harvest_catalog.json` 的 `where` 值展开为对应地区集合（与生物图鉴口径一致）。 */
        fun fromCatalogWhere(raw: String?): Set<FishAreaKey> {
            val key = raw?.trim()?.lowercase().orEmpty()
            if (key.isEmpty()) return emptySet()
            return when (key) {
                "home" -> setOf(HEXIA, TAFA)
                "hexia" -> setOf(HEXIA)
                "tafa" -> setOf(TAFA)
                "starsea" -> setOf(STARSEA)
                "starsea-hexia" -> setOf(HEXIA, STARSEA)
                "starsea-tafa" -> setOf(TAFA, STARSEA)
                "starsea-snow" -> setOf(STARSEA, SNOW)
                else -> buildSet {
                    if ("hexia" in key) add(HEXIA)
                    if ("tafa" in key) add(TAFA)
                    if ("starsea" in key) add(STARSEA)
                    if ("snow" in key) add(SNOW)
                }
            }
        }
    }
}

/** 钓鱼统计地区筛选选项（包含未分类兜底）。 */
enum class FishAreaFilter(val wire: String) {
    ALL("all"),
    HEXIA("hexia"),
    TAFA("tafa"),
    STARSEA("starsea"),
    SNOW("snow"),
    UNCLASSIFIED("unclassified");

    companion object {
        val PRIMARY_OPTIONS: List<FishAreaFilter> = listOf(
            ALL, HEXIA, TAFA, STARSEA, SNOW,
        )

        fun fromWire(raw: String?): FishAreaFilter =
            entries.firstOrNull { it.wire == raw?.trim()?.lowercase() } ?: ALL
    }
}

/** 出没地 + 地区组合筛选状态。 */
data class FishLocationFilter(
    val habitat: FishHabitatFilter = FishHabitatFilter.ALL,
    val area: FishAreaFilter = FishAreaFilter.ALL,
) {
    val isFiltered: Boolean
        get() = habitat != FishHabitatFilter.ALL || area != FishAreaFilter.ALL

    fun withHabitat(next: FishHabitatFilter): FishLocationFilter = when {
        next == FishHabitatFilter.UNCLASSIFIED ->
            FishLocationFilter(habitat = FishHabitatFilter.UNCLASSIFIED, area = FishAreaFilter.ALL)
        area == FishAreaFilter.UNCLASSIFIED ->
            FishLocationFilter(habitat = next, area = FishAreaFilter.ALL)
        else -> copy(habitat = next)
    }

    fun withArea(next: FishAreaFilter): FishLocationFilter = when {
        next == FishAreaFilter.UNCLASSIFIED ->
            FishLocationFilter(habitat = FishHabitatFilter.ALL, area = FishAreaFilter.UNCLASSIFIED)
        habitat == FishHabitatFilter.UNCLASSIFIED ->
            FishLocationFilter(habitat = FishHabitatFilter.ALL, area = next)
        else -> copy(area = next)
    }

    companion object {
        val DEFAULT = FishLocationFilter()
    }
}

/** 单种鱼类的出没地与地区元数据。 */
data class FishSpeciesHabitatInfo(
    val speciesId: String? = null,
    val canonicalName: String? = null,
    val classified: Boolean = false,
    val habitats: Set<FishHabitatKey> = emptySet(),
    val areas: Set<FishAreaKey> = emptySet(),
    val where: String = "",
) {
    companion object {
        val UNCLASSIFIED = FishSpeciesHabitatInfo()
    }
}

/** 当前水域筛选范围下的鱼种与条数稀有度分布汇总。 */
data class WaterSpeciesRaritySummary(
    val speciesCount: Int = 0,
    val totalCatches: Int = 0,
    val normalSpecies: Int = 0,
    val purpleSpecies: Int = 0,
    val goldSpecies: Int = 0,
    val unknownSpecies: Int = 0,
    val radiantSpecies: Int = 0,
    val unclassifiedSpecies: Int = 0,
    val normalCatches: Int = 0,
    val purpleCatches: Int = 0,
    val goldCatches: Int = 0,
    val unknownCatches: Int = 0,
    val radiantCatches: Int = 0,
) {
    val normalSharePct: Double get() = calcSharePct(normalCatches, totalCatches)
    val purpleSharePct: Double get() = calcSharePct(purpleCatches, totalCatches)
    val goldSharePct: Double get() = calcSharePct(goldCatches, totalCatches)
    val unknownSharePct: Double get() = calcSharePct(unknownCatches, totalCatches)
}

/** 水域筛选并重算占比后的排行榜结果。 */
data class FilteredWaterRankingResult(
    val items: List<SpeciesStatItem>,
    val summary: WaterSpeciesRaritySummary,
    val unclassifiedInSource: Int,
)

/**
 * 钓鱼统计出没地 / 地区 O(1) 索引与水域稀有度聚合器（对应上游 #1270）。
 * 不改动钓鱼统计账本存储结构，直接基于 `HarvestCatalog` 鱼类目录构建查询索引。
 */
class FishingSpeciesHabitatIndex(
    catalog: HarvestCatalog,
) {
    private val byLookupKey: Map<String, Pair<HarvestSpeciesSpec, FishSpeciesHabitatInfo>>

    init {
        val map = LinkedHashMap<String, Pair<HarvestSpeciesSpec, FishSpeciesHabitatInfo>>(512)
        val fishSpecies = catalog.speciesByKind(HarvestKind.FISH)
        for (sp in fishSpecies) {
            val habitats = parseHabitats(sp.habitat)
            val areas = FishAreaKey.fromCatalogWhere(sp.where)
            val classified = habitats.isNotEmpty() || areas.isNotEmpty()
            val info = FishSpeciesHabitatInfo(
                speciesId = sp.id,
                canonicalName = sp.name,
                classified = classified,
                habitats = habitats,
                areas = areas,
                where = sp.where,
            )
            val entry = sp to info
            registerKey(map, sp.name, entry)
            registerKey(map, FishRarityCatalog.normalizeFishName(sp.name), entry)
            if (sp.nameTw.isNotBlank()) registerKey(map, sp.nameTw, entry)
            if (sp.nameEn.isNotBlank()) registerKey(map, sp.nameEn, entry)
            for (alias in sp.aliases) {
                registerKey(map, alias, entry)
            }
        }
        // 补充 OCR / 两岸译名差异别名映射（仅指向目录内已有鱼种）
        for ((variant, target) in EXTRA_FISH_ALIASES) {
            val resolved = map[normalizeLookupKey(target)]
                ?: map[normalizeLookupKey(FishRarityCatalog.normalizeFishName(target))]
            if (resolved != null) {
                registerKey(map, variant, resolved)
            }
        }
        byLookupKey = map
    }

    fun lookupSpecies(rawName: String?): HarvestSpeciesSpec? = resolveEntry(rawName)?.first

    fun getHabitatInfo(rawName: String?): FishSpeciesHabitatInfo =
        resolveEntry(rawName)?.second ?: FishSpeciesHabitatInfo.UNCLASSIFIED

    fun matchesHabitat(rawName: String?, filter: FishHabitatFilter): Boolean {
        if (filter == FishHabitatFilter.ALL) return true
        val info = getHabitatInfo(rawName)
        return when (filter) {
            FishHabitatFilter.ALL -> true
            FishHabitatFilter.UNCLASSIFIED -> !info.classified
            FishHabitatFilter.FRESHWATER ->
                info.classified && info.habitats.any { it in FishHabitatKey.FRESHWATER }
            FishHabitatFilter.RIVER -> FishHabitatKey.RIVER in info.habitats
            FishHabitatFilter.SEA -> FishHabitatKey.SEA in info.habitats
            FishHabitatFilter.LOWLAKE -> FishHabitatKey.LOWLAKE in info.habitats
            FishHabitatFilter.HIGHLAKE -> FishHabitatKey.HIGHLAKE in info.habitats
            FishHabitatFilter.WATERFALL -> FishHabitatKey.WATERFALL in info.habitats
        }
    }

    fun matchesArea(rawName: String?, filter: FishAreaFilter): Boolean {
        if (filter == FishAreaFilter.ALL) return true
        val info = getHabitatInfo(rawName)
        return when (filter) {
            FishAreaFilter.ALL -> true
            FishAreaFilter.UNCLASSIFIED -> !info.classified
            FishAreaFilter.HEXIA -> FishAreaKey.HEXIA in info.areas
            FishAreaFilter.TAFA -> FishAreaKey.TAFA in info.areas
            FishAreaFilter.STARSEA -> FishAreaKey.STARSEA in info.areas
            FishAreaFilter.SNOW -> FishAreaKey.SNOW in info.areas
        }
    }

    fun matchesLocation(rawName: String?, filter: FishLocationFilter): Boolean {
        if (!filter.isFiltered) return true
        if (filter.habitat == FishHabitatFilter.UNCLASSIFIED ||
            filter.area == FishAreaFilter.UNCLASSIFIED
        ) {
            return !getHabitatInfo(rawName).classified
        }
        return matchesHabitat(rawName, filter.habitat) && matchesArea(rawName, filter.area)
    }

    fun countUnclassifiedSpecies(items: Iterable<SpeciesStatItem>): Int =
        items.count { it.count > 0 && !getHabitatInfo(it.name).classified }

    fun summarizeWaterRarity(items: Iterable<SpeciesStatItem>): WaterSpeciesRaritySummary {
        var speciesCount = 0
        var totalCatches = 0
        var normalSpecies = 0
        var purpleSpecies = 0
        var goldSpecies = 0
        var unknownSpecies = 0
        var radiantSpecies = 0
        var unclassifiedSpecies = 0
        var normalCatches = 0
        var purpleCatches = 0
        var goldCatches = 0
        var unknownCatches = 0
        var radiantCatches = 0

        for (item in items) {
            if (item.count <= 0) continue
            speciesCount += 1
            totalCatches += item.count
            val info = getHabitatInfo(item.name)
            if (!info.classified) unclassifiedSpecies += 1
            if (item.radiantCount > 0) {
                radiantSpecies += 1
                radiantCatches += item.radiantCount
            }
            val effectiveRarity = FishRarityCatalog.resolveRarity(
                name = info.canonicalName ?: item.name,
                observedHint = item.rarity.wire,
            )
            when (effectiveRarity) {
                FishRarity.GOLD -> {
                    goldSpecies += 1
                    goldCatches += item.count
                }
                FishRarity.PURPLE -> {
                    purpleSpecies += 1
                    purpleCatches += item.count
                }
                FishRarity.NORMAL -> {
                    normalSpecies += 1
                    normalCatches += item.count
                }
                FishRarity.UNKNOWN -> {
                    unknownSpecies += 1
                    unknownCatches += item.count
                }
            }
        }

        return WaterSpeciesRaritySummary(
            speciesCount = speciesCount,
            totalCatches = totalCatches,
            normalSpecies = normalSpecies,
            purpleSpecies = purpleSpecies,
            goldSpecies = goldSpecies,
            unknownSpecies = unknownSpecies,
            radiantSpecies = radiantSpecies,
            unclassifiedSpecies = unclassifiedSpecies,
            normalCatches = normalCatches,
            purpleCatches = purpleCatches,
            goldCatches = goldCatches,
            unknownCatches = unknownCatches,
            radiantCatches = radiantCatches,
        )
    }

    fun filterAndRecalculateRanking(
        items: List<SpeciesStatItem>,
        filter: FishLocationFilter,
    ): FilteredWaterRankingResult {
        val positiveSource = items.filter { it.count > 0 }
        val unclassifiedInSource = countUnclassifiedSpecies(positiveSource)
        val matched = if (!filter.isFiltered) {
            positiveSource
        } else {
            positiveSource.filter { matchesLocation(it.name, filter) }
        }
        val totalMatchedCatches = matched.sumOf { it.count }
        val recalculated = matched
            .sortedWith(
                compareByDescending<SpeciesStatItem> { it.count }
                    .thenBy { it.rarity.sortRank }
                    .thenBy { it.name },
            )
            .map { item ->
                item.copy(sharePct = calcSharePct(item.count, totalMatchedCatches))
            }
        val summary = summarizeWaterRarity(recalculated)
        return FilteredWaterRankingResult(
            items = recalculated,
            summary = summary,
            unclassifiedInSource = unclassifiedInSource,
        )
    }

    private fun resolveEntry(rawName: String?): Pair<HarvestSpeciesSpec, FishSpeciesHabitatInfo>? {
        val trimmed = rawName?.trim().orEmpty()
        if (trimmed.isEmpty()) return null
        val stripped = stripRadiantPrefix(trimmed)

        byLookupKey[normalizeLookupKey(stripped)]?.let { return it }

        val fishNorm = FishRarityCatalog.normalizeFishName(stripped)
        if (fishNorm.isNotEmpty()) {
            byLookupKey[normalizeLookupKey(fishNorm)]?.let { return it }
            EXTRA_FISH_ALIASES[fishNorm]?.let { aliasTarget ->
                byLookupKey[normalizeLookupKey(aliasTarget)]?.let { return it }
            }
        }

        val simp = ZhTextNormalizer.toSimplified(stripped)
        if (simp.isNotEmpty()) {
            byLookupKey[normalizeLookupKey(simp)]?.let { return it }
            val simpFishNorm = FishRarityCatalog.normalizeFishName(simp)
            byLookupKey[normalizeLookupKey(simpFishNorm)]?.let { return it }
            EXTRA_FISH_ALIASES[simpFishNorm]?.let { aliasTarget ->
                byLookupKey[normalizeLookupKey(aliasTarget)]?.let { return it }
            }
        }

        return null
    }

    companion object {
        private val RADIANT_PREFIX_REGEX = Regex(
            pattern = "^(?:焕彩|煥彩|radiant)[\\s·・_\\-]+|^(?:焕彩|煥彩)",
            option = RegexOption.IGNORE_CASE,
        )

        private val EXTRA_FISH_ALIASES: Map<String, String> = mapOf(
            "黄金突额隆头鱼" to "金黄突额隆头鱼",
            "金黄突额隆头鱼" to "黄金突额隆头鱼",
            "虎河豚" to "虎河鲀",
            "赤红" to "赤魟",
            "彩石螃皱" to "彩石鳑鲏",
            "玫瑰斑馬魚" to "玫瑰鿕",
            "玫瑰斑马鱼" to "玫瑰鿕",
            "日光燈魚" to "红绿灯鱼",
            "日光灯鱼" to "红绿灯鱼",
            "黑雷龍魚" to "暗雷龙",
            "黑雷龙鱼" to "暗雷龙",
            "彩虹鱵" to "彩虹鱥",
            "彩虹鱼" to "彩虹鱥",
        )

        @Volatile
        private var cachedAssetIndex: FishingSpeciesHabitatIndex? = null

        fun loadFromAssets(context: Context): FishingSpeciesHabitatIndex {
            cachedAssetIndex?.let { return it }
            val index = FishingSpeciesHabitatIndex(HarvestCatalog.fromAssets(context))
            cachedAssetIndex = index
            return index
        }

        internal fun stripRadiantPrefix(raw: String): String =
            raw.trim().replace(RADIANT_PREFIX_REGEX, "").trim()

        private fun normalizeLookupKey(raw: String): String {
            val cleaned = stripRadiantPrefix(raw)
            if (cleaned.isEmpty()) return ""
            return HarvestCatalog.normalizeLookupText(cleaned)
        }

        private fun parseHabitats(raw: String): Set<FishHabitatKey> {
            if (raw.isBlank()) return emptySet()
            return raw.split(',', '/', '|', ' ')
                .mapNotNull { FishHabitatKey.fromWire(it) }
                .toSet()
        }

        private fun registerKey(
            map: MutableMap<String, Pair<HarvestSpeciesSpec, FishSpeciesHabitatInfo>>,
            rawKey: String,
            entry: Pair<HarvestSpeciesSpec, FishSpeciesHabitatInfo>,
        ) {
            val k = normalizeLookupKey(rawKey)
            if (k.isNotEmpty()) map.putIfAbsent(k, entry)
        }
    }
}
