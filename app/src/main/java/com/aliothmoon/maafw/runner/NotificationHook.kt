package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.notification.NotificationCenter
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationRuntimeEvent
import com.aliothmoon.maafw.notification.NotificationRuntimeEventBus
import com.aliothmoon.maafw.notification.ProgressNotifyInterval
import com.aliothmoon.maafw.notification.RunNotificationMeta
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.callWithTimeout
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import timber.log.Timber
import java.util.concurrent.atomic.AtomicInteger
import kotlin.time.Duration.Companion.minutes
import kotlin.time.Duration.Companion.seconds

/**
 * 整轮启动时冻结通知许可 + 运行期定时汇报进度 + 结束时播报结局
 *
 * 借 [RunEnvHook] 的形状而不是让 UI 观察终态：定时触发时 Activity 可能压根不在，
 * 挂在 ViewModel 上的观察者会整轮漏掉。
 *
 * engage 阶段按 Astra 05-05 原子冻结 [com.aliothmoon.maafw.notification.NotificationRunPermit]
 * 到 [RunContext.notificationPermit]（order=-5，早于 [CompletionScreenshotHook] order=35），
 * 并在开启周期进度通知时启动按分钟节流的轻量进度协程；release 时先撤协程再发送最终报告。
 */
class NotificationHook(
    private val center: NotificationCenter,
    private val runnerPort: RunnerPort? = null,
    private val scope: CoroutineScope? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) : RunEnvHook {

    override val id: String = "notification"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.NOTIFICATION
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val startedAtMs = clock()
        val permit = center.createRunPermit(ctx.executionId, startedAtMs = startedAtMs)
        ctx.notificationPermit.set(permit)

        val runMeta = RunNotificationMeta(
            executionId = ctx.executionId,
            startedAtMs = startedAtMs,
            profileName = ctx.plan.projectName.takeIf(String::isNotBlank),
            plannedTaskCount = ctx.plan.tasks.size,
            taskLabels = ctx.plan.taskLabelMap(),
            taskInstanceLabels = ctx.plan.taskInstanceLabelMap(),
        )

        val latestWoodcuttingCount = AtomicInteger(0)

        // 订阅运行期事件流：#859 无渔获告警、#921/#960 璀璨鱼即时外推、#950 伐木累计计数快照
        val runtimeEventJob: Job? = scope?.launch {
            NotificationRuntimeEventBus.events.collect { event ->
                val active = runnerPort?.state?.value?.activeExecution
                if (runnerPort != null && active?.executionId != ctx.executionId) {
                    return@collect
                }
                when (event) {
                    is NotificationRuntimeEvent.NoCatchAlert -> runCatching {
                        center.onNoCatchAlert(
                            permit = permit,
                            runMeta = runMeta,
                            event = event,
                            activeExecution = active,
                        )
                    }.onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "no-catch alert notification failed")
                    }

                    is NotificationRuntimeEvent.RadiantCatch -> runCatching {
                        center.onRadiantCatch(
                            permit = permit,
                            runMeta = runMeta,
                            event = event,
                            activeExecution = active,
                        )
                    }.onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "radiant catch notification failed")
                    }

                    is NotificationRuntimeEvent.WoodcuttingProgress -> {
                        // 仅覆盖最新累计快照，绝不对重复快照求和
                        latestWoodcuttingCount.set(event.count.coerceAtLeast(0))
                    }
                }
            }
        }

        val progressJob: Job? = if (
            scope != null && permit.initialSettings.progressNotifyEnabled.toPrefBoolean()
        ) {
            val intervalMinutes = ProgressNotifyInterval.parse(
                permit.initialSettings.progressNotifyIntervalMinutes,
            )
            scope.launch {
                var lastSentAtMs = startedAtMs
                while (isActive) {
                    val expectedRev = center.policyRevisions.current.progressRev
                    delay(intervalMinutes.minutes)
                    // 本轮若已结束或被新轮次顶替，立即退出，避免串轮误报
                    val active = runnerPort?.state?.value?.activeExecution
                    if (runnerPort != null && active?.executionId != ctx.executionId) {
                        if (runnerPort.state.value.phase == RunnerPhase.Idle) break
                        continue
                    }
                    runCatching {
                        center.onProgressTick(
                            permit = permit,
                            runMeta = runMeta,
                            activeExecution = active,
                            lastSentAtMs = lastSentAtMs,
                            expectedPolicyRevision = expectedRev,
                            activeExecutionProvider = { runnerPort?.state?.value?.activeExecution },
                        )
                    }.onSuccess { sentAt ->
                        if (sentAt != null) lastSentAtMs = sentAt
                    }.onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "periodic progress notification failed")
                    }
                }
            }
        } else {
            null
        }

        val woodcuttingJob: Job? = if (
            scope != null && permit.initialSettings.woodcuttingIntervalNotifyEnabled.toPrefBoolean()
        ) {
            val intervalMinutes = ProgressNotifyInterval.parse(
                permit.initialSettings.woodcuttingIntervalMinutes,
            )
            scope.launch {
                var lastSentAtMs = startedAtMs
                while (isActive) {
                    val expectedRev = center.policyRevisions.current.woodcuttingRev
                    delay(intervalMinutes.minutes)
                    val active = runnerPort?.state?.value?.activeExecution
                    if (runnerPort != null && active?.executionId != ctx.executionId) {
                        if (runnerPort.state.value.phase == RunnerPhase.Idle) break
                        continue
                    }
                    runCatching {
                        center.onWoodcuttingProgressTick(
                            permit = permit,
                            runMeta = runMeta,
                            confirmedCount = latestWoodcuttingCount.get(),
                            activeExecution = active,
                            lastSentAtMs = lastSentAtMs,
                            expectedPolicyRevision = expectedRev,
                            activeExecutionProvider = { runnerPort?.state?.value?.activeExecution },
                        )
                    }.onSuccess { sentAt ->
                        if (sentAt != null) lastSentAtMs = sentAt
                    }.onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "woodcutting interval notification failed")
                    }
                }
            }
        } else {
            null
        }

        val bazaarJob: Job? = if (
            scope != null && permit.initialSettings.bazaarFishingIntervalNotifyEnabled.toPrefBoolean()
        ) {
            val intervalMinutes = ProgressNotifyInterval.parse(
                permit.initialSettings.bazaarFishingIntervalMinutes,
            )
            scope.launch {
                var lastSentAtMs = startedAtMs
                while (isActive) {
                    val expectedRev = center.policyRevisions.current.bazaarRev
                    delay(intervalMinutes.minutes)
                    val active = runnerPort?.state?.value?.activeExecution
                    if (runnerPort != null && active?.executionId != ctx.executionId) {
                        if (runnerPort.state.value.phase == RunnerPhase.Idle) break
                        continue
                    }
                    runCatching {
                        center.onBazaarFishingProgressTick(
                            permit = permit,
                            runMeta = runMeta,
                            activeExecution = active,
                            lastSentAtMs = lastSentAtMs,
                            expectedPolicyRevision = expectedRev,
                            activeExecutionProvider = { runnerPort?.state?.value?.activeExecution },
                        )
                    }.onSuccess { sentAt ->
                        if (sentAt != null) lastSentAtMs = sentAt
                    }.onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "bazaar fishing interval notification failed")
                    }
                }
            }
        } else {
            null
        }

        return EngageResult.Engaged { reason ->
            runtimeEventJob?.cancel()
            progressJob?.cancel()
            woodcuttingJob?.cancel()
            bazaarJob?.cancel()
            center.onRunFinished(
                reason = reason,
                stoppedAtLimit = ctx.stoppedAtLimit.get(),
                screenshot = ctx.endScreenshot.get()?.let(::NotificationImage),
                permit = permit,
                runMeta = runMeta,
            )
        }
    }
}

