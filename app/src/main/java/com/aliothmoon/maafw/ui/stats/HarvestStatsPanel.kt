package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestLedgerSnapshot
import com.aliothmoon.maafw.stats.RadiantSplitFilter
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.stats.charts.HarvestHourlyRadiantChartCard
import com.aliothmoon.maafw.ui.stats.charts.RadiantNormalSplitBar

internal enum class HarvestViewScope {
    SESSION,
    TODAY,
    ALL,
}

/**
 * 赶海（[HarvestKind.SHORE]）与捕虫（[HarvestKind.INSECT]）采集统计面板：
 * - 支持「本次 / 今日 / 全部」范围切换；
 * - 展示总收获、已识别种数与物种计数排行（带真实物种图标与点击详情弹窗）；
 * - 未识别 OCR 文本独立保留展示，便于后续词表补充。
 */
internal fun LazyListScope.harvestStatsSection(
    kind: HarvestKind,
    scope: HarvestViewScope,
    todayKey: String,
    snapshot: HarvestLedgerSnapshot,
    onSelectScope: (HarvestViewScope) -> Unit,
    onInspectSpecies: (String) -> Unit,
    radiantFilter: RadiantSplitFilter = RadiantSplitFilter.ALL,
    onSelectRadiantFilter: (RadiantSplitFilter) -> Unit = {},
) {
    val latestSessionId = snapshot.sessions
        .filter { it.harvestKind == kind }
        .maxByOrNull { it.updatedAtMs }
        ?.sessionId
    val summary = when (scope) {
        HarvestViewScope.SESSION -> if (latestSessionId != null) {
            snapshot.summarize(kind = kind, sessionId = latestSessionId)
        } else {
            snapshot.summarize(kind = kind, sessionId = "__none__")
        }
        HarvestViewScope.TODAY -> snapshot.summarize(kind = kind, dayKey = todayKey)
        HarvestViewScope.ALL -> snapshot.summarize(kind = kind)
    }
    val unrecognizedForKind = snapshot.unrecognized.filter {
        it.kindHint.isBlank() || it.kindHint.equals(kind.wire, ignoreCase = true)
    }
    val unrecognizedTotal = unrecognizedForKind.sumOf { it.count }

    item(key = "harvest_scope_${kind.wire}") {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaChoiceChip(
                selected = scope == HarvestViewScope.SESSION,
                onClick = { onSelectScope(HarvestViewScope.SESSION) },
                label = stringResource(R.string.harvest_scope_session),
            )
            MaaChoiceChip(
                selected = scope == HarvestViewScope.TODAY,
                onClick = { onSelectScope(HarvestViewScope.TODAY) },
                label = stringResource(R.string.harvest_scope_today),
            )
            MaaChoiceChip(
                selected = scope == HarvestViewScope.ALL,
                onClick = { onSelectScope(HarvestViewScope.ALL) },
                label = stringResource(R.string.harvest_scope_all),
            )
        }
    }

    item(key = "harvest_overview_${kind.wire}") {
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceEvenly,
                ) {
                    HarvestKpiItem(
                        label = stringResource(R.string.harvest_kpi_total),
                        value = summary.totalCount.toString(),
                    )
                    HarvestKpiItem(
                        label = stringResource(R.string.stats_radiant_split_radiant),
                        value = summary.radiantCount.toString(),
                    )
                    HarvestKpiItem(
                        label = stringResource(R.string.stats_radiant_split_regular),
                        value = summary.regularCount.toString(),
                    )
                    HarvestKpiItem(
                        label = stringResource(R.string.harvest_kpi_species),
                        value = summary.speciesCounts.size.toString(),
                    )
                    HarvestKpiItem(
                        label = stringResource(R.string.harvest_kpi_unrecognized),
                        value = unrecognizedTotal.toString(),
                    )
                }
                if (summary.totalCount > 0) {
                    RadiantNormalSplitBar(
                        totalCatches = summary.totalCount,
                        radiantCatches = summary.radiantCount,
                    )
                }
            }
        }
    }

    if (summary.totalCount > 0) {
        item(key = "harvest_hourly_split_${kind.wire}") {
            HarvestHourlyRadiantChartCard(summary = summary)
        }
    }

    if (summary.totalCount == 0 && unrecognizedForKind.isEmpty()) {
        item(key = "harvest_empty_${kind.wire}") {
            MaaEmptyState(
                icon = MaaIcons.Telemetry,
                title = stringResource(R.string.harvest_empty_title),
                hint = stringResource(
                    if (kind == HarvestKind.SHORE) {
                        R.string.harvest_empty_shore_hint
                    } else {
                        R.string.harvest_empty_insect_hint
                    },
                ),
            )
        }
        return
    }

    if (summary.speciesCounts.isNotEmpty()) {
        item(key = "harvest_species_list_${kind.wire}") {
            val catalog = rememberHarvestCatalog()
            val ranked = remember(summary, radiantFilter) {
                summary.filteredSpeciesSplits(radiantFilter)
            }
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.harvest_species_rank_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaChoiceChip(
                            selected = radiantFilter == RadiantSplitFilter.ALL,
                            onClick = { onSelectRadiantFilter(RadiantSplitFilter.ALL) },
                            label = stringResource(R.string.stats_radiant_filter_all),
                        )
                        MaaChoiceChip(
                            selected = radiantFilter == RadiantSplitFilter.RADIANT_ONLY,
                            onClick = { onSelectRadiantFilter(RadiantSplitFilter.RADIANT_ONLY) },
                            label = stringResource(R.string.stats_radiant_filter_radiant),
                        )
                        MaaChoiceChip(
                            selected = radiantFilter == RadiantSplitFilter.REGULAR_ONLY,
                            onClick = { onSelectRadiantFilter(RadiantSplitFilter.REGULAR_ONLY) },
                            label = stringResource(R.string.stats_radiant_filter_regular),
                        )
                    }
                    if (ranked.isEmpty()) {
                        Text(
                            text = stringResource(R.string.harvest_species_filter_empty),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.xs),
                        )
                    }
                    ranked.forEachIndexed { idx, splitItem ->
                        val name = splitItem.name
                        val count = when (radiantFilter) {
                            RadiantSplitFilter.ALL -> splitItem.totalCount
                            RadiantSplitFilter.RADIANT_ONLY -> splitItem.radiantCount
                            RadiantSplitFilter.REGULAR_ONLY -> splitItem.regularCount
                        }
                        if (idx > 0) {
                            HorizontalDivider(
                                color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.4f),
                            )
                        }
                        val spec = remember(name, catalog) { catalog.findByNameOrAlias(name) }
                        val rarity = remember(spec) {
                            if (spec != null) FishRarity.fromWire(spec.rarity) else FishRarity.UNKNOWN
                        }
                        val tone = rarityTone(rarity)
                        val rowShape = RoundedCornerShape(8.dp)
                        val iconShape = RoundedCornerShape(7.dp)
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(rowShape)
                                .maaClickable(shape = rowShape, onClick = { onInspectSpecies(name) })
                                .padding(
                                    horizontal = MaaDesignTokens.Spacing.xs,
                                    vertical = MaaDesignTokens.Spacing.xs,
                                ),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(36.dp)
                                    .clip(iconShape)
                                    .background(tone.container.copy(alpha = 0.45f))
                                    .border(
                                        width = MaaDesignTokens.Separator.thickness,
                                        color = tone.content.copy(alpha = 0.4f),
                                        shape = iconShape,
                                    ),
                                contentAlignment = Alignment.Center,
                            ) {
                                HandbookItemIcon(
                                    itemName = spec?.name ?: name,
                                    size = 32.dp,
                                    contentDescription = name,
                                    fallback = { RarityMiniPill(rarity = rarity, tone = tone) },
                                )
                            }
                            Column(
                                modifier = Modifier.weight(1f),
                                verticalArrangement = Arrangement.spacedBy(2.dp),
                            ) {
                                Text(
                                    text = name,
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = FontWeight.Medium,
                                    color = MaterialTheme.colorScheme.onSurface,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                Row(
                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    if (spec != null && spec.rank > 0) {
                                        Text(
                                            text = SpeciesMetadataFormatter.formatRankStars(spec.rank),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaaTheme.palette.warning.content,
                                            maxLines = 1,
                                        )
                                    }
                                    Text(
                                        text = stringResource(
                                            R.string.harvest_species_split_badge_fmt,
                                            splitItem.radiantCount,
                                            splitItem.regularCount,
                                        ),
                                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        maxLines = 1,
                                    )
                                }
                            }
                            Text(
                                text = "×$count",
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = MaterialTheme.colorScheme.primary,
                            )
                            Icon(
                                imageVector = MaaIcons.KeyboardArrowRight,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.size(16.dp),
                            )
                        }
                    }
                }
            }
        }
    }

    if (unrecognizedForKind.isNotEmpty()) {
        item(key = "harvest_unrecognized_${kind.wire}") {
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.harvest_unrecognized_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.tertiary,
                    )
                    unrecognizedForKind.take(20).forEach { entry ->
                        Text(
                            text = "• ${entry.rawText} (×${entry.count})",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }
        }
    }
}

