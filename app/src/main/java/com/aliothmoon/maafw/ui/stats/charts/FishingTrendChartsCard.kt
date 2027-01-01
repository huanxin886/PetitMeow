package com.aliothmoon.maafw.ui.stats.charts

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.EatDiagnostics
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.stats.HarvestKindSummary
import com.aliothmoon.maafw.stats.RadiantNormalSplit
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.time.LocalDate
import java.util.Locale
import kotlin.math.abs
import kotlin.math.roundToLong

/**
 * 纯 Compose 4 曲线趋势图卡片（零第三方图表依赖），支持分次与按日双视图：
 * 鱼获数 / 时效 / 估算收益 / 稀有率。
 */
@Composable
internal fun FishingTrendCurvesCard(
    points: List<TrendPoint>,
    isSessionView: Boolean,
    activeKind: TrendCurveKind,
    onSelectKind: (TrendCurveKind) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val accent = when (activeKind) {
        TrendCurveKind.CATCHES -> scheme.primary
        TrendCurveKind.HOURLY_RATE -> MaaTheme.palette.info.content
        TrendCurveKind.ESTIMATED_PROFIT -> MaaTheme.palette.warning.content
        TrendCurveKind.RARE_RATE -> MaaTheme.palette.success.content
    }
    val gridColor = scheme.onSurfaceVariant.copy(alpha = 0.16f)

    MaaCard(
        title = stringResource(
            if (isSessionView) R.string.stats_chart_title_session else R.string.stats_chart_title_day,
        ),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            TrendCurveKind.entries.forEach { kind ->
                MaaChoiceChip(
                    label = stringResource(curveKindLabelRes(kind)),
                    selected = kind == activeKind,
                    onClick = { onSelectKind(kind) },
                )
            }
        }

        if (points.isEmpty()) {
            Text(
                text = stringResource(R.string.stats_chart_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.sm),
            )
            return@MaaCard
        }

        val maxVal = points.maxOf { it.value }.coerceAtLeast(1e-6)
        val avgVal = points.map { it.value }.average()
        val latestVal = points.last().value

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            ChartSummaryStat(
                label = stringResource(R.string.stats_chart_stat_latest),
                value = formatCurveValue(latestVal, activeKind),
            )
            ChartSummaryStat(
                label = stringResource(R.string.stats_chart_stat_avg),
                value = formatCurveValue(avgVal, activeKind),
            )
            ChartSummaryStat(
                label = stringResource(R.string.stats_chart_stat_peak),
                value = formatCurveValue(maxVal, activeKind),
            )
        }

        Canvas(
            modifier = Modifier
                .fillMaxWidth()
                .height(148.dp)
                .padding(top = 6.dp, bottom = 2.dp),
        ) {
            val padX = 10.dp.toPx()
            val padTop = 10.dp.toPx()
            val padBottom = 10.dp.toPx()
            val plotW = (size.width - padX * 2f).coerceAtLeast(1f)
            val plotH = (size.height - padTop - padBottom).coerceAtLeast(1f)

            for (i in 0..2) {
                val y = padTop + plotH * (i / 2f)
                drawLine(
                    color = gridColor,
                    start = Offset(padX, y),
                    end = Offset(size.width - padX, y),
                    strokeWidth = 1.dp.toPx(),
                )
            }

            val coords = points.mapIndexed { idx, pt ->
                val x = if (points.size == 1) {
                    padX + plotW * 0.5f
                } else {
                    padX + plotW * (idx.toFloat() / (points.size - 1).toFloat())
                }
                val ratio = (pt.value / maxVal).coerceIn(0.0, 1.0).toFloat()
                val y = padTop + plotH * (1f - ratio)
                Offset(x, y)
            }

            if (coords.size >= 2) {
                val linePath = Path().apply {
                    moveTo(coords.first().x, coords.first().y)
                    for (i in 1 until coords.size) {
                        lineTo(coords[i].x, coords[i].y)
                    }
                }
                val fillPath = Path().apply {
                    addPath(linePath)
                    lineTo(coords.last().x, padTop + plotH)
                    lineTo(coords.first().x, padTop + plotH)
                    close()
                }
                drawPath(
                    path = fillPath,
                    brush = Brush.verticalGradient(
                        colors = listOf(accent.copy(alpha = 0.24f), accent.copy(alpha = 0.02f)),
                        startY = padTop,
                        endY = padTop + plotH,
                    ),
                )
                drawPath(
                    path = linePath,
                    color = accent,
                    style = Stroke(
                        width = 2.2.dp.toPx(),
                        cap = StrokeCap.Round,
                        join = StrokeJoin.Round,
                    ),
                )
            }

            val dotRadius = if (coords.size <= 12) 3.4.dp.toPx() else 2.5.dp.toPx()
            coords.forEachIndexed { idx, pt ->
                drawCircle(
                    color = accent,
                    radius = if (idx == coords.lastIndex) dotRadius * 1.25f else dotRadius,
                    center = pt,
                )
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = points.first().label,
                style = MaterialTheme.typography.labelSmall,
                fontFamily = FontFamily.Monospace,
                color = scheme.onSurfaceVariant,
            )
            if (points.size >= 3) {
                Text(
                    text = points[points.size / 2].label,
                    style = MaterialTheme.typography.labelSmall,
                    fontFamily = FontFamily.Monospace,
                    color = scheme.onSurfaceVariant,
                )
            }
            Text(
                text = points.last().label,
                style = MaterialTheme.typography.labelSmall,
                fontFamily = FontFamily.Monospace,
                color = scheme.onSurfaceVariant,
            )
        }
    }
}

