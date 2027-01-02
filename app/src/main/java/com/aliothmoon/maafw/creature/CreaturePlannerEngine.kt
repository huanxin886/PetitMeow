package com.aliothmoon.maafw.creature

import com.aliothmoon.maafw.living.StarseaIslet
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import java.util.Locale
import kotlin.math.roundToInt

/** 捕捉计划器的伴生统计范围：仅同栖息地点位，或同一区域/星屿全种类综合扫图。 */
enum class CreatureCompanionScope(val wire: String) {
    SAME_HABITAT("same-habitat"),
    ALL_KINDS("all-kinds"),
}

/** 推荐刷取方案排序策略。 */
enum class CreaturePlanSortMode(val wire: String) {
    COVERAGE("coverage"),
    MISSING("missing"),
    FOCUSED("focused"),
    RARE("rare"),
}

/** 计划器目标按地区归类次序（对齐上游 `TARGET_REGION_ORDER`）。 */
enum class PlannerTargetRegion(val wire: String) {
    HEXIA("hexia"),
    TAFA("tafa"),
    HOME("home"),
    STARSEA("starsea"),
}

/** 计划器环境条件筛选（只作用于物理游戏环境条件，不带个人收集态或友邻筛选）。 */
data class PlannerConditionFilter(
    val area: CreatureAreaFilter = CreatureAreaFilter.ALL,
    val season: CreatureSeason? = null,
    val time: CreatureTimeOfDay? = null,
    val weather: CreatureWeather? = null,
    val exclusions: CreatureExcludeState = CreatureExcludeState.EMPTY,
) {
    val isActive: Boolean
        get() = area != CreatureAreaFilter.ALL ||
            season != null ||
            time != null ||
            weather != null ||
            !exclusions.isEmpty

    companion object {
        val EMPTY: PlannerConditionFilter = PlannerConditionFilter()
    }
}

/** 按地区归组的已选捕捉目标。 */
data class PlannerTargetRegionGroup(
    val region: PlannerTargetRegion,
    val items: List<HarvestSpeciesSpec>,
)

/**
 * 一套可执行的生物刷取方案（支持区域+栖息地或具体星屿+栖息地，含伴生分析与收益评估）。
 *
 * 业务不变量：出没池 [poolIds] 始终按完整生物目录与物理环境条件推算，
 * 绝不受用户的个人收集态/搜索框/友邻送礼筛选缩小。
 */
data class CreatureFarmingPlan(
    val id: String,
    val area: CreatureAreaFilter,
    val starseaScope: CreatureStarseaScope = CreatureStarseaScope.ANY,
    val isletId: String? = null,
    val kind: HarvestKind? = null,
    val habitat: String? = null,
    val seasons: List<CreatureSeason> = emptyList(),
    val times: List<CreatureTimeOfDay> = emptyList(),
    val weathers: List<CreatureWeather> = emptyList(),
    val poolIds: List<String>,
    val coveredTargetIds: List<String>,
    val companionIds: List<String>,
    val totalCount: Int,
    val targetHitRatio: Double,
    val companionMissingCount: Int,
    val companionRareCount: Int,
    val avgPrice: Int,
)

/** 最多 3 套钉选方案的横向对比结果。 */
data class CreaturePlanComparison(
    val sharedIds: Set<String> = emptySet(),
    val uniqueIdsByPlan: Map<String, List<String>> = emptyMap(),
    val bestCoveredCount: Int = 0,
    val smallestPoolCount: Int = 0,
    val bestCompanionMissingCount: Int = 0,
    val bestCompanionRareCount: Int = 0,
    val bestAvgPrice: Int = 0,
)

/**
 * 生物捕捉计划器引擎（纯 Kotlin）：
 * - 一键导入全部未拥有或按环境条件导入未拥有目标；
 * - 同栖息地与全种类伴生分析，严格遵守「个人筛选不缩小出没池」不变量；
 * - 生成按区域/星屿组织的推荐方案，自动带出推荐星屿 ID 供星海直达跳转；
 * - 钉选最多 3 套方案横向对比，并在收集态更新后实时刷新统计。
 */