/**
 * 完成推送附带的结束画面
 *
 * 自己占一个收尾位而不是让 [NotificationHook] 截：那个排在最后，收尾到它时目标应用已被
 * `close-target-app` 关掉、屏保撤了、屏幕也熄了，截到的是空屏。
 *
 * Astra 05-05：优先消费 [RunContext.notificationPermit] 的启动许可，且在收尾抓图前做一次
 * `start ∩ current` 交集复核，运行期间若关闭附图/停用渠道/改收件人则直接跳过跨进程截屏。
 */
class CompletionScreenshotHook(
    private val center: NotificationCenter,
    private val servicePort: PrivilegedServicePort,
) : RunEnvHook {

    override val id: String = "completion-screenshot"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.COMPLETION_SCREENSHOT
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val permit = ctx.notificationPermit.get()
        val wanted = permit?.initialImageAuthorized ?: center.wantsCompletionScreenshot()
        if (!wanted) return EngageResult.Skipped()
        return EngageResult.Engaged(Release { reason ->
            if (reason !is RunEndReason.Ran || reason.result !is ExecutionResult.Completed) return@Release
            val activePermit = ctx.notificationPermit.get()
            if (activePermit != null && !center.canCaptureCompletionScreenshot(activePermit)) return@Release
            val jpeg = servicePort.callWithTimeout(CAPTURE_TIMEOUT) { it.captureFrameJpeg(JPEG_QUALITY) }
            ctx.endScreenshot.set(jpeg?.takeIf { it.isNotEmpty() })
        })
    }

    private companion object {
        val CAPTURE_TIMEOUT = 5.seconds

        /** 特权侧先缩到长边 1280，编码后约 150–250KB */
        const val JPEG_QUALITY = 85
    }
}
