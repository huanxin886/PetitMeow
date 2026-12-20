package com.aliothmoon.maafw.ui.stats

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.FilterChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.PickupItemRecord
import com.aliothmoon.maafw.stats.PickupSortMode
import com.aliothmoon.maafw.stats.PickupSource
import com.aliothmoon.maafw.stats.PickupStatsBus
import com.aliothmoon.maafw.stats.PickupStatsSnapshot
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.theme.MaaDesignTokens

/** #421 拾取/获得物品统计 LazyColumn 面板。 */
@OptIn(ExperimentalLayoutApi::class)
internal fun LazyListScope.pickupStatsSection(
    snapshot: PickupStatsSnapshot,
    dailyOnly: Boolean,
    sourceFilter: PickupSource?,
    sortMode: PickupSortMode,
    onDailyOnlyChange: (Boolean) -> Unit,
    onSourceFilterChange: (PickupSource?) -> Unit,
    onSortModeChange: (PickupSortMode) -> Unit,
    onRequestClearAll: () -> Unit,
) {
    val rows = snapshot.query(
        dailyOnly = dailyOnly,
        sourceFilter = sourceFilter,
        sortMode = sortMode,
    )
    val totalQty = rows.sumOf { it.count }

    item(key = "pickup_controls") {
        val context = LocalContext.current
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(R.string.pickup_summary_count, rows.size, totalQty),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        MaaOutlinedButton(
                            onClick = {
                                val json = PickupStatsBus.exportJson()
                                val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                                cm?.setPrimaryClip(ClipData.newPlainText("pickup_stats", json))
                                Toast.makeText(context, R.string.pickup_export_copied, Toast.LENGTH_SHORT).show()
                            },
                        ) {
                            Text(stringResource(R.string.pickup_export_json))
                        }
                        MaaOutlinedButton(onClick = onRequestClearAll) {
                            Text(stringResource(R.string.pickup_clear_all))
                        }
                    }
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = dailyOnly,
                        onClick = { onDailyOnlyChange(true) },
                        label = { Text(stringResource(R.string.pickup_scope_today)) },
                    )
                    FilterChip(
                        selected = !dailyOnly,
                        onClick = { onDailyOnlyChange(false) },
                        label = { Text(stringResource(R.string.pickup_scope_all)) },
                    )
                    FilterChip(
                        selected = sortMode == PickupSortMode.COUNT_DESC,
                        onClick = { onSortModeChange(PickupSortMode.COUNT_DESC) },
                        label = { Text(stringResource(R.string.pickup_sort_count)) },
                    )
                    FilterChip(
                        selected = sortMode == PickupSortMode.RECENT_DESC,
                        onClick = { onSortModeChange(PickupSortMode.RECENT_DESC) },
                        label = { Text(stringResource(R.string.pickup_sort_recent)) },
                    )
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = sourceFilter == null,
                        onClick = { onSourceFilterChange(null) },
                        label = { Text(stringResource(R.string.pickup_source_all)) },
                    )
                    FilterChip(
                        selected = sourceFilter == PickupSource.PICKUP,
                        onClick = { onSourceFilterChange(PickupSource.PICKUP) },
                        label = { Text(stringResource(R.string.pickup_source_pickup)) },
                    )
                    FilterChip(
                        selected = sourceFilter == PickupSource.SHORE,
                        onClick = { onSourceFilterChange(PickupSource.SHORE) },
                        label = { Text(stringResource(R.string.pickup_source_shore)) },
                    )
                    FilterChip(
                        selected = sourceFilter == PickupSource.INSECT,
                        onClick = { onSourceFilterChange(PickupSource.INSECT) },
                        label = { Text(stringResource(R.string.pickup_source_insect)) },
                    )
                    FilterChip(
                        selected = sourceFilter == PickupSource.OTHER,
                        onClick = { onSourceFilterChange(PickupSource.OTHER) },
                        label = { Text(stringResource(R.string.pickup_source_other)) },
                    )
                }
            }
        }
    }

    if (rows.isEmpty()) {
        item(key = "pickup_empty") {
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Text(
                    text = stringResource(R.string.pickup_empty_hint),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                )
            }
        }
    } else {
        items(items = rows, key = { "pickup_${it.source}_${it.itemName}" }) { rec ->
            PickupItemRow(rec)
        }
    }
}

@Composable
private fun PickupItemRow(rec: PickupItemRecord) {
    val sourceLabel = when (rec.pickupSource) {
        PickupSource.PICKUP -> R.string.pickup_source_pickup
        PickupSource.SHORE -> R.string.pickup_source_shore
        PickupSource.INSECT -> R.string.pickup_source_insect
        PickupSource.OTHER -> R.string.pickup_source_other
    }
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = rec.itemName,
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = stringResource(sourceLabel),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Text(
                text = "×${rec.count}",
                style = MaterialTheme.typography.titleMedium.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.primary,
            )
        }
    }
}
