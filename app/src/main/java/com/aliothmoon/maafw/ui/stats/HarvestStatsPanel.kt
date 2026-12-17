package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestLedgerSnapshot
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState

internal enum class HarvestViewScope {
    SESSION,
    TODAY,
    ALL,
}

/**
 * 赶海（[HarvestKind.SHORE]）与捕虫（[HarvestKind.INSECT]）采集统计面板：
 * - 支持「本次 / 今日 / 全部」范围切换；
 * - 展示总收获、已识别种数与物种计数排行；
 * - 未识别 OCR 文本独立保留展示，便于后续词表补充。
 */
internal fun LazyListScope.harvestStatsSection(
    kind: HarvestKind,
    scope: HarvestViewScope,
    todayKey: String,
    snapshot: HarvestLedgerSnapshot,
    onSelectScope: (HarvestViewScope) -> Unit,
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
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(MaaDesignTokens.Spacing.md),
                horizontalArrangement = Arrangement.SpaceEvenly,
            ) {
                HarvestKpiItem(
                    label = stringResource(R.string.harvest_kpi_total),
                    value = summary.totalCount.toString(),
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
                    summary.speciesCounts.entries
                        .sortedByDescending { it.value }
                        .forEachIndexed { idx, (name, count) ->
                            if (idx > 0) {
                                HorizontalDivider(
                                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.4f),
                                )
                            }
                            Row(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .padding(vertical = MaaDesignTokens.Spacing.xs),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Text(
                                    text = name,
                                    style = MaterialTheme.typography.bodyMedium,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    modifier = Modifier.weight(1f),
                                )
                                Text(
                                    text = "×$count",
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = FontWeight.SemiBold,
                                    color = MaterialTheme.colorScheme.primary,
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
