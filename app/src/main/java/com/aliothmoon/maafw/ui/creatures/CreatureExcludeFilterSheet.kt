package com.aliothmoon.maafw.ui.creatures

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.creature.CreatureConditionDimension
import com.aliothmoon.maafw.creature.CreatureDisplayFormatter
import com.aliothmoon.maafw.creature.CreatureExcludeState
import com.aliothmoon.maafw.creature.CreatureSeason
import com.aliothmoon.maafw.creature.CreatureTimeOfDay
import com.aliothmoon.maafw.creature.CreatureWeather
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.maaClickable

/** 排除季节 / 时段 / 天气条件触发胶囊。 */
@Composable
fun CreatureExcludeTriggerChip(
    count: Int,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val active = count > 0
    val shape = RoundedCornerShape(style.radii.button)
    Surface(
        modifier = modifier.maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = if (active) scheme.errorContainer.copy(alpha = 0.78f) else scheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (active) scheme.error.copy(alpha = 0.55f) else scheme.outline.copy(alpha = 0.6f),
        ),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 7.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(5.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.Block,
                contentDescription = null,
                tint = if (active) scheme.error else scheme.onSurfaceVariant,
                modifier = Modifier.size(14.dp),
            )
            Text(
                text = if (active) {
                    stringResource(R.string.creature_wb_exclude_trigger_count_fmt, count)
                } else {
                    stringResource(R.string.creature_wb_exclude_trigger)
                },
                style = MaterialTheme.typography.labelMedium,
                fontWeight = if (active) FontWeight.SemiBold else FontWeight.Medium,
                color = if (active) scheme.onErrorContainer else scheme.onSurface,
            )
        }
    }
}