/** 环比徽章卡片：支持「较上一场 / 较昨天」四项指标增减展示。 */
@Composable
internal fun PeriodComparisonCard(comparison: PeriodComparison) {
    val baselineLabel = stringResource(
        when (comparison.baseline) {
            ComparisonBaseline.PREV_SESSION -> R.string.stats_chart_compare_prev_session
            ComparisonBaseline.YESTERDAY -> R.string.stats_chart_compare_yesterday
        },
    )
    MaaCard(title = stringResource(R.string.stats_chart_compare_title_fmt, baselineLabel)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            DeltaChip(
                label = stringResource(R.string.stats_chart_curve_catches),
                delta = comparison.catches,
                kind = TrendCurveKind.CATCHES,
            )
            DeltaChip(
                label = stringResource(R.string.stats_chart_curve_hourly_rate),
                delta = comparison.hourlyRate,
                kind = TrendCurveKind.HOURLY_RATE,
            )
            DeltaChip(
                label = stringResource(R.string.stats_chart_curve_profit),
                delta = comparison.estimatedProfit,
                kind = TrendCurveKind.ESTIMATED_PROFIT,
            )
            DeltaChip(
                label = stringResource(R.string.stats_chart_curve_rare_rate),
                delta = comparison.rareRatePct,
                kind = TrendCurveKind.RARE_RATE,
            )
        }
    }
}

/** 焕彩 / 普通拆分汇总条（含双色可视化比例条），复用于钓鱼榜单与赶海/捕虫收获统计。 */
@Composable
internal fun RadiantNormalSplitBar(
    totalCatches: Int,
    radiantCatches: Int,
    @androidx.annotation.StringRes normalFmtRes: Int = R.string.stats_chart_split_normal_fmt,
    @androidx.annotation.StringRes radiantFmtRes: Int = R.string.stats_chart_split_radiant_fmt,
) {
    val split = RadiantNormalSplit.of(totalCatches, radiantCatches)
    val scheme = MaterialTheme.colorScheme
    val radiantColor = MaaTheme.palette.warning.content
    val regularColor = scheme.primary

    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = scheme.surfaceVariant.copy(alpha = 0.45f),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(normalFmtRes, split.regularCount),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Medium,
                    color = scheme.onSurface,
                )
                Text(
                    text = stringResource(
                        radiantFmtRes,
                        split.radiantCount,
                        String.format(Locale.US, "%.1f", split.radiantSharePct),
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Medium,
                    color = radiantColor,
                )
            }
            if (split.totalCount > 0) {
                val radiantWeight = (split.radiantCount.toFloat() / split.totalCount.toFloat()).coerceIn(0f, 1f)
                val regularWeight = (1f - radiantWeight).coerceAtLeast(0f)
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(6.dp)
                        .clip(RoundedCornerShape(3.dp))
                        .background(scheme.surfaceVariant),
                ) {
                    if (regularWeight > 0f) {
                        Box(
                            modifier = Modifier
                                .weight(regularWeight)
                                .fillMaxHeight()
                                .background(regularColor.copy(alpha = 0.78f)),
                        )
                    }
                    if (radiantWeight > 0f) {
                        Box(
                            modifier = Modifier
                                .weight(radiantWeight)
                                .fillMaxHeight()
                                .background(radiantColor),
                        )
                    }
                }
            }
        }
    }
}

