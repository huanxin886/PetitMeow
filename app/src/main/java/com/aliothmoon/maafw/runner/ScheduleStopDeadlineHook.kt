package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

/**
 * 定时任务跨天/当日结束时间窗口守卫（对应 MaaPetit #1517 + #1798）
 *
 * 挂 [Anchor.AfterAccepted]：只守真正被受理的那一轮，且按 [RunContext.executionId] 精确比对，
 * 到点只停这一轮队列、不误伤后续手动或其他定时轮次。
 * 采用短间隔轮询壁钟时间，避免设备息屏 Doze 导致单次长 `delay` 漂移而错过截止时刻；
 * 到点停下前先置位 [RunContext.stoppedAtLimit]，让收尾（关应用、熄屏、通知）按到限结束处理而非手动取消。
 *
 * 对齐上游 PR #1798：
 * - 若定时计划队尾包含连续 `PetitStopApp`，将其拆分为独立原子收尾段；
 * - 截止到达时若已自然进入队尾 `PetitStopApp`，不再误中断正在执行的关游戏；
 * - 截止到达时若仍在执行正文挂机任务，先武装原子收尾标志再调用 `stop()` 停正文，
 *   并在本 hook 自身的 [Release]（排序在关屏、熄屏、收起与日志关闭之前）执行独立 `PetitStopApp` 收尾段，
 *   保证全程复用尚活跃的特权连接与虚拟屏；若用户手动取消则始终优先中止一切。
 */
