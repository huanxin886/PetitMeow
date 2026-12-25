package com.aliothmoon.maafw.privileged

import android.content.pm.PackageManager
import android.os.SystemClock
import com.aliothmoon.maafw.domain.RemoteBackend
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.withTimeoutOrNull
import rikka.shizuku.Shizuku
import rikka.sui.Sui
import timber.log.Timber
import java.util.concurrent.CopyOnWriteArraySet
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

object ShizukuManager : RemoteAccessPermissionBackend {

    override val backend = RemoteBackend.SHIZUKU

    /** 隔离静态 Shizuku/Sui IPC 调用，使 JVM 回归单测可直接驱动真实授权状态机 */
    internal interface ShizukuBridge {
        fun initSui(packageName: String)
        fun pingBinder(): Boolean
        fun getUid(): Int
        fun checkSelfPermission(): Int
        fun checkRemotePermission(permission: String): Int = PackageManager.PERMISSION_GRANTED
        fun isPreV11(): Boolean
        fun requestPermission(requestCode: Int)
        fun addRequestPermissionResultListener(listener: Shizuku.OnRequestPermissionResultListener)
        fun removeRequestPermissionResultListener(listener: Shizuku.OnRequestPermissionResultListener)
        fun addBinderReceivedListenerSticky(listener: Shizuku.OnBinderReceivedListener)
        fun addBinderDeadListener(listener: Shizuku.OnBinderDeadListener)
    }

    private object RealShizukuBridge : ShizukuBridge {
        override fun initSui(packageName: String) {
            Sui.init(packageName)
        }

        override fun pingBinder(): Boolean = Shizuku.pingBinder()
        override fun getUid(): Int = Shizuku.getUid()
        override fun checkSelfPermission(): Int = Shizuku.checkSelfPermission()
        override fun checkRemotePermission(permission: String): Int = Shizuku.checkRemotePermission(permission)
        override fun isPreV11(): Boolean = Shizuku.isPreV11()
        override fun requestPermission(requestCode: Int) = Shizuku.requestPermission(requestCode)
        override fun addRequestPermissionResultListener(listener: Shizuku.OnRequestPermissionResultListener) =
            Shizuku.addRequestPermissionResultListener(listener)

        override fun removeRequestPermissionResultListener(listener: Shizuku.OnRequestPermissionResultListener) {
            Shizuku.removeRequestPermissionResultListener(listener)
        }

        override fun addBinderReceivedListenerSticky(listener: Shizuku.OnBinderReceivedListener) =
            Shizuku.addBinderReceivedListenerSticky(listener)

        override fun addBinderDeadListener(listener: Shizuku.OnBinderDeadListener) =
            Shizuku.addBinderDeadListener(listener)
    }

    private class InFlightAuthRequest(
        val attemptId: String,
        val deferred: CompletableDeferred<AuthAttemptResult> = CompletableDeferred(),
        val dedupCount: AtomicInteger = AtomicInteger(0),
    )

    private const val DEFAULT_REQUEST_TIMEOUT_MS = 15_000L

    private val listeners = CopyOnWriteArraySet<RemoteAccessStateListener>()
    private val observingState = AtomicBoolean(false)
    private val suiInitialized = AtomicBoolean(false)
    private val requestCodeCounter = AtomicInteger(1000)
    private val requestLock = Any()

    private val binderReceivedCount = AtomicInteger(0)
    private val binderDeadCount = AtomicInteger(0)
    private val lastBinderReceivedMs = AtomicLong(-1L)
    private val lastBinderDeadMs = AtomicLong(-1L)

    @Volatile
    private var lastPingOk: Boolean? = null

    @Volatile
    private var inFlightRequest: InFlightAuthRequest? = null

    @Volatile
    private var bridge: ShizukuBridge = RealShizukuBridge

    @Volatile
    private var requestTimeoutMs: Long = DEFAULT_REQUEST_TIMEOUT_MS

    @Volatile
    private var clockMsProvider: () -> Long = ::defaultMonotonicMs

