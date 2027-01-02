package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSnapshot
import com.aliothmoon.maafw.log.SecretRedaction
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.FpsStats
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.SlidingFpsTracker
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.stats.FishingSessionRecord
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

/** 遥测授权状态的一次原子快照，仅在共享锁内捕获。 */
internal data class TelemetryConsentSnapshot(
    val active: ActiveTelemetry?,
    val consentGen: Long,
    val secondaryGen: Long,
    val secondaryConsentGrantedAtMs: Long,
    val workerParent: Job,
)

/**
 * 负责本地运行诊断收口、任务终结快照构建、权威快照对账缓存与异步脱敏持久化、
 * 通道 1 运行统计脱敏入队，以及失败与 Agent 退出事件（含涂黑截图门控与脱敏）的归档发送。
 *
 * 与 [TelemetryController] 共享同一把 [lock]，所有 `*Locked` 方法假定调用方已持有 [lock]，绝不引入二级锁。
 */
internal class TelemetryReportFinalizer(
    private val lock: Any,
    private val scope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher,
    private val settings: AppSettingsGateway,
    private val runtime: TelemetryRuntime,
    private val metricsAccumulator: LiveRunMetricsAccumulator,
    private val diagnosticsStoreProvider: () -> RunDiagnosticsStore?,
    private val maskedScreenshotProvider: suspend (TaskFailure) -> ByteArray?,
    private val secrets: suspend () -> Collection<String>,
    private val cachedSecretsProvider: () -> List<String>,
    private val clock: () -> Long,
    private val authoritativeSnapshotFlow: StateFlow<AuthoritativeRunSnapshot>?,
    private val backendProvider: () -> RemoteBackend,
    private val fishingSessionsProvider: (Long, Long) -> List<FishingSessionRecord>,
    private val resolveTaskGroup: (String) -> String,
    private val runsReporter: RunsTelemetryReporter?,
    private val consentSnapshotLocked: () -> TelemetryConsentSnapshot,
    private val knownPresetsProvider: () -> Set<String> = { emptySet() },
    private val deviceMetricsSampler: () -> DeviceRuntimeMetricsSnapshot? = { null },
    private val appLogDroppedProvider: () -> Long = { 0L },
    private val observedFpsProvider: suspend (executionId: String) -> Double? = { null },
    private val displayHealthProvider: suspend (executionId: String) -> DisplayHealthRawSnapshot? = { null },
) {
    private data class RunBoundaryBaseline(
        val startMetrics: DeviceRuntimeMetricsSnapshot? = null,
        val startMetricsSampled: Boolean = false,
        val startAppLogDropped: Long = 0L,
    )

    private val pendingPlans = mutableMapOf<String, RunPlan>()
    private val runBaselines = mutableMapOf<String, RunBoundaryBaseline>()
    private var localRun: LocalRunState? = null

    // 缓存最近已结束轮次的本地证据底稿与已落盘权威 revision，消除 TelemetryController 与 RunLogRecorder
    // 并发消费 ExecutionFinished 时的到达先后竞态。
    private val finishedLocalReports = LinkedHashMap<String, RunDiagnosticReport>()
    private val persistedSnapshotRevisions = mutableMapOf<String, Long>()
    private val reportPersistMutex = Mutex()
    private val displayHealthProbeInFlight = AtomicBoolean(false)

    fun beginRunLocked(
        executionId: String,
        plan: RunPlan,
        runTraceId: String?,
        runSpanId: String?,
    ): Boolean {
        pendingPlans[executionId] = plan
        val existing = localRun
        val shouldActivate = existing == null || existing.runId == executionId
        if (shouldActivate) {
            localRun = createLocalRunState(executionId, plan)
            metricsAccumulator.beginRun(executionId, clock(), traceId = runTraceId, spanId = runSpanId)
            if (executionId !in runBaselines) {
                runBaselines[executionId] = RunBoundaryBaseline(
                    startAppLogDropped = readAppLogDroppedSafe(),
                )
            }
        }
        return shouldActivate
    }

    fun needsStartMetricsSampleLocked(executionId: String): Boolean =
        runBaselines[executionId]?.startMetricsSampled == false

    fun needsLazyStartSampleLocked(executionId: String): Boolean =
        localRun == null &&
            executionId !in finishedLocalReports &&
            executionId !in runBaselines

    fun isActiveRunLocked(executionId: String): Boolean =
        localRun?.runId == executionId

    /** 当轮结束时常规 FPS 样本为空才按需触发一次锁外显示帧率兜底采样，避免多余 IPC 开销。 */
    fun needsObservedFpsFallbackLocked(executionId: String): Boolean =
        localRun?.runId == executionId && !metricsAccumulator.snapshot().fps.hasSamples

    /** 在锁外按需切 IO 线程单次查询显示观测 FPS，非法或非正值返回 null，严禁吞掉取消异常。 */
    suspend fun sampleObservedFpsSafe(executionId: String): Double? = try {
        withContext(ioDispatcher) {
            observedFpsProvider(executionId)
        }?.takeIf { it.isFinite() && it > 0.0 && it <= SlidingFpsTracker.MAX_VALID_FPS }
    } catch (e: CancellationException) {
        throw e
    } catch (t: Throwable) {
        Timber.w(t, "[telemetry] failed to sample observed display fps for %s", executionId)
        null
    }

    /** 在锁外按需单次采样设备运行态指标，异常降级为 null，严禁吞掉取消异常。 */
    fun sampleDeviceMetricsSafe(): DeviceRuntimeMetricsSnapshot? = try {
        deviceMetricsSampler()
    } catch (e: CancellationException) {
        throw e
    } catch (t: Throwable) {
        Timber.w(t, "[telemetry] failed to sample device runtime metrics")
        null
    }

    fun recordStartMetricsLocked(executionId: String, metrics: DeviceRuntimeMetricsSnapshot?) {
        val existing = runBaselines[executionId] ?: return
        if (!existing.startMetricsSampled) {
            runBaselines[executionId] = existing.copy(
                startMetrics = metrics,
                startMetricsSampled = true,
            )
        }
    }

    /**
     * 在锁外按需于 IO 线程单飞（single-flight）探测本轮显示与触控恢复快照，并由 [CompletableDeferred] 配合
     * [withTimeoutOrNull] 实现真实非阻塞短超时：即使底层同步 Binder IPC 卡顿也能按时返回 `null` 不阻塞主事件循环，
     * 且单飞门控确保卡死期间绝不堆积线程池；取消异常始终透传。
     */
    suspend fun sampleDisplayHealthSafe(
        executionId: String,
        timeoutMs: Long = DISPLAY_HEALTH_SAMPLE_TIMEOUT_MS,
    ): DisplayHealthRawSnapshot? {
        if (!displayHealthProbeInFlight.compareAndSet(false, true)) {
            return null
        }
        val deferred = CompletableDeferred<DisplayHealthRawSnapshot?>()
        val probeJob = scope.launch(ioDispatcher) {
            try {
                deferred.complete(displayHealthProvider(executionId))
            } catch (e: CancellationException) {
                deferred.completeExceptionally(e)
                throw e
            } catch (t: Throwable) {
                Timber.w(t, "[telemetry] failed to sample display health for %s", executionId)
                deferred.complete(null)
            } finally {
                displayHealthProbeInFlight.set(false)
            }
        }
        return try {
            val result = withTimeoutOrNull(timeoutMs.coerceAtLeast(1L)) {
                deferred.await()
            }
            if (result == null && !deferred.isCompleted) {
                probeJob.cancel()
            }
            result
        } catch (e: CancellationException) {
            probeJob.cancel()
            throw e
        }
    }

    /** 仅在尚未收到事件驱动快照时回填 `begin()` 异步初始快照，防止晚到旧快照覆写较新的任务结束快照。 */
    fun updateInitialDisplayHealthLocked(executionId: String, snapshot: DisplayHealthRawSnapshot?) {
        if (snapshot == null) return
        val run = localRun?.takeIf { it.runId == executionId } ?: return
        if (!run.displayHealthUpdatedByEvent && run.cachedDisplayHealth == null) {
            run.cachedDisplayHealth = snapshot
        }
    }

    fun updateRunTagsLocked(executionId: String, tags: Map<String, String>) {
        localRun?.takeIf { it.runId == executionId }?.cachedRunTags = tags
    }

    fun forgetRunLocked(executionId: String) {
        pendingPlans.remove(executionId)
        runBaselines.remove(executionId)
        if (localRun?.runId == executionId) localRun = null
    }

    fun buildCurrentRunTelemetryMetricsLocked(): RunTelemetryMetrics {
        val snap = metricsAccumulator.snapshot()
        val run = localRun
        val activeTask = run?.activeTask
        val fallbackBackend = PetitAgentEnv.backendModeValue(backendProvider())
        val fallbackDisplayMode = PetitAgentEnv.displayModeValue(settings.runMode.value, backendProvider())
        val effectiveRunMode = EffectiveRunModeResolver.resolve(settings.runMode.value, backendProvider())
        val fallbackResolution = TelemetryRunTags.resolveResolutionTag(
            effectiveRunMode,
            settings.resolutionPreset.value,
        ) ?: "unknown"
        return RunTelemetryMetrics(
            fpsAvg = snap.fps.avg,
            fpsP50 = snap.fps.p50,
            fpsP95 = snap.fps.p95,
            fpsSamples = snap.fps.sampleCount,
            backend = run?.backend?.takeIf(String::isNotBlank) ?: fallbackBackend,
            displayMode = run?.displayMode?.takeIf(String::isNotBlank) ?: fallbackDisplayMode,
            resolution = run?.cachedRunTags?.get("resolution")?.takeIf(String::isNotBlank)
                ?: run?.resolution
                ?: fallbackResolution,
            safeInsets = run?.safeInsets ?: "0,0,0,0",
            inferenceEp = RunsTelemetryReporter.normalizeInferenceEp(
                run?.inferenceEp ?: settings.aiInferenceEp.value.wire,
            ),
            taskGroup = activeTask?.group.orEmpty(),
            stepCount = maxOf(snap.stepCount, activeTask?.stepCount ?: 0),
            errorCode = activeTask?.errorCode ?: snap.errorCode,
            phase = snap.phase,
            counters = snap.counters,
            matchScores = snap.matchScores,
        )
    }

    fun recordLocalDiagnosticsLocked(
        envelope: RunnerEventEnvelope,
        sampledStartMetrics: DeviceRuntimeMetricsSnapshot? = null,
        sampledEndMetrics: DeviceRuntimeMetricsSnapshot? = null,
        sampledObservedFps: Double? = null,
        sampledDisplayHealth: DisplayHealthRawSnapshot? = null,
    ): DiagnosticsOutcome {
        val event = envelope.event
        when (event) {
            is RunnerEvent.Progress -> {
                if (localRun?.runId?.let { it != envelope.executionId } == true || envelope.executionId in finishedLocalReports) {
                    return DiagnosticsOutcome()
                }
                val run = ensureLocalRunLocked(envelope.executionId, sampledStartMetrics)
                if (event.completed < run.lastIndex || (event.completed == run.lastIndex && event.taskAttempt <= run.lastAttempt)) {
                    return DiagnosticsOutcome()
                }
                run.lastIndex = event.completed
                run.lastAttempt = event.taskAttempt
                val superseded = run.activeTask?.let { prev ->
                    val diag = finalizeLocalTask(prev, RunTaskDiagnostic.STATUS_CANCELLED)
                    run.completedTasks += diag
                    buildFinalizedTaskSnapshot(
                        run = run,
                        task = prev,
                        diagnostic = diag,
                        outcome = TelemetryController.OUTCOME_STOPPED,
                        stopReason = "superseded",
                    )
                }
                val label = envelope.taskLabel?.takeIf(String::isNotBlank) ?: event.taskName
                run.activeTask = LocalTaskState(
                    index = event.completed,
                    taskId = event.taskName,
                    instanceId = event.taskInstanceId,
                    attempt = event.taskAttempt,
                    label = label,
                    group = resolveTaskGroup(event.taskName),
                    startedAtMs = clock(),
                )
                metricsAccumulator.onTaskStarted(event.taskName, label)
                TelemetryStdoutRouter.appendLogLine(
                    run.recentLogs,
                    "START ${event.taskName} (${event.completed + 1}/${event.total})",
                    TelemetryController.MAX_RECENT_LOGS,
                )
                return DiagnosticsOutcome(finalizedTasks = listOfNotNull(superseded))
            }

            is RunnerEvent.AgentOutput -> {
                val run = localRun?.takeIf { it.runId == envelope.executionId }
                if (run == null) {
                    // 启动早期（beginRunLocked 之前或准备期）到达的 Agent 输出同样记录至进程级诊断缓冲，防止丢失 ort=/ModelRegistry 启动头
                    AgentDiagTailBus.record(envelope.executionId, event.line, event.fromStderr)
                    return DiagnosticsOutcome()
                }
                TelemetryStdoutRouter.routeAgentOutput(run, event, metricsAccumulator)
            }

            is RunnerEvent.Callback -> {
                localRun?.takeIf { it.runId == envelope.executionId }?.let { run ->
                    TelemetryStdoutRouter.routeCallback(run, event.message, event.details, metricsAccumulator)
                }
            }

            is RunnerEvent.Focus -> {
                localRun?.takeIf { it.runId == envelope.executionId }?.let { run ->
                    TelemetryStdoutRouter.routeCallback(run, event.focus.message, event.details, metricsAccumulator)
                }
            }

            is RunnerEvent.TaskFinished -> {
                val run = localRun?.takeIf { it.runId == envelope.executionId }
                val activeTask = run?.activeTask?.takeIf {
                    !event.late && it.index == event.index && it.instanceId == event.taskInstanceId &&
                        it.attempt == event.taskAttempt
                }
                if (run != null && activeTask != null) {
                    if (sampledDisplayHealth != null) {
                        run.cachedDisplayHealth = sampledDisplayHealth
                        run.displayHealthUpdatedByEvent = true
                    }
                    return finalizeTaskFinishedLocked(run, activeTask, event)
                }
            }

            is RunnerEvent.AgentExited -> {
                if (localRun?.runId?.let { it != envelope.executionId } == true || envelope.executionId in finishedLocalReports) {
                    return DiagnosticsOutcome()
                }
                val run = ensureLocalRunLocked(envelope.executionId, sampledStartMetrics)
                val cause = event.signal?.let { "signal=$it" } ?: "code=${event.exitCode}"
                TelemetryStdoutRouter.appendLogLine(
                    run.recentLogs,
                    "AGENT_EXITED ${event.label} ($cause)",
                    TelemetryController.MAX_RECENT_LOGS,
                )
                run.activeTask?.let { task ->
                    task.errorCode = task.errorCode ?: "AGENT_EXIT"
                    task.errorMessage = "Agent exited: ${event.label} ($cause)"
                }
            }

            is RunnerEvent.ExecutionFinished -> {
                pendingPlans.remove(envelope.executionId)
                val run = localRun?.takeIf { it.runId == envelope.executionId } ?: return DiagnosticsOutcome()
                if (sampledDisplayHealth != null) {
                    run.cachedDisplayHealth = sampledDisplayHealth
                    run.displayHealthUpdatedByEvent = true
                }
                val finalizedDangling = run.activeTask?.let { dangling ->
                    finalizeDanglingTaskLocked(run, dangling, event.result, sampledEndMetrics)
                }
                val report = snapshotLocalReportLocked(run, event.result, sampledEndMetrics, sampledObservedFps)
                localRun = null
                return DiagnosticsOutcome(
                    reportToPersist = report,
                    finalizedTasks = listOfNotNull(finalizedDangling),
                )
            }

            is RunnerEvent.Log -> {
                localRun?.takeIf { it.runId == envelope.executionId }?.let { run ->
                    TelemetryStdoutRouter.appendLogLine(
                        run.recentLogs,
                        event.message,
                        TelemetryController.MAX_RECENT_LOGS,
                    )
                }
            }

            else -> Unit
        }
        return DiagnosticsOutcome()
    }

    fun reconcileCachedFinishedReportLocked(snapshot: AuthoritativeRunSnapshot): RunDiagnosticReport? {
        if (snapshot.sessionPhase != SessionLifecyclePhase.ENDED) return null
        val runId = snapshot.executionId?.takeIf(String::isNotBlank) ?: return null
        val rawReport = finishedLocalReports[runId] ?: return null
        val prevRev = persistedSnapshotRevisions[runId]
        if (prevRev != null && prevRev >= snapshot.snapshotRevision) return null
        persistedSnapshotRevisions[runId] = snapshot.snapshotRevision
        return rawReport.reconciledWithAuthoritativeSnapshot(snapshot)
    }

    fun persistLocalReportAsync(report: RunDiagnosticReport) {
        val store = diagnosticsStoreProvider() ?: return
        scope.launch(ioDispatcher) {
            reportPersistMutex.withLock {
                val superseded = synchronized(lock) {
                    val latestRev = persistedSnapshotRevisions[report.runId]
                    val currentRev = report.snapshotRevision
                    latestRev != null && (currentRev == null || currentRev < latestRev)
                }
                if (superseded) return@withLock
                val dynamicSecrets = runCatching { SecretRedaction.redactable(secrets()) }.getOrDefault(emptyList())
                runCatching { store.saveReport(report, dynamicSecrets) }
                    .onFailure { Timber.w(it, "Failed to persist local run diagnostics for %s", report.runId) }
            }
        }
    }

    fun enqueueFinalizedTasks(tasks: List<FinalizedTaskSnapshot>) {
        val reporter = runsReporter ?: return
        val secretsSnapshot = cachedSecretsProvider()
        for (task in tasks) {
            if (synchronized(lock) { consentSnapshotLocked().active == null }) return
            val fishing = if (RunsTelemetryReporter.isFishingTask(task.taskId)) {
                val sessions = runCatching {
                    fishingSessionsProvider(task.startedAtMs, task.finishedAtMs)
                }.getOrDefault(emptyList())
                RunsTelemetryReporter.buildFishingStats(sessions, secretsSnapshot)
            } else {
                null
            }
            val item = RunItemDto(
                runId = RunsTelemetryReporter.buildTaskRunId(task.executionId, task.index, task.attempt),
                task = RunsTelemetryReporter.sanitizeTaskName(task.taskId),
                taskGroup = RunsTelemetryReporter.normalizeTaskGroup(task.group),
                preset = RunsTelemetryReporter.sanitizePresetName(task.preset, knownPresetsProvider()),
                outcome = RunsTelemetryReporter.normalizeOutcome(task.outcome),
                startedAtMs = task.startedAtMs,
                durationMs = task.durationMs.coerceAtLeast(0L),
                stepCount = task.stepCount.coerceAtLeast(0),
                stopReason = RunsTelemetryReporter.scrubField(task.stopReason, 64, secretsSnapshot) ?: "normal",
                errorCode = RunsTelemetryReporter.scrubField(task.errorCode, 64, secretsSnapshot),
                failedNode = RunsTelemetryReporter.scrubField(task.failureNode, 96, secretsSnapshot),
                failureStage = RunsTelemetryReporter.scrubField(task.failureStage, 64, secretsSnapshot),
                backend = task.backend.trim().lowercase(Locale.ROOT).take(32).ifEmpty { "unknown" },
                displayMode = task.displayMode.trim().lowercase(Locale.ROOT).take(32).ifEmpty { "unknown" },
                resolution = task.resolution.trim().lowercase(Locale.ROOT).take(32).ifEmpty { "unknown" },
                inferenceEp = RunsTelemetryReporter.normalizeInferenceEp(task.inferenceEp),
                fpsAvg = task.fps.avg.takeIf { task.fps.hasSamples },
                fpsP50 = task.fps.p50.takeIf { task.fps.hasSamples },
                fpsP95 = task.fps.p95.takeIf { task.fps.hasSamples },
                fpsSamples = task.fps.sampleCount.coerceAtLeast(0),
                fishing = fishing,
                displayHealth = RunsTelemetryReporter.buildDisplayHealth(task.displayHealth, secretsSnapshot),
                deviceHealth = resolveDeviceHealthForTask(task, secretsSnapshot),
                timingSummary = task.timingSummary?.let {
                    RunsTelemetryReporter.sanitizeTimingSummary(it, secretsSnapshot)
                },
            )
            reporter.enqueue(item)
        }
    }

    private fun resolveDeviceHealthForTask(
        task: FinalizedTaskSnapshot,
        secretsSnapshot: Collection<String>,
    ): DeviceHealthDto? {
        task.endDeviceMetrics?.let { endSnap ->
            RunsTelemetryReporter.buildDeviceHealth(endSnap, secretsSnapshot)?.let { return it }
        }
        val liveSnap = if (task.endDeviceMetrics == null) sampleDeviceMetricsSafe() else null
        return RunsTelemetryReporter.buildDeviceHealth(liveSnap, secretsSnapshot)
            ?: RunsTelemetryReporter.buildDeviceHealth(task.fallbackDeviceMetrics, secretsSnapshot)
    }

    fun sendFailure(report: FailureReport) {
        val current = synchronized(lock) { consentSnapshotLocked().active } ?: return
        val failure = report.failure
        val jpeg = if (current.attachMaskedScreenshot) report.maskedScreenshotJpeg else null
        val attached = jpeg != null && jpeg.isNotEmpty() && jpeg.size <= RunDiagnosticsStore.MAX_SCREENSHOT_BYTES
        val secretsSnapshot = cachedSecretsProvider()
        val event = TelemetryScrubber.scrubEvent(
            failure.toSentryEvent(report.appName).apply {
                setDiagnosticSummary(report.logs, maskedScreenshotAttached = attached)
            },
            secretsSnapshot,
        )
        report.logs?.let { logs ->
            val logContext = event.diagnosticLogContext(failure)
            logs.entries.asSequence()
                .flatMap { it.toRecords(logContext) }
                .forEach { record ->
                    runtime.captureLog(
                        level = record.level,
                        attributes = record.attributes,
                        body = TelemetryScrubber.scrubText(record.body, secretsSnapshot),
                    )
                }
        }
        val eventId = if (attached) {
            runtime.captureEventWithMaskedSnapshot(event, jpeg)
        } else {
            runtime.captureEvent(event)
        }
        if (TelemetryController.isAcceptedSentryEventId(eventId)) {
            Timber.i(
                "[telemetry] task failure event_id=%s run_id=%s task=%s masked_shot=%s",
                eventId,
                failure.runId,
                failure.task,
                attached,
            )
        } else {
            Timber.w(
                "[telemetry] task failure dropped or empty event_id run_id=%s task=%s masked_shot=%s",
                failure.runId,
                failure.task,
                attached,
            )
        }
    }

    private data class AgentExitSnapshotContext(
        val active: ActiveTelemetry,
        val consentGen: Long,
        val secondaryGen: Long,
        val runId: String,
        val startedAtMs: Long,
        val consentGrantedAtMs: Long,
        val workerParent: Job,
    )

    fun sendAgentExit(event: SentryEvent) {
        val (ctx, metrics) = synchronized(lock) {
            val consent = consentSnapshotLocked()
            val current = consent.active ?: return
            val tagRunId = event.getTag("run.id")?.trim().orEmpty()
            val matchedStartedAt = localRun?.takeIf { it.runId == tagRunId }?.startedAtMs ?: 0L
            val snapshotCtx = AgentExitSnapshotContext(
                active = current,
                consentGen = consent.consentGen,
                secondaryGen = consent.secondaryGen,
                runId = tagRunId,
                startedAtMs = matchedStartedAt,
                consentGrantedAtMs = consent.secondaryConsentGrantedAtMs,
                workerParent = consent.workerParent,
            )
            snapshotCtx to buildCurrentRunTelemetryMetricsLocked()
        }
        event.setRunMetricsContext(metrics)
        val scrubbed = TelemetryScrubber.scrubEvent(event, cachedSecretsProvider())
        // NET-04: 无有效同轮 runId、无有效运行起点或未在二次同意生效后产生时，直接降级纯文本，严禁传 0L 捞取旧图
        if (!ctx.active.attachMaskedScreenshot || ctx.runId.isBlank() || ctx.startedAtMs <= 0L || ctx.consentGrantedAtMs <= 0L) {
            scrubbed.setExtra("attachment.status", ATTACHMENT_STATUS_DISABLED)
            val eventId = runtime.captureEvent(scrubbed)
            if (TelemetryController.isAcceptedSentryEventId(eventId)) {
                Timber.i("[telemetry] agent exit event_id=%s %s", eventId, scrubbed.message?.formatted)
            } else {
                Timber.w("[telemetry] agent exit dropped or empty event_id %s", scrubbed.message?.formatted)
            }
            return
        }
        val syntheticFailure = TaskFailure(
            runId = ctx.runId,
            task = "agent_exit",
            taskId = null,
            startedAtMs = maxOf(ctx.startedAtMs, ctx.consentGrantedAtMs),
            durationMs = 0L,
            failedNodes = 0,
            root = null,
            terminal = null,
            options = emptyMap(),
            tags = emptyMap(),
            span = NoOpSpan.getInstance(),
        )
        scope.launch(ctx.workerParent + ioDispatcher) {
            val jpeg = runCatching { maskedScreenshotProvider(syntheticFailure) }.getOrNull()
                ?.takeIf { it.isNotEmpty() && it.size <= RunDiagnosticsStore.MAX_SCREENSHOT_BYTES }
            val (mainSameGen, secondarySameGen) = synchronized(lock) {
                val latest = consentSnapshotLocked()
                val act = latest.active
                val mainOk = act != null && latest.consentGen == ctx.consentGen
                val secOk = mainOk && act.attachMaskedScreenshot && latest.secondaryGen == ctx.secondaryGen
                mainOk to secOk
            }
            if (!mainSameGen) return@launch
            val attached = secondarySameGen && jpeg != null
            scrubbed.setExtra(
                "attachment.status",
                if (attached) ATTACHMENT_STATUS_MASKED_SNAPSHOT else ATTACHMENT_STATUS_DISABLED,
            )
            val eventId = if (attached) {
                runtime.captureEventWithMaskedSnapshot(scrubbed, jpeg)
            } else {
                runtime.captureEvent(scrubbed)
            }
            if (TelemetryController.isAcceptedSentryEventId(eventId)) {
                Timber.i("[telemetry] agent exit event_id=%s masked_shot=%s", eventId, attached)
            } else {
                Timber.w("[telemetry] agent exit dropped or empty event_id masked_shot=%s", attached)
            }
        }
    }

    private fun createLocalRunState(executionId: String, plan: RunPlan?): LocalRunState {
        val env = plan?.piEnv.orEmpty()
        val backendMode = backendProvider()
        val effectiveRunMode = EffectiveRunModeResolver.resolve(settings.runMode.value, backendMode)
        val initialResolution = TelemetryRunTags.resolveResolutionTag(
            effectiveRunMode,
            settings.resolutionPreset.value,
        ) ?: "unknown"
        return LocalRunState(
            runId = executionId,
            startedAtMs = clock(),
            backend = env[PetitAgentEnv.KEY_BACKEND_MODE]?.takeIf(String::isNotBlank)
                ?: PetitAgentEnv.backendModeValue(backendMode),
            displayMode = env[PetitAgentEnv.KEY_DISPLAY_MODE]?.takeIf(String::isNotBlank)
                ?: PetitAgentEnv.displayModeValue(settings.runMode.value, backendMode),
            resolution = initialResolution,
            safeInsets = env[PetitAgentEnv.KEY_SAFE_INSETS] ?: "0,0,0,0",
            inferenceEp = env[PetitAgentEnv.KEY_INFERENCE_EP]?.takeIf(String::isNotBlank)
                ?: settings.aiInferenceEp.value.wire,
            preset = RunsTelemetryReporter.sanitizePresetName(plan?.presetName, knownPresetsProvider()),
            traceId = TraceContext.sanitizeTraceId(plan?.traceId)
                ?: TraceContext.sanitizeTraceId(env[PetitAgentEnv.KEY_TRACE_ID]),
            spanId = TraceContext.sanitizeSpanId(plan?.spanId)
                ?: TraceContext.sanitizeSpanId(env[PetitAgentEnv.KEY_SPAN_ID]),
        )
    }

    private fun ensureLocalRunLocked(
        executionId: String,
        sampledStartMetrics: DeviceRuntimeMetricsSnapshot? = null,
    ): LocalRunState {
        val existing = localRun
        if (existing != null && existing.runId == executionId) return existing
        val plan = pendingPlans.remove(executionId)
        val created = createLocalRunState(executionId, plan)
        if (executionId !in runBaselines) {
            runBaselines[executionId] = RunBoundaryBaseline(
                startMetrics = sampledStartMetrics,
                startMetricsSampled = true,
                startAppLogDropped = readAppLogDroppedSafe(),
            )
        }
        if (metricsAccumulator.snapshot().runId != executionId) {
            metricsAccumulator.beginRun(executionId, clock(), traceId = created.traceId, spanId = created.spanId)
        }
        return created.also { localRun = it }
    }

    private fun finalizeTaskFinishedLocked(
        run: LocalRunState,
        activeTask: LocalTaskState,
        event: RunnerEvent.TaskFinished,
    ): DiagnosticsOutcome {
        event.errorCode?.takeIf(String::isNotBlank)?.let { code ->
            if (activeTask.errorCode == null) activeTask.errorCode = code
        }
        if (!event.success) {
            event.lastStage?.takeIf(String::isNotBlank)?.let { stage ->
                if (activeTask.failureStage == null) activeTask.failureStage = stage
            }
            event.message?.takeIf(String::isNotBlank)?.let { msg ->
                if (activeTask.errorMessage.isNullOrBlank()) activeTask.errorMessage = msg
            }
        }
        if (!event.late) {
            event.evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 }?.let { count ->
                activeTask.repeatCount = maxOf(activeTask.repeatCount ?: 0, count)
            }
        }
        val status = when {
            event.success -> RunTaskDiagnostic.STATUS_OK
            event.cancelled -> RunTaskDiagnostic.STATUS_CANCELLED
            else -> RunTaskDiagnostic.STATUS_FAILED
        }
        val metricsSnapshot = buildMetricsSnapshotForTask(run, activeTask, event.errorCode)
        val diagnostic = finalizeLocalTask(activeTask, status)
        val (outcome, stopReason) = resolveTaskFinishedOutcome(event, diagnostic.errorCode)
        val finalized = buildFinalizedTaskSnapshot(
            run = run,
            task = activeTask,
            diagnostic = diagnostic,
            outcome = outcome,
            stopReason = stopReason,
        )
        run.completedTasks += diagnostic
        run.activeTask = null
        TelemetryStdoutRouter.appendLogLine(
            run.recentLogs,
            "END ${activeTask.taskId}: $status",
            TelemetryController.MAX_RECENT_LOGS,
        )
        return DiagnosticsOutcome(
            finalizedTasks = listOf(finalized),
            metricsForTracer = metricsSnapshot,
        )
    }

    private fun finalizeDanglingTaskLocked(
        run: LocalRunState,
        dangling: LocalTaskState,
        result: ExecutionResult,
        sampledEndMetrics: DeviceRuntimeMetricsSnapshot?,
    ): FinalizedTaskSnapshot {
        val status = if (result is ExecutionResult.Cancelled) {
            RunTaskDiagnostic.STATUS_CANCELLED
        } else {
            RunTaskDiagnostic.STATUS_FAILED
        }
        result.errorCode?.takeIf(String::isNotBlank)?.let { code ->
            if (dangling.errorCode == null) dangling.errorCode = code
        }
        val diagnostic = finalizeLocalTask(dangling, status)
        val (outcome, stopReason) = resolveDanglingOutcome(result, diagnostic.errorCode)
        val snapshot = buildFinalizedTaskSnapshot(
            run = run,
            task = dangling,
            diagnostic = diagnostic,
            outcome = outcome,
            stopReason = stopReason,
            endDeviceMetrics = sampledEndMetrics,
        )
        run.completedTasks += diagnostic
        run.activeTask = null
        return snapshot
    }

    private fun buildMetricsSnapshotForTask(
        run: LocalRunState,
        task: LocalTaskState,
        eventErrorCode: String?,
    ): RunTelemetryMetrics {
        val snap = metricsAccumulator.snapshot()
        val taskFps = task.fpsTracker.snapshot().takeIf { it.hasSamples } ?: snap.fps
        return RunTelemetryMetrics(
            fpsAvg = taskFps.avg,
            fpsP50 = taskFps.p50,
            fpsP95 = taskFps.p95,
            fpsSamples = taskFps.sampleCount,
            backend = run.backend,
            displayMode = run.displayMode,
            resolution = run.cachedRunTags["resolution"]?.takeIf(String::isNotBlank) ?: run.resolution,
            safeInsets = run.safeInsets,
            inferenceEp = RunsTelemetryReporter.normalizeInferenceEp(run.inferenceEp),
            taskGroup = task.group,
            stepCount = maxOf(task.stepCount, snap.stepCount),
            errorCode = task.errorCode ?: eventErrorCode?.takeIf(String::isNotBlank) ?: snap.errorCode,
            phase = snap.phase,
            counters = snap.counters,
            matchScores = snap.matchScores,
        )
    }

    private fun buildFinalizedTaskSnapshot(
        run: LocalRunState,
        task: LocalTaskState,
        diagnostic: RunTaskDiagnostic,
        outcome: String,
        stopReason: String,
        endDeviceMetrics: DeviceRuntimeMetricsSnapshot? = null,
    ): FinalizedTaskSnapshot {
        val finishedAt = clock()
        val resolvedResolution = run.cachedRunTags["resolution"]?.takeIf(String::isNotBlank) ?: run.resolution
        return FinalizedTaskSnapshot(
            executionId = run.runId,
            index = task.index,
            attempt = task.attempt,
            taskId = task.taskId,
            group = task.group,
            startedAtMs = task.startedAtMs,
            finishedAtMs = finishedAt,
            durationMs = diagnostic.durationMs,
            stepCount = diagnostic.stepCount,
            outcome = outcome,
            stopReason = stopReason,
            errorCode = diagnostic.errorCode,
            failureNode = diagnostic.failureNode,
            failureStage = diagnostic.failureStage,
            backend = run.backend,
            displayMode = run.displayMode,
            resolution = resolvedResolution,
            fps = task.fpsTracker.snapshot(),
            timingSummary = task.opTimingAggregator.toSafeTelemetrySummary(dynamicSecrets = cachedSecretsProvider()),
            preset = run.preset,
            inferenceEp = RunsTelemetryReporter.normalizeInferenceEp(run.inferenceEp),
            displayHealth = run.cachedDisplayHealth,
            endDeviceMetrics = endDeviceMetrics,
            fallbackDeviceMetrics = runBaselines[run.runId]?.startMetrics,
        )
    }

    private fun resolveTaskFinishedOutcome(
        event: RunnerEvent.TaskFinished,
        errorCode: String?,
    ): Pair<String, String> {
        if (event.success) return TelemetryController.OUTCOME_COMPLETED to "normal"
        val normalizedCode = (event.errorCode ?: errorCode)?.trim()?.takeIf(String::isNotEmpty)
        val upperCode = normalizedCode?.uppercase(Locale.ROOT)
        if (event.cancelled) {
            if (upperCode != null && upperCode in TelemetryController.INTERRUPT_ERROR_CODES) {
                return TelemetryController.OUTCOME_INTERRUPTED to upperCode.lowercase(Locale.ROOT)
            }
            // 动态错误文本保留原始大小写交由 TelemetryScrubber 匹配动态密钥后再截断
            val reason = if (upperCode == RunErrorCode.TASK_CANCELLED) {
                "user_cancel"
            } else {
                normalizedCode ?: "user_cancel"
            }
            return TelemetryController.OUTCOME_STOPPED to reason
        }
        return TelemetryController.OUTCOME_FAILED to (normalizedCode ?: "task_failure")
    }

    private fun resolveDanglingOutcome(
        result: ExecutionResult,
        errorCode: String?,
    ): Pair<String, String> = when (result.stopOrigin) {
        StopOrigin.TIMEOUT -> TelemetryController.OUTCOME_INTERRUPTED to "timeout"
        StopOrigin.WATCHDOG -> TelemetryController.OUTCOME_INTERRUPTED to "watchdog"
        StopOrigin.DISPLAY_INVALID -> TelemetryController.OUTCOME_INTERRUPTED to "display_invalid"
        StopOrigin.REMOTE_GONE -> TelemetryController.OUTCOME_INTERRUPTED to "remote_gone"
        StopOrigin.USER_CANCEL -> TelemetryController.OUTCOME_STOPPED to "user_cancel"
        StopOrigin.NONE, StopOrigin.BUSINESS_FAILURE -> {
            if (result is ExecutionResult.Cancelled) {
                TelemetryController.OUTCOME_STOPPED to "user_cancel"
            } else {
                val reason = (result.errorCode ?: errorCode)?.trim()?.takeIf(String::isNotEmpty)
                    ?: "task_failure"
                TelemetryController.OUTCOME_FAILED to reason
            }
        }
    }

    private fun finalizeLocalTask(task: LocalTaskState, status: String): RunTaskDiagnostic {
        val snap = metricsAccumulator.snapshot()
        val timingSnap = task.opTimingAggregator.snapshot()
        return RunTaskDiagnostic(
            taskId = task.taskId,
            taskInstanceId = task.instanceId.ifBlank { null },
            taskAttempt = task.attempt,
            label = task.label,
            group = task.group,
            status = status,
            durationMs = (clock() - task.startedAtMs).coerceAtLeast(0L),
            stepCount = maxOf(task.stepCount, snap.stepCount),
            counters = snap.counters,
            routeTimingCounters = snap.routeTimingCounters,
            matchScores = snap.matchScores,
            errorCode = task.errorCode ?: if (status == RunTaskDiagnostic.STATUS_FAILED) snap.errorCode else null,
            errorMessage = task.errorMessage,
            failureNode = task.failureNode,
            failureStage = task.failureStage,
            repeatCount = task.repeatCount,
            opTimings = timingSnap.opTimings,
            modelTimings = timingSnap.modelTimings,
            slowRounds = timingSnap.slowRounds,
            fishingFunnel = timingSnap.fishingFunnel,
            totalRounds = timingSnap.totalRounds,
        )
    }

    private fun readAppLogDroppedSafe(): Long = try {
        appLogDroppedProvider().coerceAtLeast(0L)
    } catch (e: CancellationException) {
        throw e
    } catch (t: Throwable) {
        Timber.w(t, "[telemetry] failed to read app log dropped count")
        0L
    }

    private fun snapshotLocalReportLocked(
        run: LocalRunState,
        result: ExecutionResult,
        sampledEndMetrics: DeviceRuntimeMetricsSnapshot?,
        sampledObservedFps: Double?,
    ): RunDiagnosticReport {
        val snap = metricsAccumulator.snapshot()
        val effectiveFps = resolveEffectiveFps(snap.fps, sampledObservedFps)
        val baseline = runBaselines.remove(run.runId)
        val endAppLogDropped = readAppLogDroppedSafe()
        val appLogDroppedDelta = baseline?.let {
            (endAppLogDropped - it.startAppLogDropped).coerceAtLeast(0L)
        } ?: 0L
        val effectiveMetrics = sampledEndMetrics ?: baseline?.startMetrics
        val outcome = when (result) {
            is ExecutionResult.Completed -> RunDiagnosticReport.OUTCOME_OK
            is ExecutionResult.Cancelled -> RunDiagnosticReport.OUTCOME_CANCELLED
            is ExecutionResult.CompletedWithFailures,
            is ExecutionResult.Failed,
            -> RunDiagnosticReport.OUTCOME_FAILED
        }
        val rawReport = RunDiagnosticReport(
            runId = run.runId,
            startedAtMs = run.startedAtMs,
            durationMs = (clock() - run.startedAtMs).coerceAtLeast(0L),
            outcome = outcome,
            backend = run.backend,
            displayMode = run.displayMode,
            resolution = run.resolution,
            safeInsets = run.safeInsets,
            fpsAvg = effectiveFps.avg,
            fpsP50 = effectiveFps.p50,
            fpsP95 = effectiveFps.p95,
            tasks = run.completedTasks.toList(),
            recentLogs = run.recentLogs.toList(),
            stderrTail = run.stderrTail.toList(),
            agentDiagTail = AgentDiagTailBuffer.mergeStartupAndRunLines(
                startupHeaders = AgentDiagTailBus.snapshotStartupHeaders(),
                runLines = run.agentDiagTail.toList(),
                maxLines = AgentDiagTailBuffer.MAX_DIAG_LINES,
            ),
            inferenceEp = run.inferenceEp,
            modelEpNotes = snap.modelEpNotes,
            traceId = run.traceId,
            spanId = run.spanId,
            batteryPct = effectiveMetrics?.batteryPct,
            charging = effectiveMetrics?.charging,
            batteryTempC = effectiveMetrics?.batteryTempC?.takeIf { it.isFinite() },
            thermalStatus = effectiveMetrics?.thermalStatus?.takeIf(String::isNotBlank),
            availMemMb = effectiveMetrics?.availMemMb,
            lowMemory = effectiveMetrics?.lowMemory,
            appLogDropped = appLogDroppedDelta.takeIf { it > 0L },
        )
        cacheFinishedLocalReportLocked(rawReport)
        val auth = authoritativeSnapshotFlow?.value
        return if (auth != null &&
            auth.executionId == run.runId &&
            auth.sessionPhase == SessionLifecyclePhase.ENDED
        ) {
            persistedSnapshotRevisions[run.runId] = auth.snapshotRevision
            rawReport.reconciledWithAuthoritativeSnapshot(auth)
        } else {
            rawReport
        }
    }

    private fun cacheFinishedLocalReportLocked(report: RunDiagnosticReport) {
        finishedLocalReports[report.runId] = report
        while (finishedLocalReports.size > TelemetryController.MAX_CACHED_FINISHED_REPORTS) {
            val oldestKey = finishedLocalReports.entries.firstOrNull()?.key ?: break
            finishedLocalReports.remove(oldestKey)
            persistedSnapshotRevisions.remove(oldestKey)
        }
    }

    internal companion object {
        const val DISPLAY_HEALTH_SAMPLE_TIMEOUT_MS = 250L

        /** 常规 FPS 样本非空时原样采用；否则当显示实测 `observedFps` 有效且为正时回落为单点统计。 */
        internal fun resolveEffectiveFps(
            primary: FpsStats,
            fallbackObservedFps: Double?,
        ): FpsStats {
            if (primary.hasSamples) return primary
            val observed = fallbackObservedFps
                ?.takeIf { it.isFinite() && it > 0.0 && it <= SlidingFpsTracker.MAX_VALID_FPS }
                ?: return primary
            return FpsStats(
                current = observed,
                avg = observed,
                p50 = observed,
                p95 = observed,
                sampleCount = 1,
            )
        }
    }
}
