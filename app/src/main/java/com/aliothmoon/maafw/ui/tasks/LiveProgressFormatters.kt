package com.aliothmoon.maafw.ui.tasks

import androidx.annotation.StringRes
import androidx.compose.runtime.Composable
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunLogTaskStatus
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import java.util.Locale

private val RAW_INTERNAL_PHASE_KEY_REGEX = Regex("^[a-zA-Z][a-zA-Z0-9]*(?:_[a-zA-Z0-9]+)+$")

/** 判断是否为未映射的内部 snake_case 协议键名，防止技术键名直露在用户界面。 */
internal fun isRawInternalPhaseKey(rawPhase: String): Boolean =
    RAW_INTERNAL_PHASE_KEY_REGEX.matches(rawPhase.trim())

/** 将 `@@PETIT:METRIC@@` 常见阶段键名映射为多语言展示文案资源；未知键返回 `null`。 */
@StringRes
internal fun livePhaseLabelResOrNull(rawPhase: String?): Int? {
    val normalized = rawPhase?.trim()?.lowercase(Locale.ROOT)?.takeIf(String::isNotEmpty) ?: return null
    return when (normalized) {
        "wait_bite", "fishing_wait_bite" -> R.string.live_phase_wait_bite
        "reel", "fishing_reel" -> R.string.live_phase_reel
        "patrol", "fishing_patrol" -> R.string.live_phase_patrol
        "aim", "fishing_aim", "cast", "fishing_cast" -> R.string.live_phase_aim_cast
        "fish_session_start" -> R.string.live_phase_fish_start
        "fish_catch" -> R.string.live_phase_fish_catch
        "fish_session_end" -> R.string.live_phase_fish_end
        "fishing_radiant_catch" -> R.string.live_phase_radiant_catch
        "fishing_no_catch_alert" -> R.string.live_phase_no_catch_alert
        "album_sync_progress" -> R.string.live_phase_album_sync
        "album_sync_category_done" -> R.string.live_phase_album_category_done
        "album_sync_done" -> R.string.live_phase_album_done
        "album_sync_skipped" -> R.string.live_phase_album_skipped
        "harvest_item" -> R.string.live_phase_harvest
        "pickup_item" -> R.string.live_phase_pickup
        "redeem_outcome" -> R.string.live_phase_redeem
        "woodcutting_progress" -> R.string.live_phase_woodcutting
        "idle" -> R.string.live_phase_idle
        else -> null
    }
}

/**
 * 解析阶段展示文案：
 * - 命中映射表时统一返回本地化字符串；
 * - 未命中时，若 `allowRawInternalKey == false`（面向普通用户的任务进度条）则屏蔽纯 snake_case 内部键名，
 *   若 `allowRawInternalKey == true`（开发者悬浮实时调试面板）则保留原始值便于排障。
 */
internal fun resolveLivePhaseDisplay(
    rawPhase: String?,
    allowRawInternalKey: Boolean,
    resolveString: (Int) -> String,
): String? {
    val trimmed = rawPhase?.trim()?.takeIf(String::isNotEmpty) ?: return null
    val resId = livePhaseLabelResOrNull(trimmed)
    if (resId != null) return resolveString(resId)
    if (!allowRawInternalKey && isRawInternalPhaseKey(trimmed)) return null
    return trimmed
}

@Composable
internal fun formatLivePhaseLabel(
    rawPhase: String?,
    allowRawInternalKey: Boolean = false,
): String? {
    val trimmed = rawPhase?.trim()?.takeIf(String::isNotEmpty) ?: return null
    val resId = livePhaseLabelResOrNull(trimmed)
    if (resId != null) return stringResource(resId)
    if (!allowRawInternalKey && isRawInternalPhaseKey(trimmed)) return null
    return trimmed
}

/** 实时进度条的单一视觉语义快照，确保圆点、边框、虫标、终态徽章与错误码胶囊口径完全一致。 */
internal data class LiveProgressVisualState(
    val status: RunLogTaskStatus?,
    val isError: Boolean,
    val isInterrupted: Boolean,
    val displayErrorCode: String?,
)

