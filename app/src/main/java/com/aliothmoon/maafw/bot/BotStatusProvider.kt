package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.FishingReportSummaryCollector
import com.aliothmoon.maafw.notification.NotificationEventBridge
import com.aliothmoon.maafw.notification.NotificationReport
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
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ORDER
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import kotlinx.coroutines.flow.firstOrNull
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.intOrNull
import java.time.ZoneId
import kotlin.time.Duration.Companion.milliseconds

/**
 * `/状态` 跨平台权威运行快照只读聚合器（去渠道前缀，供全部 5 大 Bot 共用）。
 *
 * 严格遵循零伪造原则：
 * - 统一优先读取 [RunProgressAggregator] 与 [RunnerPort] 的真实运行状态；
 * - 接入 Phase U2 [LiveRunMetricsSnapshot] 与 [RunDiagnosticsStore.latestReport] 的 Top 操作耗时瓶颈摘要；
 * - 无样本时不伪造 0.0 FPS 或 0ms 瓶颈，无计划任务时不画假进度条，`BoundedWait`/`Unbounded` 严禁计算伪百分比；
 * - 仅在空闲且内存无活动执行时读取 [RunDiagnosticsStore.latestReport] 作为历史兜底；
 * - 绝不读取任何 PI password 字段或敏感凭据。
 */
