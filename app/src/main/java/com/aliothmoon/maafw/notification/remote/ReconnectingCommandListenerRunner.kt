package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketConnector
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketListener
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketSession
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 单次重连/轮询步骤的退避控制结果。 */
enum class ListenerStepOutcome {
    /** 本轮成功并重置退避后立即进入下一轮（如长轮询 `getUpdates`）。 */
    CONTINUE_IMMEDIATELY,

    /** 本轮已完成一次会话，重置退避并等待一拍后再重连（如 WebSocket 断线）。 */
    RESET_AND_DELAY,

    /** 本轮失败，按 `2s..30s` 指数退避后重试。 */
    RETRY_WITH_BACKOFF,
}

/**
 * 远程指令监听器通用配置订阅、指数退避重连与取消清理骨架（Discord / KOOK / Telegram 共用）。
 *
 * 严格重抛 [CancellationException]，并在 [NonCancellable] 上下文完成退出清理。
 */
class ReconnectingCommandListenerRunner<S, C : Any>(
    private val tag: String,
    private val settingsFlow: Flow<S>,
    private val appScope: CoroutineScope,
    private val extractConfig: (S) -> C?,
    private val initialBackoffMs: Long = DEFAULT_INITIAL_BACKOFF_MS,
    private val maxBackoffMs: Long = DEFAULT_MAX_BACKOFF_MS,
    private val onLoopStart: suspend (C) -> Unit = {},
    private val onForceClose: () -> Unit = {},
    private val onCleanup: suspend () -> Unit = {},
    private val runStep: suspend (C) -> ListenerStepOutcome,
) {
    private val lock = Any()
    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()
    private var watchJob: Job? = null

    fun setRunning(value: Boolean) {
        _running.value = value
    }

    fun startWatching() {
        synchronized(lock) {
            if (watchJob != null) return
            watchJob = appScope.launch {
                settingsFlow.collectLatest { settings ->
                    val config = extractConfig(settings)
                    if (config == null) {
                        closeForceSync()
                        return@collectLatest
                    }
                    runReconnectLoop(config)
                }
            }
        }
    }

    fun stop() {
        val job = synchronized(lock) { watchJob.also { watchJob = null } }
        job?.cancel()
        closeForceSync()
    }

    private fun closeForceSync() {
        try {
            onForceClose()
        } catch (e: Exception) {
            Timber.w("%s: force close failed (%s)", tag, e.javaClass.simpleName)
        }
        _running.value = false
    }

    private suspend fun runReconnectLoop(config: C) {
        var backoffMs = initialBackoffMs
        try {
            onLoopStart(config)
            while (currentCoroutineContext().isActive) {
                val outcome = try {
                    runStep(config)
                } catch (ce: CancellationException) {
                    throw ce
                } catch (e: Exception) {
                    Timber.w("%s: listener step failed (%s)", tag, e.javaClass.simpleName)
                    ListenerStepOutcome.RETRY_WITH_BACKOFF
                }
                when (outcome) {
                    ListenerStepOutcome.CONTINUE_IMMEDIATELY -> backoffMs = initialBackoffMs
                    ListenerStepOutcome.RESET_AND_DELAY -> {
                        backoffMs = initialBackoffMs
                        delay(backoffMs)
                    }
                    ListenerStepOutcome.RETRY_WITH_BACKOFF -> {
                        delay(backoffMs)
                        backoffMs = (backoffMs * 2).coerceAtMost(maxBackoffMs)
                    }
                }
            }
        } finally {
            withContext(NonCancellable) {
                try {
                    onCleanup()
                } catch (e: Exception) {
                    Timber.w("%s: cleanup failed (%s)", tag, e.javaClass.simpleName)
                }
                _running.value = false
            }
        }
    }

    /** 托管单次 WebSocket 会话并在建连失败、断线或取消时经 [NonCancellable] 回收子协程与连接。 */
    suspend fun awaitWebSocketSession(
        wsConnector: QqBotWebSocketConnector,
        wsUrl: String,
        activeSessionRef: AtomicReference<QqBotWebSocketSession?>,
        onMessage: (text: String, send: (String) -> Boolean, sessionScope: CoroutineScope) -> Unit,
    ) {
        val closedSignal = CompletableDeferred<Unit>()
        val parentCtx = currentCoroutineContext()
        val sessionScope = CoroutineScope(parentCtx + SupervisorJob(parentCtx[Job]))
        fun markClosed() {
            _running.value = false
            closedSignal.complete(Unit)
        }
        var session: QqBotWebSocketSession? = null
        try {
            val connected = wsConnector.connect(
                url = wsUrl,
                listener = object : QqBotWebSocketListener {
                    override fun onOpen() { _running.value = true }
                    override fun onMessage(text: String) {
                        onMessage(text, { activeSessionRef.get()?.send(it) == true }, sessionScope)
                    }
                    override fun onClosing(code: Int, reason: String) = markClosed()
                    override fun onClosed(code: Int, reason: String) = markClosed()
                    override fun onFailure(error: Throwable, httpCode: Int?) = markClosed()
                },
            )
            session = connected
            activeSessionRef.set(connected)
            closedSignal.await()
        } finally {
            withContext(NonCancellable) {
                sessionScope.cancel()
                session?.let { active ->
                    try {
                        active.close(1000, "stopped")
                    } catch (e: Exception) {
                        Timber.w("%s: ws session close failed (%s)", tag, e.javaClass.simpleName)
                    }
                    activeSessionRef.compareAndSet(active, null)
                }
                _running.value = false
            }
        }
    }

    companion object {
        const val DEFAULT_INITIAL_BACKOFF_MS: Long = 2_000L
        const val DEFAULT_MAX_BACKOFF_MS: Long = 30_000L
    }
}
