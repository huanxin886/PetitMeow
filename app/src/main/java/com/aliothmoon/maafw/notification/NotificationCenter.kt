package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.i18n.uiTextPlural
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.withoutConnectCause
import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.TaskOutcome
import com.aliothmoon.maafw.runner.TaskResult
import java.text.SimpleDateFormat
import java.time.Instant
import java.time.ZoneId
import java.util.Date
import java.util.Locale

/** 单轮运行在启动时刻冻结的通知元信息（项目/配置名、开跑时间、人类可读任务名映射）。 */
data class RunNotificationMeta(
    val executionId: String,
    val startedAtMs: Long,
    val profileName: String? = null,
    val plannedTaskCount: Int = 0,
    val taskLabels: Map<String, String> = emptyMap(),
    val taskInstanceLabels: Map<String, String> = emptyMap(),
) {
    fun labelFor(task: TaskResult): String {
        val byInstance = task.taskInstanceId.takeIf(String::isNotBlank)?.let { taskInstanceLabels[it] }
        if (!byInstance.isNullOrBlank()) return byInstance
        return taskLabels[task.taskName]?.takeIf(String::isNotBlank) ?: task.taskName
    }
}

/**
 * 「什么时候该发什么通知」的唯一落点：系统通知与外部推送在这里汇合
 *
 * 两条投递面各管各的开关——系统通知看 `AppSettings.eventNotificationLevel`，
 * 外部推送看 [NotificationSettings] 的独立触发开关。合并成一处是为了让「一轮结束
 * 到底算什么结局」只判一次，两边的标题不会各说各的。
 */
