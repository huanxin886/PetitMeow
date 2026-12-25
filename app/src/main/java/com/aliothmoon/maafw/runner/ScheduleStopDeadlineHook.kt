package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/**
 * 定时任务跨天/当日结束时间窗口守卫（对应 MaaPetit #1517）
 *
 * 挂 [Anchor.AfterAccepted]：只守真正被受理的那一轮，且按 [RunContext.executionId] 精确比对，
 * 到点只停这一轮队列、不误伤后续手动或其他定时轮次。
 * 采用短间隔轮询壁钟时间，避免设备息屏 Doze 导致单次长 `delay` 漂移而错过截止时刻；
 * 到点停下前先置位 [RunContext.stoppedAtLimit]，让收尾（关应用、熄屏、通知）按到限结束处理而非手动取消。
 */
class ScheduleStopDeadlineHook(
    private val runnerPort: RunnerPort,
    private val scope: CoroutineScope,
    private val clockMs: () -> Long = System::currentTimeMillis,
    private val zoneId: () -> ZoneId = ZoneId::systemDefault,
    private val pollIntervalMs: Long = POLL_INTERVAL_MS,
) : RunEnvHook {

    override val id: String = ID
    override val anchor: Anchor = Anchor.AfterAccepted
    override val order: Int = HookOrder.SCHEDULE_STOP_DEADLINE
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val stopAtMs = (ctx.trigger as? RunTrigger.Schedule)?.options?.scheduledStopAtEpochMs
            ?: return EngageResult.Skipped()
        val label = Instant.ofEpochMilli(stopAtMs).atZone(zoneId()).format(TIME_FORMAT)
        val job = scope.launch {
            while (true) {
                val remaining = stopAtMs - clockMs()
                if (remaining <= 0L) break
                delay(minOf(remaining, pollIntervalMs))
            }
            // 本轮若已自然结束或被其他轮次顶替，严禁调用 stop() 误杀新一轮
            if (runnerPort.state.value.activeExecution?.executionId != ctx.executionId) return@launch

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
        return EngageResult.Engaged { job.cancel() }
    }

    companion object {
        const val ID = "schedule-stop-deadline"
        private const val POLL_INTERVAL_MS = 15_000L
        private val TIME_FORMAT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm")
    }
}