/** G-19 钓鱼统计「焕彩 / 普通」分组堆叠柱状图卡片（支持按日 / 按模式 / 按场次切换）。 */
@Composable
internal fun RadiantSplitGroupedChartCard(
    snapshot: FishingLedgerSnapshot,
    groupMode: RadiantSplitGroupMode,
    onSelectGroupMode: (RadiantSplitGroupMode) -> Unit,
) {
    val context = LocalContext.current
    val bars = remember(snapshot, groupMode) {
        FishingStatsChartCalculator.buildRadiantSplitBars(
            snapshot = snapshot,
            groupMode = groupMode,
            modeLabelOf = { mode -> context.getString(modeShortLabelRes(mode)) },
        )
    }
    val split = snapshot.radiantSplit

    MaaCard(title = stringResource(R.string.stats_radiant_split_card_title)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceEvenly,
        ) {
            ChartSummaryStat(
                label = stringResource(R.string.stats_radiant_split_total),
                value = split.totalCount.toString(),
            )
            ChartSummaryStat(
                label = stringResource(R.string.stats_radiant_split_radiant),
                value = "${split.radiantCount} (${String.format(Locale.US, "%.1f%%", split.radiantSharePct)})",
            )
            ChartSummaryStat(
                label = stringResource(R.string.stats_radiant_split_regular),
                value = "${split.regularCount} (${String.format(Locale.US, "%.1f%%", split.regularSharePct)})",
            )
        }

        RadiantNormalSplitBar(
            totalCatches = split.totalCount,
            radiantCatches = split.radiantCount,
        )

        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            RadiantSplitGroupMode.entries.forEach { mode ->
                MaaChoiceChip(
                    label = stringResource(radiantGroupModeRes(mode)),
                    selected = mode == groupMode,
                    onClick = { onSelectGroupMode(mode) },
                )
            }
        }

        RadiantStackedBarChartCanvas(bars = bars)
    }
}

/** G-19 赶海 / 捕虫 24 小时活跃时段「焕彩 / 普通」堆叠柱状图卡片。 */
@Composable
internal fun HarvestHourlyRadiantChartCard(summary: HarvestKindSummary) {
    val bars = remember(summary) {
        FishingStatsChartCalculator.buildHarvestHourlySplitBars(summary)
    }
    if (bars.isEmpty()) return
    MaaCard(title = stringResource(R.string.harvest_hourly_split_chart_title)) {
        RadiantStackedBarChartCanvas(bars = bars)
    }
}

@Composable
private fun RadiantStackedBarChartCanvas(bars: List<RadiantSplitBarPoint>) {
    val scheme = MaterialTheme.colorScheme
    val regularColor = scheme.primary.copy(alpha = 0.78f)
    val radiantColor = MaaTheme.palette.warning.content
    val gridColor = scheme.onSurfaceVariant.copy(alpha = 0.16f)

    if (bars.isEmpty()) {
        Text(
            text = stringResource(R.string.stats_chart_empty),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
            modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.sm),
        )
        return
    }

    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        SplitLegendDot(color = regularColor, label = stringResource(R.string.stats_radiant_split_regular))
        SplitLegendDot(color = radiantColor, label = stringResource(R.string.stats_radiant_split_radiant))
    }

    val maxTotal = bars.maxOf { it.total }.coerceAtLeast(1)
    Canvas(
        modifier = Modifier
            .fillMaxWidth()
            .height(132.dp)
            .padding(top = 4.dp),
    ) {
        val padX = 8.dp.toPx()
        val padTop = 8.dp.toPx()
        val padBottom = 6.dp.toPx()
        val plotW = (size.width - padX * 2f).coerceAtLeast(1f)
        val plotH = (size.height - padTop - padBottom).coerceAtLeast(1f)

        for (i in 0..2) {
            val y = padTop + plotH * (i / 2f)
            drawLine(
                color = gridColor,
                start = Offset(padX, y),
                end = Offset(size.width - padX, y),
                strokeWidth = 1.dp.toPx(),
            )
        }

        val slotW = plotW / bars.size.toFloat()
        val barW = (slotW * 0.56f).coerceIn(6.dp.toPx(), 26.dp.toPx())
        val radius = CornerRadius(3.dp.toPx(), 3.dp.toPx())

        bars.forEachIndexed { idx, point ->
            if (point.total <= 0) return@forEachIndexed
            val cx = padX + slotW * (idx + 0.5f)
            val left = cx - barW * 0.5f
            val totalH = (point.total.toFloat() / maxTotal.toFloat()).coerceIn(0f, 1f) * plotH
            val radiantH = (point.radiant.toFloat() / maxTotal.toFloat()).coerceIn(0f, 1f) * plotH
            val regularH = (totalH - radiantH).coerceAtLeast(0f)

            val baseY = padTop + plotH
            if (regularH > 0f) {
                drawRoundRect(
                    color = regularColor,
                    topLeft = Offset(left, baseY - regularH),
                    size = Size(barW, regularH),
                    cornerRadius = radius,
                )
            }
            if (radiantH > 0f) {
                val topY = (baseY - regularH - radiantH).coerceAtLeast(padTop)
                drawRoundRect(
                    color = radiantColor,
                    topLeft = Offset(left, topY),
                    size = Size(barW, radiantH.coerceAtLeast(2.dp.toPx())),
                    cornerRadius = radius,
                )
            }
        }
    }

    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        bars.forEach { bar ->
            Text(
                text = bar.label,
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
        }
    }
}

