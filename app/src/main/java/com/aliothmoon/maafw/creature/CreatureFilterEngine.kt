package com.aliothmoon.maafw.creature

import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.living.StarseaIslet
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookGroup
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.util.PinyinSearch
import java.util.Locale
import kotlin.math.roundToInt

/** 生物出没大区筛选。 */
enum class CreatureAreaFilter(val wire: String) {
    ALL("all"),
    HEXIA("hexia"),
    TAFA("tafa"),
    STARSEA("starsea"),
}

/** 星海生物子区筛选范围。 */
enum class CreatureStarseaScope(val wire: String) {
    ANY("any"),
    STARSEA_HEXIA("starsea-hexia"),
    STARSEA_TAFA("starsea-tafa"),
    STARSEA_SNOW("starsea-snow"),
    STARSEA_GENERAL("starsea"),
}

/**
 * 出没条件匹配模式：
 * - [POOL]：可遇模式（如选「白天」时匹配全天 + 白天限定，即「白天可遇」）；
 * - [EXCLUSIVE]：限定模式（如选「白天」时仅匹配白天限定，即「白天限定」）。
 */
enum class CreatureMatchMode(val wire: String) {
    POOL("pool"),
    EXCLUSIVE("exclusive"),
}

/** 支持排除筛选的环境条件维度。 */
enum class CreatureConditionDimension(val wire: String) {
    SEASON("season"),
    TIME("time"),
    WEATHER("weather"),
}

/** 生物图鉴列表排序方式。 */
enum class CreatureSortMode {
    DEFAULT,
    MISSING_FIRST,
    HABITAT,
    RARITY_DESC,
    PRICE_DESC,
}

/** 多位友邻送礼组合语义：任一命中 / 同时命中。 */
enum class MultiNeighborCombinator {
    ANY,
    ALL,
}

/**
 * 单个友邻的送礼筛选条件（对齐上游 PR #1897）：
 * - [includeReactions]：同一人的正选反应命中任意一种即可；
 * - [excludeReactions]：反选始终生效（命中任一反选反应即淘汰）。
 */
data class NeighborGiftCriterion(
    val neighborId: String,
    val includeReactions: Set<GiftReaction> = emptySet(),
    val excludeReactions: Set<GiftReaction> = emptySet(),
) {
    val isActive: Boolean
        get() = includeReactions.isNotEmpty() || excludeReactions.isNotEmpty()
}

/** 多位友邻送礼组合筛选器。 */
data class MultiNeighborGiftFilter(
    val criteria: List<NeighborGiftCriterion> = emptyList(),
    val combinator: MultiNeighborCombinator = MultiNeighborCombinator.ANY,
) {
    val isActive: Boolean get() = criteria.any { it.isActive }

    val activeCriteria: List<NeighborGiftCriterion>
        get() = criteria.filter { it.isActive }

    fun criterionOf(neighborId: String): NeighborGiftCriterion? =
        criteria.firstOrNull { it.neighborId == neighborId }

    fun toggleReaction(
        neighborId: String,
        reaction: GiftReaction,
        exclude: Boolean = false,
    ): MultiNeighborGiftFilter {
        val current = criterionOf(neighborId) ?: NeighborGiftCriterion(neighborId)
        val updated = if (exclude) {
            if (reaction in current.excludeReactions) {
                current.copy(excludeReactions = current.excludeReactions - reaction)
            } else {
                current.copy(
                    includeReactions = current.includeReactions - reaction,
                    excludeReactions = current.excludeReactions + reaction,
                )
            }
        } else {
            if (reaction in current.includeReactions) {
                current.copy(includeReactions = current.includeReactions - reaction)
            } else {
                current.copy(
                    includeReactions = current.includeReactions + reaction,
                    excludeReactions = current.excludeReactions - reaction,
                )
            }
        }
        val nextList = criteria.filterNot { it.neighborId == neighborId } +
            listOfNotNull(updated.takeIf { it.isActive })
        return copy(criteria = nextList)
    }

    fun removeNeighbor(neighborId: String): MultiNeighborGiftFilter =
        copy(criteria = criteria.filterNot { it.neighborId == neighborId })

    companion object {
        val EMPTY: MultiNeighborGiftFilter = MultiNeighborGiftFilter()
    }
}

