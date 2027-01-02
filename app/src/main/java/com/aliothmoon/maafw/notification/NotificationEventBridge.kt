package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ORDER
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.notification.DomainSection
import io.github.huanxin886.petitmeow.core.notification.EventQueueSummary
import io.github.huanxin886.petitmeow.core.notification.EventTaskItem
import io.github.huanxin886.petitmeow.core.notification.EventTiming
import io.github.huanxin886.petitmeow.core.notification.NotificationEventType
import io.github.huanxin886.petitmeow.core.notification.NotificationSeverity
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplateConfig
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import io.github.huanxin886.petitmeow.core.notification.RenderedNotificationDoc
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import io.github.huanxin886.petitmeow.core.notification.TaskDomains
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationEvent
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import io.github.huanxin886.petitmeow.core.notification.TaskRef
import io.github.huanxin886.petitmeow.core.notification.TimingBottleneckItem
import io.github.huanxin886.petitmeow.core.notification.UnifiedNotificationPolicyConfig
import java.time.ZoneId

/**
 * `app/` [NotificationReport] 与 `core/` 统一通知内核之间的桥接适配器：
 * - 将 Phase U2 `LiveRunMetricsSnapshot` 采集的操作耗时提炼为 Top-2 瓶颈摘要；
 * - 将 [NotificationReport] 投影为纯 Kotlin [TaskNotificationEvent] 供限流/过滤/模板引擎处理；
 * - 将 [UnifiedNotificationPolicyConfig.template] 渲染结果回填到 [NotificationReport]，
 *   同时为设置页提供实时模板预览。
 */
object NotificationEventBridge {

    fun toEventType(status: NotificationReportStatus): NotificationEventType = when (status) {
        NotificationReportStatus.RUN_STARTED -> NotificationEventType.RUN_STARTED
        NotificationReportStatus.SUCCESS -> NotificationEventType.RUN_COMPLETED
        NotificationReportStatus.PARTIAL -> NotificationEventType.RUN_PARTIAL
        NotificationReportStatus.ERROR -> NotificationEventType.RUN_FAILED
        NotificationReportStatus.SERVICE_DIED -> NotificationEventType.SERVICE_DIED
        NotificationReportStatus.MANUAL_STOP -> NotificationEventType.MANUAL_STOP
        NotificationReportStatus.TIME_LIMIT -> NotificationEventType.TIME_LIMIT
        NotificationReportStatus.PROGRESS -> NotificationEventType.PROGRESS_TICK
        NotificationReportStatus.RADIANT_CATCH -> NotificationEventType.RARE_EVENT
        NotificationReportStatus.NO_CATCH_ALERT -> NotificationEventType.TASK_ALERT
        NotificationReportStatus.RUN_ALERT -> NotificationEventType.RUNTIME_ANOMALY
        NotificationReportStatus.STAR_ORDER -> NotificationEventType.SCHEDULE_EVENT
        NotificationReportStatus.SCHEDULE_FAILED -> NotificationEventType.SCHEDULE_EVENT
        NotificationReportStatus.TEST -> NotificationEventType.TEST
    }

    fun toCoreSeverity(severity: NotificationReportSeverity): NotificationSeverity = when (severity) {
        NotificationReportSeverity.SUCCESS -> NotificationSeverity.SUCCESS
        NotificationReportSeverity.INFO -> NotificationSeverity.INFO
        NotificationReportSeverity.WARNING -> NotificationSeverity.WARNING
        NotificationReportSeverity.ERROR -> NotificationSeverity.ERROR
    }

    fun fromCoreSeverity(severity: NotificationSeverity): NotificationReportSeverity = when (severity) {
        NotificationSeverity.SUCCESS -> NotificationReportSeverity.SUCCESS
        NotificationSeverity.INFO -> NotificationReportSeverity.INFO
        NotificationSeverity.WARNING -> NotificationReportSeverity.WARNING
        NotificationSeverity.ERROR -> NotificationReportSeverity.ERROR
    }

    /** 从 Phase U2 实时运行指标快照中提取按 `excl_ms` 降序排列的 Top-N 耗时瓶颈（默认 Top-2）。 */
    fun extractTopBottlenecks(
        snapshot: LiveRunMetricsSnapshot,
        limit: Int = 2,
    ): List<TimingBottleneckItem> {
        val source: List<OpTimingEntry> = when {
            snapshot.taskOpTimings.isNotEmpty() -> snapshot.taskOpTimings.sortedWith(OP_TIMING_ORDER)
            snapshot.lastRoundTiming?.ops?.isNotEmpty() == true ->
                snapshot.lastRoundTiming.ops.sortedWith(OP_TIMING_ORDER)
            else -> emptyList()
        }
        return source
            .asSequence()
            .filter { it.count > 0L || it.exclMs > 0.0 || it.totalMs > 0.0 }
            .take(limit.coerceAtLeast(0))
            .map { entry ->
                TimingBottleneckItem(
                    category = entry.cat,
                    tag = entry.tag,
                    count = entry.count,
                    exclMs = entry.exclMs,
                    avgMs = entry.avgMs,
                    p95Ms = entry.p95Ms,
                )
            }
            .toList()
    }

