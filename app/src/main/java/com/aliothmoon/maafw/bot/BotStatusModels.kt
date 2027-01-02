package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.SpeciesStatItem
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus

/** `/信息` 脱敏概览快照：仅携带发信者标识、绑定态、版本号与受控连接概览，绝不含密钥/IP/UID。 */
data class BotInfoSnapshot(
    val senderOpenId: String,
    val bindingState: BindingState,
    val appVersion: String,
    val gatewayOnline: Boolean,
    /** 仅对已匹配绑定接收者暴露简略运行大类，对未绑定或非授权账号恒为 null。 */
    val authorizedPhaseSummary: SessionLifecyclePhase? = null,
) {
    enum class BindingState {
        NOT_CONFIGURED,
        BOUND_MATCHED,
        UNAUTHORIZED,
    }
}

/** `/钓鱼进度` 权威只读快照（取自当前进行中或最近一轮钓鱼会话）。 */
data class BotFishingProgressSnapshot(
    val mode: FishingMode,
    val status: String,
    val durationSecs: Long,
    val casts: Int,
    val catches: Int,
    val catchRatePct: Double,
    val estimatedCatchesPerHour: Double,
    val goldCount: Int,
    val purpleCount: Int,
    val normalCount: Int,
    val radiantCount: Int,
    val unknownCount: Int,
    val unidentifiedCount: Int,
    val rareSpecies: List<SpeciesStatItem> = emptyList(),
    val stopOrInterruptReason: String? = null,
) {
    val isRunning: Boolean get() = status == FishingSessionRecord.STATUS_RUNNING
    val effectiveUnknownCount: Int get() = maxOf(unidentifiedCount, unknownCount)
}

/** `/钓鱼小结` 今日（06:00 游戏日口径）权威只读汇总快照。 */
data class BotFishingSummarySnapshot(
    val dayKey: String,
    val sessions: Int,
    val durationSecs: Long,
    val casts: Int,
    val catches: Int,
    val catchRatePct: Double,
    val estimatedCatchesPerHour: Double,
    val goldCount: Int,
    val purpleCount: Int,
    val normalCount: Int,
    val radiantCount: Int,
    val unknownCount: Int,
    val unidentifiedCount: Int,
    val rareSpecies: List<SpeciesStatItem> = emptyList(),
    val profitEstimate: NotificationReport.ProfitEstimate? = null,
) {
    val effectiveUnknownCount: Int get() = maxOf(unidentifiedCount, unknownCount)
}

/** `/状态` 权威只读运行快照：全部指标取自进程内权威数据源，缺失项一律为 null/empty，严禁伪造。 */
data class BotStatusSnapshot(
    val capturedAtMs: Long,
    val phase: SessionLifecyclePhase,
    val outcome: SessionOutcome,
    val runnerUnavailableReason: String? = null,
    val profileName: String? = null,
    val projectName: String? = null,
    val projectVersion: String? = null,
    val backend: RemoteBackend = RemoteBackend.SHIZUKU,
    val effectiveRunMode: RunMode = RunMode.BACKGROUND,
    val privilegedState: PrivilegedServiceState = PrivilegedServiceState.Disconnected,
    val executionId: String? = null,
    val startedAtMs: Long? = null,
    val endedAtMs: Long? = null,
    val elapsedMs: Long? = null,
    val queue: QueueSummaryView = QueueSummaryView(),
    val currentTaskProgress: CurrentTaskProgress? = null,
    val tasks: List<TaskItemView> = emptyList(),
    val display: DisplayHealthView? = null,
    val liveFps: LiveFpsView? = null,
    val primaryFailure: FailureSummaryView? = null,
    val diagnosticsDegraded: Boolean = false,
    val lastRunSummary: LastRunSummaryView? = null,
    val fishing: FishingOverviewView? = null,
    /** Phase U2/U4：当前轮或最近一轮 Top 操作耗时瓶颈摘要（无样本时为空，绝不伪造）。 */
    val timingBottlenecks: List<TimingBottleneckView> = emptyList(),
    /** 当前手机电量快照（零轮询按需读取，不可观测时保持 null）。 */
    val deviceBattery: NotificationReport.DeviceBattery? = null,
) {
    data class TimingBottleneckView(
        val category: String,
        val tag: String,
        val count: Long,
        val exclMs: Double,
        val avgMs: Double,
        val p95Ms: Double,
        val fromHistoricalRun: Boolean = false,
    ) {
        val displayOpName: String
            get() = when {
                category.isNotBlank() && tag.isNotBlank() -> "$category/$tag"
                tag.isNotBlank() -> tag
                else -> category
            }
    }

    data class QueueSummaryView(
        val planned: Int = 0,
        val settledCount: Int = 0,
        val settledPermille: Int? = null,
        val succeeded: Int = 0,
        val failed: Int = 0,
        val blocked: Int = 0,
        val skipped: Int = 0,
        val cancelled: Int = 0,
        val totalRetries: Int = 0,
        val currentTaskOneBasedIndex: Int? = null,
        val currentTaskLabel: String? = null,
        val currentTaskAttempt: Int? = null,
    ) {
        val currentTaskRetryCount: Int
            get() = ((currentTaskAttempt ?: 1) - 1).coerceAtLeast(0)
    }

    data class TaskItemView(
        val planIndexOneBased: Int,
        val label: String,
        val status: TaskLifecycleStatus,
        val retryCount: Int = 0,
        val durationMs: Long? = null,
        val errorCode: String? = null,
    )

    data class DisplayHealthView(
        val displayId: Int? = null,
        val resolution: String? = null,
        val frameAgeMs: Long? = null,
        val readyForBusinessInput: Boolean? = null,
        val errorCode: String? = null,
        val unknownReason: String? = null,
    )

    data class LiveFpsView(
        val current: Double,
        val avg: Double,
        val p50: Double,
        val p95: Double,
        val stepCount: Int = 0,
        val gateMs: Double? = null,
    )

    data class FailureSummaryView(
        val errorCode: String,
        val stage: String,
        val module: String,
        val elapsedMs: Long? = null,
    )

    data class LastRunSummaryView(
        val runId: String,
        val startedAtMs: Long,
        val durationMs: Long,
        val outcome: String,
        val totalTasks: Int,
        val succeeded: Int,
        val failed: Int,
        val skipped: Int,
        val blocked: Int,
        val cancelled: Int,
        val totalRetries: Int,
        val primaryErrorCode: String? = null,
        val fpsAvg: Double? = null,
        val topBottlenecks: List<TimingBottleneckView> = emptyList(),
    )

    data class FishingDayView(
        val dayKey: String,
        val sessions: Int,
        val casts: Int,
        val catches: Int,
        val catchRatePct: Double,
        val estimatedCatchesPerHour: Double,
        val goldCount: Int,
        val purpleCount: Int,
        val normalCount: Int,
        val radiantCount: Int,
    )

    data class FishingTotalView(
        val activeDays: Int,
        val totalSessions: Int,
        val totalCatches: Int,
        val radiantCount: Int,
    )

    data class FishingOverviewView(
        val today: FishingDayView? = null,
        val total: FishingTotalView? = null,
        val latestStopReason: String? = null,
    )
}
