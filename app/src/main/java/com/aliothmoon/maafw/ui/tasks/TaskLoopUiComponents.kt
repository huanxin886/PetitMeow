package com.aliothmoon.maafw.ui.tasks

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Redo
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DragIndicator
import androidx.compose.material.icons.outlined.KeyboardArrowDown
import androidx.compose.material.icons.outlined.KeyboardArrowUp
import androidx.compose.material.icons.outlined.LinkOff
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Repeat
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.draw.shadow
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.TaskLoopGroup
import com.aliothmoon.maafw.domain.TaskLoopGrouping
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardContainerColorOf
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.cardCollapseTransition
import com.aliothmoon.maafw.ui.components.cardExpandTransition

/**
 * 自动流队列编辑工具条：提供 50 步撤销、重做与新建循环分组入口。
 * 所有实心/描边按钮统一经 [MaaOutlinedButton] 渲染以遵循主题圆角契约。
 */
@Composable
internal fun FlowEditActionBar(
    canUndo: Boolean,
    canRedo: Boolean,
    locked: Boolean,
    onUndo: () -> Unit,
    onRedo: () -> Unit,
    onCreateLoop: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Row(
        modifier = modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        MaaOutlinedButton(
            onClick = onUndo,
            enabled = !locked && canUndo,
            contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm, vertical = 4.dp),
        ) {
            Icon(
                imageVector = Icons.AutoMirrored.Outlined.Undo,
                contentDescription = stringResource(R.string.workflow_loop_undo),
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            Spacer(Modifier.width(4.dp))
            Text(
                text = stringResource(R.string.workflow_loop_undo),
                style = MaterialTheme.typography.labelMedium,
                maxLines = 1,
            )
        }
        MaaOutlinedButton(
            onClick = onRedo,
            enabled = !locked && canRedo,
            contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm, vertical = 4.dp),
        ) {
            Icon(
                imageVector = Icons.AutoMirrored.Outlined.Redo,
                contentDescription = stringResource(R.string.workflow_loop_redo),
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            Spacer(Modifier.width(4.dp))
            Text(
                text = stringResource(R.string.workflow_loop_redo),
                style = MaterialTheme.typography.labelMedium,
                maxLines = 1,
            )
        }
        Spacer(Modifier.weight(1f))
        MaaOutlinedButton(
            onClick = onCreateLoop,
            enabled = !locked,
            contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm, vertical = 4.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.Repeat,
                contentDescription = null,
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            Spacer(Modifier.width(4.dp))
            Text(
                text = stringResource(R.string.workflow_loop_add_group),
                style = MaterialTheme.typography.labelMedium,
                maxLines = 1,
            )
        }
    }
}

/**
 * 连续任务循环分组卡片（对齐上游 PR #1925 `TaskLoop.tsx`）：
 * - 折叠/展开态由调用方纯 UI 状态托管，绝不污染 [com.aliothmoon.maafw.domain.FlowHistory]；
 * - 轮次加减与手输弹窗均受 [TaskLoopGrouping.maxRounds]（200 副本上限）严格约束；
 * - 支持空循环草稿态与已有成员分组态共用一套交互。
 */