/** 多维排除筛选状态（季节 / 时段 / 天气）。 */
data class CreatureExcludeState(
    val seasons: Set<CreatureSeason> = emptySet(),
    val times: Set<CreatureTimeOfDay> = emptySet(),
    val weathers: Set<CreatureWeather> = emptySet(),
) {
    val totalCount: Int get() = seasons.size + times.size + weathers.size
    val isEmpty: Boolean get() = totalCount == 0

    fun countFor(dimensions: Set<CreatureConditionDimension>): Int {
        var sum = 0
        if (CreatureConditionDimension.SEASON in dimensions) sum += seasons.size
        if (CreatureConditionDimension.TIME in dimensions) sum += times.size
        if (CreatureConditionDimension.WEATHER in dimensions) sum += weathers.size
        return sum
    }

    fun fullyExcludedDimensions(
        dimensions: Set<CreatureConditionDimension> = ALL_DIMENSIONS,
    ): Set<CreatureConditionDimension> = buildSet {
        if (CreatureConditionDimension.SEASON in dimensions &&
            CreatureSeason.entries.all { it in seasons }
        ) {
            add(CreatureConditionDimension.SEASON)
        }
        if (CreatureConditionDimension.TIME in dimensions &&
            CreatureTimeOfDay.entries.all { it in times }
        ) {
            add(CreatureConditionDimension.TIME)
        }
        if (CreatureConditionDimension.WEATHER in dimensions &&
            CreatureWeather.entries.all { it in weathers }
        ) {
            add(CreatureConditionDimension.WEATHER)
        }
    }

    fun forDimensions(dimensions: Set<CreatureConditionDimension>): CreatureExcludeState = CreatureExcludeState(
        seasons = if (CreatureConditionDimension.SEASON in dimensions) seasons else emptySet(),
        times = if (CreatureConditionDimension.TIME in dimensions) times else emptySet(),
        weathers = if (CreatureConditionDimension.WEATHER in dimensions) weathers else emptySet(),
    )

    companion object {
        val EMPTY: CreatureExcludeState = CreatureExcludeState()
        val ALL_DIMENSIONS: Set<CreatureConditionDimension> = linkedSetOf(
            CreatureConditionDimension.SEASON,
            CreatureConditionDimension.TIME,
            CreatureConditionDimension.WEATHER,
        )
        val BROWSE_DIMENSIONS: Set<CreatureConditionDimension> = linkedSetOf(
            CreatureConditionDimension.TIME,
            CreatureConditionDimension.WEATHER,
        )
    }
}

/** 生物图鉴全量筛选条件快照。 */
data class CreatureFilterQuery(
    val query: String = "",
    val kinds: Set<HarvestKind> = emptySet(),
    val excludedKinds: Set<HarvestKind> = emptySet(),
    val area: CreatureAreaFilter = CreatureAreaFilter.ALL,
    val starseaScope: CreatureStarseaScope = CreatureStarseaScope.ANY,
    val starseaIsletId: String? = null,
    val habitats: Set<String> = emptySet(),
    val excludedHabitats: Set<String> = emptySet(),
    val rarities: Set<FishRarity> = emptySet(),
    val excludedRarities: Set<FishRarity> = emptySet(),
    val ranks: Set<Int> = emptySet(),
    val collectionFilter: AlbumCollectionFilter = AlbumCollectionFilter.ALL,
    val availableNowOnly: Boolean = false,
    /** 图鉴浏览默认保留当季范围（对齐上游 PR #1897）；设为 `false` 可查看全年 317 种。 */
    val currentSeasonScope: Boolean = true,
    val season: CreatureSeason? = null,
    val time: CreatureTimeOfDay? = null,
    val weather: CreatureWeather? = null,
    val matchMode: CreatureMatchMode = CreatureMatchMode.POOL,
    /** 允许分维度覆盖匹配模式（如「白天可遇」+「雪天限定」同时选中）。 */
    val seasonMatchMode: CreatureMatchMode? = null,
    val timeMatchMode: CreatureMatchMode? = null,
    val weatherMatchMode: CreatureMatchMode? = null,
    val exclusions: CreatureExcludeState = CreatureExcludeState.EMPTY,
    val neighborGiftFilter: MultiNeighborGiftFilter = MultiNeighborGiftFilter.EMPTY,
    val sortBy: CreatureSortMode = CreatureSortMode.DEFAULT,
) {
    val effectiveSeasonMatchMode: CreatureMatchMode get() = seasonMatchMode ?: matchMode
    val effectiveTimeMatchMode: CreatureMatchMode get() = timeMatchMode ?: matchMode
    val effectiveWeatherMatchMode: CreatureMatchMode get() = weatherMatchMode ?: matchMode

    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            kinds.isNotEmpty() ||
            excludedKinds.isNotEmpty() ||
            area != CreatureAreaFilter.ALL ||
            starseaScope != CreatureStarseaScope.ANY ||
            !starseaIsletId.isNullOrBlank() ||
            habitats.isNotEmpty() ||
            excludedHabitats.isNotEmpty() ||
            rarities.isNotEmpty() ||
            excludedRarities.isNotEmpty() ||
            ranks.isNotEmpty() ||
            collectionFilter != AlbumCollectionFilter.ALL ||
            availableNowOnly ||
            !currentSeasonScope ||
            season != null ||
            time != null ||
            weather != null ||
            matchMode != CreatureMatchMode.POOL ||
            seasonMatchMode != null ||
            timeMatchMode != null ||
            weatherMatchMode != null ||
            !exclusions.isEmpty ||
            neighborGiftFilter.isActive ||
            sortBy != CreatureSortMode.DEFAULT

    companion object {
        val DEFAULT: CreatureFilterQuery = CreatureFilterQuery()
    }
}

