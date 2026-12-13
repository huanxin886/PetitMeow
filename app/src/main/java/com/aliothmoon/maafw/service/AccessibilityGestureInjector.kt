package com.aliothmoon.maafw.service

import android.accessibilityservice.AccessibilityService
import android.accessibilityservice.GestureDescription
import android.graphics.Path
import android.os.Handler
import android.os.Looper
import timber.log.Timber
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference

/**
 * 内部手势派发后端抽象：生产环境直接绑定 [AccessibilityService.dispatchGesture]，
 * JVM 单测可注入确定性假后端完整覆盖续接保活、取消传播与上限保护。
 */
internal interface GestureDispatchBackend {
    fun isAvailable(): Boolean
    fun isOnCallbackThread(): Boolean
    fun click(x: Int, y: Int, durationMs: Long, timeoutMs: Long): Boolean
    fun swipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Long, timeoutMs: Long): Boolean
    fun startStroke(x: Float, y: Float, durationMs: Long, willContinue: Boolean): Any
    fun continueStroke(
        previousStroke: Any,
        fromX: Float,
        fromY: Float,
        toX: Float,
        toY: Float,
        durationMs: Long,
        willContinue: Boolean,
    ): Any

    fun dispatchStrokeAsync(
        stroke: Any,
        timeoutMs: Long,
        onCompleted: () -> Unit,
        onCancelled: () -> Unit,
    ): Boolean

    fun dispatchStrokeBlocking(stroke: Any, timeoutMs: Long): Boolean
    fun dispatchStrokeFireAndForget(stroke: Any)
}

