package com.aliothmoon.maafw.customseq

import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

/** 单步试运行模式分类。 */
enum class SingleStepTestMode {
    /** 仅校验与识别预览，不向设备发出任何触控。 */
    DRY_RUN_PREVIEW,
    /** 已确认非主屏虚拟屏（displayId > 0），允许派发单步触控试运行。 */
    LIVE_VIRTUAL_DISPLAY,
}

/** 单步试运行构建结果。 */
sealed interface SingleStepTestBuildResult {
    data class Ready(
        val mode: SingleStepTestMode,
        val stepIndex: Int,
        val stepId: String,
        val displayId: Int?,
        val actionName: String,
        val payloadJson: String,
    ) : SingleStepTestBuildResult

    data class RejectedDisplayZero(
        val stepIndex: Int,
        val stepId: String,
    ) : SingleStepTestBuildResult

    data class Invalid(
        val reason: String,
    ) : SingleStepTestBuildResult
}

/**
 * 自定义动作单步试运行桥接器：
 * - 显式传入主屏 Display #0 一律拦截（严禁向主屏注入触控）；
 * - 未检测到虚拟屏（displayId == null 或 < 0）或显式指定 forceDryRun 时自动降级为 dry_run=true 预览；
 * - 仅当 displayId > 0 且 !forceDryRun 时才生成可发送触控的虚拟屏单步任务参数。
 */
object CustomSequenceDryRunBridge {
    const val ACTION_NAME = "PetitCustomSequence"

    fun buildSingleStepRequest(
        document: CustomSequenceDocument,
        stepIndex: Int,
        displayId: Int?,
        forceDryRun: Boolean = false,
    ): SingleStepTestBuildResult {
        if (stepIndex !in document.steps.indices) {
            return SingleStepTestBuildResult.Invalid("stepIndex out of range: $stepIndex")
        }
        val validation = CustomSequenceValidator.validate(document)
        if (!validation.isValid) {
            val first = validation.issues.firstOrNull()?.message ?: "invalid sequence"
            return SingleStepTestBuildResult.Invalid(first)
        }

        val step = document.steps[stepIndex]
        if (displayId == 0 && !forceDryRun) {
            return SingleStepTestBuildResult.RejectedDisplayZero(
                stepIndex = stepIndex,
                stepId = step.id,
            )
        }

        val useLiveVirtualDisplay = !forceDryRun && displayId != null && displayId > 0
        val mode = if (useLiveVirtualDisplay) {
            SingleStepTestMode.LIVE_VIRTUAL_DISPLAY
        } else {
            SingleStepTestMode.DRY_RUN_PREVIEW
        }

        val stepsJson = CustomSequenceCodec.encode(document)
        val payload = buildJsonObject {
            put("dry_run", !useLiveVirtualDisplay)
            put("require_virtual_display", useLiveVirtualDisplay)
            if (useLiveVirtualDisplay) {
                put("display_id", displayId)
            }
            put("single_step_index", stepIndex)
            put("steps_json", stepsJson)
        }

        return SingleStepTestBuildResult.Ready(
            mode = mode,
            stepIndex = stepIndex,
            stepId = step.id,
            displayId = if (useLiveVirtualDisplay) displayId else null,
            actionName = ACTION_NAME,
            payloadJson = payload.toString(),
        )
    }
}
