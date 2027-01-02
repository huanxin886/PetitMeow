package com.aliothmoon.maafw.ui.handbook

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.DeleteSweep
import androidx.compose.material.icons.outlined.DoneAll
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.maaClickable

/** 进度明细弹窗中的批量操作类型。 */
enum class ProgressBatchAction {
    SELECT_ALL,
    CLEAR_ALL,
}

/** 进度明细中的单个统计分组（如按大类的「水生」或按套组的「鱼荡四季」）。 */
data class HandbookProgressGroup(
    val id: String,
    val sectionKey: String,
    val title: String,
    val itemIds: List<String>,
    val subtitle: String? = null,
) {
    val totalCount: Int get() = itemIds.size
    fun collectedCount(collectedIds: Set<String>): Int = itemIds.count { it in collectedIds }
}

/** 进度明细中的一个分区视角（如「按大类查看」「按套组查看」）。 */
data class HandbookProgressSection(
    val key: String,
    val title: String,
    val groups: List<HandbookProgressGroup>,
)

/** 单次批量全选/清空操作的可原位撤销记录。 */
data class ProgressBatchUndoEntry(
    val targetKey: String,
    val affectedItemIds: Set<String>,
    val previousStates: Map<String, Boolean>,
    val action: ProgressBatchAction,
)

/**
 * 进度明细弹窗批量全选 / 清空 / 原位撤销状态机（严格对齐上游 PR #1903）：
 * 1. 互不重叠的分组各自独立保留原位撤销按钮；
 * 2. 若两个分组（如「分类」与「套组」、或「整本」与某分组）改到了同一项，
 *    后操作会自动使较早的重叠撤销失效，防止撤销覆盖新操作；
 * 3. 无实际状态变化的操作不生成空撤销记录；
 * 4. 外部单点修改收集态时调用 [invalidateForExternalChange] 同步失效受影响的撤销记录。
 */
data class HandbookProgressUndoState(
    val entriesByTargetKey: Map<String, ProgressBatchUndoEntry> = emptyMap(),
) {
    fun canUndo(targetKey: String): Boolean = targetKey in entriesByTargetKey

    fun entryFor(targetKey: String): ProgressBatchUndoEntry? = entriesByTargetKey[targetKey]

    /**
     * 对指定分组（或整本 [WHOLE_BOOK_TARGET_KEY]）执行全选或清空，返回更新后的撤销状态与新的收集集合。
     */
    fun recordOperation(
        targetKey: String,
        itemIds: Collection<String>,
        currentCollectedIds: Set<String>,
        action: ProgressBatchAction,
    ): Pair<HandbookProgressUndoState, Set<String>> {
        val targetSet = itemIds.toCollection(LinkedHashSet())
        if (targetSet.isEmpty()) return this to currentCollectedIds

        val previousStates = LinkedHashMap<String, Boolean>(targetSet.size)
        val changedIds = LinkedHashSet<String>()
        val nextCollected = LinkedHashSet<String>(currentCollectedIds)

        for (id in targetSet) {
            val wasCollected = id in currentCollectedIds
            previousStates[id] = wasCollected
            when (action) {
                ProgressBatchAction.SELECT_ALL -> if (!wasCollected) {
                    nextCollected.add(id)
                    changedIds.add(id)
                }
                ProgressBatchAction.CLEAR_ALL -> if (wasCollected) {
                    nextCollected.remove(id)
                    changedIds.add(id)
                }
            }
        }

        if (changedIds.isEmpty()) {
            return this to currentCollectedIds
        }

        // 跨重叠分组自动失效旧撤销：凡与本次目标有交集的旧记录一律失效
        val nextEntries = LinkedHashMap<String, ProgressBatchUndoEntry>()
        for ((key, entry) in entriesByTargetKey) {
            if (key == targetKey) continue
            val overlaps = entry.affectedItemIds.any { it in targetSet }
            if (!overlaps) {
                nextEntries[key] = entry
            }
        }
        nextEntries[targetKey] = ProgressBatchUndoEntry(
            targetKey = targetKey,
            affectedItemIds = targetSet,
            previousStates = previousStates,
            action = action,
        )
        return HandbookProgressUndoState(nextEntries) to nextCollected
    }

    /** 在原处撤销指定分组（或整本）的最近一次批量操作，精确恢复每一项原始收集态。 */
    fun undoOperation(
        targetKey: String,
        currentCollectedIds: Set<String>,
    ): Pair<HandbookProgressUndoState, Set<String>>? {
        val entry = entriesByTargetKey[targetKey] ?: return null
        val restored = LinkedHashSet<String>(currentCollectedIds)
        for ((id, wasCollected) in entry.previousStates) {
            if (wasCollected) restored.add(id) else restored.remove(id)
        }
        val nextEntries = LinkedHashMap<String, ProgressBatchUndoEntry>()
        for ((key, existing) in entriesByTargetKey) {
            if (key == targetKey) continue
            val overlaps = existing.affectedItemIds.any { it in entry.affectedItemIds }
            if (!overlaps) {
                nextEntries[key] = existing
            }
        }
        return HandbookProgressUndoState(nextEntries) to restored
    }

    /** 外部手动变更某批条目的收集态后，自动失效所有涉及这些条目的旧撤销记录。 */
    fun invalidateForExternalChange(changedItemIds: Set<String>): HandbookProgressUndoState {
        if (changedItemIds.isEmpty() || entriesByTargetKey.isEmpty()) return this
        val nextEntries = entriesByTargetKey.filterValues { entry ->
            entry.affectedItemIds.none { it in changedItemIds }
        }
        return if (nextEntries.size == entriesByTargetKey.size) {
            this
        } else {
            HandbookProgressUndoState(nextEntries)
        }
    }

    companion object {
        const val WHOLE_BOOK_TARGET_KEY: String = "__whole_book__"
        val EMPTY: HandbookProgressUndoState = HandbookProgressUndoState()
    }
}