/** 已生效的多维排除芯片条（支持单项点击移除、整维全排除警示与一键清空）。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CreatureActiveExclusionsBar(
    exclusions: CreatureExcludeState,
    dimensions: Set<CreatureConditionDimension>,
    onToggleSeason: (CreatureSeason) -> Unit,
    onToggleTime: (CreatureTimeOfDay) -> Unit,
    onToggleWeather: (CreatureWeather) -> Unit,
    onClear: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val active = exclusions.forDimensions(dimensions)
    if (active.isEmpty) return

    val scheme = MaterialTheme.colorScheme
    val fullyExcluded = active.fullyExcludedDimensions(dimensions)

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
                modifier = Modifier.align(Alignment.CenterVertically),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Block,
                    contentDescription = null,
                    tint = scheme.error,
                    modifier = Modifier.size(13.dp),
                )
                Text(
                    text = stringResource(R.string.creature_wb_exclude_active_label),
                    style = MaterialTheme.typography.labelSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.error,
                )
            }

            if (CreatureConditionDimension.SEASON in dimensions) {
                CreatureSeason.entries.filter { it in active.seasons }.forEach { season ->
                    ExcludeRemovablePill(
                        label = stringResource(CreatureDisplayFormatter.seasonLabelRes(season)),
                        onClick = { onToggleSeason(season) },
                    )
                }
            }
            if (CreatureConditionDimension.TIME in dimensions) {
                CreatureTimeOfDay.entries.filter { it in active.times }.forEach { time ->
                    ExcludeRemovablePill(
                        label = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(time)),
                        onClick = { onToggleTime(time) },
                    )
                }
            }
            if (CreatureConditionDimension.WEATHER in dimensions) {
                CreatureWeather.entries.filter { it in active.weathers }.forEach { weather ->
                    ExcludeRemovablePill(
                        label = stringResource(CreatureDisplayFormatter.weatherEnumLabelRes(weather)),
                        onClick = { onToggleWeather(weather) },
                    )
                }
            }

            val clearShape = RoundedCornerShape(999.dp)
            Surface(
                modifier = Modifier.maaClickable(shape = clearShape, onClick = onClear),
                shape = clearShape,
                color = scheme.surfaceVariant.copy(alpha = 0.65f),
            ) {
                Text(
                    text = stringResource(R.string.creature_wb_exclude_clear),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.error,
                    fontWeight = FontWeight.Medium,
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                )
            }
        }

        fullyExcluded.forEach { dim ->
            Text(
                text = stringResource(
                    R.string.creature_wb_exclude_all_dim_warning_fmt,
                    stringResource(CreatureDisplayFormatter.conditionDimensionLabelRes(dim)),
                ),
                style = MaterialTheme.typography.labelSmall,
                fontWeight = FontWeight.Medium,
                color = scheme.error,
            )
        }
    }
}

/** 季节 / 时段 / 天气多维排除条件底栏弹窗（供图鉴浏览与捕捉计划器复用）。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CreatureExcludeFilterSheet(
    exclusions: CreatureExcludeState,
    dimensions: Set<CreatureConditionDimension>,
    isPlanner: Boolean,
    onToggleSeason: (CreatureSeason) -> Unit,
    onToggleTime: (CreatureTimeOfDay) -> Unit,
    onToggleWeather: (CreatureWeather) -> Unit,
    onClear: () -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val active = exclusions.forDimensions(dimensions)
    val fullyExcluded = active.fullyExcludedDimensions(dimensions)

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.creature_wb_exclude_sheet_title),
                onClose = onDismiss,
            )
            Text(
                text = stringResource(
                    if (isPlanner) R.string.creature_wb_exclude_hint_planner
                    else R.string.creature_wb_exclude_hint_browse,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )

            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            ) {
                if (CreatureConditionDimension.SEASON in dimensions) {
                    ExcludeDimensionGroup(
                        title = stringResource(R.string.creature_wb_dim_season),
                        warning = if (CreatureConditionDimension.SEASON in fullyExcluded) {
                            stringResource(
                                R.string.creature_wb_exclude_all_dim_warning_fmt,
                                stringResource(R.string.creature_wb_dim_season),
                            )
                        } else {
                            null
                        },
                    ) {
                        CreatureSeason.entries.forEach { season ->
                            ExcludeOptionChip(
                                label = stringResource(CreatureDisplayFormatter.seasonLabelRes(season)),
                                excluded = season in active.seasons,
                                onClick = { onToggleSeason(season) },
                            )
                        }
                    }
                }

                if (CreatureConditionDimension.TIME in dimensions) {
                    ExcludeDimensionGroup(
                        title = stringResource(R.string.creature_wb_dim_time),
                        warning = if (CreatureConditionDimension.TIME in fullyExcluded) {
                            stringResource(
                                R.string.creature_wb_exclude_all_dim_warning_fmt,
                                stringResource(R.string.creature_wb_dim_time),
                            )
                        } else {
                            null
                        },
                    ) {
                        CreatureTimeOfDay.entries.forEach { time ->
                            ExcludeOptionChip(
                                label = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(time)),
                                excluded = time in active.times,
                                onClick = { onToggleTime(time) },
                            )
                        }
                    }
                }

                if (CreatureConditionDimension.WEATHER in dimensions) {
                    ExcludeDimensionGroup(
                        title = stringResource(R.string.creature_wb_dim_weather),
                        warning = if (CreatureConditionDimension.WEATHER in fullyExcluded) {
                            stringResource(
                                R.string.creature_wb_exclude_all_dim_warning_fmt,
                                stringResource(R.string.creature_wb_dim_weather),
                            )
                        } else {
                            null
                        },
                    ) {
                        CreatureWeather.entries.forEach { weather ->
                            ExcludeOptionChip(
                                label = stringResource(CreatureDisplayFormatter.weatherEnumLabelRes(weather)),
                                excluded = weather in active.weathers,
                                onClick = { onToggleWeather(weather) },
                            )
                        }
                    }
                }
            }

            HorizontalDivider()
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(bottom = MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(
                    onClick = onClear,
                    enabled = !active.isEmpty,
                ) {
                    Text(text = stringResource(R.string.creature_wb_exclude_clear))
                }
                Spacer(Modifier.weight(1f))
                MaaButton(
                    onClick = onDismiss,
                    contentPadding = PaddingValues(horizontal = 20.dp, vertical = 8.dp),
                ) {
                    Text(text = stringResource(R.string.creature_wb_done))
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ExcludeDimensionGroup(
    title: String,
    warning: String?,
    content: @Composable () -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Text(
            text = title,
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
        )
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            content()
        }
        if (warning != null) {
            Text(
                text = warning,
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.error,
            )
        }
    }
}

@Composable
private fun ExcludeOptionChip(
    label: String,
    excluded: Boolean,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val shape = RoundedCornerShape(999.dp)
    Surface(
        modifier = Modifier.maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = if (excluded) scheme.errorContainer else scheme.surfaceContainerLowest,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (excluded) scheme.error else scheme.outline,
        ),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 7.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(5.dp),
        ) {
            if (excluded) {
                Icon(
                    imageVector = Icons.Outlined.Block,
                    contentDescription = null,
                    tint = scheme.error,
                    modifier = Modifier.size(14.dp),
                )
            }
            Text(
                text = label,
                style = MaterialTheme.typography.labelMedium,
                fontWeight = if (excluded) FontWeight.SemiBold else FontWeight.Normal,
                textDecoration = if (excluded) TextDecoration.LineThrough else TextDecoration.None,
                color = if (excluded) scheme.onErrorContainer else scheme.onSurface,
            )
        }
    }
}

@Composable
private fun ExcludeRemovablePill(
    label: String,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val shape = RoundedCornerShape(999.dp)
    Surface(
        modifier = Modifier.maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = scheme.errorContainer,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.error.copy(alpha = 0.45f)),
    ) {
        Row(
            modifier = Modifier.padding(start = 8.dp, end = 5.dp, top = 4.dp, bottom = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(3.dp),
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall,
                textDecoration = TextDecoration.LineThrough,
                color = scheme.onErrorContainer,
            )
            Icon(
                imageVector = Icons.Outlined.Close,
                contentDescription = stringResource(R.string.creature_wb_remove_chip_cd, label),
                tint = scheme.onErrorContainer,
                modifier = Modifier.size(12.dp),
            )
        }
    }
}
