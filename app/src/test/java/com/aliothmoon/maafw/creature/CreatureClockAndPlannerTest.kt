package com.aliothmoon.maafw.creature

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.ui.creatures.CreatureWorkbenchViewModel
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import java.time.Instant
import java.time.ZoneOffset
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.BeforeClass
import org.junit.Test

/**
 * 生物实时钟、全量多维筛选与捕捉计划器核心引擎单测（基于真实 317 物种、45 星屿、10 友邻资产数据）。
 */
class CreatureClockAndPlannerTest {

    companion object {
        private lateinit var catalog: HarvestCatalog
        private lateinit var starseaCatalog: StarseaCatalog
        private lateinit var neighborCatalog: NeighborGiftCatalog
        private lateinit var index: CreatureCatalogIndex

        @JvmStatic
        @BeforeClass
        fun loadFixtures() {
            val harvestFile = TestSources.resolve("src/main/assets/data/harvest_catalog.json")
            val starseaFile = TestSources.resolve("src/main/assets/data/starsea.json")
            val neighborsFile = TestSources.resolve("src/main/assets/data/neighbors.json")
            val giftTagsFile = TestSources.resolve("src/main/assets/data/neighborGiftTags.json")

            catalog = HarvestCatalog.fromFile(harvestFile)
            starseaCatalog = StarseaCatalog.parse(starseaFile.readText(Charsets.UTF_8))
            neighborCatalog = NeighborGiftCatalog.fromFiles(
                neighborsFile = neighborsFile,
                giftTagsFile = giftTagsFile,
            )
            index = CreatureCatalogIndex.build(
                catalog = catalog,
                starseaCatalog = starseaCatalog,
                neighborCatalog = neighborCatalog,
            )
        }
    }

    @Test
    fun gameClockSeasonAndDaylightParsingMatchRules() {
        val utc = ZoneOffset.UTC
        assertEquals(
            CreatureSeason.SPRING,
            GameClockEngine.seasonAt(ZonedDateTime.of(2026, 4, 15, 10, 0, 0, 0, utc).toInstant().toEpochMilli(), utc),
        )
        assertEquals(
            CreatureSeason.SUMMER,
            GameClockEngine.seasonAt(ZonedDateTime.of(2026, 7, 1, 10, 0, 0, 0, utc).toInstant().toEpochMilli(), utc),
        )
        assertEquals(
            CreatureSeason.AUTUMN,
            GameClockEngine.seasonAt(ZonedDateTime.of(2026, 10, 20, 10, 0, 0, 0, utc).toInstant().toEpochMilli(), utc),
        )
        assertEquals(
            CreatureSeason.WINTER,
            GameClockEngine.seasonAt(ZonedDateTime.of(2026, 1, 10, 10, 0, 0, 0, utc).toInstant().toEpochMilli(), utc),
        )

        // 合法日照区间（6h..18h）采纳，越界自动回退默认 07:00..16:00
        val validSun = GameClockEngine.parseSunHours("06:30", "18:30")
        assertEquals(6 * 60 + 30, validSun.sunriseMinutes)
        assertEquals(18 * 60 + 30, validSun.sunsetMinutes)

        val tooShort = GameClockEngine.parseSunHours("08:00", "12:00")
        assertEquals(SunHoursConfig.DEFAULT, tooShort)

        val tooLong = GameClockEngine.parseSunHours("03:00", "22:00")
        assertEquals(SunHoursConfig.DEFAULT, tooLong)
    }

