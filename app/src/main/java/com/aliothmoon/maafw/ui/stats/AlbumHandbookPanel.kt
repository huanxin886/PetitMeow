package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookGroup
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.maaClickable

/**
 * 317 种生物图鉴与「游戏图鉴」视图（对齐上游 #717 + #748 `bd29efa6`）：
 * - 严格按游戏内 27 套 / 317 槽位顺序（水生 -> 陆地 -> 海岸）；
 * - 宽屏每行 6 列，窄屏自适应折行（3 列）；
 * - 筛选时保留原始 1-based 槽位编号与完整分组进度；
 * - 支持单击勾选、按套批量全选/取消、未收集物种获取条件展示。
 */
internal fun LazyListScope.albumHandbookSection(
    snapshot: AlbumProgressSnapshot,
    groups: List<AlbumHandbookGroup>,
    kindFilter: HarvestKind?,
    collectionFilter: AlbumCollectionFilter,
    query: String,
    onKindFilterChange: (HarvestKind?) -> Unit,
    onCollectionFilterChange: (AlbumCollectionFilter) -> Unit,
    onQueryChange: (String) -> Unit,
    onInspectSlot: (AlbumHandbookSlot) -> Unit,
) {
    // 1. 总进度概览卡
    item(key = "album_overview") {
        val ratio = if (snapshot.totalSpecies > 0) {
            snapshot.collectedCount.toFloat() / snapshot.totalSpecies.toFloat()
        } else {
            0f
        }
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(R.string.album_progress_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = "${snapshot.collectedCount} / ${snapshot.totalSpecies}",
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                LinearProgressIndicator(
                    progress = { ratio },
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    snapshot.byKind.forEach { kp ->
                        val labelRes = when (kp.kind) {
                            HarvestKind.FISH -> R.string.album_kind_fish
                            HarvestKind.INSECT -> R.string.album_kind_insect
                            HarvestKind.SHORE -> R.string.album_kind_shore
                        }
                        Text(
                            text = "${stringResource(labelRes)} ${kp.collected}/${kp.total}",
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }
    }

    // 1b. 万象收藏其他五大类（植物 / 家具 / 服饰 / 菜肴 / 杂物）同步进度概览
    val extendedRecords = AlbumProgressStore.EXTENDED_MAJOR_ORDER
        .mapNotNull { snapshot.extendedCategories[it] }
        .filter { it.subCategories.isNotEmpty() }
    if (extendedRecords.isNotEmpty()) {
        item(key = "album_extended_overview") {
            AlbumExtendedCategoriesCard(
                records = extendedRecords,
                query = query,
            )
        }
    }

    // 2. 筛选控件（大类 + 收集状态 + 关键字搜索）
    item(key = "album_filters") {
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                MaaChoiceChip(
                    selected = kindFilter == null,
                    onClick = { onKindFilterChange(null) },
                    label = stringResource(R.string.album_filter_all),
                )
                MaaChoiceChip(
                    selected = kindFilter == HarvestKind.FISH,
                    onClick = { onKindFilterChange(HarvestKind.FISH) },
                    label = stringResource(R.string.album_kind_fish),
                )
                MaaChoiceChip(
                    selected = kindFilter == HarvestKind.INSECT,
                    onClick = { onKindFilterChange(HarvestKind.INSECT) },
                    label = stringResource(R.string.album_kind_insect),
                )
                MaaChoiceChip(
                    selected = kindFilter == HarvestKind.SHORE,
                    onClick = { onKindFilterChange(HarvestKind.SHORE) },
                    label = stringResource(R.string.album_kind_shore),
                )
            }
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                MaaChoiceChip(
                    selected = collectionFilter == AlbumCollectionFilter.ALL,
                    onClick = { onCollectionFilterChange(AlbumCollectionFilter.ALL) },
                    label = stringResource(R.string.album_state_all),
                )
                MaaChoiceChip(
                    selected = collectionFilter == AlbumCollectionFilter.UNCOLLECTED,
                    onClick = { onCollectionFilterChange(AlbumCollectionFilter.UNCOLLECTED) },
                    label = stringResource(R.string.album_state_uncollected),
                )
                MaaChoiceChip(
                    selected = collectionFilter == AlbumCollectionFilter.COLLECTED,
                    onClick = { onCollectionFilterChange(AlbumCollectionFilter.COLLECTED) },
                    label = stringResource(R.string.album_state_collected),
                )
            }
            OutlinedTextField(
                value = query,
                onValueChange = onQueryChange,
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
                label = { Text(text = stringResource(R.string.album_search_placeholder)) },
            )
        }
    }

    if (groups.isEmpty()) {
        item(key = "album_empty") {
            MaaEmptyState(
                icon = MaaIcons.Telemetry,
                title = stringResource(R.string.album_empty_title),
                hint = stringResource(R.string.album_empty_hint),
            )
        }
        return
    }

    // 3. 按 27 套游戏图鉴顺序渲染分组（每套保留完整分组进度与原始 1-based 槽位号）
    groups.forEach { group ->
        item(key = "album_set_${group.set.id}") {
            AlbumSetHandbookCard(
                group = group,
                onInspectSlot = onInspectSlot,
            )
        }
    }
}