/**
 * 手册页头进度胶囊（对齐上游 PR #1903）：
 * - 未读到记录（[collected] == null）显示 `?` 且禁用点击；
 * - 未收齐采用主题色，收齐（`collected >= total && total > 0`）变绿并带完成勾号；
 * - 点击展开 [HandbookProgressSheet] 查看各分组明细与批量操作。
 */
@Composable
fun HandbookProgressPill(
    label: String,
    collected: Int?,
    total: Int,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val known = collected != null
    val complete = known && total > 0 && collected >= total

    val bgColor = when {
        !known -> scheme.surfaceVariant
        complete -> palette.success.container
        else -> scheme.primaryContainer
    }
    val fgColor = when {
        !known -> scheme.onSurfaceVariant
        complete -> palette.success.content
        else -> scheme.onPrimaryContainer
    }
    val borderColor = when {
        !known -> scheme.outlineVariant
        complete -> palette.success.content.copy(alpha = 0.45f)
        else -> scheme.primary.copy(alpha = 0.4f)
    }
    val countText = if (known) "$collected/$total" else "?"
    val shape = RoundedCornerShape(999.dp)

    Surface(
        modifier = modifier.maaClickable(enabled = known, shape = shape, onClick = onClick),
        shape = shape,
        color = bgColor,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, borderColor),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            if (complete) {
                Icon(
                    imageVector = Icons.Outlined.CheckCircle,
                    contentDescription = null,
                    tint = fgColor,
                    modifier = Modifier.size(14.dp),
                )
            }
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall,
                color = fgColor,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = countText,
                style = MaterialTheme.typography.labelMedium.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                color = fgColor,
            )
        }
    }
}

/**
 * 通用手册页头进度明细弹窗（对齐上游 PR #1903）：
 * - 顶部提供「整本」总进度条、整本全选/清空与原位撤销；
 * - 下方按 [sections] 展示各视角分组进度条（收齐变绿 + 勾号），每行支持全选、清空与原位撤销；
 * - 整本操作覆盖筛选外的所有条目；跨重叠分组自动失效旧撤销由 [undoState] 保证。
 */