/** 当前生物出没池统计摘要。 */
data class CreaturePoolSummary(
    val totalCount: Int = 0,
    val ownedCount: Int = 0,
    val missingCount: Int = 0,
    val rareCount: Int = 0,
    val avgPrice: Int = 0,
)

/**
 * 生物关联索引（星屿反查 + 友邻送礼反应反查），在目录加载后一次性构建，筛选期 O(1) 查询。
 */
class CreatureCatalogIndex(
    val isletsByCreatureId: Map<String, List<StarseaIslet>> = emptyMap(),
    val regionsByCreatureId: Map<String, Set<String>> = emptyMap(),
    val creatureIdsByIsletId: Map<String, Set<String>> = emptyMap(),
    val giftReactionsByCreatureAndNeighbor: Map<String, Map<String, Set<GiftReaction>>> = emptyMap(),
    val creatureGiftMatchCountsByNeighbor: Map<String, Int> = emptyMap(),
    val wikiBeetleNeighbors: Set<String> = emptySet(),
) {
    fun isletsFor(creatureId: String): List<StarseaIslet> =
        isletsByCreatureId[creatureId].orEmpty()

    fun regionsFor(creatureId: String): Set<String> =
        regionsByCreatureId[creatureId].orEmpty()

    fun reactionsFor(creatureId: String, neighborId: String): Set<GiftReaction> =
        giftReactionsByCreatureAndNeighbor[creatureId]?.get(neighborId).orEmpty()

    companion object {
        val EMPTY: CreatureCatalogIndex = CreatureCatalogIndex()

        fun build(
            catalog: HarvestCatalog,
            starseaCatalog: StarseaCatalog? = null,
            neighborCatalog: NeighborGiftCatalog? = null,
        ): CreatureCatalogIndex {
            val isletsMap = LinkedHashMap<String, MutableList<StarseaIslet>>()
            val regionsMap = LinkedHashMap<String, LinkedHashSet<String>>()
            val byIsletMap = LinkedHashMap<String, LinkedHashSet<String>>()

            if (starseaCatalog != null) {
                for (islet in starseaCatalog.islets) {
                    val ids = LinkedHashSet<String>()
                    for (id in islet.creatures.fish) ids.add(id.toString())
                    for (id in islet.creatures.shore) ids.add(id.toString())
                    for (id in islet.creatures.insects) ids.add(id.toString())
                    if (ids.isEmpty()) continue
                    byIsletMap[islet.id] = ids
                    for (cid in ids) {
                        isletsMap.getOrPut(cid) { mutableListOf() }.add(islet)
                        islet.region?.takeIf { it.isNotBlank() }?.let { region ->
                            regionsMap.getOrPut(cid) { LinkedHashSet() }.add(region)
                        }
                    }
                }
            }

            val reactionsByCreature = LinkedHashMap<String, LinkedHashMap<String, LinkedHashSet<GiftReaction>>>()
            val matchCountByNeighbor = LinkedHashMap<String, Int>()
            val beetleNeighbors = LinkedHashSet<String>()

            if (neighborCatalog != null) {
                val beetleNames: Set<String> = neighborCatalog.wikiTags[CreatureDisplayFormatter.GIFT_TAG_BEETLE]
                    ?.toSet()
                    .orEmpty()
                for (neighbor in neighborCatalog.neighbors) {
                    var matchedCreatures = 0
                    val usesBeetleTag = GiftReaction.entries.any { reaction ->
                        neighbor.gifts.entriesFor(reaction).any { gift ->
                            gift.isTag && gift.cleanTagName == CreatureDisplayFormatter.GIFT_TAG_BEETLE
                        }
                    }
                    if (usesBeetleTag) beetleNeighbors.add(neighbor.id)

                    for (spec in catalog.species) {
                        val matchedReactions = LinkedHashSet<GiftReaction>()
                        for (reaction in GiftReaction.entries) {
                            val hits = neighbor.gifts.entriesFor(reaction).any { gift ->
                                if (gift.isTag) {
                                    when (gift.cleanTagName) {
                                        CreatureDisplayFormatter.GIFT_TAG_AQUATIC_CREATURE ->
                                            spec.harvestKind == HarvestKind.FISH
                                        CreatureDisplayFormatter.GIFT_TAG_SHORE_CREATURE ->
                                            spec.harvestKind == HarvestKind.SHORE
                                        CreatureDisplayFormatter.GIFT_TAG_BEETLE ->
                                            spec.name in beetleNames
                                        else -> false
                                    }
                                } else {
                                    gift.name == spec.name
                                }
                            }
                            if (hits) matchedReactions.add(reaction)
                        }
                        if (matchedReactions.isNotEmpty()) {
                            matchedCreatures += 1
                            reactionsByCreature
                                .getOrPut(spec.id) { LinkedHashMap() }[neighbor.id] = matchedReactions
                        }
                    }
                    matchCountByNeighbor[neighbor.id] = matchedCreatures
                }
            }

            return CreatureCatalogIndex(
                isletsByCreatureId = isletsMap,
                regionsByCreatureId = regionsMap,
                creatureIdsByIsletId = byIsletMap,
                giftReactionsByCreatureAndNeighbor = reactionsByCreature,
                creatureGiftMatchCountsByNeighbor = matchCountByNeighbor,
                wikiBeetleNeighbors = beetleNeighbors,
            )
        }
    }
}

