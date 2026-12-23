package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishingDaySummary
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingModeStats
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.maaClickable
import java.time.YearMonth

@Composable
internal fun MonthlyCalendarCard(
    yearMonth: YearMonth,
    monthSnapshot: FishingLedgerSnapshot,
    todayKey: String,
    selectedDayKey: String?,
    onSelectDay: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val radiantColor = radiantTone().content

    val daysInMonth = yearMonth.lengthOfMonth()
    // ISO 周一=1..周日=7，leadingBlanks 范围 0..6
    val leadingBlanks = yearMonth.atDay(1).dayOfWeek.value - 1
    val totalCells = ((leadingBlanks + daysInMonth + 6) / 7) * 7
    val maxDayCatches = remember(monthSnapshot) {
        monthSnapshot.days.values.maxOfOrNull { it.catches }?.coerceAtLeast(1) ?: 1
    }
    val weekdayLabels = listOf(
        R.string.fishing_stats_calendar_weekday_mon,
        R.string.fishing_stats_calendar_weekday_tue,
        R.string.fishing_stats_calendar_weekday_wed,
        R.string.fishing_stats_calendar_weekday_thu,
        R.string.fishing_stats_calendar_weekday_fri,
        R.string.fishing_stats_calendar_weekday_sat,
        R.string.fishing_stats_calendar_weekday_sun,
    )

    MaaCard(
        title = stringResource(R.string.fishing_stats_calendar_title),
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(3.dp),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_calendar_less),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                listOf(0f, 0.16f, 0.34f, 0.56f, 0.80f).forEach { alpha ->
                    Box(
                        modifier = Modifier
                            .size(9.dp)
                            .clip(RoundedCornerShape(2.dp))
                            .background(
                                if (alpha == 0f) innerTileContainerColor()
                                else scheme.primary.copy(alpha = alpha),
                            ),
                    )
                }
                Text(
                    text = stringResource(R.string.fishing_stats_calendar_more),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        },
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            weekdayLabels.forEach { res ->
                Text(
                    text = stringResource(res),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    textAlign = TextAlign.Center,
                    modifier = Modifier.weight(1f),
                )
            }
        }

        Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
            for (rowStart in 0 until totalCells step 7) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    for (col in 0 until 7) {
                        val dayIndex = rowStart + col - leadingBlanks + 1
                        if (dayIndex !in 1..daysInMonth) {
                            Spacer(modifier = Modifier.weight(1f).aspectRatio(1f))
                        } else {
                            val date = yearMonth.atDay(dayIndex)
                            val dayKey = date.toString()
                            val summary = monthSnapshot.days[dayKey]
                            val catches = summary?.catches ?: 0
                            val ratio = if (catches > 0) catches.toFloat() / maxDayCatches.toFloat() else 0f
                            val heatAlpha = when {
                                catches <= 0 -> 0f
                                ratio <= 0.25f -> 0.16f
                                ratio <= 0.55f -> 0.32f
                                ratio <= 0.80f -> 0.52f
                                else -> 0.74f
                            }
                            val bgColor = if (heatAlpha == 0f) {
                                innerTileContainerColor()
                            } else {
                                scheme.primary.copy(alpha = heatAlpha)
                            }
                            val isSelected = dayKey == selectedDayKey
                            val isToday = dayKey == todayKey
                            val cellShape = RoundedCornerShape(style.radii.inner)
                            val textColor = when {
                                heatAlpha >= 0.52f -> scheme.onPrimary
                                catches > 0 -> scheme.onSurface
                                else -> scheme.onSurfaceVariant
                            }

                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .aspectRatio(1f)
                                    .clip(cellShape)
                                    .background(bgColor)
                                    .then(
                                        when {
                                            isSelected -> Modifier.border(2.dp, scheme.primary, cellShape)
                                            isToday -> Modifier.border(
                                                1.dp,
                                                scheme.primary.copy(alpha = 0.65f),
                                                cellShape,
                                            )
                                            else -> Modifier
                                        },
                                    )
                                    .maaClickable(shape = cellShape, onClick = { onSelectDay(dayKey) })
                                    .padding(vertical = 2.dp),
                                contentAlignment = Alignment.Center,
                            ) {
                                Column(
                                    horizontalAlignment = Alignment.CenterHorizontally,
                                    verticalArrangement = Arrangement.Center,
                                ) {
                                    Text(
                                        text = dayIndex.toString(),
                                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                        fontWeight = if (isSelected || isToday || catches > 0) {
                                            FontWeight.SemiBold
                                        } else {
                                            FontWeight.Normal
                                        },
                                        color = textColor,
                                        maxLines = 1,
                                    )
                                    if (catches > 0) {
                                        Text(
                                            text = catches.toString(),
                                            style = MaterialTheme.typography.labelSmall.copy(
                                                fontSize = 9.sp,
                                                lineHeight = 10.sp,
                                                fontFeatureSettings = "tnum",
                                            ),
                                            color = textColor.copy(alpha = 0.85f),
                                            maxLines = 1,
                                        )
                                    }
                                    if (summary != null &&
                                        (summary.goldRarityCatches > 0 ||
                                            summary.purpleRarityCatches > 0 ||
                                            summary.radiantCatches > 0)
                                    ) {
                                        Row(
                                            horizontalArrangement = Arrangement.spacedBy(2.dp),
                                            modifier = Modifier.padding(top = 1.dp),
                                        ) {
                                            if (summary.goldRarityCatches > 0) {
                                                Box(
                                                    Modifier
                                                        .size(4.dp)
                                                        .clip(CircleShape)
                                                        .background(palette.warning.content),
                                                )
                                            }
                                            if (summary.purpleRarityCatches > 0) {
                                                Box(
                                                    Modifier
                                                        .size(4.dp)
                                                        .clip(CircleShape)
                                                        .background(palette.violet.content),
                                                )
                                            }
                                            if (summary.radiantCatches > 0) {
                                                Box(
                                                    Modifier
                                                        .size(4.dp)
                                                        .clip(CircleShape)
                                                        .background(radiantColor),
                                                )
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
internal fun DailyTrendCard(
    yearMonth: YearMonth,
    monthSnapshot: FishingLedgerSnapshot,
    metric: TrendMetric,
    selectedDayKey: String?,
    onSelectMetric: (TrendMetric) -> Unit,
    onSelectDay: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val daysInMonth = yearMonth.lengthOfMonth()

    val values = remember(yearMonth, monthSnapshot, metric) {
        (1..daysInMonth).map { day ->
            val key = yearMonth.atDay(day).toString()
            val summary = monthSnapshot.days[key]
            val value = when (metric) {
                TrendMetric.CATCHES -> (summary?.catches ?: 0).toDouble()
                TrendMetric.RARE -> ((summary?.goldRarityCatches ?: 0) + (summary?.purpleRarityCatches ?: 0)).toDouble()
                TrendMetric.RATE -> summary?.estimatedCatchesPerHour ?: 0.0
                TrendMetric.DURATION -> ((summary?.durationSecs ?: 0L) / 60.0)
            }
            Triple(day, key, value)
        }
    }
    val maxVal = remember(values) { values.maxOfOrNull { it.third } ?: 0.0 }
    val barColor = when (metric) {
        TrendMetric.CATCHES -> scheme.primary
        TrendMetric.RARE -> palette.warning.content
        TrendMetric.RATE -> palette.success.content
        TrendMetric.DURATION -> palette.violet.content
    }

    // 底部明细条：优先展示当前选中日（若在本月），否则展示本月指标最高日
    val focusSummary: FishingDaySummary? = remember(monthSnapshot, selectedDayKey, values) {
        selectedDayKey?.let { monthSnapshot.days[it] }
            ?: values.maxByOrNull { it.third }?.takeIf { it.third > 0.0 }?.second?.let { monthSnapshot.days[it] }
    }

    MaaCard(title = stringResource(R.string.fishing_stats_trend_title)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            TrendMetric.entries.forEach { item ->
                MaaChoiceChip(
                    label = stringResource(item.labelRes),
                    selected = metric == item,
                    onClick = { onSelectMetric(item) },
                )
            }
        }

        if (maxVal <= 0.0) {
            Text(
                text = stringResource(R.string.fishing_stats_trend_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.md),
            )
        } else {
            val maxLabel = when (metric) {
                TrendMetric.CATCHES, TrendMetric.RARE -> maxVal.toInt().toString()
                TrendMetric.RATE, TrendMetric.DURATION -> formatRate1(maxVal)
            }
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    Text(
                        text = "MAX $maxLabel",
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                    )
                }
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(116.dp),
                ) {
                    // 参考虚底线（顶 / 中 / 底）
                    Column(
                        modifier = Modifier.fillMaxSize(),
                        verticalArrangement = Arrangement.SpaceBetween,
                    ) {
                        repeat(3) {
                            HorizontalDivider(
                                thickness = MaaDesignTokens.Separator.thickness,
                                color = scheme.outlineVariant.copy(alpha = 0.55f),
                            )
                        }
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxSize()
                            .padding(top = 4.dp),
                        horizontalArrangement = Arrangement.spacedBy(2.dp),
                        verticalAlignment = Alignment.Bottom,
                    ) {
                        values.forEach { (_, dayKey, value) ->
                            val fraction = (value / maxVal).toFloat().coerceIn(0f, 1f)
                            val isSelected = dayKey == selectedDayKey
                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxHeight()
                                    .maaClickable(pressScale = false, onClick = { onSelectDay(dayKey) }),
                                contentAlignment = Alignment.BottomCenter,
                            ) {
                                if (value > 0.0) {
                                    Box(
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .fillMaxHeight(fraction.coerceAtLeast(0.06f))
                                            .clip(RoundedCornerShape(topStart = 3.dp, topEnd = 3.dp))
                                            .background(
                                                if (isSelected) barColor else barColor.copy(alpha = 0.52f),
                                            ),
                                    )
                                } else if (isSelected) {
                                    Box(
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .height(3.dp)
                                            .clip(CircleShape)
                                            .background(scheme.primary),
                                    )
                                }
                            }
                        }
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    listOf(1, 10, 20, daysInMonth).forEach { tick ->
                        Text(
                            text = tick.toString(),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
                focusSummary?.let { day ->
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(style.radii.inner),
                        color = innerTileContainerColor(),
                        border = innerTileBorder(),
                    ) {
                        Text(
                            text = stringResource(
                                R.string.fishing_stats_trend_day_summary,
                                day.dayKey,
                                day.catches,
                                day.goldRarityCatches + day.purpleRarityCatches,
                                formatRate1(day.estimatedCatchesPerHour),
                                formatDuration(day.durationSecs),
                            ),
                            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurface,
                            modifier = Modifier.padding(
                                horizontal = MaaDesignTokens.Spacing.md,
                                vertical = MaaDesignTokens.Spacing.sm,
                            ),
                        )
                    }
                }
            }
        }
    }
}

@Composable
internal fun FishingModesCard(
    modeCompareSnapshot: FishingLedgerSnapshot,
    selectedMode: FishingMode?,
    onSelectMode: (FishingMode?) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val modeEntries = remember(modeCompareSnapshot) {
        modeCompareSnapshot.byMode.entries.sortedByDescending { it.value.catches }
    }
    val maxModeCatches = remember(modeEntries) {
        modeEntries.maxOfOrNull { it.value.catches }?.coerceAtLeast(1) ?: 1
    }

    MaaCard(title = stringResource(R.string.fishing_stats_modes_title)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.fishing_stats_mode_all),
                selected = selectedMode == null,
                onClick = { onSelectMode(null) },
            )
            FishingMode.entries.forEach { mode ->
                val count = modeCompareSnapshot.byMode[mode]?.catches ?: 0
                val baseLabel = stringResource(modeLabelRes(mode))
                val chipLabel = if (count > 0) "$baseLabel ($count)" else baseLabel
                MaaChoiceChip(
                    label = chipLabel,
                    selected = selectedMode == mode,
                    onClick = { onSelectMode(mode) },
                )
            }
        }

        if (modeEntries.isEmpty()) {
            Text(
                text = stringResource(R.string.fishing_stats_mode_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                modeEntries.forEach { (mode, stats) ->
                    ModeCompareRow(
                        mode = mode,
                        stats = stats,
                        ratio = (stats.catches.toFloat() / maxModeCatches.toFloat()).coerceIn(0f, 1f),
                        selected = selectedMode == mode,
                        shapeRadius = style.radii.inner,
                        onClick = { onSelectMode(mode) },
                    )
                }
            }
        }
    }
}

@Composable
internal fun ModeCompareRow(
    mode: FishingMode,
    stats: FishingModeStats,
    ratio: Float,
    selected: Boolean,
    shapeRadius: androidx.compose.ui.unit.Dp,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val shape = RoundedCornerShape(shapeRadius)
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = if (selected) scheme.primaryContainer.copy(alpha = 0.55f) else innerTileContainerColor(),
        border = if (selected) {
            BorderStroke(MaaDesignTokens.Border.selected, scheme.primary)
        } else {
            innerTileBorder()
        },
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(modeLabelRes(mode)),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    if (stats.goldRarityCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_rarity_gold_short),
                            count = stats.goldRarityCatches,
                            tone = palette.warning,
                        )
                    }
                    if (stats.purpleRarityCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_rarity_purple_short),
                            count = stats.purpleRarityCatches,
                            tone = palette.violet,
                        )
                    }
                    Text(
                        text = "${stats.catches}${stringResource(R.string.fishing_stats_unit_fish)}",
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                    )
                }
            }
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(5.dp)
                    .clip(CircleShape)
                    .background(scheme.surfaceVariant),
            ) {
                if (ratio > 0f) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth(ratio.coerceAtLeast(0.03f))
                            .fillMaxHeight()
                            .clip(CircleShape)
                            .background(scheme.primary),
                    )
                }
            }
            Text(
                text = stringResource(
                    R.string.fishing_stats_mode_rate_meta,
                    formatRate2(stats.catchesPerMinute),
                    formatRate1(stats.estimatedCatchesPerHour),
                ),
                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Medium,
                color = scheme.onSurface,
            )
            Text(
                text = stringResource(
                    R.string.fishing_stats_mode_meta,
                    stats.sessions,
                    formatDuration(stats.durationSecs),
                    formatRate1(stats.catchRatePct),
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
            )
        }
    }
}
