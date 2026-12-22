package com.aliothmoon.maafw.telemetry

import android.content.Context
import io.sentry.protocol.SentryId
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.dataset.DatasetCaptureBus
import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.log.SecretRedaction
import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.FpsStats
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.MODEL_INFERENCE_SUMMARY_EVENT
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.SlidingFpsTracker
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.consumeOpTimingPayload
import com.aliothmoon.maafw.runner.isModelEpMetricEvent
import com.aliothmoon.maafw.runner.isPetitMetricLine
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import com.aliothmoon.maafw.runner.parseStructuredAgentLine
import com.aliothmoon.maafw.runner.toModelTimingEntry
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.parseJsonObject
import com.aliothmoon.maafw.util.string
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_NAMES
import io.github.huanxin886.petitmeow.core.logging.OpTimingAggregator
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SafeTelemetryTimingSummary
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.serialization.json.JsonObject
import timber.log.Timber
import java.io.File
import java.util.Locale

/**
 * 可选匿名崩溃与失败诊断遥测控制器（Sentry Android / 兼容自建 GlitchTip），
 * 同时维护纯本地的 `<filesDir>/debug/runs/<run_id>/report.json` 离线结构化运行诊断快照。
 *
 * 安全不变量：
 * 1. `AndroidManifest.xml` 强制 `io.sentry.auto-init = false`；
 * 2. `settings.loaded == false`、`telemetryEnabled == false`（默认关闭）或无合法 HTTPS DSN 时，
 *    绝不调用 `SentryAndroid.init`、绝不读取设备标识、绝不发起任何网络请求；
 * 3. 用户关闭开关后立即取消排队中的诊断采集，执行 `Sentry.endSession()` + `Sentry.close()`；
 * 4. 二级优化开关 `telemetryAttachScreenshots`（「帮助我们优化……」，严格受主开关门控且默认关闭）：
 *    - 关闭态：零截图、零附件、零采集；
 *    - 开启态：允许运行期 6 类场景（stuck/fishing/fish/cast/turnaround/pier_bypass）在内存内经 `UidMasker` 涂黑
 *      右下角 UID、缩放（最长边 `<= 960px`）并阶梯高压缩（目标 `<= 112 KiB`）后逐帧轻量连续直传通道 3
 *      （`POST /ingest/v1/optimize-images`），同时允许失败事件附带最多 1 张 UID 涂黑 JPEG；
 *    - [M-01] 切换二级开关时仅动态切换采集/上传授权态，绝不关闭或重启主 Sentry SDK；
 *      关闭/撤回二级开关或主开关立即停止采集、取消在途上传并清理待传队列；
 * 5. `beforeSend` / `beforeBreadcrumb` / `beforeSendLog` 全出口走 [TelemetryScrubber] 本地脱敏。
 */
