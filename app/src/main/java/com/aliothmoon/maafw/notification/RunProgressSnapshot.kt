package com.aliothmoon.maafw.notification

import android.app.NotificationManager
import android.os.Build
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.RunnerPhase
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.QueueProgressSummary
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome

/** Live Update / 进度通知的一帧；不含 Context，单测直接对字段 */
data class RunProgressSnapshot(
    val title: RunProgressTitle,
    val contentText: String,
    val shortCriticalText: String?,
    val progress: Int,
    val indeterminate: Boolean,
    val barColor: Int,
    /** 超级岛分栏用：当前任务名与状态句各占一栏，[contentText] 是三者拼好的一行 */
    val taskLabel: String? = null,
    val statusLine: String? = null,
    /** 与任务页/悬浮窗/报告/导出共用同一权威快照 revision，消除各展示面口径冲突 */
    val snapshotRevision: Long? = null,
    val sessionPhase: SessionLifecyclePhase? = null,
    val sessionOutcome: SessionOutcome? = null,
    val primaryErrorCode: String? = null,
    val diagnosticsIncomplete: Boolean = false,
    val queueSummary: QueueProgressSummary? = null,
)

/** 任务卡、悬浮窗与通知共用的轻量同 revision 投影，保证四个展示面零分叉。 */
data class SurfaceProgressProjection(
    val snapshotRevision: Long,
    val executionId: String?,
    val phase: SessionLifecyclePhase,
    val outcome: SessionOutcome,
    val primaryErrorCode: String?,
    val primaryCauseEventId: String?,
    val queueSummary: QueueProgressSummary,
    val currentTaskProgress: CurrentTaskProgress?,
    val diagnosticsIncomplete: Boolean,
    val notification: RunProgressSnapshot,
)

enum class RunProgressTitle {
    Preparing,
    Running,
    Stopping,
}

val RunProgressTitle.stringRes: Int
    get() = when (this) {
        RunProgressTitle.Preparing -> R.string.notification_run_preparing
        RunProgressTitle.Running -> R.string.notification_run_running
        RunProgressTitle.Stopping -> R.string.notification_run_stopping
    }

object RunProgressSnapshots {
    const val PROGRESS_MAX = 1_000
    const val BAR_COLOR = 0xFF2196F3.toInt()

    fun from(
        phase: RunnerPhase,
        execution: ActiveExecution?,
        statusText: String?,
    ): RunProgressSnapshot {
        val title = titleOf(phase)
        val total = execution?.totalTaskCount ?: 0
        val done = execution?.completedTaskCount?.coerceIn(0, total) ?: 0
        val indeterminate = phase == RunnerPhase.Preparing || total <= 0
        val progressLabel = "$done/$total".takeIf { total > 0 }
        val taskLabel = execution?.currentTaskLabel
        val status = firstLine(statusText)?.takeIf { it != taskLabel && it != progressLabel }
        return RunProgressSnapshot(
            title = title,
            contentText = listOfNotNull(
                progressLabel,
                taskLabel,
                status,
            ).joinToString(" · "),
            shortCriticalText = progressLabel,
            progress = if (indeterminate) {
                0
            } else {
                progressValue(done, total, hasCurrentTask = !execution?.currentTaskName.isNullOrBlank())
            },
            indeterminate = indeterminate,
            barColor = BAR_COLOR,
            taskLabel = taskLabel,
            statusLine = status,
            primaryErrorCode = execution?.primaryErrorCode,
        )
    }

    /**
     * 权威快照直出投影（任务页/悬浮窗/通知/报告消费同一 `snapshotRevision`）。
     *
     * 规则：
     * - 进度条严格按已结算实例数 `settledCount / planned` 计算，移除“运行中加半格”；
     * - 等待型/无总量任务（如 HUD 300s 等待）只展示已等待/上限，不把等待时间伪装成百分比进度条；
     * - 展示序号使用 1-based，已结束与已成功分开统计。
     */
    fun fromAuthoritative(
        snapshot: AuthoritativeRunSnapshot,
        statusText: String? = null,
    ): RunProgressSnapshot {
        val title = when (snapshot.sessionPhase) {
            SessionLifecyclePhase.PREPARING, SessionLifecyclePhase.IDLE -> RunProgressTitle.Preparing
            SessionLifecyclePhase.STOPPING -> RunProgressTitle.Stopping
            SessionLifecyclePhase.RUNNING, SessionLifecyclePhase.ENDED -> RunProgressTitle.Running
        }
        val queue = snapshot.queueSummary
        val total = queue.planned
        val settled = queue.settledCount.coerceIn(0, total)
        val currentProgress = snapshot.currentTaskProgress
        val waitOrUnboundedWithoutQueue = total <= 0 ||
            (currentProgress is CurrentTaskProgress.BoundedWait && settled == 0 && total == 1) ||
            (currentProgress is CurrentTaskProgress.Unbounded && settled == 0 && total == 1)
        val indeterminate = snapshot.sessionPhase == SessionLifecyclePhase.PREPARING || waitOrUnboundedWithoutQueue

        val progressLabel = "$settled/$total".takeIf { total > 0 }
        val taskLabel = queue.currentTaskLabel ?: queue.currentTaskName
        val derivedProgressText = formatTaskProgressLine(currentProgress)
        val status = firstLine(statusText ?: derivedProgressText)
            ?.takeIf { it != taskLabel && it != progressLabel }

        val barValue = if (indeterminate) {
            0
        } else {
            queue.settledPermille() ?: 0
        }

        return RunProgressSnapshot(
            title = title,
            contentText = listOfNotNull(progressLabel, taskLabel, status).joinToString(" · "),
            shortCriticalText = progressLabel,
            progress = barValue,
            indeterminate = indeterminate,
            barColor = BAR_COLOR,
            taskLabel = taskLabel,
            statusLine = status,
            snapshotRevision = snapshot.snapshotRevision,
            sessionPhase = snapshot.sessionPhase,
            sessionOutcome = snapshot.sessionOutcome,
            primaryErrorCode = snapshot.primaryFailure?.errorCode,
            diagnosticsIncomplete = snapshot.diagnosticsHealth.degraded,
            queueSummary = queue,
        )
    }

