package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.i18n.uiTextPlural
import com.aliothmoon.maafw.media.ScreenshotPipeline
import com.aliothmoon.maafw.media.ScreenshotProfile
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.withoutConnectCause
import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.TaskResult
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.notification.DispatchDecision
import io.github.huanxin886.petitmeow.core.notification.NotificationEventType
import io.github.huanxin886.petitmeow.core.notification.NotificationRateLimiter
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import io.github.huanxin886.petitmeow.core.notification.TaskRef
import io.github.huanxin886.petitmeow.core.notification.TimingBottleneckItem
import io.github.huanxin886.petitmeow.core.notification.UnifiedNotificationPolicyConfig
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.emptyFlow
import kotlinx.coroutines.launch
import timber.log.Timber
import java.io.File
import java.text.SimpleDateFormat
import java.time.ZoneId
import java.util.Date
import java.util.Locale

/**
 * 「什么时候该发什么通知」的唯一落点：系统通知、统一策略内核（过滤/免打扰/节流/合并/模板）与外部推送在这里汇合。
 */
class NotificationCenter(
    private val eventNotifier: RunEventNotifier,
    private val external: ExternalNotificationService,
    private val settings: NotificationSettingsManager,
    private val recorder: RunLogRecorder,
    private val renderText: (UiText) -> String,
    private val servicePort: PrivilegedServicePort,
    private val fishingSummaryProvider: (runStartMs: Long, runEndMs: Long) -> NotificationReport.FishingSummary? = { _, _ -> null },
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    val policyRevisions: NotificationPolicyRevisionStore = NotificationPolicyRevisionStore(),
    private val observerScope: CoroutineScope? = null,
    val rateLimiter: NotificationRateLimiter = NotificationRateLimiter(clock = clock, zoneId = { zoneId }),
    private val timingBottlenecksProvider: () -> List<TimingBottleneckItem> = { emptyList() },
    private val notificationScreenshotProcessor: (file: File, maskUid: Boolean) -> ByteArray? =
        ScreenshotPipeline::processForNotification,
    private val notificationScreenshotBytesProcessor: (bytes: ByteArray, maskUid: Boolean) -> ByteArray? =
        { raw, maskUid ->
            ScreenshotPipeline.processBytesToJpegBytes(
                rawBytes = raw,
                profile = ScreenshotProfile.NOTIFICATION_ATTACHMENT,
                maskUid = maskUid,
            )
        },
    private val deviceBatteryProvider: () -> NotificationReport.DeviceBattery? = { null },
) {
    /** 供 [NotificationScheduler] 订阅配置变更以秒级动态重排。 */
    val settingsFlow: Flow<NotificationSettings>
        get() = runCatching { settings.settings }.getOrElse { emptyFlow() }

    init {
        observerScope?.launch {
            var lastObserved: NotificationSettings? = null
            settings.settings.collect { next ->
                lastObserved?.let { prev ->
                    policyRevisions.syncFromSettings(prev, next)
                    external.receiptTracker.revokeChangedProviders(
                        previous = prev,
                        next = next,
                        providerIds = external.registeredProviderIds(),
                        secretFingerprintProvider = external::currentSecretFingerprint,
                    )
                }
                lastObserved = next
            }
        }
    }

    suspend fun createRunPermit(runId: String, startedAtMs: Long = clock()): NotificationRunPermit {
        val current = settings.current()
        return external.buildRunPermit(runId = runId, settings = current, startedAtMs = startedAtMs)
    }

    suspend fun canCaptureCompletionScreenshot(permit: NotificationRunPermit?): Boolean {
        val current = settings.current()
        return if (permit != null) {
            permit.canAttachScreenshot(current)
        } else {
            current.attachScreenshot.toPrefBoolean() &&
                current.sendOnComplete.toPrefBoolean(default = true) &&
                external.hasImageChannel()
        }
    }

    /** Phase U3：一轮任务启动时的可选外推通知（默认关闭，策略开启 `sendOnStart` 时生效）。 */
    suspend fun onRunStarted(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
    ): Boolean {
        val current = settings.current()
        val policy = current.resolvedUnifiedPolicy()
        if (!policy.sendOnStart) return false
        if (permit.intersectRecipients(current).isEmpty()) return false

        val nowMs = clock()
        val labels = ReportLabels.resolve(renderText)
        val baseReport = NotificationReport(
            status = NotificationReportStatus.RUN_STARTED,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = renderText(uiTextOf(R.string.notification_event_run_started_title)),
            summary = renderText(
                uiTextOf(
                    R.string.notification_event_run_started_body,
                    runMeta.profileName ?: labels.footerBrand,
                    runMeta.plannedTaskCount,
                ),
            ),
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.RUN_STARTED, renderText),
            profileName = runMeta.profileName,
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            taskRef = runMeta.plannedTasks.firstOrNull(),
            involvedTasks = runMeta.plannedTasks,
            eventType = NotificationEventType.RUN_STARTED,
            executionId = runMeta.executionId,
        )
        return dispatchUnifiedExternal(baseReport, policy, nowMs, image = null, permit = permit)
    }

    suspend fun onRunFinished(
        reason: RunEndReason,
        stoppedAtLimit: Boolean = false,
        screenshot: NotificationImage? = null,
        permit: NotificationRunPermit? = null,
        runMeta: RunNotificationMeta? = null,
        screenshotFile: File? = null,
    ) {
        val result = (reason as? RunEndReason.Ran)?.result ?: return
        val nowMs = clock()
        val current = settings.current()
        val policy = current.resolvedUnifiedPolicy()

        val isTrueManualStop = result is ExecutionResult.Cancelled &&
            (result.stopOrigin == StopOrigin.USER_CANCEL || result.stopOrigin == StopOrigin.NONE) &&
            !isConfigHardRejectCode(result.errorCode)
        if (result is ExecutionResult.Cancelled && (stoppedAtLimit || isTrueManualStop)) {
            if (stoppedAtLimit) {
                val limitTitle = renderText(uiTextOf(R.string.notification_event_run_time_limit))
                val limitBody = renderText(uiTextOf(R.string.notification_event_run_time_limit_body))
                eventNotifier.notifyRunFinished(limitTitle, limitBody, isError = false)
                if (!policy.externalTimeLimitPushEnabled) return
                val bottlenecks = safeBottlenecks()
                val report = buildComposedRunReport(
                    status = NotificationReportStatus.TIME_LIMIT,
                    title = limitTitle,
                    summary = limitBody,
                    taskResults = result.taskResults,
                    current = current,
                    runMeta = runMeta,
                    nowMs = nowMs,
                    bottlenecks = bottlenecks,
                )
                dispatchUnifiedExternal(report, policy, nowMs, image = null, permit = permit, timingBottlenecks = bottlenecks)
                return
            }
            if (!current.sendOnManualStop.toPrefBoolean()) return
            val bottlenecks = safeBottlenecks()
            val report = buildComposedRunReport(
                status = NotificationReportStatus.MANUAL_STOP,
                title = renderText(uiTextOf(R.string.notification_event_run_manual_stop)),
                summary = renderText(
                    uiTextOf(
                        R.string.notification_event_run_manual_stop_body,
                        result.taskResults.count { it.success },
                        maxOf(runMeta?.plannedTaskCount ?: 0, result.taskResults.size),
                    ),
                ),
                taskResults = result.taskResults,
                current = current,
                runMeta = runMeta,
                nowMs = nowMs,
                bottlenecks = bottlenecks,
            )
            dispatchUnifiedExternal(report, policy, nowMs, image = null, permit = permit, timingBottlenecks = bottlenecks)
            return
        }

        val outcome = describe(result, runMeta)
        val title = renderText(outcome.title)
        val body = renderText(outcome.body)
        eventNotifier.notifyRunFinished(title, body, outcome.isError)

        val wanted = when (outcome.trigger) {
            Trigger.COMPLETE -> current.sendOnComplete.toPrefBoolean(default = true)
            Trigger.SERVICE_DIED -> current.sendOnServiceDied.toPrefBoolean()
            Trigger.ERROR -> current.sendOnError.toPrefBoolean(default = true)
        }
        if (!wanted) return

        val bottlenecks = safeBottlenecks()
        val report = buildComposedRunReport(
            status = outcome.status,
            title = title,
            summary = body,
            taskResults = result.taskResults,
            current = current,
            runMeta = runMeta,
            nowMs = nowMs,
            bottlenecks = bottlenecks,
        )
        val maskUid = (permit?.initialSettings?.shouldMaskNotificationScreenshotUid() == true) ||
            current.shouldMaskNotificationScreenshotUid()
        val allowShot = outcome.trigger == Trigger.COMPLETE && (permit == null || permit.canAttachScreenshot(current))
        val effectiveShot = when {
            !allowShot -> null
            screenshotFile != null -> processNotificationScreenshotFile(screenshotFile, maskUid)
            screenshot != null -> processNotificationScreenshotImage(screenshot, maskUid)
            else -> null
        }
        dispatchUnifiedExternal(report, policy, nowMs, image = effectiveShot, permit = permit, timingBottlenecks = bottlenecks)
    }

    /** 经统一 [ScreenshotPipeline.processForNotification] 处理通知结束附图；开启打码时 fail-closed 返回 null。 */
    internal fun processNotificationScreenshotFile(file: File, maskUid: Boolean): NotificationImage? {
        val bytes = runCatching { notificationScreenshotProcessor(file, maskUid) }
            .onFailure { Timber.w(it, "NotificationCenter: notification screenshot processing failed (maskUid=%s)", maskUid) }
            .getOrNull()
        return bytes?.takeIf { it.isNotEmpty() }?.let(::NotificationImage)
    }

    /** 直传 [NotificationImage] 分支在开启打码时同样强制经 [ScreenshotPipeline] 脱敏（fail-closed 绝不外发原图）。 */
    internal fun processNotificationScreenshotImage(image: NotificationImage, maskUid: Boolean): NotificationImage? {
        if (!maskUid) return image
        val bytes = runCatching { notificationScreenshotBytesProcessor(image.bytes, true) }
            .onFailure { Timber.w(it, "NotificationCenter: direct notification screenshot masking failed (fail-closed)") }
            .getOrNull()
        return bytes?.takeIf { it.isNotEmpty() }?.let(::NotificationImage)
    }

    suspend fun onProgressTick(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
        activeExecution: ActiveExecution? = null,
        lastSentAtMs: Long = 0L,
        expectedPolicyRevision: Long? = null,
        activeExecutionProvider: (() -> ActiveExecution?)? = null,
    ): Long? {
        val current = settings.current()
        if (!current.progressNotifyEnabled.toPrefBoolean()) return null
        if (expectedPolicyRevision != null && policyRevisions.current.progressRev != expectedPolicyRevision) return null
        val liveBefore = activeExecutionProvider?.invoke() ?: activeExecution
        if (liveBefore != null && liveBefore.executionId != runMeta.executionId) return null
        val nowMs = clock()
        val intervalMs = ProgressNotifyInterval.parse(current.progressNotifyIntervalMinutes) * 60_000L
        if (lastSentAtMs > 0L && (nowMs - lastSentAtMs) < intervalMs) return null
        if (permit.intersectRecipients(current).isEmpty()) return null

        val includeFishing = current.includeFishingSummary.toPrefBoolean(default = true)
        val fishingSummary = if (includeFishing) {
            runCatching { fishingSummaryProvider(runMeta.startedAtMs, nowMs) }
                .onFailure { Timber.w(it, "NotificationCenter: fishingSummaryProvider failed in onProgressTick") }
                .getOrNull()
        } else {
            null
        }
        if (expectedPolicyRevision != null && policyRevisions.current.progressRev != expectedPolicyRevision) return null
        val liveAfter = activeExecutionProvider?.invoke() ?: liveBefore
        if (liveAfter != null && liveAfter.executionId != runMeta.executionId) return null
        val postSettings = settings.current()
        if (!postSettings.progressNotifyEnabled.toPrefBoolean()) return null
        if (permit.intersectRecipients(postSettings).isEmpty()) return null

        val bottlenecks = safeBottlenecks()
        val report = NotificationReportComposer.buildProgressReport(
            runMeta = runMeta,
            activeExecution = liveAfter,
            postSettings = postSettings,
            fishingSummary = fishingSummary,
            includeFishing = includeFishing,
            nowMs = nowMs,
            zoneId = zoneId,
            renderText = renderText,
        )
        val sent = dispatchUnifiedExternal(
            baseReport = report,
            policy = postSettings.resolvedUnifiedPolicy(),
            nowMs = nowMs,
            image = null,
            permit = permit,
            timingBottlenecks = bottlenecks,
        )
        return if (sent) nowMs else null
    }

    /** #859: 钓鱼无渔获告警，经 [NotificationRateLimiter] 有界 TTL 去重（替代无界集合）。 */
    suspend fun onNoCatchAlert(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
        event: NotificationRuntimeEvent.NoCatchAlert,
        activeExecution: ActiveExecution? = null,
    ): Boolean {
        if (!event.active) return false
        val current = settings.current()
        if (!current.noCatchNotifyEnabled.toPrefBoolean()) return false
        if (activeExecution != null && activeExecution.executionId != runMeta.executionId) return false
        if (permit.intersectRecipients(current).isEmpty()) return false

        val rev = policyRevisions.current.noCatchRev
        val dedupKey = "no_catch|${runMeta.executionId}|${event.task}|${event.cycle}|$rev"
        val nowMs = clock()
        val report = NotificationReportComposer.buildNoCatchReport(runMeta, event, current, nowMs, zoneId, renderText)
        return dispatchUnifiedExternal(
            baseReport = report,
            policy = current.resolvedUnifiedPolicy(),
            nowMs = nowMs,
            image = null,
            permit = permit,
            dedupKey = dedupKey,
        )
    }

    /** #921/#960: 璀璨鱼即时外推（支持高频合并窗口）。 */
    suspend fun onRadiantCatch(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
        event: NotificationRuntimeEvent.RadiantCatch,
        activeExecution: ActiveExecution? = null,
    ): Boolean {
        val current = settings.current()
        if (!current.radiantCatchNotifyEnabled.toPrefBoolean(default = true)) return false
        if (activeExecution != null && activeExecution.executionId != runMeta.executionId) return false
        if (permit.intersectRecipients(current).isEmpty()) return false

        val nowMs = clock()
        val report = NotificationReportComposer.buildRadiantCatchReport(runMeta, event, current, nowMs, zoneId, renderText)
        val groupTask = report.taskRef?.taskId ?: event.task
        return dispatchUnifiedExternal(
            baseReport = report,
            policy = current.resolvedUnifiedPolicy(),
            nowMs = nowMs,
            image = null,
            permit = permit,
            coalesceGroupKey = "radiant:${runMeta.executionId}:$groupTask",
        )
    }

    /** #950: 伐木任务定时进度推送（优先读 `TaskRef.domain`，保留旧名兜底兼容）。 */
    suspend fun onWoodcuttingProgressTick(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
        confirmedCount: Int,
        activeExecution: ActiveExecution? = null,
        lastSentAtMs: Long = 0L,
        expectedPolicyRevision: Long? = null,
        activeExecutionProvider: (() -> ActiveExecution?)? = null,
    ): Long? {
        val current = settings.current()
        if (!current.woodcuttingIntervalNotifyEnabled.toPrefBoolean()) return null
        if (expectedPolicyRevision != null && policyRevisions.current.woodcuttingRev != expectedPolicyRevision) return null
        val liveBefore = activeExecutionProvider?.invoke() ?: activeExecution
        if (liveBefore != null && (liveBefore.executionId != runMeta.executionId || !isWoodcuttingTask(liveBefore.currentTaskName))) {
            return null
        }
        val nowMs = clock()
        val intervalMs = ProgressNotifyInterval.parse(current.woodcuttingIntervalMinutes) * 60_000L
        if (lastSentAtMs > 0L && (nowMs - lastSentAtMs) < intervalMs) return null
        if (permit.intersectRecipients(current).isEmpty()) return null

        val postSettings = settings.current()
        if (!postSettings.woodcuttingIntervalNotifyEnabled.toPrefBoolean()) return null
        if (permit.intersectRecipients(postSettings).isEmpty()) return null
        if (expectedPolicyRevision != null && policyRevisions.current.woodcuttingRev != expectedPolicyRevision) return null
        val liveAfter = activeExecutionProvider?.invoke() ?: liveBefore
        if (liveAfter != null && (liveAfter.executionId != runMeta.executionId || !isWoodcuttingTask(liveAfter.currentTaskName))) {
            return null
        }

        val bottlenecks = safeBottlenecks()
        val report = NotificationReportComposer.buildWoodcuttingReport(
            runMeta = runMeta,
            confirmedCount = confirmedCount,
            activeExecution = liveAfter,
            postSettings = postSettings,
            nowMs = nowMs,
            zoneId = zoneId,
            renderText = renderText,
        )
        val sent = dispatchUnifiedExternal(
            baseReport = report,
            policy = postSettings.resolvedUnifiedPolicy(),
            nowMs = nowMs,
            image = null,
            permit = permit,
            timingBottlenecks = bottlenecks,
        )
        return if (sent) nowMs else null
    }

    /** #881: 星海集市大桥垂钓定时进度推送（优先读 `TaskRef`，保留旧名兜底兼容）。 */
    suspend fun onBazaarFishingProgressTick(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
        activeExecution: ActiveExecution? = null,
        lastSentAtMs: Long = 0L,
        expectedPolicyRevision: Long? = null,
        activeExecutionProvider: (() -> ActiveExecution?)? = null,
    ): Long? {
        val current = settings.current()
        if (!current.bazaarFishingIntervalNotifyEnabled.toPrefBoolean()) return null
        if (expectedPolicyRevision != null && policyRevisions.current.bazaarRev != expectedPolicyRevision) return null
        val liveBefore = activeExecutionProvider?.invoke() ?: activeExecution
        if (liveBefore != null && (liveBefore.executionId != runMeta.executionId || !isBazaarBridgeFishingTask(liveBefore.currentTaskName))) {
            return null
        }
        val nowMs = clock()
        val intervalMs = ProgressNotifyInterval.parse(current.bazaarFishingIntervalMinutes) * 60_000L
        if (lastSentAtMs > 0L && (nowMs - lastSentAtMs) < intervalMs) return null
        if (permit.intersectRecipients(current).isEmpty()) return null

        val includeFishing = current.includeFishingSummary.toPrefBoolean(default = true)
        val fishingSummary = if (includeFishing) {
            runCatching { fishingSummaryProvider(runMeta.startedAtMs, nowMs) }
                .onFailure { Timber.w(it, "NotificationCenter: fishingSummaryProvider failed in onBazaarFishingProgressTick") }
                .getOrNull()
        } else {
            null
        }
        val postSettings = settings.current()
        if (!postSettings.bazaarFishingIntervalNotifyEnabled.toPrefBoolean()) return null
        if (permit.intersectRecipients(postSettings).isEmpty()) return null
        if (expectedPolicyRevision != null && policyRevisions.current.bazaarRev != expectedPolicyRevision) return null
        val liveAfter = activeExecutionProvider?.invoke() ?: liveBefore
        if (liveAfter != null && (liveAfter.executionId != runMeta.executionId || !isBazaarBridgeFishingTask(liveAfter.currentTaskName))) {
            return null
        }

        val bottlenecks = safeBottlenecks()
        val report = NotificationReportComposer.buildBazaarFishingReport(
            runMeta = runMeta,
            activeExecution = liveAfter,
            fishingSummary = fishingSummary,
            postSettings = postSettings,
            nowMs = nowMs,
            zoneId = zoneId,
            renderText = renderText,
        )
        val sent = dispatchUnifiedExternal(
            baseReport = report,
            policy = postSettings.resolvedUnifiedPolicy(),
            nowMs = nowMs,
            image = null,
            permit = permit,
            timingBottlenecks = bottlenecks,
        )
        return if (sent) nowMs else null
    }

    fun nextCoalesceFlushAtMs(executionId: String? = null): Long? =
        rateLimiter.nextCoalesceFlushAtMs(executionId)

    suspend fun flushCoalescedNotifications(
        permit: NotificationRunPermit?,
        runMeta: RunNotificationMeta?,
        forceAll: Boolean = false,
        executionId: String? = runMeta?.executionId,
    ): Int {
        val nowMs = clock()
        val batches = if (forceAll) {
            rateLimiter.flushAllCoalesced(nowMs, executionId)
        } else {
            rateLimiter.drainReadyCoalesced(nowMs, executionId)
        }
        if (batches.isEmpty()) return 0
        val current = settings.current()
        if (permit != null && permit.intersectRecipients(current).isEmpty()) return 0
        val policy = current.resolvedUnifiedPolicy()
        var sentCount = 0
        for (batch in batches) {
            if (!NotificationEventBridge.shouldDispatchCoalesced(batch.mergedEvent, current, policy, nowMs, zoneId)) {
                continue
            }
            val baseReport = NotificationReportComposer.buildCoalescedReport(
                batch.mergedEvent, runMeta, current, nowMs, zoneId, renderText,
            )
            val styled = NotificationEventBridge.applyTemplate(baseReport, policy, zoneId = zoneId)
            external.sendReport(report = styled, image = null, permit = permit)
            sentCount++
        }
        return sentCount
    }

    internal fun isWoodcuttingTask(taskName: String?, taskRef: TaskRef? = null): Boolean {
        val ref = taskRef ?: taskName?.takeIf(String::isNotBlank)?.let { TaskDomainResolver.taskRefOf(it) }
        if (TaskDomainResolver.isWoodcutting(ref)) return true
        val name = taskName?.lowercase(Locale.ROOT).orEmpty()
        return name.contains("woodcut") || name.contains("伐木")
    }

    internal fun isBazaarBridgeFishingTask(taskName: String?, taskRef: TaskRef? = null): Boolean {
        val ref = taskRef ?: taskName?.takeIf(String::isNotBlank)?.let { TaskDomainResolver.taskRefOf(it) }
        if (TaskDomainResolver.isBazaarBridgeFishing(ref)) return true
        val name = taskName?.lowercase(Locale.ROOT).orEmpty()
        return name.contains("bazaar") || name.contains("集市")
    }

    suspend fun buildTestReportAsync(title: String, body: String): NotificationReport =
        NotificationEventBridge.applyTemplate(
            report = buildTestReport(title, body),
            policy = settings.current().resolvedUnifiedPolicy(),
            zoneId = zoneId,
        )

    fun buildTestReport(title: String, body: String): NotificationReport {
        val nowMs = clock()
        val labels = ReportLabels.resolve(renderText)
        return NotificationReport(
            status = NotificationReportStatus.TEST,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = title,
            summary = body,
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.TEST, renderText),
            timestampMs = nowMs,
            labels = labels,
            eventType = NotificationEventType.TEST,
        )
    }

    suspend fun wantsCompletionScreenshot(): Boolean {
        val current = settings.current()
        return current.attachScreenshot.toPrefBoolean() &&
            current.sendOnComplete.toPrefBoolean(default = true) &&
            external.hasImageChannel()
    }

    fun notifyShizukuDown(afterBoot: Boolean) {
        eventNotifier.notifyShizukuDown(
            title = renderText(uiTextOf(R.string.notification_shizuku_down_title)),
            text = renderText(
                uiTextOf(
                    if (afterBoot) R.string.notification_shizuku_down_after_boot
                    else R.string.notification_shizuku_down_stopped,
                ),
            ),
        )
    }

    fun withdrawShizukuDown() = eventNotifier.cancelShizukuDown()

    /** 运行中告警（看门狗/风控/过热）：默认仅系统通知，开启 `externalAlertPushEnabled` 后同步外推。 */
    fun onRunAlert(message: UiText) {
        val title = renderText(uiTextOf(R.string.notification_run_alert_title))
        val text = renderText(message)
        eventNotifier.notifyRunAlert(title, text)
        observerScope?.launch {
            try {
                pushRunAlertExternalIfEnabled(title = title, text = text)
            } catch (ce: CancellationException) {
                throw ce
            } catch (err: Throwable) {
                Timber.w(err, "external run-alert push failed")
            }
        }
    }

    suspend fun onRunAlertSuspend(
        message: UiText,
        permit: NotificationRunPermit? = null,
        runMeta: RunNotificationMeta? = null,
        taskRef: TaskRef? = null,
    ): Boolean {
        val title = renderText(uiTextOf(R.string.notification_run_alert_title))
        val text = renderText(message)
        eventNotifier.notifyRunAlert(title, text)
        return pushRunAlertExternalIfEnabled(title, text, permit, runMeta, taskRef)
    }

    private suspend fun pushRunAlertExternalIfEnabled(
        title: String,
        text: String,
        permit: NotificationRunPermit? = null,
        runMeta: RunNotificationMeta? = null,
        taskRef: TaskRef? = null,
    ): Boolean {
        val current = settings.current()
        val policy = current.resolvedUnifiedPolicy()
        if (!policy.externalAlertPushEnabled) return false
        val nowMs = clock()
        val baseReport = NotificationReport(
            status = NotificationReportStatus.RUN_ALERT,
            severity = NotificationReportSeverity.ERROR,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = title,
            summary = text,
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.RUN_ALERT, renderText),
            profileName = runMeta?.profileName,
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = ReportLabels.resolve(renderText),
            taskRef = taskRef,
            eventType = NotificationEventType.RUNTIME_ANOMALY,
            executionId = runMeta?.executionId.orEmpty(),
        )
        return dispatchUnifiedExternal(baseReport, policy, nowMs, image = null, permit = permit)
    }

    suspend fun onSchedulesNotStarted(strategyNames: List<String>, reason: UiText, notice: ScheduleNotice) =
        onScheduleNotStarted(
            strategyNames.joinToString(renderText(uiTextOf(R.string.common_list_separator))),
            reason,
            notice,
        )

    suspend fun onScheduleNotStarted(strategyName: String, reason: UiText, notice: ScheduleNotice) {
        val skipped = notice == ScheduleNotice.SKIPPED
        val title = renderText(
            uiTextOf(if (skipped) R.string.notification_schedule_skipped else R.string.notification_schedule_failed),
        )
        val text = renderText(uiTextOf(R.string.notification_schedule_detail, strategyName, reason.withoutConnectCause()))
        val backendDown = notice == ScheduleNotice.BACKEND_DOWN
        if (backendDown) eventNotifier.cancelShizukuDown()
        eventNotifier.notifyScheduleNotStarted(title, text, isError = !skipped, offerShizuku = backendDown)
        if (skipped) return
        val current = settings.current()
        if (!current.sendOnError.toPrefBoolean(default = true)) return

        val nowMs = clock()
        val baseReport = NotificationReport(
            status = NotificationReportStatus.SCHEDULE_FAILED,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = title,
            summary = text,
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.SCHEDULE_FAILED, renderText),
            profileName = strategyName.takeIf(String::isNotBlank),
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = ReportLabels.resolve(renderText),
            eventType = NotificationEventType.SCHEDULE_EVENT,
        )
        dispatchUnifiedExternal(baseReport, current.resolvedUnifiedPolicy(), nowMs, image = null, permit = null)
    }

    private fun dispatchUnifiedExternal(
        baseReport: NotificationReport,
        policy: UnifiedNotificationPolicyConfig,
        nowMs: Long,
        image: NotificationImage?,
        permit: NotificationRunPermit?,
        dedupKey: String? = null,
        coalesceGroupKey: String? = null,
        timingBottlenecks: List<TimingBottleneckItem> = emptyList(),
    ): Boolean {
        val enrichedReport = if (baseReport.deviceBattery != null) {
            baseReport
        } else {
            val sampled = runCatching { deviceBatteryProvider() }.getOrNull()
            if (sampled != null) baseReport.copy(deviceBattery = sampled) else baseReport
        }
        val event = NotificationEventBridge.toTaskNotificationEvent(
            report = enrichedReport,
            dedupKey = dedupKey,
            coalesceGroupKey = coalesceGroupKey,
            timingBottlenecks = timingBottlenecks,
        )
        return when (val decision = rateLimiter.evaluateGlobal(event, policy, nowMs)) {
            is DispatchDecision.Allow -> {
                val styled = NotificationEventBridge.applyTemplate(
                    report = enrichedReport,
                    policy = policy,
                    timingBottlenecks = timingBottlenecks,
                    zoneId = zoneId,
                )
                external.sendReport(report = styled, image = image, permit = permit)
                true
            }
            is DispatchDecision.Coalesced -> {
                Timber.d("Notification coalesced: group=%s pending=%d", decision.groupKey, decision.pendingCount)
                false
            }
            is DispatchDecision.Suppressed -> {
                Timber.d("Notification suppressed: reason=%s retryAfterMs=%d", decision.reason, decision.retryAfterMs)
                false
            }
        }
    }

    private fun buildComposedRunReport(
        status: NotificationReportStatus,
        title: String,
        summary: String,
        taskResults: List<TaskResult>,
        current: NotificationSettings,
        runMeta: RunNotificationMeta?,
        nowMs: Long,
        bottlenecks: List<TimingBottleneckItem>,
    ): NotificationReport {
        val fishingSummary = if (current.includeFishingSummary.toPrefBoolean(default = true)) {
            val startMs = runMeta?.startedAtMs ?: (nowMs - FALLBACK_FISHING_WINDOW_MS)
            runCatching { fishingSummaryProvider(startMs, nowMs) }.getOrNull()
        } else {
            null
        }
        val logs = if (current.includeLogDetails.toPrefBoolean()) collectLogTail() else emptyList()
        return NotificationReportComposer.buildRunReport(
            status = status,
            title = title,
            summary = summary,
            taskResults = taskResults,
            current = current,
            runMeta = runMeta,
            nowMs = nowMs,
            zoneId = zoneId,
            renderText = renderText,
            fishingSummary = fishingSummary,
            logTail = logs,
            bottlenecks = bottlenecks,
        )
    }

    private fun safeBottlenecks(): List<TimingBottleneckItem> =
        runCatching { timingBottlenecksProvider() }.getOrElse { emptyList() }

    private fun describe(result: ExecutionResult, runMeta: RunNotificationMeta?): Outcome {
        if (result is ExecutionResult.Failed &&
            servicePort.serviceState.value == PrivilegedServiceState.Died
        ) {
            val body = if (result.reason == uiTextOf(R.string.service_died_shizuku_stopped)) {
                result.reason
            } else {
                uiTextOf(R.string.notification_event_service_died_body)
            }
            return Outcome(
                title = uiTextOf(R.string.notification_event_service_died),
                body = body,
                isError = true,
                trigger = Trigger.SERVICE_DIED,
                status = NotificationReportStatus.SERVICE_DIED,
            )
        }
        return when (result) {
            is ExecutionResult.Completed -> Outcome(
                title = uiTextOf(R.string.notification_event_run_completed),
                body = uiTextPlural(
                    R.plurals.notification_event_run_completed_body,
                    result.taskResults.size,
                    result.taskResults.size,
                ),
                isError = false,
                trigger = Trigger.COMPLETE,
                status = NotificationReportStatus.SUCCESS,
            )
            is ExecutionResult.CompletedWithFailures -> {
                val primaryCode = result.errorCode?.takeIf(String::isNotBlank)
                if (isConfigHardRejectCode(primaryCode)) {
                    Outcome(
                        title = uiTextOf(R.string.notification_event_run_config_failed),
                        body = uiTextOf(R.string.notification_event_run_config_failed_body, primaryCode!!),
                        isError = true,
                        trigger = Trigger.ERROR,
                        status = NotificationReportStatus.ERROR,
                    )
                } else {
                    val failed = result.taskResults
                        .filterNot { it.success }
                        .map { runMeta?.labelFor(it) ?: it.taskName }
                    Outcome(
                        title = uiTextOf(R.string.notification_event_run_partial),
                        body = uiTextOf(
                            R.string.notification_event_run_partial_body,
                            result.taskResults.size - failed.size,
                            result.taskResults.size,
                            failed.joinToString(renderText(uiTextOf(R.string.common_list_separator))),
                        ),
                        isError = true,
                        trigger = Trigger.ERROR,
                        status = NotificationReportStatus.PARTIAL,
                    )
                }
            }
            is ExecutionResult.Failed -> Outcome(
                title = uiTextOf(R.string.notification_event_run_failed),
                body = result.reason,
                isError = true,
                trigger = Trigger.ERROR,
                status = NotificationReportStatus.ERROR,
            )
            is ExecutionResult.Cancelled -> {
                val primaryCode = result.errorCode?.takeIf(String::isNotBlank)
                if (isConfigHardRejectCode(primaryCode)) {
                    Outcome(
                        title = uiTextOf(R.string.notification_event_run_config_failed),
                        body = uiTextOf(R.string.notification_event_run_config_failed_body, primaryCode!!),
                        isError = true,
                        trigger = Trigger.ERROR,
                        status = NotificationReportStatus.ERROR,
                    )
                } else {
                    Outcome(
                        title = uiTextOf(R.string.notification_event_run_failed),
                        body = uiTextOf(R.string.msg_fail_default),
                        isError = true,
                        trigger = Trigger.ERROR,
                        status = NotificationReportStatus.ERROR,
                    )
                }
            }
        }
    }

    private fun collectLogTail(): List<String> {
        val entries = recorder.runLog.value.progress.takeLast(LOG_TAIL_LINES)
        if (entries.isEmpty()) return emptyList()
        val timeFmt = SimpleDateFormat("HH:mm:ss", Locale.US)
        return entries.map { entry ->
            val raw = "[${timeFmt.format(Date(entry.atMillis))}] ${renderText(entry.text)}"
            NotificationTextSanitizer.sanitizeInline(raw, MAX_LOG_LINE_CHARS)
        }
    }

    private enum class Trigger { COMPLETE, ERROR, SERVICE_DIED }
    private data class Outcome(
        val title: UiText, val body: UiText, val isError: Boolean,
        val trigger: Trigger, val status: NotificationReportStatus,
    )
    private companion object {
        const val LOG_TAIL_LINES = 80
        const val MAX_LOG_LINE_CHARS = 220
        const val FALLBACK_FISHING_WINDOW_MS = 60_000L

        private fun isConfigHardRejectCode(code: String?): Boolean {
            val normalized = code?.trim()?.uppercase(Locale.ROOT) ?: return false
            return normalized.startsWith("CONFIG_") ||
                normalized == PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION
        }
    }
}