    fun initSui(packageName: String) {
        if (!suiInitialized.compareAndSet(false, true)) return
        try {
            bridge.initSui(packageName)
        } catch (e: Exception) {
            Timber.e(e, "Sui.init failed")
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "sui_init_failed",
                outcome = "FAILED",
                evidence = mapOf("exception" to e.javaClass.simpleName),
            )
        }
    }

    fun isShizukuAvailable(): Boolean = isAvailable()

    /** Shizuku 服务的 uid，即经它拉起的进程的身份；不可用返回 null */
    fun serverUid(): Int? {
        if (!isAvailable()) return null
        return try {
            bridge.getUid()
        } catch (e: Exception) {
            Timber.w(e, "Shizuku.getUid failed")
            null
        }
    }

    /** ColorOS 等 ROM 开启权限监控时会拦截 shell 的 GRANT_RUNTIME_PERMISSIONS；Root 或异常按未受限处理 */
    fun isGrantRuntimePermissionsDenied(): Boolean {
        if (!isGranted()) return false
        val uid = serverUid() ?: return false
        if (uid == 0) return false
        return try {
            bridge.checkRemotePermission("android.permission.GRANT_RUNTIME_PERMISSIONS") ==
                PackageManager.PERMISSION_DENIED
        } catch (e: Exception) {
            Timber.w(e, "Shizuku.checkRemotePermission failed")
            false
        }
    }

    override fun isAvailable(): Boolean {
        return try {
            val alive = bridge.pingBinder()
            lastPingOk = alive
            alive
        } catch (e: Exception) {
            lastPingOk = false
            Timber.e(e, "Error pinging Shizuku binder")
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ping_error",
                outcome = "FAILED",
                errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                evidence = mapOf("exception" to e.javaClass.simpleName),
            )
            false
        }
    }

    override fun isGranted(): Boolean {
        if (!isAvailable()) {
            return false
        }
        return try {
            bridge.checkSelfPermission() == PackageManager.PERMISSION_GRANTED
        } catch (e: Exception) {
            Timber.w(e, "Error checking Shizuku permission")
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_check_error",
                outcome = "FAILED",
                evidence = mapOf("exception" to e.javaClass.simpleName),
            )
            false
        }
    }

    override suspend fun requestPermission(): Boolean = requestPermissionDetailed().granted

    /**
     * 发起带结构化诊断与单飞去重的 Shizuku 授权请求（AUTH-01）。
     *
     * 不变量：
     * 1. 同一时刻最多存在一个在途 Shizuku 弹窗请求，并发点击复用同一 attemptId 与结果，不重复弹窗；
     * 2. listener 必在 finally 中移除，杜绝异常/超时/取消导致的泄漏或卡死；
     * 3. 等待回调超时后立即复查当前权限：若已授权则返回 RECOVERED_ON_TIMEOUT 并保留恢复事件。
     */
    suspend fun requestPermissionDetailed(attemptId: String? = null): AuthAttemptResult {
        ensureStateObservation()

        val existing: InFlightAuthRequest?
        val mine: InFlightAuthRequest?
        synchronized(requestLock) {
            val current = inFlightRequest
            if (current != null && !current.deferred.isCompleted) {
                existing = current
                mine = null
            } else {
                val created = InFlightAuthRequest(attemptId ?: ServiceBootLogger.nextAttemptId("auth"))
                inFlightRequest = created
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
                    "deduplicatedCount" to deduped.toString(),
                ),
            )
            return existing.deferred.await()
        }

        val active = mine!!
        val startMs = safeNowMs()
        return try {
            val result = executePermissionRequest(active, startMs)
            active.deferred.complete(result)
            ServiceBootLogger.publishAuthAttempt(result)
            result
        } catch (e: CancellationException) {
            val elapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
            val endEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = active.attemptId,
                outcome = "CANCELLED",
                durationMs = elapsed,
                evidence = binderDiagnosticsEvidence(extra = mapOf("reason" to "caller_cancelled")),
                critical = true,
            )
            val cancelledResult = AuthAttemptResult(
                attemptId = active.attemptId,
                backend = backend,
                granted = false,
                outcome = AuthAttemptOutcome.CANCELLED,
                deduplicatedCount = active.dedupCount.get(),
                durationMs = elapsed,
                eventId = endEvent.eventId,
            )
            active.deferred.complete(cancelledResult)
            ServiceBootLogger.publishAuthAttempt(cancelledResult)
            throw e
        } finally {
            synchronized(requestLock) {
                if (inFlightRequest === active) {
                    inFlightRequest = null
                }
            }
        }
    }

    private suspend fun executePermissionRequest(
        request: InFlightAuthRequest,
        startMs: Long,
    ): AuthAttemptResult {
        val attemptId = request.attemptId
        val available = isAvailable()
        val preCheckGranted = if (available) isGranted() else false
        ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "permission_checked",
            attemptId = attemptId,
            outcome = if (preCheckGranted) "SUCCEEDED" else "STARTED",
            evidence = binderDiagnosticsEvidence(
                extra = mapOf(
                    "trigger" to "pre_request",
                    "available" to available.toString(),
                    "granted" to preCheckGranted.toString(),
                ),
            ),
        )

        if (!available) {
            val elapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
            val endEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "FAILED",
                errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                durationMs = elapsed,
                evidence = binderDiagnosticsEvidence(),
                nextAction = "OPEN_SHIZUKU_AND_CHECK_SERVICE",
                critical = true,
            )
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = false,
                outcome = AuthAttemptOutcome.BINDER_PENDING,
                errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                deduplicatedCount = request.dedupCount.get(),
                durationMs = elapsed,
                eventId = endEvent.eventId,
                nextAction = "OPEN_SHIZUKU_AND_CHECK_SERVICE",
            )
        }

        val isPreV11 = runCatching { bridge.isPreV11() }.getOrDefault(false)
        if (isPreV11 || preCheckGranted) {
            notifyStateChanged()
            val elapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
            val endEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "SUCCEEDED",
                durationMs = elapsed,
                evidence = binderDiagnosticsEvidence(
                    extra = mapOf(
                        "alreadyGranted" to preCheckGranted.toString(),
                        "preV11" to isPreV11.toString(),
                    ),
                ),
                critical = true,
            )
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = true,
                outcome = AuthAttemptOutcome.ALREADY_GRANTED,
                deduplicatedCount = request.dedupCount.get(),
                durationMs = elapsed,
                eventId = endEvent.eventId,
            )
        }

        val requestCode = nextRequestCode()
        val callbackDeferred = CompletableDeferred<Boolean>()
        val permissionListener = Shizuku.OnRequestPermissionResultListener { code, result ->
            if (code == requestCode) {
                val granted = result == PackageManager.PERMISSION_GRANTED
                Timber.d("Permission result: code=%d, granted=%s", code, granted)
                callbackDeferred.complete(granted)
            }
        }

        val callbackOutcome: Boolean? = try {
            bridge.addRequestPermissionResultListener(permissionListener)
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_requested",
                attemptId = attemptId,
                outcome = "STARTED",
                evidence = binderDiagnosticsEvidence(
                    extra = mapOf(
                        "requestCode" to requestCode.toString(),
                        "timeoutMs" to requestTimeoutMs.toString(),
                    ),
                ),
                critical = true,
            )
            Timber.d("Requesting Shizuku permission with code=%d", requestCode)
            bridge.requestPermission(requestCode)
            withTimeoutOrNull(requestTimeoutMs) {
                callbackDeferred.await()
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Throwable) {
            Timber.e(e, "Error requesting Shizuku permission")
            val elapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
            val errEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "FAILED",
                errorCode = AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                durationMs = elapsed,
                evidence = binderDiagnosticsEvidence(
                    extra = mapOf(
                        "requestCode" to requestCode.toString(),
                        "exception" to e.javaClass.simpleName,
                    ),
                ),
                nextAction = "RETRY_AUTH_OR_RESTART_SHIZUKU",
                critical = true,
            )
            notifyStateChanged()
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = false,
                outcome = AuthAttemptOutcome.REQUEST_ERROR,
                errorCode = AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                deduplicatedCount = request.dedupCount.get(),
                durationMs = elapsed,
                eventId = errEvent.eventId,
                nextAction = "RETRY_AUTH_OR_RESTART_SHIZUKU",
            )
        } finally {
            // 无论回调到达、超时、同步抛错还是协程取消，都强制摘除 listener 防止泄漏
            runCatching { bridge.removeRequestPermissionResultListener(permissionListener) }
                .onFailure { Timber.w(it, "removeRequestPermissionResultListener failed") }
        }

        if (callbackOutcome != null) {
            val elapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_callback_received",
                attemptId = attemptId,
                outcome = if (callbackOutcome) "SUCCEEDED" else "FAILED",
                errorCode = if (callbackOutcome) null else AuthAndPiErrorCodes.AUTH_DENIED,
                durationMs = elapsed,
                evidence = mapOf(
                    "requestCode" to requestCode.toString(),
                    "granted" to callbackOutcome.toString(),
                ),
                critical = true,
            )
            val endEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = if (callbackOutcome) "SUCCEEDED" else "FAILED",
                errorCode = if (callbackOutcome) null else AuthAndPiErrorCodes.AUTH_DENIED,
                durationMs = elapsed,
                evidence = binderDiagnosticsEvidence(
                    extra = mapOf(
                        "requestCode" to requestCode.toString(),
                        "deduplicatedCount" to request.dedupCount.get().toString(),
                    ),
                ),
                nextAction = if (callbackOutcome) null else "GRANT_IN_SHIZUKU_MANAGER",
                critical = true,
            )
            notifyStateChanged()
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = callbackOutcome,
                outcome = if (callbackOutcome) AuthAttemptOutcome.GRANTED else AuthAttemptOutcome.DENIED,
                errorCode = if (callbackOutcome) null else AuthAndPiErrorCodes.AUTH_DENIED,
                deduplicatedCount = request.dedupCount.get(),
                durationMs = elapsed,
                eventId = endEvent.eventId,
                nextAction = if (callbackOutcome) null else "GRANT_IN_SHIZUKU_MANAGER",
            )
        }

        // 回调超时：必须立即复查真实权限状态，避免“已授权但丢回调”导致误报或空转
        val timeoutElapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
        val timeoutEvent = ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "auth_callback_timeout",
            attemptId = attemptId,
            outcome = "FAILED",
            errorCode = AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT,
            durationMs = timeoutElapsed,
            evidence = binderDiagnosticsEvidence(
                extra = mapOf(
                    "requestCode" to requestCode.toString(),
                    "timeoutMs" to requestTimeoutMs.toString(),
                ),
            ),
            critical = true,
        )

        val recheckAvailable = isAvailable()
        val recheckGranted = recheckAvailable && isGranted()
        ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "permission_checked",
            attemptId = attemptId,
            outcome = if (recheckGranted) "SUCCEEDED" else "FAILED",
            causeEventId = timeoutEvent.eventId,
            evidence = binderDiagnosticsEvidence(
                extra = mapOf(
                    "trigger" to "timeout_recheck",
                    "available" to recheckAvailable.toString(),
                    "granted" to recheckGranted.toString(),
                ),
            ),
            critical = true,
        )

        val finalElapsed = (safeNowMs() - startMs).coerceAtLeast(0L)
        if (recheckGranted) {
            val recoveryEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_recovered",
                attemptId = attemptId,
                outcome = "RECOVERED",
                errorCode = AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT,
                causeEventId = timeoutEvent.eventId,
                durationMs = finalElapsed,
                evidence = binderDiagnosticsEvidence(
                    extra = mapOf(
                        "recoveryTrigger" to "timeout_recheck",
                        "recheckGranted" to "true",
                        "requestCode" to requestCode.toString(),
                    ),
                ),
                critical = true,
            )
            notifyStateChanged()
            return AuthAttemptResult(
                attemptId = attemptId,
                backend = backend,
                granted = true,
                outcome = AuthAttemptOutcome.RECOVERED_ON_TIMEOUT,
                errorCode = AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT,
                recovered = true,
                deduplicatedCount = request.dedupCount.get(),
                durationMs = finalElapsed,
                eventId = recoveryEvent.eventId,
            )
        }

        val finalErrorCode = if (!recheckAvailable) {
            AuthAndPiErrorCodes.AUTH_BINDER_PENDING
        } else {
            AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT
        }
        val finalOutcome = if (!recheckAvailable) {
            AuthAttemptOutcome.BINDER_PENDING
        } else {
            AuthAttemptOutcome.CALLBACK_TIMEOUT
        }
        val nextAction = if (!recheckAvailable) {
            "OPEN_SHIZUKU_AND_CHECK_SERVICE"
        } else {
            "GRANT_IN_SHIZUKU_AND_RETURN"
        }
        val endEvent = ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "auth_ended",
            attemptId = attemptId,
            outcome = "FAILED",
            errorCode = finalErrorCode,
            causeEventId = timeoutEvent.eventId,
            durationMs = finalElapsed,
            evidence = binderDiagnosticsEvidence(
                extra = mapOf(
                    "recheckAvailable" to recheckAvailable.toString(),
                    "recheckGranted" to "false",
                    "requestCode" to requestCode.toString(),
                ),
            ),
            nextAction = nextAction,
            critical = true,
        )
        notifyStateChanged()
        return AuthAttemptResult(
            attemptId = attemptId,
            backend = backend,
            granted = false,
            outcome = finalOutcome,
            errorCode = finalErrorCode,
            deduplicatedCount = request.dedupCount.get(),
            durationMs = finalElapsed,
            eventId = endEvent.eventId,
            nextAction = nextAction,
        )
    }

    suspend fun <T> requireShizukuPermissionGranted(action: suspend () -> T): T {
        val permission = requestPermission()
        if (!permission) {
            throw IllegalStateException("request shizuku permission failed")
        }
        return action()
    }

    override fun addStateListener(listener: RemoteAccessStateListener) {
        ensureStateObservation()
        listeners += listener
    }

    override fun removeStateListener(listener: RemoteAccessStateListener) {
        listeners -= listener
    }

    internal fun binderDiagnosticsEvidence(extra: Map<String, String> = emptyMap()): Map<String, String> = buildMap {
        put("backend", backend.name)
        put("pingOk", lastPingOk?.toString() ?: "unknown")
        put("binderReceivedCount", binderReceivedCount.get().toString())
        put("binderDeadCount", binderDeadCount.get().toString())
        lastBinderReceivedMs.get().takeIf { it >= 0L }?.let { put("lastBinderReceivedElapsedMs", it.toString()) }
        lastBinderDeadMs.get().takeIf { it >= 0L }?.let { put("lastBinderDeadElapsedMs", it.toString()) }
        putAll(extra)
    }

    internal fun installTestBridge(
        bridge: ShizukuBridge,
        timeoutMs: Long = DEFAULT_REQUEST_TIMEOUT_MS,
        clockMs: () -> Long = ::defaultMonotonicMs,
    ) {
        synchronized(requestLock) {
            inFlightRequest = null
            this.bridge = bridge
            this.requestTimeoutMs = timeoutMs
            this.clockMsProvider = clockMs
            observingState.set(false)
            suiInitialized.set(false)
            binderReceivedCount.set(0)
            binderDeadCount.set(0)
            lastBinderReceivedMs.set(-1L)
            lastBinderDeadMs.set(-1L)
            lastPingOk = null
            listeners.clear()
        }
    }

    internal fun resetToDefaultBridge() {
        installTestBridge(RealShizukuBridge, DEFAULT_REQUEST_TIMEOUT_MS, ::defaultMonotonicMs)
    }

    private fun ensureStateObservation() {
        if (!observingState.compareAndSet(false, true)) {
            return
        }
        runCatching {
            bridge.addBinderReceivedListenerSticky {
                val count = binderReceivedCount.incrementAndGet()
                val nowMs = safeNowMs()
                lastBinderReceivedMs.set(nowMs)
                Timber.d("Shizuku binder received (#%d)", count)
                ServiceBootLogger.record(
                    source = "auth",
                    stage = "auth",
                    event = "binder_received",
                    outcome = "SUCCEEDED",
                    evidence = mapOf(
                        "backend" to backend.name,
                        "binderReceivedCount" to count.toString(),
                    ),
                )
                notifyStateChanged()
            }
            bridge.addBinderDeadListener {
                val count = binderDeadCount.incrementAndGet()
                val nowMs = safeNowMs()
                lastBinderDeadMs.set(nowMs)
                lastPingOk = false
                Timber.d("Shizuku binder dead (#%d)", count)
                ServiceBootLogger.record(
                    source = "auth",
                    stage = "auth",
                    event = "binder_dead",
                    outcome = "FAILED",
                    errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                    evidence = mapOf(
                        "backend" to backend.name,
                        "binderDeadCount" to count.toString(),
                    ),
                    critical = true,
                )
                notifyStateChanged()
            }
        }.onFailure {
            observingState.set(false)
            Timber.w(it, "Failed to register Shizuku binder listeners")
        }
    }

    private fun nextRequestCode(): Int {
        val next = requestCodeCounter.incrementAndGet()
        if (next >= 60_000) {
            requestCodeCounter.compareAndSet(next, 1000)
        }
        return next
    }

    private fun safeNowMs(): Long = runCatching { clockMsProvider() }.getOrElse { defaultMonotonicMs() }

    private fun defaultMonotonicMs(): Long = runCatching { SystemClock.elapsedRealtime() }
        .getOrElse { System.nanoTime() / 1_000_000L }

    private fun notifyStateChanged() {
        listeners.forEach { listener ->
            runCatching { listener.onStateChanged(backend) }
                .onFailure { Timber.w(it, "notifyStateChanged failed") }
        }
    }
}
