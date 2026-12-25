package com.aliothmoon.maafw.ui.stats.charts

import com.aliothmoon.maafw.stats.FishPriceEntry
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishRarityCatalog
import com.aliothmoon.maafw.stats.FishingDaySummary
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKindSummary
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.stats.RadiantNormalSplit
import com.aliothmoon.maafw.stats.SpeciesStatItem
import com.aliothmoon.maafw.stats.calcSharePct
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/** 趋势折线图四类核心指标（对齐上游 #720 / #712 / #602）。 */
enum class TrendCurveKind {
    CATCHES,
    HOURLY_RATE,
    ESTIMATED_PROFIT,
    RARE_RATE,
}

/** 环比基准：分次视图对比「上一场」，按日/今日视图对比「昨天」。 */
enum class ComparisonBaseline {
    PREV_SESSION,
    YESTERDAY,
}

data class TrendPoint(
    val label: String,
    val value: Double,
    val subLabel: String = "",
)

data class PeriodDelta(
    val currentValue: Double,
    val previousValue: Double?,
    val delta: Double?,
    val pctChange: Double?,
)

data class PeriodComparison(
    val baseline: ComparisonBaseline,
    val catches: PeriodDelta,
    val hourlyRate: PeriodDelta,
    val estimatedProfit: PeriodDelta,
    val rareRatePct: PeriodDelta,
)

/** G-19 焕彩 / 普通分组图表聚合维度。 */
enum class RadiantSplitGroupMode {
    BY_DAY,
    BY_MODE,
    BY_SESSION,
}

/** 单个分组柱状条（普通段 + 焕彩段堆叠）。 */
data class RadiantSplitBarPoint(
    val label: String,
    val total: Int,
    val radiant: Int,
    val regular: Int,
    val subLabel: String = "",
) {
    val radiantSharePct: Double get() = calcSharePct(radiant, total)
}

data class SpeciesSplitCounts(
    val name: String,
    val rarity: FishRarity,
    val total: Int,
    val radiant: Int,
    val normal: Int,
)

data class FishPriceCardData(
    val name: String,
    val rarity: FishRarity,
    val priceEntry: FishPriceEntry?,
    val expectedUnitPrice: Double?,
    val sessionNormal: Int,
    val sessionRadiant: Int,
    val todayNormal: Int,
    val todayRadiant: Int,
    val allTimeTotal: Int,
    val allTimeRadiant: Int,
    val speciesSpec: HarvestSpeciesSpec? = null,
)

/**
 * 纯 Kotlin 统计图表与环比计算引擎（零 Android/Compose 依赖，便于 JVM 单测全覆盖）。
 */
object FishingStatsChartCalculator {
    private val sessionTimeFmt: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm")

    fun buildSessionCurvePoints(
        sessions: List<FishingSessionRecord>,
        kind: TrendCurveKind,
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
        maxPoints: Int = 20,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): List<TrendPoint> {
        if (sessions.isEmpty()) return emptyList()
        val ordered = sessions
            .sortedBy { it.startedAtMs }
            .takeLast(maxPoints.coerceAtLeast(1))
        return ordered.mapIndexed { idx, rec ->
            val timeStr = runCatching {
                Instant.ofEpochMilli(rec.startedAtMs).atZone(zoneId).format(sessionTimeFmt)
            }.getOrDefault("#${idx + 1}")
            TrendPoint(
                label = timeStr,
                value = sessionMetricValue(rec, kind, estimator, options),
                subLabel = rec.dayKey.takeLast(5),
            )
        }
    }

    fun buildDayCurvePoints(
        days: Collection<FishingDaySummary>,
        kind: TrendCurveKind,
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
        maxPoints: Int = 14,
    ): List<TrendPoint> {
        if (days.isEmpty()) return emptyList()
        val ordered = days
            .sortedBy { it.dayKey }
            .takeLast(maxPoints.coerceAtLeast(1))
        return ordered.map { day ->
            TrendPoint(
                label = day.dayKey.takeLast(5),
                value = dayMetricValue(day, kind, estimator, options),
                subLabel = day.dayKey,
            )
        }
    }

    fun compareSessions(
        current: FishingSessionRecord?,
        previous: FishingSessionRecord?,
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): PeriodComparison? {
        if (current == null) return null
        return PeriodComparison(
            baseline = ComparisonBaseline.PREV_SESSION,
            catches = computeDelta(
                current.catches.toDouble(),
                previous?.catches?.toDouble(),
            ),
            hourlyRate = computeDelta(
                sessionHourlyRate(current),
                previous?.let(::sessionHourlyRate),
            ),
            estimatedProfit = computeDelta(
                sessionProfit(current, estimator, options),
                previous?.let { sessionProfit(it, estimator, options) },
            ),
            rareRatePct = computeDelta(
                sessionRareRatePct(current),
                previous?.let(::sessionRareRatePct),
            ),
        )
    }

