package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.media.ScreenshotCleanupPolicy
import com.aliothmoon.maafw.media.ScreenshotPipeline
import com.aliothmoon.maafw.notification.NotificationCenter
import com.aliothmoon.maafw.notification.NotificationRuntimeEvent
import com.aliothmoon.maafw.notification.NotificationRuntimeEventBus
import com.aliothmoon.maafw.notification.NotificationScheduler
import com.aliothmoon.maafw.notification.RunNotificationMeta
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.callWithTimeout
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.launch
import timber.log.Timber
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import kotlin.time.Duration.Companion.seconds

/**
 * 整轮启动时冻结通知许可 + 动态可重排统一周期调度 + 运行期事件接入 + 结束播报结局。
 *
 * engage 阶段按 Astra 05-05 原子冻结 [com.aliothmoon.maafw.notification.NotificationRunPermit]
 * 到 [RunContext.notificationPermit]（order=-5，早于 [CompletionScreenshotHook] order=35），
 * 并启动单一动态可重排 [NotificationScheduler] 替代原先 3 条独立 `delay` 协程；
 * 修改任意周期通知间隔或开关立即秒级重排生效，release 时先撤调度器并冲刷合并缓冲再发送最终报告。
 */
class NotificationHook(
    private val center: NotificationCenter,
    private val runnerPort: RunnerPort? = null,
    private val scope: CoroutineScope? = null,
    private val clock: () -> Long = System::currentTimeMillis,
    private val scheduler: NotificationScheduler? = null,
    private val screenshotCacheDir: () -> File = ScreenshotPipeline::defaultNotificationCacheDir,
    private val screenshotCleanupPolicy: ScreenshotCleanupPolicy = ScreenshotCleanupPolicy(),
) : RunEnvHook {

    override val id: String = "notification"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.NOTIFICATION
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val startedAtMs = clock()
        val permit = center.createRunPermit(ctx.executionId, startedAtMs = startedAtMs)
        ctx.notificationPermit.set(permit)

        val plannedRefs = ctx.plan.tasks.map { task ->
            TaskDomainResolver.taskRefOf(
                taskId = task.taskName,
                taskInstanceId = task.taskInstanceId,
                displayName = task.label.ifBlank { task.taskName },
            )
        }
        val runMeta = RunNotificationMeta(
            executionId = ctx.executionId,
            startedAtMs = startedAtMs,
            profileName = ctx.plan.projectName.takeIf(String::isNotBlank),
            plannedTaskCount = ctx.plan.tasks.size,
            taskLabels = ctx.plan.taskLabelMap(),
            taskInstanceLabels = ctx.plan.taskInstanceLabelMap(),
            plannedTasks = plannedRefs,
        )

        // Phase U3：可选 RUN_STARTED 通知（默认关闭，用户显式开启才外推）
        try {
            center.onRunStarted(permit = permit, runMeta = runMeta)
        } catch (ce: CancellationException) {
            throw ce
        } catch (err: Throwable) {
            Timber.w(err, "run-started notification failed")
        }

        val latestWoodcuttingCount = AtomicInteger(0)

        // 单一动态可重排调度器：统一管理通用进度 / 伐木 / 集市钓鱼 + 高频合并窗口到期冲刷
        val effectiveScheduler = scheduler ?: NotificationScheduler(
            settingsFlow = center.settingsFlow,
            clock = clock,
        )
        val schedulerSession: NotificationScheduler.Session? = scope?.let { activeScope ->
            effectiveScheduler.start(
                scope = activeScope,
                executionId = ctx.executionId,
                startedAtMs = startedAtMs,
                initialSettings = permit.initialSettings,
                policyRevisions = center.policyRevisions,
                runnerPort = runnerPort,
                callbacks = NotificationScheduler.Callbacks(
                    onProgressTick = { lastSentAtMs, expectedRev ->
                        center.onProgressTick(
                            permit = permit,
                            runMeta = runMeta,
                            activeExecution = runnerPort?.state?.value?.activeExecution,
                            lastSentAtMs = lastSentAtMs,
                            expectedPolicyRevision = expectedRev,
                            activeExecutionProvider = { runnerPort?.state?.value?.activeExecution },
                        )
                    },
                    onWoodcuttingTick = { lastSentAtMs, expectedRev ->
                        center.onWoodcuttingProgressTick(
                            permit = permit,
                            runMeta = runMeta,
                            confirmedCount = latestWoodcuttingCount.get(),
                            activeExecution = runnerPort?.state?.value?.activeExecution,
                            lastSentAtMs = lastSentAtMs,
                            expectedPolicyRevision = expectedRev,
                            activeExecutionProvider = { runnerPort?.state?.value?.activeExecution },
                        )
                    },
                    onBazaarTick = { lastSentAtMs, expectedRev ->
                        center.onBazaarFishingProgressTick(
                            permit = permit,
                            runMeta = runMeta,
                            activeExecution = runnerPort?.state?.value?.activeExecution,
                            lastSentAtMs = lastSentAtMs,
                            expectedPolicyRevision = expectedRev,
                            activeExecutionProvider = { runnerPort?.state?.value?.activeExecution },
                        )
                    },
                    nextCoalesceFlushAtMs = { center.nextCoalesceFlushAtMs(ctx.executionId) },
                    onFlushCoalesced = {
                        center.flushCoalescedNotifications(
                            permit = permit,
                            runMeta = runMeta,
                            forceAll = false,
                            executionId = ctx.executionId,
                        )
                    },
                ),
            )
        }

        // 订阅运行期事件流：#859 无渔获告警、#921/#960 璀璨鱼即时外推/合并、#950 伐木累计计数快照
        val runtimeEventJob: Job? = scope?.launch {
            NotificationRuntimeEventBus.events.collect { event ->
                val active = runnerPort?.state?.value?.activeExecution
                if (runnerPort != null && active?.executionId != ctx.executionId) {
                    return@collect
                }
                when (event) {
                    is NotificationRuntimeEvent.NoCatchAlert -> try {
                        center.onNoCatchAlert(
                            permit = permit,
                            runMeta = runMeta,
                            event = event,
                            activeExecution = active,
                        )
                    } catch (ce: CancellationException) {
                        throw ce
                    } catch (err: Throwable) {
                        Timber.w(err, "no-catch alert notification failed")
                    }

                    is NotificationRuntimeEvent.RadiantCatch -> try {
                        center.onRadiantCatch(
                            permit = permit,
                            runMeta = runMeta,
                            event = event,
                            activeExecution = active,
                        )
                        if (center.nextCoalesceFlushAtMs(ctx.executionId) != null) {
                            schedulerSession?.wakeNow()
                        }
                    } catch (ce: CancellationException) {
                        throw ce
                    } catch (err: Throwable) {
                        Timber.w(err, "radiant catch notification failed")
                    }

                    is NotificationRuntimeEvent.WoodcuttingProgress -> {
                        // 仅覆盖最新累计快照，绝不对重复快照求和
                        latestWoodcuttingCount.set(event.count.coerceAtLeast(0))
                    }
                }
            }
        }

        return EngageResult.Engaged { reason ->
            runtimeEventJob?.cancelAndJoin()
            schedulerSession?.cancelAndJoin()
            try {
                center.flushCoalescedNotifications(
                    permit = permit,
                    runMeta = runMeta,
                    forceAll = true,
                    executionId = ctx.executionId,
                )
            } catch (ce: CancellationException) {
                throw ce
            } catch (err: Throwable) {
                Timber.w(err, "flush coalesced notifications on release failed")
            }
            val rawEndShot = ctx.endScreenshot.getAndSet(null)
            val cacheDir = runCatching { screenshotCacheDir() }.getOrNull()
            val stagedFile = if (rawEndShot != null && rawEndShot.isNotEmpty() && cacheDir != null) {
                ScreenshotPipeline.stageNotificationScreenshotBytes(
                    rawBytes = rawEndShot,
                    executionId = ctx.executionId,
                    cacheDir = cacheDir,
                    nowMs = clock(),
                )
            } else {
                null
            }
            if (rawEndShot != null && rawEndShot.isNotEmpty() && stagedFile == null) {
                Timber.w("NotificationHook: failed to stage completion screenshot for run=%s; dropping attachment", ctx.executionId)
            }
            try {
                center.onRunFinished(
                    reason = reason,
                    stoppedAtLimit = ctx.stoppedAtLimit.get(),
                    screenshot = null,
                    permit = permit,
                    runMeta = runMeta,
                    screenshotFile = stagedFile,
                )
            } finally {
                runCatching { stagedFile?.delete() }
                if (cacheDir != null) {
                    runCatching {
                        ScreenshotPipeline.cleanupExpiredScreenshots(
                            cacheDir = cacheDir,
                            policy = screenshotCleanupPolicy,
                            nowMs = clock(),
                            allowedParentRoot = cacheDir.parentFile,
                        )
                    }.onFailure { Timber.w(it, "cleanup expired notification screenshots failed") }
                }
            }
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
