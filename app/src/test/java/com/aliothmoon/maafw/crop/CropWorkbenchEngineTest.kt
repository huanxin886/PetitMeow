package com.aliothmoon.maafw.crop

import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.RecipeCollectionStore
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.ui.crop.CropCookingLinkBundle
import com.aliothmoon.maafw.ui.crop.CropProgressFilter
import com.aliothmoon.maafw.ui.crop.CropWorkbenchTab
import com.aliothmoon.maafw.ui.crop.CropWorkbenchViewModel
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.nio.charset.StandardCharsets
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneOffset
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 农作物图鉴与种植配肥中心全栈 JVM 单元测试：
 * 1. 17 种作物目录、153 果实形态、68 焕彩果王（含 17 稀有材质）、12 级成长路线、拼音检索与真实离线菜谱关联；
 * 2. 4 套标准阵型、5 档焕彩保底、九宫格周围 1 格颜色诱变概率与成王/复熟周期规划；
 * 3. 今日菜市 12:00/20:00 刷新窗口与倒计时、单/多作物 200 上限利润最大化分配与非当期 5 折亏损警告；
 * 4. 按账号隔离哈希文件名持久化（零明文 UID）、清空撤销与主备双损坏 fail-closed 写保护；
 * 5. `CropWorkbenchViewModel` 交互状态联动。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class CropWorkbenchEngineTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private val testDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    // ==================== 1. 17 种作物目录与菜谱联动 ====================

    @Test
    fun catalogHasExact17Crops153Fruits68Radiants17MaterialsAnd12Levels() {
        assertEquals(17, CropCatalog.ALL_CROPS.size)
        assertEquals(14, CropCatalog.MARKET_CROPS.size)
        assertEquals(153, CropCatalog.TOTAL_FRUIT_COUNT)
        assertEquals(68, CropCatalog.TOTAL_RADIANT_COUNT)
        assertEquals(6, CropCatalog.MUTANT_COLOR_TAGS.size)
        assertEquals(12, CropCatalog.PLANTING_LEVELS.size)

        // 校验全部种子 ID 与果实 ID 唯一，且每种作物均含 9 种形态、4 种焕彩、1 种稀有材质
        val seedIds = CropCatalog.ALL_CROPS.map { it.seedId }.toSet()
        assertEquals(17, seedIds.size)
        for (crop in CropCatalog.ALL_CROPS) {
            assertEquals("Crop ${crop.name} should have 9 fruits", 9, crop.fruits.size)
            assertEquals("Crop ${crop.name} should have 4 mutants", 4, crop.mutants.size)
            assertEquals("Crop ${crop.name} should have 1 rare material", 1, crop.mutants.count { it.isMaterial })
            assertNotNull(crop.normalFruit)
            assertNotNull(crop.dreamKingFruit)
            assertNotNull(crop.materialMutant)
            if (crop.singleDay) {
                assertEquals(1, crop.firstHarvestDays)
                assertEquals(1, crop.rounds)
                assertNull(crop.regrowthDays)
            } else {
                assertEquals(2, crop.firstHarvestDays)
                assertEquals(3, crop.rounds)
                assertEquals(2, crop.regrowthDays)
            }
        }

        // Lv.1..12 最大堆肥袋数与官方表一致
        assertEquals(
            listOf(15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 75),
            CropCatalog.PLANTING_LEVELS.map { it.maxFertilizerBags },
        )
    }

    @Test
    fun catalogSearchSupportsPinyinInitialsEnglishAndTraditionalChinese() {
        val byFullPinyin = CropCatalog.searchCrops("xiaomai")
        assertTrue(byFullPinyin.any { it.seedId == 30212 })

        val byInitials = CropCatalog.searchCrops("hlg")
        assertTrue(byInitials.any { it.seedId == 120178 }) // 火龙果

        val byEnglish = CropCatalog.searchCrops("Dragon Fruit")
        assertEquals(listOf(120178), byEnglish.map { it.seedId })

        val byTraditional = CropCatalog.searchCrops("胡蘿蔔")
        assertEquals(listOf(120136), byTraditional.map { it.seedId })

        // 按焕彩果实名称检索也能命中对应作物
        val byRadiantName = CropCatalog.searchCrops("紫霓果王番茄")
        assertEquals(listOf(30213), byRadiantName.map { it.seedId })
    }

    @Test
    fun recipesForCropMatchesRealOfflineAssetsAndPrioritizesExplicitMatches() {
        val recipesFile = TestSources.resolve("src/main/assets/data/cuisine_recipes.json")
        val detailsFile = TestSources.resolve("src/main/assets/data/cooking_details.json")
        val recipes = CookingPlanner.loadCatalogFromFile(recipesFile)
        val details = CookingDetailsCatalog.fromJson(detailsFile.readText(StandardCharsets.UTF_8))

        val wheatRecipes = CropCatalog.recipesForCrop(30212, recipes, details)
        val tomatoRecipes = CropCatalog.recipesForCrop(30213, recipes, details)
        val blueberryRecipes = CropCatalog.recipesForCrop(120206, recipes, details)

        assertTrue("Wheat should match recipes", wheatRecipes.size >= 10)
        assertTrue("Tomato should match recipes", tomatoRecipes.size >= 10)
        assertTrue("Blueberry should match recipes", blueberryRecipes.size >= 10)

        // 明确要求 tomato 标签的专属菜谱应排在通用 any_veg 菜谱前面
        val firstTomato = tomatoRecipes.first()
        assertTrue(
            "Top recipe for tomato should explicitly accept tomato",
            firstTomato.ingredients.any { "tomato" in it.accepts },
        )
    }

    // ==================== 2. 阵型指南、九宫格模拟器与焕彩诱变概率 ====================

    @Test
    fun radiantPityTableAndClampingFollowOfficialConfig() {
        val tomato = requireNotNull(CropCatalog.bySeedId(30213))
        val expectedPcts = listOf(0.10, 0.20, 0.50, 0.60, 1.00)
        expectedPcts.forEachIndexed { pity, expectedProb ->
            val eval = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(
                crop = tomato,
                pityCommonCount = pity,
                surroundingTagCounts = emptyMap(),
            )
            assertEquals(pity, eval.pityCommonCount)
            assertEquals(expectedProb, eval.radiantTriggerProb, 1e-9)
        }
        // 越界保底计数自动安全夹紧至 0..4
        assertEquals(
            0,
            CropFormationAndRadiantEngine.evaluateRadiantProbabilities(tomato, -5, emptyMap()).pityCommonCount,
        )
        assertEquals(
            4,
            CropFormationAndRadiantEngine.evaluateRadiantProbabilities(tomato, 99, emptyMap()).pityCommonCount,
        )
    }

    @Test
    fun radiantProbabilitiesComputeBaselineThresholdBoostAndMultiTagSum() {
        val tomato = requireNotNull(CropCatalog.bySeedId(30213))
        // 1) 无周边颜色加成：权重 3000/3000/3000/1000 => 30%/30%/30%/10%
        val baseEval = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(
            crop = tomato,
            pityCommonCount = 0,
            surroundingTagCounts = emptyMap(),
        )
        assertEquals(0.30, baseEval.entries[0].shareWhenRadiant, 1e-6)
        assertEquals(0.10, baseEval.entries[3].shareWhenRadiant, 1e-6)
        assertEquals(0.01, baseEval.entries[3].overallProb, 1e-6)
        assertFalse(baseEval.entries[3].boosted)

        // 2) 番茄紫霓果王（阈值 4 变异紫，1000 -> 3000）：3 株未触发，4 株触发（3000/12000 = 25%）
        val threePurple = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(
            crop = tomato,
            pityCommonCount = 4,
            surroundingTagCounts = mapOf(MutantColorTag.PURPLE to 3),
        )
        assertFalse(threePurple.entries[3].boosted)
        assertEquals(0.10, threePurple.entries[3].shareWhenRadiant, 1e-6)

        val fourPurple = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(
            crop = tomato,
            pityCommonCount = 4,
            surroundingTagCounts = mapOf(MutantColorTag.PURPLE to 4),
        )
        assertTrue(fourPurple.entries[3].boosted)
        assertEquals(3000, fourPurple.entries[3].effectiveWeight)
        assertEquals(0.25, fourPurple.entries[3].shareWhenRadiant, 1e-6)
        assertEquals(0.25, fourPurple.entries[3].overallProb, 1e-6)

        // 3) 绿+青双标签累计：小麦青云果王需 4 株（变异绿+变异青合计），2 绿 + 2 青应触发全部绿青款加成
        val wheat = requireNotNull(CropCatalog.bySeedId(30212))
        val mixedGreenTeal = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(
            crop = wheat,
            pityCommonCount = 2,
            surroundingTagCounts = mapOf(MutantColorTag.GREEN to 2, MutantColorTag.TEAL to 2),
        )
        val azureCloud = mixedGreenTeal.entries.first { it.mutant.fruitId == 121060 }
        assertEquals(4, azureCloud.matchedCount)
        assertTrue(azureCloud.boosted)
        assertEquals(4000, azureCloud.effectiveWeight)
    }

    @Test
    fun nineGridSimulatorIgnoresCenterAndSyncsSurroundingCounts() {
        val grid = listOf(
            MutantColorTag.PURPLE, MutantColorTag.PURPLE, MutantColorTag.RED,
            MutantColorTag.PURPLE, MutantColorTag.YELLOW, /* center index 4 ignored */ null,
            MutantColorTag.PURPLE, null, null,
        )
        val counts = CropFormationAndRadiantEngine.countSurroundingFromNineGrid(grid)
        assertEquals(4, counts[MutantColorTag.PURPLE])
        assertEquals(1, counts[MutantColorTag.RED])
        assertEquals(0, counts[MutantColorTag.YELLOW])

        val tomato = requireNotNull(CropCatalog.bySeedId(30213))
        val eval = CropFormationAndRadiantEngine.evaluateRadiantFromNineGrid(tomato, pityCommonCount = 4, nineGrid = grid)
        val purpleNeon = eval.entries.first { it.mutant.fruitId == 121064 }
        assertTrue(purpleNeon.boosted)
        assertEquals(4, purpleNeon.matchedCount)

        // 所有 68 款焕彩果王使用一键诱变均可稳定激活自身 boosted
        for (crop in CropCatalog.ALL_CROPS) {
            for (mutant in crop.mutants) {
                val optimal = CropFormationAndRadiantEngine.optimalSurroundingForMutant(mutant)
                val optEval = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(crop, 4, optimal)
                val entry = optEval.entries.first { it.mutant.fruitId == mutant.fruitId }
                assertTrue("Optimal surrounding must boost ${mutant.name}", entry.boosted)
            }
        }
    }

    @Test
    fun formationsHarvestDatesAndAttemptChanceWorkAccurately() {
        for (formation in CropFormationId.entries) {
            assertEquals(9, CropFormationAndRadiantEngine.formationCells(formation).size)
        }
        val kingCells = CropFormationAndRadiantEngine.formationCells(CropFormationId.KING)
        assertEquals(1, kingCells.count { it == FormationCellKind.PENDING_SEED })
        assertEquals(1, kingCells.count { it == FormationCellKind.GIANT })
        assertEquals(1, kingCells.count { it == FormationCellKind.ALIEN })
        assertEquals(6, kingCells.count { it == FormationCellKind.EMPTY })

        val start = LocalDate.of(2026, 4, 1)
        assertEquals(LocalDate.of(2026, 4, 2), CropFormationAndRadiantEngine.cropHarvestDate(30212, start, 1))
        assertEquals(LocalDate.of(2026, 4, 3), CropFormationAndRadiantEngine.cropHarvestDate(30213, start, 1))
        assertEquals(LocalDate.of(2026, 4, 3), CropFormationAndRadiantEngine.cropHarvestDate(30213, start, 3))
        assertEquals(LocalDate.of(2026, 4, 3), CropFormationAndRadiantEngine.cropKingRetryDate(30213, start))

        // 精品提质肥 8% 成王率 × 满保底 100% × 紫霓 25% 占比 = 2%
        val superiorRates = mapOf(
            30213 to CropFormationAndRadiantEngine.PROVISIONAL_CROP_RATES.copy(
                king = CropRate.Assumption(CropFormationAndRadiantEngine.KING_SUPERIOR_RATE_PCT.toDouble()),
            ),
        )
        val chance = CropFormationAndRadiantEngine.evaluateCropAttemptChance(
            target = CropTarget.Variant(seedId = 30213, fruitId = 121064),
            ratesBySeed = superiorRates,
            pityCommonCount = 4,
            surroundingTagCounts = mapOf(MutantColorTag.PURPLE to 4),
        )
        assertEquals(CropEventKind.KING, chance.event)
        assertEquals(CropRateSource.ASSUMPTION, chance.source)
        assertEquals(0.25, chance.conditionalOnKing ?: -1.0, 1e-6)
        assertEquals(0.02, chance.probability ?: -1.0, 1e-6)

        // 缺少保底档时焕彩目标返回 null 概率
        val unknownPity = CropFormationAndRadiantEngine.evaluateCropAttemptChance(
            target = CropTarget.Radiant(seedId = 30213),
            pityCommonCount = null,
        )
        assertNull(unknownPity.probability)

        // 观测值池化计算
        val pooled = CropFormationAndRadiantEngine.poolCropObservations(
            listOf(CropRate.Observation(4, 50), CropRate.Observation(6, 50)),
        )
        assertEquals(CropRate.Observation(10, 100), pooled)
    }

    // ==================== 3. 今日菜市窗口倒计时、200 上限分配与非当期亏损 ====================

    @Test
    fun marketWindowFollows12And20ResetBoundariesAcrossTimezones() {
        val utcPlus8 = ZoneOffset.ofHours(8)

        // 10:30 UTC+8 -> 处于昨晚 20:00 晚市窗口，距离今日 12:00 剩 1h30m
        val morningMs = Instant.from(LocalDate.of(2026, 4, 10).atTime(10, 30).atOffset(utcPlus8)).toEpochMilli()
        val morningWin = CropMarketCalculator.evaluateMarketWindow(morningMs, utcOffsetHours = 8)
        assertEquals(CropMarketSession.EVENING, morningWin.session)
        assertEquals("2026-04-09#20", morningWin.windowKey)
        assertEquals(12, morningWin.nextResetHour)
        assertEquals("01:30:00", CropMarketCalculator.formatCountdownHms(morningWin.remainingMs))

        // 12:00:00 UTC+8 整点切入午市窗口，距离 20:00 剩 8h00m
        val noonMs = Instant.from(LocalDate.of(2026, 4, 10).atTime(12, 0).atOffset(utcPlus8)).toEpochMilli()
        val noonWin = CropMarketCalculator.evaluateMarketWindow(noonMs, utcOffsetHours = 8)
        assertEquals(CropMarketSession.NOON, noonWin.session)
        assertEquals("2026-04-10#12", noonWin.windowKey)
        assertEquals(20, noonWin.nextResetHour)
        assertEquals("08:00:00", CropMarketCalculator.formatCountdownHms(noonWin.remainingMs))

        // 21:15:30 UTC+8 -> 晚市窗口，距离次日 12:00 剩 14h44m30s
        val nightMs = Instant.from(LocalDate.of(2026, 4, 10).atTime(21, 15, 30).atOffset(utcPlus8)).toEpochMilli()
        val nightWin = CropMarketCalculator.evaluateMarketWindow(nightMs, utcOffsetHours = 8)
        assertEquals(CropMarketSession.EVENING, nightWin.session)
        assertEquals("2026-04-10#20", nightWin.windowKey)
        assertEquals(12, nightWin.nextResetHour)
        assertEquals("14:44:30", CropMarketCalculator.formatCountdownHms(nightWin.remainingMs))
    }

    @Test
    fun marketSingleCropPlanEnforcesCapsFriendPriorityAndOffPeriodLoss() {
        val tomato = requireNotNull(CropCatalog.bySeedId(30213)) // base=24, king=300

        // 好友溢价高于本星：60 颗 -> 好友 50 颗 + 本星 10 颗
        val highFriend = CropMarketCalculator.evaluateCropMarketPlan(
            CropMarketPlanInput(
                crop = tomato,
                quantity = 60,
                isCurrentPeriod = true,
                ownPricePct = 135, // 32
                friendPricePct = 240, // 58
                dailyUsedSoFar = 0,
            ),
        )
        assertEquals(32, highFriend.ownUnitPrice)
        assertEquals(58, highFriend.friendUnitPrice)
        assertEquals(50, highFriend.sellFriendCount)
        assertEquals(10, highFriend.sellOwnCount)
        assertEquals(0, highFriend.remainingCount)
        assertEquals(50 * 58 + 10 * 32, highFriend.totalRevenue)
        assertEquals(50 * 32, highFriend.ownOnlyRevenue)
        assertEquals(highFriend.totalRevenue - highFriend.ownOnlyRevenue, highFriend.friendExtraGain)
        assertEquals(0, highFriend.nonCurrentLoss)
        assertEquals(MarketAdviceKind.HIGH_FRIEND, highFriend.adviceKind)
        assertEquals(MarketAdviceTone.SUCCESS, highFriend.adviceTone)

        // 每日 200 上限截断：今日已用 175 -> 仅能卖出 25 颗
        val cappedByDaily = CropMarketCalculator.evaluateCropMarketPlan(
            CropMarketPlanInput(
                crop = tomato,
                quantity = 60,
                isCurrentPeriod = true,
                ownPricePct = 210,
                friendPricePct = 150,
                dailyUsedSoFar = 175,
            ),
        )
        assertEquals(25, cappedByDaily.sellOwnCount)
        assertEquals(0, cappedByDaily.sellFriendCount)
        assertEquals(35, cappedByDaily.remainingCount)
        assertEquals(MarketAdviceKind.HIGH_OWN, cappedByDaily.adviceKind)

        // 非当期 5 折亏损警告
        val offPeriod = CropMarketCalculator.evaluateCropMarketPlan(
            CropMarketPlanInput(
                crop = tomato,
                quantity = 40,
                isCurrentPeriod = false,
                ownPricePct = 200, // full=48, discounted=24
                friendPricePct = 200,
                dailyUsedSoFar = 0,
            ),
        )
        assertEquals(24, offPeriod.ownUnitPrice)
        assertEquals(40 * 24, offPeriod.totalRevenue)
        assertEquals(40 * 24, offPeriod.nonCurrentLoss)
        assertEquals(MarketAdviceKind.OFF_PERIOD, offPeriod.adviceKind)
        assertEquals(MarketAdviceTone.WARNING, offPeriod.adviceTone)

        // 每日已满 200 -> 零出货与配额用尽提示
        val exhausted = CropMarketCalculator.evaluateCropMarketPlan(
            CropMarketPlanInput(crop = tomato, quantity = 30, dailyUsedSoFar = 200),
        )
        assertEquals(0, exhausted.sellOwnCount + exhausted.sellFriendCount)
        assertEquals(30, exhausted.remainingCount)
        assertEquals(MarketAdviceKind.DAILY_LIMIT_REACHED, exhausted.adviceKind)

        // 梦幻果王单价估算
        val kingMode = CropMarketCalculator.evaluateCropMarketPlan(
            CropMarketPlanInput(crop = tomato, quantity = 2, ownPricePct = 200, friendPricePct = 100, useKingUnit = true),
        )
        assertEquals(300, kingMode.unitBasePrice)
        assertEquals(600, kingMode.ownUnitPrice)
        assertEquals(1200, kingMode.totalRevenue)
    }

    @Test
    fun marketMultiCropMaximizeDailyProfitRespects200CapAndPerCrop50Limits() {
        val tomato = requireNotNull(CropCatalog.bySeedId(30213)) // base 24
        val melon = requireNotNull(CropCatalog.bySeedId(120006)) // base 24
        val wheat = requireNotNull(CropCatalog.bySeedId(30212)) // base 12

        // 合计 300 颗待售，剩余每日额度 120 颗（今日已用 80）
        // 报价单价：
        // - 番茄友邻 250% = 60 (50颗), 本星 125% = 30 (50颗)
        // - 甜瓜本星 200% = 48 (50颗), 友邻 150% = 36 (50颗)
        // - 小麦友邻 250% = 30 (50颗), 本星 100% = 12 (50颗)
        // 最优 120 颗应选：番茄友邻 50 (@60) + 甜瓜本星 50 (@48) + 甜瓜友邻 20 (@36) = 3000 + 2400 + 720 = 6120
        val batch = CropMarketCalculator.maximizeDailyProfit(
            offers = listOf(
                CropMarketStockOffer(tomato, quantity = 100, ownPricePct = 125, friendPricePct = 250),
                CropMarketStockOffer(melon, quantity = 100, ownPricePct = 200, friendPricePct = 150),
                CropMarketStockOffer(wheat, quantity = 100, ownPricePct = 100, friendPricePct = 250),
            ),
            dailyUsedSoFar = 80,
        )

        assertEquals(120, batch.totalSoldCount)
        assertEquals(0, batch.remainingDailyQuota)
        assertEquals(6120, batch.totalRevenue)
        assertEquals(0, batch.totalNonCurrentLoss)

        val tomatoLine = batch.lines[0]
        assertEquals(0, tomatoLine.sellOwnCount)
        assertEquals(50, tomatoLine.sellFriendCount)
        assertEquals(50, tomatoLine.remainingCount)

        val melonLine = batch.lines[1]
        assertEquals(50, melonLine.sellOwnCount)
        assertEquals(20, melonLine.sellFriendCount)
        assertEquals(30, melonLine.remainingCount)

        val wheatLine = batch.lines[2]
        assertEquals(0, wheatLine.sellOwnCount)
        assertEquals(0, wheatLine.sellFriendCount)
        assertEquals(100, wheatLine.remainingCount)
    }

    // ==================== 4. 按账号隔离哈希持久化与双损坏保护 ====================

    @Test
    fun progressStoreIsolatesAccountsHashesRawUidAndPersistsAcrossReload() {
        val dir = tempFolder.newFolder("crop_progress_test")
        val rawUid = "100869999"
        val hashedAcct = "acct_0123456789abcdef"

        val store = CropProgressStore(rootDir = dir, clock = { 123_456L })
        val defaultFile = store.fileForAccount("default")
        val hashedFile = store.fileForAccount(hashedAcct)
        val rawUidFile = store.fileForAccount(rawUid)

        assertEquals("default.json", defaultFile.name)
        assertEquals("$hashedAcct.json", hashedFile.name)
        assertTrue(rawUidFile.name.startsWith("crop_"))
        assertFalse("Filename must never contain plaintext UID", rawUidFile.absolutePath.contains(rawUid))

        // 分别向两个账号写入不同果实、种植等级与保底计数
        assertTrue(store.setCropAllOwned(rawUid, 30212, owned = true).writeResult.ok)
        assertTrue(store.setPlantingLevel(rawUid, 12).writeResult.ok)
        assertTrue(store.setRadiantPityCount(rawUid, 3).writeResult.ok)

        assertTrue(store.toggleFruit(hashedAcct, 30220).writeResult.ok)
        assertTrue(store.setPlantingLevel(hashedAcct, 99).writeResult.ok) // 夹紧至 12
        assertTrue(store.setRadiantPityCount(hashedAcct, -2).writeResult.ok) // 夹紧至 0

        // 文件正文同样不含明文 UID
        val rawText = rawUidFile.readText(StandardCharsets.UTF_8)
        assertFalse("File body must never contain plaintext UID", rawText.contains(rawUid))

        // 重新实例化 Store 验证磁盘重载与账号隔离
        val reloaded = CropProgressStore(rootDir = dir, clock = { 200_000L })
        val stateA = reloaded.load(rawUid)
        val stateB = reloaded.load(hashedAcct)

        assertEquals(9, stateA.ownedCount)
        assertEquals(4, stateA.ownedRadiantCount())
        assertEquals(12, stateA.plantingLevel)
        assertEquals(3, stateA.radiantPityCount)

        assertEquals(setOf(30220), stateB.ownedFruitIds)
        assertEquals(12, stateB.plantingLevel)
        assertEquals(0, stateB.radiantPityCount)

        // 清空果实保留等级与保底，并支持撤销恢复
        val savedIds = stateA.ownedFruitIds
        val cleared = reloaded.clearOwnedFruits(rawUid)
        assertTrue(cleared.writeResult.ok)
        assertTrue(cleared.state.ownedFruitIds.isEmpty())
        assertEquals(12, cleared.state.plantingLevel)
        assertEquals(3, cleared.state.radiantPityCount)

        val restored = reloaded.restoreOwnedFruits(rawUid, savedIds)
        assertTrue(restored.writeResult.ok)
        assertEquals(savedIds, restored.state.ownedFruitIds)
    }

    @Test
    fun progressStoreFailsClosedOnDualCorruptionUntilExplicitClearAndUnblock() {
        val dir = tempFolder.newFolder("crop_progress_corrupt")
        val acct = "acct_fedcba9876543210"
        val store1 = CropProgressStore(rootDir = dir, clock = { 10_000L })
        assertTrue(store1.toggleFruit(acct, 30215).writeResult.ok)
        assertTrue(store1.toggleFruit(acct, 30220).writeResult.ok)

        val primary = store1.fileForAccount(acct)
        val backup = AtomicFileStore.backupFileFor(primary)
        primary.writeText("{corrupted_primary", StandardCharsets.UTF_8)
        backup.writeText("{corrupted_backup", StandardCharsets.UTF_8)

        val store2 = CropProgressStore(rootDir = dir, clock = { 20_000L })
        val loaded = store2.load(acct)
        assertTrue(loaded.ownedFruitIds.isEmpty())
        assertTrue(store2.isPersistBlocked(acct))

        // 写保护期间静默写盘必须被阻断并暴露失败结果
        val blockedWrite = store2.toggleFruit(acct, 30215)
        assertFalse(blockedWrite.writeResult.ok)

        // 显式重置后解除写保护并恢复正常持久化
        val resetRes = store2.clearAndUnblock(acct)
        assertTrue(resetRes.ok)
        assertFalse(store2.isPersistBlocked(acct))
        assertTrue(store2.toggleFruit(acct, 30215).writeResult.ok)
    }

    // ==================== 5. ViewModel 交互联动测试 ====================

    @Test
    fun viewModelCoordinatesSearchNineGridUndoAndMarketBasket() = runTest {
        val store = CropProgressStore(rootDir = null, clock = { 50_000L })
        val registryFlow = MutableStateFlow(
            AccountRegistrySnapshot(
                activeAccountKey = "acct_1111222233334444",
                accounts = listOf(
                    AccountProfileEntry(accountKey = "acct_1111222233334444", slotNumber = 1, alias = "Main"),
                    AccountProfileEntry(accountKey = "acct_5555666677778888", slotNumber = 2, alias = "Alt"),
                ),
            ),
        )
        val vm = CropWorkbenchViewModel(
            progressStore = store,
            cookingLoader = { CropCookingLinkBundle() },
            accountRegistryFlow = registryFlow,
            initialTab = CropWorkbenchTab.HANDBOOK,
            ioDispatcher = testDispatcher,
            clock = { 1_700_000_000_000L },
            autoTick = false,
        )
        advanceUntilIdle()

        // 拼音搜索 + 标记已种植 + 已种筛选
        vm.updateQuery("fq") // 番茄
        assertTrue(vm.uiState.value.visibleRows.any { it.crop.seedId == 30213 })
        vm.toggleFruitOwned(30220) // 番茄普通果实
        advanceUntilIdle()
        vm.updateQuery("")
        vm.selectProgressFilter(CropProgressFilter.OWNED)
        assertEquals(listOf(30213), vm.uiState.value.visibleRows.map { it.crop.seedId })

        // 清空 + 撤销恢复
        vm.clearAllOwnedFruits()
        advanceUntilIdle()
        assertEquals(0, vm.uiState.value.progress.ownedCount)
        assertNotNull(vm.uiState.value.undoOwnedFruitIds)
        vm.undoLastClearOrBatch()
        advanceUntilIdle()
        assertEquals(1, vm.uiState.value.progress.ownedCount)

        // 九宫格模拟器：点击中心格无变化，点击外圈格更新颜色与概率
        vm.selectRadiantCrop(30213, 3) // 番茄紫霓果王
        vm.selectBrush(MutantColorTag.PURPLE)
        vm.tapNineGridCell(CropFormationAndRadiantEngine.NINE_GRID_CENTER_INDEX)
        assertEquals(0, vm.uiState.value.outerPlacedCount)
        for (idx in listOf(0, 1, 2, 3)) {
            vm.tapNineGridCell(idx)
        }
        assertEquals(4, vm.uiState.value.outerPlacedCount)
        assertTrue(vm.uiState.value.radiantEval.entries[3].boosted)

        // 菜市对比清单添加与汇总
        vm.selectMarketCrop(30213)
        vm.setMarketQuantity(40)
        vm.setMarketOwnPricePct(150)
        vm.setMarketFriendPricePct(250)
        vm.addCurrentToMarketBasket()
        assertEquals(1, vm.uiState.value.marketBatchPlan.lines.size)
        assertEquals(40, vm.uiState.value.marketBatchPlan.totalSoldCount)
    }

    @Test
    fun adjustSurroundingTagClampsTotalAcrossAllSixColorsToMaxEight() = runTest {
        val store = CropProgressStore(rootDir = null, clock = { 60_000L })
        val vm = CropWorkbenchViewModel(
            progressStore = store,
            cookingLoader = { CropCookingLinkBundle() },
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            ioDispatcher = testDispatcher,
            autoTick = false,
        )
        advanceUntilIdle()

        vm.adjustSurroundingTag(MutantColorTag.RED, 5)
        vm.adjustSurroundingTag(MutantColorTag.BLUE, 5) // 剩余仅 3 格，应被夹紧为 3
        vm.adjustSurroundingTag(MutantColorTag.GREEN, 2) // 已满 8 格，应被夹紧为 0

        val tags = vm.uiState.value.surroundingTags
        assertEquals(5, tags[MutantColorTag.RED])
        assertEquals(3, tags[MutantColorTag.BLUE])
        assertEquals(0, tags[MutantColorTag.GREEN])
        assertEquals(8, tags.values.sum())
        assertEquals(8, vm.uiState.value.outerPlacedCount)

        // 减少 2 格红色后，绿色最多可增加 2 格
        vm.adjustSurroundingTag(MutantColorTag.RED, -2)
        vm.adjustSurroundingTag(MutantColorTag.GREEN, 4)
        val afterTags = vm.uiState.value.surroundingTags
        assertEquals(3, afterTags[MutantColorTag.RED])
        assertEquals(3, afterTags[MutantColorTag.BLUE])
        assertEquals(2, afterTags[MutantColorTag.GREEN])
        assertEquals(8, afterTags.values.sum())
    }

    @Test
    fun viewModelReusesSingletonRecipeCollectionStoreAndRefreshesOnAccountSwitch() = runTest {
        val dirA = tempFolder.newFolder("crop_recipe_acct_a")
        val dirB = tempFolder.newFolder("crop_recipe_acct_b")
        val singletonStore = RecipeCollectionStore(initialDir = dirA, deferInitialLoad = true)
        assertTrue(singletonStore.setCollected("番茄炒蛋", true).isSuccess)

        val storeB = RecipeCollectionStore(initialDir = dirB, deferInitialLoad = true)
        assertTrue(storeB.setCollected("蓝莓派", true).isSuccess)

        val acctA = "acct_1111222233334444"
        val acctB = "acct_5555666677778888"
        val registryFlow = MutableStateFlow(
            AccountRegistrySnapshot(
                activeAccountKey = acctA,
                accounts = listOf(
                    AccountProfileEntry(accountKey = acctA, slotNumber = 1, alias = "A"),
                    AccountProfileEntry(accountKey = acctB, slotNumber = 2, alias = "B"),
                ),
            ),
        )

        val vm = CropWorkbenchViewModel(
            progressStore = CropProgressStore(rootDir = null),
            cookingLoader = { CropCookingLinkBundle() },
            accountRegistryFlow = registryFlow,
            ioDispatcher = testDispatcher,
            autoTick = false,
            recipeCollectionStore = singletonStore,
            recipeCollectedIdsLoader = { key ->
                if (key == acctB) storeB.ensureLoaded().collectedIds else singletonStore.ensureLoaded().collectedIds
            },
        )
        advanceUntilIdle()
        assertEquals(setOf("番茄炒蛋"), vm.uiState.value.cookingBundle.collectedRecipeIds)

        // 单例 Store 实时更新自动同步至当前账号的详情弹窗收集态
        assertTrue(singletonStore.setCollected("玉米浓汤", true).isSuccess)
        advanceUntilIdle()
        assertEquals(setOf("番茄炒蛋", "玉米浓汤"), vm.uiState.value.cookingBundle.collectedRecipeIds)

        // 工作台内切号后，关联菜谱收集态立即切换为目标账号，消除跨号串显
        vm.selectAccount(acctB)
        advanceUntilIdle()
        assertEquals(setOf("蓝莓派"), vm.uiState.value.cookingBundle.collectedRecipeIds)

        // 切回账号 A 后恢复账号 A 的菜谱收集态
        vm.selectAccount(acctA)
        advanceUntilIdle()
        assertEquals(setOf("番茄炒蛋", "玉米浓汤"), vm.uiState.value.cookingBundle.collectedRecipeIds)
    }

    @Test
    fun rapidToggleFollowedByBatchUsesAtomicPreviousOwnedSnapshotForUndo() = runTest {
        val store = CropProgressStore(rootDir = null, clock = { 70_000L })
        val vm = CropWorkbenchViewModel(
            progressStore = store,
            cookingLoader = { CropCookingLinkBundle() },
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            ioDispatcher = testDispatcher,
            autoTick = false,
        )
        advanceUntilIdle()

        // 连续并发发起 toggle + 全选番茄（未等待前者完成）：Mutex + Store ioLock 原子快照保证撤销恢复到 toggle 后的真实态
        vm.toggleFruitOwned(30215) // 小麦普通果实
        vm.setCropAllOwned(30213, owned = true) // 番茄全 9 形态
        advanceUntilIdle()

        assertEquals(10, vm.uiState.value.progress.ownedCount)
        assertEquals(setOf(30215), vm.uiState.value.undoOwnedFruitIds)

        vm.undoLastClearOrBatch()
        advanceUntilIdle()
        assertEquals(setOf(30215), vm.uiState.value.progress.ownedFruitIds)
    }

    @Test
    fun marketCountdownFlowOnlyTicksOnMarketTabAndRefreshesImmediatelyOnEntry() = runTest(testDispatcher) {
        var now = 1_000L
        val vm = CropWorkbenchViewModel(
            progressStore = CropProgressStore(rootDir = null),
            cookingLoader = { CropCookingLinkBundle() },
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            initialTab = CropWorkbenchTab.HANDBOOK,
            ioDispatcher = testDispatcher,
            clock = { now },
            autoTick = true,
        )
        try {
            runCurrent()
            assertEquals(1_000L, vm.marketNowMs.value)

            // 非菜市页签停留 3 秒：marketNowMs 不推进（避免每秒触发非菜市页签重组）
            now = 4_000L
            advanceTimeBy(3_000L)
            runCurrent()
            assertEquals(1_000L, vm.marketNowMs.value)

            // 切入 MARKET 页签立即刷新一次当前时钟
            now = 5_000L
            vm.selectTab(CropWorkbenchTab.MARKET)
            assertEquals(5_000L, vm.marketNowMs.value)

            // 停留在 MARKET 页签 1 秒后推进
            now = 6_000L
            advanceTimeBy(1_000L)
            runCurrent()
            assertEquals(6_000L, vm.marketNowMs.value)

            // 切离 MARKET 页签后停止推进
            vm.selectTab(CropWorkbenchTab.PROGRESS)
            now = 9_000L
            advanceTimeBy(3_000L)
            runCurrent()
            assertEquals(6_000L, vm.marketNowMs.value)
        } finally {
            vm.viewModelScope.cancel()
        }
    }
}