/** 赶海与捕虫物种轻量详情弹窗（复用 [HarvestCatalog.findByNameOrAlias] 展示图标、体长、描述与出没条件）。 */
@Composable
internal fun HarvestSpeciesDetailDialogHost(
    inspectedSpeciesName: String?,
    onDismiss: () -> Unit,
) {
    if (inspectedSpeciesName == null) return
    val catalog = rememberHarvestCatalog()
    val spec = remember(inspectedSpeciesName, catalog) {
        catalog.findByNameOrAlias(inspectedSpeciesName)
    }
    val displayName = spec?.name ?: inspectedSpeciesName
    val rarity = remember(spec) {
        if (spec != null) FishRarity.fromWire(spec.rarity) else FishRarity.UNKNOWN
    }

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                SpeciesDialogHeader(
                    itemName = displayName,
                    titleText = displayName,
                    rarity = rarity,
                    rank = spec?.rank ?: 0,
                    nameTw = spec?.nameTw.orEmpty(),
                    nameEn = spec?.nameEn.orEmpty(),
                    iconSize = 56.dp,
                )
            },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    if (spec != null) {
                        SpeciesCatalogDetailSection(spec = spec)
                    } else {
                        Text(
                            text = stringResource(R.string.stats_chart_price_unknown_rarity),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.common_close))
                }
            },
        )
    }
}

@Composable
private fun HarvestKpiItem(
    label: String,
    value: String,
) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Text(
            text = value,
            style = MaterialTheme.typography.headlineSmall,
            fontWeight = FontWeight.Bold,
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}
