package com.aliothmoon.maafw.ui.handbook

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.FilterList
import androidx.compose.material.icons.outlined.SwapHoriz
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.maaClickable

/** 通用多选与反选筛选器的单选项三态。 */
enum class HandbookOptionTriState {
    NONE,
    INCLUDED,
    EXCLUDED,
}

/** 通用筛选选项条目（供生物 / 家具 / 服饰 / 料理四图鉴共用）。 */
data class HandbookFilterOption<T>(
    val value: T,
    val label: String,
    val count: Int? = null,
    val enabled: Boolean = true,
)

/**
 * 通用多选 + 反选不可变选择集（对齐上游 PR #1897）：
 * - 不变量：[included] 与 [excluded] 永不相交；
 * - 匹配口径：命中 [excluded] 必淘汰（反选始终生效）；若 [included] 非空则需命中其一。
 */
data class HandbookMultiSelection<T>(
    val included: Set<T> = emptySet(),
    val excluded: Set<T> = emptySet(),
) {
    init {
        require((included intersect excluded).isEmpty()) {
            "HandbookMultiSelection included and excluded sets must be disjoint"
        }
    }

    val isEmpty: Boolean get() = included.isEmpty() && excluded.isEmpty()
    val activeCount: Int get() = included.size + excluded.size

    fun stateOf(value: T): HandbookOptionTriState = when (value) {
        in included -> HandbookOptionTriState.INCLUDED
        in excluded -> HandbookOptionTriState.EXCLUDED
        else -> HandbookOptionTriState.NONE
    }

    fun toggleInclude(value: T): HandbookMultiSelection<T> = if (value in included) {
        copy(included = included - value)
    } else {
        copy(
            included = included + value,
            excluded = excluded - value,
        )
    }

    fun toggleExclude(value: T): HandbookMultiSelection<T> = if (value in excluded) {
        copy(excluded = excluded - value)
    } else {
        copy(
            included = included - value,
            excluded = excluded + value,
        )
    }

    /** 三态循环：未选 -> 正选 -> 反选 -> 未选。 */
    fun cycleState(value: T): HandbookMultiSelection<T> = when (stateOf(value)) {
        HandbookOptionTriState.NONE -> toggleInclude(value)
        HandbookOptionTriState.INCLUDED -> toggleExclude(value)
        HandbookOptionTriState.EXCLUDED -> remove(value)
    }

    fun remove(value: T): HandbookMultiSelection<T> = copy(
        included = included - value,
        excluded = excluded - value,
    )

    /** 单选快捷切换（再次点击同一项时回退全部）。 */
    fun selectOnly(value: T): HandbookMultiSelection<T> =
        if (included.size == 1 && value in included && excluded.isEmpty()) {
            empty()
        } else {
            HandbookMultiSelection(included = linkedSetOf(value), excluded = emptySet())
        }

    /**
     * 对已选条件执行反选：
     * - 若当前存在正选或反选，将正选与反选互换；
     * - 若当前为空但传入候选全集，不改变为空（避免空选一键全排导致空列表）。
     */
    fun invertSelection(): HandbookMultiSelection<T> =
        if (isEmpty) this else HandbookMultiSelection(included = excluded, excluded = included)

    /** 单值匹配：反选优先，正选非空时需命中其一。 */
    fun matches(candidate: T): Boolean {
        if (candidate in excluded) return false
        if (included.isNotEmpty() && candidate !in included) return false
        return true
    }

    /** 多值属性匹配（如多标签/多颜色）：只要命中任一反选即淘汰；正选非空时命中任一正选即通过。 */
    fun matchesAny(candidates: Collection<T>): Boolean {
        if (candidates.any { it in excluded }) return false
        if (included.isNotEmpty() && candidates.none { it in included }) return false
        return true
    }

    companion object {
        fun <T> empty(): HandbookMultiSelection<T> = HandbookMultiSelection()
    }
}

/** 面板下方已生效条件条的单颗芯片描述。 */
data class HandbookActiveFilterChip(
    val groupKey: String,
    val itemKey: String,
    val label: String,
    val excluded: Boolean = false,
)

