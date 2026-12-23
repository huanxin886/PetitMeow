package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.TaskMaturity
import com.aliothmoon.maafw.domain.TaskMaturityCounts
import com.aliothmoon.maafw.domain.TaskMaturityFilter
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaChoiceChip

/**
 * 任务成熟度行内徽章：
 * - [TaskMaturity.STABLE] 不渲染额外标签，保持主流稳定任务清爽；
 * - [TaskMaturity.NEW] 展示「新功能」徽章（Material3 secondary 色系）；
 * - [TaskMaturity.EXPERIMENTAL] 展示「实验」警示徽章（Material3 tertiary 警示色系，与实验性设置分区统一）。
 */
@Composable
internal fun TaskMaturityBadge(
    maturity: TaskMaturity,
    modifier: Modifier = Modifier,
) {
    when (maturity) {
        TaskMaturity.STABLE -> Unit
        TaskMaturity.NEW -> TaskInlineBadge(
            label = stringResource(R.string.task_maturity_badge_new),
            contentColor = MaterialTheme.colorScheme.secondary,
            containerColor = MaterialTheme.colorScheme.secondaryContainer,
            modifier = modifier,
        )
        TaskMaturity.EXPERIMENTAL -> TaskInlineBadge(
            label = stringResource(R.string.task_maturity_badge_experimental),
            contentColor = MaterialTheme.colorScheme.tertiary,
            containerColor = MaterialTheme.colorScheme.tertiaryContainer,
            modifier = modifier,
        )
    }
}

/**
 * 向子层 [TaskMaturityFilterBar] 透传全局实验功能开关状态，
 * 避免无意义地穿透所有中间列表/弹窗签名。
 */
internal val LocalExperimentalTasksEnabled = staticCompositionLocalOf { false }

/**
 * 计算成熟度筛选栏可见档位：
 * 当既无实验任务（`counts.experimental == 0`）且实验功能未开启、当前又未选中实验筛选时，
 * 隐藏「实验 (0)」胶囊，只展示有意义的「全部 / 稳定 / 新功能」。
 */
internal fun visibleTaskMaturityFilters(
    counts: TaskMaturityCounts,
    experimentalTasksEnabled: Boolean,
    selected: TaskMaturityFilter = TaskMaturityFilter.ALL,
): List<TaskMaturityFilter> {
    val showExperimental = counts.experimental > 0 ||
        experimentalTasksEnabled ||
        selected == TaskMaturityFilter.EXPERIMENTAL
    return if (showExperimental) {
        TaskMaturityFilter.entries
    } else {
        TaskMaturityFilter.entries.filterNot { it == TaskMaturityFilter.EXPERIMENTAL }
    }
}

/** 紧凑横向成熟度筛选条（全部 / 稳定 / 新功能 / 按需显示实验），可与搜索词与分组视图自然组合。 */
@Composable
internal fun TaskMaturityFilterBar(
    selected: TaskMaturityFilter,
    counts: TaskMaturityCounts,
    onSelect: (TaskMaturityFilter) -> Unit,
    modifier: Modifier = Modifier,
    experimentalTasksEnabled: Boolean = LocalExperimentalTasksEnabled.current,
) {
    val visibleFilters = remember(counts.experimental, experimentalTasksEnabled, selected) {
        visibleTaskMaturityFilters(
            counts = counts,
            experimentalTasksEnabled = experimentalTasksEnabled,
            selected = selected,
        )
    }
    LazyRow(
        modifier = modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        items(visibleFilters, key = { it.name }) { filter ->
            val baseLabel = stringResource(filter.labelRes())
            val count = counts.countFor(filter)
            val chipLabel = if (counts.total > 0) {
                stringResource(R.string.task_maturity_filter_count_fmt, baseLabel, count)
            } else {
                baseLabel
            }
            MaaChoiceChip(
                label = chipLabel,
                selected = selected == filter,
                onClick = { onSelect(filter) },
            )
        }
    }
}

private fun TaskMaturityFilter.labelRes(): Int = when (this) {
    TaskMaturityFilter.ALL -> R.string.task_maturity_filter_all
    TaskMaturityFilter.STABLE -> R.string.task_maturity_filter_stable
    TaskMaturityFilter.NEW -> R.string.task_maturity_filter_new
    TaskMaturityFilter.EXPERIMENTAL -> R.string.task_maturity_filter_experimental
}

/**
 * 首次启用实验性任务的风险确认弹窗（仅在全局实验性开关关闭且本会话尚未确认该任务时触发）。
 */