/**
 * 生物图鉴全量筛选、排序与分组引擎（纯 Kotlin，无 Android UI 依赖）。
 */
object CreatureFilterEngine {

    /** 14 种栖息地的标准展示与排序次序（对齐上游 `handbookCreatures.ts`）。 */
    val HABITAT_ORDER: List<String> = listOf(
        "sea",
        "river",
        "highlake",
        "lowlake",
        "waterfall",
        "intertidal",
        "air",
        "trees",
        "meadow",
        "flowers",
        "bushland",
        "ore",
        "crop",
        "cliff",
    )

    private val HABITAT_RANK_MAP: Map<String, Int> =
        HABITAT_ORDER.withIndex().associate { (index, value) -> value to index }

    /** 游戏图鉴 27 套官方顺序（对齐上游 `creatureAlbum.ts` 与 `AlbumProgressStore`）。 */
    private val ALBUM_SET_ORDER: Map<HarvestKind, List<String>> = mapOf(
        HarvestKind.FISH to listOf(
            "94026", "94027", "94007", "94004", "94009", "94003", "94001", "94005", "94006", "94010", "94011",
        ),
        HarvestKind.INSECT to listOf(
            "94028", "94022", "94024", "94023", "94020", "94018", "94019", "94021", "94025",
        ),
        HarvestKind.SHORE to listOf(
            "94029", "94016", "94014", "94012", "94013", "94015", "94017",
        ),
    )

    fun habitatRank(habitat: String): Int =
        HABITAT_RANK_MAP[habitat.trim().lowercase(Locale.ROOT)] ?: HABITAT_ORDER.size

    fun sortHabitats(values: Iterable<String>): List<String> =
        values.asSequence()
            .map { it.trim().lowercase(Locale.ROOT) }
            .filter { it.isNotEmpty() }
            .distinct()
            .sortedWith(compareBy<String> { habitatRank(it) }.thenBy { it })
            .toList()

    fun habitatsForKinds(
        catalog: HarvestCatalog,
        kinds: Set<HarvestKind> = emptySet(),
        excludedKinds: Set<HarvestKind> = emptySet(),
    ): List<String> = sortHabitats(
        catalog.species
            .asSequence()
            .filter { spec ->
                val kind = spec.harvestKind
                kind !in excludedKinds && (kinds.isEmpty() || kind in kinds)
            }
            .map { it.habitat }
            .asIterable(),
    )

    fun isInArea(
        spec: HarvestSpeciesSpec,
        area: CreatureAreaFilter,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): Boolean {
        val where = spec.where.trim().lowercase(Locale.ROOT)
        return when (area) {
            CreatureAreaFilter.ALL -> true
            CreatureAreaFilter.STARSEA -> where.startsWith("starsea") || index.regionsFor(spec.id).isNotEmpty()
            CreatureAreaFilter.HEXIA -> where == "home" || where == "hexia"
            CreatureAreaFilter.TAFA -> where == "home" || where == "tafa"
        }
    }

    fun areaForCreature(
        spec: HarvestSpeciesSpec,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): CreatureAreaFilter = listOf(
        CreatureAreaFilter.HEXIA,
        CreatureAreaFilter.TAFA,
        CreatureAreaFilter.STARSEA,
    ).firstOrNull { isInArea(spec, it, index) } ?: CreatureAreaFilter.ALL

    fun matchesStarseaScope(
        spec: HarvestSpeciesSpec,
        scope: CreatureStarseaScope,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): Boolean {
        val where = spec.where.trim().lowercase(Locale.ROOT)
        val regions = index.regionsFor(spec.id)
        return when (scope) {
            CreatureStarseaScope.ANY -> true
            CreatureStarseaScope.STARSEA_HEXIA -> where == "starsea-hexia" || "hexia-h83" in regions
            CreatureStarseaScope.STARSEA_TAFA -> where == "starsea-tafa" || "taffeh-t31" in regions
            CreatureStarseaScope.STARSEA_SNOW -> where == "starsea-snow" || "hexia-h84" in regions
            CreatureStarseaScope.STARSEA_GENERAL -> where == "starsea"
        }
    }

