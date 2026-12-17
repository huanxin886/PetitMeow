package com.aliothmoon.maafw.ui.customseq

import com.aliothmoon.maafw.customseq.*

import android.graphics.Bitmap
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
import androidx.compose.material.icons.rounded.MyLocation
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

/**
 * 自定义动作序列可视化编辑器（渲染于 OptionEditor 的 CustomSeq_StepsJson 分派分支）。
 * 支持移动/等待/截图选点点击/OCR 找字点击的增删改、复制、拖拽/按钮排序、合法性校验，
 * 以及通过 CustomSequenceDryRunBridge 触发单步试运行（严格拦截主屏 Display #0）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CustomSequenceOptionEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
    modifier: Modifier = Modifier,
    screenshotProvider: (() -> Bitmap?)? = null,
    activeDisplayId: Int? = null,
    onDispatchSingleStepTest: ((SingleStepTestBuildResult.Ready) -> Unit)? = null,
    onTestStep: ((CustomSequenceStep) -> Unit)? = null,
) {
    val field = option.inputs.firstOrNull()
    val fieldName = field?.name ?: CUSTOM_SEQ_STEPS_FIELD_NAME
    val rawValue = field?.value.orEmpty()
    val initialDoc = remember(rawValue) {
        CustomSequenceCodec.decode(rawValue).getOrElse { CustomSequenceDocument() }
    }
    var doc by remember(rawValue) { mutableStateOf(initialDoc) }
    var pureMovementOnly by remember { mutableStateOf(false) }
    var pickingTapStepIndex by remember { mutableStateOf<Int?>(null) }
    var pickerBitmap by remember { mutableStateOf<Bitmap?>(null) }
    var lastTestFeedback by remember { mutableStateOf<SingleStepTestBuildResult?>(null) }

    val validation = remember(doc) { CustomSequenceValidator.validate(doc) }
    val issueByIndex = remember(validation) {
        validation.issues.filter { it.stepIndex != null }.associateBy { it.stepIndex!! }
    }

    fun commit(updated: CustomSequenceDocument) {
        doc = updated
        if (CustomSequenceValidator.validate(updated).isValid) {
            val encoded = CustomSequenceCodec.encode(updated)
            val merged = if (option.inputs.isEmpty()) {
                mapOf(fieldName to encoded)
            } else {
                option.inputs.associate { f ->
                    f.name to (if (f.name == fieldName) encoded else f.value)
                }
            }
            onSetOption(option.name, OptionValue.Inputs(merged))
        }
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // 顶部摘要栏与快捷操作
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(
                    R.string.custom_seq_summary_fmt,
                    doc.steps.size,
                    String.format(Locale.ROOT, "%.2f", doc.maxEstimatedDurationMs / 1000.0),
                ),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.Medium,
            )
            Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                TextButton(
                    onClick = { commit(CustomSequenceEditorMutator.defaultPureMovementDocument()) },
                    enabled = !locked,
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.custom_seq_action_load_default_move),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
                TextButton(
                    onClick = { commit(CustomSequenceEditorMutator.clearSteps(doc)) },
                    enabled = !locked && doc.steps.isNotEmpty(),
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.custom_seq_action_clear),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }

        // 纯移动模式切换（覆盖上游 #744 自定义移动场景）
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(R.string.custom_seq_pure_move_mode),
                style = MaterialTheme.typography.bodyMedium,
            )
            MaaSwitch(
                checked = pureMovementOnly,
                onCheckedChange = { pureMovementOnly = it },
                enabled = !locked,
            )
        }

        // 添加步骤按钮行
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            FilledTonalButton(
                onClick = {
                    commit(
                        CustomSequenceEditorMutator.addStep(
                            doc,
                            CustomSequenceStep.Move(
                                id = CustomSequenceEditorMutator.nextStepId(doc.steps),
                                direction = CommonMoveDirection.FORWARD,
                                durationMs = CustomSequenceLimits.DEFAULT_MOVE_DURATION_MS,
                            ),
                        ),
                    )
                },
                enabled = !locked && doc.steps.size < CustomSequenceLimits.MAX_STEPS,
            ) {
                Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                Text(stringResource(R.string.custom_seq_add_move))
            }
            FilledTonalButton(
                onClick = {
                    commit(
                        CustomSequenceEditorMutator.addStep(
                            doc,
                            CustomSequenceStep.Wait(
                                id = CustomSequenceEditorMutator.nextStepId(doc.steps),
                                durationMs = CustomSequenceLimits.DEFAULT_WAIT_DURATION_MS,
                            ),
                        ),
                    )
                },
                enabled = !locked && doc.steps.size < CustomSequenceLimits.MAX_STEPS,
            ) {
                Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                Text(stringResource(R.string.custom_seq_add_wait))
            }
            if (!pureMovementOnly) {
                FilledTonalButton(
                    onClick = {
                        commit(
                            CustomSequenceEditorMutator.addStep(
                                doc,
                                CustomSequenceStep.Tap(
                                    id = CustomSequenceEditorMutator.nextStepId(doc.steps),
                                    u = 0.5,
                                    v = 0.5,
                                ),
                            ),
                        )
                    },
                    enabled = !locked && doc.steps.size < CustomSequenceLimits.MAX_STEPS,
                ) {
                    Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                    Text(stringResource(R.string.custom_seq_add_tap))
                }
                FilledTonalButton(
                    onClick = {
                        commit(
                            CustomSequenceEditorMutator.addStep(
                                doc,
                                CustomSequenceStep.OcrTap(
                                    id = CustomSequenceEditorMutator.nextStepId(doc.steps),
                                    text = "",
                                ),
                            ),
                        )
                    },
                    enabled = !locked && doc.steps.size < CustomSequenceLimits.MAX_STEPS,
                ) {
                    Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                    Text(stringResource(R.string.custom_seq_add_ocr_tap))
                }
            }
        }

        if (!validation.isValid) {
            Text(
                text = stringResource(R.string.custom_seq_validation_error_fmt, validation.issues.size),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        }

        when (val fb = lastTestFeedback) {
            is SingleStepTestBuildResult.Ready -> {
                val msg = if (fb.mode == SingleStepTestMode.LIVE_VIRTUAL_DISPLAY && fb.displayId != null) {
                    stringResource(R.string.custom_seq_test_step_live_fmt, fb.stepIndex + 1, fb.displayId)
                } else {
                    stringResource(R.string.custom_seq_test_step_preview_fmt, fb.stepIndex + 1)
                }
                Text(
                    text = msg,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.primary,
                )
            }
            is SingleStepTestBuildResult.RejectedDisplayZero -> {
                Text(
                    text = stringResource(R.string.custom_seq_test_step_blocked_display_zero),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                )
            }
            is SingleStepTestBuildResult.Invalid -> {
                Text(
                    text = fb.reason,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                )
            }
            null -> Unit
        }

        if (doc.steps.isEmpty()) {
            Text(
                text = stringResource(R.string.custom_seq_empty_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            doc.steps.forEachIndexed { index, step ->
                CustomSequenceStepCard(
                    index = index,
                    totalCount = doc.steps.size,
                    step = step,
                    locked = locked,
                    hasError = issueByIndex.containsKey(index),
                    onUpdate = { updated ->
                        commit(CustomSequenceEditorMutator.updateStep(doc, index) { updated })
                    },
                    onMoveUp = {
                        commit(CustomSequenceEditorMutator.reorderStep(doc, index, index - 1))
                    },
                    onMoveDown = {
                        commit(CustomSequenceEditorMutator.reorderStep(doc, index, index + 1))
                    },
                    onDragReorder = { deltaSteps ->
                        val target = (index + deltaSteps).coerceIn(0, doc.steps.lastIndex)
                        if (target != index) {
                            commit(CustomSequenceEditorMutator.reorderStep(doc, index, target))
                        }
                    },
                    onDuplicate = {
                        commit(CustomSequenceEditorMutator.duplicateStep(doc, index))
                    },
                    onDelete = {
                        commit(CustomSequenceEditorMutator.removeStep(doc, index))
                    },
                    onPickScreenshotPoint = {
                        pickerBitmap = screenshotProvider?.invoke()
                        pickingTapStepIndex = index
                    },
                    onTestStep = { targetStep ->
                        val built = CustomSequenceDryRunBridge.buildSingleStepRequest(
                            document = doc,
                            stepIndex = index,
                            displayId = activeDisplayId,
                            forceDryRun = onDispatchSingleStepTest == null && onTestStep == null,
                        )
                        lastTestFeedback = built
                        if (built is SingleStepTestBuildResult.Ready) {
                            onDispatchSingleStepTest?.invoke(built)
                            onTestStep?.invoke(targetStep)
                        }
                    },
                )
            }
        }
    }

    val tapIdx = pickingTapStepIndex
    if (tapIdx != null && tapIdx in doc.steps.indices) {
        val currentTap = doc.steps[tapIdx] as? CustomSequenceStep.Tap
        if (currentTap != null) {
            ScreenshotPointPickerDialog(
                bitmap = pickerBitmap,
                initialU = currentTap.u,
                initialV = currentTap.v,
                onRefresh = { pickerBitmap = screenshotProvider?.invoke() },
                onDismiss = { pickingTapStepIndex = null },
                onConfirm = { u, v ->
                    commit(
                        CustomSequenceEditorMutator.updateStep(doc, tapIdx) { s ->
                            (s as? CustomSequenceStep.Tap)?.copy(u = u, v = v) ?: s
                        },
                    )
                    pickingTapStepIndex = null
                },
            )
        }
    }
}

@Composable
private fun CustomSequenceStepCard(
    index: Int,
    totalCount: Int,
    step: CustomSequenceStep,
    locked: Boolean,
    hasError: Boolean,
    onUpdate: (CustomSequenceStep) -> Unit,
    onMoveUp: () -> Unit,
    onMoveDown: () -> Unit,
    onDragReorder: (Int) -> Unit,
    onDuplicate: () -> Unit,
    onDelete: () -> Unit,
    onPickScreenshotPoint: () -> Unit,
    onTestStep: ((CustomSequenceStep) -> Unit)?,
) {
    var dragAccumY by remember(step.id) { mutableFloatStateOf(0f) }

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        tonalElevation = 1.dp,
        border = BorderStroke(
            width = 1.dp,
            color = if (hasError) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.outlineVariant,
        ),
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
                            .pointerInput(step.id, locked) {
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
                        text = "#${index + 1} · ${stepSummaryText(step)}",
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

            when (step) {
                is CustomSequenceStep.Move -> MoveStepEditorFields(step, locked, onUpdate)
                is CustomSequenceStep.Wait -> WaitStepEditorFields(step, locked, onUpdate)
                is CustomSequenceStep.Tap -> TapStepEditorFields(step, locked, onUpdate, onPickScreenshotPoint)
                is CustomSequenceStep.OcrTap -> OcrTapStepEditorFields(step, locked, onUpdate)
            }

            if (onTestStep != null) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    MaaOutlinedButton(
                        onClick = { onTestStep(step) },
                        enabled = !locked && !hasError,
                    ) {
                        Text(stringResource(R.string.custom_seq_action_test_step))
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun MoveStepEditorFields(
    step: CustomSequenceStep.Move,
    locked: Boolean,
    onUpdate: (CustomSequenceStep) -> Unit,
) {
    val directions = listOf(
        CommonMoveDirection.FORWARD to R.string.custom_seq_dir_forward,
        CommonMoveDirection.BACKWARD to R.string.custom_seq_dir_backward,
        CommonMoveDirection.LEFT to R.string.custom_seq_dir_left,
        CommonMoveDirection.RIGHT to R.string.custom_seq_dir_right,
    )
    FlowRow(
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        directions.forEach { (dir, labelRes) ->
            MaaChoiceChip(
                label = stringResource(labelRes),
                selected = step.direction == dir,
                enabled = !locked,
                onClick = { onUpdate(step.copy(direction = dir)) },
            )
        }
    }
    var secondsText by remember(step.id, step.durationMs) {
        mutableStateOf(MovementStepsCodec.formatSecondsCompact(step.durationMs))
    }
    val parsedMs = MovementStepsCodec.parseSecondsStringToMs(secondsText)
    OutlinedTextField(
        value = secondsText,
        onValueChange = { candidate ->
            secondsText = candidate
            val ms = MovementStepsCodec.parseSecondsStringToMs(candidate)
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
}

@Composable
private fun WaitStepEditorFields(
    step: CustomSequenceStep.Wait,
    locked: Boolean,
    onUpdate: (CustomSequenceStep) -> Unit,
) {
    var secondsText by remember(step.id, step.durationMs) {
        mutableStateOf(MovementStepsCodec.formatSecondsCompact(step.durationMs))
    }
    val parsedMs = MovementStepsCodec.parseSecondsStringToMs(secondsText)
    OutlinedTextField(
        value = secondsText,
        onValueChange = { candidate ->
            secondsText = candidate
            val ms = MovementStepsCodec.parseSecondsStringToMs(candidate)
            if (ms != null) {
                onUpdate(step.copy(durationMs = ms))
            }
        },
        label = { Text(stringResource(R.string.custom_seq_field_wait_seconds)) },
        isError = parsedMs == null,
        enabled = !locked,
        singleLine = true,
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
        modifier = Modifier.fillMaxWidth(),
    )
}

@Composable
private fun TapStepEditorFields(
    step: CustomSequenceStep.Tap,
    locked: Boolean,
    onUpdate: (CustomSequenceStep) -> Unit,
    onPickScreenshotPoint: () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        var uText by remember(step.id, step.u) { mutableStateOf(String.format(Locale.ROOT, "%.3f", step.u)) }
        var vText by remember(step.id, step.v) { mutableStateOf(String.format(Locale.ROOT, "%.3f", step.v)) }
        OutlinedTextField(
            value = uText,
            onValueChange = { cand ->
                uText = cand
                val parsed = cand.toDoubleOrNull()
                if (parsed != null && parsed in 0.0..1.0) {
                    onUpdate(step.copy(u = parsed))
                }
            },
            label = { Text(stringResource(R.string.custom_seq_field_coord_u)) },
            isError = uText.toDoubleOrNull()?.let { it in 0.0..1.0 } != true,
            enabled = !locked,
            singleLine = true,
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
            modifier = Modifier.weight(1f),
        )
        OutlinedTextField(
            value = vText,
            onValueChange = { cand ->
                vText = cand
                val parsed = cand.toDoubleOrNull()
                if (parsed != null && parsed in 0.0..1.0) {
                    onUpdate(step.copy(v = parsed))
                }
            },
            label = { Text(stringResource(R.string.custom_seq_field_coord_v)) },
            isError = vText.toDoubleOrNull()?.let { it in 0.0..1.0 } != true,
            enabled = !locked,
            singleLine = true,
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
            modifier = Modifier.weight(1f),
        )
    }
    MaaOutlinedButton(
        onClick = onPickScreenshotPoint,
        enabled = !locked,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Icon(Icons.Rounded.MyLocation, contentDescription = null, modifier = Modifier.size(16.dp))
        Text(stringResource(R.string.custom_seq_action_pick_point))
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun OcrTapStepEditorFields(
    step: CustomSequenceStep.OcrTap,
    locked: Boolean,
    onUpdate: (CustomSequenceStep) -> Unit,
) {
    OutlinedTextField(
        value = step.text,
        onValueChange = { onUpdate(step.copy(text = it)) },
        label = { Text(stringResource(R.string.custom_seq_field_ocr_text)) },
        isError = step.text.isBlank(),
        enabled = !locked,
        singleLine = true,
        modifier = Modifier.fillMaxWidth(),
    )
    FlowRow(
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        MaaChoiceChip(
            label = stringResource(R.string.custom_seq_ocr_match_exact),
            selected = step.matchMode == OcrMatchMode.EXACT,
            enabled = !locked,
            onClick = { onUpdate(step.copy(matchMode = OcrMatchMode.EXACT)) },
        )
        MaaChoiceChip(
            label = stringResource(R.string.custom_seq_ocr_match_contains),
            selected = step.matchMode == OcrMatchMode.CONTAINS,
            enabled = !locked,
            onClick = { onUpdate(step.copy(matchMode = OcrMatchMode.CONTAINS)) },
        )
        MaaChoiceChip(
            label = stringResource(R.string.custom_seq_on_miss_stop),
            selected = step.onMiss == StepMissPolicy.STOP,
            enabled = !locked,
            onClick = { onUpdate(step.copy(onMiss = StepMissPolicy.STOP)) },
        )
        MaaChoiceChip(
            label = stringResource(R.string.custom_seq_on_miss_skip),
            selected = step.onMiss == StepMissPolicy.SKIP,
            enabled = !locked,
            onClick = { onUpdate(step.copy(onMiss = StepMissPolicy.SKIP)) },
        )
    }
    var timeoutText by remember(step.id, step.timeoutMs) {
        mutableStateOf(MovementStepsCodec.formatSecondsCompact(step.timeoutMs))
    }
    val parsedTimeout = MovementStepsCodec.parseSecondsStringToMs(
        timeoutText,
        MovementStepLimits(
            minDurationMs = CustomSequenceLimits.MIN_OCR_TIMEOUT_MS,
            maxDurationMs = CustomSequenceLimits.MAX_OCR_TIMEOUT_MS,
        ),
    )
    OutlinedTextField(
        value = timeoutText,
        onValueChange = { cand ->
            timeoutText = cand
            val ms = MovementStepsCodec.parseSecondsStringToMs(
                cand,
                MovementStepLimits(
                    minDurationMs = CustomSequenceLimits.MIN_OCR_TIMEOUT_MS,
                    maxDurationMs = CustomSequenceLimits.MAX_OCR_TIMEOUT_MS,
                ),
            )
            if (ms != null) {
                onUpdate(step.copy(timeoutMs = ms))
            }
        },
        label = { Text(stringResource(R.string.custom_seq_field_ocr_timeout_seconds)) },
        isError = parsedTimeout == null,
        enabled = !locked,
        singleLine = true,
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
        modifier = Modifier.fillMaxWidth(),
    )
}

@Composable
private fun stepSummaryText(step: CustomSequenceStep): String = when (step) {
    is CustomSequenceStep.Move -> {
        val dirLabel = when (step.direction) {
            CommonMoveDirection.FORWARD -> stringResource(R.string.custom_seq_dir_forward)
            CommonMoveDirection.BACKWARD -> stringResource(R.string.custom_seq_dir_backward)
            CommonMoveDirection.LEFT -> stringResource(R.string.custom_seq_dir_left)
            CommonMoveDirection.RIGHT -> stringResource(R.string.custom_seq_dir_right)
            else -> step.direction.wireName
        }
        stringResource(
            R.string.custom_seq_step_move_summary_fmt,
            dirLabel,
            MovementStepsCodec.formatSecondsCompact(step.durationMs),
        )
    }
    is CustomSequenceStep.Wait -> stringResource(
        R.string.custom_seq_step_wait_summary_fmt,
        MovementStepsCodec.formatSecondsCompact(step.durationMs),
    )
    is CustomSequenceStep.Tap -> stringResource(
        R.string.custom_seq_step_tap_summary_fmt,
        (step.u * 100.0).roundToInt(),
        (step.v * 100.0).roundToInt(),
    )
    is CustomSequenceStep.OcrTap -> stringResource(
        R.string.custom_seq_step_ocr_summary_fmt,
        step.text.ifBlank { "?" },
    )
}