class BotStatusProvider(
    private val progressSnapshotProvider: () -> AuthoritativeRunSnapshot,
    private val runnerStateProvider: () -> RunnerState,
    private val liveMetricsProvider: () -> LiveRunMetricsSnapshot = { LiveRunMetricsBus.state.value },
    private val fishingLedgerProvider: () -> FishingLedgerSnapshot = { FishingStatsBus.state.value },
    private val backendProvider: () -> RemoteBackend,
    private val effectiveRunModeProvider: () -> RunMode,
    private val privilegedStateProvider: () -> PrivilegedServiceState,
    private val virtualDisplayInfoProvider: suspend () -> BotStatusSnapshot.DisplayHealthView? = { null },
    private val activeProfileNameProvider: suspend () -> String? = { null },
    private val projectInfoProvider: () -> Pair<String?, String?> = { null to null },
    private val latestDiagnosticReportProvider: suspend () -> RunDiagnosticReport? = { null },
    private val profitEstimator: ((List<FishingSessionRecord>) -> NotificationReport.ProfitEstimate?)? = null,
    private val deviceBatteryProvider: () -> NotificationReport.DeviceBattery? = { null },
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
    ): BotFishingProgressSnapshot? {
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

        return BotFishingProgressSnapshot(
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
    fun captureFishingSummary(): BotFishingSummarySnapshot? {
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
        return BotFishingSummarySnapshot(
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

    /** 采集一份完整脱敏、零伪造的实时运行状态快照（含 Top 操作耗时瓶颈摘要）。 */
    suspend fun capture(): BotStatusSnapshot {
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
                BotStatusSnapshot.DisplayHealthView(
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
            BotStatusSnapshot.LiveFpsView(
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
            BotStatusSnapshot.FailureSummaryView(
                errorCode = f.errorCode,
                stage = f.stage,
                module = f.module,
                elapsedMs = f.elapsedMs,
            )
        }

        val liveBottlenecks = extractLiveBottlenecks(liveMetrics, limit = TOP_BOTTLENECK_LIMIT)
        val latestReport = if (phase == SessionLifecyclePhase.IDLE && executionId == null) {
            runCatching { latestDiagnosticReportProvider() }.getOrNull()
        } else {
            null
        }
        val lastRunSummary = latestReport?.toLastRunSummary()
        val effectiveBottlenecks = when {
            liveBottlenecks.isNotEmpty() -> liveBottlenecks
            lastRunSummary != null && lastRunSummary.topBottlenecks.isNotEmpty() -> lastRunSummary.topBottlenecks
            else -> emptyList()
        }

        val fishing = buildFishingOverview(fishingLedgerProvider(), nowMs)

        return BotStatusSnapshot(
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
            timingBottlenecks = effectiveBottlenecks,
            deviceBattery = runCatching { deviceBatteryProvider() }.getOrNull(),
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
    ): BotStatusSnapshot.QueueSummaryView {
        val qs = progress.queueSummary
        if (qs.planned > 0 || progress.tasks.isNotEmpty()) {
            val totalRetries = progress.tasks.sumOf { it.retryCount.coerceAtLeast(0) }
            return BotStatusSnapshot.QueueSummaryView(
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
        val active = runner.activeExecution ?: return BotStatusSnapshot.QueueSummaryView()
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
        return BotStatusSnapshot.QueueSummaryView(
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
    ): List<BotStatusSnapshot.TaskItemView> {
        if (progress.tasks.isNotEmpty()) {
            return progress.tasks.map { t ->
                BotStatusSnapshot.TaskItemView(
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
            BotStatusSnapshot.TaskItemView(
                planIndexOneBased = idx + 1,
                label = active.labelFor(res.taskInstanceId, res.taskName) ?: res.taskName,
                status = status,
                retryCount = (res.taskAttempt - 1).coerceAtLeast(0),
                errorCode = res.errorCode,
            )
        }
    }

    private fun RunDiagnosticReport.toLastRunSummary(): BotStatusSnapshot.LastRunSummaryView {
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
        return BotStatusSnapshot.LastRunSummaryView(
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
            topBottlenecks = extractHistoricalBottlenecks(this, limit = TOP_BOTTLENECK_LIMIT),
        )
    }

    private fun buildFishingOverview(
        ledger: FishingLedgerSnapshot,
        nowMs: Long,
    ): BotStatusSnapshot.FishingOverviewView? {
        if (ledger.totalSessions <= 0 && ledger.totalCatches <= 0 && ledger.days.isEmpty()) return null
        val todayKey = serverGameDayKey(nowMs, zoneId)
        val todaySummary = ledger.days[todayKey]?.takeIf { it.sessions.isNotEmpty() || it.catches > 0 }
        val todayView = todaySummary?.let { d ->
            BotStatusSnapshot.FishingDayView(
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
            BotStatusSnapshot.FishingTotalView(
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
        return BotStatusSnapshot.FishingOverviewView(
            today = todayView,
            total = totalView,
            latestStopReason = latestInterrupt,
        )
    }

    companion object {
        private val VD_QUERY_TIMEOUT = 1_200.milliseconds
        private const val TOP_BOTTLENECK_LIMIT = 3
        private val statusJson = Json {
            ignoreUnknownKeys = true
            isLenient = true
        }

        /** 生产 DI 工厂：绑定全部进程级只读数据源，绝不触发任何联网或写副作用。 */
        fun create(
            progressAggregator: RunProgressAggregator,
            runnerPort: RunnerPort,
            servicePort: PrivilegedServicePort,
            configurationStore: UserConfigurationStore,
            projectRepository: ProjectRepository,
            appSettingsManager: AppSettingsManager,
            profitEstimator: ((List<FishingSessionRecord>) -> NotificationReport.ProfitEstimate?)? = null,
            deviceBatteryProvider: () -> NotificationReport.DeviceBattery? = { null },
        ): BotStatusProvider = BotStatusProvider(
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
                val cfg = configurationStore.data.firstOrNull()
                cfg?.configuration(cfg.activeConfigurationId)?.name?.takeIf(String::isNotBlank)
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
            deviceBatteryProvider = deviceBatteryProvider,
        )

        /** 从实时 [LiveRunMetricsSnapshot] 提取 Top-N 耗时瓶颈（复用 Phase U3 排序口径）。 */
        internal fun extractLiveBottlenecks(
            snapshot: LiveRunMetricsSnapshot,
            limit: Int = TOP_BOTTLENECK_LIMIT,
        ): List<BotStatusSnapshot.TimingBottleneckView> =
            NotificationEventBridge.extractTopBottlenecks(snapshot, limit = limit).map { item ->
                BotStatusSnapshot.TimingBottleneckView(
                    category = item.category,
                    tag = item.tag,
                    count = item.count,
                    exclMs = item.exclMs,
                    avgMs = item.avgMs,
                    p95Ms = item.p95Ms,
                    fromHistoricalRun = false,
                )
            }

        /** 从历史 [RunDiagnosticReport] 的任务级 `opTimings` 聚合提取 Top-N 耗时瓶颈。 */
        internal fun extractHistoricalBottlenecks(
            report: RunDiagnosticReport,
            limit: Int = TOP_BOTTLENECK_LIMIT,
        ): List<BotStatusSnapshot.TimingBottleneckView> {
            val allEntries = report.tasks
                .flatMap { it.opTimings }
                .map { it.sanitized() }
                .filter { it.count > 0L || it.exclMs > 0.0 || it.totalMs > 0.0 }
            if (allEntries.isEmpty()) return emptyList()

            val merged = LinkedHashMap<Pair<String, String>, OpTimingEntry>()
            for (entry in allEntries) {
                val key = entry.cat to entry.tag
                val existing = merged[key]
                if (existing == null) {
                    merged[key] = entry
                } else {
                    val totalCount = existing.count + entry.count
                    val totalMs = existing.totalMs + entry.totalMs
                    val exclMs = existing.exclMs + entry.exclMs
                    merged[key] = existing.copy(
                        count = totalCount,
                        totalMs = totalMs,
                        exclMs = exclMs,
                        maxMs = maxOf(existing.maxMs, entry.maxMs),
                        avgMs = if (totalCount > 0L) totalMs / totalCount.toDouble() else 0.0,
                        p50Ms = maxOf(existing.p50Ms, entry.p50Ms),
                        p95Ms = maxOf(existing.p95Ms, entry.p95Ms),
                    )
                }
            }
            return merged.values
                .sortedWith(OP_TIMING_ORDER)
                .take(limit.coerceAtLeast(0))
                .map { entry ->
                    BotStatusSnapshot.TimingBottleneckView(
                        category = entry.cat,
                        tag = entry.tag,
                        count = entry.count,
                        exclMs = entry.exclMs,
                        avgMs = entry.avgMs,
                        p95Ms = entry.p95Ms,
                        fromHistoricalRun = true,
                    )
                }
        }

        internal fun resolveFishingInterruptReason(
            raw: String,
            renderText: ((UiText) -> String)?,
        ): String = FishingReportSummaryCollector.resolveInterruptReason(
            raw = raw,
            renderText = renderText,
        )

        internal fun parseVirtualDisplayInfoJson(rawJson: String?): BotStatusSnapshot.DisplayHealthView? {
            val text = rawJson?.trim()?.takeIf(String::isNotEmpty) ?: return null
            val obj = runCatching { statusJson.parseToJsonElement(text) as? JsonObject }.getOrNull() ?: return null
            val displayId = (obj["displayId"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 } ?: return null
            val width = (obj["width"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }
            val height = (obj["height"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }
            val resolution = if (width != null && height != null) "${width}x${height}" else null
            return BotStatusSnapshot.DisplayHealthView(
                displayId = displayId,
                resolution = resolution,
            )
        }
    }
}