class ScheduleStopDeadlineHook(
    private val runnerPort: RunnerPort,
    private val scope: CoroutineScope,
    private val clockMs: () -> Long = System::currentTimeMillis,
    private val zoneId: () -> ZoneId = ZoneId::systemDefault,
    private val pollIntervalMs: Long = POLL_INTERVAL_MS,
    private val bodySettleTimeoutMs: Long = DEFAULT_BODY_SETTLE_TIMEOUT_MS,
    private val cleanupTimeoutMs: Long = DEFAULT_CLEANUP_TIMEOUT_MS,
    private val monotonicClockMs: () -> Long = { System.nanoTime() / 1_000_000L },
) : RunEnvHook {

    override val id: String = ID
    override val anchor: Anchor = Anchor.AfterAccepted
    override val order: Int = HookOrder.SCHEDULE_STOP_DEADLINE
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val stopAtMs = (ctx.trigger as? RunTrigger.Schedule)?.options?.scheduledStopAtEpochMs
            ?: return EngageResult.Skipped()
        val split = ScheduleTailClosePlan.split(ctx.plan)
        val label = Instant.ofEpochMilli(stopAtMs).atZone(zoneId()).format(TIME_FORMAT)
        val pendingTailCleanup = AtomicBoolean(false)
        val phase = AtomicReference(ScheduleDeadlinePhase.RUNNING_BODY)

        val job = scope.launch {
            while (true) {
                val remaining = stopAtMs - clockMs()
                if (remaining <= 0L) break
                delay(minOf(remaining, pollIntervalMs))
            }

            val active = runnerPort.state.value.activeExecution
            when (
                ScheduleTailClosePlan.evaluateDeadlineAction(
                    expectedExecutionId = ctx.executionId,
                    split = split,
                    active = active,
                    manualCancelRequested = ctx.signals.cancelRequested,
                )
            ) {
                ScheduleDeadlineAction.IGNORE_MISMATCHED_EXECUTION,
                ScheduleDeadlineAction.IGNORE_MANUAL_HARD_STOP,
                -> return@launch

                ScheduleDeadlineAction.KEEP_RUNNING_TRAILING_CLEANUP -> {
                    phase.set(ScheduleDeadlinePhase.IN_TRAILING_CLEANUP)
                    ctx.journal.info(
                        ctx.executionId,
                        uiTextOf(R.string.album_radiant_sched_deadline_in_cleanup, label),
                    )
                    return@launch
                }

                ScheduleDeadlineAction.STOP_BODY_AND_ARM_TAIL_CLOSE -> {
                    ctx.journal.warn(ctx.executionId, uiTextOf(R.string.run_log_schedule_window_end_reached, label))
                    ctx.stoppedAtLimit.set(true)
                    // 必须在调用 stop() 之前武装队尾收尾标志，消除同步 stop() 立即触发 release() 的 TOCTOU 竞态
                    pendingTailCleanup.set(true)
                    when (val result = runnerPort.stop()) {
                        RunnerCommandResult.Accepted -> Unit
                        is RunnerCommandResult.Rejected -> {
                            pendingTailCleanup.set(false)
                            ctx.stoppedAtLimit.set(false)
                            ctx.journal.error(
                                ctx.executionId,
                                uiTextOf(R.string.run_log_schedule_window_end_stop_failed, result.reason),
                            )
                        }
                    }
                }

                ScheduleDeadlineAction.STOP_WITHOUT_TAIL_CLOSE -> {
                    ctx.journal.warn(ctx.executionId, uiTextOf(R.string.run_log_schedule_window_end_reached, label))
                    ctx.stoppedAtLimit.set(true)
                    when (val result = runnerPort.stop()) {
                        RunnerCommandResult.Accepted -> Unit
                        is RunnerCommandResult.Rejected -> {
                            ctx.stoppedAtLimit.set(false)
                            ctx.journal.error(
                                ctx.executionId,
                                uiTextOf(R.string.run_log_schedule_window_end_stop_failed, result.reason),
                            )
                        }
                    }
                }
            }
        }

        return EngageResult.Engaged(
            Release { reason ->
                val releaseStartMs = monotonicClockMs()
                job.cancel()
                if (!pendingTailCleanup.compareAndSet(true, false)) {
                    phase.set(ScheduleDeadlinePhase.FINISHED)
                    return@Release
                }
                try {
                    executeTrailingCleanupIfEligible(
                        ctx = ctx,
                        split = split,
                        reason = reason,
                        phase = phase,
                        releaseStartMs = releaseStartMs,
                    )
                } finally {
                    phase.set(ScheduleDeadlinePhase.FINISHED)
                }
            },
        )
    }

    private suspend fun executeTrailingCleanupIfEligible(
        ctx: RunContext,
        split: ScheduleTailCloseSplit,
        reason: RunEndReason,
        phase: AtomicReference<ScheduleDeadlinePhase>,
        releaseStartMs: Long,
    ) {
        if (reason !is RunEndReason.Ran) return
        if (!ctx.stoppedAtLimit.get() || ctx.signals.cancelRequested) return
        if (ScheduleTailClosePlan.didTrailingCloseAlreadyRun(split, reason.result.taskResults)) return

        // 若原正文轮次尚未彻底落回 Idle，先短暂等待；若已被其他新轮次接管则立即放弃防串台
        val initialState = runnerPort.state.value
        if (initialState.phase.isBusy) {
            val activeId = initialState.activeExecution?.executionId
            if (activeId != null && activeId != ctx.executionId) return
            val settledBody = withTimeoutOrNull(bodySettleTimeoutMs) {
                runnerPort.state.first { state ->
                    !state.phase.isBusy ||
                        (state.activeExecution?.executionId != null &&
                            state.activeExecution.executionId != ctx.executionId)
                }
            } ?: return
            if (settledBody.phase.isBusy) return
        }

        val cleanupPlan = ScheduleTailClosePlan.buildCleanupPlan(ctx.plan, split) ?: return
        val cleanupExecId = ScheduleTailClosePlan.cleanupExecutionId(ctx.executionId)
        phase.set(ScheduleDeadlinePhase.IN_TRAILING_CLEANUP)
        ctx.journal.info(
            ctx.executionId,
            uiTextOf(R.string.album_radiant_sched_tail_close_starting, cleanupPlan.tasks.size),
        )

        val startResult = try {
            runnerPort.start(cleanupPlan, cleanupExecId)
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            ctx.journal.error(
                ctx.executionId,
                uiTextOf(
                    R.string.album_radiant_sched_tail_close_failed,
                    e.message ?: e::class.java.simpleName,
                ),
            )
            return
        }

        when (startResult) {
            is RunnerCommandResult.Rejected -> {
                ctx.journal.error(
                    ctx.executionId,
                    uiTextOf(R.string.album_radiant_sched_tail_close_failed, startResult.reason),
                )
                return
            }

            RunnerCommandResult.Accepted -> {
                // 动态扣减自 release() 起始已消耗的时间，确保总预算严格落在 8.5s 内（留出 >=1.5s 余量低于外层 10s RELEASE_TIMEOUT_MS）
                val elapsed = (monotonicClockMs() - releaseStartMs).coerceAtLeast(0L)
                val effectiveCleanupTimeoutMs = minOf(
                    cleanupTimeoutMs,
                    (TOTAL_RELEASE_BUDGET_MS - elapsed).coerceAtLeast(MIN_CLEANUP_TIMEOUT_MS),
                )
                val settledCleanup = try {
                    withTimeoutOrNull(effectiveCleanupTimeoutMs) {
                        runnerPort.state.first { state ->
                            !state.phase.isBusy ||
                                (state.activeExecution?.executionId != null &&
                                    state.activeExecution.executionId != cleanupExecId)
                        }
                    }
                } catch (ce: CancellationException) {
                    // 外层强取消时必须在 NonCancellable 中止远端 cleanupExecId，避免残留孤儿收尾进程
                    withContext(NonCancellable) {
                        if (runnerPort.state.value.activeExecution?.executionId == cleanupExecId) {
                            runCatching { runnerPort.stop() }
                        }
                    }
                    throw ce
                }
                if (settledCleanup == null) {
                    ctx.journal.warn(
                        ctx.executionId,
                        uiTextOf(R.string.album_radiant_sched_tail_close_timeout),
                    )
                    withContext(NonCancellable) {
                        if (runnerPort.state.value.activeExecution?.executionId == cleanupExecId) {
                            runCatching { runnerPort.stop() }
                        }
                    }
                    return
                }
                when (settledCleanup.latestResult) {
                    is ExecutionResult.Completed -> {
                        ctx.journal.info(
                            ctx.executionId,
                            uiTextOf(R.string.album_radiant_sched_tail_close_done),
                        )
                    }

                    else -> {
                        ctx.journal.warn(
                            ctx.executionId,
                            uiTextOf(R.string.album_radiant_sched_tail_close_incomplete),
                        )
                    }
                }
            }
        }
    }

    companion object {
        const val ID = "schedule-stop-deadline"
        private const val POLL_INTERVAL_MS = 15_000L
        private const val DEFAULT_BODY_SETTLE_TIMEOUT_MS = 2_000L

        /** 必须留足余量严格小于 RunLauncher.RELEASE_TIMEOUT_MS (10s)，避免外层超时强取消绕过停机。 */
        private const val TOTAL_RELEASE_BUDGET_MS = 8_500L
        private const val DEFAULT_CLEANUP_TIMEOUT_MS = 6_500L
        private const val MIN_CLEANUP_TIMEOUT_MS = 1_000L
        private val TIME_FORMAT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm")
    }
}
