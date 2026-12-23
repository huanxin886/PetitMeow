package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.BotBridge
import com.aliothmoon.maafw.bot.BotCapabilities
import com.aliothmoon.maafw.bot.BotForegroundBridge
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.bot.BotTransportMode
import com.aliothmoon.maafw.bot.BotWebSocketConnector
import com.aliothmoon.maafw.bot.BotWebSocketListener
import com.aliothmoon.maafw.bot.BotWebSocketSession
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.enabledProviderIds
import com.aliothmoon.maafw.notification.toPrefBoolean
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.decodeFromJsonElement
import timber.log.Timber
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * QQ 官方 Bot 私聊 WebSocket Gateway 管理器（实现统一 [BotBridge] 契约）。
 *
 * 核心约束：
 * 1. **严格零静默联网**：仅在渠道启用（`"QQBot" in enabledProviders`）+ `qqBotCommandListenerEnabled == true`
 *    + `appId` 与 `appSecret` 均非空且未进入应用停机时，才发起 `GET /gateway` 与 WSS 连接；
 * 2. **完整协议状态机**：`op=10 Hello` -> `op=2 Identify` (`intents = 1 shl 25`) / `op=6 Resume` ->
 *    `op=0 READY/RESUMED/C2C_MESSAGE_CREATE`、`op=1/11` 心跳与漏 ACK 断连、`op=7 Reconnect`、`op=9 Invalid Session`；
 * 3. **精准关闭码策略**：`4014`/`4914`/`4915` 及协议错码立即停止重连并暴露清晰告警，
 *    `4009` 尝试 Resume，瞬态网络故障采用指数退避；
 * 4. **全指令终态准确计数**：使用 `outcome.countsAsHandledCommand` 统计全部已鉴权/已路由指令结果；
 * 5. **退出立即清理**：关闭开关或 App 停机时立即关闭 WS 并停止前台保活，绝不改写持久化开关。
 */