    /** 构造任务卡 / 悬浮窗 / 通知同 revision 统一视图，杜绝各展示面各自重算结局或进度。 */
    fun projectSurface(
        snapshot: AuthoritativeRunSnapshot,
        statusText: String? = null,
    ): SurfaceProgressProjection = SurfaceProgressProjection(
        snapshotRevision = snapshot.snapshotRevision,
        executionId = snapshot.executionId,
        phase = snapshot.sessionPhase,
        outcome = snapshot.sessionOutcome,
        primaryErrorCode = snapshot.primaryFailure?.errorCode,
        primaryCauseEventId = snapshot.primaryFailure?.eventId,
        queueSummary = snapshot.queueSummary,
        currentTaskProgress = snapshot.currentTaskProgress,
        diagnosticsIncomplete = snapshot.diagnosticsHealth.degraded,
        notification = fromAuthoritative(snapshot, statusText),
    )

    /**
     * 精确已结算进度千分比（0..[PROGRESS_MAX]）。
     *
     * 按 RUN_OBSERVABILITY §4 已移除“正在执行加半格”行为：仅已结算任务计入进度条，
     * 保留 [hasCurrentTask] 形参以维持既有内部调用兼容。
     */
    internal fun progressValue(done: Int, total: Int, @Suppress("UNUSED_PARAMETER") hasCurrentTask: Boolean): Int {
        if (total <= 0) return 0
        val finished = done.coerceIn(0, total)
        return (finished.toLong() * PROGRESS_MAX / total.toLong()).toInt()
    }

    private fun formatTaskProgressLine(progress: CurrentTaskProgress?): String? = when (progress) {
        null -> null
        is CurrentTaskProgress.BoundedWait -> {
            val waitedSec = (progress.waitedMs / 1_000L).coerceAtLeast(0L)
            val limitSec = (progress.timeoutMs / 1_000L).coerceAtLeast(0L)
            "${progress.stage} ${waitedSec}s/${limitSec}s"
        }
        is CurrentTaskProgress.Unbounded -> {
            val elapsedSec = (progress.elapsedMs / 1_000L).coerceAtLeast(0L)
            listOfNotNull(progress.status, "${elapsedSec}s", progress.lastValidProgress).joinToString(" ")
        }
        is CurrentTaskProgress.Determinate -> {
            val pct = progress.percent?.let { " ($it%)" }.orEmpty()
            listOfNotNull(progress.stepLabel, "${progress.completedUnits}/${progress.totalUnits}$pct").joinToString(" ")
        }
        is CurrentTaskProgress.Patrol -> {
            val lapPart = progress.targetLaps?.let { "${progress.completedLaps}/$it" } ?: "${progress.completedLaps}"
            listOfNotNull("lap $lapPart", progress.checkpoint).joinToString(" ")
        }
        is CurrentTaskProgress.CustomAction -> {
            val stepPart = progress.totalSteps?.let { "step ${progress.currentStepOneBased}/$it" }
                ?: "step ${progress.currentStepOneBased}"
            listOfNotNull(stepPart, progress.stepKind).joinToString(" ")
        }
    }

    private fun titleOf(phase: RunnerPhase): RunProgressTitle = when (phase) {
        RunnerPhase.Preparing -> RunProgressTitle.Preparing
        RunnerPhase.Stopping -> RunProgressTitle.Stopping
        else -> RunProgressTitle.Running
    }

    private fun firstLine(text: String?): String? =
        text?.lineSequence()?.firstOrNull { it.isNotBlank() }?.trim()
}

/** 16 以下没有实时动态开关，请求会被忽略 */
fun NotificationManager.canRequestPromotedOngoing(): Boolean {
    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.BAKLAVA) return true
    // 三星的 One UI 没给这项开关，查询恒为 false，但请求照样生效
    if (Build.MANUFACTURER.equals("samsung", ignoreCase = true)) return true
    return canPostPromotedNotifications()
}