    fun matchesSeason(
        spec: HarvestSpeciesSpec,
        season: CreatureSeason?,
        matchMode: CreatureMatchMode = CreatureMatchMode.POOL,
        excludedSeasons: Set<CreatureSeason> = emptySet(),
    ): Boolean {
        val allowed = resolveAllowedValues(season, excludedSeasons, CreatureSeason.entries)
        if (allowed.isEmpty()) return false
        val specSeasons = spec.seasons.mapNotNull(CreatureSeason::fromWire)
        if (season != null) {
            return if (matchMode == CreatureMatchMode.EXCLUSIVE) {
                season in specSeasons
            } else {
                specSeasons.isEmpty() || season in specSeasons
            }
        }
        if (allowed.size == CreatureSeason.entries.size) return true
        if (specSeasons.isEmpty()) return true
        return specSeasons.any { it in allowed }
    }

    /**
     * 匹配出没时段，严格区分「白天可遇」([CreatureMatchMode.POOL]) 与「白天限定」([CreatureMatchMode.EXCLUSIVE])。
     */
    fun matchesTime(
        spec: HarvestSpeciesSpec,
        time: CreatureTimeOfDay?,
        matchMode: CreatureMatchMode = CreatureMatchMode.POOL,
        excludedTimes: Set<CreatureTimeOfDay> = emptySet(),
    ): Boolean {
        val allowed = resolveAllowedValues(time, excludedTimes, CreatureTimeOfDay.entries)
        if (allowed.isEmpty()) return false
        val specTime = CreatureTimeOfDay.fromWire(spec.time)
        if (time != null) {
            return if (matchMode == CreatureMatchMode.EXCLUSIVE) {
                specTime == time
            } else {
                specTime == null || specTime == time
            }
        }
        if (allowed.size == CreatureTimeOfDay.entries.size) return true
        if (specTime == null) return true
        return specTime in allowed
    }

    /**
     * 匹配出没天气：
     * - 选中 `CLEAR` 时匹配全天气 + 晴天（游戏中晴天不存在独占生物）；
     * - 选中 `RAIN` / `SNOW` 时，[CreatureMatchMode.POOL] 匹配全天气 + 限定天气，
     *   [CreatureMatchMode.EXCLUSIVE] 仅匹配对应限定天气。
     */
    fun matchesWeather(
        spec: HarvestSpeciesSpec,
        weather: CreatureWeather?,
        matchMode: CreatureMatchMode = CreatureMatchMode.POOL,
        excludedWeathers: Set<CreatureWeather> = emptySet(),
    ): Boolean {
        val allowed = resolveAllowedValues(weather, excludedWeathers, CreatureWeather.entries)
        if (allowed.isEmpty()) return false
        val specWeather = CreatureWeather.fromWire(spec.weather)
        if (weather != null) {
            if (weather == CreatureWeather.CLEAR) {
                return specWeather == null || specWeather == CreatureWeather.CLEAR
            }
            return if (matchMode == CreatureMatchMode.EXCLUSIVE) {
                specWeather == weather
            } else {
                specWeather == null || specWeather == weather
            }
        }
        if (allowed.size == CreatureWeather.entries.size) return true
        if (specWeather == null) return true
        return specWeather in allowed
    }

    /** 判断生物在指定季节是否可遇（自动遵守冬季不下雨规则）。 */
    fun isAvailableInSeason(
        spec: HarvestSpeciesSpec,
        season: CreatureSeason,
    ): Boolean {
        if (!matchesSeason(spec, season, CreatureMatchMode.POOL)) return false
        val specWeather = CreatureWeather.fromWire(spec.weather)
        return !(season == CreatureSeason.WINTER && specWeather == CreatureWeather.RAIN)
    }

    /** 判断生物在给定游戏时钟（实时或模拟）下当前是否可捕捉。 */
    fun isCatchableAt(
        spec: HarvestSpeciesSpec,
        clock: GameClockSnapshot,
    ): Boolean {
        if (!isAvailableInSeason(spec, clock.effectiveSeason)) return false
        if (!matchesTime(spec, clock.effectiveTimeOfDay, CreatureMatchMode.POOL)) return false
        val weather = clock.effectiveWeather ?: return true
        if (GameClockEngine.isWeatherImpossibleInSeason(clock.effectiveSeason, weather)) {
            return false
        }
        return matchesWeather(spec, weather, CreatureMatchMode.POOL)
    }