    @Test
    fun gameClockServerTimezoneAndSimulationOverride() {
        // UTC 04:00 -> CN(UTC+8) = 12:00(白天), AMERICA(UTC-5) = 23:00(夜晚)
        val epochMs = Instant.parse("2026-01-15T04:00:00Z").toEpochMilli()
        assertEquals(CreatureTimeOfDay.DAY, GameClockEngine.timeOfDayAt(epochMs, GameServerRegion.CN))
        assertEquals(CreatureTimeOfDay.NIGHT, GameClockEngine.timeOfDayAt(epochMs, GameServerRegion.AMERICA))

        val liveSnap = GameClockEngine.snapshot(
            nowMs = epochMs,
            server = GameServerRegion.CN,
            localZoneId = ZoneOffset.UTC,
        )
        assertEquals(CreatureSeason.WINTER, liveSnap.liveSeason)
        assertEquals(CreatureTimeOfDay.DAY, liveSnap.effectiveTimeOfDay)
        assertEquals(4 * 60, liveSnap.minutesUntilNextPhase)
        assertEquals(CreatureTimeOfDay.NIGHT, liveSnap.nextTimeOfDay)
        assertFalse(liveSnap.isSimulating)

        val simSnap = GameClockEngine.snapshot(
            nowMs = epochMs,
            server = GameServerRegion.CN,
            override = GameClockOverride(
                simulatedSeason = CreatureSeason.WINTER,
                simulatedTimeOfDay = CreatureTimeOfDay.NIGHT,
                simulatedWeather = CreatureWeather.RAIN,
            ),
            localZoneId = ZoneOffset.UTC,
        )
        assertTrue(simSnap.isSimulating)
        assertEquals(CreatureTimeOfDay.NIGHT, simSnap.effectiveTimeOfDay)
        assertEquals(CreatureWeather.RAIN, simSnap.effectiveWeather)
        assertTrue(simSnap.weatherImpossibleInSeason)
    }