class TelemetryController internal constructor(
    private val projectState: StateFlow<ProjectState>,
    private val settings: AppSettingsGateway,
    private val runnerEvents: Flow<RunnerEventEnvelope>,
    private val scope: CoroutineScope,
    private val secrets: suspend () -> Collection<String>,
    private val runtime: TelemetryRuntime,
    private val logSources: () -> List<LogEvidenceSource>,
    private val crashDir: () -> File,
    private val collectRunTags: suspend () -> Map<String, String>,
    private val buildProjectVersion: String = BuildConfig.MAFW_PROJECT_VERSION,
    private val clientAppVersion: String = BuildConfig.MAFW_APP_VERSION,
    private val clientBuildType: String = BuildConfig.BUILD_TYPE,
    private val attachScreenshotsFlow: StateFlow<Boolean> = settings.telemetryAttachScreenshots,
    private val metricsAccumulator: LiveRunMetricsAccumulator = LiveRunMetricsAccumulator(),
    private val diagnosticsStoreProvider: () -> RunDiagnosticsStore? = { null },
    private val maskedScreenshotProvider: suspend (TaskFailure) -> ByteArray? = { null },
    private val clock: () -> Long = System::currentTimeMillis,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
    private val authoritativeSnapshotFlow: StateFlow<AuthoritativeRunSnapshot>? = null,
    private val trustedDomains: Set<String> = TelemetryPolicy.configuredTrustedDomains(),
    private val httpClient: HttpClientHelper? = null,
    private val backendProvider: () -> RemoteBackend = { RemoteBackend.SHIZUKU },
    private val anonIdProvider: () -> String = { "" },
    private val hardwareMetaProvider: () -> TelemetryHardware.HardwareMeta = { TelemetryHardware.collectMeta(null) },
    private val fishingSessionsProvider: (Long, Long) -> List<FishingSessionRecord> = { startMs, endMs ->
        FishingStatsBus.queryRunSessions(startMs, endMs)
    },
    private val ingestBaseUrlOverride: String? = null,
    private val runsRetryDelayMs: Long = RunsTelemetryReporter.DEFAULT_RETRY_DELAY_MS,
    private val optimizeMinSendIntervalMs: Long = OptimizeImageUploader.DEFAULT_MIN_SEND_INTERVAL_MS,
    private val optimizeRetryDelayMs: Long = OptimizeImageUploader.DEFAULT_RETRY_DELAY_MS,
) {
    /** 保持与 Koin `RunnerModule` 既有接线一致的公开构造函数，支持注入共享 [HttpClientHelper] 与权威快照源 */
    constructor(
        context: Context,
        projectRepository: ProjectRepository,
        settings: AppSettingsManager,
        runnerPort: RunnerPort,
        servicePort: PrivilegedServicePort,
        scope: CoroutineScope,
        secrets: suspend () -> Collection<String>,
        progressAggregator: RunProgressAggregator? = null,
        httpClient: HttpClientHelper? = null,
    ) : this(
        projectState = projectRepository.state,
        settings = settings,
        runnerEvents = runnerPort.events,
        scope = scope,
        secrets = secrets,
        runtime = SentryTelemetryRuntime(context.applicationContext),
        logSources = {
            LogEvidenceSource.of(
                logDir = AppPaths.LOG_DIR,
                piRoot = File(AppPaths.ROOT, AppFiles.PI_DIR),
                piLogInclude = BuildConfig.MAFW_PI_LOG_INCLUDE.toList(),
            )
        },
        crashDir = { File(AppPaths.LOG_DIR, AppFiles.CRASH_DIR) },
        collectRunTags = buildRunTagsCollector(context.applicationContext, settings, servicePort),
        attachScreenshotsFlow = settings.telemetryAttachScreenshots,
        metricsAccumulator = LiveRunMetricsBus.default,
        diagnosticsStoreProvider = { RunDiagnosticsStore.defaultOrNull() },
        maskedScreenshotProvider = { failure ->
            RunDiagnosticsStore.defaultOrNull()?.prepareLatestMaskedAttachment(
                logDir = AppPaths.LOG_DIR,
                piRoot = File(AppPaths.ROOT, AppFiles.PI_DIR),
                runId = failure.runId,
                minTimestampMs = failure.startedAtMs,
            )
        },
        authoritativeSnapshotFlow = progressAggregator?.snapshot,
        httpClient = httpClient,
        backendProvider = { settings.startupBackend.value },
        anonIdProvider = { TelemetryUserId.get(context.applicationContext) },
        hardwareMetaProvider = { TelemetryHardware.collectMeta(context.applicationContext) },
    )

    private val lock = Any()
    private var active: ActiveTelemetry? = null
    private var consentGeneration: Long = 0L
    private var secondaryConsentGeneration: Long = 0L
    private var secondaryConsentGrantedAtMs: Long = 0L
    private var agentExitSnapshotWorkers: Job = SupervisorJob()
    private var tracerMetricsOverride: RunTelemetryMetrics? = null

    private val runsReporter: RunsTelemetryReporter? = httpClient?.let { client ->
        RunsTelemetryReporter(
            scope = scope,
            ioDispatcher = ioDispatcher,
            transport = RunsTelemetryReporter.defaultHttpTransport(client),
            clientMetaProvider = { current ->
                RunsTelemetryReporter.buildClientMeta(
                    anonId = runCatching { anonIdProvider() }.getOrDefault(""),
                    appVersion = current.appVersion,
                    buildType = clientBuildType,
                    channel = RunsTelemetryReporter.resolveChannel(current.appVersion, current.updateChannel),
                    hardware = runCatching { hardwareMetaProvider() }.getOrElse { TelemetryHardware.collectMeta(null) },
                    dynamicSecrets = cachedSecrets,
                )
            },
            baseUrlOverride = ingestBaseUrlOverride,
            retryDelayMs = runsRetryDelayMs,
        )
    }

    private val optimizeImageUploader: OptimizeImageUploader? = httpClient?.let { client ->
        OptimizeImageUploader(
            scope = scope,
            ioDispatcher = ioDispatcher,
            transport = OptimizeImageUploader.defaultHttpTransport(client),
            anonIdProvider = anonIdProvider,
            secretsProvider = { cachedSecrets },
            baseUrlOverride = ingestBaseUrlOverride,
            minSendIntervalMs = optimizeMinSendIntervalMs,
            retryDelayMs = optimizeRetryDelayMs,
            clock = clock,
        )
    }

    init {
        // 运行期 6 类脱敏单图受主遥测 + 二级优化开关双重门控，内存涂黑压缩后逐帧直传独立通道 3
        DatasetCaptureBus.consentProvider = { synchronized(lock) { active?.attachMaskedScreenshot == true } }
        DatasetCaptureBus.frameUploader = ::enqueueOptimizeImage
        DatasetCaptureBus.onRevoke = { optimizeImageUploader?.deactivateAndClear() }
        DatasetCaptureBus.secretsProvider = ::loadAndCacheSecrets
    }

    /**
     * 通道 3：将单帧内存涂黑压缩图送入轻量连续直传队列（`POST /ingest/v1/optimize-images`）。
     * 主遥测或二级优化开关任一关闭时直接拒绝并返回 false，绝不触碰 `TelemetryUserId` 或网络。
     */
    internal fun enqueueOptimizeImage(frame: DatasetCaptureStore.CapturedFrame): Boolean {
        if (synchronized(lock) { active?.attachMaskedScreenshot != true }) return false
        return optimizeImageUploader?.enqueue(frame) ?: false
    }

    internal fun enqueueOptimizeImage(item: OptimizeImageItem): Boolean {
        if (synchronized(lock) { active?.attachMaskedScreenshot != true }) return false
        return optimizeImageUploader?.enqueue(item) ?: false
    }

    internal fun pendingOptimizeImagesCount(): Int = optimizeImageUploader?.pendingCount() ?: 0

    internal fun hasActiveOptimizeImageUpload(): Boolean = optimizeImageUploader?.hasActiveUpload() == true

    /** 供同步 `beforeSend` / `beforeBreadcrumb` / `beforeSendLog` 回调读取的动态密钥快照 */
    @Volatile
    private var cachedSecrets: List<String> = emptyList()

    private class LocalTaskState(
        val index: Int,
        val taskId: String,
        val instanceId: String,
        val attempt: Int,
        val label: String,
        val group: String,
        val startedAtMs: Long,
    ) {
        private var lastSequence = 0L

        fun accepts(runId: String, payload: ParsedMetricPayload): Boolean {
            val fields = payload.extras
            if (fields["event"]?.startsWith("route_") == true && payload.task != taskId) return false
            if (instanceId.isBlank()) return fields.keys.none { it.startsWith("metric_") }
            if (fields["metric_run"] != runId || fields["metric_instance"] != instanceId ||
                fields["metric_attempt"]?.toIntOrNull() != attempt
            ) return false
            val seq = fields["metric_seq"]?.toLongOrNull() ?: return false
            if (seq <= lastSequence) return false
            lastSequence = seq
            return true
        }

        fun acceptsOpTiming(runId: String, payload: ParsedMetricPayload): Boolean =
            OpTimingTelemetrySupport.acceptsOpTimingMetric(
                runId = runId,
                taskId = taskId,
                instanceId = instanceId,
                attempt = attempt,
                payload = payload,
                lastSequence = lastSequence,
                onAcceptedSequence = { lastSequence = it },
            )

        var stepCount: Int = 0
        var failureNode: String? = null
        var failureStage: String? = null
        var errorCode: String? = null
        var errorMessage: String? = null
        var repeatCount: Int? = null
        val fpsTracker = SlidingFpsTracker()
        val opTimingAggregator = OpTimingAggregator()
    }

    private class LocalRunState(
        val runId: String,
        val startedAtMs: Long,
        val backend: String,
        val displayMode: String,
        val resolution: String,
        val safeInsets: String,
        val inferenceEp: String,
        var traceId: String? = null,
        var spanId: String? = null,
    ) {
        var activeTask: LocalTaskState? = null
        var lastIndex = -1
        var lastAttempt = 0
        var cachedRunTags: Map<String, String> = emptyMap()
        val completedTasks = mutableListOf<RunTaskDiagnostic>()
        val recentLogs = ArrayDeque<String>()
        val stderrTail = ArrayDeque<String>()
    }

    private data class FinalizedTaskSnapshot(
        val executionId: String,
        val index: Int,
        val attempt: Int,
        val taskId: String,
        val group: String,
        val startedAtMs: Long,
        val finishedAtMs: Long,
        val durationMs: Long,
        val stepCount: Int,
        val outcome: String,
        val stopReason: String,
        val errorCode: String?,
        val failureNode: String?,
        val failureStage: String?,
        val backend: String,
        val displayMode: String,
        val resolution: String,
        val fps: FpsStats,
        val timingSummary: SafeTelemetryTimingSummary? = null,
    )

    private data class DiagnosticsOutcome(
        val reportToPersist: RunDiagnosticReport? = null,
        val finalizedTasks: List<FinalizedTaskSnapshot> = emptyList(),
        val metricsForTracer: RunTelemetryMetrics? = null,
    )

    private val pendingPlans = mutableMapOf<String, RunPlan>()
    private var localRun: LocalRunState? = null
    // 缓存最近已结束轮次的本地证据底稿与已落盘权威 revision，消除 TelemetryController 与 RunLogRecorder
    // 并发消费 ExecutionFinished 时的到达先后竞态。
    private val finishedLocalReports = LinkedHashMap<String, RunDiagnosticReport>()
    private val persistedSnapshotRevisions = mutableMapOf<String, Long>()
    private val reportPersistMutex = Mutex()

    private val tracer = RunTracer(
        startTransaction = { name, op ->
            val current = synchronized(lock) { active }
            if (current != null && current.tracing && current.tracesSampleRate > 0.0) {
                runtime.startTransaction(name, op)
            } else {
                NoOpSpan.getInstance()
            }
        },
        clock = clock,
        onTaskFailure = ::captureFailure,
        onBreadcrumb = { crumb ->
            if (synchronized(lock) { active != null }) {
                runtime.addBreadcrumb(TelemetryScrubber.scrubBreadcrumb(crumb, cachedSecrets))
            }
        },
        resolveTaskGroup = ::resolveTaskGroup,
        metricsProvider = ::buildCurrentRunTelemetryMetrics,
    )

    private val reporter = TaskFailureReporter(
        scope = scope,
        sources = logSources,
        secrets = ::loadAndCacheSecrets,
        send = ::sendFailure,
        screenshotProvider = { failure ->
            val (allowed, capturedSecGen, consentAt) = synchronized(lock) {
                Triple(
                    active?.attachMaskedScreenshot == true,
                    secondaryConsentGeneration,
                    secondaryConsentGrantedAtMs,
                )
            }
            // NET-04: 无匹配 runId、缺少有效起点或未在二级同意生效后产生时，直接降级纯文本
            if (!allowed || failure.runId.isBlank() || failure.startedAtMs <= 0L || consentAt <= 0L) {
                null
            } else {
                val bounded = failure.copy(startedAtMs = maxOf(failure.startedAtMs, consentAt))
                val bytes = maskedScreenshotProvider(bounded)
                val stillAuthorized = synchronized(lock) {
                    active?.attachMaskedScreenshot == true && secondaryConsentGeneration == capturedSecGen
                }
                if (stillAuthorized) bytes else null
            }
        },
    )

    private val agentExits = AgentExitReporter(
        scope = scope,
        crashDir = crashDir,
        secrets = ::loadAndCacheSecrets,
        send = ::sendAgentExit,
    )

    fun setup() {
        scope.launch {
            combine(
                projectState,
                settings.loaded,
                settings.telemetryEnabled,
                settings.updateChannel,
                attachScreenshotsFlow,
            ) { project, loaded, enabled, channel, attachScreenshots ->
                TelemetryPolicy.resolveActive(
                    project = project,
                    settingsLoaded = loaded,
                    enabled = enabled,
                    channel = channel,
                    buildProjectVersion = buildProjectVersion,
                    attachScreenshots = attachScreenshots,
                    trustedDomains = trustedDomains,
                )
            }.distinctUntilChanged().collect(::apply)
        }
        scope.launch {
            runnerEvents.collect { envelope ->
                var reportToPersist: RunDiagnosticReport? = null
                var finalizedForTelemetry: List<FinalizedTaskSnapshot> = emptyList()
                synchronized(lock) {
                    val diag = recordLocalDiagnostics(envelope)
                    reportToPersist = diag.reportToPersist

                    val telemetry = active ?: return@synchronized
                    when (val event = envelope.event) {
                        is RunnerEvent.Progress -> reporter.onTaskStarted()
                        is RunnerEvent.AgentOutput -> agentExits.onOutput(event)
                        is RunnerEvent.AgentExited ->
                            agentExits.report(event, envelope.executionId, envelope.taskLabel, telemetry.appName)
                        else -> Unit
                    }
                    // 在 recordLocalDiagnostics 置空 activeTask 之后，仍将刚终结任务的完整指标透传给 tracer，消除竞态
                    tracerMetricsOverride = diag.metricsForTracer
                    try {
                        tracer.onEvent(envelope.executionId, envelope.event)
                    } finally {
                        tracerMetricsOverride = null
                    }
                    if (runsReporter != null && diag.finalizedTasks.isNotEmpty()) {
                        finalizedForTelemetry = diag.finalizedTasks
                    }
                }
                if (finalizedForTelemetry.isNotEmpty()) {
                    enqueueFinalizedTasks(finalizedForTelemetry)
                }
                reportToPersist?.let { report ->
                    persistLocalReportAsync(report)
                }
            }
        }
        authoritativeSnapshotFlow?.let { snapshotFlow ->
            scope.launch {
                snapshotFlow.collect { snapshot ->
                    val reconciled = synchronized(lock) {
                        reconcileCachedFinishedReportLocked(snapshot)
                    }
                    reconciled?.let { persistLocalReportAsync(it) }
                }
            }
        }
    }

    /** 由 [TelemetryHook] 在任务投递前调用；若已有其他在跑会话尚未结束，仅暂存待激活，绝不覆写在跑会话状态（[H-06]）。 */
    fun begin(executionId: String, plan: RunPlan) {
        val runTraceId = TraceContext.sanitizeTraceId(plan.traceId)
            ?: TraceContext.sanitizeTraceId(plan.piEnv[PetitAgentEnv.KEY_TRACE_ID])
        val runSpanId = TraceContext.sanitizeSpanId(plan.spanId)
            ?: TraceContext.sanitizeSpanId(plan.piEnv[PetitAgentEnv.KEY_SPAN_ID])
        val (enabled, activated) = synchronized(lock) {
            pendingPlans[executionId] = plan
            tracer.begin(executionId, plan)
            val existing = localRun
            val shouldActivate = existing == null || existing.runId == executionId
            if (shouldActivate) {
                localRun = createLocalRunState(executionId, plan)
                metricsAccumulator.beginRun(executionId, clock(), traceId = runTraceId, spanId = runSpanId)
            }
            (active != null) to shouldActivate
        }
        if (enabled && activated) {
            scope.launch(ioDispatcher) {
                loadAndCacheSecrets()
                if (synchronized(lock) { active == null }) return@launch
                if (runTraceId != null) runtime.setTag("trace.id", runTraceId)
                if (runSpanId != null) runtime.setTag("span.id", runSpanId)
                val tags = runCatching { collectRunTags() }.getOrNull().orEmpty()
                if (tags.isNotEmpty()) {
                    synchronized(lock) {
                        localRun?.takeIf { it.runId == executionId }?.cachedRunTags = tags
                    }
                    tags.forEach { (key, value) -> runtime.setTag(key, value) }
                }
            }
        }
    }

    fun forget(executionId: String) = synchronized(lock) {
        pendingPlans.remove(executionId)
        if (localRun?.runId == executionId) localRun = null
        tracer.forget(executionId)
    }

    internal fun currentActive(): ActiveTelemetry? = synchronized(lock) { active }

    internal fun pendingRunsCount(): Int = runsReporter?.pendingCount() ?: 0

    internal fun hasActiveRunsFlush(): Boolean = runsReporter?.hasActiveFlush() == true

    private fun resolveTaskGroup(taskName: String): String {
        val ready = projectState.value as? ProjectState.Ready ?: return ""
        return ready.definition.tasks
            .firstOrNull { it.name == taskName }
            ?.groups
            ?.firstOrNull()
            .orEmpty()
    }

    private fun buildCurrentRunTelemetryMetrics(): RunTelemetryMetrics {
        tracerMetricsOverride?.let { return it }
        val snap = metricsAccumulator.snapshot()
        val run = localRun
        val activeTask = run?.activeTask
        val fallbackBackend = PetitAgentEnv.backendModeValue(backendProvider())
        val fallbackDisplayMode = PetitAgentEnv.displayModeValue(settings.runMode.value, backendProvider())
        return RunTelemetryMetrics(
            fpsAvg = snap.fps.avg,
            fpsP50 = snap.fps.p50,
            fpsP95 = snap.fps.p95,
            fpsSamples = snap.fps.sampleCount,
            backend = run?.backend?.takeIf(String::isNotBlank) ?: fallbackBackend,
            displayMode = run?.displayMode?.takeIf(String::isNotBlank) ?: fallbackDisplayMode,
            resolution = run?.resolution ?: settings.resolutionPreset.value.id,
            safeInsets = run?.safeInsets ?: "0,0,0,0",
            taskGroup = activeTask?.group.orEmpty(),
            stepCount = maxOf(snap.stepCount, activeTask?.stepCount ?: 0),
            errorCode = activeTask?.errorCode ?: snap.errorCode,
            phase = snap.phase,
            counters = snap.counters,
            matchScores = snap.matchScores,
        )
    }

    private fun createLocalRunState(executionId: String, plan: RunPlan?): LocalRunState {
        val env = plan?.piEnv.orEmpty()
        val backendMode = backendProvider()
        return LocalRunState(
            runId = executionId,
            startedAtMs = clock(),
            backend = env[PetitAgentEnv.KEY_BACKEND_MODE]?.takeIf(String::isNotBlank)
                ?: PetitAgentEnv.backendModeValue(backendMode),
            displayMode = env[PetitAgentEnv.KEY_DISPLAY_MODE]?.takeIf(String::isNotBlank)
                ?: PetitAgentEnv.displayModeValue(settings.runMode.value, backendMode),
            resolution = settings.resolutionPreset.value.id,
            safeInsets = env[PetitAgentEnv.KEY_SAFE_INSETS] ?: "0,0,0,0",
            inferenceEp = env[PetitAgentEnv.KEY_INFERENCE_EP]?.takeIf(String::isNotBlank)
                ?: settings.aiInferenceEp.value.wire,
            traceId = TraceContext.sanitizeTraceId(plan?.traceId)
                ?: TraceContext.sanitizeTraceId(env[PetitAgentEnv.KEY_TRACE_ID]),
            spanId = TraceContext.sanitizeSpanId(plan?.spanId)
                ?: TraceContext.sanitizeSpanId(env[PetitAgentEnv.KEY_SPAN_ID]),
        )
    }

    private fun ensureLocalRun(executionId: String): LocalRunState {
        val existing = localRun
        if (existing != null && existing.runId == executionId) return existing
        val plan = pendingPlans.remove(executionId)
        val created = createLocalRunState(executionId, plan)
        if (metricsAccumulator.snapshot().runId != executionId) {
            metricsAccumulator.beginRun(executionId, clock(), traceId = created.traceId, spanId = created.spanId)
        }
        return created.also { localRun = it }
    }

    private fun recordLocalDiagnostics(envelope: RunnerEventEnvelope): DiagnosticsOutcome {
        val event = envelope.event
        when (event) {
            is RunnerEvent.Progress -> {
                if (localRun?.runId?.let { it != envelope.executionId } == true || envelope.executionId in finishedLocalReports) {
                    return DiagnosticsOutcome()
                }
                val run = ensureLocalRun(envelope.executionId)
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
                        outcome = OUTCOME_STOPPED,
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
                appendLogLine(run.recentLogs, "START ${event.taskName} (${event.completed + 1}/${event.total})", MAX_RECENT_LOGS)
                return DiagnosticsOutcome(finalizedTasks = listOfNotNull(superseded))
            }

            is RunnerEvent.AgentOutput -> {
                if (localRun?.runId?.let { it != envelope.executionId } == true) return DiagnosticsOutcome()
                val run = localRun?.takeIf { it.runId == envelope.executionId } ?: return DiagnosticsOutcome()
                event.line.lineSequence().forEach { line ->
                    if (!event.fromStderr) {
                        if (isPetitMetricLine(line)) {
                            val payload = parsePetitMetricLine(line) ?: return@forEach
                            val eventName = payload.extras["event"]
                            if (eventName != null && eventName in OP_TIMING_EVENT_NAMES) {
                                if (run.traceId == null) {
                                    run.traceId = TraceContext.sanitizeTraceId(payload.extras["trace_id"])
                                }
                                if (run.spanId == null) {
                                    run.spanId = TraceContext.sanitizeSpanId(payload.extras["span_id"])
                                }
                                val owner = run.activeTask ?: return@forEach
                                if (!owner.acceptsOpTiming(run.runId, payload)) return@forEach
                                if (consumeOpTimingPayload(owner.opTimingAggregator, eventName, payload)) {
                                    metricsAccumulator.mergeMetric(payload)
                                }
                                return@forEach
                            }
                            if (eventName == MODEL_INFERENCE_SUMMARY_EVENT || isModelEpMetricEvent(payload)) {
                                val explicitRunId = payload.extras["executionId"]
                                    ?: payload.extras["execution_id"]
                                    ?: payload.extras["metric_run"]
                                if (!explicitRunId.isNullOrBlank() && explicitRunId != run.runId) {
                                    return@forEach
                                }
                                if (eventName == MODEL_INFERENCE_SUMMARY_EVENT) {
                                    val owner = run.activeTask
                                    if (owner != null) {
                                        if (!OpTimingTelemetrySupport.acceptsModelInferenceSummaryForTask(
                                                runId = run.runId,
                                                taskId = owner.taskId,
                                                instanceId = owner.instanceId,
                                                attempt = owner.attempt,
                                                payload = payload,
                                            )
                                        ) {
                                            return@forEach
                                        }
                                        payload.toModelTimingEntry()?.toSummary()
                                            ?.let(owner.opTimingAggregator::recordModelInferenceSummary)
                                    }
                                }
                                metricsAccumulator.mergeMetric(payload)
                                return@forEach
                            }
                            val owner = run.activeTask ?: return@forEach
                            if (!owner.accepts(run.runId, payload)) return@forEach
                            payload.fps?.let(owner.fpsTracker::record)
                            metricsAccumulator.mergeMetric(payload)
                            metricsAccumulator.snapshot().errorCode?.let { owner.errorCode = it }
                        } else {
                            parseStructuredAgentLine(line)?.let { parsed ->
                                appendLogLine(run.recentLogs, "[${parsed.kind.name}] ${parsed.text}", MAX_RECENT_LOGS)
                                if (parsed.kind == RunLogKind.Error) {
                                    run.activeTask?.errorMessage = parsed.text
                                }
                            }
                        }
                    } else if (line.isNotBlank()) {
                        appendLogLine(run.stderrTail, line, MAX_STDERR_LINES)
                    }
                }
            }

            is RunnerEvent.Callback -> {
                val run = localRun?.takeIf { it.runId == envelope.executionId }
                if (run != null) {
                    handleCallbackForLocalRun(run, event.message, event.details)
                }
            }

            is RunnerEvent.Focus -> {
                val run = localRun?.takeIf { it.runId == envelope.executionId }
                if (run != null) {
                    handleCallbackForLocalRun(run, event.focus.message, event.details)
                }
            }

            is RunnerEvent.TaskFinished -> {
                val run = localRun?.takeIf { it.runId == envelope.executionId }
                val activeTask = run?.activeTask?.takeIf {
                    !event.late && it.index == event.index && it.instanceId == event.taskInstanceId &&
                        it.attempt == event.taskAttempt
                }
                if (run != null && activeTask != null) {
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
                    appendLogLine(run.recentLogs, "END ${activeTask.taskId}: $status", MAX_RECENT_LOGS)
                    return DiagnosticsOutcome(
                        finalizedTasks = listOf(finalized),
                        metricsForTracer = metricsSnapshot,
                    )
                }
            }

            is RunnerEvent.AgentExited -> {
                if (localRun?.runId?.let { it != envelope.executionId } == true || envelope.executionId in finishedLocalReports) {
                    return DiagnosticsOutcome()
                }
                val run = ensureLocalRun(envelope.executionId)
                val cause = event.signal?.let { "signal=$it" } ?: "code=${event.exitCode}"
                appendLogLine(run.recentLogs, "AGENT_EXITED ${event.label} ($cause)", MAX_RECENT_LOGS)
                run.activeTask?.let { task ->
                    task.errorCode = task.errorCode ?: "AGENT_EXIT"
                    task.errorMessage = "Agent exited: ${event.label} ($cause)"
                }
            }

            is RunnerEvent.ExecutionFinished -> {
                pendingPlans.remove(envelope.executionId)
                val run = localRun?.takeIf { it.runId == envelope.executionId } ?: return DiagnosticsOutcome()
                val finalizedDangling = run.activeTask?.let { dangling ->
                    val status = if (event.result is ExecutionResult.Cancelled) {
                        RunTaskDiagnostic.STATUS_CANCELLED
                    } else {
                        RunTaskDiagnostic.STATUS_FAILED
                    }
                    event.result.errorCode?.takeIf(String::isNotBlank)?.let { code ->
                        if (dangling.errorCode == null) dangling.errorCode = code
                    }
                    val diagnostic = finalizeLocalTask(dangling, status)
                    val (outcome, stopReason) = resolveDanglingOutcome(event.result, diagnostic.errorCode)
                    val snapshot = buildFinalizedTaskSnapshot(
                        run = run,
                        task = dangling,
                        diagnostic = diagnostic,
                        outcome = outcome,
                        stopReason = stopReason,
                    )
                    run.completedTasks += diagnostic
                    run.activeTask = null
                    snapshot
                }
                val report = snapshotLocalReport(run, event.result)
                localRun = null
                return DiagnosticsOutcome(
                    reportToPersist = report,
                    finalizedTasks = listOfNotNull(finalizedDangling),
                )
            }

            is RunnerEvent.Log -> {
                localRun?.takeIf { it.runId == envelope.executionId }?.let { run ->
                    appendLogLine(run.recentLogs, event.message, MAX_RECENT_LOGS)
                }
            }

            else -> Unit
        }
        return DiagnosticsOutcome()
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
            timingSummary = task.opTimingAggregator.toSafeTelemetrySummary(dynamicSecrets = cachedSecrets),
        )
    }

    private fun resolveTaskFinishedOutcome(
        event: RunnerEvent.TaskFinished,
        errorCode: String?,
    ): Pair<String, String> {
        if (event.success) return OUTCOME_COMPLETED to "normal"
        val normalizedCode = (event.errorCode ?: errorCode)?.trim()?.takeIf(String::isNotEmpty)
        val upperCode = normalizedCode?.uppercase(Locale.ROOT)
        if (event.cancelled) {
            if (upperCode != null && upperCode in INTERRUPT_ERROR_CODES) {
                return OUTCOME_INTERRUPTED to upperCode.lowercase(Locale.ROOT)
            }
            // 动态错误文本保留原始大小写交由 TelemetryScrubber 匹配动态密钥后再截断
            val reason = if (upperCode == RunErrorCode.TASK_CANCELLED) {
                "user_cancel"
            } else {
                normalizedCode ?: "user_cancel"
            }
            return OUTCOME_STOPPED to reason
        }
        return OUTCOME_FAILED to (normalizedCode ?: "task_failure")
    }

    private fun resolveDanglingOutcome(
        result: ExecutionResult,
        errorCode: String?,
    ): Pair<String, String> = when (result.stopOrigin) {
        StopOrigin.TIMEOUT -> OUTCOME_INTERRUPTED to "timeout"
        StopOrigin.WATCHDOG -> OUTCOME_INTERRUPTED to "watchdog"
        StopOrigin.DISPLAY_INVALID -> OUTCOME_INTERRUPTED to "display_invalid"
        StopOrigin.REMOTE_GONE -> OUTCOME_INTERRUPTED to "remote_gone"
        StopOrigin.USER_CANCEL -> OUTCOME_STOPPED to "user_cancel"
        StopOrigin.NONE, StopOrigin.BUSINESS_FAILURE -> {
            if (result is ExecutionResult.Cancelled) {
                OUTCOME_STOPPED to "user_cancel"
            } else {
                val reason = (result.errorCode ?: errorCode)?.trim()?.takeIf(String::isNotEmpty)
                    ?: "task_failure"
                OUTCOME_FAILED to reason
            }
        }
    }

    private fun enqueueFinalizedTasks(tasks: List<FinalizedTaskSnapshot>) {
        val reporter = runsReporter ?: return
        val secretsSnapshot = cachedSecrets
        for (task in tasks) {
            if (synchronized(lock) { active == null }) return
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
                preset = "",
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
                fpsAvg = task.fps.avg.takeIf { task.fps.hasSamples },
                fpsP50 = task.fps.p50.takeIf { task.fps.hasSamples },
                fpsP95 = task.fps.p95.takeIf { task.fps.hasSamples },
                fpsSamples = task.fps.sampleCount.coerceAtLeast(0),
                fishing = fishing,
                timingSummary = task.timingSummary?.let {
                    RunsTelemetryReporter.sanitizeTimingSummary(it, secretsSnapshot)
                },
            )
            reporter.enqueue(item)
        }
    }

    private fun handleCallbackForLocalRun(run: LocalRunState, message: String, details: String) {
        val task = run.activeTask ?: return
        if (message == MaaMsg.NODE_PIPELINE_NODE_STARTING) {
            task.stepCount++
            metricsAccumulator.onStepIncrement()
        } else if (message == MaaMsg.NODE_PIPELINE_NODE_FAILED) {
            val detail = parseJsonObject(details) ?: return
            val searchNode = detail.string("name")
            val hitNode = (detail["node_details"] as? JsonObject)?.string("name")
            val node = hitNode ?: searchNode ?: return
            val stage = if (hitNode != null) "action" else "recognition"
            if (task.failureNode == null) {
                task.failureNode = node
                task.failureStage = stage
            }
            if (task.errorMessage == null) {
                task.errorMessage = "Node failed: $node ($stage)"
            }
            if (task.errorCode == null) {
                task.errorCode = if (stage == "action") "NODE_ACTION_FAILED" else "NODE_RECO_TIMEOUT"
            }
            appendLogLine(run.recentLogs, "NODE_FAILED $node ($stage)", MAX_RECENT_LOGS)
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

    private fun snapshotLocalReport(run: LocalRunState, result: ExecutionResult): RunDiagnosticReport {
        val snap = metricsAccumulator.snapshot()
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
            fpsAvg = snap.fps.avg,
            fpsP50 = snap.fps.p50,
            fpsP95 = snap.fps.p95,
            tasks = run.completedTasks.toList(),
            recentLogs = run.recentLogs.toList(),
            stderrTail = run.stderrTail.toList(),
            inferenceEp = run.inferenceEp,
            modelEpNotes = snap.modelEpNotes,
            traceId = run.traceId,
            spanId = run.spanId,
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
        while (finishedLocalReports.size > MAX_CACHED_FINISHED_REPORTS) {
            val oldestKey = finishedLocalReports.entries.firstOrNull()?.key ?: break
            finishedLocalReports.remove(oldestKey)
            persistedSnapshotRevisions.remove(oldestKey)
        }
    }

    private fun reconcileCachedFinishedReportLocked(snapshot: AuthoritativeRunSnapshot): RunDiagnosticReport? {
        if (snapshot.sessionPhase != SessionLifecyclePhase.ENDED) return null
        val runId = snapshot.executionId?.takeIf(String::isNotBlank) ?: return null
        val rawReport = finishedLocalReports[runId] ?: return null
        val prevRev = persistedSnapshotRevisions[runId]
        if (prevRev != null && prevRev >= snapshot.snapshotRevision) return null
        persistedSnapshotRevisions[runId] = snapshot.snapshotRevision
        return rawReport.reconciledWithAuthoritativeSnapshot(snapshot)
    }

    private fun persistLocalReportAsync(report: RunDiagnosticReport) {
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

    private fun captureFailure(failure: TaskFailure) {
        val telemetry = active ?: return
        reporter.report(failure, telemetry.appName)
    }

    private fun sendFailure(report: FailureReport) {
        val current = synchronized(lock) { active } ?: return
        val failure = report.failure
        val jpeg = if (current.attachMaskedScreenshot) report.maskedScreenshotJpeg else null
        val attached = jpeg != null && jpeg.isNotEmpty() && jpeg.size <= RunDiagnosticsStore.MAX_SCREENSHOT_BYTES
        val event = TelemetryScrubber.scrubEvent(
            failure.toSentryEvent(report.appName).apply {
                setDiagnosticSummary(report.logs, maskedScreenshotAttached = attached)
            },
            cachedSecrets,
        )
        report.logs?.let { logs ->
            val logContext = event.diagnosticLogContext(failure)
            logs.entries.asSequence()
                .flatMap { it.toRecords(logContext) }
                .forEach { record ->
                    runtime.captureLog(
                        level = record.level,
                        attributes = record.attributes,
                        body = TelemetryScrubber.scrubText(record.body, cachedSecrets),
                    )
                }
        }
        val eventId = if (attached) {
            runtime.captureEventWithMaskedSnapshot(event, jpeg)
        } else {
            runtime.captureEvent(event)
        }
        if (isAcceptedSentryEventId(eventId)) {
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

    private fun sendAgentExit(event: SentryEvent) {
        val ctx = synchronized(lock) {
            val current = active ?: return
            val tagRunId = event.getTag("run.id")?.trim().orEmpty()
            val matchedStartedAt = localRun?.takeIf { it.runId == tagRunId }?.startedAtMs ?: 0L
            AgentExitSnapshotContext(
                active = current,
                consentGen = consentGeneration,
                secondaryGen = secondaryConsentGeneration,
                runId = tagRunId,
                startedAtMs = matchedStartedAt,
                consentGrantedAtMs = secondaryConsentGrantedAtMs,
                workerParent = agentExitSnapshotWorkers,
            )
        }
        val metrics = synchronized(lock) { buildCurrentRunTelemetryMetrics() }
        event.setRunMetricsContext(metrics)
        val scrubbed = TelemetryScrubber.scrubEvent(event, cachedSecrets)
        // NET-04: 无有效同轮 runId、无有效运行起点或未在二次同意生效后产生时，直接降级纯文本，严禁传 0L 捞取旧图
        if (!ctx.active.attachMaskedScreenshot || ctx.runId.isBlank() || ctx.startedAtMs <= 0L || ctx.consentGrantedAtMs <= 0L) {
            scrubbed.setExtra("attachment.status", ATTACHMENT_STATUS_DISABLED)
            val eventId = runtime.captureEvent(scrubbed)
            if (isAcceptedSentryEventId(eventId)) {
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
                val act = active
                val mainOk = act != null && consentGeneration == ctx.consentGen
                val secOk = mainOk && act.attachMaskedScreenshot && secondaryConsentGeneration == ctx.secondaryGen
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
            if (isAcceptedSentryEventId(eventId)) {
                Timber.i("[telemetry] agent exit event_id=%s masked_shot=%s", eventId, attached)
            } else {
                Timber.w("[telemetry] agent exit dropped or empty event_id masked_shot=%s", attached)
            }
        }
    }

    private fun apply(telemetry: ActiveTelemetry?) {
        val current = synchronized(lock) { active }
        // [M-01] 仅切换二级开关（主 DSN/采样率/环境未变）时，绝不关闭或重启主 Sentry SDK
        if (current != null && telemetry != null && current.sameCoreSessionAs(telemetry)) {
            val workerToCancel = synchronized(lock) {
                active = telemetry
                if (telemetry.attachMaskedScreenshot != current.attachMaskedScreenshot) {
                    secondaryConsentGeneration++
                    if (telemetry.attachMaskedScreenshot) {
                        secondaryConsentGrantedAtMs = clock().coerceAtLeast(1L)
                        null
                    } else {
                        secondaryConsentGrantedAtMs = 0L
                        agentExitSnapshotWorkers.also { agentExitSnapshotWorkers = SupervisorJob() }
                    }
                } else {
                    null
                }
            }
            workerToCancel?.cancel()
            runsReporter?.activate(telemetry)
            runCatching { runtime.setSecondaryCaptureEnabled(telemetry.attachMaskedScreenshot) }
                .onFailure { Timber.w(it, "Failed to update secondary capture state") }
            if (telemetry.attachMaskedScreenshot) {
                optimizeImageUploader?.activate(telemetry)
            } else {
                optimizeImageUploader?.deactivateAndClear()
                DatasetCaptureBus.revokeAndClearQueue()
            }
            return
        }

        // 关闭主开关或切换接收端会话时，一律先撤销单图上传队列、采集队列与通道 1 在途请求
        optimizeImageUploader?.deactivateAndClear()
        DatasetCaptureBus.revokeAndClearQueue()
        runsReporter?.deactivateAndClear()

        val (previous, workersToCancel) = synchronized(lock) {
            consentGeneration++
            secondaryConsentGeneration++
            secondaryConsentGrantedAtMs = 0L
            tracer.reset()
            reporter.cancelAll()
            agentExits.cancelAll()
            val oldWorkers = agentExitSnapshotWorkers.also { agentExitSnapshotWorkers = SupervisorJob() }
            active.also { active = null } to oldWorkers
        }
        workersToCancel.cancel()
        if (previous != null) {
            runCatching { runtime.endSessionAndClose() }
                .onFailure { Timber.w(it, "Failed to close telemetry runtime") }
            cachedSecrets = emptyList()
        } else if (telemetry == null && settings.loaded.value) {
            // NET-02: 冷启动处于禁用态时同样清扫残留离线信封缓存，防止旧缓存重放
            runCatching { runtime.purgeOfflineCache() }
                .onFailure { Timber.w(it, "Failed to purge offline telemetry cache") }
        }
        if (telemetry == null) return

        val release = "$CLIENT_NAME@$clientAppVersion+${telemetry.appName}@${telemetry.appVersion}"
        runCatching {
            runtime.init(
                telemetry = telemetry,
                release = release,
                appVersion = clientAppVersion,
                buildType = clientBuildType,
                secretsProvider = { cachedSecrets },
            )
        }
            .onFailure { Timber.w(it, "Failed to init telemetry") }
            .onSuccess {
                synchronized(lock) {
                    active = telemetry
                    consentGeneration++
                    secondaryConsentGeneration++
                    secondaryConsentGrantedAtMs = if (telemetry.attachMaskedScreenshot) {
                        clock().coerceAtLeast(1L)
                    } else {
                        0L
                    }
                }
                runsReporter?.activate(telemetry)
                if (telemetry.attachMaskedScreenshot) {
                    optimizeImageUploader?.activate(telemetry)
                }
                scope.launch(ioDispatcher) { loadAndCacheSecrets() }
            }
    }

    private suspend fun loadAndCacheSecrets(): List<String> {
        val list = runCatching { SecretRedaction.redactable(secrets()) }.getOrDefault(emptyList())
        cachedSecrets = list
        return list
    }

    internal companion object {
        const val CLIENT_NAME = "PetitMeow"
        const val MAX_RECENT_LOGS = 80
        const val MAX_STDERR_LINES = 60
        const val MAX_CACHED_FINISHED_REPORTS = 4
        const val OUTCOME_COMPLETED = "completed"
        const val OUTCOME_FAILED = "failed"
        const val OUTCOME_STOPPED = "stopped"
        const val OUTCOME_INTERRUPTED = "interrupted"

        /** U03：校验 Sentry 异步返回的 eventId 非空且非 `SentryId.EMPTY_ID` */
        internal fun isAcceptedSentryEventId(eventId: String?): Boolean =
            !eventId.isNullOrBlank() && eventId != SentryId.EMPTY_ID.toString()

        val INTERRUPT_ERROR_CODES = setOf(
            RunErrorCode.DISPLAY_GENERATION_STALE,
            RunErrorCode.DISPLAY_NOT_READY,
            RunErrorCode.REMOTE_GONE,
            "TIMEOUT",
            "WATCHDOG",
            "RUN_DURATION_LIMIT",
            "THERMAL_GUARD",
        )

        fun appendLogLine(buffer: ArrayDeque<String>, line: String, limit: Int) {
            val clean = line.trim()
            if (clean.isEmpty()) return
            buffer.addLast(clean.take(500))
            while (buffer.size > limit) buffer.removeFirst()
        }

        fun buildRunTagsCollector(
            appContext: Context,
            settings: AppSettingsGateway,
            servicePort: PrivilegedServicePort,
        ): suspend () -> Map<String, String> = {
            val target = runCatching { servicePort.serviceOrNull()?.watchdogTargetPackage() }
                .getOrNull()
                ?.takeIf(String::isNotBlank)
            TelemetryRunTags.collect(
                context = appContext,
                runMode = settings.runMode.value,
                preset = settings.resolutionPreset.value,
                targetPackage = target,
            )
        }
    }
}
