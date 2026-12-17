package com.aliothmoon.maafw.ui.customseq

import com.aliothmoon.maafw.customseq.*

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.gestures.detectDragGesturesAfterLongPress
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.ArrowDownward
import androidx.compose.material.icons.rounded.ArrowUpward
import androidx.compose.material.icons.rounded.ContentCopy
import androidx.compose.material.icons.rounded.Delete
import androidx.compose.material.icons.rounded.DragHandle
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaSwitch
import java.util.Locale
import kotlin.math.roundToInt

const val AUTO_RECOVERY_MOVEMENTS_OPTION = "AutoRecovery_Movements"
const val AUTO_RECOVERY_MOVEMENTS_FIELD_NAME = "steps"

/** 判断是否为自动复位移动步骤选项（兼容 S1 独立自动复位任务及未来回家后步进选项）。 */
fun isRecoveryMovementStepsOption(optionName: String): Boolean =
    optionName == AUTO_RECOVERY_MOVEMENTS_OPTION || optionName.endsWith("_PostHomeMovements")

/**
 * 自动复位移动步骤的纯状态变换器，与 task_recovery.cpp:2784 PostHomeMovementStep JSON 格式 100% 兼容。
 */
object RecoveryMovementMutator {
    /** 默认复位路线：后退 2s -> 右移 0.7s -> 后退 2.5s -> 右移 2s（对齐上游 #744 与本仓自动复位）。 */
    fun defaultRoute(): List<CommonMovementStep> = listOf(
        CommonMovementStep(CommonMoveDirection.BACKWARD, 2000),
        CommonMovementStep(CommonMoveDirection.RIGHT, 700),
        CommonMovementStep(CommonMoveDirection.BACKWARD, 2500),
        CommonMovementStep(CommonMoveDirection.RIGHT, 2000),
    )

    fun addStep(
        steps: List<CommonMovementStep>,
        direction: CommonMoveDirection = CommonMoveDirection.FORWARD,
        durationMs: Int = 1000,
    ): List<CommonMovementStep> {
        if (steps.size >= MovementStepLimits().maxSteps) return steps
        return steps + CommonMovementStep(direction = direction, durationMs = durationMs)
    }

    fun updateStep(
        steps: List<CommonMovementStep>,
        index: Int,
        transform: (CommonMovementStep) -> CommonMovementStep,
    ): List<CommonMovementStep> {
        if (index !in steps.indices) return steps
        val mutable = steps.toMutableList()
        mutable[index] = transform(mutable[index])
        return mutable
    }

    fun duplicateStep(steps: List<CommonMovementStep>, index: Int): List<CommonMovementStep> {
        if (index !in steps.indices || steps.size >= MovementStepLimits().maxSteps) return steps
        val mutable = steps.toMutableList()
        mutable.add(index + 1, mutable[index])
        return mutable
    }

    fun removeStep(steps: List<CommonMovementStep>, index: Int): List<CommonMovementStep> {
        if (index !in steps.indices) return steps
        val mutable = steps.toMutableList()
        mutable.removeAt(index)
        return mutable
    }

    fun reorderStep(
        steps: List<CommonMovementStep>,
        fromIndex: Int,
        toIndex: Int,
    ): List<CommonMovementStep> {
        if (fromIndex !in steps.indices || toIndex !in steps.indices || fromIndex == toIndex) {
            return steps
        }
        val mutable = steps.toMutableList()
        val item = mutable.removeAt(fromIndex)
        mutable.add(toIndex, item)
        return mutable
    }

    fun serialize(steps: List<CommonMovementStep>): String =
        MovementStepsCodec.serializeTupleJson(steps)
}

