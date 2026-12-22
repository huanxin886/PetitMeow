package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf

/** 业务熔断停机时挂起的首因上下文，用于防止迟到的 CANCELLED 终态覆写业务失败归因。 */
data class PendingFailureStopInfo(
    val errorCode: String,
    val stopOrigin: StopOrigin,
)

/** 归一化后的业务熔断停机参数（双端 `stopForFailure` 共用）。 */
data class NormalizedFailureStop(
    val errorCode: String,
    val reason: String,
    val stopOrigin: StopOrigin,
)

/**
 * 权威 `RunOutcome -> ExecutionResult` 映射器与失败停机参数归一化器。
 *
 * 收敛 [MaaFrameworkRunnerPort] 与 [LocalAccessibilityRunnerPort] 的所有终态映射分支，
 * 避免双端在 `CANCELLED` / `COMPLETED_WITH_FAILURES` / `AGENT_LAUNCH_FAILED` / `PREPARE_FAILED` / `FAILED` 上产生漂移。
 */
object RunOutcomeMapper {

    /** 归一化 `stopForFailure` 入参：空错误码兜底为 `FRAMEWORK_TASK_FAILED`，禁止降级为 `NONE` 或 `USER_CANCEL`。 */
    fun normalizeFailureStop(
        errorCode: String,
        reason: String = "",
        stopOrigin: StopOrigin = StopOrigin.BUSINESS_FAILURE,
    ): NormalizedFailureStop {
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED }
        val normalizedOrigin = if (stopOrigin == StopOrigin.NONE || stopOrigin == StopOrigin.USER_CANCEL) {
            StopOrigin.BUSINESS_FAILURE
        } else {
            stopOrigin
        }
        return NormalizedFailureStop(
            errorCode = normalizedCode,
            reason = reason.trim(),
            stopOrigin = normalizedOrigin,
        )
    }

    /** 将结构化 [RunSummaryWire] 映射为 [ExecutionResult]。 */
    fun mapRunSummary(
        summary: RunSummaryWire,
        fallbackTaskResults: List<TaskResult> = emptyList(),
        pendingFailureStop: PendingFailureStopInfo? = null,
        resolveAgentLaunchFailure: (Int?) -> UiText = {
            uiTextOf(R.string.msg_fail_agent_launch, it?.let { idx -> "#${idx + 1}" } ?: "agent")
        },
        resolvePrepareFailure: (String?) -> UiText = ::prepareFailureText,
    ): ExecutionResult {
        val results = if (summary.taskOutcomes.isNotEmpty()) {
            summary.taskOutcomes.map { it.toTaskResult() }
        } else {
            fallbackTaskResults
        }
        return mapOutcomeCode(
            outcome = summary.runOutcome,
            reason = summary.reason,
            taskResults = results,
            primaryErrorCode = summary.primaryErrorCode,
            primaryCauseEventId = summary.primaryCauseEventId,
            stopOrigin = StopOrigin.fromWire(summary.stopOrigin),
            pendingFailureStop = pendingFailureStop,
            resolveAgentLaunchFailure = resolveAgentLaunchFailure,
            resolvePrepareFailure = resolvePrepareFailure,
        )
    }

    /** 将裸 [RunOutcome] 状态码与上下文映射为 [ExecutionResult]（全状态穷举，零漂移）。 */
    fun mapOutcomeCode(
        outcome: Int,
        reason: String?,
        taskResults: List<TaskResult>,
        primaryErrorCode: String? = null,
        primaryCauseEventId: String? = null,
        stopOrigin: StopOrigin = StopOrigin.NONE,
        pendingFailureStop: PendingFailureStopInfo? = null,
        resolveAgentLaunchFailure: (Int?) -> UiText = {
            uiTextOf(R.string.msg_fail_agent_launch, it?.let { idx -> "#${idx + 1}" } ?: "agent")
        },
        resolvePrepareFailure: (String?) -> UiText = ::prepareFailureText,
    ): ExecutionResult {
        val safeReason = reason.orEmpty()
        if (outcome == RunOutcome.CANCELLED && pendingFailureStop != null) {
            return ExecutionResult.CompletedWithFailures(
                taskResults = taskResults,
                errorCode = primaryErrorCode ?: pendingFailureStop.errorCode,
                causeEventId = primaryCauseEventId,
                stopOrigin = pendingFailureStop.stopOrigin,
            )
        }
        return when (outcome) {
            RunOutcome.COMPLETED -> ExecutionResult.Completed(
                taskResults = taskResults,
                errorCode = primaryErrorCode,
                causeEventId = primaryCauseEventId,
                stopOrigin = stopOrigin,
            )

            RunOutcome.COMPLETED_WITH_FAILURES -> ExecutionResult.CompletedWithFailures(
                taskResults = taskResults,
                errorCode = primaryErrorCode,
                causeEventId = primaryCauseEventId,
                stopOrigin = stopOrigin.takeIf { it != StopOrigin.NONE } ?: StopOrigin.BUSINESS_FAILURE,
            )

            RunOutcome.CANCELLED -> ExecutionResult.Cancelled(
                taskResults = taskResults,
                errorCode = primaryErrorCode ?: RunErrorCode.TASK_CANCELLED,
                causeEventId = primaryCauseEventId,
                stopOrigin = stopOrigin.takeIf { it != StopOrigin.NONE } ?: StopOrigin.USER_CANCEL,
            )

            RunOutcome.AGENT_LAUNCH_FAILED -> ExecutionResult.Failed(
                reason = resolveAgentLaunchFailure(safeReason.toIntOrNull()),
                taskResults = taskResults,
                errorCode = primaryErrorCode ?: "AGENT_LAUNCH_FAILED",
                causeEventId = primaryCauseEventId,
                stopOrigin = stopOrigin,
            )

            RunOutcome.PREPARE_FAILED -> ExecutionResult.Failed(
                reason = resolvePrepareFailure(safeReason),
                taskResults = taskResults,
                errorCode = primaryErrorCode ?: safeReason.ifBlank { "PREPARE_FAILED" },
                causeEventId = primaryCauseEventId,
                stopOrigin = stopOrigin,
            )

            else -> ExecutionResult.Failed(
                reason = if (safeReason.isBlank()) {
                    uiTextOf(R.string.msg_fail_default)
                } else {
                    uiTextFromFramework(safeReason)
                },
                taskResults = taskResults,
                errorCode = primaryErrorCode,
                causeEventId = primaryCauseEventId,
                stopOrigin = stopOrigin.takeIf { it != StopOrigin.NONE } ?: StopOrigin.BUSINESS_FAILURE,
            )
        }
    }
}