object CreaturePlannerEngine {

    const val MAX_PINNED_PLANS: Int = 3
    const val DEFAULT_MAX_PLANS: Int = 24

    fun targetRegionOf(spec: HarvestSpeciesSpec): PlannerTargetRegion {
        val where = spec.where.trim().lowercase(Locale.ROOT)
        return when {
            where == "home" -> PlannerTargetRegion.HOME
            where.startsWith("starsea") -> PlannerTargetRegion.STARSEA
            where == "tafa" -> PlannerTargetRegion.TAFA
            else -> PlannerTargetRegion.HEXIA
        }
    }

    fun groupTargetsByRegion(targets: List<HarvestSpeciesSpec>): List<PlannerTargetRegionGroup> {
        val grouped = LinkedHashMap<PlannerTargetRegion, MutableList<HarvestSpeciesSpec>>()
        for (item in targets) {
            grouped.getOrPut(targetRegionOf(item)) { mutableListOf() }.add(item)
        }
        return PlannerTargetRegion.entries.mapNotNull { region ->
            val items = grouped[region]?.takeIf { it.isNotEmpty() } ?: return@mapNotNull null
            PlannerTargetRegionGroup(region = region, items = items)
        }
    }

    fun matchesPlannerCondition(
        spec: HarvestSpeciesSpec,
        filter: PlannerConditionFilter,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): Boolean {
        if (!CreatureFilterEngine.isInArea(spec, filter.area, index)) return false
        if (filter.season != null && !CreatureFilterEngine.isAvailableInSeason(spec, filter.season)) {
            return false
        }
        if (!CreatureFilterEngine.matchesSeason(
                spec = spec,
                season = filter.season,
                matchMode = CreatureMatchMode.POOL,
                excludedSeasons = filter.exclusions.seasons,
            )
        ) {
            return false
        }
        if (!CreatureFilterEngine.matchesTime(
                spec = spec,
                time = filter.time,
                matchMode = CreatureMatchMode.POOL,
                excludedTimes = filter.exclusions.times,
            )
        ) {
            return false
        }
        if (!CreatureFilterEngine.matchesWeather(
                spec = spec,
                weather = filter.weather,
                matchMode = CreatureMatchMode.POOL,
                excludedWeathers = filter.exclusions.weathers,
            )
        ) {
            return false
        }
        return true
    }

    /** 收集全部未拥有生物 ID，或按指定物理环境条件筛选后的未拥有生物 ID。 */
    fun collectUnownedTargetIds(
        catalog: HarvestCatalog,
        collectedIds: Set<String>,
        conditionFilter: PlannerConditionFilter? = null,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): List<String> = catalog.species
        .asSequence()
        .filter { it.id !in collectedIds }
        .filter { spec ->
            conditionFilter == null || matchesPlannerCondition(spec, conditionFilter, index)
        }
        .map { it.id }
        .toList()

    fun filterTargetIdsByConditions(
        targetIds: List<String>,
        catalog: HarvestCatalog,
        conditionFilter: PlannerConditionFilter,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): List<String> = targetIds.filter { id ->
        val spec = catalog.byId[id] ?: return@filter false
        matchesPlannerCondition(spec, conditionFilter, index)
    }

    fun removeOwnedTargetIds(
        targetIds: List<String>,
        collectedIds: Set<String>,
    ): List<String> = targetIds.filter { it !in collectedIds }