/**
 * 筛选条件清空与原位撤销状态机（对齐上游 PR #1897）：
 * - 清空时保存快照供原位「撤销清空」完整恢复；
 * - 清空后一旦用户施加了新的筛选操作，自动清除旧撤销快照防止覆盖新操作。
 */
data class ClearableFilterSnapshot<S>(
    val current: S,
    val undoSnapshot: S? = null,
) {
    val canUndoClear: Boolean get() = undoSnapshot != null

    fun clearAll(emptyState: S): ClearableFilterSnapshot<S> {
        if (current == emptyState) return this
        return ClearableFilterSnapshot(
            current = emptyState,
            undoSnapshot = current,
        )
    }

    fun undoClear(): ClearableFilterSnapshot<S> {
        val snapshot = undoSnapshot ?: return this
        return ClearableFilterSnapshot(
            current = snapshot,
            undoSnapshot = null,
        )
    }

    fun mutate(next: S): ClearableFilterSnapshot<S> =
        if (next == current) {
            this
        } else {
            ClearableFilterSnapshot(
                current = next,
                undoSnapshot = null,
            )
        }
}

/**
 * 通用四图鉴下拉筛选触发器（对齐上游 PR #1897）：
 * - 下拉菜单第一项为「全部」，**第二项固定为「多选与反选」**（点击打开完整多选/反选底栏弹窗）；
 * - 下方列出各候选项供一键单选；当前有多选/反选时触发器自动展示计数并标示排除态。
 */