private class AndroidGestureDispatchBackend(
    private val serviceProvider: () -> AccessibilityService?,
    private val mainHandler: Handler,
) : GestureDispatchBackend {

    override fun isAvailable(): Boolean = serviceProvider() != null

    override fun isOnCallbackThread(): Boolean = Looper.myLooper() == mainHandler.looper

    override fun click(x: Int, y: Int, durationMs: Long, timeoutMs: Long): Boolean {
        val service = serviceProvider() ?: return false
        val path = Path().apply { moveTo(x.toFloat(), y.toFloat()) }
        val stroke = GestureDescription.StrokeDescription(path, 0L, durationMs)
        val gesture = GestureDescription.Builder().addStroke(stroke).build()
        return dispatchBlocking(service, gesture, timeoutMs)
    }

    override fun swipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Long, timeoutMs: Long): Boolean {
        val service = serviceProvider() ?: return false
        val path = Path().apply {
            moveTo(x1.toFloat(), y1.toFloat())
            lineTo(x2.toFloat(), y2.toFloat())
        }
        val stroke = GestureDescription.StrokeDescription(path, 0L, durationMs)
        val gesture = GestureDescription.Builder().addStroke(stroke).build()
        return dispatchBlocking(service, gesture, timeoutMs)
    }

    override fun startStroke(x: Float, y: Float, durationMs: Long, willContinue: Boolean): Any {
        val path = Path().apply { moveTo(x, y) }
        return GestureDescription.StrokeDescription(path, 0L, durationMs, willContinue)
    }

    override fun continueStroke(
        previousStroke: Any,
        fromX: Float,
        fromY: Float,
        toX: Float,
        toY: Float,
        durationMs: Long,
        willContinue: Boolean,
    ): Any {
        val prev = previousStroke as GestureDescription.StrokeDescription
        val path = Path().apply {
            moveTo(fromX, fromY)
            if (fromX != toX || fromY != toY) {
                lineTo(toX, toY)
            }
        }
        return prev.continueStroke(path, 0L, durationMs, willContinue)
    }

    override fun dispatchStrokeAsync(
        stroke: Any,
        timeoutMs: Long,
        onCompleted: () -> Unit,
        onCancelled: () -> Unit,
    ): Boolean {
        val service = serviceProvider() ?: return false
        val gesture = GestureDescription.Builder()
            .addStroke(stroke as GestureDescription.StrokeDescription)
            .build()
        val posted = AtomicBoolean(false)
        val latch = CountDownLatch(1)
        val callback = object : AccessibilityService.GestureResultCallback() {
            override fun onCompleted(gestureDescription: GestureDescription?) {
                onCompleted()
            }

            override fun onCancelled(gestureDescription: GestureDescription?) {
                onCancelled()
            }
        }
        val task = Runnable {
            val ok = runCatching { service.dispatchGesture(gesture, callback, mainHandler) }
                .onFailure { Timber.w(it, "dispatchGesture threw") }
                .getOrDefault(false)
            posted.set(ok)
            latch.countDown()
        }
        if (isOnCallbackThread()) {
            task.run()
        } else {
            mainHandler.post(task)
            latch.await(timeoutMs, TimeUnit.MILLISECONDS)
        }
        return posted.get()
    }

    override fun dispatchStrokeBlocking(stroke: Any, timeoutMs: Long): Boolean {
        val service = serviceProvider() ?: return false
        val gesture = GestureDescription.Builder()
            .addStroke(stroke as GestureDescription.StrokeDescription)
            .build()
        return dispatchBlocking(service, gesture, timeoutMs)
    }

    override fun dispatchStrokeFireAndForget(stroke: Any) {
        val service = serviceProvider() ?: return
        val gesture = GestureDescription.Builder()
            .addStroke(stroke as GestureDescription.StrokeDescription)
            .build()
        mainHandler.post {
            runCatching { service.dispatchGesture(gesture, null, null) }
        }
    }

    private fun dispatchBlocking(
        service: AccessibilityService,
        gesture: GestureDescription,
        timeoutMs: Long,
    ): Boolean {
        val latch = CountDownLatch(1)
        val result = AtomicReference<Boolean?>(null)
        val callback = object : AccessibilityService.GestureResultCallback() {
            override fun onCompleted(gestureDescription: GestureDescription?) {
                result.set(true)
                latch.countDown()
            }

            override fun onCancelled(gestureDescription: GestureDescription?) {
                result.set(false)
                latch.countDown()
            }
        }
        mainHandler.post {
            val accepted = runCatching { service.dispatchGesture(gesture, callback, mainHandler) }
                .onFailure { Timber.w(it, "dispatchGesture threw") }
                .getOrDefault(false)
            if (!accepted) {
                result.set(false)
                latch.countDown()
            }
        }
        if (!latch.await(timeoutMs, TimeUnit.MILLISECONDS)) {
            Timber.w("dispatchGesture timed out after %dms", timeoutMs)
            return false
        }
        return result.get() == true
    }
}

/**
 * 基于 AccessibilityService.dispatchGesture 的触控注入器（minSdk 28 均支持 StrokeDescription 续接）。
 *
 * 关键约束：
 * - Android 对 `willContinue=true` 笔画存在 ~100ms 续接超时；一旦超时系统会注入 `ACTION_CANCEL`
 *   （表现为按钮高亮却不触发点击）。因此按住期间（`!pendingUp`）必须在每段完成后立即原位续接
 *   [CONTINUE_STEP_MS] 保活，同时设置段数上限防止调用方异常漏发 `touchUp` 造成死循环。
 * - `touchMove` 高频到来时做待发点位去重（只保留最新目标），防止系统手势队列堆积滞后。
 * - `touchUp` 发出 `willContinue=false` 终止段并在后台线程短暂等待终结；若笔画中途被系统取消，
 *   明确返回 `false` 而不是静默伪报成功。
 * - 任何异常、停止或服务销毁时立即调用 [cancelActiveStrokes] 抬起并终止活跃笔画，防止「卡死长按」。
 */