class NotificationCenter(
    private val eventNotifier: RunEventNotifier,
    private val external: ExternalNotificationService,
    private val settings: NotificationSettingsManager,
    private val recorder: RunLogRecorder,
    /** [UiText] → 成品文本；推送发出去的是字符串，资源 id 到不了对面 */
    private val renderText: (UiText) -> String,
    private val servicePort: PrivilegedServicePort,
    /** 可选钓鱼小结提供器（单测默认返回 null；DI 注入只读消费 FishingStatsBus 快照） */
    private val fishingSummaryProvider: (runStartMs: Long, runEndMs: Long) -> NotificationReport.FishingSummary? = { _, _ -> null },
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {

    /** 在运行启动前（`NotificationHook.engage`）原子冻结本轮通知与附图许可（Astra 05-05）。 */
    suspend fun createRunPermit(runId: String, startedAtMs: Long = clock()): NotificationRunPermit {
        val current = settings.current()
        return external.buildRunPermit(runId = runId, settings = current, startedAtMs = startedAtMs)
    }

    /** 抓图前的 `start ∩ current` 复核（Astra 05-05）：有许可走交集，无许可回落现查。 */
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

    /**
     * 整轮收尾时判一次结局
     *
     * 一轮**只播报一条**：内部通知共用同一个 notify id，两条会互相顶掉；外部推送发两条则是纯吵。
     * 四个外部推送触发开关（全部完成 / 出错 / 后台服务中断 / 手动停止）严格各自独立生效，互不串扰。
     *
     * [stoppedAtLimit]：到达运行时长上限停下的也落在 Cancelled，只发系统通知不外推，保持既有行为。
     */
    suspend fun onRunFinished(
        reason: RunEndReason,
        stoppedAtLimit: Boolean = false,
        /** 收尾早段截下的结束画面，只随「全部完成」那条外推 */
        screenshot: NotificationImage? = null,
        /** Astra 05-05 启动时刻冻结的原子许可；纯单测直接调用时可为 null */
        permit: NotificationRunPermit? = null,
        /** 本轮运行元信息；纯单测直接调用时可为 null */
        runMeta: RunNotificationMeta? = null,
    ) {
        val result = (reason as? RunEndReason.Ran)?.result ?: return
        val nowMs = clock()

        if (result is ExecutionResult.Cancelled) {
            if (stoppedAtLimit) {
                eventNotifier.notifyRunFinished(
                    renderText(uiTextOf(R.string.notification_event_run_time_limit)),
                    renderText(uiTextOf(R.string.notification_event_run_time_limit_body)),
                    isError = false,
                )
                return
            }
            val current = settings.current()
            if (!current.sendOnManualStop.toPrefBoolean()) return
            val report = buildRunReport(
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
            )
            external.sendReport(report = report, image = null, permit = permit)
            return
        }

        val outcome = describe(result, runMeta)
        val title = renderText(outcome.title)
        val body = renderText(outcome.body)
        eventNotifier.notifyRunFinished(title, body, outcome.isError)

        val current = settings.current()
        // Keep triggers strictly independent: never merge SERVICE_DIED into ERROR or OR ERROR with COMPLETE.
        val wanted = when (outcome.trigger) {
            Trigger.COMPLETE -> current.sendOnComplete.toPrefBoolean(default = true)
            Trigger.SERVICE_DIED -> current.sendOnServiceDied.toPrefBoolean()
            Trigger.ERROR -> current.sendOnError.toPrefBoolean(default = true)
        }
        if (!wanted) return

        val report = buildRunReport(
            status = outcome.status,
            title = title,
            summary = body,
            taskResults = result.taskResults,
            current = current,
            runMeta = runMeta,
            nowMs = nowMs,
        )
        val effectiveShot = screenshot.takeIf {
            outcome.trigger == Trigger.COMPLETE && (permit == null || permit.canAttachScreenshot(current))
        }
        external.sendReport(report = report, image = effectiveShot, permit = permit)
    }

    /**
     * 长挂机期间周期进度汇报（由 `NotificationHook` 定时触发）。
     *
     * 按 `progressNotifyIntervalMinutes` 节流并实时重检 `progressNotifyEnabled`：
     * 运行期间若用户关闭总开关或撤回所有渠道，立即静默跳过；进度推送不附带 80 行全量日志与截图。
     *
     * @return 本次实际发送时间戳（用于调用方刷新节流基准），未发送返回 `null`。
     */
    suspend fun onProgressTick(
        permit: NotificationRunPermit,
        runMeta: RunNotificationMeta,
        activeExecution: ActiveExecution? = null,
        lastSentAtMs: Long = 0L,
    ): Long? {
        val current = settings.current()
        if (!current.progressNotifyEnabled.toPrefBoolean()) return null
        val nowMs = clock()
        val intervalMs = ProgressNotifyInterval.parse(current.progressNotifyIntervalMinutes) * 60_000L
        if (lastSentAtMs > 0L && (nowMs - lastSentAtMs) < intervalMs) return null
        if (permit.intersectRecipients(current).isEmpty()) return null

        val completedTasks = activeExecution?.taskResults.orEmpty()
        val total = maxOf(activeExecution?.totalTaskCount ?: 0, runMeta.plannedTaskCount, completedTasks.size)
        val succeeded = completedTasks.count { it.success }
        val failed = completedTasks.count { !it.success && it.outcome != TaskOutcome.CANCELLED }
        val currentTask = activeExecution?.currentTaskLabel
        val elapsedSecs = ((nowMs - runMeta.startedAtMs) / 1000L).coerceAtLeast(0L)
        val labels = ReportLabels.resolve(renderText)
        val durationText = NotificationReport.formatDuration(elapsedSecs, labels)

        val includeFishing = current.includeFishingSummary.toPrefBoolean(default = true)
        val fishingSummary = if (includeFishing) {
            runCatching { fishingSummaryProvider(runMeta.startedAtMs, nowMs) }.getOrNull()
        } else {
            null
        }
        val missingFishingHint = if (includeFishing && fishingSummary == null) {
            renderText(uiTextOf(R.string.notification_report_progress_no_fishing_stats))
        } else {
            null
        }

        val summary = if (!currentTask.isNullOrBlank()) {
            renderText(
                uiTextOf(
                    R.string.notification_report_progress_summary_with_task,
                    durationText,
                    succeeded,
                    total,
                    currentTask,
                ),
            )
        } else {
            renderText(
                uiTextOf(
                    R.string.notification_report_progress_summary,
                    durationText,
                    succeeded,
                    total,
                ),
            )
        }

        val report = NotificationReport(
            status = NotificationReportStatus.PROGRESS,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = renderText(uiTextOf(R.string.notification_report_progress_title)),
            summary = summary,
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.PROGRESS, renderText),
            profileName = runMeta.profileName,
            timing = buildTiming(runMeta.startedAtMs, nowMs),
            tasks = if (total > 0 || !currentTask.isNullOrBlank()) {
                NotificationReport.TaskSummary(
                    total = total,
                    succeeded = succeeded,
                    failed = failed,
                    items = completedTasks.map { toTaskItem(it, runMeta) },
                    currentTaskName = currentTask,
                )
            } else {
                null
            },
            fishingSummary = fishingSummary,
            alertDetail = missingFishingHint,
            logTail = emptyList(),
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
        )
        external.sendReport(report = report, image = null, permit = permit)
        return nowMs
    }

    /** 构造带本地化标签的测试通知报告，供「发送测试通知」直观预览各渠道原生排版。 */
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
        )
    }

    /** 开了附图、开了完成推送、且有能发图的渠道才截：截图是一次跨进程编码，用不上就别做 */
    suspend fun wantsCompletionScreenshot(): Boolean {
        val current = settings.current()
        return current.attachScreenshot.toPrefBoolean() &&
            current.sendOnComplete.toPrefBoolean(default = true) &&
            external.hasImageChannel()
    }

    /**
     * 有启用的定时而 Shizuku 没在跑：到点必定跑不起来，提前说
     *
     * 只发系统通知不外推：这是让人去手机上点一下的事，推到别处也没法处理。
     * 不设超时，Shizuku 回来时由 `ShizukuDownMonitor` 撤
     */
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

    /** 运行中要用户留意、但不中止整轮的事（目标应用退出 / 离屏）；只发系统通知，跑完的结局另有一条 */
    fun onRunAlert(message: UiText) {
        eventNotifier.notifyRunAlert(renderText(uiTextOf(R.string.notification_run_alert_title)), renderText(message))
    }

    /** 多条规则合成一条；名字之间的分隔符跟着语言走 */
    suspend fun onSchedulesNotStarted(strategyNames: List<String>, reason: UiText, notice: ScheduleNotice) =
        onScheduleNotStarted(
            strategyNames.joinToString(renderText(uiTextOf(R.string.common_list_separator))),
            reason,
            notice,
        )

    /**
     * 定时没跑起来：失败外推（跟「出错」开关），跳过只发系统通知
     *
     * 独占一格通知 id：不被下一轮的结局顶掉，凌晨失败到早上还在。连接失败拼的英文短原因只进触发日志
     */
    suspend fun onScheduleNotStarted(strategyName: String, reason: UiText, notice: ScheduleNotice) {
        val skipped = notice == ScheduleNotice.SKIPPED
        val title = renderText(
            uiTextOf(if (skipped) R.string.notification_schedule_skipped else R.string.notification_schedule_failed),
        )
        val text = renderText(uiTextOf(R.string.notification_schedule_detail, strategyName, reason.withoutConnectCause()))
        val backendDown = notice == ScheduleNotice.BACKEND_DOWN
        // 同一件事报两条只是吵：这一条说清了是哪条规则、为什么，提前提醒那条撤掉
        if (backendDown) eventNotifier.cancelShizukuDown()
        eventNotifier.notifyScheduleNotStarted(title, text, isError = !skipped, offerShizuku = backendDown)
        if (skipped) return
        val current = settings.current()
        if (!current.sendOnError.toPrefBoolean(default = true)) return

        val nowMs = clock()
        val report = NotificationReport(
            status = NotificationReportStatus.SCHEDULE_FAILED,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = title,
            summary = text,
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.SCHEDULE_FAILED, renderText),
            profileName = strategyName.takeIf(String::isNotBlank),
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = ReportLabels.resolve(renderText),
        )
        external.sendReport(report = report, image = null, permit = null)
    }

    private fun buildRunReport(
        status: NotificationReportStatus,
        title: String,
        summary: String,
        taskResults: List<TaskResult>,
        current: NotificationSettings,
        runMeta: RunNotificationMeta?,
        nowMs: Long,
    ): NotificationReport {
        val labels = ReportLabels.resolve(renderText)
        val timing = runMeta?.let { buildTiming(it.startedAtMs, nowMs) }
        val taskSummary = if (taskResults.isNotEmpty()) {
            val succeeded = taskResults.count { it.success }
            val cancelled = taskResults.count { it.outcome == TaskOutcome.CANCELLED }
            val failed = taskResults.size - succeeded - cancelled
            NotificationReport.TaskSummary(
                total = maxOf(taskResults.size, runMeta?.plannedTaskCount ?: 0),
                succeeded = succeeded,
                failed = failed.coerceAtLeast(0),
                cancelled = cancelled,
                items = taskResults.map { toTaskItem(it, runMeta) },
            )
        } else {
            null
        }
        val fishingSummary = if (current.includeFishingSummary.toPrefBoolean(default = true)) {
            val startMs = runMeta?.startedAtMs ?: (nowMs - FALLBACK_FISHING_WINDOW_MS)
            runCatching { fishingSummaryProvider(startMs, nowMs) }.getOrNull()
        } else {
            null
        }
        val logs = if (current.includeLogDetails.toPrefBoolean()) collectLogTail() else emptyList()
        return NotificationReport(
            status = status,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = title,
            summary = summary,
            statusLabel = ReportLabels.statusLabel(status, renderText),
            profileName = runMeta?.profileName,
            timing = timing,
            tasks = taskSummary,
            fishingSummary = fishingSummary,
            logTail = logs,
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
        )
    }

    private fun buildTiming(startedAtMs: Long, endedAtMs: Long): NotificationReport.Timing {
        val safeEnd = maxOf(endedAtMs, startedAtMs)
        val startDate = Instant.ofEpochMilli(startedAtMs).atZone(zoneId).toLocalDate()
        val endDate = Instant.ofEpochMilli(safeEnd).atZone(zoneId).toLocalDate()
        return NotificationReport.Timing(
            startedAtMs = startedAtMs,
            endedAtMs = safeEnd,
            durationSecs = ((safeEnd - startedAtMs) / 1000L).coerceAtLeast(0L),
            crossesCalendarDay = startDate != endDate,
        )
    }

    private fun toTaskItem(task: TaskResult, runMeta: RunNotificationMeta?): NotificationReport.TaskItem {
        val label = runMeta?.labelFor(task) ?: task.taskName
        val detail = task.message?.takeIf(String::isNotBlank) ?: task.errorCode?.takeIf { !task.success }
        return NotificationReport.TaskItem(
            name = NotificationTextSanitizer.sanitizeInline(label, 80),
            success = task.success,
            detail = detail?.let { NotificationTextSanitizer.sanitizeInline(it, 120) },
        )
    }

    /**
     * 特权进程死掉这一档单独判，不与普通失败混在一起
     *
     * `MaaFrameworkRunnerPort` 自己就在监听 `Died` 并中止本轮，所以这里不必再挂一个观察者——
     * 那样同一件事会报两遍（一条「服务中断」、一条「执行失败」）。收尾这一刻现查连接态即可：
     * 死了才走这一档，中途又连回来的按普通失败报，反正失败原因本身也会说清是谁退了
     */
    private fun describe(result: ExecutionResult, runMeta: RunNotificationMeta?): Outcome {
        if (result is ExecutionResult.Failed &&
            servicePort.serviceState.value == PrivilegedServiceState.Died
        ) {
            return Outcome(
                title = uiTextOf(R.string.notification_event_service_died),
                body = uiTextOf(R.string.notification_event_service_died_body),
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

            is ExecutionResult.Failed -> Outcome(
                title = uiTextOf(R.string.notification_event_run_failed),
                body = result.reason,
                isError = true,
                trigger = Trigger.ERROR,
                status = NotificationReportStatus.ERROR,
            )

            // 调用方已经挡掉，这里只为让 when 穷尽
            is ExecutionResult.Cancelled -> error("cancelled runs are not reported")
        }
    }

    /**
     * 取内存里的进度日志尾部（脱敏清洗后进结构化报告，由各渠道格式化器按预算先裁旧行再包标签）。
     *
     * 取 [RunLogRecorder] 的内存快照而不是会话文件：收尾这一刻文件还没冲完，
     * 读它会缺最后几行；只取进度档，避开成串的原始 `Node.*` 回调噪声。
     */
    private fun collectLogTail(): List<String> {
        val entries = recorder.runLog.value.progress.takeLast(LOG_TAIL_LINES)
        if (entries.isEmpty()) return emptyList()
        val timeFmt = SimpleDateFormat("HH:mm:ss", Locale.US)
        return entries.map { entry ->
            val raw = "[${timeFmt.format(Date(entry.atMillis))}] ${renderText(entry.text)}"
            NotificationTextSanitizer.sanitizeInline(raw, MAX_LOG_LINE_CHARS)
        }
    }

    /** 命中哪个开关；与 [Outcome.isError] 分开，后者只管配色 */
    private enum class Trigger { COMPLETE, ERROR, SERVICE_DIED }

    private data class Outcome(
        val title: UiText,
        val body: UiText,
        val isError: Boolean,
        val trigger: Trigger,
        val status: NotificationReportStatus,
    )

    private companion object {
        /** 内存里最多留 500 条，整份塞进推送会被多数渠道截断甚至拒收 */
        const val LOG_TAIL_LINES = 80
        const val MAX_LOG_LINE_CHARS = 220
        const val FALLBACK_FISHING_WINDOW_MS = 60_000L
    }
}
