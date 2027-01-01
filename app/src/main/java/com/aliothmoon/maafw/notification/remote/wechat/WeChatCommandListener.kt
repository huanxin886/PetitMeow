package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.bot.BotBridge
import com.aliothmoon.maafw.bot.BotCapabilities
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.bot.BotSessionState
import com.aliothmoon.maafw.bot.BotTransportMode
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.pausedAutoProviderIds
import com.aliothmoon.maafw.notification.remote.ListenerStepOutcome
import com.aliothmoon.maafw.notification.remote.ReconnectingCommandListenerRunner
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.notification.remote.RemoteCommandRequest
import com.aliothmoon.maafw.notification.toPrefBoolean
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.update
import timber.log.Timber
import java.util.concurrent.atomic.AtomicLong

/**
 * 微信 ClawBot 双向远程指令监听器（严格默认关闭，零静默联网，实现统一 [BotBridge]）。
 *
 * 架构解耦与退避重连：
 * - 协议收发委托 [WeChatClawBotApiClient]；
 * - 入站指令前缀过滤与恒定时间鉴权委托 [WeChatInboundAuth]；
 * - 指令调度与状态读取复用统一 [RemoteCommandEngine]（底层委托 `BotCommandRouter`）；
 * - 轮询退避重连接入统一 [ReconnectingCommandListenerRunner]：连续失败严格执行指数退避 + 抖动
 *   （最高 [maxBackoffMs]），成功拉取后复位至 [pollIntervalMs]，严禁吞掉 [CancellationException]；
 * - 遇到 `REVOKED` 自动挂起本地绑定并立即停止本轮轮询，换绑新令牌后自动恢复。
 */
