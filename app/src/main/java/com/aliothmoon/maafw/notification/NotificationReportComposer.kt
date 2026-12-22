package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.TaskOutcome
import com.aliothmoon.maafw.runner.TaskResult
import io.github.huanxin886.petitmeow.core.notification.DomainSection
import io.github.huanxin886.petitmeow.core.notification.NotificationEventType
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import io.github.huanxin886.petitmeow.core.notification.TaskDomains
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationEvent
import io.github.huanxin886.petitmeow.core.notification.TaskRef
import io.github.huanxin886.petitmeow.core.notification.TimingBottleneckItem
import java.time.Instant
import java.time.ZoneId

/** 单轮运行在启动时刻冻结的通知元信息（项目/配置名、开跑时间、人类可读任务名与任务域映射）。 */
data class RunNotificationMeta(
    val executionId: String,
    val startedAtMs: Long,
    val profileName: String? = null,
    val plannedTaskCount: Int = 0,
    val taskLabels: Map<String, String> = emptyMap(),
    val taskInstanceLabels: Map<String, String> = emptyMap(),
    val plannedTasks: List<TaskRef> = emptyList(),
) {
    fun labelFor(task: TaskResult): String {
        val byInstance = task.taskInstanceId.takeIf(String::isNotBlank)?.let { taskInstanceLabels[it] }
        if (!byInstance.isNullOrBlank()) return byInstance
        return taskLabels[task.taskName]?.takeIf(String::isNotBlank) ?: task.taskName
    }

    fun taskRefFor(taskName: String?, taskInstanceId: String = ""): TaskRef? {
        val id = taskName?.trim()?.takeIf(String::isNotEmpty) ?: return null
        val display = taskInstanceId.takeIf(String::isNotBlank)?.let { taskInstanceLabels[it] }
            ?: taskLabels[id]?.takeIf(String::isNotBlank)
            ?: id
        return TaskDomainResolver.taskRefOf(
            taskId = id,
            taskInstanceId = taskInstanceId,
            displayName = display,
        )
    }

    fun taskRefsFromResults(results: List<TaskResult>): List<TaskRef> {
        if (results.isEmpty()) return plannedTasks
        return results.map { res ->
            TaskDomainResolver.taskRefOf(
                taskId = res.taskName,
                taskInstanceId = res.taskInstanceId,
                displayName = labelFor(res),
            )
        }
    }
}

/**
 * 结构化通知报告组装器：从 [NotificationCenter] 拆出纯数据构造逻辑，
 * 保持单文件职责清晰且严守 `<=800` 行纪律。
 */
internal object NotificationReportComposer {

    fun buildTiming(
        startedAtMs: Long,
        endedAtMs: Long,
        zoneId: ZoneId,
    ): NotificationReport.Timing {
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

    fun toTaskItem(task: TaskResult, runMeta: RunNotificationMeta?): NotificationReport.TaskItem {
        val label = runMeta?.labelFor(task) ?: task.taskName
        val detail = task.message?.takeIf(String::isNotBlank) ?: task.errorCode?.takeIf { !task.success }
        return NotificationReport.TaskItem(
            name = NotificationTextSanitizer.sanitizeInline(label, 80),
            success = task.success,
            detail = detail?.let { NotificationTextSanitizer.sanitizeInline(it, 120) },
        )
    }

    fun buildRunReport(
        status: NotificationReportStatus,
        title: String,
        summary: String,
        taskResults: List<TaskResult>,
        current: NotificationSettings,
        runMeta: RunNotificationMeta?,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
        fishingSummary: NotificationReport.FishingSummary?,
        logTail: List<String>,
        bottlenecks: List<TimingBottleneckItem>,
    ): NotificationReport {
        val labels = ReportLabels.resolve(renderText)
        val timing = runMeta?.let { buildTiming(it.startedAtMs, nowMs, zoneId) }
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
        val involved = runMeta?.taskRefsFromResults(taskResults).orEmpty().ifEmpty {
            taskResults.map { res ->
                TaskDomainResolver.taskRefOf(taskId = res.taskName, taskInstanceId = res.taskInstanceId)
            }
        }
        val firstError = taskResults.firstOrNull { !it.success }?.errorCode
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
            logTail = logTail,
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            timingSummary = TimingBottleneckItem.formatSummary(bottlenecks, limit = 2).takeIf(String::isNotBlank),
            timingBottlenecks = bottlenecks,
            taskRef = involved.lastOrNull(),
            involvedTasks = involved,
            eventType = NotificationEventBridge.toEventType(status),
            errorCode = firstError,
            stopReason = fishingSummary?.stopOrInterruptReason,
            executionId = runMeta?.executionId.orEmpty(),
        )
    }