    fun compareDays(
        current: FishingDaySummary?,
        yesterday: FishingDaySummary?,
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): PeriodComparison? {
        if (current == null) return null
        return PeriodComparison(
            baseline = ComparisonBaseline.YESTERDAY,
            catches = computeDelta(
                current.catches.toDouble(),
                yesterday?.catches?.toDouble(),
            ),
            hourlyRate = computeDelta(
                current.estimatedCatchesPerHour,
                yesterday?.estimatedCatchesPerHour,
            ),
            estimatedProfit = computeDelta(
                dayProfit(current, estimator, options),
                yesterday?.let { dayProfit(it, estimator, options) },
            ),
            rareRatePct = computeDelta(
                dayRareRatePct(current),
                yesterday?.let(::dayRareRatePct),
            ),
        )
    }

    fun splitSpeciesCounts(items: List<SpeciesStatItem>): List<SpeciesSplitCounts> =
        items.map { item ->
            val total = item.count.coerceAtLeast(0)
            val radiant = item.radiantCount.coerceIn(0, total)
            SpeciesSplitCounts(
                name = item.name,
                rarity = item.rarity,
                total = total,
                radiant = radiant,
                normal = (total - radiant).coerceAtLeast(0),
            )
        }

    /**
     * G-19 计算钓鱼统计「焕彩 / 普通」分组柱状图序列（支持按日 / 按模式 / 按场次）。
     */
    fun buildRadiantSplitBars(
        snapshot: FishingLedgerSnapshot,
        groupMode: RadiantSplitGroupMode,
        maxBars: Int = 12,
        zoneId: ZoneId = ZoneId.systemDefault(),
        modeLabelOf: (com.aliothmoon.maafw.stats.FishingMode) -> String = { it.wire },
    ): List<RadiantSplitBarPoint> {
        val cap = maxBars.coerceAtLeast(1)
        return when (groupMode) {
            RadiantSplitGroupMode.BY_DAY -> snapshot.days.values
                .sortedBy { it.dayKey }
                .takeLast(cap)
                .map { day ->
                    val split = RadiantNormalSplit.of(day.catches, day.radiantCatches)
                    RadiantSplitBarPoint(
                        label = day.dayKey.takeLast(5),
                        total = split.totalCount,
                        radiant = split.radiantCount,
                        regular = split.regularCount,
                        subLabel = day.dayKey,
                    )
                }
            RadiantSplitGroupMode.BY_MODE -> snapshot.byMode.entries
                .sortedByDescending { it.value.catches }
                .take(cap)
                .map { (mode, stats) ->
                    val split = RadiantNormalSplit.of(stats.catches, stats.radiantCatches)
                    RadiantSplitBarPoint(
                        label = modeLabelOf(mode),
                        total = split.totalCount,
                        radiant = split.radiantCount,
                        regular = split.regularCount,
                        subLabel = mode.wire,
                    )
                }
            RadiantSplitGroupMode.BY_SESSION -> snapshot.allSessions
                .sortedBy { it.startedAtMs }
                .takeLast(cap)
                .mapIndexed { idx, rec ->
                    val split = RadiantNormalSplit.of(rec.catches, rec.radiantCatches)
                    val timeLabel = runCatching {
                        Instant.ofEpochMilli(rec.startedAtMs).atZone(zoneId).format(sessionTimeFmt)
                    }.getOrDefault("#${idx + 1}")
                    RadiantSplitBarPoint(
                        label = timeLabel,
                        total = split.totalCount,
                        radiant = split.radiantCount,
                        regular = split.regularCount,
                        subLabel = rec.dayKey.takeLast(5),
                    )
                }
        }
    }

    /** G-19 计算赶海 / 捕虫 24 小时活跃时段的焕彩 / 普通分组柱状图序列。 */
    fun buildHarvestHourlySplitBars(
        summary: HarvestKindSummary,
    ): List<RadiantSplitBarPoint> = summary.hourlySplits
        .filter { it.totalCount > 0 }
        .map { bucket ->
            val hourStr = String.format(java.util.Locale.US, "%02d", bucket.hour)
            RadiantSplitBarPoint(
                label = hourStr,
                total = bucket.totalCount,
                radiant = bucket.radiantCount,
                regular = bucket.regularCount,
                subLabel = "$hourStr:00",
            )
        }