class QqBotGatewayManager(
    private val settingsManager: NotificationSettingsManager,
    private val secretStore: QqBotSecretStore,
    private val tokenManager: QqBotTokenManager,
    private val apiClient: QqBotApiClient,
    private val commandHandler: QqBotCommandHandler,
    private val wsConnector: BotWebSocketConnector,
    private val foregroundBridge: BotForegroundBridge,
    private val appScope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
    private val backoffScheduleMs: List<Long> = DEFAULT_BACKOFF_MS,
    private val delayFn: suspend (Long) -> Unit = { ms -> delay(ms) },
    private val isAppShuttingDown: () -> Boolean = { AppShutdownCoordinator.isShuttingDown },
) : BotBridge {
    override val platformId: String = BotPlatformIds.QQ

    override val capabilities: BotCapabilities = BotCapabilities(
        transportMode = BotTransportMode.WEBSOCKET,
        supportsButtons = true,
        supportsProactivePush = true,
        supportsPassiveReply = true,
    )

    private val started = AtomicBoolean(false)
    private val runtimeStopped = AtomicBoolean(false)
    private val lifecycleMutex = Mutex()
    private val commandCounter = AtomicLong(0L)
    /** 单调连接代次：隔离跨代重连/关闭，防止旧连接协程覆写新状态或误关新 Socket。 */
    private val connectionGen = AtomicLong(0L)
    private val activeSocketRef = AtomicReference<BotWebSocketSession?>(null)

    @Volatile
    private var observeJob: Job? = null

    @Volatile
    private var connectionJob: Job? = null

    @Volatile
    private var activeKey: ConnectionKey? = null

    @Volatile
    private var latestSettings: NotificationSettings = NotificationSettings()

    private val _state = MutableStateFlow(QqBotGatewayState())
    val state: StateFlow<QqBotGatewayState> = _state.asStateFlow()

    private val _statusFlow = MutableStateFlow(QqBotGatewayState().toBotSessionSnapshot(updatedAtMs = 0L))
    override val statusFlow: StateFlow<BotSessionSnapshot> = _statusFlow.asStateFlow()

    private data class ConnectionKey(
        val appId: String,
        val secretFingerprint: String,
        val sandbox: Boolean,
    )

    private sealed interface SessionEndSignal {
        data object ReconnectResume : SessionEndSignal
        data class InvalidSession(val resumable: Boolean) : SessionEndSignal
        data object HeartbeatTimeout : SessionEndSignal
        data class Closed(val code: Int, val reason: String) : SessionEndSignal
        data class Failure(val error: Throwable, val httpCode: Int?) : SessionEndSignal
    }

    private fun publishState(transform: (QqBotGatewayState) -> QqBotGatewayState) {
        var nextState: QqBotGatewayState? = null
        _state.update { current ->
            transform(current).also { nextState = it }
        }
        nextState?.let { updated ->
            _statusFlow.value = updated.toBotSessionSnapshot()
        }
    }

    private fun setState(next: QqBotGatewayState) {
        _state.value = next
        _statusFlow.value = next.toBotSessionSnapshot()
    }

    override fun start() = setup()

    override fun stop() = shutdownRuntime()

    override fun reconnect() = retryNow()

    override fun disableByUser() = disableListenerByUser()

    /** 幂等启动配置订阅；默认配置关闭时零联网、零 FGS 启动。 */
    fun setup() {
        if (runtimeStopped.get() || isAppShuttingDown()) return
        if (!started.compareAndSet(false, true)) return
        observeJob = appScope.launch(ioDispatcher) {
            combine(
                settingsManager.settings,
                secretStore.secretFingerprintFlow,
            ) { settings, secretFp -> settings to secretFp }
                .collect { (settings, secretFp) ->
                    reconcile(settings, secretFp)
                }
        }
    }

    /** 立即按当前配置同步一次（主要用于受控场景或单测）。 */
    suspend fun syncNow() {
        val settings = settingsManager.current()
        reconcile(settings, secretStore.secretFingerprint())
    }

    /** 手动触发一次重连（例如用户在修复 QQ 开放平台白名单/权限后点击重试）。 */
    fun retryNow() {
        if (runtimeStopped.get() || isAppShuttingDown()) return
        appScope.launch(ioDispatcher) {
            lifecycleMutex.withLock {
                stopConnectionLocked()
                activeKey = null
            }
            val settings = settingsManager.current()
            reconcile(settings, secretStore.secretFingerprint())
        }
    }

    /** 通知栏「停止监听」快捷动作：持久化关闭指令监听开关并立即断连停止 FGS。 */
    fun disableListenerByUser() {
        appScope.launch(ioDispatcher) {
            runCatching {
                settingsManager.update { it.copy(qqBotCommandListenerEnabled = "false") }
            }
            lifecycleMutex.withLock {
                stopConnectionLocked()
                activeKey = null
                setState(
                    QqBotGatewayState(
                        phase = QqBotGatewayPhase.DISABLED,
                        receivedCommands = commandCounter.get(),
                    ),
                )
                runCatching { foregroundBridge.stopForeground() }
            }
        }
    }

    /** 由前台保活服务回调，同步真实 FGS 保活/降级态（非活跃态下恒清零防状态漂移）。 */
    fun onForegroundServiceStateChanged(active: Boolean, degraded: Boolean = false) {
        publishState { current ->
            if (!current.isActiveOrConnecting) {
                current.copy(fgsActive = false, fgsDegraded = false)
            } else {
                current.copy(fgsActive = active, fgsDegraded = degraded)
            }
        }
    }

    /** 当前是否仍应保持前台保活服务存活。 */
    fun shouldServiceStayAlive(): Boolean =
        !runtimeStopped.get() && !isAppShuttingDown() && _state.value.isActiveOrConnecting

    /** 应用划卡退出或崩溃时的运行期停机入口：立即断开 WS 与停止 FGS，绝不改写持久化开关。 */
    fun shutdownRuntime() {
        runtimeStopped.set(true)
        connectionGen.incrementAndGet()
        observeJob?.cancel()
        observeJob = null
        started.set(false)
        connectionJob?.cancel()
        connectionJob = null
        activeKey = null
        val sock = activeSocketRef.getAndSet(null)
        runCatching { sock?.close(1000, "app_shutdown") }
        publishState {
            it.copy(
                phase = QqBotGatewayPhase.DISABLED,
                fgsActive = false,
                fgsDegraded = false,
            )
        }
        runCatching { foregroundBridge.stopForeground() }
        Timber.i("QqBotGatewayManager: runtime shut down (persisted settings unchanged)")
    }

    internal suspend fun reconcile(settings: NotificationSettings, secretFingerprint: String) {
        lifecycleMutex.withLock {
            latestSettings = settings
            val providerEnabled = QqBotApiEndpoints.PROVIDER_ID in settings.enabledProviderIds()
            val listenerEnabled = settings.qqBotCommandListenerEnabled.toPrefBoolean()

            if (!providerEnabled || !listenerEnabled || runtimeStopped.get() || isAppShuttingDown()) {
                stopConnectionLocked()
                activeKey = null
                setState(
                    QqBotGatewayState(
                        phase = QqBotGatewayPhase.DISABLED,
                        receivedCommands = commandCounter.get(),
                    ),
                )
                runCatching { foregroundBridge.stopForeground() }
                return@withLock
            }

            val appId = settings.qqBotAppId.trim()
            if (appId.isEmpty() || secretFingerprint.isEmpty()) {
                stopConnectionLocked()
                activeKey = null
                setState(
                    QqBotGatewayState(
                        phase = QqBotGatewayPhase.MISSING_CONFIG,
                        lastError = uiTextOf(
                            if (appId.isEmpty()) R.string.notification_err_qqbot_appid_empty
                            else R.string.notification_err_qqbot_secret_empty,
                        ),
                        receivedCommands = commandCounter.get(),
                    ),
                )
                runCatching { foregroundBridge.stopForeground() }
                return@withLock
            }

            val desiredKey = ConnectionKey(
                appId = appId,
                secretFingerprint = secretFingerprint,
                sandbox = settings.qqBotSandbox.toPrefBoolean(),
            )
            if (desiredKey == activeKey && connectionJob?.isActive == true) {
                // 仅更新 ownerOpenId / markdownMode / templateId 等参数时零中断热生效
                return@withLock
            }

            stopConnectionLocked()
            activeKey = desiredKey
            val gen = connectionGen.incrementAndGet()

            // 先置 CONNECTING 再启动 FGS，避免服务 onCreate() 校验 shouldServiceStayAlive() 时读到旧 DISABLED 自杀
            setState(
                QqBotGatewayState(
                    phase = QqBotGatewayPhase.CONNECTING,
                    fgsActive = _state.value.fgsActive,
                    fgsDegraded = false,
                    lastError = null,
                    closeCode = null,
                    receivedCommands = commandCounter.get(),
                ),
            )
            val fgsRequested = runCatching { foregroundBridge.startForeground() }.getOrDefault(false)
            if (!fgsRequested) {
                publishState { it.copy(fgsActive = false, fgsDegraded = true) }
            }

            if (runtimeStopped.get() || isAppShuttingDown() || connectionGen.get() != gen) {
                runCatching { foregroundBridge.stopForeground() }
                return@withLock
            }

            connectionJob = appScope.launch(ioDispatcher) {
                runConnectionLoop(desiredKey, gen)
            }
        }
    }

    private fun stopConnectionLocked() {
        connectionGen.incrementAndGet()
        connectionJob?.cancel()
        connectionJob = null
        val sock = activeSocketRef.getAndSet(null)
        runCatching { sock?.close(1000, "reconcile_stop") }
    }

    private suspend fun runConnectionLoop(key: ConnectionKey, gen: Long) {
        var sessionId: String? = null
        var lastSeq: Long? = null
        var shouldResume = false
        var backoffIndex = 0

        while (isGenerationActive(gen)) {
            val appSecret = secretStore.readAppSecretOrNull()?.trim().orEmpty()
            if (appSecret.isEmpty()) {
                enterFatalStop(gen, uiTextOf(R.string.notification_err_qqbot_secret_empty), closeCode = null)
                return
            }
            val credentials = QqBotCredentials(
                appId = key.appId,
                appSecret = appSecret,
                secretFingerprint = key.secretFingerprint,
            )

            val tokenRes = tokenManager.getAccessToken(credentials)
            if (!isGenerationActive(gen)) return
            val accessToken = when (tokenRes) {
                is QqBotTokenResult.Success -> tokenRes.accessToken
                is QqBotTokenResult.Failed -> {
                    enterFatalStop(gen, tokenRes.message, closeCode = tokenRes.errCode)
                    return
                }
                is QqBotTokenResult.Transient -> {
                    val waitMs = nextBackoffMs(backoffIndex++)
                    updateReconnecting(gen, tokenRes.message, closeCode = tokenRes.errCode)
                    delayFn(waitMs)
                    continue
                }
            }

            val gatewayRes = apiClient.getGatewayUrl(credentials, sandbox = key.sandbox)
            if (!isGenerationActive(gen)) return
            val wsUrl = when (gatewayRes) {
                is QqBotGatewayUrlResult.Success -> gatewayRes.url
                is QqBotGatewayUrlResult.Failed -> {
                    enterFatalStop(gen, gatewayRes.message, closeCode = gatewayRes.errCode)
                    return
                }
                is QqBotGatewayUrlResult.Transient -> {
                    val waitMs = nextBackoffMs(backoffIndex++)
                    updateReconnecting(gen, gatewayRes.message, closeCode = gatewayRes.errCode)
                    delayFn(waitMs)
                    continue
                }
            }

            val outcome = runSingleWebSocketSession(
                gen = gen,
                wsUrl = wsUrl,
                accessToken = accessToken,
                credentials = credentials,
                initialSessionId = if (shouldResume) sessionId else null,
                initialSeq = if (shouldResume) lastSeq else null,
                onReady = { newSessionId ->
                    if (connectionGen.get() != gen) return@runSingleWebSocketSession
                    sessionId = newSessionId
                    shouldResume = false
                    backoffIndex = 0
                    publishState {
                        if (connectionGen.get() != gen) it
                        else it.copy(phase = QqBotGatewayPhase.CONNECTED, lastError = null, closeCode = null)
                    }
                },
                onResumed = {
                    if (connectionGen.get() != gen) return@runSingleWebSocketSession
                    shouldResume = false
                    backoffIndex = 0
                    publishState {
                        if (connectionGen.get() != gen) it
                        else it.copy(phase = QqBotGatewayPhase.CONNECTED, lastError = null, closeCode = null)
                    }
                },
                onSeqAdvanced = { seq ->
                    if (connectionGen.get() == gen) lastSeq = seq
                },
            )

            if (!isGenerationActive(gen)) return

            when (outcome) {
                SessionEndSignal.ReconnectResume -> {
                    shouldResume = sessionId != null && lastSeq != null
                    updateReconnecting(gen, null, closeCode = null)
                    delayFn(RESUME_SHORT_DELAY_MS)
                }
                is SessionEndSignal.InvalidSession -> {
                    if (!outcome.resumable) {
                        sessionId = null
                        lastSeq = null
                        shouldResume = false
                        tokenManager.invalidate(accessToken)
                    } else {
                        shouldResume = sessionId != null && lastSeq != null
                    }
                    val waitMs = nextBackoffMs(backoffIndex++)
                    updateReconnecting(gen, null, closeCode = null)
                    delayFn(waitMs)
                }
                SessionEndSignal.HeartbeatTimeout -> {
                    shouldResume = sessionId != null && lastSeq != null
                    val waitMs = nextBackoffMs(backoffIndex++)
                    updateReconnecting(gen, uiTextOf(R.string.notification_err_network), closeCode = null)
                    delayFn(waitMs)
                }
                is SessionEndSignal.Closed -> {
                    val code = outcome.code
                    if (code in QqBotWsCloseCode.FATAL_NON_RECOVERABLE) {
                        enterFatalStop(gen, QqBotWsFrames.mapFatalCloseCode(code), closeCode = code)
                        return
                    }
                    when (code) {
                        QqBotWsCloseCode.SESSION_EXPIRED -> {
                            shouldResume = sessionId != null && lastSeq != null
                            updateReconnecting(gen, null, closeCode = code)
                            delayFn(RESUME_SHORT_DELAY_MS)
                        }
                        QqBotWsCloseCode.INVALID_SESSION_ID,
                        QqBotWsCloseCode.INVALID_SEQ,
                        -> {
                            sessionId = null
                            lastSeq = null
                            shouldResume = false
                            val waitMs = nextBackoffMs(backoffIndex++)
                            updateReconnecting(gen, null, closeCode = code)
                            delayFn(waitMs)
                        }
                        QqBotWsCloseCode.RATE_LIMITED -> {
                            shouldResume = false
                            val waitMs = maxOf(RATE_LIMIT_MIN_BACKOFF_MS, nextBackoffMs(backoffIndex++))
                            updateReconnecting(gen, uiTextOf(R.string.notification_err_qqbot_rate_limited), closeCode = code)
                            delayFn(waitMs)
                        }
                        else -> {
                            shouldResume = sessionId != null && lastSeq != null
                            val waitMs = nextBackoffMs(backoffIndex++)
                            updateReconnecting(gen, null, closeCode = code)
                            delayFn(waitMs)
                        }
                    }
                }
                is SessionEndSignal.Failure -> {
                    shouldResume = sessionId != null && lastSeq != null
                    val waitMs = nextBackoffMs(backoffIndex++)
                    updateReconnecting(gen, uiTextOf(R.string.notification_err_network), closeCode = outcome.httpCode)
                    delayFn(waitMs)
                }
            }
        }
    }

    private suspend fun runSingleWebSocketSession(
        gen: Long,
        wsUrl: String,
        accessToken: String,
        credentials: QqBotCredentials,
        initialSessionId: String?,
        initialSeq: Long?,
        onReady: (String) -> Unit,
        onResumed: () -> Unit,
        onSeqAdvanced: (Long) -> Unit,
    ): SessionEndSignal = coroutineScope {
        val sessionScope = this
        val endSignal = CompletableDeferred<SessionEndSignal>()
        val pendingAcks = AtomicInteger(0)
        val seqRef = AtomicLong(initialSeq ?: -1L)
        val sessionRef = AtomicReference<BotWebSocketSession?>(null)
        val sessionDeferred = CompletableDeferred<BotWebSocketSession>()
        val heartbeatJobRef = AtomicReference<Job?>(null)
        val sessionClosed = AtomicBoolean(false)

        fun sendFrame(frame: String) {
            if (sessionClosed.get() || endSignal.isCompleted || connectionGen.get() != gen) return
            val immediate = sessionRef.get()
            if (immediate != null) {
                immediate.send(frame)
            } else {
                // 处理同步/极速回调在 connect() 返回前到达的场景，避免握手帧静默丢失
                sessionScope.launch(ioDispatcher) {
                    val bound = runCatching { sessionDeferred.await() }.getOrNull() ?: return@launch
                    if (!sessionClosed.get() && !endSignal.isCompleted && connectionGen.get() == gen) {
                        bound.send(frame)
                    }
                }
            }
        }

        fun closeSessionGracefully(code: Int, reason: String) {
            val immediate = sessionRef.get()
            if (immediate != null) {
                runCatching { immediate.close(code, reason) }
            } else {
                sessionScope.launch(ioDispatcher) {
                    val bound = runCatching { sessionDeferred.await() }.getOrNull() ?: return@launch
                    runCatching { bound.close(code, reason) }
                }
            }
        }

        val listener = object : BotWebSocketListener {
            override fun onOpen() {
                Timber.d("QqBotGatewayManager: websocket opened")
            }

            override fun onMessage(text: String) {
                if (sessionClosed.get() || connectionGen.get() != gen) return
                val payload = runCatching { qqBotJson.decodeFromString<QqBotWsPayload>(text) }.getOrNull() ?: return
                payload.s?.let { seq ->
                    seqRef.set(seq)
                    onSeqAdvanced(seq)
                }
                when (payload.op) {
                    QqBotWsOpcode.HELLO -> {
                        val helloObj = payload.d as? JsonObject
                        val intervalMs = helloObj?.readFlexibleLong("heartbeat_interval")
                            ?.coerceIn(MIN_HEARTBEAT_INTERVAL_MS, MAX_HEARTBEAT_INTERVAL_MS)
                            ?: DEFAULT_HEARTBEAT_INTERVAL_MS
                        if (!sessionClosed.get() && !endSignal.isCompleted && connectionGen.get() == gen) {
                            val newJob = sessionScope.launch(ioDispatcher) {
                                while (isActive && !sessionClosed.get() && !endSignal.isCompleted && connectionGen.get() == gen) {
                                    delayFn(intervalMs)
                                    if (sessionClosed.get() || endSignal.isCompleted || connectionGen.get() != gen) break
                                    if (pendingAcks.incrementAndGet() > MAX_MISSED_HEARTBEAT_ACKS) {
                                        Timber.w("QqBotGatewayManager: heartbeat ACK timeout, reconnecting")
                                        endSignal.complete(SessionEndSignal.HeartbeatTimeout)
                                        closeSessionGracefully(4000, "heartbeat_timeout")
                                        break
                                    }
                                    val seqValue = seqRef.get().takeIf { it >= 0L }
                                    sendFrame(QqBotWsFrames.buildHeartbeatPayload(seqValue))
                                }
                            }
                            heartbeatJobRef.getAndSet(newJob)?.cancel()
                            if (sessionClosed.get() || endSignal.isCompleted || connectionGen.get() != gen) {
                                heartbeatJobRef.compareAndSet(newJob, null)
                                newJob.cancel()
                            }
                        }

                        val handshake = if (initialSessionId != null && initialSeq != null) {
                            QqBotWsFrames.buildResumePayload(accessToken, initialSessionId, initialSeq)
                        } else {
                            QqBotWsFrames.buildIdentifyPayload(accessToken)
                        }
                        sendFrame(handshake)
                    }

                    QqBotWsOpcode.HEARTBEAT -> {
                        val seqValue = seqRef.get().takeIf { it >= 0L }
                        sendFrame(QqBotWsFrames.buildHeartbeatPayload(seqValue))
                    }

                    QqBotWsOpcode.HEARTBEAT_ACK -> pendingAcks.set(0)

                    QqBotWsOpcode.RECONNECT -> {
                        endSignal.complete(SessionEndSignal.ReconnectResume)
                        closeSessionGracefully(1000, "server_reconnect")
                    }

                    QqBotWsOpcode.INVALID_SESSION -> {
                        val resumable = (payload.d as? JsonPrimitive)?.booleanOrNull ?: false
                        endSignal.complete(SessionEndSignal.InvalidSession(resumable))
                        closeSessionGracefully(1000, "invalid_session")
                    }

                    QqBotWsOpcode.DISPATCH -> {
                        handleDispatch(gen, payload.t, payload.d, credentials, onReady, onResumed)
                    }
                }
            }

            override fun onClosing(code: Int, reason: String) {
                endSignal.complete(SessionEndSignal.Closed(code, reason))
            }

            override fun onClosed(code: Int, reason: String) {
                endSignal.complete(SessionEndSignal.Closed(code, reason))
            }

            override fun onFailure(error: Throwable, httpCode: Int?) {
                endSignal.complete(SessionEndSignal.Failure(error, httpCode))
            }
        }

        val session = try {
            wsConnector.connect(wsUrl, listener)
        } catch (e: CancellationException) {
            sessionClosed.set(true)
            sessionDeferred.cancel()
            throw e
        } catch (t: Throwable) {
            sessionClosed.set(true)
            sessionDeferred.cancel()
            return@coroutineScope SessionEndSignal.Failure(t, httpCode = null)
        }

        sessionRef.set(session)
        sessionDeferred.complete(session)
        activeSocketRef.set(session)

        // 双检：若 connect 期间已切代或停机，立即回收自身 session 且绝不触碰新代 session
        if (connectionGen.get() != gen || runtimeStopped.get() || isAppShuttingDown()) {
            sessionClosed.set(true)
            heartbeatJobRef.getAndSet(null)?.cancel()
            activeSocketRef.compareAndSet(session, null)
            runCatching { session.close(1000, "stale_generation") }
            return@coroutineScope SessionEndSignal.Closed(1000, "stale_generation")
        }

        try {
            endSignal.await()
        } catch (e: CancellationException) {
            runCatching { session.close(1000, "cancelled") }
            throw e
        } finally {
            sessionClosed.set(true)
            heartbeatJobRef.getAndSet(null)?.cancel()
            activeSocketRef.compareAndSet(session, null)
        }
    }

    private fun handleDispatch(
        gen: Long,
        eventType: String?,
        data: kotlinx.serialization.json.JsonElement?,
        credentials: QqBotCredentials,
        onReady: (String) -> Unit,
        onResumed: () -> Unit,
    ) {
        if (connectionGen.get() != gen) return
        when (eventType) {
            "READY" -> {
                val sid = (data as? JsonObject)?.readString("session_id").orEmpty()
                Timber.i("QqBotGatewayManager: gateway READY")
                onReady(sid)
            }

            "RESUMED" -> {
                Timber.i("QqBotGatewayManager: gateway RESUMED")
                onResumed()
            }

            "C2C_MESSAGE_CREATE" -> {
                val eventObj = data ?: return
                val event = runCatching {
                    qqBotJson.decodeFromJsonElement<QqBotC2CMessageEvent>(eventObj)
                }.getOrNull() ?: return
                val snapshotSettings = latestSettings
                appScope.launch(ioDispatcher) {
                    if (connectionGen.get() != gen || runtimeStopped.get() || isAppShuttingDown()) return@launch
                    val outcome = try {
                        commandHandler.handleEvent(event, snapshotSettings, credentials)
                    } catch (e: CancellationException) {
                        throw e
                    } catch (err: Throwable) {
                        Timber.w(err, "QqBotGatewayManager: command dispatch failed")
                        null
                    }
                    // 使用统一语义属性覆盖全部 14 类已鉴权/已路由指令结果（补齐流查看/切换/任务增改/单跑计数）；
                    // 在 update lambda 内读取单调 commandCounter.get()，避免并发协程乱序以旧计数覆写新计数
                    if (outcome != null && outcome.countsAsHandledCommand) {
                        commandCounter.incrementAndGet()
                        publishState { it.copy(receivedCommands = commandCounter.get()) }
                    }
                }
            }

            "INTERACTION_CREATE" -> {
                val eventObj = data ?: return
                val interaction = runCatching {
                    qqBotJson.decodeFromJsonElement<QqBotInteractionEvent>(eventObj)
                }.getOrNull() ?: return
                Timber.d(
                    "QqBotGatewayManager: interaction event observed (chatType=%d, hasButton=%s)",
                    interaction.chatType,
                    interaction.data?.buttonId?.isNotBlank() == true,
                )
            }
        }
    }

    private suspend fun isGenerationActive(gen: Long): Boolean =
        connectionGen.get() == gen && coroutineContextActive() && !runtimeStopped.get() && !isAppShuttingDown()

    private fun enterFatalStop(gen: Long, error: UiText, closeCode: Int?) {
        if (connectionGen.get() != gen || runtimeStopped.get() || isAppShuttingDown()) return
        Timber.w("QqBotGatewayManager: fatal gateway error (closeCode=%s), stopping auto-reconnect", closeCode)
        publishState { current ->
            if (connectionGen.get() != gen || runtimeStopped.get() || isAppShuttingDown()) {
                current
            } else {
                QqBotGatewayState(
                    phase = QqBotGatewayPhase.ERROR_STOPPED,
                    fgsActive = false,
                    fgsDegraded = false,
                    lastError = error,
                    closeCode = closeCode,
                    receivedCommands = commandCounter.get(),
                )
            }
        }
        runCatching { foregroundBridge.stopForeground() }
    }

    private fun updateReconnecting(gen: Long, error: UiText?, closeCode: Int?) {
        if (connectionGen.get() != gen || runtimeStopped.get() || isAppShuttingDown()) return
        publishState { current ->
            if (connectionGen.get() != gen || runtimeStopped.get() || isAppShuttingDown()) {
                current
            } else {
                current.copy(
                    phase = QqBotGatewayPhase.RECONNECTING,
                    lastError = error,
                    closeCode = closeCode,
                )
            }
        }
    }

    private fun nextBackoffMs(attempt: Int): Long {
        if (backoffScheduleMs.isEmpty()) return 2_000L
        return backoffScheduleMs[attempt.coerceIn(0, backoffScheduleMs.lastIndex)]
    }

    private suspend fun coroutineContextActive(): Boolean = kotlin.coroutines.coroutineContext.isActive

    companion object {
        const val DEFAULT_HEARTBEAT_INTERVAL_MS: Long = 45_000L
        const val MIN_HEARTBEAT_INTERVAL_MS: Long = 50L
        const val MAX_HEARTBEAT_INTERVAL_MS: Long = 120_000L
        const val MAX_MISSED_HEARTBEAT_ACKS: Int = 2
        const val RESUME_SHORT_DELAY_MS: Long = 1_000L
        const val RATE_LIMIT_MIN_BACKOFF_MS: Long = 10_000L

        val DEFAULT_BACKOFF_MS: List<Long> = listOf(2_000L, 4_000L, 8_000L, 16_000L, 32_000L, 60_000L)

        internal fun buildIdentifyPayload(accessToken: String): String =
            QqBotWsFrames.buildIdentifyPayload(accessToken)

        internal fun buildResumePayload(accessToken: String, sessionId: String, seq: Long): String =
            QqBotWsFrames.buildResumePayload(accessToken, sessionId, seq)

        internal fun buildHeartbeatPayload(lastSeq: Long?): String =
            QqBotWsFrames.buildHeartbeatPayload(lastSeq)
    }
}
