package com.aliothmoon.maafw.privileged

import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.service.AccessibilityHelperService
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * 汇总提权后端的可用性与授权状态，并负责跨调用点的并发授权请求合并与诊断记录（AUTH-01）。
 * 后端选择由外部提供：本层不决定它存在哪，也不感知持久化。
 */
object RemoteAccessCoordinator : RemoteAccessPort {

    private class InFlightBackendRequest(
        val attemptId: String,
        val deferred: CompletableDeferred<AuthAttemptResult> = CompletableDeferred(),
        val dedupCount: AtomicInteger = AtomicInteger(0),
    )

    private val initialized = AtomicBoolean(false)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main)
    private val listener = RemoteAccessStateListener { refresh() }
    private val requestLock = Any()
    private val inFlightByBackend = HashMap<RemoteBackend, InFlightBackendRequest>()

    @Volatile
    private var backendProvider: (() -> RemoteBackend)? = null

    @Volatile
    private var shizukuBackend: RemoteAccessPermissionBackend = ShizukuManager

    @Volatile
    private var rootBackend: RemoteAccessPermissionBackend = RootManager

    @Volatile
    private var accessibilityConnectedProvider: () -> Boolean = {
        runCatching { AccessibilityHelperService.isConnected.value }.getOrDefault(false)
    }

    @Volatile
    private var accessibilityGrantedProvider: () -> Boolean = {
        runCatching { AccessibilityHelperService.isConnected.value && ScreenCaptureSession.hasPermission() }
            .getOrDefault(false)
    }

    private val _state = MutableStateFlow(snapshot())
    override val state: StateFlow<RemoteAccessState> = _state.asStateFlow()

    fun initialize(
        backendProvider: () -> RemoteBackend,
        autoConnect: AutoConnectGate = AutoConnectGate().apply { open() },
    ) {
        this.backendProvider = backendProvider
        if (initialized.compareAndSet(false, true)) {
            shizukuBackend.addStateListener(listener)
            rootBackend.addStateListener(listener)

            scope.launch {
                autoConnect.isOpen.first { it }
                val backend = configuredBackend()
                if (backend == RemoteBackend.ROOT) {
                    rootBackend.requestPermission()
                }
            }
            scope.launch {
                AccessibilityHelperService.isConnected.collect { refresh() }
            }
            scope.launch {
                ScreenCaptureSession.hasConsent.collect { refresh() }
            }
        }
        refresh()
    }

    override fun refresh(): RemoteAccessState {
        val current = snapshot()
        _state.value = current
        return current
    }

    fun isAvailable(backend: RemoteBackend): Boolean = state.value.isAvailable(backend)

    fun isGranted(backend: RemoteBackend): Boolean = state.value.isGranted(backend)

    override suspend fun request(backend: RemoteBackend): Boolean = requestDetailed(backend).granted

    /**
     * 发起带结构化错误码与单飞去重的授权尝试。
     * 同后端并发调用合并为同一 [attemptId]，防止重复弹窗或并发覆盖状态。
     */
    suspend fun requestDetailed(backend: RemoteBackend, attemptId: String? = null): AuthAttemptResult {
        val existing: InFlightBackendRequest?
        val mine: InFlightBackendRequest?
        synchronized(requestLock) {
            val current = inFlightByBackend[backend]
            if (current != null && !current.deferred.isCompleted) {
                existing = current
                mine = null
            } else {
                val created = InFlightBackendRequest(attemptId ?: ServiceBootLogger.nextAttemptId("auth"))
                inFlightByBackend[backend] = created
                existing = null
                mine = created
            }
        }

        if (existing != null) {
            val deduped = existing.dedupCount.incrementAndGet()
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_deduped",
                attemptId = existing.attemptId,
                outcome = "SKIPPED",
                evidence = mapOf(
                    "backend" to backend.name,
                    "layer" to "coordinator",
                    "deduplicatedCount" to deduped.toString(),
                ),
            )
            return existing.deferred.await()
        }

        val active = mine!!
        return try {
            val result = executeBackendRequest(backend, active)
            active.deferred.complete(result)
            ServiceBootLogger.publishAuthAttempt(result)
            result
        } catch (e: CancellationException) {
            val cancelled = AuthAttemptResult(
                attemptId = active.attemptId,
                backend = backend,
                granted = false,
                outcome = AuthAttemptOutcome.CANCELLED,
                deduplicatedCount = active.dedupCount.get(),
            )
            active.deferred.complete(cancelled)
            ServiceBootLogger.publishAuthAttempt(cancelled)
            throw e
        } finally {
            synchronized(requestLock) {
                if (inFlightByBackend[backend] === active) {
                    inFlightByBackend.remove(backend)
                }
            }
        }
    }

    private suspend fun executeBackendRequest(
        backend: RemoteBackend,
        active: InFlightBackendRequest,
    ): AuthAttemptResult {
        val attemptId = active.attemptId
        if (backend == RemoteBackend.SHIZUKU && shizukuBackend === ShizukuManager) {
            val rawResult = ShizukuManager.requestPermissionDetailed(attemptId)
            val refreshed = refresh()
            val effectiveGranted = rawResult.granted && refreshed.isGranted(RemoteBackend.SHIZUKU)
            val totalDedup = rawResult.deduplicatedCount + active.dedupCount.get()
            return if (effectiveGranted == rawResult.granted) {
                rawResult.copy(deduplicatedCount = totalDedup)
            } else {
                // 授权瞬间 Binder 死亡或权限立刻被撤，明确降级记录而不伪报成功
                val revEvent = ServiceBootLogger.record(
                    source = "auth",
                    stage = "auth",
                    event = "auth_ended",
                    attemptId = attemptId,
                    outcome = "FAILED",
                    errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                    causeEventId = rawResult.eventId,
                    evidence = ShizukuManager.binderDiagnosticsEvidence(
                        extra = mapOf("reason" to "post_grant_refresh_not_granted"),
                    ),
                    critical = true,
                )
                rawResult.copy(
                    granted = false,
                    outcome = AuthAttemptOutcome.BINDER_PENDING,
                    errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                    deduplicatedCount = totalDedup,
                    eventId = revEvent.eventId,
                )
            }
        }

        val current = refresh()
        if (current.isGranted(backend)) {
            val event = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "SUCCEEDED",
                evidence = mapOf("backend" to backend.name, "alreadyGranted" to "true"),
                critical = true,
            )
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = true,
                outcome = AuthAttemptOutcome.ALREADY_GRANTED,
                deduplicatedCount = active.dedupCount.get(),
                eventId = event.eventId,
            )
        }
        if (!current.isAvailable(backend)) {
            val errCode = if (backend == RemoteBackend.SHIZUKU) {
                AuthAndPiErrorCodes.AUTH_BINDER_PENDING
            } else {
                AuthAndPiErrorCodes.AUTH_BACKEND_UNAVAILABLE
            }
            val event = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "FAILED",
                errorCode = errCode,
                evidence = mapOf("backend" to backend.name, "available" to "false"),
                critical = true,
            )
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = false,
                outcome = if (backend == RemoteBackend.SHIZUKU) {
                    AuthAttemptOutcome.BINDER_PENDING
                } else {
                    AuthAttemptOutcome.BACKEND_UNAVAILABLE
                },
                errorCode = errCode,
                deduplicatedCount = active.dedupCount.get(),
                eventId = event.eventId,
            )
        }
        if (backend == RemoteBackend.ACCESSIBILITY) {
            // 无障碍与 MediaProjection 授权均需由 Activity 宿主弹出系统页/确认框
            val granted = refresh().isGranted(RemoteBackend.ACCESSIBILITY)
            val event = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = if (granted) "SUCCEEDED" else "FAILED",
                errorCode = if (granted) null else AuthAndPiErrorCodes.AUTH_DENIED,
                evidence = mapOf("backend" to backend.name),
                critical = true,
            )
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = granted,
                outcome = if (granted) AuthAttemptOutcome.GRANTED else AuthAttemptOutcome.DENIED,
                errorCode = if (granted) null else AuthAndPiErrorCodes.AUTH_DENIED,
                deduplicatedCount = active.dedupCount.get(),
                eventId = event.eventId,
            )
        }

        val targetBackend = if (backend == RemoteBackend.ROOT) rootBackend else shizukuBackend
        val granted = runCatching { targetBackend.requestPermission() }.getOrElse { err ->
            val errEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "FAILED",
                errorCode = AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                evidence = mapOf(
                    "backend" to backend.name,
                    "exception" to err.javaClass.simpleName,
                ),
                critical = true,
            )
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = false,
                outcome = AuthAttemptOutcome.REQUEST_ERROR,
                errorCode = AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                deduplicatedCount = active.dedupCount.get(),
                eventId = errEvent.eventId,
            )
        }
        val refreshed = refresh()
        val ok = granted && refreshed.isGranted(backend)
        val endEvent = ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "auth_ended",
            attemptId = attemptId,
            outcome = if (ok) "SUCCEEDED" else "FAILED",
            errorCode = if (ok) null else AuthAndPiErrorCodes.AUTH_DENIED,
            evidence = mapOf(
                "backend" to backend.name,
                "deduplicatedCount" to active.dedupCount.get().toString(),
            ),
            critical = true,
        )
        return AuthAttemptResult(
            attemptId = attemptId,
            backend = backend,
            granted = ok,
            outcome = if (ok) AuthAttemptOutcome.GRANTED else AuthAttemptOutcome.DENIED,
            errorCode = if (ok) null else AuthAndPiErrorCodes.AUTH_DENIED,
            deduplicatedCount = active.dedupCount.get(),
            eventId = endEvent.eventId,
        )
    }

    fun configuredBackend(): RemoteBackend = backendProvider?.invoke() ?: RemoteBackend.SHIZUKU

    internal fun resetForTest(
        backendProvider: () -> RemoteBackend,
        shizuku: RemoteAccessPermissionBackend = ShizukuManager,
        root: RemoteAccessPermissionBackend = RootManager,
        accessibilityConnected: () -> Boolean = { false },
        accessibilityGranted: () -> Boolean = { false },
    ) {
        synchronized(requestLock) {
            inFlightByBackend.clear()
        }
        runCatching { shizukuBackend.removeStateListener(listener) }
        runCatching { rootBackend.removeStateListener(listener) }
        this.backendProvider = backendProvider
        this.shizukuBackend = shizuku
        this.rootBackend = root
        this.accessibilityConnectedProvider = accessibilityConnected
        this.accessibilityGrantedProvider = accessibilityGranted
        initialized.set(true)
        shizukuBackend.addStateListener(listener)
        rootBackend.addStateListener(listener)
        refresh()
    }

    internal fun resetToDefaultForTest() {
        synchronized(requestLock) {
            inFlightByBackend.clear()
        }
        runCatching { shizukuBackend.removeStateListener(listener) }
        runCatching { rootBackend.removeStateListener(listener) }
        this.backendProvider = null
        this.shizukuBackend = ShizukuManager
        this.rootBackend = RootManager
        this.accessibilityConnectedProvider = {
            runCatching { AccessibilityHelperService.isConnected.value }.getOrDefault(false)
        }
        this.accessibilityGrantedProvider = {
            runCatching { AccessibilityHelperService.isConnected.value && ScreenCaptureSession.hasPermission() }
                .getOrDefault(false)
        }
        initialized.set(false)
        _state.value = RemoteAccessState()
    }

    private fun snapshot(): RemoteAccessState {
        val shizukuAvailable = runCatching { shizukuBackend.isAvailable() }.getOrDefault(false)
        val shizukuGranted = runCatching { shizukuBackend.isGranted() }.getOrDefault(false)
        val rootAvailable = runCatching { rootBackend.isAvailable() }.getOrDefault(false)
        val rootGranted = runCatching { rootBackend.isGranted() }.getOrDefault(false)
        val accessibilityAvailable = runCatching { accessibilityConnectedProvider() }.getOrDefault(false)
        val accessibilityGranted = accessibilityAvailable && runCatching { accessibilityGrantedProvider() }.getOrDefault(false)
        return RemoteAccessState(
            shizukuAvailable = shizukuAvailable,
            shizukuGranted = shizukuGranted,
            rootAvailable = rootAvailable,
            rootGranted = rootGranted,
            accessibilityAvailable = accessibilityAvailable,
            accessibilityGranted = accessibilityGranted,
            configuredBackend = configuredBackend(),
        )
    }
}