private fun normalizeNonCancelErrorCode(rawErrorCode: String?): String? =
    rawErrorCode?.trim()?.takeIf {
        it.isNotEmpty() && !it.equals(RunErrorCode.TASK_CANCELLED, ignoreCase = true)
    }

/**
 * 统一判定实时进度条的状态语义，使顶部状态灯与下方任务卡、诊断页保持同源一致，
 * 避免任务中断/取消后顶部仍误亮绿色圆点，也避免历史过期报告污染新一轮运行状态。
 */
internal fun resolveLiveProgressStripStatus(
    running: Boolean,
    latestResult: ExecutionResult?,
    latestReportOutcome: String?,
    metricsErrorCode: String?,
    lastTaskStatus: RunLogTaskStatus? = null,
): RunLogTaskStatus? {
    if (running) return RunLogTaskStatus.Running
    val nonCancelMetricsError = normalizeNonCancelErrorCode(metricsErrorCode)
    when (latestResult) {
        is ExecutionResult.Failed,
        is ExecutionResult.CompletedWithFailures,
        -> return RunLogTaskStatus.Failed

        is ExecutionResult.Cancelled -> return RunLogTaskStatus.Interrupted

        is ExecutionResult.Completed -> {
            // ExecutionResult.Completed 为当前轮权威终态，只看当前轮内部证据，不被过期日志/旧报告反向覆盖
            if (latestResult.taskResults.any { !it.success } || nonCancelMetricsError != null) {
                return RunLogTaskStatus.Failed
            }
            if (latestResult.stopOrigin != StopOrigin.NONE) {
                return RunLogTaskStatus.Interrupted
            }
            return RunLogTaskStatus.Succeeded
        }

        null -> Unit
    }
    when (latestReportOutcome) {
        RunDiagnosticReport.OUTCOME_FAILED,
        RunDiagnosticReport.OUTCOME_PARTIAL,
        -> return RunLogTaskStatus.Failed

        RunDiagnosticReport.OUTCOME_CANCELLED,
        RunDiagnosticReport.OUTCOME_INTERRUPTED,
        RunDiagnosticReport.OUTCOME_NOT_RUN,
        -> return RunLogTaskStatus.Interrupted

        RunDiagnosticReport.OUTCOME_OK -> {
            if (nonCancelMetricsError != null) return RunLogTaskStatus.Failed
            return RunLogTaskStatus.Succeeded
        }
    }
    if (lastTaskStatus != null && lastTaskStatus != RunLogTaskStatus.Running) {
        if (lastTaskStatus == RunLogTaskStatus.Succeeded && nonCancelMetricsError != null) {
            return RunLogTaskStatus.Failed
        }
        return lastTaskStatus
    }
    val trimmedCode = metricsErrorCode?.trim()?.takeIf(String::isNotEmpty)
    if (trimmedCode != null) {
        return if (nonCancelMetricsError == null) {
            RunLogTaskStatus.Interrupted
        } else {
            RunLogTaskStatus.Failed
        }
    }
    return null
}

/** 将运行态与终态归一为唯一视觉状态：取消/中断不混用红框，且不渲染红色 `TASK_CANCELLED` 胶囊。 */
internal fun resolveLiveProgressVisualState(
    running: Boolean,
    latestResult: ExecutionResult?,
    latestReportOutcome: String?,
    metricsErrorCode: String?,
    lastTaskStatus: RunLogTaskStatus? = null,
): LiveProgressVisualState {
    val nonCancelMetricsError = normalizeNonCancelErrorCode(metricsErrorCode)
    val status = resolveLiveProgressStripStatus(
        running = running,
        latestResult = latestResult,
        latestReportOutcome = latestReportOutcome,
        metricsErrorCode = metricsErrorCode,
        lastTaskStatus = lastTaskStatus,
    )
    val isError = status == RunLogTaskStatus.Failed || (running && nonCancelMetricsError != null)
    val isInterrupted = !running && status == RunLogTaskStatus.Interrupted
    val displayErrorCode = if (isError) nonCancelMetricsError else null
    return LiveProgressVisualState(
        status = status,
        isError = isError,
        isInterrupted = isInterrupted,
        displayErrorCode = displayErrorCode,
    )
}