    fun buildFishPriceCardData(
        fishName: String,
        rawSnapshot: FishingLedgerSnapshot,
        currentSession: FishingSessionRecord?,
        todayKey: String,
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
        catalog: HarvestCatalog? = null,
    ): FishPriceCardData {
        val canonical = FishRarityCatalog.canonicalDisplayName(fishName).ifEmpty { fishName.trim() }
        val speciesSpec = catalog?.findByNameOrAlias(canonical)
            ?: catalog?.findByNameOrAlias(fishName)
        val priceEntry = estimator.lookupPrice(canonical)
        val expectedUnit = priceEntry?.let { options.starWeights.expectedUnitPrice(it.prices) }
        val rarity = FishRarityCatalog.resolveRarity(
            name = canonical,
            observedHint = priceEntry?.rarity ?: speciesSpec?.rarity,
        )

        val sTotal = currentSession?.fishCounts?.get(canonical) ?: 0
        val sRadiant = (currentSession?.radiantFishCounts?.get(canonical) ?: 0).coerceIn(0, sTotal)
        val sNormal = (sTotal - sRadiant).coerceAtLeast(0)

        val todaySummary = rawSnapshot.days[todayKey]
        val todayItem = todaySummary?.speciesBreakdown?.firstOrNull { it.name == canonical }
        val tTotal = todayItem?.count ?: 0
        val tRadiant = (todayItem?.radiantCount ?: 0).coerceIn(0, tTotal)
        val tNormal = (tTotal - tRadiant).coerceAtLeast(0)

        val allItem = rawSnapshot.speciesBreakdown.firstOrNull { it.name == canonical }
        val allTotal = allItem?.count ?: 0
        val allRadiant = (allItem?.radiantCount ?: 0).coerceIn(0, allTotal)

        return FishPriceCardData(
            name = canonical,
            rarity = rarity,
            priceEntry = priceEntry,
            expectedUnitPrice = expectedUnit,
            sessionNormal = sNormal,
            sessionRadiant = sRadiant,
            todayNormal = tNormal,
            todayRadiant = tRadiant,
            allTimeTotal = allTotal,
            allTimeRadiant = allRadiant,
            speciesSpec = speciesSpec,
        )
    }

    internal fun computeDelta(current: Double, previous: Double?): PeriodDelta {
        if (previous == null) {
            return PeriodDelta(current, null, null, null)
        }
        val diff = current - previous
        val pct = if (previous > 1e-6) (diff / previous) * 100.0 else null
        return PeriodDelta(current, previous, diff, pct)
    }

    private fun sessionMetricValue(
        rec: FishingSessionRecord,
        kind: TrendCurveKind,
        estimator: FishProfitEstimator,
        options: FishProfitOptions,
    ): Double = when (kind) {
        TrendCurveKind.CATCHES -> rec.catches.toDouble()
        TrendCurveKind.HOURLY_RATE -> sessionHourlyRate(rec)
        TrendCurveKind.ESTIMATED_PROFIT -> sessionProfit(rec, estimator, options)
        TrendCurveKind.RARE_RATE -> sessionRareRatePct(rec)
    }

    private fun dayMetricValue(
        day: FishingDaySummary,
        kind: TrendCurveKind,
        estimator: FishProfitEstimator,
        options: FishProfitOptions,
    ): Double = when (kind) {
        TrendCurveKind.CATCHES -> day.catches.toDouble()
        TrendCurveKind.HOURLY_RATE -> day.estimatedCatchesPerHour
        TrendCurveKind.ESTIMATED_PROFIT -> dayProfit(day, estimator, options)
        TrendCurveKind.RARE_RATE -> dayRareRatePct(day)
    }

    private fun sessionHourlyRate(rec: FishingSessionRecord): Double =
        if (rec.durationSecs > 0L) rec.catches * 3600.0 / rec.durationSecs.toDouble() else 0.0

    private fun sessionRareRatePct(rec: FishingSessionRecord): Double =
        if (rec.catches > 0) {
            (rec.goldRarityCatches + rec.purpleRarityCatches) * 100.0 / rec.catches.toDouble()
        } else {
            0.0
        }

    private fun dayRareRatePct(day: FishingDaySummary): Double =
        if (day.catches > 0) {
            (day.goldRarityCatches + day.purpleRarityCatches) * 100.0 / day.catches.toDouble()
        } else {
            0.0
        }

    private fun sessionProfit(
        rec: FishingSessionRecord,
        estimator: FishProfitEstimator,
        options: FishProfitOptions,
    ): Double {
        val est = estimator.estimateCounts(
            fishCounts = rec.fishCounts,
            radiantFishCounts = rec.radiantFishCounts,
            totalCatches = rec.catches,
            totalRadiantCatches = rec.radiantCatches,
            options = options,
        )
        return est.estimatedCoins.toDouble()
    }

    private fun dayProfit(
        day: FishingDaySummary,
        estimator: FishProfitEstimator,
        options: FishProfitOptions,
    ): Double = estimator.estimateDay(day, options).estimatedCoins.toDouble()
}