@Composable
internal fun TaskLoopGroupCard(
    loop: TaskLoopGroup,
    taskCount: Int,
    collapsed: Boolean,
    locked: Boolean,
    isDragging: Boolean,
    showDragHandle: Boolean,
    canMoveUp: Boolean,
    canMoveDown: Boolean,
    onToggleCollapse: () -> Unit,
    onChangeRounds: (Int) -> Unit,
    onUngroupOrCancel: () -> Unit,
    onAddTaskIntoLoop: () -> Unit,
    onMoveGroupUp: () -> Unit,
    onMoveGroupDown: () -> Unit,
    modifier: Modifier = Modifier,
    dragHandleModifier: Modifier = Modifier,
    content: @Composable () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val isDraft = taskCount == 0
    val maxAllowedRounds = TaskLoopGrouping.maxRounds(maxOf(1, taskCount))
    var showRoundsDialog by remember(loop.id) { mutableStateOf(false) }

    val cardShape = RoundedCornerShape(style.radii.card)
    val accentBorder = BorderStroke(
        width = MaaDesignTokens.Separator.thickness.coerceAtLeast(1.dp),
        color = scheme.primary.copy(alpha = if (isDraft) 0.5f else 0.35f),
    )

    Surface(
        modifier = modifier
            .fillMaxWidth()
            .shadow(
                elevation = if (isDragging) style.dragElevation else 0.dp,
                shape = cardShape,
            ),
        shape = cardShape,
        color = cardContainerColorOf(scheme, style),
        border = accentBorder,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Row(
                    modifier = Modifier
                        .weight(1f)
                        .clip(RoundedCornerShape(style.radii.inner))
                        .clickable(enabled = !isDraft, onClick = onToggleCollapse)
                        .padding(horizontal = 4.dp, vertical = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    if (!isDraft) {
                        Icon(
                            imageVector = if (collapsed) {
                                Icons.Outlined.KeyboardArrowUp
                            } else {
                                Icons.Outlined.KeyboardArrowDown
                            },
                            contentDescription = stringResource(
                                if (collapsed) R.string.workflow_loop_expand else R.string.workflow_loop_collapse,
                            ),
                            tint = scheme.primary,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                    }
                    Icon(
                        imageVector = Icons.Outlined.Repeat,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                    Text(
                        text = if (collapsed && !isDraft) {
                            stringResource(R.string.workflow_loop_collapsed_summary_fmt, taskCount, loop.rounds)
                        } else {
                            stringResource(R.string.workflow_loop_group_title)
                        },
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.primary,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }

                // 轮次步进器（受 2..maxAllowedRounds 严格限制）
                LoopHeaderMiniIcon(
                    icon = Icons.Outlined.Remove,
                    contentDescription = stringResource(R.string.workflow_loop_rounds_decrease),
                    enabled = !locked && loop.rounds > TaskLoopGrouping.MIN_LOOP_ROUNDS,
                    onClick = { onChangeRounds(loop.rounds - 1) },
                )
                Surface(
                    modifier = Modifier
                        .clip(RoundedCornerShape(style.radii.inner))
                        .clickable(enabled = !locked) { showRoundsDialog = true },
                    shape = RoundedCornerShape(style.radii.inner),
                    color = scheme.primaryContainer.copy(alpha = 0.72f),
                ) {
                    Text(
                        text = stringResource(R.string.workflow_loop_rounds_badge_fmt, loop.rounds),
                        style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onPrimaryContainer,
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp),
                        maxLines = 1,
                    )
                }
                LoopHeaderMiniIcon(
                    icon = Icons.Outlined.Add,
                    contentDescription = stringResource(R.string.workflow_loop_rounds_increase),
                    enabled = !locked && loop.rounds < maxAllowedRounds,
                    onClick = { onChangeRounds(loop.rounds + 1) },
                )

                if (!isDraft && canMoveUp) {
                    LoopHeaderMiniIcon(
                        icon = Icons.Outlined.KeyboardArrowUp,
                        contentDescription = stringResource(R.string.workflow_loop_move_group_up),
                        enabled = !locked,
                        onClick = onMoveGroupUp,
                    )
                }
                if (!isDraft && canMoveDown) {
                    LoopHeaderMiniIcon(
                        icon = Icons.Outlined.KeyboardArrowDown,
                        contentDescription = stringResource(R.string.workflow_loop_move_group_down),
                        enabled = !locked,
                        onClick = onMoveGroupDown,
                    )
                }

                LoopHeaderMiniIcon(
                    icon = if (isDraft) Icons.Outlined.Close else Icons.Outlined.LinkOff,
                    contentDescription = stringResource(
                        if (isDraft) R.string.workflow_loop_cancel_draft else R.string.workflow_loop_ungroup,
                    ),
                    enabled = !locked,
                    onClick = onUngroupOrCancel,
                )

                if (showDragHandle && !isDraft) {
                    LoopHeaderMiniIcon(
                        icon = Icons.Outlined.DragIndicator,
                        contentDescription = stringResource(R.string.tasks_drag_reorder),
                        enabled = !locked,
                        modifier = dragHandleModifier,
                        onClick = null,
                    )
                }
            }

            AnimatedVisibility(
                visible = isDraft || !collapsed,
                enter = cardExpandTransition(),
                exit = cardCollapseTransition(),
            ) {
                val railColor = scheme.primary.copy(alpha = 0.38f)
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .drawBehind {
                            val strokePx = 2.dp.toPx()
                            val x = 5.dp.toPx()
                            drawLine(
                                color = railColor,
                                start = Offset(x, 2.dp.toPx()),
                                end = Offset(x, (size.height - 2.dp.toPx()).coerceAtLeast(2.dp.toPx())),
                                strokeWidth = strokePx,
                            )
                        }
                        .padding(start = 12.dp),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    if (isDraft) {
                        Text(
                            text = stringResource(R.string.workflow_loop_empty_hint),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(horizontal = 4.dp, vertical = 2.dp),
                        )
                    } else {
                        content()
                    }
                    if (!locked) {
                        MaaOutlinedButton(
                            onClick = onAddTaskIntoLoop,
                            enabled = !locked && TaskLoopGrouping.validRounds(loop.rounds, taskCount + 1),
                            modifier = Modifier.fillMaxWidth(),
                            contentPadding = PaddingValues(
                                horizontal = MaaDesignTokens.Spacing.sm,
                                vertical = 4.dp,
                            ),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Add,
                                contentDescription = null,
                                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            )
                            Spacer(Modifier.width(4.dp))
                            Text(
                                text = stringResource(
                                    if (isDraft) {
                                        R.string.workflow_loop_pick_first_task
                                    } else {
                                        R.string.workflow_loop_add_task_into
                                    },
                                ),
                                style = MaterialTheme.typography.labelMedium,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }
        }
    }

    if (showRoundsDialog) {
        LoopRoundsEditDialog(
            currentRounds = loop.rounds,
            maxRounds = maxAllowedRounds,
            onConfirm = { newRounds ->
                showRoundsDialog = false
                if (newRounds != loop.rounds) {
                    onChangeRounds(newRounds)
                }
            },
            onDismiss = { showRoundsDialog = false },
        )
    }
}

@Composable
private fun LoopHeaderMiniIcon(
    icon: ImageVector,
    contentDescription: String,
    enabled: Boolean,
    modifier: Modifier = Modifier,
    tint: Color = MaterialTheme.colorScheme.onSurfaceVariant,
    onClick: (() -> Unit)?,
) {
    Box(
        modifier = modifier
            .size(28.dp)
            .clip(CircleShape)
            .then(
                if (onClick != null) {
                    Modifier.clickable(enabled = enabled, onClick = onClick)
                } else {
                    Modifier
                },
            ),
        contentAlignment = Alignment.Center,
    ) {
        Icon(
            imageVector = icon,
            contentDescription = contentDescription,
            tint = tint.copy(alpha = if (enabled) 1f else MaaDesignTokens.Alpha.disabledContent),
            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
        )
    }
}

@Composable
private fun LoopRoundsEditDialog(
    currentRounds: Int,
    maxRounds: Int,
    onConfirm: (Int) -> Unit,
    onDismiss: () -> Unit,
) {
    var inputText by remember(currentRounds) { mutableStateOf(currentRounds.toString()) }
    val parsed = inputText.trim().toIntOrNull()
    val valid = parsed != null && parsed in TaskLoopGrouping.MIN_LOOP_ROUNDS..maxRounds

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = { Text(stringResource(R.string.workflow_loop_rounds_label)) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    Text(
                        text = stringResource(
                            R.string.workflow_loop_rounds_range_hint_fmt,
                            TaskLoopGrouping.MIN_LOOP_ROUNDS,
                            maxRounds,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    OutlinedTextField(
                        value = inputText,
                        onValueChange = { candidate ->
                            if (candidate.length <= 3 && candidate.all(Char::isDigit)) {
                                inputText = candidate
                            }
                        },
                        singleLine = true,
                        isError = inputText.isNotEmpty() && !valid,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        label = { Text(stringResource(R.string.workflow_loop_rounds_label)) },
                        supportingText = if (inputText.isNotEmpty() && !valid) {
                            {
                                Text(
                                    stringResource(
                                        R.string.workflow_loop_rounds_invalid_fmt,
                                        TaskLoopGrouping.MIN_LOOP_ROUNDS,
                                        maxRounds,
                                    ),
                                )
                            }
                        } else {
                            null
                        },
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                MaaButton(
                    onClick = { parsed?.let(onConfirm) },
                    enabled = valid,
                ) {
                    Text(stringResource(R.string.common_save))
                }
            },
            dismissButton = {
                MaaOutlinedButton(onClick = onDismiss) {
                    Text(stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}