    /**
     * 多位友邻送礼反查（PR #1897）：
     * - 反选始终生效：只要该生物命中任一友邻的 `excludeReactions`，立即淘汰；
     * - 同一位友邻的正选反应命中一种即可；
     * - 多位正选友邻按 [MultiNeighborCombinator.ANY] 或 [MultiNeighborCombinator.ALL] 组合。
     */
    fun matchesNeighborGiftFilter(
        spec: HarvestSpeciesSpec,
        filter: MultiNeighborGiftFilter,
        index: CreatureCatalogIndex,
    ): Boolean {
        val active = filter.activeCriteria
        if (active.isEmpty()) return true
        for (criterion in active) {
            if (criterion.excludeReactions.isEmpty()) continue
            val reactions = index.reactionsFor(spec.id, criterion.neighborId)
            if (reactions.any { it in criterion.excludeReactions }) return false
        }
        val positiveCriteria = active.filter { it.includeReactions.isNotEmpty() }
        if (positiveCriteria.isEmpty()) return true
        return when (filter.combinator) {
            MultiNeighborCombinator.ANY -> positiveCriteria.any { criterion ->
                val reactions = index.reactionsFor(spec.id, criterion.neighborId)
                reactions.any { it in criterion.includeReactions }
            }
            MultiNeighborCombinator.ALL -> positiveCriteria.all { criterion ->
                val reactions = index.reactionsFor(spec.id, criterion.neighborId)
                reactions.any { it in criterion.includeReactions }
            }
        }
    }

    /** 全局拼音与多语言关键词检索（支持中文全名、繁/英文名、别名、全拼、首字母与中拼混输）。 */
    fun matchesSearchQuery(
        spec: HarvestSpeciesSpec,
        query: String,
    ): Boolean {
        val trimmed = query.trim()
        if (trimmed.isEmpty()) return true
        val candidates = ArrayList<String>(6 + spec.aliases.size + spec.sources.size)
        candidates.add(spec.name)
        if (spec.nameTw.isNotBlank()) candidates.add(spec.nameTw)
        if (spec.nameEn.isNotBlank()) candidates.add(spec.nameEn)
        candidates.add(spec.id)
        if (spec.habitat.isNotBlank()) candidates.add(spec.habitat)
        if (spec.where.isNotBlank()) candidates.add(spec.where)
        candidates.addAll(spec.aliases)
        candidates.addAll(spec.sources)
        return PinyinSearch.matchesAllTokens(trimmed, *candidates.toTypedArray())
    }

    /** 正向选择条件时自动从同维度排除集中移除冲突项。 */
    fun selectSeasonCondition(query: CreatureFilterQuery, season: CreatureSeason?): CreatureFilterQuery =
        query.copy(
            season = season,
            exclusions = if (season != null) {
                query.exclusions.copy(seasons = query.exclusions.seasons - season)
            } else {
                query.exclusions
            },
        )

    fun selectTimeCondition(query: CreatureFilterQuery, time: CreatureTimeOfDay?): CreatureFilterQuery =
        query.copy(
            time = time,
            exclusions = if (time != null) {
                query.exclusions.copy(times = query.exclusions.times - time)
            } else {
                query.exclusions
            },
        )

    fun selectWeatherCondition(query: CreatureFilterQuery, weather: CreatureWeather?): CreatureFilterQuery =
        query.copy(
            weather = weather,
            exclusions = if (weather != null) {
                query.exclusions.copy(weathers = query.exclusions.weathers - weather)
            } else {
                query.exclusions
            },
        )

    /** 切换排除条件时，若与正向选择冲突则自动清空该维度的正向选择。 */
    fun toggleExcludeSeason(query: CreatureFilterQuery, season: CreatureSeason): CreatureFilterQuery {
        val adding = season !in query.exclusions.seasons
        val nextSet = if (adding) query.exclusions.seasons + season else query.exclusions.seasons - season
        return query.copy(
            season = if (adding && query.season == season) null else query.season,
            exclusions = query.exclusions.copy(seasons = nextSet),
        )
    }

    fun toggleExcludeTime(query: CreatureFilterQuery, time: CreatureTimeOfDay): CreatureFilterQuery {
        val adding = time !in query.exclusions.times
        val nextSet = if (adding) query.exclusions.times + time else query.exclusions.times - time
        return query.copy(
            time = if (adding && query.time == time) null else query.time,
            exclusions = query.exclusions.copy(times = nextSet),
        )
    }

    fun toggleExcludeWeather(query: CreatureFilterQuery, weather: CreatureWeather): CreatureFilterQuery {
        val adding = weather !in query.exclusions.weathers
        val nextSet = if (adding) query.exclusions.weathers + weather else query.exclusions.weathers - weather
        return query.copy(
            weather = if (adding && query.weather == weather) null else query.weather,
            exclusions = query.exclusions.copy(weathers = nextSet),
        )
    }