    /**
     * 为当前选中的目标生物构建最优刷取与伴生方案列表。
     *
     * 为每个目标命中的物理场景（区域+栖息地，或星海星屿+栖息地；在 [CreatureCompanionScope.ALL_KINDS]
     * 下合并为整个区域或星屿）按目标重叠的季节/时段/天气聚合生成候选方案，并用完整目录计算真实出没池。
     */
    fun buildTargetPlans(
        catalog: HarvestCatalog,
        targetIds: List<String>,
        collectedIds: Set<String>,
        conditionFilter: PlannerConditionFilter = PlannerConditionFilter.EMPTY,
        companionScope: CreatureCompanionScope = CreatureCompanionScope.SAME_HABITAT,
        sortBy: CreaturePlanSortMode = CreaturePlanSortMode.COVERAGE,
        maxPlans: Int = DEFAULT_MAX_PLANS,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): List<CreatureFarmingPlan> {
        val uniqueTargets = targetIds
            .asSequence()
            .distinct()
            .mapNotNull { catalog.byId[it] }
            .filter { matchesPlannerCondition(it, conditionFilter, index) }
            .toList()
        if (uniqueTargets.isEmpty()) return emptyList()

        val targetIdSet = uniqueTargets.mapTo(LinkedHashSet(uniqueTargets.size)) { it.id }
        val candidates = LinkedHashMap<String, CandidateSite>()

        for (target in uniqueTargets) {
            val sites = sitesForTarget(target, conditionFilter.area, companionScope, index)
            for (site in sites) {
                candidates.putIfAbsent(site.key, site)
            }
        }

        val allowedSeasons = resolveAllowedSeasons(conditionFilter)
        val allowedTimes = resolveAllowedTimes(conditionFilter)
        val allowedWeathers = resolveAllowedWeathers(conditionFilter)
        if (allowedSeasons.isEmpty() || allowedTimes.isEmpty() || allowedWeathers.isEmpty()) {
            return emptyList()
        }

        val plans = ArrayList<CreatureFarmingPlan>(candidates.size)
        for (site in candidates.values) {
            val siteSpecies = poolSpeciesForSite(catalog, site, index)
            val siteTargets = siteSpecies.filter { it.id in targetIdSet }
            if (siteTargets.isEmpty()) continue

            val chosenScenario = pickBestScenarioForSite(
                siteSpecies = siteSpecies,
                siteTargets = siteTargets,
                conditionFilter = conditionFilter,
                allowedSeasons = allowedSeasons,
                allowedTimes = allowedTimes,
                allowedWeathers = allowedWeathers,
                collectedIds = collectedIds,
            ) ?: continue

            plans.add(
                assemblePlan(
                    site = site,
                    season = chosenScenario.season,
                    time = chosenScenario.time,
                    weather = chosenScenario.weather,
                    poolSpecies = chosenScenario.poolSpecies,
                    targetIdSet = targetIdSet,
                    collectedIds = collectedIds,
                ),
            )
        }

        return sortPlans(plans, sortBy).take(maxPlans.coerceAtLeast(1))
    }