@Composable
fun HandbookProgressSheet(
    title: String,
    allItemIds: List<String>,
    collectedIds: Set<String>,
    sections: List<HandbookProgressSection>,
    undoState: HandbookProgressUndoState,
    onApplyBatch: (targetKey: String, itemIds: List<String>, action: ProgressBatchAction) -> Unit,
    onUndoBatch: (targetKey: String) -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val totalCount = allItemIds.size
    val collectedCount = allItemIds.count { it in collectedIds }
    val wholeComplete = totalCount > 0 && collectedCount >= totalCount
    val wholeRatio = if (totalCount > 0) (collectedCount.toFloat() / totalCount.toFloat()).coerceIn(0f, 1f) else 0f
    val wholeCanUndo = undoState.canUndo(HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY)

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(title = title, onClose = onDismiss)

            // 整本进度摘要与全选/清空/原位撤销操作卡
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(12.dp),
                color = if (wholeComplete) {
                    palette.success.container.copy(alpha = 0.45f)
                } else {
                    scheme.surfaceContainerLowest
                },
                border = BorderStroke(
                    MaaDesignTokens.Separator.thickness,
                    if (wholeComplete) palette.success.content.copy(alpha = 0.45f) else scheme.outlineVariant,
                ),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            if (wholeComplete) {
                                Icon(
                                    imageVector = Icons.Outlined.CheckCircle,
                                    contentDescription = null,
                                    tint = palette.success.content,
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                            Text(
                                text = stringResource(R.string.creature_wb_progress_whole_book),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                        Text(
                            text = "$collectedCount / $totalCount",
                            style = MaterialTheme.typography.titleSmall.copy(
                                fontWeight = FontWeight.Bold,
                                fontFeatureSettings = "tnum",
                            ),
                            color = if (wholeComplete) palette.success.content else scheme.primary,
                        )
                    }
                    LinearProgressIndicator(
                        progress = { wholeRatio },
                        modifier = Modifier.fillMaxWidth(),
                        color = if (wholeComplete) palette.success.content else scheme.primary,
                    )
                    Text(
                        text = stringResource(R.string.creature_wb_progress_batch_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        if (wholeCanUndo) {
                            MaaOutlinedButton(
                                onClick = { onUndoBatch(HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY) },
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.AutoMirrored.Outlined.Undo,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.size(4.dp))
                                Text(
                                    text = stringResource(R.string.creature_wb_progress_undo),
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                        } else {
                            MaaOutlinedButton(
                                onClick = {
                                    onApplyBatch(
                                        HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY,
                                        allItemIds,
                                        ProgressBatchAction.SELECT_ALL,
                                    )
                                },
                                enabled = !wholeComplete && totalCount > 0,
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.DoneAll,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.size(4.dp))
                                Text(
                                    text = stringResource(R.string.creature_wb_progress_select_all),
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                            MaaOutlinedButton(
                                onClick = {
                                    onApplyBatch(
                                        HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY,
                                        allItemIds,
                                        ProgressBatchAction.CLEAR_ALL,
                                    )
                                },
                                enabled = collectedCount > 0,
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.DeleteSweep,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.size(4.dp))
                                Text(
                                    text = stringResource(R.string.creature_wb_progress_clear_all),
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                        }
                    }
                }
            }

            LazyColumn(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(8.dp),
                contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.lg),
            ) {
                sections.forEach { section ->
                    item(key = "section_${section.key}") {
                        Column(modifier = Modifier.padding(top = 4.dp)) {
                            Text(
                                text = section.title,
                                style = MaterialTheme.typography.labelLarge,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurfaceVariant,
                            )
                            Spacer(Modifier.height(4.dp))
                            HorizontalDivider()
                        }
                    }
                    items(
                        items = section.groups,
                        key = { "${section.key}:${it.id}" },
                    ) { group ->
                        val targetKey = "${section.key}:${group.id}"
                        val groupCollected = group.collectedCount(collectedIds)
                        val groupTotal = group.totalCount
                        val groupComplete = groupTotal > 0 && groupCollected >= groupTotal
                        val ratio = if (groupTotal > 0) {
                            (groupCollected.toFloat() / groupTotal.toFloat()).coerceIn(0f, 1f)
                        } else {
                            0f
                        }
                        val canUndo = undoState.canUndo(targetKey)

                        Surface(
                            modifier = Modifier.fillMaxWidth(),
                            shape = RoundedCornerShape(10.dp),
                            color = if (groupComplete) {
                                palette.success.container.copy(alpha = 0.3f)
                            } else {
                                scheme.surfaceContainerLowest
                            },
                            border = BorderStroke(
                                MaaDesignTokens.Separator.thickness,
                                if (groupComplete) {
                                    palette.success.content.copy(alpha = 0.45f)
                                } else {
                                    scheme.outlineVariant
                                },
                            ),
                        ) {
                            Row(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .padding(horizontal = 12.dp, vertical = 8.dp),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                Column(
                                    modifier = Modifier.weight(1f),
                                    verticalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.SpaceBetween,
                                    ) {
                                        Row(
                                            modifier = Modifier.weight(1f),
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                                        ) {
                                            if (groupComplete) {
                                                Icon(
                                                    imageVector = Icons.Outlined.CheckCircle,
                                                    contentDescription = null,
                                                    tint = palette.success.content,
                                                    modifier = Modifier.size(15.dp),
                                                )
                                            }
                                            Text(
                                                text = group.title,
                                                style = MaterialTheme.typography.bodyMedium,
                                                fontWeight = FontWeight.Medium,
                                                maxLines = 1,
                                                overflow = TextOverflow.Ellipsis,
                                            )
                                        }
                                        Text(
                                            text = "$groupCollected/$groupTotal",
                                            style = MaterialTheme.typography.labelMedium.copy(
                                                fontWeight = FontWeight.SemiBold,
                                                fontFeatureSettings = "tnum",
                                            ),
                                            color = if (groupComplete) palette.success.content else scheme.primary,
                                        )
                                    }
                                    LinearProgressIndicator(
                                        progress = { ratio },
                                        modifier = Modifier.fillMaxWidth(),
                                        color = if (groupComplete) palette.success.content else scheme.primary,
                                    )
                                }

                                if (canUndo) {
                                    IconButton(onClick = { onUndoBatch(targetKey) }) {
                                        Icon(
                                            imageVector = Icons.AutoMirrored.Outlined.Undo,
                                            contentDescription = stringResource(R.string.creature_wb_progress_undo),
                                            tint = scheme.primary,
                                        )
                                    }
                                } else {
                                    Row(horizontalArrangement = Arrangement.spacedBy(2.dp)) {
                                        IconButton(
                                            enabled = !groupComplete && groupTotal > 0,
                                            onClick = {
                                                onApplyBatch(
                                                    targetKey,
                                                    group.itemIds,
                                                    ProgressBatchAction.SELECT_ALL,
                                                )
                                            },
                                        ) {
                                            Icon(
                                                imageVector = Icons.Outlined.DoneAll,
                                                contentDescription = stringResource(R.string.creature_wb_progress_select_all),
                                                tint = if (!groupComplete && groupTotal > 0) {
                                                    scheme.primary
                                                } else {
                                                    scheme.onSurfaceVariant.copy(alpha = 0.35f)
                                                },
                                                modifier = Modifier.size(18.dp),
                                            )
                                        }
                                        IconButton(
                                            enabled = groupCollected > 0,
                                            onClick = {
                                                onApplyBatch(
                                                    targetKey,
                                                    group.itemIds,
                                                    ProgressBatchAction.CLEAR_ALL,
                                                )
                                            },
                                        ) {
                                            Icon(
                                                imageVector = Icons.Outlined.DeleteSweep,
                                                contentDescription = stringResource(R.string.creature_wb_progress_clear_all),
                                                tint = if (groupCollected > 0) {
                                                    scheme.error
                                                } else {
                                                    scheme.onSurfaceVariant.copy(alpha = 0.35f)
                                                },
                                                modifier = Modifier.size(18.dp),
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