@Composable
fun <T> HandbookMultiFilterSelector(
    title: String,
    options: List<HandbookFilterOption<T>>,
    selection: HandbookMultiSelection<T>,
    onSelectionChange: (HandbookMultiSelection<T>) -> Unit,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
) {
    var menuExpanded by remember { mutableStateOf(false) }
    var multiSheetOpen by remember { mutableStateOf(false) }

    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val hasActive = !selection.isEmpty
    val hasExcluded = selection.excluded.isNotEmpty()
    val optionLabelMap = remember(options) { options.associate { it.value to it.label } }

    val triggerText = when {
        selection.isEmpty -> title
        selection.included.size == 1 && selection.excluded.isEmpty() -> {
            val only = selection.included.first()
            "$title: ${optionLabelMap[only] ?: only.toString()}"
        }
        else -> stringResource(
            R.string.creature_wb_multi_trigger_count_fmt,
            title,
            selection.activeCount,
        )
    }

    val containerColor = when {
        hasExcluded -> scheme.errorContainer.copy(alpha = 0.72f)
        hasActive -> scheme.primaryContainer
        else -> scheme.surfaceContainerLow
    }
    val contentColor = when {
        hasExcluded -> scheme.onErrorContainer
        hasActive -> scheme.onPrimaryContainer
        else -> scheme.onSurface
    }
    val borderColor = when {
        hasExcluded -> scheme.error.copy(alpha = 0.55f)
        hasActive -> scheme.primary.copy(alpha = 0.6f)
        else -> scheme.outline.copy(alpha = 0.6f)
    }
    val shape = RoundedCornerShape(style.radii.button)

    Box(modifier = modifier) {
        Surface(
            modifier = Modifier
                .alpha(if (enabled) 1f else 0.5f)
                .maaClickable(enabled = enabled, shape = shape) { menuExpanded = true },
            shape = shape,
            color = containerColor,
            border = BorderStroke(MaaDesignTokens.Separator.thickness, borderColor),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 10.dp, vertical = 7.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Text(
                    text = triggerText,
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = if (hasActive) FontWeight.SemiBold else FontWeight.Medium,
                    color = contentColor,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Icon(
                    imageVector = Icons.Outlined.ExpandMore,
                    contentDescription = null,
                    tint = contentColor,
                    modifier = Modifier.size(16.dp),
                )
            }
        }

        DropdownMenu(
            expanded = menuExpanded,
            onDismissRequest = { menuExpanded = false },
        ) {
            // 第一项：全部（重置当前维度）
            DropdownMenuItem(
                text = {
                    Text(
                        text = stringResource(R.string.creature_wb_multi_option_all_fmt, title),
                        fontWeight = if (selection.isEmpty) FontWeight.SemiBold else FontWeight.Normal,
                    )
                },
                trailingIcon = if (selection.isEmpty) {
                    {
                        Icon(
                            imageVector = Icons.Outlined.Check,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                } else {
                    null
                },
                onClick = {
                    menuExpanded = false
                    onSelectionChange(HandbookMultiSelection.empty())
                },
            )
            // 第二项固定为「多选与反选」（对齐上游 PR #1897）
            DropdownMenuItem(
                text = {
                    Text(
                        text = stringResource(R.string.creature_wb_multi_select_and_exclude),
                        color = scheme.primary,
                        fontWeight = FontWeight.SemiBold,
                    )
                },
                leadingIcon = {
                    Icon(
                        imageVector = Icons.Outlined.FilterList,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(18.dp),
                    )
                },
                onClick = {
                    menuExpanded = false
                    multiSheetOpen = true
                },
            )
            HorizontalDivider()
            options.forEach { opt ->
                val state = selection.stateOf(opt.value)
                val labelText = if (opt.count != null) "${opt.label} (${opt.count})" else opt.label
                DropdownMenuItem(
                    enabled = opt.enabled,
                    text = {
                        Text(
                            text = labelText,
                            textDecoration = if (state == HandbookOptionTriState.EXCLUDED) {
                                TextDecoration.LineThrough
                            } else {
                                TextDecoration.None
                            },
                            color = when (state) {
                                HandbookOptionTriState.EXCLUDED -> scheme.error
                                HandbookOptionTriState.INCLUDED -> scheme.primary
                                HandbookOptionTriState.NONE -> scheme.onSurface
                            },
                        )
                    },
                    trailingIcon = when (state) {
                        HandbookOptionTriState.INCLUDED -> {
                            {
                                Icon(
                                    imageVector = Icons.Outlined.Check,
                                    contentDescription = null,
                                    tint = scheme.primary,
                                    modifier = Modifier.size(16.dp),
                                )
                            }
                        }
                        HandbookOptionTriState.EXCLUDED -> {
                            {
                                Icon(
                                    imageVector = Icons.Outlined.Block,
                                    contentDescription = null,
                                    tint = scheme.error,
                                    modifier = Modifier.size(16.dp),
                                )
                            }
                        }
                        HandbookOptionTriState.NONE -> null
                    },
                    onClick = {
                        menuExpanded = false
                        onSelectionChange(selection.selectOnly(opt.value))
                    },
                )
            }
        }
    }

    if (multiSheetOpen) {
        HandbookMultiSelectionSheet(
            title = title,
            options = options,
            selection = selection,
            onSelectionChange = onSelectionChange,
            onDismiss = { multiSheetOpen = false },
        )
    }
}

/** 通用多选与反选底部弹窗：支持逐项正选、逐项反选、一键反转已选与一键清空。 */
@Composable
fun <T> HandbookMultiSelectionSheet(
    title: String,
    options: List<HandbookFilterOption<T>>,
    selection: HandbookMultiSelection<T>,
    onSelectionChange: (HandbookMultiSelection<T>) -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.creature_wb_multi_sheet_title_fmt, title),
                onClose = onDismiss,
            )
            Text(
                text = stringResource(R.string.creature_wb_multi_sheet_hint),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaOutlinedButton(
                    onClick = { onSelectionChange(selection.invertSelection()) },
                    enabled = !selection.isEmpty,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.SwapHoriz,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.size(4.dp))
                    Text(
                        text = stringResource(R.string.creature_wb_multi_invert),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
                TextButton(
                    onClick = { onSelectionChange(HandbookMultiSelection.empty()) },
                    enabled = !selection.isEmpty,
                ) {
                    Text(text = stringResource(R.string.creature_wb_multi_clear_group))
                }
                Spacer(Modifier.weight(1f))
                MaaButton(
                    onClick = onDismiss,
                    contentPadding = PaddingValues(horizontal = 16.dp, vertical = 6.dp),
                ) {
                    Text(text = stringResource(R.string.creature_wb_done))
                }
            }

            HorizontalDivider()

            LazyColumn(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(6.dp),
                contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.md),
            ) {
                items(
                    items = options,
                    key = { it.value.toString() },
                ) { option ->
                    val state = selection.stateOf(option.value)
                    val rowBg = when (state) {
                        HandbookOptionTriState.INCLUDED -> scheme.primaryContainer.copy(alpha = 0.55f)
                        HandbookOptionTriState.EXCLUDED -> scheme.errorContainer.copy(alpha = 0.55f)
                        HandbookOptionTriState.NONE -> scheme.surfaceContainerLowest
                    }
                    val rowBorder = when (state) {
                        HandbookOptionTriState.INCLUDED -> scheme.primary.copy(alpha = 0.55f)
                        HandbookOptionTriState.EXCLUDED -> scheme.error.copy(alpha = 0.55f)
                        HandbookOptionTriState.NONE -> scheme.outlineVariant
                    }
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth()
                            .alpha(if (option.enabled) 1f else 0.45f)
                            .clickable(enabled = option.enabled) {
                                onSelectionChange(selection.toggleInclude(option.value))
                            },
                        shape = RoundedCornerShape(10.dp),
                        color = rowBg,
                        border = BorderStroke(MaaDesignTokens.Separator.thickness, rowBorder),
                    ) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 8.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = option.label,
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = if (state != HandbookOptionTriState.NONE) {
                                        FontWeight.SemiBold
                                    } else {
                                        FontWeight.Normal
                                    },
                                    textDecoration = if (state == HandbookOptionTriState.EXCLUDED) {
                                        TextDecoration.LineThrough
                                    } else {
                                        TextDecoration.None
                                    },
                                    color = if (state == HandbookOptionTriState.EXCLUDED) {
                                        scheme.error
                                    } else {
                                        scheme.onSurface
                                    },
                                )
                                if (option.count != null) {
                                    Text(
                                        text = stringResource(
                                            R.string.creature_wb_option_count_fmt,
                                            option.count,
                                        ),
                                        style = MaterialTheme.typography.labelSmall,
                                        color = scheme.onSurfaceVariant,
                                    )
                                }
                            }
                            Surface(
                                modifier = Modifier.maaClickable(
                                    enabled = option.enabled,
                                    shape = RoundedCornerShape(8.dp),
                                ) {
                                    onSelectionChange(selection.toggleInclude(option.value))
                                },
                                shape = RoundedCornerShape(8.dp),
                                color = if (state == HandbookOptionTriState.INCLUDED) {
                                    scheme.primary
                                } else {
                                    scheme.surfaceVariant.copy(alpha = 0.6f)
                                },
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.Check,
                                        contentDescription = null,
                                        tint = if (state == HandbookOptionTriState.INCLUDED) {
                                            scheme.onPrimary
                                        } else {
                                            scheme.onSurfaceVariant
                                        },
                                        modifier = Modifier.size(14.dp),
                                    )
                                    Text(
                                        text = stringResource(R.string.creature_wb_multi_include_btn),
                                        style = MaterialTheme.typography.labelSmall,
                                        color = if (state == HandbookOptionTriState.INCLUDED) {
                                            scheme.onPrimary
                                        } else {
                                            scheme.onSurfaceVariant
                                        },
                                    )
                                }
                            }
                            Surface(
                                modifier = Modifier.maaClickable(
                                    enabled = option.enabled,
                                    shape = RoundedCornerShape(8.dp),
                                ) {
                                    onSelectionChange(selection.toggleExclude(option.value))
                                },
                                shape = RoundedCornerShape(8.dp),
                                color = if (state == HandbookOptionTriState.EXCLUDED) {
                                    scheme.error
                                } else {
                                    scheme.surfaceVariant.copy(alpha = 0.6f)
                                },
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.Block,
                                        contentDescription = null,
                                        tint = if (state == HandbookOptionTriState.EXCLUDED) {
                                            scheme.onError
                                        } else {
                                            scheme.onSurfaceVariant
                                        },
                                        modifier = Modifier.size(14.dp),
                                    )
                                    Text(
                                        text = stringResource(R.string.creature_wb_multi_exclude_btn),
                                        style = MaterialTheme.typography.labelSmall,
                                        color = if (state == HandbookOptionTriState.EXCLUDED) {
                                            scheme.onError
                                        } else {
                                            scheme.onSurfaceVariant
                                        },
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

/**
 * 已选生效条件条（对齐上游 PR #1897）：
 * - 所有生效筛选条件统一在面板下方可视化呈现，每项带 `×` 可逐项移除；
 * - 尾部「清空」操作点击后，原位切换为「撤销清空」按钮，再点一次恢复全部条件。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun HandbookActiveFilterChipsBar(
    chips: List<HandbookActiveFilterChip>,
    canUndoClear: Boolean,
    onRemoveChip: (HandbookActiveFilterChip) -> Unit,
    onClearAll: () -> Unit,
    onUndoClear: () -> Unit,
    modifier: Modifier = Modifier,
) {
    if (chips.isEmpty() && !canUndoClear) return

    val scheme = MaterialTheme.colorScheme
    FlowRow(
        modifier = modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        chips.forEach { chip ->
            val bg = if (chip.excluded) scheme.errorContainer else scheme.primaryContainer
            val fg = if (chip.excluded) scheme.onErrorContainer else scheme.onPrimaryContainer
            val borderColor = if (chip.excluded) {
                scheme.error.copy(alpha = 0.45f)
            } else {
                scheme.primary.copy(alpha = 0.35f)
            }
            val shape = RoundedCornerShape(999.dp)
            Surface(
                modifier = Modifier.maaClickable(shape = shape) { onRemoveChip(chip) },
                shape = shape,
                color = bg,
                border = BorderStroke(MaaDesignTokens.Separator.thickness, borderColor),
            ) {
                Row(
                    modifier = Modifier.padding(start = 10.dp, end = 6.dp, top = 4.dp, bottom = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    if (chip.excluded) {
                        Icon(
                            imageVector = Icons.Outlined.Block,
                            contentDescription = null,
                            tint = fg,
                            modifier = Modifier.size(12.dp),
                        )
                    }
                    Text(
                        text = chip.label,
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.Medium,
                        textDecoration = if (chip.excluded) TextDecoration.LineThrough else TextDecoration.None,
                        color = fg,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Icon(
                        imageVector = Icons.Outlined.Close,
                        contentDescription = stringResource(R.string.creature_wb_remove_chip_cd, chip.label),
                        tint = fg,
                        modifier = Modifier.size(13.dp),
                    )
                }
            }
        }

        if (chips.isNotEmpty()) {
            val clearShape = RoundedCornerShape(999.dp)
            Surface(
                modifier = Modifier.maaClickable(shape = clearShape, onClick = onClearAll),
                shape = clearShape,
                color = scheme.surfaceVariant.copy(alpha = 0.7f),
                border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline),
            ) {
                Text(
                    text = stringResource(R.string.creature_wb_filter_clear_all),
                    style = MaterialTheme.typography.labelSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.error,
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 4.dp),
                )
            }
        } else if (canUndoClear) {
            val undoShape = RoundedCornerShape(999.dp)
            Surface(
                modifier = Modifier.maaClickable(shape = undoShape, onClick = onUndoClear),
                shape = undoShape,
                color = scheme.secondaryContainer,
                border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.primary.copy(alpha = 0.5f)),
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Icon(
                        imageVector = Icons.AutoMirrored.Outlined.Undo,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(13.dp),
                    )
                    Text(
                        text = stringResource(R.string.creature_wb_filter_undo_clear),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.primary,
                    )
                }
            }
        }
    }
}