@Composable
private fun AlbumExtendedCategoriesCard(
    records: List<AlbumMajorCategoryRecord>,
    query: String,
) {
    val trimmedQuery = query.trim().lowercase()
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Text(
                text = stringResource(R.string.album_extended_title),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
            val itemSeparator = stringResource(R.string.album_item_separator)
            records.forEach { record ->
                val majorLabel = when (record.major) {
                    "plant" -> stringResource(R.string.album_major_plant)
                    "furniture" -> stringResource(R.string.album_major_furniture)
                    "clothing" -> stringResource(R.string.album_major_clothing)
                    "dish" -> stringResource(R.string.album_major_dish)
                    "misc" -> stringResource(R.string.album_major_misc)
                    else -> record.major
                }
                val (collected, total) = record.summaryProgress()
                val ratio = if (total > 0) (collected.toFloat() / total.toFloat()).coerceIn(0f, 1f) else 0f
                val unlocked = record.allUnlockedNames()
                val matchedItems = if (trimmedQuery.isEmpty()) {
                    unlocked
                } else {
                    unlocked.filter { it.lowercase().contains(trimmedQuery) }
                }

                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = majorLabel,
                            style = MaterialTheme.typography.bodyMedium,
                            fontWeight = FontWeight.Medium,
                        )
                        Text(
                            text = if (total > 0) "$collected / $total" else stringResource(R.string.album_unlocked_count, unlocked.size),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.primary,
                        )
                    }
                    if (total > 0) {
                        LinearProgressIndicator(
                            progress = { ratio },
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }
                    val subSummary = record.subCategories.values
                        .filterNot { com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord.isOverviewSubName(it.subName) }
                        .joinToString(" · ") { sub ->
                            if (sub.total > 0) "${sub.subName} ${sub.collected}/${sub.total}"
                            else "${sub.subName} ${sub.unlockedNames.size}"
                        }
                    if (subSummary.isNotEmpty()) {
                        Text(
                            text = subSummary,
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    if (matchedItems.isNotEmpty()) {
                        val preview = matchedItems.take(8).joinToString(itemSeparator)
                        val suffix = if (matchedItems.size > 8) stringResource(R.string.album_unlocked_more_suffix, matchedItems.size) else ""
                        Text(
                            text = stringResource(R.string.album_unlocked_preview, preview, suffix),
                            style = MaterialTheme.typography.labelSmall,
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
private fun AlbumSetHandbookCard(
    group: AlbumHandbookGroup,
    onInspectSlot: (AlbumHandbookSlot) -> Unit,
) {
    val allCollected = group.collectedInSet >= group.totalInSet && group.totalInSet > 0

    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = group.set.name,
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "${group.collectedInSet} / ${group.totalInSet}",
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                TextButton(
                    onClick = {
                        AlbumProgressBus.markSetCollected(group.set.id, !allCollected)
                    },
                ) {
                    Text(
                        text = stringResource(
                            if (allCollected) R.string.album_unmark_set else R.string.album_mark_set,
                        ),
                    )
                }
            }

            // 宽屏 6 列 / 窄屏 3 列自适应网格
            BoxWithConstraints(modifier = Modifier.fillMaxWidth()) {
                val columns = if (maxWidth >= 560.dp) 6 else 3
                val rows = group.visibleSlots.chunked(columns)
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    rows.forEach { rowSlots ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            rowSlots.forEach { slot ->
                                AlbumSlotCell(
                                    slot = slot,
                                    modifier = Modifier.weight(1f),
                                    onClick = { onInspectSlot(slot) },
                                )
                            }
                            repeat(columns - rowSlots.size) {
                                Spacer(modifier = Modifier.weight(1f))
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun AlbumSlotCell(
    slot: AlbumHandbookSlot,
    modifier: Modifier = Modifier,
    onClick: () -> Unit,
) {
    val containerColor = if (slot.collected) {
        MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.55f)
    } else {
        MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f)
    }
    val borderColor = if (slot.collected) {
        MaterialTheme.colorScheme.primary.copy(alpha = 0.7f)
    } else {
        MaterialTheme.colorScheme.outlineVariant
    }

    Surface(
        modifier = modifier.maaClickable(onClick = onClick),
        shape = RoundedCornerShape(8.dp),
        color = containerColor,
        border = BorderStroke(1.dp, borderColor),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 6.dp, vertical = 6.dp),
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "#${slot.slotNumber}",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Text(
                    text = if (slot.collected) "✓" else "○",
                    style = MaterialTheme.typography.labelSmall,
                    fontWeight = FontWeight.Bold,
                    color = if (slot.collected) {
                        MaterialTheme.colorScheme.primary
                    } else {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    },
                )
            }
            Text(
                text = slot.species.name,
                style = MaterialTheme.typography.bodySmall,
                fontWeight = if (slot.collected) FontWeight.Medium else FontWeight.Normal,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

/** 物种详情与获取条件弹窗（支持直接勾选/取消收集状态）。 */
@Composable
internal fun AlbumSpeciesDetailDialog(
    slot: AlbumHandbookSlot,
    onToggleCollected: (HarvestSpeciesSpec) -> Unit,
    onDismiss: () -> Unit,
) {
    val sp = slot.species
    AlertDialog(
        onDismissRequest = onDismiss,
        title = {
            Text(text = "#${slot.slotNumber} ${sp.name}")
        },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                if (sp.nameEn.isNotBlank()) {
                    Text(
                        text = sp.nameEn,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                Spacer(modifier = Modifier.height(2.dp))
                Text(
                    text = stringResource(R.string.album_detail_where_fmt, sp.where.ifBlank { "-" }, sp.habitat.ifBlank { "-" }),
                    style = MaterialTheme.typography.bodySmall,
                )
                Text(
                    text = stringResource(R.string.album_detail_time_weather_fmt, sp.time.ifBlank { "all" }, sp.weather.ifBlank { "all" }),
                    style = MaterialTheme.typography.bodySmall,
                )
                if (sp.seasons.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.album_detail_seasons_fmt, sp.seasons.joinToString(", ")),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                if (sp.sources.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.album_detail_sources_fmt, sp.sources.joinToString(" / ")),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
            }
        },
        confirmButton = {
            TextButton(onClick = { onToggleCollected(sp) }) {
                Text(
                    text = stringResource(
                        if (slot.collected) R.string.album_action_mark_uncollected else R.string.album_action_mark_collected,
                    ),
                )
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(text = stringResource(R.string.dialog_cancel))
            }
        },
    )
}