    @Test
    fun filterDistinguishesDayPoolVsDayExclusiveAndWinterSnowExclusive() {
        val winterClock = GameClockEngine.snapshot(
            nowMs = Instant.parse("2026-01-15T04:00:00Z").toEpochMilli(),
            server = GameServerRegion.CN,
            localZoneId = ZoneOffset.UTC,
        )

        // 1. 冬季常年雨天生物被冬季无雨规则排除（对齐上游 PR #1897：冬季共 255 种）
        val winterAll = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = true),
            clock = winterClock,
            index = index,
        )
        assertTrue(winterAll.none { it.weather.equals("rain", ignoreCase = true) })
        assertEquals(255, winterAll.size)

        // 2. 明确区分「白天可遇 (POOL)」与「白天限定 (EXCLUSIVE)」
        val dayPool = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(
                currentSeasonScope = false,
                time = CreatureTimeOfDay.DAY,
                timeMatchMode = CreatureMatchMode.POOL,
            ),
            clock = winterClock,
            index = index,
        )
        val dayExclusive = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(
                currentSeasonScope = false,
                time = CreatureTimeOfDay.DAY,
                timeMatchMode = CreatureMatchMode.EXCLUSIVE,
            ),
            clock = winterClock,
            index = index,
        )
        assertTrue(dayExclusive.isNotEmpty())
        assertTrue(dayPool.size > dayExclusive.size)
        assertTrue(dayExclusive.all { it.time.equals("day", ignoreCase = true) })
        assertTrue(dayPool.all { it.time.equals("day", ignoreCase = true) || it.time.equals("all", ignoreCase = true) })

        // 3. 分维度组合：冬季当季 + 白天可遇 + 雪天限定（对齐 PR #1897：精确命中 9 种）
        val winterDayPoolSnowExclusive = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(
                currentSeasonScope = true,
                time = CreatureTimeOfDay.DAY,
                timeMatchMode = CreatureMatchMode.POOL,
                weather = CreatureWeather.SNOW,
                weatherMatchMode = CreatureMatchMode.EXCLUSIVE,
            ),
            clock = winterClock,
            index = index,
        )
        assertEquals(9, winterDayPoolSnowExclusive.size)
        assertTrue(
            winterDayPoolSnowExclusive.all {
                it.weather.equals("snow", ignoreCase = true) &&
                    (it.time.equals("all", ignoreCase = true) || it.time.equals("day", ignoreCase = true))
            },
        )
    }

    @Test
    fun pinyinSearchSortingAndExcludeFilterWorkCorrectly() {
        // 拼音全拼 / 首字母检索「三色锦鲤」
        val byInitials = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(query = "ssjl", currentSeasonScope = false),
            index = index,
        )
        assertTrue(byInitials.any { it.id == "41001" })

        val byFullPinyin = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(query = "sansejinli", currentSeasonScope = false),
            index = index,
        )
        assertTrue(byFullPinyin.any { it.id == "41001" })

        // 多维排除筛选：排除白天和夜晚 -> 全维度排除警告且结果为 0
        val allTimesExcluded = CreatureExcludeState(
            times = setOf(CreatureTimeOfDay.DAY, CreatureTimeOfDay.NIGHT),
        )
        assertTrue(CreatureConditionDimension.TIME in allTimesExcluded.fullyExcludedDimensions())
        val emptyResult = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, exclusions = allTimesExcluded),
            index = index,
        )
        assertTrue(emptyResult.isEmpty())

        // 正向与排除互斥切换
        var q = CreatureFilterQuery(currentSeasonScope = false, time = CreatureTimeOfDay.DAY)
        q = CreatureFilterEngine.toggleExcludeTime(q, CreatureTimeOfDay.DAY)
        assertEquals(null, q.time)
        assertTrue(CreatureTimeOfDay.DAY in q.exclusions.times)
        q = CreatureFilterEngine.selectTimeCondition(q, CreatureTimeOfDay.DAY)
        assertEquals(CreatureTimeOfDay.DAY, q.time)
        assertFalse(CreatureTimeOfDay.DAY in q.exclusions.times)

        // 按稀有度 / 售价 / 栖息地排序
        val byPrice = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, sortBy = CreatureSortMode.PRICE_DESC),
            index = index,
        )
        val priced = byPrice.mapNotNull { it.price }
        assertEquals(priced.sortedDescending(), priced)

        val byHabitat = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, sortBy = CreatureSortMode.HABITAT),
            index = index,
        )
        val habitatRanks = byHabitat.map { CreatureFilterEngine.habitatRank(it.habitat) }
        assertEquals(habitatRanks.sorted(), habitatRanks)

        val byRarity = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, sortBy = CreatureSortMode.RARITY_DESC),
            index = index,
        )
        val rarityRanks = byRarity.map { FishRarity.fromWire(it.rarity).sortRank }
        assertEquals(rarityRanks.sorted(), rarityRanks)
    }

    @Test
    fun multiNeighborGiftCombinatorAnyAllAndAlwaysExcludeWork() {
        // 伊佐奇 (isaki): love 独角仙, like #甲虫, dislike #水生生物
        // 多杰朗 (dorjelang): dislike #甲虫
        // 绵朵莉 (medowlyn): dislike #海岸生物
        val isakiLikeOrLove = MultiNeighborGiftFilter(
            criteria = listOf(
                NeighborGiftCriterion(
                    neighborId = "isaki",
                    includeReactions = setOf(GiftReaction.LOVE, GiftReaction.LIKE),
                ),
            ),
            combinator = MultiNeighborCombinator.ANY,
        )
        val isakiMatches = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, neighborGiftFilter = isakiLikeOrLove),
            index = index,
        )
        assertTrue(isakiMatches.isNotEmpty())

        // 对同一批结果叠加「多杰朗反选不喜欢（排除甲虫）」：反选始终生效，甲虫被淘汰
        val withDorjelangExclude = isakiLikeOrLove.toggleReaction(
            neighborId = "dorjelang",
            reaction = GiftReaction.DISLIKE,
            exclude = true,
        )
        val afterExclude = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, neighborGiftFilter = withDorjelangExclude),
            index = index,
        )
        assertTrue(afterExclude.size < isakiMatches.size)

        // ANY vs ALL：同时要求伊佐奇喜欢/最喜爱 AND 绵朵莉不喜欢（海岸生物），交集应为空（甲虫与海岸生物互斥），而 ANY 为并集
        val twoNeighborsAny = MultiNeighborGiftFilter(
            criteria = listOf(
                NeighborGiftCriterion("isaki", includeReactions = setOf(GiftReaction.LIKE)),
                NeighborGiftCriterion("medowlyn", includeReactions = setOf(GiftReaction.DISLIKE)),
            ),
            combinator = MultiNeighborCombinator.ANY,
        )
        val twoNeighborsAll = twoNeighborsAny.copy(combinator = MultiNeighborCombinator.ALL)
        val anyCount = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, neighborGiftFilter = twoNeighborsAny),
            index = index,
        ).size
        val allCount = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(currentSeasonScope = false, neighborGiftFilter = twoNeighborsAll),
            index = index,
        ).size
        assertTrue(anyCount > 0)
        assertEquals(0, allCount)
    }

    @Test
    fun plannerCompanionScopePoolInvariantPinCompareAndStarseaJump() {
        // 选取两只出现在星海星屿的鱼作为目标
        val starseaFishTargets = catalog.species
            .filter { it.harvestKind == HarvestKind.FISH && index.isletsFor(it.id).isNotEmpty() }
            .take(3)
            .map { it.id }
        assertTrue(starseaFishTargets.size == 3)

        val collected = setOf(starseaFishTargets.first())
        val unowned = CreaturePlannerEngine.collectUnownedTargetIds(catalog, collected)
        assertEquals(catalog.species.size - 1, unowned.size)
        assertFalse(starseaFishTargets.first() in unowned)

        // 同栖息地 vs 全种类伴生分析
        val sameHabPlans = CreaturePlannerEngine.buildTargetPlans(
            catalog = catalog,
            targetIds = starseaFishTargets,
            collectedIds = collected,
            companionScope = CreatureCompanionScope.SAME_HABITAT,
            index = index,
        )
        val allKindsPlans = CreaturePlannerEngine.buildTargetPlans(
            catalog = catalog,
            targetIds = starseaFishTargets,
            collectedIds = collected,
            companionScope = CreatureCompanionScope.ALL_KINDS,
            index = index,
        )
        assertTrue(sameHabPlans.isNotEmpty())
        assertTrue(allKindsPlans.isNotEmpty())

        // 应包含带推荐星屿 ID 的方案以支持星海直达跳转
        val starseaPlan = sameHabPlans.firstOrNull { !it.isletId.isNullOrBlank() }
        assertNotNull(starseaPlan)

        // 个人图鉴收集态/搜索筛选绝不缩小 buildPlanFromFilters 计算出的出没池
        val personalFilteredQuery = CreatureFilterQuery(
            area = CreatureAreaFilter.HEXIA,
            collectionFilter = AlbumCollectionFilter.UNCOLLECTED,
            query = "ssjl",
            currentSeasonScope = false,
        )
        val cleanQuery = CreatureFilterQuery(
            area = CreatureAreaFilter.HEXIA,
            currentSeasonScope = false,
        )
        val planFromPersonal = CreaturePlannerEngine.buildPlanFromFilters(
            catalog = catalog,
            filters = personalFilteredQuery,
            collectedIds = collected,
            index = index,
        )
        val planFromClean = CreaturePlannerEngine.buildPlanFromFilters(
            catalog = catalog,
            filters = cleanQuery,
            collectedIds = collected,
            index = index,
        )
        assertEquals(planFromClean.totalCount, planFromPersonal.totalCount)

        // 钉选最多 3 套方案对比
        var pinned = emptyList<CreatureFarmingPlan>()
        val distinctPlans = (sameHabPlans + allKindsPlans).distinctBy { it.id }
        assertTrue(distinctPlans.size >= 4)
        for (p in distinctPlans.take(4)) {
            pinned = CreaturePlannerEngine.togglePinPlan(pinned, p)
        }
        assertEquals(CreaturePlannerEngine.MAX_PINNED_PLANS, pinned.size)

        val comparison = CreaturePlannerEngine.comparePlans(pinned)
        assertEquals(pinned.size, comparison.uniqueIdsByPlan.size)
        assertEquals(pinned.maxOf { it.coveredTargetIds.size }, comparison.bestCoveredCount)
        assertEquals(pinned.minOf { it.totalCount }, comparison.smallestPoolCount)

        // 再次点击已钉选方案会取消钉选
        val afterUnpin = CreaturePlannerEngine.togglePinPlan(pinned, pinned.first())
        assertEquals(2, afterUnpin.size)

        // 收集态变动后刷新已钉选方案的未收集伴生数
        val targetPlan = pinned.first()
        val refreshedAllCollected = CreaturePlannerEngine.refreshPlanOwnedStats(
            plan = targetPlan,
            catalog = catalog,
            collectedIds = targetPlan.poolIds.toSet(),
            activeTargetIds = starseaFishTargets,
        )
        assertEquals(0, refreshedAllCollected.companionMissingCount)
    }

    @Test
    fun availableNowOnlyForcesPoolModeAndClearsWeatherWhenClockHasEffectiveWeather() {
        val winterSnowDayClock = GameClockEngine.snapshot(
            nowMs = Instant.parse("2026-01-15T04:00:00Z").toEpochMilli(), // CN 12:00 白天，冬季
            server = GameServerRegion.CN,
            override = GameClockOverride(
                simulatedSeason = CreatureSeason.WINTER,
                simulatedTimeOfDay = CreatureTimeOfDay.DAY,
                simulatedWeather = CreatureWeather.SNOW,
            ),
            localZoneId = ZoneOffset.UTC,
        )

        // 1. 即使 query 残留 EXCLUSIVE 匹配模式，availableNowOnly=true 仍按 POOL 口径返回所有当前可抓生物（包含全天候/全天物种）
        val withStaleExclusive = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(
                availableNowOnly = true,
                timeMatchMode = CreatureMatchMode.EXCLUSIVE,
                weatherMatchMode = CreatureMatchMode.EXCLUSIVE,
            ),
            clock = winterSnowDayClock,
            index = index,
        )
        val cleanPool = CreatureFilterEngine.filter(
            catalog = catalog,
            query = CreatureFilterQuery(availableNowOnly = true),
            clock = winterSnowDayClock,
            index = index,
        )
        assertEquals(cleanPool.map { it.id }, withStaleExclusive.map { it.id })
        assertTrue(withStaleExclusive.any { it.time.equals("all", ignoreCase = true) })
        assertTrue(withStaleExclusive.any { it.weather.equals("all", ignoreCase = true) })

        // 2. ViewModel 开启「当前可抓」时若时钟存在模拟天气，同步清空 weather 与 weatherMatchMode
        val vm = CreatureWorkbenchViewModel(
            clockNowProvider = { Instant.parse("2026-01-15T04:00:00Z").toEpochMilli() },
            localZoneProvider = { ZoneOffset.UTC },
            enableAutoClockTicker = false,
            onToggleCollectedStore = { false },
            onSetCollectedBatchStore = { _, _ -> 0 },
        )
        vm.setCatalogs(
            harvest = catalog,
            starsea = starseaCatalog,
            neighbor = neighborCatalog,
            accountId = "acct_test",
            languageTag = "zh-CN",
            collectedIds = emptySet(),
        )
        vm.selectWeatherFilter(CreatureWeather.SNOW, CreatureMatchMode.EXCLUSIVE)
        vm.selectTimeFilter(CreatureTimeOfDay.DAY, CreatureMatchMode.EXCLUSIVE)
        vm.updateClockOverride(
            GameClockOverride(
                simulatedSeason = CreatureSeason.WINTER,
                simulatedTimeOfDay = CreatureTimeOfDay.DAY,
                simulatedWeather = CreatureWeather.SNOW,
            ),
        )
        vm.toggleAvailableNowOnly()
        val f = vm.uiState.value.filters
        assertTrue(f.availableNowOnly)
        assertEquals(null, f.time)
        assertEquals(null, f.timeMatchMode)
        assertEquals(null, f.weather)
        assertEquals(null, f.weatherMatchMode)
        assertEquals(cleanPool.size, vm.uiState.value.visibleCreatures.size)
    }

    @Test
    fun batchProgressClearAndUndoRespectRadiantProtectionWithoutDesyncOrUndoLoss() {
        val sample = catalog.species.take(3).map { it.id }
        val normalA = sample[0]
        val normalB = sample[1]
        val radiantC = sample[2]

        // 模拟真实 AlbumProgressStore 行为：取消收集时自动保护 radiantIds
        val storeCollected = LinkedHashSet<String>(listOf(normalA, normalB, radiantC))
        val storeRadiant = LinkedHashSet<String>(listOf(radiantC))

        val vm = CreatureWorkbenchViewModel(
            enableAutoClockTicker = false,
            onToggleCollectedStore = { id ->
                if (id in storeCollected) {
                    if (id in storeRadiant) true else {
                        storeCollected.remove(id)
                        false
                    }
                } else {
                    storeCollected.add(id)
                    true
                }
            },
            onSetCollectedBatchStore = { ids, collected ->
                var changed = 0
                for (id in ids) {
                    if (!collected && id in storeRadiant) continue
                    val mod = if (collected) storeCollected.add(id) else storeCollected.remove(id)
                    if (mod) changed++
                }
                changed
            },
            currentCollectedIdsProvider = { storeCollected.toSet() },
        )
        vm.setCatalogs(
            harvest = catalog,
            starsea = starseaCatalog,
            neighbor = neighborCatalog,
            accountId = "acct_rad",
            languageTag = "zh-CN",
            collectedIds = storeCollected.toSet(),
            radiantIds = storeRadiant.toSet(),
        )

        // 1. 混合分组清空：仅取消 normalA/normalB，保留 radiantC；下一帧 syncContext 不应误销撤销按钮
        vm.applyProgressBatch("cat:test", sample, ProgressBatchAction.CLEAR_ALL)
        assertEquals(setOf(radiantC), storeCollected)
        assertEquals(setOf(radiantC), vm.uiState.value.collectedIds)
        assertTrue(vm.uiState.value.progressUndoState.canUndo("cat:test"))

        vm.syncContext(
            accountId = "acct_rad",
            languageTag = "zh-CN",
            collectedIds = storeCollected.toSet(),
            radiantIds = storeRadiant.toSet(),
        )
        assertTrue("Undo button must survive next-frame syncContext", vm.uiState.value.progressUndoState.canUndo("cat:test"))

        // 撤销后精确恢复 normalA/normalB 与 radiantC
        vm.undoProgressBatch("cat:test")
        assertEquals(setOf(normalA, normalB, radiantC), storeCollected)
        assertEquals(setOf(normalA, normalB, radiantC), vm.uiState.value.collectedIds)
        assertFalse(vm.uiState.value.progressUndoState.canUndo("cat:test"))

        // 2. 全焕彩分组清空：无实际可变更项，不产生伪撤销且 UI 与磁盘始终一致
        vm.applyProgressBatch("cat:radiant_only", listOf(radiantC), ProgressBatchAction.CLEAR_ALL)
        assertEquals(setOf(normalA, normalB, radiantC), storeCollected)
        assertEquals(setOf(normalA, normalB, radiantC), vm.uiState.value.collectedIds)
        assertFalse(vm.uiState.value.progressUndoState.canUndo("cat:radiant_only"))

        // 3. 全选后、撤销前某物种新标为焕彩 -> 撤销时同样保护该焕彩物种，不与磁盘失步
        storeCollected.clear()
        storeRadiant.clear()
        vm.syncContext("acct_rad", "zh-CN", collectedIds = emptySet(), radiantIds = emptySet())
        vm.applyProgressBatch("cat:select_then_rad", listOf(normalA, normalB), ProgressBatchAction.SELECT_ALL)
        assertEquals(setOf(normalA, normalB), vm.uiState.value.collectedIds)

        storeRadiant.add(normalB)
        vm.syncContext("acct_rad", "zh-CN", collectedIds = storeCollected.toSet(), radiantIds = storeRadiant.toSet())
        vm.undoProgressBatch("cat:select_then_rad")
        assertEquals(setOf(normalB), storeCollected)
        assertEquals(setOf(normalB), vm.uiState.value.collectedIds)
    }
}
