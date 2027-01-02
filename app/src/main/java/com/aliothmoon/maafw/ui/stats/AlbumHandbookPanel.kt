package com.aliothmoon.maafw.ui.stats

import android.graphics.BitmapFactory
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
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
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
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
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumCropCorrectionResult
import com.aliothmoon.maafw.stats.AlbumCropValidator
import com.aliothmoon.maafw.stats.AlbumHandbookGroup
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.AlbumLastSyncSummary
import com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.AlbumRadiantFilter
import com.aliothmoon.maafw.stats.AlbumReviewCropRecord
import com.aliothmoon.maafw.stats.AlbumStaleItem
import com.aliothmoon.maafw.stats.AlbumUncoveredScope
import com.aliothmoon.maafw.stats.AlbumUncollectGuardResult
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.theme.LocalMaaPalette
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext

/** 图鉴面板内联焕彩筛选状态（保持 [albumHandbookSection] 既有签名完全向后兼容）。 */
private object AlbumRadiantPanelUiState {
    private val _radiantFilter = MutableStateFlow(AlbumRadiantFilter.ALL)
    val radiantFilter: StateFlow<AlbumRadiantFilter> = _radiantFilter.asStateFlow()

    fun setFilter(filter: AlbumRadiantFilter) {
        _radiantFilter.value = filter
    }
}

private const val RADIANT_STARS_FILLED = "\u2726\u2726"
private const val RADIANT_STARS_OUTLINE = "\u2727\u2727"
private val RADIANT_GOLD_ACCENT = Color(0xFFF59E0B)
private val RADIANT_SHIMMER_COLORS = listOf(
    Color(0xFFFDE047),
    Color(0xFF38BDF8),
    Color(0xFFF472B6),
    Color(0xFF34D399),
    Color(0xFFFDE047),
)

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
                        Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                            Text(
                                text = stringResource(R.string.album_progress_title),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = "$RADIANT_STARS_FILLED ${
                                    stringResource(
                                        R.string.album_radiant_count_summary,
                                        snapshot.radiantCount,
                                        snapshot.totalSpecies,
                                    )
                                }",
                                style = MaterialTheme.typography.labelSmall,
                                fontWeight = FontWeight.Medium,
                                color = RADIANT_GOLD_ACCENT,
                            )
                        }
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
            AlbumSyncProposalHost(snapshot = snapshot)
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
            AlbumRadiantFilterRow(
                radiantGlowEnabled = snapshot.radiantGlowEnabled,
            )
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
                snapshot = snapshot,
                onInspectSlot = onInspectSlot,
            )
        }
    }

    item(key = "album_radiant_filtered_empty") {
        val radiantFilter by AlbumRadiantPanelUiState.radiantFilter.collectAsStateWithLifecycle()
        val anyVisible = remember(groups, snapshot.radiantSpeciesIds, radiantFilter) {
            if (radiantFilter == AlbumRadiantFilter.ALL) {
                true
            } else {
                groups.any { grp ->
                    grp.visibleSlots.any { slot ->
                        val isRad = slot.radiant || slot.species.id in snapshot.radiantSpeciesIds
                        when (radiantFilter) {
                            AlbumRadiantFilter.ALL -> true
                            AlbumRadiantFilter.RADIANT -> isRad
                            AlbumRadiantFilter.NON_RADIANT -> !isRad
                        }
                    }
                }
            }
        }
        if (!anyVisible) {
            MaaEmptyState(
                icon = MaaIcons.Telemetry,
                title = stringResource(R.string.album_empty_title),
                hint = stringResource(R.string.album_empty_hint),
            )
        }
    }
}