@Composable
private fun SplitLegendDot(color: Color, label: String) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        Box(
            modifier = Modifier
                .size(8.dp)
                .clip(CircleShape)
                .background(color),
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

private fun radiantGroupModeRes(mode: RadiantSplitGroupMode): Int = when (mode) {
    RadiantSplitGroupMode.BY_DAY -> R.string.stats_radiant_group_day
    RadiantSplitGroupMode.BY_MODE -> R.string.stats_radiant_group_mode
    RadiantSplitGroupMode.BY_SESSION -> R.string.stats_radiant_group_session
}

private fun modeShortLabelRes(mode: FishingMode): Int = when (mode) {
    FishingMode.COASTAL -> R.string.gallery_mode_coastal
    FishingMode.RIVER -> R.string.gallery_mode_river
    FishingMode.BAZAAR_BRIDGE -> R.string.gallery_mode_bazaar_bridge
    FishingMode.POND -> R.string.gallery_mode_pond
    FishingMode.SIX_POND -> R.string.gallery_mode_six_pond
    FishingMode.SPOT -> R.string.gallery_mode_spot
    FishingMode.ASSIST -> R.string.gallery_mode_catch
}

@Composable
private fun DeltaChip(
    label: String,
    delta: PeriodDelta,
    kind: TrendCurveKind,
) {
    val diff = delta.delta
    val pct = delta.pctChange
    val badgeText = when {
        diff == null -> "$label · --"
        pct != null -> {
            val sign = if (diff >= 0.0) "+" else ""
            "$label $sign${String.format(Locale.US, "%.1f%%", pct)}"
        }
        else -> {
            val sign = if (diff >= 0.0) "+" else ""
            "$label $sign${formatCurveValue(abs(diff), kind)}"
        }
    }
    val tone = when {
        diff == null || abs(diff) < 1e-6 -> MaaTheme.palette.neutral
        diff > 0.0 -> MaaTheme.palette.success
        else -> MaaTheme.palette.warning
    }
    MaaToneBadge(text = badgeText, tone = tone)
}

@Composable
private fun ChartSummaryStat(label: String, value: String) {
    Column(horizontalAlignment = Alignment.Start) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            text = value,
            style = MaterialTheme.typography.bodyMedium,
            fontWeight = FontWeight.SemiBold,
            fontFamily = FontFamily.Monospace,
            color = MaterialTheme.colorScheme.onSurface,
        )
    }
}

private fun curveKindLabelRes(kind: TrendCurveKind): Int = when (kind) {
    TrendCurveKind.CATCHES -> R.string.stats_chart_curve_catches
    TrendCurveKind.HOURLY_RATE -> R.string.stats_chart_curve_hourly_rate
    TrendCurveKind.ESTIMATED_PROFIT -> R.string.stats_chart_curve_profit
    TrendCurveKind.RARE_RATE -> R.string.stats_chart_curve_rare_rate
}

private fun formatCurveValue(value: Double, kind: TrendCurveKind): String = when (kind) {
    TrendCurveKind.CATCHES -> value.roundToLong().toString()
    TrendCurveKind.HOURLY_RATE -> String.format(Locale.US, "%.1f/h", value)
    TrendCurveKind.ESTIMATED_PROFIT -> value.roundToLong().toString()
    TrendCurveKind.RARE_RATE -> String.format(Locale.US, "%.1f%%", value)
}