    /** 执行全量生物筛选与排序。 */
    fun filter(
        catalog: HarvestCatalog,
        query: CreatureFilterQuery,
        collectedIds: Set<String> = emptySet(),
        clock: GameClockSnapshot? = null,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): List<HarvestSpeciesSpec> {
        val isletIds = if (query.area == CreatureAreaFilter.STARSEA && !query.starseaIsletId.isNullOrBlank()) {
            index.creatureIdsByIsletId[query.starseaIsletId] ?: emptySet()
        } else {
            null
        }

        val effectiveSeason = query.season
        val effectiveTime = when {
            query.availableNowOnly && clock != null -> clock.effectiveTimeOfDay
            else -> query.time
        }
        val effectiveTimeMode = when {
            query.availableNowOnly && clock != null -> CreatureMatchMode.POOL
            else -> query.effectiveTimeMatchMode
        }
        val effectiveWeather = when {
            query.availableNowOnly && clock?.effectiveWeather != null -> clock.effectiveWeather
            else -> query.weather
        }
        val effectiveWeatherMode = when {
            query.availableNowOnly && clock?.effectiveWeather != null -> CreatureMatchMode.POOL
            else -> query.effectiveWeatherMatchMode
        }

        val filtered = catalog.species.filter { spec ->
            val kind = spec.harvestKind
            if (kind in query.excludedKinds) return@filter false
            if (query.kinds.isNotEmpty() && kind !in query.kinds) return@filter false

            if (!isInArea(spec, query.area, index)) return@filter false
            if (query.area == CreatureAreaFilter.STARSEA) {
                if (!matchesStarseaScope(spec, query.starseaScope, index)) return@filter false
                if (isletIds != null && spec.id !in isletIds) return@filter false
            }

            val habitat = spec.habitat.trim().lowercase(Locale.ROOT)
            if (habitat in query.excludedHabitats) return@filter false
            if (query.habitats.isNotEmpty() && habitat !in query.habitats) return@filter false

            val rarity = FishRarity.fromWire(spec.rarity)
            if (rarity in query.excludedRarities) return@filter false
            if (query.rarities.isNotEmpty() && rarity !in query.rarities) return@filter false

            if (query.ranks.isNotEmpty() && spec.rank !in query.ranks) return@filter false

            val isCollected = spec.id in collectedIds
            val matchesCollection = when (query.collectionFilter) {
                AlbumCollectionFilter.ALL -> true
                AlbumCollectionFilter.COLLECTED -> isCollected
                AlbumCollectionFilter.UNCOLLECTED -> !isCollected
            }
            if (!matchesCollection) return@filter false

            // 当季范围限定（图鉴浏览默认开启；显式选择了其它具体季节时不与当季范围冲突）
            if (query.availableNowOnly && clock != null) {
                if (!isCatchableAt(spec, clock)) return@filter false
            } else if (query.currentSeasonScope && effectiveSeason == null && clock != null) {
                if (!isAvailableInSeason(spec, clock.effectiveSeason)) return@filter false
            }

            if (!matchesSeason(spec, effectiveSeason, query.effectiveSeasonMatchMode, query.exclusions.seasons)) {
                return@filter false
            }
            if (!matchesTime(spec, effectiveTime, effectiveTimeMode, query.exclusions.times)) {
                return@filter false
            }
            if (!matchesWeather(spec, effectiveWeather, effectiveWeatherMode, query.exclusions.weathers)) {
                return@filter false
            }

            if (!matchesNeighborGiftFilter(spec, query.neighborGiftFilter, index)) return@filter false
            if (!matchesSearchQuery(spec, query.query)) return@filter false

            true
        }

        return sortSpecies(filtered, query.sortBy, collectedIds)
    }

