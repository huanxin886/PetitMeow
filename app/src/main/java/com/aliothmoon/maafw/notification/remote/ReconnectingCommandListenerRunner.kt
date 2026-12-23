package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.BotSessionState
import com.aliothmoon.maafw.bot.BotWebSocketConnector
import com.aliothmoon.maafw.bot.BotWebSocketListener
import com.aliothmoon.maafw.bot.BotWebSocketSession
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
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
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 单次 WebSocket 会话结束时的结构化诊断结果（用于区分致命认证关闭码与瞬态断连）。 */
data class WebSocketSessionEnd(
    val opened: Boolean = false,
    val closeCode: Int? = null,
    val closeReason: String? = null,
    val httpCode: Int? = null,
    val error: Throwable? = null,
)

/** 单次重连/轮询步骤的退避控制结果。 */
enum class ListenerStepOutcome {
    /** 本轮成功并重置退避后立即进入下一轮（如长轮询 `getUpdates`）。 */
    CONTINUE_IMMEDIATELY,

    /** 本轮已完成一次会话或成功拉取，重置退避并等待一拍后再继续。 */
    RESET_AND_DELAY,

    /** 本轮失败，按指数退避（可选随机抖动）后重试。 */
    RETRY_WITH_BACKOFF,

    /** 遇到不可恢复终态（如绑定被远端 REVOKED / 认证失效），立即停止本轮监听等待配置变更。 */
    STOP,
}