internal enum class TrendRangeScope {
    ALL,
    MONTH,
    DAY,
    SESSION,
}

internal data class FishingTrendChartState(
    val periodComparison: PeriodComparison?,
    val curvePoints: List<TrendPoint>,
)

@Composable
internal fun rememberFishingTrendChartState(
    rawSnapshot: FishingLedgerSnapshot,
    activeSnapshot: FishingLedgerSnapshot,
    scope: TrendRangeScope,
    selectedMode: FishingMode?,
    selectedSpecies: String?,
    selectedSession: FishingSessionRecord?,
    selectedSessionIndex: Int,
    sessionCandidates: List<FishingSessionRecord>,
    effectiveDayKey: String?,
    todayKey: String,
    curveKind: TrendCurveKind,
    profitEstimator: FishProfitEstimator,
    profitOptions: FishProfitOptions,
): FishingTrendChartState {
    val filteredLedger = remember(rawSnapshot.allSessions, scope, selectedMode, selectedSpecies) {
        FishingStatsAggregator.aggregateSessions(
            sessions = rawSnapshot.allSessions,
            speciesFilter = selectedSpecies,
            modeFilter = if (scope == TrendRangeScope.SESSION) null else selectedMode,
        )
    }
    val periodComparison = remember(
        scope,
        selectedSession,
        selectedSessionIndex,
        sessionCandidates,
        activeSnapshot.allSessions,
        filteredLedger,
        effectiveDayKey,
        todayKey,
        profitEstimator,
        profitOptions,
    ) {
        when (scope) {
            TrendRangeScope.SESSION -> FishingStatsChartCalculator.compareSessions(
                current = selectedSession,
                previous = sessionCandidates.getOrNull(selectedSessionIndex + 1),
                estimator = profitEstimator,
                options = profitOptions,
            )
            TrendRangeScope.DAY -> {
                val targetKey = effectiveDayKey ?: todayKey
                val prevKey = runCatching { LocalDate.parse(targetKey).minusDays(1).toString() }.getOrNull()
                FishingStatsChartCalculator.compareDays(
                    current = filteredLedger.days[targetKey],
                    yesterday = prevKey?.let { filteredLedger.days[it] },
                    estimator = profitEstimator,
                    options = profitOptions,
                )
            }
            TrendRangeScope.MONTH -> FishingStatsChartCalculator.compareSessions(
                current = activeSnapshot.allSessions.getOrNull(0),
                previous = activeSnapshot.allSessions.getOrNull(1),
                estimator = profitEstimator,
                options = profitOptions,
            )
            TrendRangeScope.ALL -> FishingStatsChartCalculator.compareSessions(
                current = filteredLedger.allSessions.getOrNull(0),
                previous = filteredLedger.allSessions.getOrNull(1),
                estimator = profitEstimator,
                options = profitOptions,
            )
        }
    }
    val curvePoints = remember(
        scope,
        sessionCandidates,
        activeSnapshot.days,
        filteredLedger.days,
        curveKind,
        profitEstimator,
        profitOptions,
    ) {
        when (scope) {
            TrendRangeScope.SESSION -> FishingStatsChartCalculator.buildSessionCurvePoints(
                sessions = sessionCandidates,
                kind = curveKind,
                estimator = profitEstimator,
                options = profitOptions,
            )
            TrendRangeScope.MONTH -> FishingStatsChartCalculator.buildDayCurvePoints(
                days = activeSnapshot.days.values,
                kind = curveKind,
                estimator = profitEstimator,
                options = profitOptions,
            )
            else -> FishingStatsChartCalculator.buildDayCurvePoints(
                days = filteredLedger.days.values,
                kind = curveKind,
                estimator = profitEstimator,
                options = profitOptions,
            )
        }
    }
    return FishingTrendChartState(
        periodComparison = periodComparison,
        curvePoints = curvePoints,
    )
}

@Composable
internal fun EatDiagnosticsAdviceBanner(interruptReason: String?) {
    val eatAdviceRes = EatDiagnostics.resolveAdviceRes(interruptReason) ?: return
    val palette = MaaTheme.palette
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(6.dp))
            .background(palette.warning.container.copy(alpha = 0.55f))
            .padding(horizontal = 8.dp, vertical = 5.dp),
    ) {
        Text(
            text = stringResource(eatAdviceRes),
            style = MaterialTheme.typography.labelSmall,
            color = palette.warning.content,
        )
    }
}
