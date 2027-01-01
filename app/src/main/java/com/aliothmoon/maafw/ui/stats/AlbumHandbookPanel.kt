package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Checkbox
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookGroup
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.AlbumStaleItem
import com.aliothmoon.maafw.stats.AlbumUncoveredScope
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.theme.LocalMaaPalette
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon

/**
 * 317 种生物图鉴与「游戏图鉴」视图（对齐上游 #717 + #748 `bd29efa6`）：
 * - 严格按游戏内 27 套 / 317 槽位顺序（水生 -> 陆地 -> 海岸）；
 * - 宽屏每行 6 列，窄屏自适应折行（3 列），每格展示真实物种图标与未收集灰度态；
 * - 筛选时保留原始 1-based 槽位编号与完整分组进度；
 * - 支持单击查看完整图鉴详情（含体长、特别提示、描述与获取条件）并勾选/取消收集。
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
    // 1. 总进度概览卡 + 图鉴安全同步待确认弹窗与未覆盖告警横幅
    item(key = "album_overview") {
        val ratio = if (snapshot.totalSpecies > 0) {
            snapshot.collectedCount.toFloat() / snapshot.totalSpecies.toFloat()
        } else {
            0f
        }
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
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
            AlbumSyncProposalHost()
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

private data class ExtendedRecordSummary(
    val record: AlbumMajorCategoryRecord,
    val collected: Int,
    val total: Int,
    val unlocked: List<String>,
    val subSummary: String,
)

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun AlbumExtendedCategoriesCard(
    records: List<AlbumMajorCategoryRecord>,
    query: String,
) {
    val trimmedQuery = query.trim().lowercase()
    val scheme = MaterialTheme.colorScheme
    val summaries = remember(records) {
        records.map { record ->
            val (collected, total) = record.summaryProgress()
            val unlocked = record.allUnlockedNames()
            val subSummary = record.subCategories.values
                .filterNot { AlbumMajorCategoryRecord.isOverviewSubName(it.subName) }
                .joinToString(" · ") { sub ->
                    if (sub.total > 0) "${sub.subName} ${sub.collected}/${sub.total}"
                    else "${sub.subName} ${sub.unlockedNames.size}"
                }
            ExtendedRecordSummary(
                record = record,
                collected = collected,
                total = total,
                unlocked = unlocked,
                subSummary = subSummary,
            )
        }
    }
    val matchedByMajor = remember(summaries, trimmedQuery) {
        summaries.associate { summary ->
            summary.record.major to if (trimmedQuery.isEmpty()) {
                summary.unlocked
            } else {
                summary.unlocked.filter { it.lowercase().contains(trimmedQuery) }
            }
        }
    }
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
            summaries.forEach { summary ->
                val record = summary.record
                val majorLabel = when (record.major) {
                    "plant" -> stringResource(R.string.album_major_plant)
                    "furniture" -> stringResource(R.string.album_major_furniture)
                    "clothing" -> stringResource(R.string.album_major_clothing)
                    "dish" -> stringResource(R.string.album_major_dish)
                    "misc" -> stringResource(R.string.album_major_misc)
                    else -> record.major
                }
                val collected = summary.collected
                val total = summary.total
                val ratio = if (total > 0) (collected.toFloat() / total.toFloat()).coerceIn(0f, 1f) else 0f
                val unlocked = summary.unlocked
                val matchedItems = matchedByMajor[record.major].orEmpty()

                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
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
                            text = if (total > 0) {
                                "$collected / $total"
                            } else {
                                stringResource(R.string.album_unlocked_count, unlocked.size)
                            },
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.primary,
                        )
                    }
                    if (total > 0) {
                        LinearProgressIndicator(
                            progress = { ratio },
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }
                    val subSummary = summary.subSummary
                    if (subSummary.isNotEmpty()) {
                        Text(
                            text = subSummary,
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    if (matchedItems.isNotEmpty()) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            matchedItems.take(8).forEach { itemName ->
                                Surface(
                                    shape = RoundedCornerShape(6.dp),
                                    color = scheme.surfaceVariant.copy(alpha = 0.5f),
                                ) {
                                    Row(
                                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 3.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                                    ) {
                                        HandbookItemIcon(
                                            itemName = itemName,
                                            size = 20.dp,
                                            contentDescription = itemName,
                                            fallback = {
                                                Box(
                                                    modifier = Modifier
                                                        .size(MaaDesignTokens.IconSize.dotSm)
                                                        .clip(CircleShape)
                                                        .background(scheme.primary.copy(alpha = 0.65f)),
                                                )
                                            },
                                        )
                                        Text(
                                            text = itemName,
                                            style = MaterialTheme.typography.labelSmall,
                                            color = scheme.onSurface,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                }
                            }
                            if (matchedItems.size > 8) {
                                Surface(
                                    shape = RoundedCornerShape(6.dp),
                                    color = scheme.surfaceVariant.copy(alpha = 0.35f),
                                ) {
                                    Text(
                                        text = stringResource(
                                            R.string.album_unlocked_more_suffix,
                                            matchedItems.size,
                                        ).trim(),
                                        style = MaterialTheme.typography.labelSmall,
                                        color = scheme.onSurfaceVariant,
                                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 4.dp),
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
    val scheme = MaterialTheme.colorScheme
    val rarity = remember(slot.species.rarity) { FishRarity.fromWire(slot.species.rarity) }
    val tone = rarityTone(rarity)
    val cellShape = RoundedCornerShape(8.dp)
    val containerColor = if (slot.collected) {
        tone.container.copy(alpha = 0.36f)
    } else {
        scheme.surfaceVariant.copy(alpha = 0.32f)
    }
    val borderColor = if (slot.collected) {
        tone.content.copy(alpha = 0.55f)
    } else {
        scheme.outlineVariant
    }

    Surface(
        modifier = modifier.maaClickable(shape = cellShape, onClick = onClick),
        shape = cellShape,
        color = containerColor,
        border = BorderStroke(1.dp, borderColor),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 6.dp, vertical = 6.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "#${slot.slotNumber}",
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Text(
                    text = if (slot.collected) "✓" else "○",
                    style = MaterialTheme.typography.labelSmall,
                    fontWeight = FontWeight.Bold,
                    color = if (slot.collected) tone.content else scheme.onSurfaceVariant,
                )
            }
            Box(
                modifier = Modifier
                    .size(48.dp)
                    .clip(RoundedCornerShape(8.dp))
                    .background(
                        if (slot.collected) {
                            scheme.surface.copy(alpha = 0.55f)
                        } else {
                            scheme.surfaceVariant.copy(alpha = 0.45f)
                        },
                    ),
                contentAlignment = Alignment.Center,
            ) {
                HandbookItemIcon(
                    itemName = slot.species.name,
                    size = 44.dp,
                    locked = !slot.collected,
                    contentDescription = slot.species.name,
                    fallback = {
                        Text(
                            text = "#${slot.slotNumber}",
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = if (slot.collected) {
                                tone.content
                            } else {
                                scheme.onSurfaceVariant.copy(alpha = 0.7f)
                            },
                        )
                    },
                )
            }
            Text(
                text = slot.species.name,
                style = MaterialTheme.typography.bodySmall,
                fontWeight = if (slot.collected) FontWeight.Medium else FontWeight.Normal,
                color = if (slot.collected) scheme.onSurface else scheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.fillMaxWidth(),
            )
        }
    }
}

/** 物种详情与获取条件弹窗（支持大图标、体长/特别提示/描述展示与勾选/取消收集状态）。 */
@Composable
internal fun AlbumSpeciesDetailDialog(
    slot: AlbumHandbookSlot,
    onToggleCollected: (HarvestSpeciesSpec) -> Unit,
    onDismiss: () -> Unit,
) {
    val sp = slot.species
    val rarity = remember(sp.rarity) { FishRarity.fromWire(sp.rarity) }

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                SpeciesDialogHeader(
                    itemName = sp.name,
                    titleText = "#${slot.slotNumber} ${sp.name}",
                    rarity = rarity,
                    rank = sp.rank,
                    nameTw = sp.nameTw,
                    nameEn = sp.nameEn,
                    iconSize = 52.dp,
                    locked = !slot.collected,
                )
            },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    SpeciesCatalogDetailSection(spec = sp)
                }
            },
            confirmButton = {
                TextButton(onClick = { onToggleCollected(sp) }) {
                    Text(
                        text = stringResource(
                            if (slot.collected) {
                                R.string.album_action_mark_uncollected
                            } else {
                                R.string.album_action_mark_collected
                            },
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
}

/** 订阅图鉴安全同步待处理提案：展示未覆盖总数告警横幅、待确认提示条与自动弹出的清理确认对话框。 */
@Composable
private fun AlbumSyncProposalHost() {
    val proposal by AlbumProgressBus.pendingProposal.collectAsStateWithLifecycle()

    // 使用 rememberSaveable 持久化弹窗状态与已自动提示的过期集合指纹，避免 LazyColumn 滚动回收再进入时反复弹框
    var showStaleDialog by rememberSaveable { mutableStateOf(false) }
    var lastAutoPromptedStaleKey by rememberSaveable { mutableStateOf<String?>(null) }

    val staleKey = remember(proposal?.stale) {
        proposal?.stale?.takeIf { it.isNotEmpty() }?.sorted()?.joinToString(",")
    }

    LaunchedEffect(staleKey) {
        if (staleKey != null && lastAutoPromptedStaleKey != staleKey) {
            lastAutoPromptedStaleKey = staleKey
            showStaleDialog = true
        } else if (staleKey == null) {
            lastAutoPromptedStaleKey = null
            showStaleDialog = false
        }
    }

    val current = proposal ?: return

    if (current.hasUncovered) {
        AlbumUncoveredWarningBanner(
            uncovered = current.uncovered,
            onDismiss = { AlbumProgressBus.dismissUncoveredWarning() },
        )
    }

    if (current.hasStale) {
        AlbumStalePendingBanner(
            staleCount = current.staleItems.size,
            onReview = { showStaleDialog = true },
        )
    }

    if (showStaleDialog && current.hasStale) {
        AlbumStaleCleanupDialog(
            staleItems = current.staleItems,
            onConfirm = { toRemove, toKeep ->
                val result = AlbumProgressBus.confirmStaleCleanup(
                    toRemove = toRemove,
                    toKeep = toKeep,
                )
                if (result.persisted) {
                    showStaleDialog = false
                }
            },
            onDismiss = { showStaleDialog = false },
        )
    }
}

@Composable
private fun albumSyncCategoryLabel(categoryKey: String): String = when (categoryKey.trim().lowercase()) {
    "fish" -> stringResource(R.string.album_kind_fish)
    "insect", "land" -> stringResource(R.string.album_kind_insect)
    "shore", "star" -> stringResource(R.string.album_kind_shore)
    "plant" -> stringResource(R.string.album_major_plant)
    "furniture" -> stringResource(R.string.album_major_furniture)
    "clothing" -> stringResource(R.string.album_major_clothing)
    "dish", "dishes" -> stringResource(R.string.album_major_dish)
    "misc" -> stringResource(R.string.album_major_misc)
    "crop" -> stringResource(R.string.album_sync_category_crop)
    "flower" -> stringResource(R.string.album_sync_category_flower)
    else -> categoryKey
}

/** 门禁 4 未覆盖总数告警横幅：当游戏标题总数低于本地目录条目数时明确说明已跳过过期清理。 */
@Composable
internal fun AlbumUncoveredWarningBanner(
    uncovered: List<AlbumUncoveredScope>,
    onDismiss: () -> Unit,
    modifier: Modifier = Modifier,
) {
    if (uncovered.isEmpty()) return
    val warningTone = LocalMaaPalette.current.warning
    val shape = RoundedCornerShape(12.dp)
    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = shape,
        color = warningTone.container.copy(alpha = 0.72f),
        border = BorderStroke(1.dp, warningTone.content.copy(alpha = 0.45f)),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(
                    imageVector = MaaIcons.WarningAmber,
                    contentDescription = null,
                    tint = warningTone.content,
                    modifier = Modifier.size(18.dp),
                )
                Text(
                    text = stringResource(R.string.album_sync_uncovered_banner_title),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = warningTone.content,
                    modifier = Modifier.weight(1f),
                )
                TextButton(onClick = onDismiss) {
                    Text(
                        text = stringResource(R.string.album_sync_uncovered_dismiss),
                        color = warningTone.content,
                    )
                }
            }
            uncovered.forEach { scope ->
                Text(
                    text = stringResource(
                        R.string.album_sync_uncovered_banner_line,
                        albumSyncCategoryLabel(scope.categoryKey),
                        scope.knownCount,
                        scope.reportedTotal,
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
        }
    }
}

/** 待处理过期标记提示条：用户暂缓弹窗后可随时重新打开逐项确认。 */
@Composable
private fun AlbumStalePendingBanner(
    staleCount: Int,
    onReview: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val warningTone = LocalMaaPalette.current.warning
    val shape = RoundedCornerShape(12.dp)
    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = shape,
        color = warningTone.container.copy(alpha = 0.85f),
        border = BorderStroke(1.dp, warningTone.content.copy(alpha = 0.55f)),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(
                imageVector = MaaIcons.WarningAmber,
                contentDescription = null,
                tint = warningTone.content,
                modifier = Modifier.size(20.dp),
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = stringResource(R.string.album_sync_stale_banner_title, staleCount),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = warningTone.content,
                )
                Text(
                    text = stringResource(R.string.album_sync_stale_banner_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
            Button(onClick = onReview) {
                Text(text = stringResource(R.string.album_sync_stale_review_action))
            }
        }
    }
}

/**
 * 过期标记清理确认弹窗（对齐上游 PR #1683）：
 * - 逐项切换「取消标记（勾选）」与「保留并加入白名单（未勾选）」；
 * - 支持一键全选取消或全部保留，确认后通过 [AlbumProgressBus.confirmStaleCleanup] 单次原子落盘。
 */
@Composable
internal fun AlbumStaleCleanupDialog(
    staleItems: List<AlbumStaleItem>,
    onConfirm: (toRemove: Set<String>, toKeep: Set<String>) -> Unit,
    onDismiss: () -> Unit,
) {
    val unmarkSelection = remember(staleItems) {
        mutableStateMapOf<String, Boolean>().apply {
            staleItems.forEach { put(it.id, true) }
        }
    }
    val unmarkCount = staleItems.count { unmarkSelection[it.id] == true }
    val keepCount = staleItems.size - unmarkCount
    val scheme = MaterialTheme.colorScheme

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Row(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Icon(
                        imageVector = MaaIcons.WarningAmber,
                        contentDescription = null,
                        tint = LocalMaaPalette.current.warning.content,
                    )
                    Text(
                        text = stringResource(R.string.album_sync_stale_dialog_title),
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                }
            },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Text(
                        text = stringResource(R.string.album_sync_stale_dialog_desc, staleItems.size),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.album_sync_stale_selection_summary,
                                unmarkCount,
                                keepCount,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.Medium,
                            color = scheme.primary,
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            TextButton(
                                onClick = {
                                    staleItems.forEach { unmarkSelection[it.id] = true }
                                },
                            ) {
                                Text(text = stringResource(R.string.album_sync_stale_select_all_unmark))
                            }
                            TextButton(
                                onClick = {
                                    staleItems.forEach { unmarkSelection[it.id] = false }
                                },
                            ) {
                                Text(text = stringResource(R.string.album_sync_stale_select_all_keep))
                            }
                        }
                    }
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 300.dp)
                            .verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        staleItems.forEach { item ->
                            val willUnmark = unmarkSelection[item.id] == true
                            val rowShape = RoundedCornerShape(8.dp)
                            Surface(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .maaClickable(shape = rowShape) {
                                        unmarkSelection[item.id] = !willUnmark
                                    },
                                shape = rowShape,
                                color = if (willUnmark) {
                                    scheme.errorContainer.copy(alpha = 0.35f)
                                } else {
                                    scheme.surfaceVariant.copy(alpha = 0.45f)
                                },
                                border = BorderStroke(
                                    width = 1.dp,
                                    color = if (willUnmark) {
                                        scheme.error.copy(alpha = 0.45f)
                                    } else {
                                        scheme.outlineVariant
                                    },
                                ),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 8.dp, vertical = 6.dp),
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Checkbox(
                                        checked = willUnmark,
                                        onCheckedChange = { checked ->
                                            unmarkSelection[item.id] = checked
                                        },
                                    )
                                    HandbookItemIcon(
                                        itemName = item.displayName,
                                        size = 28.dp,
                                        contentDescription = item.displayName,
                                        fallback = {
                                            Box(
                                                modifier = Modifier
                                                    .size(MaaDesignTokens.IconSize.dotSm)
                                                    .clip(CircleShape)
                                                    .background(scheme.primary.copy(alpha = 0.65f)),
                                            )
                                        },
                                    )
                                    Column(modifier = Modifier.weight(1f)) {
                                        Text(
                                            text = item.displayName,
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = FontWeight.Medium,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                        Text(
                                            text = albumSyncCategoryLabel(item.categoryKey),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = scheme.onSurfaceVariant,
                                        )
                                    }
                                    Text(
                                        text = stringResource(
                                            if (willUnmark) {
                                                R.string.album_sync_stale_state_unmark
                                            } else {
                                                R.string.album_sync_stale_state_keep
                                            },
                                        ),
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = FontWeight.SemiBold,
                                        color = if (willUnmark) scheme.error else scheme.primary,
                                    )
                                }
                            }
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        val toRemove = staleItems
                            .filter { unmarkSelection[it.id] == true }
                            .map { it.id }
                            .toSet()
                        val toKeep = staleItems
                            .filter { unmarkSelection[it.id] != true }
                            .map { it.id }
                            .toSet()
                        onConfirm(toRemove, toKeep)
                    },
                ) {
                    Text(text = stringResource(R.string.album_sync_stale_apply_action))
                }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}
