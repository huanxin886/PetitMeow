package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun KpiMetricsGrid(
    snapshot: FishingLedgerSnapshot,
    onInspectTopSpecies: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val radiantTone = radiantTone()

    if (style.isArcFlatLedger) {
        ArcKpiMetricsGrid(
            snapshot = snapshot,
            onInspectTopSpecies = onInspectTopSpecies,
        )
        return
    }

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        // 第一行：钓获总数与品质拆解 + 实时效率估算（重点突出）
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_catches_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(
                    verticalAlignment = Alignment.Bottom,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = snapshot.totalCatches.toString(),
                        style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.fishing_stats_unit_fish),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        modifier = Modifier.padding(bottom = 4.dp),
                    )
                }
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_gold_short),
                        count = snapshot.goldRarityCatches,
                        tone = palette.warning,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_purple_short),
                        count = snapshot.purpleRarityCatches,
                        tone = palette.violet,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_normal_short),
                        count = snapshot.normalRarityCatches,
                        tone = palette.info,
                    )
                    if (snapshot.radiantCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_radiant_label),
                            count = snapshot.radiantCatches,
                            tone = radiantTone,
                        )
                    }
                    if (snapshot.newCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_new_label),
                            count = snapshot.newCatches,
                            tone = palette.success,
                        )
                    }
                }
            }

            // 效率卡使用柔和主色高亮底与边框，视觉聚焦实时产出速率
            val efficiencyShape = RoundedCornerShape(style.radii.card)
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = efficiencyShape,
                color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.42f else 0.52f),
                border = BorderStroke(
                    width = style.cardBorderWidth.coerceAtLeast(MaaDesignTokens.Border.selected),
                    color = scheme.primary.copy(alpha = 0.45f),
                ),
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
                            text = stringResource(R.string.fishing_stats_kpi_rate_title),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.primary,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        val (sampleLabelRes, sampleTone) = when {
                            snapshot.totalCatches == 0 || snapshot.totalDurationSecs == 0L ->
                                R.string.fishing_stats_sample_empty to palette.neutral
                            snapshot.totalDurationSecs < STABLE_SAMPLE_SECS ->
                                R.string.fishing_stats_sample_short to palette.warning
                            else ->
                                R.string.fishing_stats_sample_stable to palette.success
                        }
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(style.radii.inner))
                                .background(sampleTone.container)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(sampleLabelRes),
                                style = MaterialTheme.typography.labelSmall,
                                fontSize = 10.sp,
                                fontWeight = FontWeight.Medium,
                                color = sampleTone.content,
                                maxLines = 1,
                            )
                        }
                    }
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = formatRate2(snapshot.catchesPerMinute),
                            style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_rate_per_min_unit),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 4.dp),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_est_per_hour,
                            formatRate1(snapshot.estimatedCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_peak_per_hour,
                            formatRate1(snapshot.bestCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }

        // 第二行：抛竿与收竿率 + 累计时长与高频鱼种
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_casts_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = "${formatRate1(snapshot.catchRatePct)}%",
                    style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = scheme.onSurface,
                )
                Text(
                    text = stringResource(R.string.fishing_stats_casts_total, snapshot.totalCasts),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurface,
                    maxLines = 1,
                )
                Text(
                    text = stringResource(
                        R.string.fishing_stats_casts_detail,
                        snapshot.totalEscaped,
                        snapshot.totalTimeouts,
                        snapshot.totalEats,
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }

            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_duration_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = formatDuration(snapshot.totalDurationSecs),
                    style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = stringResource(
                        R.string.fishing_stats_active_days_sessions,
                        snapshot.activeDays,
                        snapshot.totalSessions,
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                )
                val topFish = snapshot.speciesBreakdown.firstOrNull()
                if (topFish != null) {
                    val tone = rarityTone(topFish.rarity)
                    Row(
                        modifier = Modifier
                            .clip(RoundedCornerShape(style.radii.inner))
                            .background(tone.container.copy(alpha = 0.7f))
                            .maaClickable(
                                shape = RoundedCornerShape(style.radii.inner),
                                onClick = { onInspectTopSpecies(topFish.name) },
                            )
                            .padding(horizontal = 6.dp, vertical = 3.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        HandbookItemIcon(
                            itemName = topFish.name,
                            size = 22.dp,
                            contentDescription = topFish.name,
                            fallback = { RarityMiniPill(rarity = topFish.rarity, tone = tone) },
                        )
                        Text(
                            text = topFish.name,
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f, fill = false),
                        )
                        Text(
                            text = "×${topFish.count}",
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                            color = tone.content,
                        )
                    }
                } else {
                    Text(
                        text = stringResource(R.string.fishing_stats_top_species_empty),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

/** Arc 账本模式 2×2 主 KPI 网格：平铺无边框微差底色块 + Light tnum 主角数字 + 消除 10sp 微缩彩丸 */
@Composable
internal fun ArcKpiMetricsGrid(
    snapshot: FishingLedgerSnapshot,
    onInspectTopSpecies: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val tileShape = RoundedCornerShape(style.radii.inner)
    val tileBg = innerTileContainerColor()
    val tileBorder = innerTileBorder()
    val accentText = scheme.onPrimaryContainer

    val raritySummary = buildList {
        add("${stringResource(R.string.fishing_stats_rarity_gold_short)} ${snapshot.goldRarityCatches}")
        add("${stringResource(R.string.fishing_stats_rarity_purple_short)} ${snapshot.purpleRarityCatches}")
        add("${stringResource(R.string.fishing_stats_rarity_normal_short)} ${snapshot.normalRarityCatches}")
        if (snapshot.radiantCatches > 0) {
            add("${stringResource(R.string.fishing_stats_radiant_label)} ${snapshot.radiantCatches}")
        }
    }.joinToString(" · ")

    Column(verticalArrangement = Arrangement.spacedBy(style.layout.itemSpacing)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(style.layout.itemSpacing),
        ) {
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = tileBg,
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_kpi_catches_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = snapshot.totalCatches.toString(),
                            style = MaterialTheme.typography.headlineLarge,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_unit_fish),
                            style = MaterialTheme.typography.labelMedium,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 3.dp),
                        )
                    }
                    Text(
                        text = raritySummary,
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.42f else 0.55f),
                border = tileBorder,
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
                            text = stringResource(R.string.fishing_stats_kpi_rate_title),
                            style = MaterialTheme.typography.labelMedium,
                            color = accentText,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        val (sampleLabelRes, sampleTone) = when {
                            snapshot.totalCatches == 0 || snapshot.totalDurationSecs == 0L ->
                                R.string.fishing_stats_sample_empty to palette.neutral
                            snapshot.totalDurationSecs < STABLE_SAMPLE_SECS ->
                                R.string.fishing_stats_sample_short to palette.warning
                            else ->
                                R.string.fishing_stats_sample_stable to palette.success
                        }
                        Text(
                            text = stringResource(sampleLabelRes),
                            style = MaterialTheme.typography.labelSmall,
                            color = sampleTone.content,
                            maxLines = 1,
                        )
                    }
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = formatRate2(snapshot.catchesPerMinute),
                            style = MaterialTheme.typography.headlineLarge,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_rate_per_min_unit),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 3.dp),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_est_per_hour,
                            formatRate1(snapshot.estimatedCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = accentText,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_peak_per_hour,
                            formatRate1(snapshot.bestCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }

        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(style.layout.itemSpacing),
        ) {
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = tileBg,
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_kpi_casts_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "${formatRate1(snapshot.catchRatePct)}%",
                        style = MaterialTheme.typography.headlineMedium.copy(
                            fontWeight = FontWeight.Light,
                            fontFeatureSettings = "tnum",
                        ),
                        color = scheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.fishing_stats_casts_total, snapshot.totalCasts),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_casts_detail,
                            snapshot.totalEscaped,
                            snapshot.totalTimeouts,
                            snapshot.totalEats,
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = tileBg,
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_kpi_duration_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = formatDuration(snapshot.totalDurationSecs),
                        style = MaterialTheme.typography.headlineMedium.copy(
                            fontWeight = FontWeight.Light,
                            fontFeatureSettings = "tnum",
                        ),
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_active_days_sessions,
                            snapshot.activeDays,
                            snapshot.totalSessions,
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    val topFish = snapshot.speciesBreakdown.firstOrNull()
                    if (topFish != null) {
                        val tone = rarityTone(topFish.rarity)
                        Row(
                            modifier = Modifier
                                .clip(RoundedCornerShape(style.radii.segment))
                                .maaClickable(
                                    shape = RoundedCornerShape(style.radii.segment),
                                    onClick = { onInspectTopSpecies(topFish.name) },
                                )
                                .padding(vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            HandbookItemIcon(
                                itemName = topFish.name,
                                size = 22.dp,
                                contentDescription = topFish.name,
                                fallback = {
                                    Box(
                                        modifier = Modifier
                                            .size(MaaDesignTokens.IconSize.dotSm)
                                            .clip(CircleShape)
                                            .background(tone.content),
                                    )
                                },
                            )
                            Text(
                                text = topFish.name,
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f, fill = false),
                            )
                            Text(
                                text = "×${topFish.count}",
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = accentText,
                            )
                        }
                    } else {
                        Text(
                            text = stringResource(R.string.fishing_stats_top_species_empty),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }
    }
}
