package com.aliothmoon.maafw.telemetry

import android.content.Context
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.dataset.DatasetCaptureBus
import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSampler
import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSnapshot
import com.aliothmoon.maafw.log.SecretRedaction
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.InputRecoveryDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.sentry.NoOpSpan
import io.sentry.protocol.SentryId
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.serialization.json.JsonObject
import timber.log.Timber
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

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
 *    - 开启态：允许运行期 13 类场景（stuck/fishing/fish/cast/turnaround/pier_bypass/white_line/inland_seg/coastal_seg/beachcombing/woodcut/backpack/hud）在内存内经 `UidMasker` 涂黑
 *      双 ROI UID、缩放（最长边 `<= 960px`）并阶梯高压缩（目标 `<= 112 KiB`）后逐帧轻量连续直传通道 3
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
    private val uploadGate: OptimizeUploadGate = OptimizeUploadGate.ALLOW_ALL,
    private val deviceMetricsSampler: () -> DeviceRuntimeMetricsSnapshot? = { null },
    private val appLogDroppedProvider: () -> Long = { 0L },
    private val observedFpsProvider: suspend (executionId: String) -> Double? = { null },
    private val displayHealthProvider: suspend (executionId: String) -> DisplayHealthRawSnapshot? = { null },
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
        uploadGate: OptimizeUploadGate = AndroidNetworkAndPowerGate(context),
        deviceMetricsSampler: () -> DeviceRuntimeMetricsSnapshot? = {
            DeviceRuntimeMetricsSampler.sample(context.applicationContext ?: context)
        },
        appLogDroppedProvider: () -> Long = { 0L },
        observedFpsProvider: suspend (executionId: String) -> Double? = buildObservedFpsProvider(servicePort),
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
        collectRunTags = buildRunTagsCollector(
            appContext = context.applicationContext,
            settings = settings,
            servicePort = servicePort,
            backendProvider = { settings.startupBackend.value },
        ),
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
        uploadGate = uploadGate,
        deviceMetricsSampler = deviceMetricsSampler,
        appLogDroppedProvider = appLogDroppedProvider,
        observedFpsProvider = observedFpsProvider,
        displayHealthProvider = buildDisplayHealthProvider(servicePort),
    )

    private val lock = Any()
    private val setupStarted = AtomicBoolean(false)
    private var active: ActiveTelemetry? = null
    private var consentGeneration: Long = 0L
    private var secondaryConsentGeneration: Long = 0L
    private var secondaryConsentGrantedAtMs: Long = 0L
    private var agentExitSnapshotWorkers: Job = SupervisorJob()
    private var tracerMetricsOverride: RunTelemetryMetrics? = null

    /** 供同步 `beforeSend` / `beforeBreadcrumb` / `beforeSendLog` 回调读取的动态密钥快照 */
    @Volatile
    private var cachedSecrets: List<String> = emptyList()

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
                    clientVersion = clientAppVersion,
                    resourceVersion = resolveResourceVersion(),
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
            uploadGate = uploadGate,
        )
    }

    private val reportFinalizer = TelemetryReportFinalizer(
        lock = lock,
        scope = scope,
        ioDispatcher = ioDispatcher,
        settings = settings,
        runtime = runtime,
        metricsAccumulator = metricsAccumulator,
        diagnosticsStoreProvider = diagnosticsStoreProvider,
        maskedScreenshotProvider = maskedScreenshotProvider,
        secrets = secrets,
        cachedSecretsProvider = { cachedSecrets },
        clock = clock,
        authoritativeSnapshotFlow = authoritativeSnapshotFlow,
        backendProvider = backendProvider,
        fishingSessionsProvider = fishingSessionsProvider,
        resolveTaskGroup = ::resolveTaskGroup,
        runsReporter = runsReporter,
        consentSnapshotLocked = {
            TelemetryConsentSnapshot(
                active = active,
                consentGen = consentGeneration,
                secondaryGen = secondaryConsentGeneration,
                secondaryConsentGrantedAtMs = secondaryConsentGrantedAtMs,
                workerParent = agentExitSnapshotWorkers,
            )
        },
        knownPresetsProvider = ::resolveKnownPresetNames,
        deviceMetricsSampler = deviceMetricsSampler,
        appLogDroppedProvider = appLogDroppedProvider,
        observedFpsProvider = observedFpsProvider,
        displayHealthProvider = displayHealthProvider,
    )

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
        send = reportFinalizer::sendFailure,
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
        send = reportFinalizer::sendAgentExit,
    )

    init {
        // 运行期 13 类脱敏单图受主遥测 + 二级优化开关双重门控，内存涂黑压缩后逐帧直传独立通道 3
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

    /** 首次策略评估并执行完 [apply] 后置位，供惰性 [TelemetryHook] 等待首轮 `active` 状态就绪。 */
    private val initialPolicyApplied = CompletableDeferred<Unit>()

    /** 幂等启动遥测与离线运行报告收集；允许冷启按需或在首次任务派发前安全重复调用。 */
    fun setup() {
        if (!setupStarted.compareAndSet(false, true)) return
        // 使用 UNDISPATCHED 在 setup() 返回前同步挂上事件流与权威快照订阅，消除 replay=0 SharedFlow 首帧事件丢失窗口
        scope.launch(start = CoroutineStart.UNDISPATCHED) {
            runnerEvents.collect { envelope ->
                // 仅在轮次起止边界于锁外按需采样一次，零后台轮询且绝不持锁执行系统 IPC
                val sampledStartMetrics = if (
                    envelope.event is RunnerEvent.Progress || envelope.event is RunnerEvent.AgentExited
                ) {
                    val needsStart = synchronized(lock) {
                        reportFinalizer.needsLazyStartSampleLocked(envelope.executionId)
                    }
                    if (needsStart) reportFinalizer.sampleDeviceMetricsSafe() else null
                } else {
                    null
                }
                val (sampledEndMetrics, sampledObservedFps) = if (envelope.event is RunnerEvent.ExecutionFinished) {
                    val (isActive, needsFpsFallback) = synchronized(lock) {
                        reportFinalizer.isActiveRunLocked(envelope.executionId) to
                            reportFinalizer.needsObservedFpsFallbackLocked(envelope.executionId)
                    }
                    val endMetrics = if (isActive) reportFinalizer.sampleDeviceMetricsSafe() else null
                    val observedFps = if (needsFpsFallback) {
                        reportFinalizer.sampleObservedFpsSafe(envelope.executionId)
                    } else {
                        null
                    }
                    endMetrics to observedFps
                } else {
                    null to null
                }
                val sampledDisplayHealth = if (
                    envelope.event is RunnerEvent.TaskFinished || envelope.event is RunnerEvent.ExecutionFinished
                ) {
                    val shouldSampleDisplayHealth = synchronized(lock) {
                        active != null && reportFinalizer.isActiveRunLocked(envelope.executionId)
                    }
                    if (shouldSampleDisplayHealth) {
                        reportFinalizer.sampleDisplayHealthSafe(envelope.executionId)
                    } else {
                        null
                    }
                } else {
                    null
                }
                var reportToPersist: RunDiagnosticReport? = null
                var finalizedForTelemetry: List<FinalizedTaskSnapshot> = emptyList()
                synchronized(lock) {
                    val diag = reportFinalizer.recordLocalDiagnosticsLocked(
                        envelope = envelope,
                        sampledStartMetrics = sampledStartMetrics,
                        sampledEndMetrics = sampledEndMetrics,
                        sampledObservedFps = sampledObservedFps,
                        sampledDisplayHealth = sampledDisplayHealth,
                    )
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
                    reportFinalizer.enqueueFinalizedTasks(finalizedForTelemetry)
                }
                reportToPersist?.let { report ->
                    reportFinalizer.persistLocalReportAsync(report)
                }
            }
        }
        authoritativeSnapshotFlow?.let { snapshotFlow ->
            scope.launch(start = CoroutineStart.UNDISPATCHED) {
                snapshotFlow.collect { snapshot ->
                    val reconciled = synchronized(lock) {
                        reportFinalizer.reconcileCachedFinishedReportLocked(snapshot)
                    }
                    reconciled?.let { reportFinalizer.persistLocalReportAsync(it) }
                }
            }
        }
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
            }.distinctUntilChanged().collect { policy ->
                try {
                    apply(policy)
                } finally {
                    initialPolicyApplied.complete(Unit)
                }
            }
        }
    }

    /** 等待首次遥测策略评估完成（带短超时兜底），防止惰性 `setup()` 后首轮 `begin()` 误读到未就绪的 `active == null`。 */
    suspend fun awaitPolicyReady(timeoutMs: Long = 500L) {
        if (initialPolicyApplied.isCompleted) return
        withTimeoutOrNull(timeoutMs) {
            initialPolicyApplied.await()
        }
    }

    /** 由 [TelemetryHook] 在任务投递前调用；若已有其他在跑会话尚未结束，仅暂存待激活，绝不覆写在跑会话状态（[H-06]）。 */
    fun begin(executionId: String, plan: RunPlan) {
        val runTraceId = TraceContext.sanitizeTraceId(plan.traceId)
            ?: TraceContext.sanitizeTraceId(plan.piEnv[PetitAgentEnv.KEY_TRACE_ID])
        val runSpanId = TraceContext.sanitizeSpanId(plan.spanId)
            ?: TraceContext.sanitizeSpanId(plan.piEnv[PetitAgentEnv.KEY_SPAN_ID])
        val (enabled, activated, shouldSampleStart, capturedConsentGen) = synchronized(lock) {
            tracer.begin(executionId, plan)
            val shouldActivate = reportFinalizer.beginRunLocked(executionId, plan, runTraceId, runSpanId)
            val needsStartSample = shouldActivate && reportFinalizer.needsStartMetricsSampleLocked(executionId)
            BeginState(
                enabled = active != null,
                activated = shouldActivate,
                shouldSampleStart = needsStartSample,
                consentGen = consentGeneration,
            )
        }
        if (shouldSampleStart) {
            val startMetrics = reportFinalizer.sampleDeviceMetricsSafe()
            synchronized(lock) {
                reportFinalizer.recordStartMetricsLocked(executionId, startMetrics)
            }
        }
        if (enabled && activated) {
            scope.launch(ioDispatcher) {
                loadAndCacheSecrets()
                if (synchronized(lock) { active == null || consentGeneration != capturedConsentGen }) return@launch
                if (runTraceId != null) runtime.setTag("trace.id", runTraceId)
                if (runSpanId != null) runtime.setTag("span.id", runSpanId)
                val tags = runCatching { collectRunTags() }.getOrNull().orEmpty()
                if (tags.isNotEmpty()) {
                    if (synchronized(lock) { active == null || consentGeneration != capturedConsentGen }) return@launch
                    synchronized(lock) {
                        reportFinalizer.updateRunTagsLocked(executionId, tags)
                    }
                    tags.forEach { (key, value) -> runtime.setTag(key, value) }
                }
                if (synchronized(lock) { active == null || consentGeneration != capturedConsentGen }) return@launch
                val initialDisplayHealth = reportFinalizer.sampleDisplayHealthSafe(executionId)
                if (initialDisplayHealth != null) {
                    synchronized(lock) {
                        if (active != null && consentGeneration == capturedConsentGen) {
                            reportFinalizer.updateInitialDisplayHealthLocked(executionId, initialDisplayHealth)
                        }
                    }
                }
            }
        }
    }

    private data class BeginState(
        val enabled: Boolean,
        val activated: Boolean,
        val shouldSampleStart: Boolean,
        val consentGen: Long,
    )

    fun forget(executionId: String) = synchronized(lock) {
        reportFinalizer.forgetRunLocked(executionId)
        tracer.forget(executionId)
    }

    internal fun currentActive(): ActiveTelemetry? = synchronized(lock) { active }

    internal fun pendingRunsCount(): Int = runsReporter?.pendingCount() ?: 0

    internal fun hasActiveRunsFlush(): Boolean = runsReporter?.hasActiveFlush() == true

    private fun resolveKnownPresetNames(): Set<String> {
        val ready = projectState.value as? ProjectState.Ready ?: return emptySet()
        return ready.definition.templates.map { it.name }.toSet()
    }

    private fun resolveResourceVersion(): String? =
        (projectState.value as? ProjectState.Ready)
            ?.definition
            ?.version
            ?.trim()
            ?.takeIf(String::isNotEmpty)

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
        return reportFinalizer.buildCurrentRunTelemetryMetricsLocked()
    }

    private fun captureFailure(failure: TaskFailure) {
        val telemetry = active ?: return
        reporter.report(failure, telemetry.appName)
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
            TelemetryStdoutRouter.appendLogLine(buffer, line, limit)
        }

        fun buildObservedFpsProvider(
            servicePort: PrivilegedServicePort,
        ): suspend (executionId: String) -> Double? = { executionId ->
            val service = servicePort.serviceOrNull()
            if (service == null) {
                null
            } else {
                val liveFps = runCatching { service.getGameFps() }
                    .getOrNull()
                    ?.takeIf { it.isFinite() && it > 0f }
                    ?.toDouble()
                liveFps ?: runCatching { service.getDisplayDiagnosticsJson(executionId, null) }
                    .getOrNull()
                    ?.takeIf(String::isNotBlank)
                    ?.let { raw ->
                        runCatching { DisplayDiagnosticsBuilder.decodeFromJson(raw).observedFps }.getOrNull()
                    }
                    ?.takeIf { it.isFinite() && it > 0.0 }
            }
        }

        /**
         * 仅在主遥测开启时按需于 IO 线程带短超时读取特权进程显示诊断（`DisplayDiagnosticsSnapshot`）与
         * AIDL #132 触控恢复诊断；两次同步 IPC 之间检查协程取消状态，无特权服务或返回空/未知对象时返回 `null`。
         */
        internal fun buildDisplayHealthProvider(
            servicePort: PrivilegedServicePort,
        ): suspend (executionId: String) -> DisplayHealthRawSnapshot? = { executionId ->
            val service = servicePort.serviceOrNull()
            if (service == null) {
                null
            } else {
                val display = runCatching { service.getDisplayDiagnosticsJson(executionId, null) }
                    .getOrNull()
                    ?.takeIf(String::isNotBlank)
                    ?.let { raw -> runCatching { DisplayDiagnosticsBuilder.decodeFromJson(raw) }.getOrNull() }
                currentCoroutineContext().ensureActive()
                val recovery = runCatching { service.getInputRecoveryDiagnosticsJson() }
                    .getOrNull()
                    ?.trim()
                    ?.takeIf(String::isNotEmpty)
                    ?.let(::parseNonEmptyInputRecoveryJson)
                if (display == null && recovery == null) {
                    null
                } else {
                    DisplayHealthRawSnapshot(display = display, inputRecovery = recovery)
                }
            }
        }

        private val KNOWN_INPUT_RECOVERY_KEYS = setOf(
            "l1ToL3LastResult",
            "l1ToL3CircuitBroken",
            "l1ToL3RecoveryCount",
            "l4TriggerCount",
            "l4LastReason",
            "l4RecreatedVd",
            "l4PrevDisplayGeneration",
            "l4NewDisplayGeneration",
            "lastAppStartFirstFrameMs",
            "lastAppStartOutcome",
        )

        internal fun parseNonEmptyInputRecoveryJson(rawJson: String): InputRecoveryDiagnosticsSnapshot? {
            val parsed = runCatching {
                AppJson.Lenient.parseToJsonElement(rawJson) as? JsonObject
            }.getOrNull()
            if (parsed == null || parsed.isEmpty() || parsed.keys.none { it in KNOWN_INPUT_RECOVERY_KEYS }) {
                return null
            }
            return InputRecoveryDiagnosticsSnapshot.parseJson(rawJson)
        }

        fun buildRunTagsCollector(
            appContext: Context,
            settings: AppSettingsGateway,
            servicePort: PrivilegedServicePort,
            backendProvider: () -> RemoteBackend = { RemoteBackend.SHIZUKU },
        ): suspend () -> Map<String, String> = {
            val target = runCatching { servicePort.serviceOrNull()?.watchdogTargetPackage() }
                .getOrNull()
                ?.takeIf(String::isNotBlank)
            val effectiveRunMode = EffectiveRunModeResolver.resolve(
                requested = settings.runMode.value,
                backend = backendProvider(),
            )
            TelemetryRunTags.collect(
                context = appContext,
                runMode = effectiveRunMode,
                preset = settings.resolutionPreset.value,
                targetPackage = target,
            )
        }
    }
}