    fun sortSpecies(
        species: List<HarvestSpeciesSpec>,
        sortBy: CreatureSortMode,
        collectedIds: Set<String> = emptySet(),
    ): List<HarvestSpeciesSpec> = when (sortBy) {
        CreatureSortMode.DEFAULT -> species
        CreatureSortMode.MISSING_FIRST -> species.sortedWith(
            compareBy<HarvestSpeciesSpec> { if (it.id in collectedIds) 1 else 0 }
                .thenByDescending { it.rank }
                .thenBy { FishRarity.fromWire(it.rarity).sortRank }
                .thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE },
        )
        CreatureSortMode.HABITAT -> species.sortedWith(
            compareBy<HarvestSpeciesSpec> { habitatRank(it.habitat) }
                .thenBy { it.harvestKind.ordinal }
                .thenByDescending { it.rank }
                .thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE },
        )
        CreatureSortMode.RARITY_DESC -> species.sortedWith(
            compareBy<HarvestSpeciesSpec> { FishRarity.fromWire(it.rarity).sortRank }
                .thenByDescending { it.rank }
                .thenByDescending { it.price ?: -1 }
                .thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE },
        )
        CreatureSortMode.PRICE_DESC -> species.sortedWith(
            compareByDescending<HarvestSpeciesSpec> { it.price ?: -1 }
                .thenByDescending { it.rank }
                .thenBy { FishRarity.fromWire(it.rarity).sortRank }
                .thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE },
        )
    }

    fun summarize(
        species: List<HarvestSpeciesSpec>,
        collectedIds: Set<String>,
    ): CreaturePoolSummary {
        if (species.isEmpty()) return CreaturePoolSummary()
        var ownedCount = 0
        var rareCount = 0
        var priceSum = 0
        var pricedCount = 0
        for (item in species) {
            if (item.id in collectedIds) ownedCount += 1
            if (item.rank >= 3 || FishRarity.fromWire(item.rarity) == FishRarity.GOLD) rareCount += 1
            val price = item.price
            if (price != null && price > 0) {
                priceSum += price
                pricedCount += 1
            }
        }
        val avgPrice = if (pricedCount > 0) {
            (priceSum.toDouble() / pricedCount.toDouble()).roundToInt()
        } else {
            0
        }
        return CreaturePoolSummary(
            totalCount = species.size,
            ownedCount = ownedCount,
            missingCount = species.size - ownedCount,
            rareCount = rareCount,
            avgPrice = avgPrice,
        )
    }

    /** 统计各区域下的匹配生物数量（用于区域切换栏角标）。 */
    fun countByArea(
        catalog: HarvestCatalog,
        query: CreatureFilterQuery,
        collectedIds: Set<String>,
        clock: GameClockSnapshot?,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): Map<CreatureAreaFilter, Int> = CreatureAreaFilter.entries.associateWith { area ->
        val areaQuery = query.copy(
            area = area,
            starseaScope = if (area == CreatureAreaFilter.STARSEA) query.starseaScope else CreatureStarseaScope.ANY,
            starseaIsletId = if (area == CreatureAreaFilter.STARSEA) query.starseaIsletId else null,
            sortBy = CreatureSortMode.DEFAULT,
        )
        filter(catalog, areaQuery, collectedIds, clock, index).size
    }

    /**
     * 按游戏图鉴 27 套官方顺序（水生 -> 陆地 -> 海岸）构建分组视图。
     * 筛选时始终保留原始 1-based 槽位编号与整套收集进度，不会因筛选结果变少而错乱编号。
     */
    fun buildAlbumGroups(
        catalog: HarvestCatalog,
        visibleSpecies: List<HarvestSpeciesSpec>,
        collectedIds: Set<String>,
    ): List<AlbumHandbookGroup> {
        if (visibleSpecies.isEmpty()) return emptyList()
        val visibleIds = visibleSpecies.mapTo(HashSet(visibleSpecies.size)) { it.id }
        val speciesBySet = catalog.species.groupBy { it.set }
        val result = ArrayList<AlbumHandbookGroup>(catalog.sets.size)

        for (kind in listOf(HarvestKind.FISH, HarvestKind.INSECT, HarvestKind.SHORE)) {
            val orderedSetIds = LinkedHashSet<String>()
            ALBUM_SET_ORDER[kind]?.let { orderedSetIds.addAll(it) }
            catalog.sets.filter { it.harvestKind == kind }.forEach { orderedSetIds.add(it.id) }

            for (setId in orderedSetIds) {
                val setSpec = catalog.setsById[setId] ?: continue
                val rawMembers = speciesBySet[setId].orEmpty()
                    .sortedWith(
                        compareBy<HarvestSpeciesSpec> {
                            if (it.slotIndex > 0) it.slotIndex else Int.MAX_VALUE
                        }.thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE }
                            .thenBy { it.id },
                    )
                if (rawMembers.isEmpty()) continue
                val fullSlots = rawMembers.mapIndexed { idx, sp ->
                    AlbumHandbookSlot(
                        species = sp,
                        slotNumber = if (sp.slotIndex > 0) sp.slotIndex else idx + 1,
                        collected = sp.id in collectedIds,
                    )
                }
                val visibleSlots = fullSlots.filter { it.species.id in visibleIds }
                if (visibleSlots.isNotEmpty()) {
                    result.add(
                        AlbumHandbookGroup(
                            set = setSpec,
                            kind = kind,
                            totalInSet = fullSlots.size,
                            collectedInSet = fullSlots.count { it.collected },
                            visibleSlots = visibleSlots,
                        ),
                    )
                }
            }
        }
        return result
    }

    private fun <T> resolveAllowedValues(
        selected: T?,
        excluded: Set<T>,
        concreteValues: List<T>,
    ): List<T> {
        val base = if (selected == null) concreteValues else listOf(selected)
        return base.filter { it !in excluded }
    }
}