    /**
     * 将图鉴浏览页当前筛选情景打包为一套可钉选对比的 [CreatureFarmingPlan]。
     * 严守不变量：出没池按物理环境条件从完整目录重新计算，忽略收集态/搜索词/友邻筛选。
     */
    fun buildPlanFromFilters(
        catalog: HarvestCatalog,
        filters: CreatureFilterQuery,
        collectedIds: Set<String>,
        targetIds: List<String> = emptyList(),
        clock: GameClockSnapshot? = null,
        index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    ): CreatureFarmingPlan {
        val effectiveSeason = filters.season ?: if (filters.currentSeasonScope) clock?.effectiveSeason else null
        val effectiveTime = if (filters.availableNowOnly && clock != null) clock.effectiveTimeOfDay else filters.time
        val effectiveWeather = if (filters.availableNowOnly && clock?.effectiveWeather != null) {
            clock.effectiveWeather
        } else {
            filters.weather
        }

        val singleKind = filters.kinds.singleOrNull()
        val singleHabitat = filters.habitats.singleOrNull()
        val isletId = filters.starseaIsletId?.takeIf { filters.area == CreatureAreaFilter.STARSEA && it.isNotBlank() }

        val physicalQuery = CreatureFilterQuery(
            area = filters.area,
            starseaScope = filters.starseaScope,
            starseaIsletId = isletId,
            kinds = filters.kinds,
            excludedKinds = filters.excludedKinds,
            habitats = filters.habitats,
            excludedHabitats = filters.excludedHabitats,
            currentSeasonScope = filters.currentSeasonScope,
            availableNowOnly = filters.availableNowOnly,
            season = effectiveSeason,
            time = effectiveTime,
            weather = effectiveWeather,
            matchMode = filters.matchMode,
            seasonMatchMode = filters.seasonMatchMode,
            timeMatchMode = filters.timeMatchMode,
            weatherMatchMode = filters.weatherMatchMode,
            exclusions = filters.exclusions,
        )
        val poolSpecies = CreatureFilterEngine.filter(
            catalog = catalog,
            query = physicalQuery,
            collectedIds = emptySet(),
            clock = clock,
            index = index,
        )

        val targetSet = targetIds.toSet()
        val seasons = listOfNotNull(effectiveSeason)
        val times = listOfNotNull(effectiveTime)
        val weathers = listOfNotNull(effectiveWeather)
        val planId = buildPlanId(
            area = filters.area,
            starseaScope = filters.starseaScope,
            isletId = isletId,
            kind = singleKind,
            habitat = singleHabitat,
            seasons = seasons,
            times = times,
            weathers = weathers,
            scopeTag = "browse",
        )
        return createPlanMetrics(
            id = planId,
            area = filters.area,
            starseaScope = filters.starseaScope,
            isletId = isletId,
            kind = singleKind,
            habitat = singleHabitat,
            seasons = seasons,
            times = times,
            weathers = weathers,
            poolSpecies = poolSpecies,
            targetIdSet = targetSet,
            collectedIds = collectedIds,
        )
    }

    /** 钉选或取消钉选方案（最多保留 [MAX_PINNED_PLANS] 套）。 */
    fun togglePinPlan(
        pinnedPlans: List<CreatureFarmingPlan>,
        plan: CreatureFarmingPlan,
        maxPinned: Int = MAX_PINNED_PLANS,
    ): List<CreatureFarmingPlan> {
        if (pinnedPlans.any { it.id == plan.id }) {
            return pinnedPlans.filterNot { it.id == plan.id }
        }
        if (pinnedPlans.size >= maxPinned) return pinnedPlans
        return pinnedPlans + plan
    }

    /** 当收集态或活跃目标列表变更时，重新刷新已钉选方案的覆盖与伴生未收集统计。 */
    fun refreshPlanOwnedStats(
        plan: CreatureFarmingPlan,
        catalog: HarvestCatalog,
        collectedIds: Set<String>,
        activeTargetIds: Collection<String>,
    ): CreatureFarmingPlan {
        val targetSet = activeTargetIds.toSet()
        val poolSpecies = plan.poolIds.mapNotNull { catalog.byId[it] }
        return createPlanMetrics(
            id = plan.id,
            area = plan.area,
            starseaScope = plan.starseaScope,
            isletId = plan.isletId,
            kind = plan.kind,
            habitat = plan.habitat,
            seasons = plan.seasons,
            times = plan.times,
            weathers = plan.weathers,
            poolSpecies = poolSpecies,
            targetIdSet = targetSet,
            collectedIds = collectedIds,
        )
    }

    /** 横向对比最多 3 套已钉选方案：提取共同覆盖池、各方案独有生物及最优指标基准。 */
    fun comparePlans(plans: List<CreatureFarmingPlan>): CreaturePlanComparison {
        if (plans.isEmpty()) return CreaturePlanComparison()
        val poolSets = plans.map { it.poolIds.toSet() }
        val sharedIds: Set<String> = if (plans.size >= 2) {
            poolSets.reduce { acc, next -> acc intersect next }
        } else {
            emptySet()
        }
        val uniqueByPlan = LinkedHashMap<String, List<String>>(plans.size)
        for ((index, plan) in plans.withIndex()) {
            val othersUnion = LinkedHashSet<String>()
            for ((otherIdx, otherSet) in poolSets.withIndex()) {
                if (otherIdx != index) othersUnion.addAll(otherSet)
            }
            uniqueByPlan[plan.id] = plan.poolIds.filter { it !in othersUnion }
        }
        return CreaturePlanComparison(
            sharedIds = sharedIds,
            uniqueIdsByPlan = uniqueByPlan,
            bestCoveredCount = plans.maxOf { it.coveredTargetIds.size },
            smallestPoolCount = plans.minOf { it.totalCount },
            bestCompanionMissingCount = plans.maxOf { it.companionMissingCount },
            bestCompanionRareCount = plans.maxOf { it.companionRareCount },
            bestAvgPrice = plans.maxOf { it.avgPrice },
        )
    }

