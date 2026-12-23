package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import java.util.concurrent.atomic.AtomicReference

/**
 * 统一动态可重排通知调度器（Phase U3）：
 *
 * 替代原先分散在 `NotificationHook` 中的 3 条独立 `delay` 协程（通用进度 / 伐木 / 集市钓鱼），
 * 并协同驱动高频事件合并窗口（`coalesceWindowMs`）到期冲刷：
 * - 监听 [settingsFlow]，任意间隔或开关变更时通过 conflated 信号立即唤醒调度主循环重排下一次到期点；
 * - 调小间隔（如 60 分钟 -> 1 分钟）秒级生效，绝不干等旧 `delay`；
 * - 每次触发前校验 `executionId` 与策略修订号，停机或切换轮次后自动退出。
 */
class NotificationScheduler(
    private val settingsFlow: Flow<NotificationSettings>,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    /** 调度器运行会话句柄：支持主动唤醒（如新合并事件入桶）与停止清理。 */
    class Session internal constructor(
        private val job: Job,
        private val wakeup: Channel<Unit>,
    ) {
        fun wakeNow() {
            wakeup.trySend(Unit)
        }

        fun cancel() {
            job.cancel()
            wakeup.close()
        }

        /** 取消调度主循环并等待挂起回调完全退出，消除收尾阶段与合并冲刷之间的并发竞态。 */
        suspend fun cancelAndJoin() {
            job.cancelAndJoin()
            wakeup.close()
        }
    }

    /** 各周期汇报槽位的回调集合。 */
    data class Callbacks(
        val onProgressTick: suspend (lastSentAtMs: Long, expectedRev: Long) -> Long?,
        val onWoodcuttingTick: suspend (lastSentAtMs: Long, expectedRev: Long) -> Long?,
        val onBazaarTick: suspend (lastSentAtMs: Long, expectedRev: Long) -> Long?,
        val nextCoalesceFlushAtMs: () -> Long? = { null },
        val onFlushCoalesced: suspend () -> Unit = {},
    )

    fun start(
        scope: CoroutineScope,
        executionId: String,
        startedAtMs: Long,
        initialSettings: NotificationSettings,
        policyRevisions: NotificationPolicyRevisionStore,
        runnerPort: RunnerPort?,
        callbacks: Callbacks,
    ): Session {
        val wakeup = Channel<Unit>(Channel.CONFLATED)
        val latestSettings = AtomicReference(initialSettings)

        val parentJob = scope.launch {
            val observerJob = launch {
                try {
                    settingsFlow.collect { next ->
                        val prev = latestSettings.getAndSet(next)
                        if (prev != next) {
                            wakeup.trySend(Unit)
                        }
                    }
                } catch (ce: CancellationException) {
                    throw ce
                } catch (err: Throwable) {
                    Timber.w(err, "NotificationScheduler: settings observer stopped")
                }
            }

            try {
                runScheduleLoop(
                    executionId = executionId,
                    startedAtMs = startedAtMs,
                    latestSettings = latestSettings,
                    policyRevisions = policyRevisions,
                    runnerPort = runnerPort,
                    wakeup = wakeup,
                    callbacks = callbacks,
                )
            } finally {
                observerJob.cancel()
            }
        }
        return Session(job = parentJob, wakeup = wakeup)
    }

    private suspend fun runScheduleLoop(
        executionId: String,
        startedAtMs: Long,
        latestSettings: AtomicReference<NotificationSettings>,
        policyRevisions: NotificationPolicyRevisionStore,
        runnerPort: RunnerPort?,
        wakeup: Channel<Unit>,
        callbacks: Callbacks,
    ) {
        var lastProgressAt = startedAtMs
        var lastWoodcuttingAt = startedAtMs
        var lastBazaarAt = startedAtMs

        while (kotlinx.coroutines.currentCoroutineContext().isActive) {
            val settings = latestSettings.get()
            val nowMs = clock()

            val progressDue = if (settings.progressNotifyEnabled.toPrefBoolean()) {
                lastProgressAt + ProgressNotifyInterval.parse(settings.progressNotifyIntervalMinutes) * MINUTE_MS
            } else {
                null
            }
            val woodDue = if (settings.woodcuttingIntervalNotifyEnabled.toPrefBoolean()) {
                lastWoodcuttingAt + ProgressNotifyInterval.parse(settings.woodcuttingIntervalMinutes) * MINUTE_MS
            } else {
                null
            }
            val bazaarDue = if (settings.bazaarFishingIntervalNotifyEnabled.toPrefBoolean()) {
                lastBazaarAt + ProgressNotifyInterval.parse(settings.bazaarFishingIntervalMinutes) * MINUTE_MS
            } else {
                null
            }
            val coalesceDue = callbacks.nextCoalesceFlushAtMs()

            val nextDueMs = listOfNotNull(progressDue, woodDue, bazaarDue, coalesceDue).minOrNull()
            if (nextDueMs == null) {
                // 所有定时与合并槽位均未启用时静默挂起，等待配置变更或合并入桶信号立即唤醒
                val received = wakeup.receiveCatching()
                if (received.isClosed) break
                continue
            }

            val waitMs = nextDueMs - nowMs
            if (waitMs > 0L) {
                // withTimeoutOrNull 返回 null 表示定时到期，非 null 表示配置变更提前唤醒或通道已关闭
                val signal = withTimeoutOrNull(waitMs) {
                    wakeup.receiveCatching()
                }
                if (signal?.isClosed == true) break
                // 若是配置变更提前唤醒，立即回到循环顶部用新间隔重新计算所有到期点
                if (clock() < nextDueMs) {
                    continue
                }
            }

            val fireNow = clock()
            val activeState = runnerPort?.state?.value
            val active: ActiveExecution? = activeState?.activeExecution
            if (runnerPort != null && active?.executionId != executionId) {
                if (activeState?.phase == RunnerPhase.Idle) break
                // 短暂切换/空窗：避免忙等，推进基准等待下次唤醒或最小步进
                val signal = withTimeoutOrNull(IDLE_RECHECK_MS) { wakeup.receiveCatching() }
                if (signal?.isClosed == true) break
                continue
            }

            // 1. 优先冲刷已到期的高频合并窗口；异常或冲刷后仍滞留到期桶时退避 2s，杜绝 0ms CPU 忙等
            val coalesceFlushAt = callbacks.nextCoalesceFlushAtMs()
            if (coalesceFlushAt != null && fireNow >= coalesceFlushAt) {
                var flushFailed = false
                try {
                    callbacks.onFlushCoalesced()
                } catch (ce: CancellationException) {
                    throw ce
                } catch (err: Throwable) {
                    flushFailed = true
                    Timber.w(err, "NotificationScheduler: coalesce flush failed")
                }
                val afterFlushDue = callbacks.nextCoalesceFlushAtMs()
                if (flushFailed || (afterFlushDue != null && afterFlushDue <= fireNow)) {
                    val signal = withTimeoutOrNull(COALESCE_BACKOFF_MS) { wakeup.receiveCatching() }
                    if (signal?.isClosed == true) break
                    continue
                }
            }

            // 2. 逐个检查已到期的周期汇报槽位（先读取最新设置与修订号）
            val currentSettings = latestSettings.get()

            if (currentSettings.progressNotifyEnabled.toPrefBoolean()) {
                val intervalMs = ProgressNotifyInterval.parse(currentSettings.progressNotifyIntervalMinutes) * MINUTE_MS
                if (fireNow >= lastProgressAt + intervalMs) {
                    val rev = policyRevisions.current.progressRev
                    val sentAt = runTickSafely("progress") {
                        callbacks.onProgressTick(lastProgressAt, rev)
                    }
                    // 即使因门控/无渠道未发，也刷新检查基准避免 0ms 自旋死循环
                    lastProgressAt = sentAt ?: fireNow
                }
            }

            if (currentSettings.woodcuttingIntervalNotifyEnabled.toPrefBoolean()) {
                val intervalMs = ProgressNotifyInterval.parse(currentSettings.woodcuttingIntervalMinutes) * MINUTE_MS
                if (fireNow >= lastWoodcuttingAt + intervalMs) {
                    val rev = policyRevisions.current.woodcuttingRev
                    val sentAt = runTickSafely("woodcutting") {
                        callbacks.onWoodcuttingTick(lastWoodcuttingAt, rev)
                    }
                    lastWoodcuttingAt = sentAt ?: fireNow
                }
            }

            if (currentSettings.bazaarFishingIntervalNotifyEnabled.toPrefBoolean()) {
                val intervalMs = ProgressNotifyInterval.parse(currentSettings.bazaarFishingIntervalMinutes) * MINUTE_MS
                if (fireNow >= lastBazaarAt + intervalMs) {
                    val rev = policyRevisions.current.bazaarRev
                    val sentAt = runTickSafely("bazaar_fishing") {
                        callbacks.onBazaarTick(lastBazaarAt, rev)
                    }
                    lastBazaarAt = sentAt ?: fireNow
                }
            }
        }
    }

    private suspend inline fun runTickSafely(
        slotName: String,
        block: () -> Long?,
    ): Long? = try {
        block()
    } catch (ce: CancellationException) {
        throw ce
    } catch (err: Throwable) {
        Timber.w(err, "NotificationScheduler: %s tick failed", slotName)
        null
    }

    companion object {
        const val MINUTE_MS: Long = 60_000L
        private const val IDLE_RECHECK_MS: Long = 5_000L
        private const val COALESCE_BACKOFF_MS: Long = 2_000L
    }
}
