package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import kotlinx.coroutines.flow.firstOrNull
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonObject
import java.time.ZoneId
import kotlin.time.Duration.Companion.milliseconds

/** `/信息` 脱敏概览快照：仅携带发信者 OpenID、绑定态、版本号与受控连接概览，绝不含密钥/IP/UID。 */
data class QqBotInfoSnapshot(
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

/** `/状态` 权威只读运行快照：全部指标取自进程内权威数据源，缺失项一律为 null，严禁伪造。 */
data class QqBotStatusSnapshot(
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
) {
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

/**
 * `/状态` 权威运行快照只读聚合器。
 *
 * 严格遵循零伪造原则：
 * - 统一优先读取 [RunProgressAggregator] 与 [RunnerPort] 的真实运行状态；
 * - 无样本时不伪造 0.0 FPS，无计划任务时不画假进度条，`BoundedWait`/`Unbounded` 严禁计算伪百分比；
 * - 仅在空闲且内存无活动执行时读取 [RunDiagnosticsStore.latestReport] 作为历史兜底；
 * - 绝不读取任何 PI password 字段或敏感凭据。
 */
class QqBotStatusSnapshotProvider(
    private val progressSnapshotProvider: () -> AuthoritativeRunSnapshot,
    private val runnerStateProvider: () -> RunnerState,
    private val liveMetricsProvider: () -> LiveRunMetricsSnapshot = { LiveRunMetricsBus.state.value },
    private val fishingLedgerProvider: () -> FishingLedgerSnapshot = { FishingStatsBus.state.value },
    private val backendProvider: () -> RemoteBackend,
    private val effectiveRunModeProvider: () -> RunMode,
    private val privilegedStateProvider: () -> PrivilegedServiceState,
    private val virtualDisplayInfoProvider: suspend () -> QqBotStatusSnapshot.DisplayHealthView? = { null },
    private val activeProfileNameProvider: suspend () -> String? = { null },
    private val projectInfoProvider: () -> Pair<String?, String?> = { null to null },
    private val latestDiagnosticReportProvider: suspend () -> RunDiagnosticReport? = { null },
    private val profitEstimator: ((List<FishingSessionRecord>) -> NotificationReport.ProfitEstimate?)? = null,
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {
    /** 快速读取当前运行大类阶段（仅供已鉴权接收者的 `/信息` 概览使用）。 */
    fun currentPhase(): SessionLifecyclePhase = resolvePhase(
        progress = progressSnapshotProvider(),
        runner = runnerStateProvider(),
    )

    /** 采集 `/钓鱼进度` 权威快照：优先取当前进行中会话，否则回落最近一轮钓鱼会话。 */
    fun captureFishingProgress(
        renderText: ((UiText) -> String)? = null,
    ): QqBotFishingProgressSnapshot? {
        val ledger = fishingLedgerProvider()
        val allSessions = ledger.allSessions
        if (allSessions.isEmpty()) return null

        val target = ledger.activeSessionId?.let { activeId ->
            allSessions.firstOrNull { it.sessionId == activeId }
        } ?: allSessions.maxWithOrNull(
            compareBy<FishingSessionRecord> { it.status == FishingSessionRecord.STATUS_RUNNING }
                .thenBy { it.updatedAtMs }
                .thenBy { it.startedAtMs },
        ) ?: return null

        val summary = FishingStatsAggregator.summarizeSessions(listOf(target))
        val rareSpecies = summary.speciesBreakdown.filter {
            it.rarity == FishRarity.GOLD || it.rarity == FishRarity.PURPLE || it.radiantCount > 0
        }
        val rawReason = target.interruptReason?.takeIf(String::isNotBlank)
        val localizedReason = rawReason?.let { resolveFishingInterruptReason(it, renderText) }

        return QqBotFishingProgressSnapshot(
            mode = target.fishingMode,
            status = target.status,
            durationSecs = summary.durationSecs,
            casts = summary.casts,
            catches = summary.catches,
            catchRatePct = summary.catchRatePct,
            estimatedCatchesPerHour = summary.estimatedCatchesPerHour,
            goldCount = summary.goldRarityCatches,
            purpleCount = summary.purpleRarityCatches,
            normalCount = summary.normalRarityCatches,
            radiantCount = summary.radiantCatches,
            unknownCount = summary.unknownRarityCatches,
            unidentifiedCount = summary.unidentifiedCatches,
            rareSpecies = rareSpecies,
            stopOrInterruptReason = localizedReason,
        )
    }

    /** 采集 `/钓鱼小结` 今日（06:00 游戏日口径）权威汇总快照，并按需附加合规收益估算。 */
    fun captureFishingSummary(): QqBotFishingSummarySnapshot? {
        val ledger = fishingLedgerProvider()
        val nowMs = clock()
        val todayKey = serverGameDayKey(nowMs, zoneId)
        val todaySummary = ledger.days[todayKey] ?: return null
        if (todaySummary.sessions.isEmpty() && todaySummary.catches <= 0 && todaySummary.casts <= 0) {
            return null
        }
        val rareSpecies = todaySummary.speciesBreakdown.filter {
            it.rarity == FishRarity.GOLD || it.rarity == FishRarity.PURPLE || it.radiantCount > 0
        }
        val profit = runCatching { profitEstimator?.invoke(todaySummary.sessions) }.getOrNull()
        return QqBotFishingSummarySnapshot(
            dayKey = todaySummary.dayKey,
            sessions = todaySummary.sessions.size,
            durationSecs = todaySummary.durationSecs,
            casts = todaySummary.casts,
            catches = todaySummary.catches,
            catchRatePct = todaySummary.catchRatePct,
            estimatedCatchesPerHour = todaySummary.estimatedCatchesPerHour,
            goldCount = todaySummary.goldRarityCatches,
            purpleCount = todaySummary.purpleRarityCatches,
            normalCount = todaySummary.normalRarityCatches,
            radiantCount = todaySummary.radiantCatches,
            unknownCount = todaySummary.unknownRarityCatches,
            unidentifiedCount = todaySummary.unidentifiedCatches,
            rareSpecies = rareSpecies,
            profitEstimate = profit,
        )
    }

    /** 采集一份完整脱敏、零伪造的实时运行状态快照。 */
    suspend fun capture(): QqBotStatusSnapshot {
        val nowMs = clock()
        val progress = progressSnapshotProvider()
        val runner = runnerStateProvider()
        val liveMetrics = liveMetricsProvider()
        val backend = backendProvider()
        val runMode = effectiveRunModeProvider()
        val privilegedState = privilegedStateProvider()
        val phase = resolvePhase(progress, runner)
        val unavailableReason = (runner.phase as? RunnerPhase.Unavailable)?.reason
        val (projectName, projectVersion) = projectInfoProvider()
        val profileName = runCatching { activeProfileNameProvider() }.getOrNull()

        val activeExecution = runner.activeExecution
        val executionId = progress.executionId ?: activeExecution?.executionId
        val startedAtMs = progress.startedAtEpochMs
        val endedAtMs = progress.endedAtEpochMs
        val elapsedMs = when {
            startedAtMs == null -> null
            endedAtMs != null && phase == SessionLifecyclePhase.ENDED -> (endedAtMs - startedAtMs).coerceAtLeast(0L)
            phase == SessionLifecyclePhase.PREPARING ||
                phase == SessionLifecyclePhase.RUNNING ||
                phase == SessionLifecyclePhase.STOPPING -> (nowMs - startedAtMs).coerceAtLeast(0L)
            else -> endedAtMs?.let { (it - startedAtMs).coerceAtLeast(0L) }
        }

        val queue = buildQueueSummary(progress, runner)
        val tasks = buildTaskItems(progress, runner)

        val displaySummary = progress.displaySummary?.let { d ->
            val res = d.actualSize?.takeIf(String::isNotBlank) ?: d.requestedSize?.takeIf(String::isNotBlank)
            if (d.displayId != null || res != null || d.frameAgeMs != null || d.readyForBusinessInput != null || d.errorCode != null || d.unknownReason != null) {
                QqBotStatusSnapshot.DisplayHealthView(
                    displayId = d.displayId,
                    resolution = res,
                    frameAgeMs = d.frameAgeMs,
                    readyForBusinessInput = d.readyForBusinessInput,
                    errorCode = d.errorCode,
                    unknownReason = d.unknownReason,
                )
            } else {
                null
            }
        } ?: if (runMode == RunMode.BACKGROUND && privilegedState == PrivilegedServiceState.Connected) {
            runCatching { virtualDisplayInfoProvider() }.getOrNull()
        } else {
            null
        }

        // 仅在存在真实 FPS 样本时展示，绝不把未采样误报成 0.0 FPS
        val liveFps = if (liveMetrics.fps.hasSamples && (phase == SessionLifecyclePhase.RUNNING || phase == SessionLifecyclePhase.STOPPING || phase == SessionLifecyclePhase.PREPARING)) {
            QqBotStatusSnapshot.LiveFpsView(
                current = liveMetrics.fps.current,
                avg = liveMetrics.fps.avg,
                p50 = liveMetrics.fps.p50,
                p95 = liveMetrics.fps.p95,
                stepCount = liveMetrics.stepCount,
                gateMs = liveMetrics.gateMs,
            )
        } else {
            null
        }

        val primaryFailure = progress.primaryFailure?.let { f ->
            QqBotStatusSnapshot.FailureSummaryView(
                errorCode = f.errorCode,
                stage = f.stage,
                module = f.module,
                elapsedMs = f.elapsedMs,
            )
        }

        val lastRunSummary = if (phase == SessionLifecyclePhase.IDLE && executionId == null) {
            runCatching { latestDiagnosticReportProvider() }.getOrNull()?.toLastRunSummary()
        } else {
            null
        }

        val fishing = buildFishingOverview(fishingLedgerProvider(), nowMs)

        return QqBotStatusSnapshot(
            capturedAtMs = nowMs,
            phase = phase,
            outcome = progress.sessionOutcome,
            runnerUnavailableReason = unavailableReason,
            profileName = profileName,
            projectName = projectName,
            projectVersion = projectVersion,
            backend = backend,
            effectiveRunMode = runMode,
            privilegedState = privilegedState,
            executionId = executionId,
            startedAtMs = startedAtMs,
            endedAtMs = endedAtMs,
            elapsedMs = elapsedMs,
            queue = queue,
            currentTaskProgress = progress.currentTaskProgress,
            tasks = tasks,
            display = displaySummary,
            liveFps = liveFps,
            primaryFailure = primaryFailure,
            diagnosticsDegraded = progress.diagnosticsHealth.degraded,
            lastRunSummary = lastRunSummary,
            fishing = fishing,
        )
    }

    private fun resolvePhase(
        progress: AuthoritativeRunSnapshot,
        runner: RunnerState,
    ): SessionLifecyclePhase = when (runner.phase) {
        RunnerPhase.Preparing -> SessionLifecyclePhase.PREPARING
        RunnerPhase.Running -> SessionLifecyclePhase.RUNNING
        RunnerPhase.Stopping -> SessionLifecyclePhase.STOPPING
        RunnerPhase.Idle, is RunnerPhase.Unavailable -> when (progress.sessionPhase) {
            SessionLifecyclePhase.ENDED -> SessionLifecyclePhase.ENDED
            else -> SessionLifecyclePhase.IDLE
        }
    }

    private fun buildQueueSummary(
        progress: AuthoritativeRunSnapshot,
        runner: RunnerState,
    ): QqBotStatusSnapshot.QueueSummaryView {
        val qs = progress.queueSummary
        if (qs.planned > 0 || progress.tasks.isNotEmpty()) {
            val totalRetries = progress.tasks.sumOf { it.retryCount.coerceAtLeast(0) }
            return QqBotStatusSnapshot.QueueSummaryView(
                planned = qs.planned,
                settledCount = qs.settledCount,
                settledPermille = qs.settledPermille(),
                succeeded = qs.succeeded,
                failed = qs.failed,
                blocked = qs.blocked,
                skipped = qs.skipped,
                cancelled = qs.cancelled,
                totalRetries = totalRetries,
                currentTaskOneBasedIndex = qs.currentTaskOneBasedIndex,
                currentTaskLabel = qs.currentTaskLabel ?: qs.currentTaskName,
                currentTaskAttempt = qs.currentTaskAttempt,
            )
        }
        val active = runner.activeExecution ?: return QqBotStatusSnapshot.QueueSummaryView()
        val total = active.totalTaskCount.coerceAtLeast(0)
        val settled = active.taskResults.size.coerceIn(0, total)
        val permille = if (total > 0) ((settled * 1_000L) / total).toInt() else null
        var succeeded = 0
        var failed = 0
        var blocked = 0
        var skipped = 0
        var cancelled = 0
        var retries = 0
        for (res in active.taskResults) {
            retries += (res.taskAttempt - 1).coerceAtLeast(0)
            when (res.outcome) {
                com.aliothmoon.maafw.runner.TaskOutcome.SUCCEEDED -> succeeded++
                com.aliothmoon.maafw.runner.TaskOutcome.BLOCKED -> blocked++
                com.aliothmoon.maafw.runner.TaskOutcome.SKIPPED -> skipped++
                com.aliothmoon.maafw.runner.TaskOutcome.CANCELLED -> cancelled++
                else -> failed++
            }
        }
        val currentIdx = if (active.currentTaskName != null && total > 0) {
            (settled + 1).coerceAtMost(total)
        } else {
            null
        }
        return QqBotStatusSnapshot.QueueSummaryView(
            planned = total,
            settledCount = settled,
            settledPermille = permille,
            succeeded = succeeded,
            failed = failed,
            blocked = blocked,
            skipped = skipped,
            cancelled = cancelled,
            totalRetries = retries,
            currentTaskOneBasedIndex = currentIdx,
            currentTaskLabel = active.currentTaskLabel,
            currentTaskAttempt = 1,
        )
    }

    private fun buildTaskItems(
        progress: AuthoritativeRunSnapshot,
        runner: RunnerState,
    ): List<QqBotStatusSnapshot.TaskItemView> {
        if (progress.tasks.isNotEmpty()) {
            return progress.tasks.map { t ->
                QqBotStatusSnapshot.TaskItemView(
                    planIndexOneBased = t.planIndexOneBased,
                    label = t.label.ifBlank { t.taskName },
                    status = t.status,
                    retryCount = t.retryCount.coerceAtLeast(0),
                    durationMs = t.durationMs ?: t.elapsedMs,
                    errorCode = t.errorCode,
                )
            }
        }
        val active = runner.activeExecution ?: return emptyList()
        return active.taskResults.mapIndexed { idx, res ->
            val status = when (res.outcome) {
                com.aliothmoon.maafw.runner.TaskOutcome.SUCCEEDED -> TaskLifecycleStatus.SUCCEEDED
                com.aliothmoon.maafw.runner.TaskOutcome.BLOCKED -> TaskLifecycleStatus.BLOCKED
                com.aliothmoon.maafw.runner.TaskOutcome.SKIPPED -> TaskLifecycleStatus.SKIPPED
                com.aliothmoon.maafw.runner.TaskOutcome.CANCELLED -> TaskLifecycleStatus.CANCELLED
                else -> TaskLifecycleStatus.FAILED
            }
            QqBotStatusSnapshot.TaskItemView(
                planIndexOneBased = idx + 1,
                label = active.labelFor(res.taskInstanceId, res.taskName) ?: res.taskName,
                status = status,
                retryCount = (res.taskAttempt - 1).coerceAtLeast(0),
                errorCode = res.errorCode,
            )
        }
    }

    private fun RunDiagnosticReport.toLastRunSummary(): QqBotStatusSnapshot.LastRunSummaryView {
        var ok = 0
        var failed = 0
        var skipped = 0
        var blocked = 0
        var cancelled = 0
        var retries = 0
        for (t in tasks) {
            retries += (t.retryCount ?: ((t.taskAttempt ?: 1) - 1)).coerceAtLeast(0)
            when (t.status) {
                RunTaskDiagnostic.STATUS_OK -> ok++
                RunTaskDiagnostic.STATUS_SKIPPED -> skipped++
                RunTaskDiagnostic.STATUS_BLOCKED -> blocked++
                RunTaskDiagnostic.STATUS_CANCELLED -> cancelled++
                RunTaskDiagnostic.STATUS_FAILED -> failed++
            }
        }
        return QqBotStatusSnapshot.LastRunSummaryView(
            runId = runId,
            startedAtMs = startedAtMs,
            durationMs = durationMs.coerceAtLeast(0L),
            outcome = outcome,
            totalTasks = tasks.size,
            succeeded = ok,
            failed = failed,
            skipped = skipped,
            blocked = blocked,
            cancelled = cancelled,
            totalRetries = retries,
            primaryErrorCode = primaryErrorCode?.takeIf(String::isNotBlank),
            fpsAvg = fpsAvg.takeIf { it.isFinite() && it > 0.0 },
        )
    }

    private fun buildFishingOverview(
        ledger: FishingLedgerSnapshot,
        nowMs: Long,
    ): QqBotStatusSnapshot.FishingOverviewView? {
        if (ledger.totalSessions <= 0 && ledger.totalCatches <= 0 && ledger.days.isEmpty()) return null
        val todayKey = serverGameDayKey(nowMs, zoneId)
        val todaySummary = ledger.days[todayKey]?.takeIf { it.sessions.isNotEmpty() || it.catches > 0 }
        val todayView = todaySummary?.let { d ->
            QqBotStatusSnapshot.FishingDayView(
                dayKey = d.dayKey,
                sessions = d.sessions.size,
                casts = d.casts,
                catches = d.catches,
                catchRatePct = d.catchRatePct,
                estimatedCatchesPerHour = d.estimatedCatchesPerHour,
                goldCount = d.goldRarityCatches,
                purpleCount = d.purpleRarityCatches,
                normalCount = d.normalRarityCatches,
                radiantCount = d.radiantCatches,
            )
        }
        val totalView = if (ledger.totalSessions > 0 || ledger.totalCatches > 0) {
            QqBotStatusSnapshot.FishingTotalView(
                activeDays = ledger.activeDays,
                totalSessions = ledger.totalSessions,
                totalCatches = ledger.totalCatches,
                radiantCount = ledger.radiantCatches,
            )
        } else {
            null
        }
        val latestInterrupt = ledger.allSessions
            .maxWithOrNull(compareBy<FishingSessionRecord> { it.updatedAtMs }.thenBy { it.startedAtMs })
            ?.interruptReason
            ?.takeIf(String::isNotBlank)
        if (todayView == null && totalView == null) return null
        return QqBotStatusSnapshot.FishingOverviewView(
            today = todayView,
            total = totalView,
            latestStopReason = latestInterrupt,
        )
    }

    companion object {
        private val VD_QUERY_TIMEOUT = 1_200.milliseconds

        /** 生产 DI 工厂：绑定全部进程级只读数据源，绝不触发任何联网或写副作用。 */
        fun create(
            progressAggregator: RunProgressAggregator,
            runnerPort: RunnerPort,
            servicePort: PrivilegedServicePort,
            configurationStore: UserConfigurationStore,
            projectRepository: ProjectRepository,
            appSettingsManager: AppSettingsManager,
            profitEstimator: ((List<FishingSessionRecord>) -> NotificationReport.ProfitEstimate?)? = null,
        ): QqBotStatusSnapshotProvider = QqBotStatusSnapshotProvider(
            progressSnapshotProvider = { progressAggregator.snapshot.value },
            runnerStateProvider = { runnerPort.state.value },
            liveMetricsProvider = { LiveRunMetricsBus.state.value },
            fishingLedgerProvider = { FishingStatsBus.state.value },
            backendProvider = { appSettingsManager.startupBackend.value },
            effectiveRunModeProvider = {
                EffectiveRunModeResolver.resolve(
                    requested = appSettingsManager.runMode.value,
                    backend = appSettingsManager.startupBackend.value,
                    foregroundAllowed = BuildConfig.MAFW_FOREGROUND_ALLOWED,
                )
            },
            privilegedStateProvider = { servicePort.serviceState.value },
            virtualDisplayInfoProvider = {
                val rawJson = servicePort.callWithTimeout(VD_QUERY_TIMEOUT) { it.virtualDisplayInfo }
                parseVirtualDisplayInfoJson(rawJson)
            },
            activeProfileNameProvider = {
                val cfg = configurationStore.data.firstOrNull() ?: return@QqBotStatusSnapshotProvider null
                cfg.configuration(cfg.activeConfigurationId)?.name?.takeIf(String::isNotBlank)
            },
            projectInfoProvider = {
                when (val s = projectRepository.state.value) {
                    is ProjectState.Ready -> s.definition.name to s.definition.version
                    else -> null to null
                }
            },
            latestDiagnosticReportProvider = {
                withContext(MaaDispatchers.IO) {
                    RunDiagnosticsStore.defaultOrNull()?.latestReport()
                }
            },
            profitEstimator = profitEstimator,
        )

        internal fun resolveFishingInterruptReason(
            raw: String,
            renderText: ((UiText) -> String)?,
        ): String {
            val resId = com.aliothmoon.maafw.stats.EatDiagnostics.resolveLabelRes(raw)
                ?: when (raw.trim().lowercase(java.util.Locale.US)) {
                    FishingSessionRecord.REASON_NO_CATCH_TIMEOUT -> R.string.fishing_stats_interrupt_no_catch_timeout
                    FishingSessionRecord.REASON_COAST_SEARCH_FAILED -> R.string.fishing_stats_interrupt_coast_search_failed
                    FishingSessionRecord.REASON_VISIT_RECOVERY_FAILED -> R.string.fishing_stats_interrupt_visit_recovery_failed
                    FishingSessionRecord.REASON_NETWORK_FATAL -> R.string.fishing_stats_interrupt_network_fatal
                    FishingSessionRecord.REASON_BAG_FULL -> R.string.fishing_stats_interrupt_bag_full
                    FishingSessionRecord.REASON_STAMINA_EMPTY -> R.string.fishing_stats_interrupt_stamina_empty
                    FishingSessionRecord.REASON_HUD_LOST -> R.string.fishing_stats_interrupt_hud_lost
                    else -> null
                }
            return if (resId != null && renderText != null) {
                renderText(uiTextOf(resId))
            } else {
                NotificationTextSanitizer.sanitizeInline(raw, 80)
            }
        }

        internal fun parseVirtualDisplayInfoJson(rawJson: String?): QqBotStatusSnapshot.DisplayHealthView? {
            val text = rawJson?.trim()?.takeIf(String::isNotEmpty) ?: return null
            val obj = runCatching { qqBotJson.parseToJsonElement(text) as? JsonObject }.getOrNull() ?: return null
            val displayId = obj.readInt("displayId")?.takeIf { it > 0 } ?: return null
            val width = obj.readInt("width")?.takeIf { it > 0 }
            val height = obj.readInt("height")?.takeIf { it > 0 }
            val resolution = if (width != null && height != null) "${width}x${height}" else null
            return QqBotStatusSnapshot.DisplayHealthView(
                displayId = displayId,
                resolution = resolution,
            )
        }
    }
}