@Composable
internal fun ExperimentalTaskConfirmDialog(
    taskLabel: String,
    onAllowOnce: () -> Unit,
    onEnableGlobalAndAllow: (() -> Unit)?,
    onDismiss: () -> Unit,
) {
    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(text = stringResource(R.string.task_experimental_confirm_title))
                    TaskMaturityBadge(maturity = TaskMaturity.EXPERIMENTAL)
                }
            },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md)) {
                    Text(
                        text = stringResource(R.string.task_experimental_confirm_body, taskLabel),
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    if (onEnableGlobalAndAllow != null) {
                        FilledTonalButton(
                            onClick = onEnableGlobalAndAllow,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(text = stringResource(R.string.task_experimental_confirm_enable_global))
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = onAllowOnce) {
                    Text(text = stringResource(R.string.task_experimental_confirm_allow_once))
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

/** 筛选或搜索结果为空时的居中提示块（可选一键恢复显示全部）。 */
@Composable
internal fun TaskFilterEmptyBox(
    query: String,
    maturityFilter: TaskMaturityFilter,
    onResetFilter: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Box(modifier = modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
        Column(
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Text(
                text = if (query.isNotBlank()) {
                    stringResource(R.string.tasks_search_empty, query.trim())
                } else {
                    stringResource(R.string.task_maturity_filter_empty_title)
                },
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            if (maturityFilter != TaskMaturityFilter.ALL) {
                TextButton(onClick = onResetFilter) {
                    Text(stringResource(R.string.task_maturity_filter_reset))
                }
            }
        }
    }
}

/** 悬浮窗等无独立 Dialog 窗口的入口共用的待确认实验任务动作载体。 */
internal data class PendingExperimentalAction(
    val taskName: String,
    val taskLabel: String,
    val onAllow: () -> Unit,
)

private val OverlayGuardScrimColor = Color.Black.copy(alpha = 0.48f)

/**
 * 系统悬浮窗（FloatingX）专用的内嵌实验性任务确认遮罩卡。
 *
 * FloatingX 无 Activity Window Token，绝不能弹 `AlertDialog`，故改用面板内嵌遮罩与圆角卡片，
 * 与主界面 [ExperimentalTaskConfirmDialog] 共享同一套文案、三操作语义与 Material3 亮暗色系。
 */
@Composable
internal fun ExperimentalTaskConfirmOverlayCard(
    taskLabel: String,
    onAllowOnce: () -> Unit,
    onEnableGlobalAndAllow: () -> Unit,
    onDismiss: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val cardShape = RoundedCornerShape(16.dp)
    Box(
        modifier = modifier
            .fillMaxSize()
            .background(OverlayGuardScrimColor)
            .clickable(
                interactionSource = remember { MutableInteractionSource() },
                indication = null,
                onClick = onDismiss,
            )
            .padding(MaaDesignTokens.Spacing.sm),
        contentAlignment = Alignment.Center,
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth()
                .widthIn(max = 360.dp)
                .clip(cardShape)
                .clickable(
                    interactionSource = remember { MutableInteractionSource() },
                    indication = null,
                    onClick = {},
                ),
            shape = cardShape,
            color = MaterialTheme.colorScheme.surfaceContainerHigh,
            border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outlineVariant),
            shadowElevation = 8.dp,
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState())
                    .padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.task_experimental_confirm_title),
                        style = MaterialTheme.typography.titleSmall,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    TaskMaturityBadge(maturity = TaskMaturity.EXPERIMENTAL)
                }
                Text(
                    text = stringResource(R.string.task_experimental_confirm_body, taskLabel),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FilledTonalButton(
                    onClick = onEnableGlobalAndAllow,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = stringResource(R.string.task_experimental_confirm_enable_global),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    TextButton(onClick = onDismiss) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                    TextButton(onClick = onAllowOnce) {
                        Text(text = stringResource(R.string.task_experimental_confirm_allow_once))
                    }
                }
            }
        }
    }
}

/** 悬浮窗实验性护栏挂载壳：非空时铺设内嵌遮罩卡，并统一串起会话确认、全局开启与继续执行。 */
@Composable
internal fun ExperimentalTaskGuardOverlay(
    pending: PendingExperimentalAction?,
    onAcknowledge: (String) -> Unit,
    onEnableGlobal: () -> Unit,
    onDismiss: () -> Unit,
) {
    if (pending == null) return
    ExperimentalTaskConfirmOverlayCard(
        taskLabel = pending.taskLabel,
        onAllowOnce = {
            onAcknowledge(pending.taskName)
            pending.onAllow()
            onDismiss()
        },
        onEnableGlobalAndAllow = {
            onEnableGlobal()
            onAcknowledge(pending.taskName)
            pending.onAllow()
            onDismiss()
        },
        onDismiss = onDismiss,
    )
}
