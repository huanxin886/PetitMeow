package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.notification.remote.RemoteCommandRequest
import com.aliothmoon.maafw.notification.toPrefBoolean
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

/**
 * 微信 ClawBot 双向远程指令监听器（严格默认关闭，零静默联网）。
 *
 * 架构解耦：
 * - 协议收发委托 [WeChatClawBotApiClient]；
 * - 入站指令前缀过滤与恒定时间鉴权委托 [WeChatInboundAuth]；
 * - 指令调度与状态读取复用统一 [RemoteCommandEngine]；
 * - 回复分段投递委托 [WeChatReplyAdapter]；
 * - 遇到 `REVOKED` 自动挂起本地绑定并停止轮询，停机或重载配置时干净取消协程。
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
) {
    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()

    private val _bindingSuspended = MutableStateFlow(false)
    val bindingSuspended: StateFlow<Boolean> = _bindingSuspended.asStateFlow()

    private var watchJob: Job? = null
    private var pollJob: Job? = null
    @Volatile
    private var latestEnabled: Boolean = false

    fun startWatching() {
        if (watchJob != null) return
        watchJob = appScope.launch {
            var lastBindingKey = ""
            combine(
                settingsManager.settings,
                secretStore.hasToken,
                secretStore.tokenFingerprintFlow,
            ) { settings, hasToken, tokenFingerprint ->
                Triple(settings, hasToken, tokenFingerprint)
            }.collectLatest { (settings, hasToken, tokenFingerprint) ->
                pollJob?.cancel()
                pollJob = null
                _running.value = false
                latestEnabled = shouldListen(settings, hasToken)
                sessionController?.syncFromSettings(settings, isListenerRunning = false)
                if (!latestEnabled) return@collectLatest
                val token = secretStore.readBotToken() ?: return@collectLatest
                val bindingKey = "${settings.wechatApiBaseUrl.trim()}|${settings.wechatOwnerUserId.trim()}|$tokenFingerprint"
                val controllerRevoked = sessionController?.snapshot?.value?.phase == WeChatSessionPhase.REVOKED
                if (bindingKey != lastBindingKey || !controllerRevoked) {
                    _bindingSuspended.value = false
                    lastBindingKey = bindingKey
                }
                if (_bindingSuspended.value) return@collectLatest
                pollJob = launch {
                    runPollingLoop(
                        baseUrl = settings.wechatApiBaseUrl.trim(),
                        botToken = token,
                        ownerUserId = settings.wechatOwnerUserId.trim(),
                        settings = settings,
                    )
                }
            }
        }
    }

    fun stop() {
        latestEnabled = false
        watchJob?.cancel()
        watchJob = null
        pollJob?.cancel()
        pollJob = null
        _running.value = false
    }

    /** 单轮轮询处理，供生产循环与离线本地 Mock Server 单测直接验证。 */
    internal suspend fun pollOnce(
        baseUrl: String,
        botToken: String,
        ownerUserId: String,
        currentCursor: String,
        isChannelEnabled: () -> Boolean,
    ): String {
        if (!isChannelEnabled() || _bindingSuspended.value) return currentCursor

        val updates = apiClient.fetchUpdates(baseUrl, botToken, currentCursor)
        if (updates.revoked) {
            _bindingSuspended.value = true
            sessionController?.onRemoteRevoked()
            Timber.w("WeChatCommandListener: remote binding revoked, suspending channel")
            return updates.nextCursor
        }
        if (!updates.ok) {
            return updates.nextCursor
        }

        for (msg in updates.messages) {
            if (msg.isBot) continue
            // 仅处理 / 或全角 ／ 开头的指令，普通闲聊消息静默忽略
            if (!WeChatInboundAuth.isSlashCommand(msg.text)) continue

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
                ),
            ) ?: continue

            val sendRes = replyAdapter.deliverReply(
                baseUrl = baseUrl,
                botToken = botToken,
                recipientId = msg.senderId,
                reply = reply,
                canSendNow = { isChannelEnabled() && !_bindingSuspended.value },
            )
            if (sendRes.revoked) {
                _bindingSuspended.value = true
                sessionController?.onRemoteRevoked()
                Timber.w("WeChatCommandListener: sendmessage reported REVOKED, suspending channel")
                break
            }
        }
        return updates.nextCursor
    }

    private suspend fun runPollingLoop(
        baseUrl: String,
        botToken: String,
        ownerUserId: String,
        settings: NotificationSettings,
    ) {
        _running.value = true
        sessionController?.syncFromSettings(settings, isListenerRunning = true)
        var cursor = ""
        var backoffMs = pollIntervalMs
        try {
            while (appScope.isActive && !_bindingSuspended.value) {
                val nextCursor = pollOnce(
                    baseUrl = baseUrl,
                    botToken = botToken,
                    ownerUserId = ownerUserId,
                    currentCursor = cursor,
                    isChannelEnabled = { latestEnabled },
                )
                cursor = nextCursor
                if (_bindingSuspended.value) break
                delay(backoffMs)
                backoffMs = pollIntervalMs
            }
        } catch (ce: CancellationException) {
            throw ce
        } finally {
            _running.value = false
            // 取消收尾期间切换 NonCancellable，防止挂起读配置直接抛 CancellationException 漏掉状态同步
            withContext(NonCancellable) {
                val latestSettings = try {
                    settingsManager.current()
                } catch (e: Exception) {
                    Timber.w(e, "WeChatCommandListener: failed to read settings on stop; falling back to cached settings")
                    settings
                }
                sessionController?.syncFromSettings(latestSettings, isListenerRunning = false)
            }
        }
    }

    private fun shouldListen(settings: NotificationSettings, hasToken: Boolean): Boolean {
        return settings.wechatCommandListenerEnabled.toPrefBoolean() &&
            hasToken &&
            settings.wechatApiBaseUrl.trim().isNotEmpty()
    }
}