    private data class CandidateSite(
        val key: String,
        val area: CreatureAreaFilter,
        val starseaScope: CreatureStarseaScope,
        val isletId: String?,
        val habitat: String?,
        val kind: HarvestKind?,
        val companionScope: CreatureCompanionScope,
    )

    private data class ScenarioEvaluation(
        val season: CreatureSeason?,
        val time: CreatureTimeOfDay?,
        val weather: CreatureWeather?,
        val poolSpecies: List<HarvestSpeciesSpec>,
        val coveredCount: Int,
        val hitRatio: Double,
        val companionMissing: Int,
    )

    private fun sitesForTarget(
        target: HarvestSpeciesSpec,
        areaFilter: CreatureAreaFilter,
        scope: CreatureCompanionScope,
        index: CreatureCatalogIndex,
    ): List<CandidateSite> {
        val result = ArrayList<CandidateSite>(4)
        val habitat = if (scope == CreatureCompanionScope.SAME_HABITAT) {
            target.habitat.trim().lowercase(Locale.ROOT).takeIf { it.isNotEmpty() }
        } else {
            null
        }
        val kind = if (scope == CreatureCompanionScope.SAME_HABITAT) target.harvestKind else null
        val where = target.where.trim().lowercase(Locale.ROOT)

        fun addAreaSite(area: CreatureAreaFilter) {
            if (areaFilter != CreatureAreaFilter.ALL && areaFilter != area) return
            val key = "area:${area.wire}:${scope.wire}:${habitat ?: "all"}"
            result.add(
                CandidateSite(
                    key = key,
                    area = area,
                    starseaScope = CreatureStarseaScope.ANY,
                    isletId = null,
                    habitat = habitat,
                    kind = kind,
                    companionScope = scope,
                ),
            )
        }

        when {
            where == "home" -> {
                addAreaSite(CreatureAreaFilter.HEXIA)
                addAreaSite(CreatureAreaFilter.TAFA)
            }
            where == "hexia" -> addAreaSite(CreatureAreaFilter.HEXIA)
            where == "tafa" -> addAreaSite(CreatureAreaFilter.TAFA)
        }

        if (areaFilter == CreatureAreaFilter.ALL || areaFilter == CreatureAreaFilter.STARSEA) {
            val islets: List<StarseaIslet> = index.isletsFor(target.id)
            if (islets.isNotEmpty()) {
                for (islet in islets) {
                    val scopeForIslet = when (islet.region) {
                        "hexia-h83" -> CreatureStarseaScope.STARSEA_HEXIA
                        "taffeh-t31" -> CreatureStarseaScope.STARSEA_TAFA
                        "hexia-h84" -> CreatureStarseaScope.STARSEA_SNOW
                        else -> CreatureStarseaScope.STARSEA_GENERAL
                    }
                    val key = "islet:${islet.id}:${scope.wire}:${habitat ?: "all"}"
                    result.add(
                        CandidateSite(
                            key = key,
                            area = CreatureAreaFilter.STARSEA,
                            starseaScope = scopeForIslet,
                            isletId = islet.id,
                            habitat = habitat,
                            kind = kind,
                            companionScope = scope,
                        ),
                    )
                }
            } else if (where.startsWith("starsea")) {
                val starseaScope = when (where) {
                    "starsea-hexia" -> CreatureStarseaScope.STARSEA_HEXIA
                    "starsea-tafa" -> CreatureStarseaScope.STARSEA_TAFA
                    "starsea-snow" -> CreatureStarseaScope.STARSEA_SNOW
                    else -> CreatureStarseaScope.STARSEA_GENERAL
                }
                val key = "starsea:${starseaScope.wire}:${scope.wire}:${habitat ?: "all"}"
                result.add(
                    CandidateSite(
                        key = key,
                        area = CreatureAreaFilter.STARSEA,
                        starseaScope = starseaScope,
                        isletId = null,
                        habitat = habitat,
                        kind = kind,
                        companionScope = scope,
                    ),
                )
            }
        }
        return result
    }