    fun buildProgressReport(
        runMeta: RunNotificationMeta,
        activeExecution: ActiveExecution?,
        postSettings: NotificationSettings,
        fishingSummary: NotificationReport.FishingSummary?,
        includeFishing: Boolean,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
    ): NotificationReport {
        val completedTasks = activeExecution?.taskResults.orEmpty()
        val total = maxOf(activeExecution?.totalTaskCount ?: 0, runMeta.plannedTaskCount, completedTasks.size)
        val succeeded = completedTasks.count { it.success }
        val failed = completedTasks.count { !it.success && it.outcome != TaskOutcome.CANCELLED }
        val currentTask = activeExecution?.currentTaskLabel
        val elapsedSecs = ((nowMs - runMeta.startedAtMs) / 1000L).coerceAtLeast(0L)
        val labels = ReportLabels.resolve(renderText)
        val durationText = NotificationReport.formatDuration(elapsedSecs, labels)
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
        return NotificationReport(
            status = NotificationReportStatus.PROGRESS,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = renderText(uiTextOf(R.string.notification_report_progress_title)),
            summary = summary,
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.PROGRESS, renderText),
            profileName = runMeta.profileName,
            timing = buildTiming(runMeta.startedAtMs, nowMs, zoneId),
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
            compact = postSettings.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            taskRef = runMeta.taskRefFor(activeExecution?.currentTaskName),
            involvedTasks = runMeta.plannedTasks,
            eventType = NotificationEventType.PROGRESS_TICK,
            executionId = runMeta.executionId,
        )
    }

    fun buildNoCatchReport(
        runMeta: RunNotificationMeta,
        event: NotificationRuntimeEvent.NoCatchAlert,
        current: NotificationSettings,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
    ): NotificationReport {
        val labels = ReportLabels.resolve(renderText)
        val taskLabel = runMeta.taskLabels[event.task]?.takeIf(String::isNotBlank) ?: event.task.ifBlank { event.mode }
        val taskRef = TaskDomainResolver.taskRefOf(
            taskId = event.task.ifBlank { event.mode },
            displayName = taskLabel,
            explicitDomain = TaskDomains.FISHING,
        )
        return NotificationReport(
            status = NotificationReportStatus.NO_CATCH_ALERT,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = renderText(uiTextOf(R.string.notification_event_no_catch_alert_title)),
            summary = renderText(
                uiTextOf(R.string.notification_event_no_catch_alert_body, taskLabel, event.elapsedSeconds),
            ),
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.NO_CATCH_ALERT, renderText),
            profileName = runMeta.profileName,
            timing = buildTiming(runMeta.startedAtMs, nowMs, zoneId),
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            taskRef = taskRef,
            eventType = NotificationEventType.TASK_ALERT,
            executionId = runMeta.executionId,
        )
    }

    fun buildRadiantCatchReport(
        runMeta: RunNotificationMeta,
        event: NotificationRuntimeEvent.RadiantCatch,
        current: NotificationSettings,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
    ): NotificationReport {
        val labels = ReportLabels.resolve(renderText)
        val fishLabel = event.fishName.ifBlank { labels.labelUnknown }
        val modeLabel = event.mode.ifBlank { event.task }
        val taskRef = TaskDomainResolver.taskRefOf(
            taskId = event.task.ifBlank { modeLabel },
            displayName = runMeta.taskLabels[event.task]?.takeIf(String::isNotBlank) ?: modeLabel,
            explicitDomain = TaskDomains.FISHING,
        )
        return NotificationReport(
            status = NotificationReportStatus.RADIANT_CATCH,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = renderText(uiTextOf(R.string.notification_event_radiant_catch_title)),
            summary = renderText(
                uiTextOf(R.string.notification_event_radiant_catch_body, modeLabel, fishLabel, event.castIndex),
            ),
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.RADIANT_CATCH, renderText),
            profileName = runMeta.profileName,
            timing = buildTiming(runMeta.startedAtMs, nowMs, zoneId),
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            taskRef = taskRef,
            eventType = NotificationEventType.RARE_EVENT,
            executionId = runMeta.executionId,
        )
    }

    fun buildWoodcuttingReport(
        runMeta: RunNotificationMeta,
        confirmedCount: Int,
        activeExecution: ActiveExecution?,
        postSettings: NotificationSettings,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
    ): NotificationReport {
        val elapsedSecs = ((nowMs - runMeta.startedAtMs) / 1000L).coerceAtLeast(0L)
        val labels = ReportLabels.resolve(renderText)
        val durationText = NotificationReport.formatDuration(elapsedSecs, labels)
        val safeCount = confirmedCount.coerceAtLeast(0)
        val title = renderText(uiTextOf(R.string.notification_event_woodcutting_progress_title))
        val woodSection = DomainSection.KeyValues(
            id = "woodcutting_progress",
            title = title,
            entries = listOf(
                DomainSection.KeyValues.Entry(labels.fieldDuration, durationText),
                DomainSection.KeyValues.Entry(
                    renderText(uiTextOf(R.string.notification_domain_woodcutting_count_label)),
                    safeCount.toString(),
                ),
            ),
            icon = "\uD83E\uDE93",
        )
        return NotificationReport(
            status = NotificationReportStatus.PROGRESS,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = title,
            summary = renderText(
                uiTextOf(R.string.notification_event_woodcutting_progress_body, durationText, safeCount),
            ),
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.PROGRESS, renderText),
            profileName = runMeta.profileName,
            timing = buildTiming(runMeta.startedAtMs, nowMs, zoneId),
            compact = postSettings.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            domainSections = listOf(woodSection),
            taskRef = runMeta.taskRefFor(activeExecution?.currentTaskName ?: "PetitAutoWoodcutting"),
            eventType = NotificationEventType.PROGRESS_TICK,
            executionId = runMeta.executionId,
        )
    }

    fun buildBazaarFishingReport(
        runMeta: RunNotificationMeta,
        activeExecution: ActiveExecution?,
        fishingSummary: NotificationReport.FishingSummary?,
        postSettings: NotificationSettings,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
    ): NotificationReport {
        val elapsedSecs = ((nowMs - runMeta.startedAtMs) / 1000L).coerceAtLeast(0L)
        val labels = ReportLabels.resolve(renderText)
        val durationText = NotificationReport.formatDuration(elapsedSecs, labels)
        val taskLabel = activeExecution?.currentTaskLabel ?: "PetitBazaarBridgeFishing"
        return NotificationReport(
            status = NotificationReportStatus.PROGRESS,
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = renderText(uiTextOf(R.string.notification_event_bazaar_fishing_progress_title)),
            summary = renderText(
                uiTextOf(R.string.notification_event_bazaar_fishing_progress_body, durationText, taskLabel),
            ),
            statusLabel = ReportLabels.statusLabel(NotificationReportStatus.PROGRESS, renderText),
            profileName = runMeta.profileName,
            timing = buildTiming(runMeta.startedAtMs, nowMs, zoneId),
            fishingSummary = fishingSummary,
            compact = postSettings.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = labels,
            taskRef = runMeta.taskRefFor(activeExecution?.currentTaskName ?: "PetitBazaarBridgeFishing"),
            eventType = NotificationEventType.PROGRESS_TICK,
            executionId = runMeta.executionId,
        )
    }

    fun buildCoalescedReport(
        event: TaskNotificationEvent,
        runMeta: RunNotificationMeta?,
        current: NotificationSettings,
        nowMs: Long,
        zoneId: ZoneId,
        renderText: (UiText) -> String,
    ): NotificationReport {
        val status = when (event.type) {
            NotificationEventType.RARE_EVENT -> NotificationReportStatus.RADIANT_CATCH
            NotificationEventType.TASK_ALERT -> NotificationReportStatus.NO_CATCH_ALERT
            NotificationEventType.RUNTIME_ANOMALY -> NotificationReportStatus.RUN_ALERT
            else -> NotificationReportStatus.PROGRESS
        }
        return NotificationReport(
            status = status,
            severity = NotificationEventBridge.fromCoreSeverity(event.severity),
            datePrefix = NotificationReport.datePrefixOf(nowMs, zoneId),
            title = event.title.ifBlank { renderText(uiTextOf(R.string.notification_event_radiant_catch_title)) },
            summary = event.summary,
            statusLabel = ReportLabels.statusLabel(status, renderText),
            profileName = event.profileName ?: runMeta?.profileName,
            timing = runMeta?.let { buildTiming(it.startedAtMs, nowMs, zoneId) },
            compact = current.compactReport.toPrefBoolean(),
            timestampMs = nowMs,
            labels = ReportLabels.resolve(renderText),
            domainSections = event.sections,
            taskRef = event.taskRef,
            eventType = event.type,
            executionId = event.executionId.ifBlank { runMeta?.executionId.orEmpty() },
        )
    }
}