    /** 将结构化 [NotificationReport] 转换为纯 Kotlin [TaskNotificationEvent]。 */
    fun toTaskNotificationEvent(
        report: NotificationReport,
        eventId: String = "${report.status.name.lowercase()}_${report.timestampMs}",
        dedupKey: String? = null,
        coalesceGroupKey: String? = null,
        bypassQuietHours: Boolean = false,
        timingBottlenecks: List<TimingBottleneckItem> = emptyList(),
    ): TaskNotificationEvent {
        val sections = buildList {
            addAll(report.domainSections)
            report.fishingSummary?.let { fish ->
                val entries = NotificationReport.formatFishingLines(fish, report.labels, report.compact)
                    .map { line ->
                        val sep = report.labels.colonSeparator
                        val idx = line.indexOf(sep)
                        if (idx > 0) {
                            DomainSection.KeyValues.Entry(
                                key = line.substring(0, idx),
                                value = line.substring(idx + sep.length),
                            )
                        } else {
                            DomainSection.KeyValues.Entry(key = report.labels.sectionFishing, value = line)
                        }
                    }
                if (entries.isNotEmpty()) {
                    add(
                        DomainSection.KeyValues(
                            id = "fishing_summary",
                            title = report.labels.sectionFishing,
                            entries = entries,
                            icon = "\uD83C\uDFA3",
                        ),
                    )
                }
            }
            report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
                add(
                    DomainSection.Notice(
                        id = "alert_detail",
                        title = report.labels.sectionNotice,
                        text = detail,
                        severity = toCoreSeverity(report.severity),
                    ),
                )
            }
        }
        return TaskNotificationEvent(
            eventId = eventId,
            executionId = report.executionId,
            type = report.eventType ?: toEventType(report.status),
            severity = toCoreSeverity(report.severity),
            taskRef = report.taskRef,
            involvedTasks = report.involvedTasks,
            profileName = report.profileName,
            title = report.title,
            summary = report.summary,
            statusLabel = report.statusLabel,
            timing = report.timing?.let {
                EventTiming(
                    startedAtMs = it.startedAtMs,
                    endedAtMs = it.endedAtMs,
                    durationSecs = it.durationSecs,
                    crossesCalendarDay = it.crossesCalendarDay,
                )
            },
            queue = report.tasks?.let { ts ->
                EventQueueSummary(
                    total = ts.total,
                    succeeded = ts.succeeded,
                    failed = ts.failed,
                    cancelled = ts.cancelled,
                    currentTaskName = ts.currentTaskName,
                    items = ts.items.map {
                        EventTaskItem(
                            name = it.name,
                            success = it.success,
                            detail = it.detail,
                        )
                    },
                )
            },
            errorCode = report.errorCode,
            stopReason = report.stopReason ?: report.fishingSummary?.stopOrInterruptReason,
            timingBottlenecks = timingBottlenecks.ifEmpty { report.timingBottlenecks },
            timingSummaryOverride = report.timingSummary,
            batterySummary = report.deviceBattery?.let { NotificationReport.formatBattery(it, report.labels) },
            sections = sections,
            logTail = report.logTail,
            timestampMs = report.timestampMs,
            dedupKey = dedupKey,
            coalesceGroupKey = coalesceGroupKey,
            bypassQuietHours = bypassQuietHours,
            compact = report.compact,
        )
    }

    /** 将策略中的品牌、预设或自定义模板应用到 [NotificationReport]（支持单渠道双向覆写）。 */
    fun applyTemplate(
        report: NotificationReport,
        policy: UnifiedNotificationPolicyConfig,
        templateOverridePreset: NotificationTemplatePreset? = null,
        timingBottlenecks: List<TimingBottleneckItem> = emptyList(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): NotificationReport {
        val baseTpl = policy.template
        val effectivePreset = templateOverridePreset ?: baseTpl.preset
        val effectiveTpl = baseTpl.copy(preset = effectivePreset)
        val brand = effectiveTpl.effectiveBrand()
        val effectiveBottlenecks = timingBottlenecks.ifEmpty { report.timingBottlenecks }
        val effectiveTimingSummary = report.timingSummary
            ?: TimingBottleneckItem.formatSummary(effectiveBottlenecks, limit = 2).takeIf(String::isNotBlank)
        val effectiveCompact = when (effectivePreset) {
            NotificationTemplatePreset.COMPACT -> true
            NotificationTemplatePreset.DETAILED -> false
            else -> report.compact
        }
        val baseUpdated = report.copy(
            brand = brand,
            compact = effectiveCompact,
            timingSummary = effectiveTimingSummary,
            timingBottlenecks = effectiveBottlenecks,
            labels = report.labels.copy(footerBrand = brand),
            // 非 CUSTOM 预设时显式清除可能由全局 CUSTOM 预填的覆写字段，确保单渠道降级回默认/精简/详细生效
            customRenderedTitle = null,
            customRenderedPlainBody = null,
            customRenderedMarkdownBody = null,
        )
        if (effectivePreset != NotificationTemplatePreset.CUSTOM) {
            return baseUpdated
        }
        val event = toTaskNotificationEvent(
            report = baseUpdated,
            timingBottlenecks = effectiveBottlenecks,
        )
        val doc = TaskNotificationTemplateEngine.render(
            event = event,
            config = effectiveTpl,
            zoneId = zoneId,
            unitHour = baseUpdated.labels.unitHour,
            unitMinute = baseUpdated.labels.unitMinute,
            unitSecond = baseUpdated.labels.unitSecond,
        )
        return baseUpdated.copy(
            customRenderedTitle = doc.title,
            customRenderedPlainBody = doc.plainBody,
            customRenderedMarkdownBody = doc.markdownBody,
        )
    }

    /** 合并批次出桶派发前复核当前策略、全局免打扰与事件专属总开关，防止窗口内关停仍漏发。 */
    fun shouldDispatchCoalesced(
        event: TaskNotificationEvent,
        settings: NotificationSettings,
        policy: UnifiedNotificationPolicyConfig,
        nowMs: Long,
        zoneId: ZoneId,
    ): Boolean {
        if (event.type == NotificationEventType.RARE_EVENT &&
            !settings.radiantCatchNotifyEnabled.toPrefBoolean(default = true)
        ) {
            return false
        }
        if (!policy.taskFilter.matchesEvent(event)) return false
        if (policy.quietHours.shouldSuppress(event.severity, nowMs, zoneId, event.bypassQuietHours)) {
            return false
        }
        return true
    }

    /** 为通知设置页「通用模板配置区」生成实时预览文档。 */
    fun renderLivePreview(
        templateConfig: NotificationTemplateConfig,
        sampleTitle: String,
        sampleSummary: String,
        sampleProfile: String,
        sampleTaskName: String,
        sampleStatusLabel: String,
        zoneId: ZoneId = ZoneId.systemDefault(),
        nowMs: Long = System.currentTimeMillis(),
    ): RenderedNotificationDoc {
        val sampleEvent = TaskNotificationEvent(
            eventId = "preview",
            executionId = "preview-run",
            type = NotificationEventType.RUN_COMPLETED,
            severity = NotificationSeverity.SUCCESS,
            taskRef = TaskDomainResolver.taskRefOf("PetitCoastalFishing", displayName = sampleTaskName),
            profileName = sampleProfile,
            title = sampleTitle,
            summary = sampleSummary,
            statusLabel = sampleStatusLabel,
            timing = EventTiming(startedAtMs = nowMs - 2_700_000L, endedAtMs = nowMs, durationSecs = 2_700L),
            queue = EventQueueSummary(total = 3, succeeded = 3, failed = 0, currentTaskName = sampleTaskName),
            timingBottlenecks = listOf(
                TimingBottleneckItem("capture", "frame_grab", count = 120, exclMs = 240.0, avgMs = 2.0, p95Ms = 4.5),
                TimingBottleneckItem("inference", "fish_det", count = 80, exclMs = 180.0, avgMs = 2.2, p95Ms = 6.1),
            ),
            sections = listOf(
                DomainSection.KeyValues(
                    id = "preview_domain",
                    title = TaskDomains.FISHING,
                    entries = listOf(
                        DomainSection.KeyValues.Entry("Catches", "42"),
                        DomainSection.KeyValues.Entry("Rate", "56.0/h"),
                    ),
                ),
            ),
            timestampMs = nowMs,
        )
        return TaskNotificationTemplateEngine.render(
            event = sampleEvent,
            config = templateConfig,
            zoneId = zoneId,
        )
    }
}