/**
 * 远程指令监听器通用配置订阅、指数退避+抖动重连与取消清理骨架（Discord / KOOK / Telegram / WeChat 共用）。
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
    private val jitterRatio: Double = 0.0,
    private val jitterRandom: () -> Double = { Math.random() },
    private val delayFn: suspend (Long) -> Unit = { ms -> delay(ms) },
    private val onLoopStart: suspend (C) -> Unit = {},
    private val onForceClose: () -> Unit = {},
    private val onCleanup: suspend () -> Unit = {},
    private val onStepStateChanged: ((BotSessionState) -> Unit)? = null,
    private val runStep: suspend (C) -> ListenerStepOutcome,
) {
    private val lock = Any()
    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()
    private val reconnectNonce = MutableStateFlow(0L)
    private val stopGen = AtomicLong(0L)
    private var watchJob: Job? = null
    private var activeLoopJob: Job? = null

    /** 当前停机代次：每次 [stop] / [disconnectActive] 单调递增，用于阻断过期异步清理覆写终态。 */
    val stopGeneration: Long
        get() = stopGen.get()

    fun setRunning(value: Boolean) {
        _running.value = value
    }

    fun startWatching() {
        synchronized(lock) {
            if (watchJob != null) return
            watchJob = appScope.launch {
                combine(settingsFlow, reconnectNonce) { settings, _ -> settings }
                    .collectLatest { settings ->
                        val genAtStart = stopGen.get()
                        val config = extractConfig(settings)
                        if (config == null) {
                            closeForceSync()
                            return@collectLatest
                        }
                        if (stopGen.get() != genAtStart) return@collectLatest
                        val loopJob = launch {
                            runReconnectLoop(config, genAtStart)
                        }
                        synchronized(lock) { activeLoopJob = loopJob }
                        try {
                            loopJob.join()
                        } finally {
                            synchronized(lock) {
                                if (activeLoopJob === loopJob) activeLoopJob = null
                            }
                            loopJob.cancel()
                        }
                    }
            }
        }
    }

    /** 显式触发当前活跃配置重新建立连接/轮询（幂等；若未启动则先注册订阅）。 */
    fun reconnect() {
        startWatching()
        closeForceSync()
        reconnectNonce.value = reconnectNonce.value + 1L
    }

    /** 仅断开当前活跃会话与轮询循环，保留配置监听协程以便同进程内重新开启开关时立即恢复。 */
    fun disconnectActive() {
        stopGen.incrementAndGet()
        val loop = synchronized(lock) {
            activeLoopJob.also { activeLoopJob = null }
        }
        loop?.cancel()
        closeForceSync()
    }

    /** 运行期停机：取消配置监听协程与活跃会话，并推进停机代次阻止滞后清理覆写终态。 */
    fun stop() {
        stopGen.incrementAndGet()
        val (watch, loop) = synchronized(lock) {
            val w = watchJob
            val l = activeLoopJob
            watchJob = null
            activeLoopJob = null
            w to l
        }
        loop?.cancel()
        watch?.cancel()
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

    private suspend fun runReconnectLoop(config: C, genAtStart: Long) {
        var backoffMs = initialBackoffMs.coerceAtLeast(1L)
        val cappedMaxMs = maxBackoffMs.coerceAtLeast(backoffMs)
        try {
            if (stopGen.get() == genAtStart) {
                onStepStateChanged?.invoke(BotSessionState.CONNECTING)
            }
            onLoopStart(config)
            while (currentCoroutineContext().isActive && stopGen.get() == genAtStart) {
                val outcome = try {
                    runStep(config)
                } catch (ce: CancellationException) {
                    throw ce
                } catch (e: Exception) {
                    Timber.w("%s: listener step failed (%s)", tag, e.javaClass.simpleName)
                    ListenerStepOutcome.RETRY_WITH_BACKOFF
                }
                if (stopGen.get() != genAtStart) break
                when (outcome) {
                    ListenerStepOutcome.CONTINUE_IMMEDIATELY -> {
                        backoffMs = initialBackoffMs.coerceAtLeast(1L)
                        if (stopGen.get() == genAtStart) {
                            onStepStateChanged?.invoke(BotSessionState.ONLINE)
                        }
                    }
                    ListenerStepOutcome.RESET_AND_DELAY -> {
                        backoffMs = initialBackoffMs.coerceAtLeast(1L)
                        delayFn(backoffMs)
                    }
                    ListenerStepOutcome.RETRY_WITH_BACKOFF -> {
                        if (stopGen.get() == genAtStart) {
                            onStepStateChanged?.invoke(BotSessionState.RECONNECTING)
                        }
                        val waitMs = applyJitter(backoffMs)
                        delayFn(waitMs)
                        backoffMs = (backoffMs * 2L).coerceAtMost(cappedMaxMs)
                    }
                    ListenerStepOutcome.STOP -> {
                        break
                    }
                }
            }
        } finally {
            withContext(NonCancellable) {
                if (stopGen.get() == genAtStart) {
                    try {
                        onCleanup()
                    } catch (e: Exception) {
                        Timber.w("%s: cleanup failed (%s)", tag, e.javaClass.simpleName)
                    }
                }
                _running.value = false
            }
        }
    }

    private fun applyJitter(baseMs: Long): Long {
        val ratio = jitterRatio.coerceIn(0.0, 1.0)
        if (ratio <= 0.0) return baseMs
        val sample = jitterRandom().coerceIn(0.0, 1.0)
        val extra = (baseMs.toDouble() * ratio * sample).toLong().coerceAtLeast(0L)
        return baseMs + extra
    }

    /** 托管单次 WebSocket 会话并返回结构化关闭结果，在建连失败、断线或取消时经 [NonCancellable] 回收子协程与连接。 */
    suspend fun awaitWebSocketSession(
        wsConnector: BotWebSocketConnector,
        wsUrl: String,
        activeSessionRef: AtomicReference<BotWebSocketSession?>,
        onOpen: () -> Unit = {},
        onMessage: (text: String, send: (String) -> Boolean, sessionScope: CoroutineScope) -> Unit,
    ): WebSocketSessionEnd {
        val closedSignal = CompletableDeferred<WebSocketSessionEnd>()
        val openedFlag = AtomicBoolean(false)
        val parentCtx = currentCoroutineContext()
        val sessionScope = CoroutineScope(parentCtx + SupervisorJob(parentCtx[Job]))
        fun markClosed(end: WebSocketSessionEnd) {
            _running.value = false
            closedSignal.complete(end)
        }
        var session: BotWebSocketSession? = null
        try {
            val connected = wsConnector.connect(
                url = wsUrl,
                listener = object : BotWebSocketListener {
                    override fun onOpen() {
                        openedFlag.set(true)
                        _running.value = true
                        onOpen()
                    }
                    override fun onMessage(text: String) {
                        onMessage(text, { activeSessionRef.get()?.send(it) == true }, sessionScope)
                    }
                    override fun onClosing(code: Int, reason: String) = markClosed(
                        WebSocketSessionEnd(
                            opened = openedFlag.get(),
                            closeCode = code,
                            closeReason = reason,
                        ),
                    )
                    override fun onClosed(code: Int, reason: String) = markClosed(
                        WebSocketSessionEnd(
                            opened = openedFlag.get(),
                            closeCode = code,
                            closeReason = reason,
                        ),
                    )
                    override fun onFailure(error: Throwable, httpCode: Int?) = markClosed(
                        WebSocketSessionEnd(
                            opened = openedFlag.get(),
                            httpCode = httpCode,
                            error = error,
                        ),
                    )
                },
            )
            session = connected
            activeSessionRef.set(connected)
            return closedSignal.await()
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