    private fun poolSpeciesForSite(
        catalog: HarvestCatalog,
        site: CandidateSite,
        index: CreatureCatalogIndex,
    ): List<HarvestSpeciesSpec> {
        val isletAllowed = site.isletId?.let { index.creatureIdsByIsletId[it] }
        return catalog.species.filter { spec ->
            if (isletAllowed != null) {
                if (spec.id !in isletAllowed) return@filter false
            } else {
                if (!CreatureFilterEngine.isInArea(spec, site.area, index)) return@filter false
                if (site.area == CreatureAreaFilter.STARSEA &&
                    !CreatureFilterEngine.matchesStarseaScope(spec, site.starseaScope, index)
                ) {
                    return@filter false
                }
            }
            if (site.companionScope == CreatureCompanionScope.SAME_HABITAT && site.habitat != null) {
                spec.habitat.trim().lowercase(Locale.ROOT) == site.habitat
            } else {
                true
            }
        }
    }

    private fun pickBestScenarioForSite(
        siteSpecies: List<HarvestSpeciesSpec>,
        siteTargets: List<HarvestSpeciesSpec>,
        conditionFilter: PlannerConditionFilter,
        allowedSeasons: List<CreatureSeason>,
        allowedTimes: List<CreatureTimeOfDay>,
        allowedWeathers: List<CreatureWeather>,
        collectedIds: Set<String>,
    ): ScenarioEvaluation? {
        val seasonChoices: List<CreatureSeason?> = when {
            conditionFilter.season != null -> listOf(conditionFilter.season)
            siteTargets.all { it.seasons.isEmpty() } && conditionFilter.exclusions.seasons.isEmpty() -> listOf(null)
            else -> allowedSeasons
        }
        val timeChoices: List<CreatureTimeOfDay?> = when {
            conditionFilter.time != null -> listOf(conditionFilter.time)
            siteTargets.all { CreatureTimeOfDay.fromWire(it.time) == null } &&
                conditionFilter.exclusions.times.isEmpty() -> listOf(null)
            else -> allowedTimes
        }
        val weatherChoices: List<CreatureWeather?> = when {
            conditionFilter.weather != null -> listOf(conditionFilter.weather)
            siteTargets.all { CreatureWeather.fromWire(it.weather) == null } &&
                conditionFilter.exclusions.weathers.isEmpty() -> listOf(null)
            else -> allowedWeathers
        }

        val targetIds = siteTargets.mapTo(HashSet(siteTargets.size)) { it.id }
        var best: ScenarioEvaluation? = null

        for (season in seasonChoices) {
            for (time in timeChoices) {
                for (weather in weatherChoices) {
                    if (season != null && weather != null &&
                        GameClockEngine.isWeatherImpossibleInSeason(season, weather)
                    ) {
                        continue
                    }
                    val pool = siteSpecies.filter { spec ->
                        val seasonOk = if (season != null) {
                            CreatureFilterEngine.isAvailableInSeason(spec, season)
                        } else {
                            CreatureFilterEngine.matchesSeason(
                                spec = spec,
                                season = null,
                                matchMode = CreatureMatchMode.POOL,
                                excludedSeasons = conditionFilter.exclusions.seasons,
                            )
                        }
                        if (!seasonOk) return@filter false
                        if (!CreatureFilterEngine.matchesTime(
                                spec = spec,
                                time = time,
                                matchMode = CreatureMatchMode.POOL,
                                excludedTimes = conditionFilter.exclusions.times,
                            )
                        ) {
                            return@filter false
                        }
                        CreatureFilterEngine.matchesWeather(
                            spec = spec,
                            weather = weather,
                            matchMode = CreatureMatchMode.POOL,
                            excludedWeathers = conditionFilter.exclusions.weathers,
                        )
                    }
                    if (pool.isEmpty()) continue
                    val covered = pool.count { it.id in targetIds }
                    if (covered == 0) continue
                    val hitRatio = covered.toDouble() / pool.size.toDouble()
                    val companionMissing = pool.count { it.id !in targetIds && it.id !in collectedIds }
                    val candidate = ScenarioEvaluation(
                        season = season,
                        time = time,
                        weather = weather,
                        poolSpecies = pool,
                        coveredCount = covered,
                        hitRatio = hitRatio,
                        companionMissing = companionMissing,
                    )
                    if (best == null || isBetterScenario(candidate, best)) {
                        best = candidate
                    }
                }
            }
        }
        return best
    }