@Composable
private fun AlbumRadiantFilterRow(
    radiantGlowEnabled: Boolean,
) {
    val radiantFilter by AlbumRadiantPanelUiState.radiantFilter.collectAsStateWithLifecycle()
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState()),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        MaaChoiceChip(
            selected = radiantFilter == AlbumRadiantFilter.ALL,
            onClick = { AlbumRadiantPanelUiState.setFilter(AlbumRadiantFilter.ALL) },
            label = stringResource(R.string.album_radiant_filter_all),
        )
        MaaChoiceChip(
            selected = radiantFilter == AlbumRadiantFilter.RADIANT,
            onClick = { AlbumRadiantPanelUiState.setFilter(AlbumRadiantFilter.RADIANT) },
            label = "$RADIANT_STARS_FILLED ${stringResource(R.string.album_radiant_filter_yes)}",
        )
        MaaChoiceChip(
            selected = radiantFilter == AlbumRadiantFilter.NON_RADIANT,
            onClick = { AlbumRadiantPanelUiState.setFilter(AlbumRadiantFilter.NON_RADIANT) },
            label = stringResource(R.string.album_radiant_filter_no),
        )
        MaaChoiceChip(
            selected = radiantGlowEnabled,
            onClick = { AlbumProgressBus.setRadiantGlowEnabled(!radiantGlowEnabled) },
            label = stringResource(
                if (radiantGlowEnabled) R.string.album_radiant_glow_on else R.string.album_radiant_glow_off,
            ),
        )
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
    snapshot: AlbumProgressSnapshot,
    onInspectSlot: (AlbumHandbookSlot) -> Unit,
) {
    val radiantFilter by AlbumRadiantPanelUiState.radiantFilter.collectAsStateWithLifecycle()
    val effectiveSlots = remember(group.visibleSlots, snapshot.collectedIds, snapshot.radiantSpeciesIds, radiantFilter) {
        group.visibleSlots.mapNotNull { slot ->
            val isRad = slot.radiant || slot.species.id in snapshot.radiantSpeciesIds
            val isCol = slot.collected || slot.species.id in snapshot.collectedIds || isRad
            val matchesRad = when (radiantFilter) {
                AlbumRadiantFilter.ALL -> true
                AlbumRadiantFilter.RADIANT -> isRad
                AlbumRadiantFilter.NON_RADIANT -> !isRad
            }
            if (!matchesRad) null else slot.copy(collected = isCol, radiant = isRad)
        }
    }
    if (effectiveSlots.isEmpty()) return

    val radiantInSet = remember(group, snapshot.radiantSpeciesIds) {
        maxOf(
            group.radiantInSet,
            group.visibleSlots.count { it.radiant || it.species.id in snapshot.radiantSpeciesIds },
        )
    }
    val allCollected = group.collectedInSet >= group.totalInSet && group.totalInSet > 0
    var protectedBatchCount by remember { mutableStateOf<Int?>(null) }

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
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = "${group.collectedInSet} / ${group.totalInSet}",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.primary,
                        )
                        if (radiantInSet > 0) {
                            Text(
                                text = "$RADIANT_STARS_FILLED $radiantInSet",
                                style = MaterialTheme.typography.labelSmall,
                                fontWeight = FontWeight.SemiBold,
                                color = RADIANT_GOLD_ACCENT,
                            )
                        }
                    }
                }
                TextButton(
                    onClick = {
                        if (!allCollected) {
                            AlbumProgressBus.markSetCollected(group.set.id, true)
                        } else {
                            when (val guard = AlbumProgressBus.uncollectSetWithGuard(group.set.id, releaseRadiant = false)) {
                                is AlbumUncollectGuardResult.Applied -> Unit
                                is AlbumUncollectGuardResult.BlockedByRadiant -> {
                                    protectedBatchCount = guard.protectedSpeciesIds.size
                                }
                            }
                        }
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
                val rows = effectiveSlots.chunked(columns)
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    rows.forEach { rowSlots ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            rowSlots.forEach { slot ->
                                AlbumSlotCell(
                                    slot = slot,
                                    radiantGlowEnabled = snapshot.radiantGlowEnabled,
                                    modifier = Modifier.weight(1f),
                                    onClick = { onInspectSlot(slot) },
                                    onToggleRadiant = { AlbumProgressBus.toggleRadiant(slot.species.id) },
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

    protectedBatchCount?.let { count ->
        AlbumRadiantUncollectGuardDialog(
            message = stringResource(R.string.album_radiant_uncollect_guard_batch, count),
            onConfirm = {
                AlbumProgressBus.uncollectSetWithGuard(group.set.id, releaseRadiant = true)
                protectedBatchCount = null
            },
            onDismiss = { protectedBatchCount = null },
        )
    }
}

@Composable
private fun AlbumSlotCell(
    slot: AlbumHandbookSlot,
    radiantGlowEnabled: Boolean,
    modifier: Modifier = Modifier,
    onClick: () -> Unit,
    onToggleRadiant: () -> Unit,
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
    val borderColor = when {
        slot.radiant -> RADIANT_GOLD_ACCENT.copy(alpha = 0.85f)
        slot.collected -> tone.content.copy(alpha = 0.55f)
        else -> scheme.outlineVariant
    }
    val iconShape = RoundedCornerShape(8.dp)
    val toggleRadiantCd = stringResource(R.string.album_radiant_badge_cd)

    Surface(
        modifier = modifier.maaClickable(shape = cellShape, onClick = onClick),
        shape = cellShape,
        color = containerColor,
        border = BorderStroke(if (slot.radiant) 1.5.dp else 1.dp, borderColor),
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
            // 仅在可视区域内且开启光效开关时创建无限流光动画，滚出视口自动销毁零消耗（对齐 #1898）
            val glowBorderModifier = if (slot.radiant && radiantGlowEnabled) {
                val transition = rememberInfiniteTransition(label = "radiant_glow")
                val shift by transition.animateFloat(
                    initialValue = 0f,
                    targetValue = 180f,
                    animationSpec = infiniteRepeatable(
                        animation = tween(durationMillis = 2400, easing = LinearEasing),
                        repeatMode = RepeatMode.Restart,
                    ),
                    label = "radiant_glow_shift",
                )
                Modifier.border(
                    width = 2.dp,
                    brush = Brush.linearGradient(
                        colors = RADIANT_SHIMMER_COLORS,
                        start = Offset(shift - 90f, 0f),
                        end = Offset(shift + 90f, 90f),
                    ),
                    shape = iconShape,
                )
            } else {
                Modifier
            }
            Box(
                modifier = Modifier
                    .size(54.dp)
                    .clip(iconShape)
                    .then(glowBorderModifier)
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
                // 左下角双星焕彩快捷标记（对齐上游 PR #1898）
                val starBadgeShape = RoundedCornerShape(topEnd = 6.dp, bottomStart = 6.dp)
                Surface(
                    modifier = Modifier
                        .align(Alignment.BottomStart)
                        .semantics { contentDescription = toggleRadiantCd }
                        .maaClickable(shape = starBadgeShape, onClick = onToggleRadiant),
                    shape = starBadgeShape,
                    color = if (slot.radiant) {
                        RADIANT_GOLD_ACCENT.copy(alpha = 0.92f)
                    } else {
                        scheme.surface.copy(alpha = 0.72f)
                    },
                ) {
                    Text(
                        text = if (slot.radiant) RADIANT_STARS_FILLED else RADIANT_STARS_OUTLINE,
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.Bold,
                        color = if (slot.radiant) Color.White else scheme.onSurfaceVariant.copy(alpha = 0.72f),
                        modifier = Modifier.padding(horizontal = 4.dp, vertical = 1.dp),
                    )
                }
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

/** 解除已焕彩物种前的二次确认弹窗（单项与批量取消收集共用，对齐 PR #1898 + #1917）。 */
@Composable
internal fun AlbumRadiantUncollectGuardDialog(
    message: String,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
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
                        tint = RADIANT_GOLD_ACCENT,
                    )
                    Text(
                        text = stringResource(R.string.album_radiant_uncollect_guard_title),
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                }
            },
            text = {
                Text(
                    text = message,
                    style = MaterialTheme.typography.bodyMedium,
                )
            },
            confirmButton = {
                TextButton(onClick = onConfirm) {
                    Text(
                        text = stringResource(R.string.album_radiant_uncollect_guard_confirm),
                        color = MaterialTheme.colorScheme.error,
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

/** 物种详情与获取条件弹窗（支持大图标、焕彩双星标记、解除焕彩保护二次确认与勾选/取消收集状态）。 */
@Composable
internal fun AlbumSpeciesDetailDialog(
    slot: AlbumHandbookSlot,
    onToggleCollected: (HarvestSpeciesSpec) -> Unit,
    onDismiss: () -> Unit,
) {
    val sp = slot.species
    val rarity = remember(sp.rarity) { FishRarity.fromWire(sp.rarity) }
    val liveSnapshot by AlbumProgressBus.state.collectAsStateWithLifecycle()
    val liveRadiant = sp.id in liveSnapshot.radiantSpeciesIds
    val liveCollected = sp.id in liveSnapshot.collectedIds || liveRadiant
    var showRadiantGuard by remember { mutableStateOf(false) }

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
                    locked = !liveCollected,
                )
            },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        MaaOutlinedButton(
                            onClick = { AlbumProgressBus.toggleRadiant(sp.id) },
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = "$RADIANT_STARS_FILLED ${
                                    stringResource(
                                        if (liveRadiant) {
                                            R.string.album_radiant_action_unmark
                                        } else {
                                            R.string.album_radiant_action_mark
                                        },
                                    )
                                }",
                                color = if (liveRadiant) RADIANT_GOLD_ACCENT else MaterialTheme.colorScheme.primary,
                            )
                        }
                    }
                    SpeciesCatalogDetailSection(spec = sp)
                }
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        if (liveCollected && liveRadiant) {
                            showRadiantGuard = true
                        } else {
                            onToggleCollected(sp)
                        }
                    },
                ) {
                    Text(
                        text = stringResource(
                            if (liveCollected) {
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

    if (showRadiantGuard) {
        AlbumRadiantUncollectGuardDialog(
            message = stringResource(R.string.album_radiant_uncollect_guard_single, sp.name),
            onConfirm = {
                AlbumProgressBus.requestUncollect(listOf(sp.id), releaseRadiant = true)
                showRadiantGuard = false
                onDismiss()
            },
            onDismiss = { showRadiantGuard = false },
        )
    }
}

/** 订阅图鉴安全同步待处理提案：展示最近同步焕彩摘要、单格原图纠错入口、未覆盖告警横幅与过期清理弹窗。 */
@Composable
private fun AlbumSyncProposalHost(
    snapshot: AlbumProgressSnapshot,
) {
    val proposal by AlbumProgressBus.pendingProposal.collectAsStateWithLifecycle()

    // 使用 rememberSaveable 持久化弹窗状态与已自动提示的过期集合指纹，避免 LazyColumn 滚动回收再进入时反复弹框
    var showStaleDialog by rememberSaveable { mutableStateOf(false) }
    var showCropReviewDialog by rememberSaveable { mutableStateOf(false) }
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

    snapshot.lastSyncSummary?.let { summary ->
        if (summary.addedRadiantCount > 0 || summary.skippedTabs.isNotEmpty()) {
            AlbumLastSyncRadiantBanner(summary = summary)
        }
    }

    if (snapshot.recentReviewCrops.isNotEmpty()) {
        val maxReviewCount = remember(snapshot.recentReviewCrops) {
            snapshot.recentReviewCrops.count { it.requiresMaxReview }
        }
        AlbumReviewCropsBanner(
            cropCount = snapshot.recentReviewCrops.size,
            maxReviewCount = maxReviewCount,
            onOpenReview = { showCropReviewDialog = true },
        )
    }

    if (showCropReviewDialog && snapshot.recentReviewCrops.isNotEmpty()) {
        AlbumCropReviewDialog(
            crops = snapshot.recentReviewCrops,
            onDismiss = { showCropReviewDialog = false },
        )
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
private fun AlbumLastSyncRadiantBanner(
    summary: AlbumLastSyncSummary,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val shape = RoundedCornerShape(12.dp)
    val skippedLabels = summary.skippedTabs.map { albumSyncCategoryLabel(it) }.joinToString(", ")
    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = shape,
        color = scheme.secondaryContainer.copy(alpha = 0.55f),
        border = BorderStroke(1.dp, RADIANT_GOLD_ACCENT.copy(alpha = 0.45f)),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            if (summary.addedRadiantCount > 0) {
                Text(
                    text = "$RADIANT_STARS_FILLED ${
                        stringResource(R.string.album_radiant_sync_added_banner, summary.addedRadiantCount)
                    }",
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = RADIANT_GOLD_ACCENT,
                )
            }
            if (skippedLabels.isNotEmpty()) {
                Text(
                    text = stringResource(R.string.album_radiant_sync_skipped_hint, skippedLabels),
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun AlbumReviewCropsBanner(
    cropCount: Int,
    maxReviewCount: Int,
    onOpenReview: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val warningTone = LocalMaaPalette.current.warning
    val shape = RoundedCornerShape(12.dp)
    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = shape,
        color = warningTone.container.copy(alpha = 0.72f),
        border = BorderStroke(1.dp, warningTone.content.copy(alpha = 0.45f)),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(
                imageVector = MaaIcons.Edit,
                contentDescription = null,
                tint = warningTone.content,
                modifier = Modifier.size(20.dp),
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = stringResource(R.string.album_radiant_crop_banner_title, cropCount),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = warningTone.content,
                )
                Text(
                    text = if (maxReviewCount > 0) {
                        stringResource(R.string.album_radiant_crop_banner_max_hint, maxReviewCount)
                    } else {
                        stringResource(R.string.album_radiant_crop_banner_hint)
                    },
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
            MaaButton(onClick = onOpenReview) {
                Text(text = stringResource(R.string.album_radiant_crop_banner_action))
            }
        }
    }
}

/**
 * 「对照原图更正名称」弹窗（对齐上游 PR #1917）：
 * - 展示单格裁剪原图（经 JPEG 魔数与体积校验解码，零整屏截图）；
 * - 支持一键复制识别原文、点击候选名称填入或手动改名；
 * - 历史纠错遇原图金字 MAX 时预填名称并要求显式点击「应用并复核」后才补记焕彩；
 * - 名称不存在或同批重复时在行内提示错误并暂停提交，清空输入可跳过。
 */
private sealed interface AlbumCropInputError {
    data class NotFound(val inputName: String) : AlbumCropInputError
    data class Duplicate(val speciesName: String) : AlbumCropInputError
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun AlbumCropReviewDialog(
    crops: List<AlbumReviewCropRecord>,
    onDismiss: () -> Unit,
) {
    val clipboardManager = LocalClipboardManager.current
    val scheme = MaterialTheme.colorScheme
    val draftInputs = remember {
        mutableStateMapOf<String, String>().apply {
            crops.forEach { crop ->
                put(crop.id, crop.prefilledHistoryName ?: crop.suggestedName)
            }
        }
    }
    val errorByCropId = remember {
        mutableStateMapOf<String, AlbumCropInputError>()
    }
    val usedSpeciesIds = remember { mutableStateListOf<String>() }

    // 增量同步待核对列表键：提交或跳过单项时仅清理已移除项，完整保留其余未提交草稿与行内错误提示
    LaunchedEffect(crops) {
        val activeIds = crops.mapTo(HashSet(crops.size)) { it.id }
        draftInputs.keys.retainAll(activeIds)
        errorByCropId.keys.retainAll(activeIds)
        crops.forEach { crop ->
            if (crop.id !in draftInputs) {
                draftInputs[crop.id] = crop.prefilledHistoryName ?: crop.suggestedName
            }
        }
    }

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Text(
                    text = stringResource(R.string.album_radiant_crop_dialog_title),
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                )
            },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Text(
                        text = stringResource(R.string.album_radiant_crop_dialog_desc),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                    LazyColumn(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 380.dp),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    ) {
                        items(items = crops, key = { it.id }) { crop ->
                            val draft = draftInputs[crop.id] ?: (crop.prefilledHistoryName ?: crop.suggestedName)
                            val inputError = errorByCropId[crop.id]
                            val errorText = when (inputError) {
                                is AlbumCropInputError.NotFound ->
                                    stringResource(R.string.album_radiant_crop_err_not_found, inputError.inputName)
                                is AlbumCropInputError.Duplicate ->
                                    stringResource(R.string.album_radiant_crop_err_duplicate, inputError.speciesName)
                                null -> null
                            }
                            val candidates = remember(crop.rawText, crop.tab) {
                                AlbumProgressBus.suggestSpeciesCandidates(crop.rawText, crop.tab)
                            }
                            // 后台 IO 线程异步校验并解码 Base64 JPEG，避免主线程同步解码引起弹窗掉帧
                            val decodedBitmap by produceState<ImageBitmap?>(initialValue = null, key1 = crop.jpegBase64) {
                                value = withContext(MaaDispatchers.IO) {
                                    AlbumCropValidator.validateAndDecodeJpegBase64(crop.jpegBase64)?.let { bytes ->
                                        try {
                                            BitmapFactory.decodeByteArray(bytes, 0, bytes.size)?.asImageBitmap()
                                        } catch (ce: CancellationException) {
                                            throw ce
                                        } catch (_: Throwable) {
                                            null
                                        }
                                    }
                                }
                            }
                            Surface(
                                modifier = Modifier.fillMaxWidth(),
                                shape = RoundedCornerShape(10.dp),
                                color = scheme.surfaceVariant.copy(alpha = 0.42f),
                                border = BorderStroke(
                                    width = 1.dp,
                                    color = if (crop.hasMaxBadge) {
                                        RADIANT_GOLD_ACCENT.copy(alpha = 0.7f)
                                    } else {
                                        scheme.outlineVariant
                                    },
                                ),
                            ) {
                                Column(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(10.dp),
                                    verticalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Box(
                                            modifier = Modifier
                                                .size(72.dp)
                                                .clip(RoundedCornerShape(8.dp))
                                                .background(scheme.surface),
                                            contentAlignment = Alignment.Center,
                                        ) {
                                            val bmp = decodedBitmap
                                            if (bmp != null) {
                                                Image(
                                                    bitmap = bmp,
                                                    contentDescription = crop.rawText,
                                                    contentScale = ContentScale.Fit,
                                                    modifier = Modifier.size(72.dp),
                                                )
                                            } else {
                                                Text(
                                                    text = stringResource(R.string.album_radiant_crop_image_unavailable),
                                                    style = MaterialTheme.typography.labelSmall,
                                                    color = scheme.onSurfaceVariant,
                                                    textAlign = TextAlign.Center,
                                                )
                                            }
                                        }
                                        Column(
                                            modifier = Modifier.weight(1f),
                                            verticalArrangement = Arrangement.spacedBy(4.dp),
                                        ) {
                                            Text(
                                                text = albumSyncCategoryLabel(crop.tab),
                                                style = MaterialTheme.typography.labelSmall,
                                                color = scheme.primary,
                                                fontWeight = FontWeight.SemiBold,
                                            )
                                            Text(
                                                text = stringResource(R.string.album_radiant_crop_ocr_raw, crop.rawText),
                                                style = MaterialTheme.typography.bodySmall,
                                                fontWeight = FontWeight.Medium,
                                            )
                                            if (crop.hasMaxBadge) {
                                                Text(
                                                    text = "$RADIANT_STARS_FILLED ${stringResource(R.string.album_radiant_crop_max_badge)}",
                                                    style = MaterialTheme.typography.labelSmall,
                                                    fontWeight = FontWeight.Bold,
                                                    color = RADIANT_GOLD_ACCENT,
                                                )
                                            }
                                            TextButton(
                                                onClick = {
                                                    clipboardManager.setText(AnnotatedString(crop.rawText))
                                                    draftInputs[crop.id] = crop.rawText
                                                    errorByCropId.remove(crop.id)
                                                },
                                            ) {
                                                Text(text = stringResource(R.string.album_radiant_crop_copy_raw))
                                            }
                                        }
                                    }

                                    if (crop.requiresMaxReview) {
                                        Text(
                                            text = stringResource(R.string.album_radiant_crop_max_review_hint),
                                            style = MaterialTheme.typography.bodySmall,
                                            color = LocalMaaPalette.current.warning.content,
                                        )
                                    }

                                    if (candidates.isNotEmpty()) {
                                        Text(
                                            text = stringResource(R.string.album_radiant_crop_candidates_label),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = scheme.onSurfaceVariant,
                                        )
                                        FlowRow(
                                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                                            verticalArrangement = Arrangement.spacedBy(6.dp),
                                        ) {
                                            candidates.forEach { sp ->
                                                MaaChoiceChip(
                                                    selected = draft.trim() == sp.name,
                                                    onClick = {
                                                        draftInputs[crop.id] = sp.name
                                                        errorByCropId.remove(crop.id)
                                                    },
                                                    label = sp.name,
                                                )
                                            }
                                        }
                                    }

                                    OutlinedTextField(
                                        value = draft,
                                        onValueChange = { next ->
                                            draftInputs[crop.id] = next
                                            errorByCropId.remove(crop.id)
                                        },
                                        singleLine = true,
                                        isError = errorText != null,
                                        modifier = Modifier.fillMaxWidth(),
                                        label = {
                                            Text(text = stringResource(R.string.album_radiant_crop_input_label))
                                        },
                                        supportingText = errorText?.let { msg ->
                                            { Text(text = msg, color = scheme.error) }
                                        },
                                    )

                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.End,
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        TextButton(
                                            onClick = {
                                                errorByCropId.remove(crop.id)
                                                AlbumProgressBus.skipReviewCrop(crop.id)
                                            },
                                        ) {
                                            Text(text = stringResource(R.string.album_radiant_crop_skip))
                                        }
                                        MaaButton(
                                            onClick = {
                                                when (
                                                    val res = AlbumProgressBus.applyCropCorrection(
                                                        cropId = crop.id,
                                                        inputName = draft,
                                                        confirmRadiant = crop.hasMaxBadge,
                                                        usedInBatchIds = usedSpeciesIds.toSet(),
                                                    )
                                                ) {
                                                    is AlbumCropCorrectionResult.Applied -> {
                                                        usedSpeciesIds.add(res.speciesId)
                                                        errorByCropId.remove(crop.id)
                                                    }

                                                    AlbumCropCorrectionResult.Skipped,
                                                    AlbumCropCorrectionResult.CropNotFound,
                                                    -> {
                                                        errorByCropId.remove(crop.id)
                                                    }

                                                    is AlbumCropCorrectionResult.NotFound -> {
                                                        errorByCropId[crop.id] = AlbumCropInputError.NotFound(res.inputName)
                                                    }

                                                    is AlbumCropCorrectionResult.DuplicateInBatch -> {
                                                        errorByCropId[crop.id] = AlbumCropInputError.Duplicate(res.speciesName)
                                                    }

                                                    is AlbumCropCorrectionResult.RequiresMaxReviewConfirmation -> {
                                                        draftInputs[crop.id] = res.prefilledName
                                                    }
                                                }
                                            },
                                        ) {
                                            Text(
                                                text = stringResource(
                                                    if (crop.hasMaxBadge) {
                                                        R.string.album_radiant_crop_apply_review_max
                                                    } else {
                                                        R.string.album_radiant_crop_apply
                                                    },
                                                ),
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.album_radiant_crop_close))
                }
            },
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
            MaaButton(onClick = onReview) {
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