/**
 * 自动复位可视化移动步骤编辑器（任务 3）：
 * 仅产出 PostHomeMovementStep 兼容的 JSON 配置字符串，不执行任何触控，也不修改 task_recovery.cpp。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun RecoveryMovementStepsEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
    modifier: Modifier = Modifier,
) {
    val field = option.inputs.firstOrNull()
    val fieldName = field?.name ?: AUTO_RECOVERY_MOVEMENTS_FIELD_NAME
    val rawValue = field?.value.orEmpty()
    val parseResult = remember(rawValue) { MovementStepsCodec.parse(rawValue) }

    fun commit(updated: List<CommonMovementStep>) {
        val serialized = RecoveryMovementMutator.serialize(updated)
        val merged = if (option.inputs.isEmpty()) {
            mapOf(fieldName to serialized)
        } else {
            option.inputs.associate { f ->
                f.name to (if (f.name == fieldName) serialized else f.value)
            }
        }
        onSetOption(option.name, OptionValue.Inputs(merged))
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        if (parseResult is MovementStepsParseResult.Failure) {
            Text(
                text = stringResource(R.string.custom_seq_recovery_invalid_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
            MaaOutlinedButton(
                onClick = { commit(emptyList()) },
                enabled = !locked,
            ) {
                Text(stringResource(R.string.custom_seq_recovery_clear_invalid))
            }
            return
        }

        val steps = (parseResult as MovementStepsParseResult.Success).steps
        val totalMs = steps.sumOf { it.durationMs.toLong() }

        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(
                    R.string.custom_seq_recovery_summary_fmt,
                    steps.size,
                    String.format(Locale.ROOT, "%.2f", totalMs / 1000.0),
                ),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.Medium,
            )
            Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                TextButton(
                    onClick = { commit(RecoveryMovementMutator.defaultRoute()) },
                    enabled = !locked,
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.custom_seq_recovery_reset_default),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
                TextButton(
                    onClick = { commit(emptyList()) },
                    enabled = !locked && steps.isNotEmpty(),
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.custom_seq_action_clear),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }

        if (steps.isEmpty()) {
            Text(
                text = stringResource(R.string.custom_seq_recovery_empty_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            steps.forEachIndexed { index, step ->
                RecoveryMovementStepCard(
                    index = index,
                    totalCount = steps.size,
                    step = step,
                    locked = locked,
                    onUpdate = { updated ->
                        commit(RecoveryMovementMutator.updateStep(steps, index) { updated })
                    },
                    onMoveUp = {
                        commit(RecoveryMovementMutator.reorderStep(steps, index, index - 1))
                    },
                    onMoveDown = {
                        commit(RecoveryMovementMutator.reorderStep(steps, index, index + 1))
                    },
                    onDragReorder = { delta ->
                        val target = (index + delta).coerceIn(0, steps.lastIndex)
                        if (target != index) {
                            commit(RecoveryMovementMutator.reorderStep(steps, index, target))
                        }
                    },
                    onDuplicate = {
                        commit(RecoveryMovementMutator.duplicateStep(steps, index))
                    },
                    onDelete = {
                        commit(RecoveryMovementMutator.removeStep(steps, index))
                    },
                )
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            FilledTonalButton(
                onClick = { commit(RecoveryMovementMutator.addStep(steps, CommonMoveDirection.FORWARD, 1000)) },
                enabled = !locked,
            ) {
                Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                Text(stringResource(R.string.custom_seq_add_move))
            }
            FilledTonalButton(
                onClick = { commit(RecoveryMovementMutator.addStep(steps, CommonMoveDirection.WAIT, 500)) },
                enabled = !locked,
            ) {
                Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                Text(stringResource(R.string.custom_seq_add_wait))
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecoveryMovementStepCard(
    index: Int,
    totalCount: Int,
    step: CommonMovementStep,
    locked: Boolean,
    onUpdate: (CommonMovementStep) -> Unit,
    onMoveUp: () -> Unit,
    onMoveDown: () -> Unit,
    onDragReorder: (Int) -> Unit,
    onDuplicate: () -> Unit,
    onDelete: () -> Unit,
) {
    var dragAccumY by remember(index) { mutableFloatStateOf(0f) }
    val directions = listOf(
        CommonMoveDirection.FORWARD to R.string.custom_seq_dir_forward,
        CommonMoveDirection.BACKWARD to R.string.custom_seq_dir_backward,
        CommonMoveDirection.LEFT to R.string.custom_seq_dir_left,
        CommonMoveDirection.RIGHT to R.string.custom_seq_dir_right,
        CommonMoveDirection.WAIT to R.string.custom_seq_dir_wait,
    )

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        tonalElevation = 1.dp,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Icon(
                        imageVector = Icons.Rounded.DragHandle,
                        contentDescription = stringResource(R.string.custom_seq_action_drag),
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier
                            .size(20.dp)
                            .pointerInput(index, locked) {
                                if (locked) return@pointerInput
                                detectDragGesturesAfterLongPress(
                                    onDragStart = { dragAccumY = 0f },
                                    onDragEnd = {
                                        val delta = (dragAccumY / 96f).roundToInt()
                                        if (delta != 0) onDragReorder(delta)
                                        dragAccumY = 0f
                                    },
                                    onDragCancel = { dragAccumY = 0f },
                                    onDrag = { change, dragAmount ->
                                        change.consume()
                                        dragAccumY += dragAmount.y
                                    },
                                )
                            },
                    )
                    Text(
                        text = "#${index + 1} · ${MovementStepsCodec.formatSecondsCompact(step.durationMs)}s",
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Medium,
                    )
                }
                Row(verticalAlignment = Alignment.CenterVertically) {
                    IconButton(onClick = onMoveUp, enabled = !locked && index > 0, modifier = Modifier.size(32.dp)) {
                        Icon(
                            Icons.Rounded.ArrowUpward,
                            contentDescription = stringResource(R.string.custom_seq_action_move_up),
                            modifier = Modifier.size(16.dp),
                        )
                    }
                    IconButton(
                        onClick = onMoveDown,
                        enabled = !locked && index < totalCount - 1,
                        modifier = Modifier.size(32.dp),
                    ) {
                        Icon(
                            Icons.Rounded.ArrowDownward,
                            contentDescription = stringResource(R.string.custom_seq_action_move_down),
                            modifier = Modifier.size(16.dp),
                        )
                    }
                    IconButton(onClick = onDuplicate, enabled = !locked, modifier = Modifier.size(32.dp)) {
                        Icon(
                            Icons.Rounded.ContentCopy,
                            contentDescription = stringResource(R.string.custom_seq_action_duplicate),
                            modifier = Modifier.size(16.dp),
                        )
                    }
                    IconButton(onClick = onDelete, enabled = !locked, modifier = Modifier.size(32.dp)) {
                        Icon(
                            Icons.Rounded.Delete,
                            contentDescription = stringResource(R.string.custom_seq_action_delete),
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
            }

            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                directions.forEach { (dir, labelRes) ->
                    MaaChoiceChip(
                        label = stringResource(labelRes),
                        selected = step.direction == dir,
                        enabled = !locked,
                        onClick = {
                            onUpdate(
                                step.copy(
                                    direction = dir,
                                    sprint = if (dir == CommonMoveDirection.WAIT) false else step.sprint,
                                ),
                            )
                        },
                    )
                }
            }

            var secondsText by remember(index, step.durationMs) {
                mutableStateOf(MovementStepsCodec.formatSecondsCompact(step.durationMs))
            }
            val parsedMs = MovementStepsCodec.parseSecondsStringToMs(secondsText)
            OutlinedTextField(
                value = secondsText,
                onValueChange = { cand ->
                    secondsText = cand
                    val ms = MovementStepsCodec.parseSecondsStringToMs(cand)
                    if (ms != null) {
                        onUpdate(step.copy(durationMs = ms))
                    }
                },
                label = { Text(stringResource(R.string.custom_seq_field_seconds)) },
                isError = parsedMs == null,
                enabled = !locked,
                singleLine = true,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
                modifier = Modifier.fillMaxWidth(),
            )

            if (step.direction != CommonMoveDirection.WAIT) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(R.string.custom_seq_recovery_sprint_toggle),
                        style = MaterialTheme.typography.bodySmall,
                    )
                    MaaSwitch(
                        checked = step.sprint,
                        onCheckedChange = { onUpdate(step.copy(sprint = it)) },
                        enabled = !locked,
                    )
                }
            }
        }
    }
}