    private fun isBetterScenario(a: ScenarioEvaluation, b: ScenarioEvaluation): Boolean {
        if (a.coveredCount != b.coveredCount) return a.coveredCount > b.coveredCount
        if (a.hitRatio != b.hitRatio) return a.hitRatio > b.hitRatio
        if (a.companionMissing != b.companionMissing) return a.companionMissing > b.companionMissing
        return a.poolSpecies.size < b.poolSpecies.size
    }

    private fun assemblePlan(
        site: CandidateSite,
        season: CreatureSeason?,
        time: CreatureTimeOfDay?,
        weather: CreatureWeather?,
        poolSpecies: List<HarvestSpeciesSpec>,
        targetIdSet: Set<String>,
        collectedIds: Set<String>,
    ): CreatureFarmingPlan {
        val seasons = listOfNotNull(season)
        val times = listOfNotNull(time)
        val weathers = listOfNotNull(weather)
        val id = buildPlanId(
            area = site.area,
            starseaScope = site.starseaScope,
            isletId = site.isletId,
            kind = site.kind,
            habitat = site.habitat,
            seasons = seasons,
            times = times,
            weathers = weathers,
            scopeTag = site.companionScope.wire,
        )
        return createPlanMetrics(
            id = id,
            area = site.area,
            starseaScope = site.starseaScope,
            isletId = site.isletId,
            kind = site.kind,
            habitat = site.habitat,
            seasons = seasons,
            times = times,
            weathers = weathers,
            poolSpecies = poolSpecies,
            targetIdSet = targetIdSet,
            collectedIds = collectedIds,
        )
    }

    private fun createPlanMetrics(
        id: String,
        area: CreatureAreaFilter,
        starseaScope: CreatureStarseaScope,
        isletId: String?,
        kind: HarvestKind?,
        habitat: String?,
        seasons: List<CreatureSeason>,
        times: List<CreatureTimeOfDay>,
        weathers: List<CreatureWeather>,
        poolSpecies: List<HarvestSpeciesSpec>,
        targetIdSet: Set<String>,
        collectedIds: Set<String>,
    ): CreatureFarmingPlan {
        val sortedPool = poolSpecies.sortedWith(
            compareByDescending<HarvestSpeciesSpec> { if (it.id in targetIdSet) 1 else 0 }
                .thenBy { if (it.id in collectedIds) 1 else 0 }
                .thenByDescending { it.rank }
                .thenBy { FishRarity.fromWire(it.rarity).sortRank }
                .thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE },
        )
        val coveredTargets = sortedPool.filter { it.id in targetIdSet }.map { it.id }
        val companions = sortedPool.filter { it.id !in targetIdSet }
        val companionIds = companions.map { it.id }
        val companionMissing = companions.count { it.id !in collectedIds }
        val companionRare = companions.count {
            it.rank >= 3 || FishRarity.fromWire(it.rarity) == FishRarity.GOLD
        }
        val priced = sortedPool.mapNotNull { it.price?.takeIf { p -> p > 0 } }
        val avgPrice = if (priced.isNotEmpty()) priced.average().roundToInt() else 0
        val total = sortedPool.size
        val hitRatio = if (total > 0) coveredTargets.size.toDouble() / total.toDouble() else 0.0