class WeChatCommandListener(
    private val apiClient: WeChatClawBotApiClient,
    private val secretStore: WeChatSecretStore,
    private val settingsManager: NotificationSettingsManager,
    private val engine: RemoteCommandEngine,
    private val appScope: CoroutineScope,
    private val replyAdapter: WeChatReplyAdapter = WeChatReplyAdapter(apiClient),
    private val pollIntervalMs: Long = 1_500L,
    private val sessionController: WeChatSessionController? = null,
    private val maxBackoffMs: Long = DEFAULT_MAX_BACKOFF_MS,
    private val jitterRatio: Double = DEFAULT_JITTER_RATIO,
    private val jitterRandom: () -> Double = { Math.random() },
    private val delayFn: suspend (Long) -> Unit = { ms -> delay(ms) },
    private val cursorStore: WeChatCursorStore? = null,
    private val clockMs: () -> Long = System::currentTimeMillis,
    private val maxInboundAgeMs: Long = DEFAULT_MAX_INBOUND_AGE_MS,
) : BotBridge {
    override val platformId: String = BotPlatformIds.WECHAT

    override val capabilities: BotCapabilities = BotCapabilities(
        transportMode = BotTransportMode.LONG_POLLING,
        supportsButtons = false,
        supportsProactivePush = true,
        supportsPassiveReply = true,
    )

    private class PollConfig(
        val baseUrl: String,
        val botToken: String,
        val ownerUserId: String,
        val bindingKey: String,
        val settings: NotificationSettings,
        val generation: Long,
        var cursor: String = "",
    )

    private data class PollStepOutcome(
        val nextCursor: String,
        val stepOutcome: ListenerStepOutcome,
    )

    private val stateLock = Any()

    @Volatile
    private var lastLoopGeneration: Long = 0L

    private val _bindingSuspended = MutableStateFlow(false)
    val bindingSuspended: StateFlow<Boolean> = _bindingSuspended.asStateFlow()

    private val commandCounter = AtomicLong(0L)
    private val _statusFlow = MutableStateFlow(BotSessionSnapshot(platformId = platformId))
    override val statusFlow: StateFlow<BotSessionSnapshot> = _statusFlow.asStateFlow()

    @Volatile
    private var latestEnabled: Boolean = false

    @Volatile
    private var lastBindingKey: String = ""

    @Volatile
    private var lastObservedSettings: NotificationSettings = NotificationSettings()

    private val combinedSettingsFlow = combine(
        settingsManager.settings,
        secretStore.hasToken,
        secretStore.tokenFingerprintFlow,
    ) { settings, hasToken, tokenFingerprint ->
        Triple(settings, hasToken, tokenFingerprint)
    }

    private val runner: ReconnectingCommandListenerRunner<Triple<NotificationSettings, Boolean, String>, PollConfig> =
        ReconnectingCommandListenerRunner(
            tag = "WeChatCommandListener",
            settingsFlow = combinedSettingsFlow,
            appScope = appScope,
            extractConfig = ::extractPollConfig,
            initialBackoffMs = pollIntervalMs,
            maxBackoffMs = maxBackoffMs.coerceAtLeast(pollIntervalMs),
            jitterRatio = jitterRatio,
            jitterRandom = jitterRandom,
            delayFn = delayFn,
            onLoopStart = { config ->
                lastLoopGeneration = config.generation
                runner.setRunning(true)
                sessionController?.syncFromSettings(config.settings, isListenerRunning = true)
                publishStateForGen(config.generation, BotSessionState.CONNECTING)
            },
            onCleanup = {
                val cleanupGen = lastLoopGeneration
                val latestSettings = try {
                    settingsManager.current()
                } catch (ce: CancellationException) {
                    throw ce
                } catch (e: Exception) {
                    Timber.w(e, "WeChatCommandListener: failed to read settings on stop; falling back to cached settings")
                    lastObservedSettings
                }
                sessionController?.syncFromSettings(latestSettings, isListenerRunning = false)
                if (_bindingSuspended.value || sessionController?.snapshot?.value?.phase == WeChatSessionPhase.REVOKED) {
                    publishStateForGen(cleanupGen, BotSessionState.REVOKED, errorCode = WeChatSessionController.ERROR_REMOTE_REVOKED)
                } else if (sessionController?.snapshot?.value?.phase == WeChatSessionPhase.ERROR) {
                    publishStateForGen(cleanupGen, BotSessionState.ERROR, errorCode = sessionController.snapshot.value.errorCode)
                } else if (!latestEnabled) {
                    publishStateForGen(cleanupGen, resolveIdleState(latestSettings, secretStore.hasToken.value))
                }
            },
            onStepStateChanged = { nextState ->
                if (!_bindingSuspended.value) {
                    publishStateForGen(lastLoopGeneration, nextState)
                }
            },
            runStep = { config ->
                val result = executePollStep(
                    baseUrl = config.baseUrl,
                    botToken = config.botToken,
                    ownerUserId = config.ownerUserId,
                    bindingKey = config.bindingKey,
                    currentCursor = config.cursor,
                    isChannelEnabled = { latestEnabled },
                    expectedGeneration = config.generation,
                )
                config.cursor = result.nextCursor
                result.stepOutcome
            },
        )

    val running: StateFlow<Boolean> = runner.running

    override fun start() = startWatching()

    fun startWatching() = runner.startWatching()

    override fun disableByUser() {
        latestEnabled = false
        runner.disconnectActive()
        sessionController?.syncFromSettings(lastObservedSettings, isListenerRunning = false)
        synchronized(stateLock) {
            publishStateLocked(BotSessionState.DISABLED)
        }
    }

    override fun stop() {
        latestEnabled = false
        runner.stop()
        sessionController?.syncFromSettings(lastObservedSettings, isListenerRunning = false)
        synchronized(stateLock) {
            publishStateLocked(BotSessionState.DISABLED)
        }
    }

    override fun reconnect() = runner.reconnect()

    private fun extractPollConfig(triple: Triple<NotificationSettings, Boolean, String>): PollConfig? {
        val (settings, hasToken, tokenFingerprint) = triple
        val gen = runner.stopGeneration
        lastObservedSettings = settings
        val enabled = shouldListen(settings, hasToken)
        latestEnabled = enabled
        sessionController?.syncFromSettings(settings, isListenerRunning = false)

        if (!enabled) {
            publishStateForGen(gen, resolveIdleState(settings, hasToken))
            return null
        }
        val token = secretStore.readBotToken()
        if (token.isNullOrBlank()) {
            publishStateForGen(gen, BotSessionState.MISSING_CONFIG, errorCode = "token_empty")
            return null
        }

        val baseUrl = settings.wechatApiBaseUrl.trim()
        val ownerUserId = settings.wechatOwnerUserId.trim()
        val bindingKey = "$baseUrl|$ownerUserId|$tokenFingerprint"
        val bindingChanged = bindingKey != lastBindingKey
        val controllerNotRevoked = sessionController != null &&
            sessionController.snapshot.value.phase != WeChatSessionPhase.REVOKED
        if (bindingChanged || controllerNotRevoked) {
            if (bindingChanged && lastBindingKey.isNotEmpty()) {
                cursorStore?.clear()
            }
            _bindingSuspended.value = false
            lastBindingKey = bindingKey
        }
        if (_bindingSuspended.value) {
            publishStateForGen(gen, BotSessionState.REVOKED, errorCode = WeChatSessionController.ERROR_REMOTE_REVOKED)
            return null
        }
        lastLoopGeneration = gen
        val restoredCursor = cursorStore?.loadForBinding(bindingKey).orEmpty()
        return PollConfig(
            baseUrl = baseUrl,
            botToken = token,
            ownerUserId = ownerUserId,
            bindingKey = bindingKey,
            settings = settings,
            generation = gen,
            cursor = restoredCursor,
        )
    }

    private fun resolveIdleState(settings: NotificationSettings, hasToken: Boolean): BotSessionState {
        val controllerPhase = sessionController?.snapshot?.value?.phase
        return when {
            controllerPhase == WeChatSessionPhase.ERROR -> BotSessionState.ERROR
            _bindingSuspended.value || controllerPhase == WeChatSessionPhase.REVOKED -> BotSessionState.REVOKED
            settings.wechatCommandListenerEnabled.toPrefBoolean() &&
                (!hasToken || settings.wechatApiBaseUrl.trim().isEmpty()) -> BotSessionState.MISSING_CONFIG
            WeChatSessionController.PROVIDER_ID in settings.pausedAutoProviderIds() && hasToken -> BotSessionState.PAUSED
            else -> BotSessionState.DISABLED
        }
    }

    private fun publishStateForGen(
        expectedGeneration: Long?,
        state: BotSessionState,
        errorCode: String? = null,
        closeCode: Int? = null,
    ) {
        synchronized(stateLock) {
            if (expectedGeneration != null && expectedGeneration != runner.stopGeneration) return
            publishStateLocked(state, errorCode, closeCode)
        }
    }

    private fun publishStateLocked(
        state: BotSessionState,
        errorCode: String? = null,
        closeCode: Int? = null,
    ) {
        val clearOldDiagnostics = state == BotSessionState.ONLINE ||
            state == BotSessionState.DISABLED ||
            state == BotSessionState.PAUSED ||
            state == BotSessionState.MISSING_CONFIG ||
            state == BotSessionState.CONNECTING
        _statusFlow.update {
            it.copy(
                state = state,
                errorCode = if (clearOldDiagnostics) errorCode else (errorCode ?: it.errorCode),
                closeCode = if (clearOldDiagnostics) closeCode else (closeCode ?: it.closeCode),
                receivedCommands = commandCounter.get(),
                updatedAtMs = System.currentTimeMillis(),
            )
        }
    }

    /** 单轮轮询处理，供生产循环与离线本地 Mock Server 单测直接验证。 */
    internal suspend fun pollOnce(
        baseUrl: String,
        botToken: String,
        ownerUserId: String,
        currentCursor: String,
        isChannelEnabled: () -> Boolean,
        bindingKey: String = "$baseUrl|$ownerUserId",
    ): String = executePollStep(
        baseUrl = baseUrl,
        botToken = botToken,
        ownerUserId = ownerUserId,
        bindingKey = bindingKey,
        currentCursor = currentCursor,
        isChannelEnabled = isChannelEnabled,
        expectedGeneration = null,
    ).nextCursor

    private suspend fun executePollStep(
        baseUrl: String,
        botToken: String,
        ownerUserId: String,
        bindingKey: String,
        currentCursor: String,
        isChannelEnabled: () -> Boolean,
        expectedGeneration: Long?,
    ): PollStepOutcome {
        if (!isChannelEnabled() || _bindingSuspended.value) {
            return PollStepOutcome(currentCursor, ListenerStepOutcome.STOP)
        }

        val updates = apiClient.fetchUpdates(baseUrl, botToken, currentCursor)
        if (updates.revoked) {
            _bindingSuspended.value = true
            cursorStore?.clear()
            sessionController?.onRemoteRevoked()
            publishStateForGen(
                expectedGeneration,
                BotSessionState.REVOKED,
                errorCode = WeChatSessionController.ERROR_REMOTE_REVOKED,
                closeCode = updates.httpCode.takeIf { it > 0 },
            )
            Timber.w("WeChatCommandListener: remote binding revoked, suspending channel")
            return PollStepOutcome("", ListenerStepOutcome.STOP)
        }
        if (!updates.ok) {
            val code = updates.httpCode.takeIf { it > 0 }?.let { "http_$it" } ?: "poll_failed"
            publishStateForGen(
                expectedGeneration,
                BotSessionState.RECONNECTING,
                errorCode = code,
                closeCode = updates.httpCode.takeIf { it > 0 },
            )
            return PollStepOutcome(currentCursor, ListenerStepOutcome.RETRY_WITH_BACKOFF)
        }

        publishStateForGen(expectedGeneration, BotSessionState.ONLINE)

        var completedBatch = true
        for (msg in updates.messages) {
            if (!isChannelEnabled() || _bindingSuspended.value) {
                completedBatch = false
                break
            }
            if (msg.isBot) continue
            // 仅处理 / 或全角 ／ 开头的指令，普通闲聊消息静默忽略
            if (!WeChatInboundAuth.isSlashCommand(msg.text)) continue
            // 过滤超过 3 分钟的陈旧入站指令（缺失时间戳的消息默认放行，兼容未上报时间戳的服务端）
            if (!isFreshInboundMessage(msg.timestampMs, clockMs(), maxInboundAgeMs)) {
                Timber.d("WeChatCommandListener: stale inbound command ignored")
                continue
            }

            val normalizedCmd = WeChatInboundAuth.normalizeCommandText(msg.text)
            val isInfoCommand = normalizedCmd.startsWith("/info", ignoreCase = true) ||
                normalizedCmd.startsWith("/\u4FE1\u606F")

            // 执行前复核开关、撤销状态与管理员绑定（/info 开放绑定引导）
            val authDecision = WeChatInboundAuth.verifyBinding(
                channelEnabled = isChannelEnabled(),
                bindingRevoked = _bindingSuspended.value,
                boundOwnerId = ownerUserId,
                senderId = msg.senderId,
            )
            if (!isInfoCommand && authDecision != WeChatInboundAuth.BindingDecision.ALLOWED &&
                authDecision != WeChatInboundAuth.BindingDecision.OWNER_NOT_BOUND
            ) {
                continue
            }

            val reply = engine.handle(
                RemoteCommandRequest(
                    messageId = msg.messageId,
                    senderId = msg.senderId,
                    ownerId = ownerUserId,
                    rawContent = normalizedCmd,
                    isBotSender = msg.isBot,
                    channelOnline = !_bindingSuspended.value,
                    platformId = BotPlatformIds.WECHAT,
                ),
            ) ?: continue

            if (reply.outcome.countsAsHandledCommand) {
                val total = commandCounter.incrementAndGet()
                _statusFlow.update { it.copy(receivedCommands = total) }
            }

            val sendRes = replyAdapter.deliverReply(
                baseUrl = baseUrl,
                botToken = botToken,
                recipientId = msg.senderId,
                reply = reply,
                canSendNow = { isChannelEnabled() && !_bindingSuspended.value },
            )
            if (sendRes.revoked) {
                _bindingSuspended.value = true
                cursorStore?.clear()
                sessionController?.onRemoteRevoked()
                publishStateForGen(
                    expectedGeneration,
                    BotSessionState.REVOKED,
                    errorCode = WeChatSessionController.ERROR_REMOTE_REVOKED,
                )
                Timber.w("WeChatCommandListener: sendmessage reported REVOKED, suspending channel")
                return PollStepOutcome("", ListenerStepOutcome.STOP)
            }
        }
        if (!completedBatch) {
            return PollStepOutcome(currentCursor, ListenerStepOutcome.STOP)
        }
        val committedCursor = updates.nextCursor.ifEmpty { currentCursor }
        if (committedCursor.isNotEmpty() && bindingKey.isNotBlank()) {
            cursorStore?.save(bindingKey, committedCursor)
        }
        return PollStepOutcome(committedCursor, ListenerStepOutcome.RESET_AND_DELAY)
    }

    private fun shouldListen(settings: NotificationSettings, hasToken: Boolean): Boolean {
        return settings.wechatCommandListenerEnabled.toPrefBoolean() &&
            hasToken &&
            settings.wechatApiBaseUrl.trim().isNotEmpty()
    }

    companion object {
        const val DEFAULT_MAX_BACKOFF_MS: Long = 30_000L
        const val DEFAULT_JITTER_RATIO: Double = 0.2
        const val DEFAULT_MAX_INBOUND_AGE_MS: Long = 180_000L

        internal fun isFreshInboundMessage(
            timestampMs: Long?,
            nowMs: Long,
            maxAgeMs: Long = DEFAULT_MAX_INBOUND_AGE_MS,
        ): Boolean {
            if (timestampMs == null) return true
            return (nowMs - timestampMs) <= maxAgeMs
        }
    }
}
