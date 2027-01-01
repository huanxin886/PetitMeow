package com.aliothmoon.maafw.runner

import android.os.SystemClock
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.ShutdownOnTaskEnd
import com.aliothmoon.maafw.notification.ShutdownNotice
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.TimeoutCancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.emptyFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.onStart
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeout
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber

/**
 * 后台模式任务自动结束后倒计时关机（默认关闭，需用户在实验性设置中显式开启并选择档位）
 *
 * 倒计时内点了取消、关闭开关、开了新一轮、超时漂移或有排队的定时任务即作罢；手动停止不关机但仍消耗 ONCE。
 * 发起关机前等待外发推送冲刷并占用 [RunLauncher] 投递闸门，并在真正发 IPC 前二次复核取消/截止时间/开关；
 * 仅在真正发起了关机却仍未生效时弹失败通知并放锁。
 */
class DeviceShutdown(
    private val acquireWakeLock: (Long) -> (() -> Unit),
    private val runnerState: StateFlow<RunnerState>,
    private val hasWaitersFlow: StateFlow<Boolean>,
    private val withShutdownGuard: suspend (suspend () -> Boolean) -> Boolean?,
    private val awaitPendingNotifications: suspend (Long) -> Unit,
    /** 返回 null 表示在真正发出关机 IPC 前复核未通过（已取消/超期/状态变化），不记为关机失败 */
    private val requestRemoteShutdown: suspend (canProceed: () -> Boolean) -> Boolean?,
    private val notice: ShutdownNotice,
    /** 已折算实验性开关，未开启时恒为 OFF */
    private val mode: () -> ShutdownOnTaskEnd,
    private val setMode: suspend (ShutdownOnTaskEnd) -> Unit,
    private val scope: CoroutineScope,
    private val modeChanges: Flow<ShutdownOnTaskEnd> = emptyFlow(),
    private val elapsedRealtimeMs: () -> Long = { SystemClock.elapsedRealtime() },
    private val countdownMs: Long = COUNTDOWN_MS,
    private val notifyFlushTimeoutMs: Long = NOTIFY_FLUSH_TIMEOUT_MS,
    private val ipcTimeoutMs: Long = IPC_TIMEOUT_MS,
    private val shutdownGraceMs: Long = SHUTDOWN_GRACE_MS,
) {
    @Volatile
    private var job: Job? = null

    fun armedFor(reason: RunEndReason, stoppedAtLimit: Boolean, runMode: RunMode): Boolean {
        if (runMode != RunMode.BACKGROUND || reason !is RunEndReason.Ran) return false
        if (isManualStop(reason, stoppedAtLimit)) return false
        if (hasWaitersFlow.value) return false
        return mode() != ShutdownOnTaskEnd.OFF
    }

    fun onRunEnded(reason: RunEndReason, stoppedAtLimit: Boolean, runMode: RunMode) {
        if (runMode != RunMode.BACKGROUND || reason !is RunEndReason.Ran) return
        if (isManualStop(reason, stoppedAtLimit)) {
            if (mode() == ShutdownOnTaskEnd.ONCE) {
                scope.launch { setMode(ShutdownOnTaskEnd.OFF) }
            }
            return
        }
        if (!armedFor(reason, stoppedAtLimit, runMode) || job?.isActive == true) return
        job = scope.launch { run() }
    }

    private fun isManualStop(reason: RunEndReason.Ran, stoppedAtLimit: Boolean): Boolean =
        reason.result is ExecutionResult.Cancelled && !stoppedAtLimit

    private suspend fun run() {
        Timber.i("DeviceShutdown: countdown started")
        val releaseWakeLock = runCatching { acquireWakeLock(WAKE_TIMEOUT_MS) }.getOrDefault {}
        val cancelled = MutableStateFlow(false)
        var failed = false
        val countdownEnd = elapsedRealtimeMs() + countdownMs
        val requestDeadline = countdownEnd + notifyFlushTimeoutMs + MAX_OVERSHOOT_MS
        notice.showCountdown(countdownMs) { cancelled.value = true }
        try {
            val aborted = countDown(cancelled, countdownEnd)
            if (!aborted) awaitPendingNotifications(notifyFlushTimeoutMs)
            if (aborted || cancelled.value || runnerState.value.phase.isBusy || hasWaitersFlow.value ||
                mode() == ShutdownOnTaskEnd.OFF || elapsedRealtimeMs() > requestDeadline
            ) {
                Timber.i(
                    "DeviceShutdown: aborted, cancelled=%s busy=%s waiters=%s mode=%s overdue=%s",
                    cancelled.value,
                    runnerState.value.phase.isBusy,
                    hasWaitersFlow.value,
                    mode(),
                    elapsedRealtimeMs() > requestDeadline,
                )
                return
            }
            val selected = consumeOnce()
            if (selected == ShutdownOnTaskEnd.OFF) {
                Timber.i("DeviceShutdown: mode turned OFF before shutdown")
                return
            }
            fun canProceed(): Boolean =
                !cancelled.value &&
                    elapsedRealtimeMs() <= requestDeadline &&
                    !runnerState.value.phase.isBusy &&
                    !hasWaitersFlow.value &&
                    (selected == ShutdownOnTaskEnd.ONCE || mode() != ShutdownOnTaskEnd.OFF)

            val attempted = withShutdownGuard {
                if (!canProceed()) return@withShutdownGuard false
                Timber.i("DeviceShutdown: requesting shutdown")
                val accepted = invokeShutdown(::canProceed) ?: return@withShutdownGuard false
                if (accepted) {
                    // 关机成功时进程会先被杀，等不到这里
                    delay(shutdownGraceMs)
                    Timber.w("DeviceShutdown: accepted but device still running")
                }
                true
            }
            if (attempted == null) {
                Timber.i("DeviceShutdown: launch gate busy, aborted")
                return
            }
            failed = attempted
        } finally {
            if (failed) notice.showFailed() else notice.dismiss()
            runCatching { releaseWakeLock() }
        }
    }

    private suspend fun countDown(cancelled: StateFlow<Boolean>, countdownEnd: Long): Boolean {
        val modes = modeChanges.onStart { emit(mode()) }
        val triggered = withTimeoutOrNull(countdownMs) {
            combine(cancelled, runnerState, hasWaitersFlow, modes) { c, s, w, m ->
                c || s.phase.isBusy || w || m == ShutdownOnTaskEnd.OFF
            }.first { it }
        } != null
        if (triggered) return true
        if (elapsedRealtimeMs() - countdownEnd > MAX_OVERSHOOT_MS) {
            Timber.w("DeviceShutdown: countdown overshot deadline, aborting")
            return true
        }
        return false
    }

    private suspend fun consumeOnce(): ShutdownOnTaskEnd {
        val current = mode()
        if (current == ShutdownOnTaskEnd.ONCE) setMode(ShutdownOnTaskEnd.OFF)
        return current
    }

    private suspend fun invokeShutdown(canProceed: () -> Boolean): Boolean? = try {
        withTimeout(ipcTimeoutMs) { requestRemoteShutdown(canProceed) }
    } catch (e: Exception) {
        if (e is CancellationException && e !is TimeoutCancellationException) throw e
        Timber.w(e, "DeviceShutdown: IPC failed")
        false
    }

    companion object {
        const val COUNTDOWN_MS = 60_000L
        const val NOTIFY_FLUSH_TIMEOUT_MS = 30_000L
        const val IPC_TIMEOUT_MS = 10_000L
        const val SHUTDOWN_GRACE_MS = 60_000L
        const val MAX_OVERSHOOT_MS = 15_000L
        const val WAKE_TIMEOUT_MS = 180_000L

        /** 经特权进程 AIDL 槽位 130 调用 `RemoteService.shutdown()` 执行设备关机。 */
        internal fun invokeRemoteShutdown(service: RemoteService): Boolean = service.shutdown()
    }
}

/** 排在所有收尾挂载物（含 CollapseAfterRunHook）之后，一轮跑完按需启动关机倒计时 */
class DeviceShutdownHook(private val deviceShutdown: () -> DeviceShutdown) : RunEnvHook {

    override val id: String = "device-shutdown"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.DEVICE_SHUTDOWN
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        if (ctx.runMode != RunMode.BACKGROUND) return EngageResult.Skipped()
        return EngageResult.Engaged(Release { reason ->
            deviceShutdown().onRunEnded(
                reason = reason,
                stoppedAtLimit = ctx.stoppedAtLimit.get(),
                runMode = ctx.runMode,
            )
        })
    }
}