        return CreatureFarmingPlan(
            id = id,
            area = area,
            starseaScope = starseaScope,
            isletId = isletId,
            kind = kind,
            habitat = habitat,
            seasons = seasons,
            times = times,
            weathers = weathers,
            poolIds = sortedPool.map { it.id },
            coveredTargetIds = coveredTargets,
            companionIds = companionIds,
            totalCount = total,
            targetHitRatio = hitRatio,
            companionMissingCount = companionMissing,
            companionRareCount = companionRare,
            avgPrice = avgPrice,
        )
    }

    private fun sortPlans(
        plans: List<CreatureFarmingPlan>,
        sortBy: CreaturePlanSortMode,
    ): List<CreatureFarmingPlan> = when (sortBy) {
        CreaturePlanSortMode.COVERAGE -> plans.sortedWith(
            compareByDescending<CreatureFarmingPlan> { it.coveredTargetIds.size }
                .thenByDescending { it.targetHitRatio }
                .thenByDescending { it.companionMissingCount }
                .thenBy { it.totalCount }
                .thenBy { it.id },
        )
        CreaturePlanSortMode.MISSING -> plans.sortedWith(
            compareByDescending<CreatureFarmingPlan> { it.companionMissingCount }
                .thenByDescending { it.coveredTargetIds.size }
                .thenByDescending { it.targetHitRatio }
                .thenBy { it.id },
        )
        CreaturePlanSortMode.FOCUSED -> plans.sortedWith(
            compareByDescending<CreatureFarmingPlan> { it.targetHitRatio }
                .thenByDescending { it.coveredTargetIds.size }
                .thenBy { it.totalCount }
                .thenBy { it.id },
        )
        CreaturePlanSortMode.RARE -> plans.sortedWith(
            compareByDescending<CreatureFarmingPlan> { it.companionRareCount }
                .thenByDescending { it.coveredTargetIds.size }
                .thenByDescending { it.avgPrice }
                .thenBy { it.id },
        )
    }

    private fun buildPlanId(
        area: CreatureAreaFilter,
        starseaScope: CreatureStarseaScope,
        isletId: String?,
        kind: HarvestKind?,
        habitat: String?,
        seasons: List<CreatureSeason>,
        times: List<CreatureTimeOfDay>,
        weathers: List<CreatureWeather>,
        scopeTag: String,
    ): String {
        val loc = isletId?.let { "islet:$it" } ?: "area:${area.wire}:${starseaScope.wire}"
        val sKey = seasons.joinToString(",") { it.wire }.ifEmpty { "all" }
        val tKey = times.joinToString(",") { it.wire }.ifEmpty { "all" }
        val wKey = weathers.joinToString(",") { it.wire }.ifEmpty { "all" }
        return "$loc|$scopeTag|${kind?.wire ?: "all"}|${habitat ?: "any"}|$sKey|$tKey|$wKey"
    }

    private fun resolveAllowedSeasons(filter: PlannerConditionFilter): List<CreatureSeason> {
        val base = filter.season?.let { listOf(it) } ?: CreatureSeason.entries
        return base.filter { it !in filter.exclusions.seasons }
    }

    private fun resolveAllowedTimes(filter: PlannerConditionFilter): List<CreatureTimeOfDay> {
        val base = filter.time?.let { listOf(it) } ?: CreatureTimeOfDay.entries
        return base.filter { it !in filter.exclusions.times }
    }

    private fun resolveAllowedWeathers(filter: PlannerConditionFilter): List<CreatureWeather> {
        val base = filter.weather?.let { listOf(it) } ?: CreatureWeather.entries
        return base.filter { it !in filter.exclusions.weathers }
    }
}
