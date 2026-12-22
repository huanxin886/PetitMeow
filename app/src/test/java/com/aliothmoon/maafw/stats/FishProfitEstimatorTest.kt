package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.parsePetitMetricLine
import java.io.File
import java.time.ZoneId
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class FishProfitEstimatorTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/fish_prices.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    private fun loadBundledAssetFile(): File =
        File(locateRepoRoot(), "app/src/main/assets/$FISH_PRICES_ASSET_PATH")

    private fun loadBundledEstimator(): FishProfitEstimator =
        FishProfitEstimator.fromFile(loadBundledAssetFile())

    @Test
    fun bundledAssetLoadsCleanlyAndContainsPureNumericSchemaOnly() {
        val assetFile = loadBundledAssetFile()
        assertTrue("Bundled fish_prices.json must exist", assetFile.isFile)
        val rawBytes = assetFile.readBytes()
        assertFalse("fish_prices.json must be LF without CR", rawBytes.contains('\r'.code.toByte()))
        assertFalse(
            "fish_prices.json must not contain UTF-8 BOM",
            rawBytes.size >= 3 &&
                rawBytes[0] == 0xEF.toByte() &&
                rawBytes[1] == 0xBB.toByte() &&
                rawBytes[2] == 0xBF.toByte(),
        )

        val rawText = rawBytes.toString(Charsets.UTF_8)
        // 版权合规守卫：仅纯数值回收价与时鱼汤标记，禁止混入图片、学名或描述文案字段
        assertFalse(rawText.contains("\"description\""))
        assertFalse(rawText.contains("\"image\""))
        assertFalse(rawText.contains("\"scientificName\""))

        val estimator = FishProfitEstimator.fromJson(rawText)
        assertEquals(139, estimator.catalogSize)
        assertEquals(125, estimator.soupEligibleCatalogSize)
        assertEquals("20261208-g1.0.0-f43-r001", estimator.datasetVersion)
        assertEquals("1.0.0", estimator.gameVersion)
        assertEquals("loomix.fun", estimator.source)
        assertEquals("CC BY-NC-SA 4.0", estimator.license)
    }

    @Test
    fun bundledCatalogCoversAll139AquaticAnd140Of142CoreFishWithUnpricedFallback() {
        val estimator = loadBundledEstimator()

        val goldHits = FishRarityCatalog.GOLD_FISH_NAMES.count { estimator.lookupPrice(it) != null }
        val purpleHits = FishRarityCatalog.PURPLE_FISH_NAMES.count { estimator.lookupPrice(it) != null }
        val normalMisses = FishRarityCatalog.NORMAL_FISH_NAMES.filter { estimator.lookupPrice(it) == null }
        val extraHits = FishRarityCatalog.EXTRA_FISH_NAMES.count { estimator.lookupPrice(it) != null }

        assertEquals(41, goldHits)
        assertEquals(68, purpleHits)
        assertEquals(setOf("潜水艇河鲀", "裸胸鳝"), normalMisses.toSet())
        assertEquals(31, FishRarityCatalog.NORMAL_FISH_NAMES.size - normalMisses.size)
        assertEquals(140, goldHits + purpleHits + (FishRarityCatalog.NORMAL_FISH_NAMES.size - normalMisses.size))
        assertEquals(0, extraHits)
    }

    @Test
    fun aliasAndOcrNormalizationMapKnownVariantsAccurately() {
        val estimator = loadBundledEstimator()

        val wrasseCanonical = estimator.lookupPrice("黄金突额隆头鱼")
        val wrasseLoomix = estimator.lookupPrice("金黄突额隆头鱼")
        assertNotNull(wrasseCanonical)
        assertEquals(wrasseCanonical, wrasseLoomix)
        assertEquals(listOf(192, 211, 250), wrasseCanonical!!.prices)
        assertFalse(wrasseCanonical.canSoup)

        val grassCarp = estimator.lookupPrice("草鱼")
        val yunguoCarp = estimator.lookupPrice("云果的草鱼")
        assertNotNull(grassCarp)
        assertEquals(grassCarp, yunguoCarp)
        assertEquals(listOf(14, 15, 18), grassCarp!!.prices)
        assertTrue(grassCarp.canSoup)

        // 繁简与 OCR 错别字别名也能命中定价
        val pufferAlias = estimator.lookupPrice("虎河豚")
        val pufferCanonical = estimator.lookupPrice("虎河鲀")
        assertNotNull(pufferAlias)
        assertEquals(pufferCanonical, pufferAlias)
        assertEquals(listOf(33, 36, 43), pufferAlias!!.prices)

        val tradGold = estimator.lookupPrice("紅月雷龍")
        assertNotNull(tradGold)
        assertEquals(estimator.lookupPrice("红月雷龙"), tradGold)

        // 空白与无价占位严格返回 null
        assertNull(estimator.lookupPrice(""))
        assertNull(estimator.lookupPrice("   "))
        assertNull(estimator.lookupPrice("潜水艇河鲀"))
        assertNull(estimator.lookupPrice("裸胸鳝"))
        assertNull(estimator.lookupPrice("金龙鱼"))
    }

    @Test
    fun singleFishEstimateRespectsStarWeightsAndGuardsZeroWeights() {
        val estimator = loadBundledEstimator()
        // 草鱼价格 [14, 15, 18]
        val defaultEst = estimator.estimateSingleFish("草鱼", quantity = 10, options = FishProfitOptions(
            starWeights = StarWeights.DEFAULT,
            soupTier = SoupProficiencyTier.BEGINNER,
        ))
        // 10 * (14*0.65 + 15*0.30 + 18*0.05) = 10 * (9.1 + 4.5 + 0.9) = 145
        assertEquals(145L, defaultEst.directSellCoins)
        assertEquals(145L, defaultEst.estimatedCoins)
        assertEquals(140L, defaultEst.minCoins)
        assertEquals(180L, defaultEst.maxCoins)
        assertEquals(10, defaultEst.pricedCount)
        assertEquals(0, defaultEst.unpricedCount)
        assertEquals(10, defaultEst.soupEligibleCount)
        assertEquals(5, defaultEst.soupPotCount)
        assertTrue(defaultEst.isEstimateOnly)

        // 1/2/3 星均权估算: (14 + 15 + 18) / 3 = 15.6667 -> 3 条 = 47
        val equalEst = estimator.estimateSingleFish("草鱼", quantity = 3, options = FishProfitOptions(
            starWeights = StarWeights.EQUAL,
            soupTier = SoupProficiencyTier.BEGINNER,
        ))
        assertEquals(47L, equalEst.directSellCoins)
        assertEquals(47L, equalEst.estimatedCoins)

        // 1 星保底: 14 * 4 = 56
        val conservativeEst = estimator.estimateSingleFish("草鱼", quantity = 4, options = FishProfitOptions(
            starWeights = StarWeights.CONSERVATIVE,
            soupTier = SoupProficiencyTier.BEGINNER,
        ))
        assertEquals(56L, conservativeEst.directSellCoins)

        // 非法全零权重回退默认 65/30/5，防除零 NaN
        val zeroWeightEst = estimator.estimateSingleFish("草鱼", quantity = 10, options = FishProfitOptions(
            starWeights = StarWeights(0, 0, 0),
            soupTier = SoupProficiencyTier.BEGINNER,
        ))
        assertEquals(145L, zeroWeightEst.directSellCoins)
    }

    @Test
    fun soupPairingPrioritizesHigherValueFishAndLeavesCheapestOddFishDirect() {
        val estimator = loadBundledEstimator()
        val tigerGrouper = estimator.lookupPrice("老虎斑")!! // 普通品质且可入锅，高单价
        val grassCarp = estimator.lookupPrice("草鱼")!!     // 普通品质且可入锅，较低单价
        assertTrue(tigerGrouper.canSoup && grassCarp.canSoup)
        assertTrue(tigerGrouper.star1Price > grassCarp.star1Price)

        val options = FishProfitOptions(
            starWeights = StarWeights.CONSERVATIVE, // 1 星固定价便于手算精确校验
            soupTier = SoupProficiencyTier.PERFECT, // 1.2x
            soupScope = SoupScope.NORMAL_ONLY,
        )
        // 2 条老虎斑 + 1 条草鱼 = 3 条可入锅 -> 1 锅消耗 2 条老虎斑，落单草鱼直卖
        val est = estimator.estimateCounts(
            fishCounts = mapOf("老虎斑" to 2, "草鱼" to 1),
            options = options,
        )
        val directExpected = tigerGrouper.star1Price * 2L + grassCarp.star1Price.toLong()
        val soupExpected = Math.round(tigerGrouper.star1Price * 2 * 1.2 + grassCarp.star1Price)
        assertEquals(directExpected, est.directSellCoins)
        assertEquals(soupExpected, est.soupStrategyCoins)
        assertEquals(soupExpected, est.estimatedCoins)
        assertEquals(soupExpected - directExpected, est.soupBonusCoins)
        assertEquals(1, est.soupPotCount)
        assertEquals(2, est.soupCookedFishCount)
        assertEquals(3, est.soupEligibleCount)

        // ALL_ELIGIBLE 下允许可入锅金鱼（蓝鳍金枪鱼）煮汤，不可入锅鱼（赤魟 / 黄金突额隆头鱼）仍排除
        val allEligibleEst = estimator.estimateCounts(
            fishCounts = mapOf("蓝鳍金枪鱼" to 2, "赤魟" to 2, "黄金突额隆头鱼" to 2),
            options = options.copy(soupScope = SoupScope.ALL_ELIGIBLE),
        )
        assertEquals(6, allEligibleEst.pricedCount)
        assertEquals(2, allEligibleEst.soupEligibleCount)
        assertEquals(1, allEligibleEst.soupPotCount)
        assertEquals(2, allEligibleEst.soupCookedFishCount)
        // 仅 2 条蓝鳍金枪鱼入锅享受 +20%：185 * 2 * 0.2 = 74
        assertEquals(74L, allEligibleEst.soupBonusCoins)
    }

    @Test
    fun radiantPolicyAndUnpricedFallbackPreserveExactCatchConservation() {
        val estimator = loadBundledEstimator()
        // 4 条已知鱼（其中 1 条蓝鳍金枪鱼焕彩）、1 条无价占位、1 条扩展鱼、2 条未识别鱼 = 总计 8 条
        val fishCounts = mapOf(
            "蓝鳍金枪鱼" to 2,
            "草鱼" to 2,
            "潜水艇河鲀" to 1,
            "金龙鱼" to 1,
        )
        val radiantCounts = mapOf("蓝鳍金枪鱼" to 1)

        val keepEst = estimator.estimateCounts(
            fishCounts = fishCounts,
            radiantFishCounts = radiantCounts,
            totalCatches = 8,
            totalRadiantCatches = 1,
            options = FishProfitOptions(
                starWeights = StarWeights.CONSERVATIVE,
                soupTier = SoupProficiencyTier.BEGINNER,
                radiantPolicy = RadiantPolicy.KEEP,
            ),
        )
        assertEquals(8, keepEst.totalCatches)
        assertEquals(3, keepEst.pricedCount)          // 1 非焕彩蓝鳍金枪鱼 + 2 草鱼
        assertEquals(1, keepEst.excludedRadiantCount) // 1 焕彩保留
        assertEquals(4, keepEst.unpricedCount)        // 1 占位 + 1 扩展 + 2 未识别
        assertEquals(keepEst.totalCatches, keepEst.pricedCount + keepEst.unpricedCount + keepEst.excludedRadiantCount)
        assertEquals(185L + 14L * 2L, keepEst.directSellCoins)

        val sellEst = estimator.estimateCounts(
            fishCounts = fishCounts,
            radiantFishCounts = radiantCounts,
            totalCatches = 8,
            totalRadiantCatches = 1,
            options = FishProfitOptions(
                starWeights = StarWeights.CONSERVATIVE,
                soupTier = SoupProficiencyTier.PERFECT,
                soupScope = SoupScope.ALL_ELIGIBLE,
                radiantPolicy = RadiantPolicy.SELL_STAR3,
            ),
        )
        assertEquals(4, sellEst.pricedCount)
        assertEquals(0, sellEst.excludedRadiantCount)
        assertEquals(1, sellEst.radiantSoldCount)
        assertEquals(4, sellEst.unpricedCount)
        // 焕彩按 3 星直卖 241，绝不入锅煮汤；剩余 1 蓝鳍金枪鱼 + 2 草鱼共 3 条合规鱼凑 1 锅（1 蓝鳍 + 1 草鱼）
        assertEquals(241L + 185L + 14L * 2L, sellEst.directSellCoins)
        assertEquals(1, sellEst.soupPotCount)
        assertEquals(3, sellEst.soupEligibleCount)

        // 纯无价鱼场次不伪造 0 元已定价
        val allUnpriced = estimator.estimateCounts(
            fishCounts = mapOf("潜水艇河鲀" to 2, "金龙鱼" to 1),
            totalCatches = 5,
        )
        assertFalse(allUnpriced.hasPricedData)
        assertTrue(allUnpriced.hasUnpricedData)
        assertEquals(0L, allUnpriced.estimatedCoins)
        assertEquals(0, allUnpriced.pricedCount)
        assertEquals(5, allUnpriced.unpricedCount)
    }

    @Test
    fun emptySessionDayAndStoreProfitSummaryQueriesWorkEndToEnd() {
        val estimator = loadBundledEstimator()

        // 空场次与空快照
        val emptySessionEst = estimator.estimateSession(
            FishingSessionRecord(
                sessionId = "empty_1",
                dayKey = "2026-12-12",
                mode = FishingMode.COASTAL.wire,
                startedAtMs = 1_000L,
                updatedAtMs = 2_000L,
            ),
        )
        assertEquals(0L, emptySessionEst.estimatedCoins)
        assertEquals(0, emptySessionEst.pricedCount)
        assertEquals(0, emptySessionEst.unpricedCount)
        assertTrue(emptySessionEst.isEstimateOnly)
        assertEquals(0L, estimator.estimateSnapshot(FishingLedgerSnapshot.EMPTY).estimatedCoins)

        // 联动 FishingStatsStore 只读查询 API
        val shanghai = ZoneId.of("Asia/Shanghai")
        var nowMs = ZonedDateTime.of(2026, 12, 12, 10, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        val runStart = nowMs
        val store = FishingStatsStore(File(tempFolder.root, "profit_store"), clock = { nowMs }, zoneId = shanghai)
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"p1"}""")!!)
        nowMs += 30_000L
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"p1","fish_name":"云果的草鱼","casts":1,"catches":1,"duration_s":30.0}""")!!)
        nowMs += 30_000L
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"p1","fish_name":"草鱼","casts":2,"catches":2,"duration_s":60.0}""")!!)
        nowMs += 30_000L
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"p1","fish_name":"裸胸鳝","casts":3,"catches":3,"duration_s":90.0}""")!!)
        nowMs += 10_000L
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"p1","status":"completed","casts":3,"catches":3,"duration_s":100.0}""")!!)

        val todayCombined = store.queryTodaySummaryWithProfit(
            estimator = estimator,
            options = FishProfitOptions(
                starWeights = StarWeights.CONSERVATIVE,
                soupTier = SoupProficiencyTier.PROFICIENT,
            ),
        )
        assertEquals(3, todayCombined.summary.catches)
        assertEquals(2, todayCombined.profit.pricedCount)
        assertEquals(1, todayCombined.profit.unpricedCount)
        assertEquals(2, todayCombined.profit.soupEligibleCount)
        assertEquals(1, todayCombined.profit.soupPotCount)
        // 2 条草鱼（含 云果的草鱼 映射）1★价 28，煮 1.1x 时鱼汤 = round(30.8) = 31
        assertEquals(28L, todayCombined.profit.directSellCoins)
        assertEquals(31L, todayCombined.profit.estimatedCoins)
        assertEquals(3L, todayCombined.profit.soupBonusCoins)

        val runCombined = store.queryRunSummaryWithProfit(
            windowStartMs = runStart,
            windowEndMs = nowMs,
            estimator = estimator,
            options = FishProfitOptions(
                starWeights = StarWeights.CONSERVATIVE,
                soupTier = SoupProficiencyTier.PROFICIENT,
            ),
        )
        assertEquals(todayCombined, runCombined)

        val dayEst = estimator.estimateDay(store.snapshot().days.getValue("2026-12-12"), FishProfitOptions(
            starWeights = StarWeights.CONSERVATIVE,
            soupTier = SoupProficiencyTier.PROFICIENT,
        ))
        assertEquals(todayCombined.profit, dayEst)
    }

    @Test
    fun coinFormattingHandlesBoundariesCleanly() {
        assertEquals("0", FishProfitEstimator.formatCoins(0L))
        assertEquals("0", FishProfitEstimator.formatCoins(-42L))
        assertEquals("999", FishProfitEstimator.formatCoins(999L))
        assertEquals("12,345", FishProfitEstimator.formatCoins(12_345L))
        assertEquals("1,200 - 1,560", FishProfitEstimator.formatCoinsRange(1_200L, 1_560L))
        assertEquals("500 - 500", FishProfitEstimator.formatCoinsRange(500L, 200L))
    }

    @Test
    fun fishProfitEstimatorAttributesSoupNetGainPerSpecies() {
        val estimator = FishProfitEstimator.fromJson(
            """
            {
              "datasetVersion": "test",
              "items": [
                {"name": "鲫鱼", "rarity": "normal", "prices": [100, 200, 300], "canSoup": true},
                {"name": "鲤鱼", "rarity": "normal", "prices": [50, 100, 150], "canSoup": true}
              ]
            }
            """.trimIndent(),
        )
        // 3 条鱼 -> 1 锅（2 条高价鱼：2 条鲫鱼入锅，1 条鲤鱼落单直卖）
        val estimate = estimator.estimateCounts(
            fishCounts = mapOf("鲫鱼" to 2, "鲤鱼" to 1),
            options = FishProfitOptions(
                starWeights = StarWeights.CONSERVATIVE, // 1★: 鲫鱼=100, 鲤鱼=50
                soupTier = SoupProficiencyTier.PERFECT, // 1.2x -> +20%
            ),
        )
        assertEquals(1, estimate.soupPotCount)
        assertEquals(40L, estimate.soupBonusCoins)
        assertEquals(40L, estimate.soupNetGainBySpecies["鲫鱼"])
        assertNull(estimate.soupNetGainBySpecies["鲤鱼"])
    }
}