class AccessibilityGestureInjector internal constructor(
    private val backend: GestureDispatchBackend,
    private val maxKeepAliveSegments: Int = DEFAULT_MAX_KEEPALIVE_SEGMENTS,
) {
    constructor(
        serviceProvider: () -> AccessibilityService?,
        mainHandler: Handler = Handler(Looper.getMainLooper()),
    ) : this(
        backend = AndroidGestureDispatchBackend(serviceProvider, mainHandler),
        maxKeepAliveSegments = DEFAULT_MAX_KEEPALIVE_SEGMENTS,
    )

    private data class ActiveStroke(
        val contact: Int,
        var stroke: Any,
        var lastX: Float,
        var lastY: Float,
        var inFlight: Boolean = false,
        var pendingMove: Pair<Float, Float>? = null,
        var pendingUp: Boolean = false,
        var keepAliveSegments: Int = 0,
        var cancelled: Boolean = false,
        val terminalLatch: CountDownLatch = CountDownLatch(1),
    )

    private val lock = Any()
    private val activeStrokes = HashMap<Int, ActiveStroke>()
    private val cancelledContacts = HashSet<Int>()

    fun click(x: Int, y: Int, durationMs: Long = DEFAULT_CLICK_MS): Boolean {
        if (!backend.isAvailable()) return false
        if (hasActiveStrokes()) {
            cancelActiveStrokes()
        }
        val clampedDuration = durationMs.coerceIn(1L, MAX_GESTURE_MS)
        return backend.click(x, y, clampedDuration, clampedDuration + CALLBACK_WAIT_MARGIN_MS)
    }

    fun swipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Int): Boolean {
        if (!backend.isAvailable()) return false
        if (hasActiveStrokes()) {
            cancelActiveStrokes()
        }
        val clampedDuration = durationMs.toLong().coerceIn(MIN_SWIPE_MS, MAX_GESTURE_MS)
        return backend.swipe(x1, y1, x2, y2, clampedDuration, clampedDuration + CALLBACK_WAIT_MARGIN_MS)
    }

    fun touchDown(contact: Int, x: Int, y: Int): Boolean {
        if (!backend.isAvailable()) return false
        val fx = x.toFloat()
        val fy = y.toFloat()
        // 同 contact 残留旧笔画先强制结束，避免 Android 拒绝重叠续接
        finishStrokeLockedOrSkip(contact)

        val stroke = backend.startStroke(fx, fy, CONTINUE_STEP_MS, willContinue = true)
        val entry = ActiveStroke(contact, stroke, fx, fy, inFlight = true)
        synchronized(lock) {
            cancelledContacts.remove(contact)
            activeStrokes[contact] = entry
        }
        return dispatchContinuationSegment(entry, stroke, isTerminal = false)
    }

    fun touchMove(contact: Int, x: Int, y: Int): Boolean {
        if (!backend.isAvailable()) return false
        val fx = x.toFloat()
        val fy = y.toFloat()
        val nextStroke: Any
        val entry: ActiveStroke
        synchronized(lock) {
            val current = activeStrokes[contact] ?: return touchDown(contact, x, y)
            if (current.pendingUp) return false
            if (current.inFlight) {
                // 队列去重：上一小段尚未完成时只覆写最新坐标，防止手势积压
                current.pendingMove = fx to fy
                return true
            }
            nextStroke = backend.continueStroke(
                previousStroke = current.stroke,
                fromX = current.lastX,
                fromY = current.lastY,
                toX = fx,
                toY = fy,
                durationMs = CONTINUE_STEP_MS,
                willContinue = true,
            )
            current.stroke = nextStroke
            current.lastX = fx
            current.lastY = fy
            current.inFlight = true
            entry = current
        }
        return dispatchContinuationSegment(entry, nextStroke, isTerminal = false)
    }

    fun touchUp(contact: Int): Boolean {
        if (!backend.isAvailable()) {
            val removed = synchronized(lock) {
                cancelledContacts.remove(contact)
                activeStrokes.remove(contact)
            }
            if (removed != null) {
                removed.cancelled = true
                removed.terminalLatch.countDown()
            }
            return false
        }
        var terminalStroke: Any? = null
        var entryToWait: ActiveStroke? = null
        synchronized(lock) {
            val current = activeStrokes[contact]
            if (current == null) {
                // 若该触点在按住期间被系统 ACTION_CANCEL 强杀，返回 false 向上游暴露点击失败
                return !cancelledContacts.remove(contact)
            }
            if (current.inFlight) {
                current.pendingMove = null
                current.pendingUp = true
                entryToWait = current
            } else {
                val end = backend.continueStroke(
                    previousStroke = current.stroke,
                    fromX = current.lastX,
                    fromY = current.lastY,
                    toX = current.lastX,
                    toY = current.lastY,
                    durationMs = RELEASE_STEP_MS,
                    willContinue = false,
                )
                current.stroke = end
                current.inFlight = true
                current.pendingUp = true
                terminalStroke = end
                entryToWait = current
            }
        }
        val entry = entryToWait ?: return true
        val stroke = terminalStroke
        if (stroke != null) {
            if (!dispatchContinuationSegment(entry, stroke, isTerminal = true)) {
                return false
            }
        }
        if (backend.isOnCallbackThread()) {
            return !entry.cancelled
        }
        val settled = runCatching {
            entry.terminalLatch.await(TERMINAL_WAIT_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        }.getOrDefault(false)
        if (!settled) {
            Timber.w("touchUp timed out waiting terminal stroke for contact=%d", contact)
            return false
        }
        return !entry.cancelled
    }

    /** 紧急释放全部活跃触点（用于 stop / 音量键急停 / 服务销毁） */
    fun cancelActiveStrokes() {
        val snapshot: List<ActiveStroke>
        synchronized(lock) {
            snapshot = activeStrokes.values.toList()
            activeStrokes.clear()
            cancelledContacts.clear()
        }
        snapshot.forEach { entry ->
            entry.cancelled = true
            entry.terminalLatch.countDown()
        }
        if (!backend.isAvailable() || snapshot.isEmpty()) return
        snapshot.forEach { entry ->
            runCatching {
                val end = backend.continueStroke(
                    previousStroke = entry.stroke,
                    fromX = entry.lastX,
                    fromY = entry.lastY,
                    toX = entry.lastX,
                    toY = entry.lastY,
                    durationMs = RELEASE_STEP_MS,
                    willContinue = false,
                )
                backend.dispatchStrokeFireAndForget(end)
            }.onFailure {
                Timber.w(it, "Failed to cancel active gesture stroke contact=%d", entry.contact)
            }
        }
    }

    private fun hasActiveStrokes(): Boolean = synchronized(lock) { activeStrokes.isNotEmpty() }

    private fun finishStrokeLockedOrSkip(contact: Int) {
        val existing = synchronized(lock) { activeStrokes.remove(contact) } ?: return
        existing.cancelled = true
        existing.terminalLatch.countDown()
        runCatching {
            val end = backend.continueStroke(
                previousStroke = existing.stroke,
                fromX = existing.lastX,
                fromY = existing.lastY,
                toX = existing.lastX,
                toY = existing.lastY,
                durationMs = RELEASE_STEP_MS,
                willContinue = false,
            )
            backend.dispatchStrokeBlocking(end, RELEASE_STEP_MS + 200L)
        }
    }

    private fun dispatchContinuationSegment(
        entry: ActiveStroke,
        stroke: Any,
        isTerminal: Boolean,
    ): Boolean {
        val ok = backend.dispatchStrokeAsync(
            stroke = stroke,
            timeoutMs = DISPATCH_POST_TIMEOUT_MS,
            onCompleted = { onSegmentFinished(entry, wasTerminal = isTerminal, cancelled = false) },
            onCancelled = { onSegmentFinished(entry, wasTerminal = isTerminal, cancelled = true) },
        )
        if (!ok) {
            synchronized(lock) {
                entry.cancelled = true
                if (!isTerminal) {
                    cancelledContacts.add(entry.contact)
                }
                if (activeStrokes[entry.contact] === entry) {
                    activeStrokes.remove(entry.contact)
                }
            }
            entry.terminalLatch.countDown()
        }
        return ok
    }

    private fun onSegmentFinished(
        entry: ActiveStroke,
        wasTerminal: Boolean,
        cancelled: Boolean,
    ) {
        if (wasTerminal || cancelled) {
            synchronized(lock) {
                if (cancelled) {
                    entry.cancelled = true
                    if (!wasTerminal) {
                        cancelledContacts.add(entry.contact)
                    }
                }
                if (activeStrokes[entry.contact] === entry) {
                    activeStrokes.remove(entry.contact)
                }
            }
            entry.terminalLatch.countDown()
            return
        }
        var activeRemoved = false
        val followUp: Pair<Any, Boolean>? = synchronized(lock) {
            if (activeStrokes[entry.contact] !== entry) {
                activeRemoved = true
                return@synchronized null
            }
            when {
                entry.pendingUp -> {
                    val end = backend.continueStroke(
                        previousStroke = entry.stroke,
                        fromX = entry.lastX,
                        fromY = entry.lastY,
                        toX = entry.lastX,
                        toY = entry.lastY,
                        durationMs = RELEASE_STEP_MS,
                        willContinue = false,
                    )
                    entry.stroke = end
                    entry.inFlight = true
                    end to true
                }
                entry.pendingMove != null -> {
                    val (nx, ny) = entry.pendingMove!!
                    entry.pendingMove = null
                    val next = backend.continueStroke(
                        previousStroke = entry.stroke,
                        fromX = entry.lastX,
                        fromY = entry.lastY,
                        toX = nx,
                        toY = ny,
                        durationMs = CONTINUE_STEP_MS,
                        willContinue = true,
                    )
                    entry.stroke = next
                    entry.lastX = nx
                    entry.lastY = ny
                    entry.inFlight = true
                    next to false
                }
                entry.keepAliveSegments >= maxKeepAliveSegments -> {
                    // 防调用方异常未发 touchUp 导致无限续接死循环：达到上限时安全抬手终止
                    Timber.w(
                        "Active gesture stroke contact=%d hit keep-alive limit (%d), releasing",
                        entry.contact,
                        maxKeepAliveSegments,
                    )
                    val end = backend.continueStroke(
                        previousStroke = entry.stroke,
                        fromX = entry.lastX,
                        fromY = entry.lastY,
                        toX = entry.lastX,
                        toY = entry.lastY,
                        durationMs = RELEASE_STEP_MS,
                        willContinue = false,
                    )
                    entry.stroke = end
                    entry.inFlight = true
                    entry.pendingUp = true
                    end to true
                }
                else -> {
                    // 持续原位续接保活，防止超过 Android ~100ms 续接超时被系统 ACTION_CANCEL
                    entry.keepAliveSegments += 1
                    val keepAlive = backend.continueStroke(
                        previousStroke = entry.stroke,
                        fromX = entry.lastX,
                        fromY = entry.lastY,
                        toX = entry.lastX,
                        toY = entry.lastY,
                        durationMs = CONTINUE_STEP_MS,
                        willContinue = true,
                    )
                    entry.stroke = keepAlive
                    entry.inFlight = true
                    keepAlive to false
                }
            }
        }
        if (activeRemoved) {
            entry.terminalLatch.countDown()
            return
        }
        if (followUp != null) {
            dispatchContinuationSegment(entry, followUp.first, isTerminal = followUp.second)
        }
    }

    companion object {
        /** 85~100ms 覆盖 30fps 2~3 帧，避免短点击落入单帧间隙被 Unity 吞掉且远低于长按阈值 */
        internal const val DEFAULT_CLICK_MS = 90L
        private const val MIN_SWIPE_MS = 20L
        internal const val CONTINUE_STEP_MS = 24L
        internal const val RELEASE_STEP_MS = 12L
        /** 1250 * 24ms = 30s：足以覆盖长按收线/冲刺，同时封顶防异常漏发 touchUp 死循环 */
        internal const val DEFAULT_MAX_KEEPALIVE_SEGMENTS = 1_250
        private const val MAX_GESTURE_MS = 60_000L
        private const val CALLBACK_WAIT_MARGIN_MS = 1_500L
        private const val DISPATCH_POST_TIMEOUT_MS = 500L
        private const val TERMINAL_WAIT_TIMEOUT_MS = 250L
    }
}
