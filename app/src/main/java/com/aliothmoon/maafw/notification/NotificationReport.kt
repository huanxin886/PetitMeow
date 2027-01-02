package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import io.github.huanxin886.petitmeow.core.notification.DomainSection
import io.github.huanxin886.petitmeow.core.notification.NotificationEventType
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import io.github.huanxin886.petitmeow.core.notification.TaskRef
import io.github.huanxin886.petitmeow.core.notification.TimingBottleneckItem
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

/** 通知报告业务状态，决定渠道配色、徽标、优先级与默认标题风格。 */
enum class NotificationReportStatus {
    RUN_STARTED,
    SUCCESS,
    PARTIAL,
    ERROR,
    SERVICE_DIED,
    MANUAL_STOP,
    TIME_LIMIT,
    PROGRESS,
    RADIANT_CATCH,
    NO_CATCH_ALERT,
    RUN_ALERT,
    STAR_ORDER,
    SCHEDULE_FAILED,
    TEST,
    ;

    val defaultSeverity: NotificationReportSeverity
        get() = when (this) {
            SUCCESS, RADIANT_CATCH -> NotificationReportSeverity.SUCCESS
            PARTIAL, TIME_LIMIT, NO_CATCH_ALERT, RUN_ALERT -> NotificationReportSeverity.WARNING
            ERROR, SERVICE_DIED, SCHEDULE_FAILED -> NotificationReportSeverity.ERROR
            RUN_STARTED, MANUAL_STOP, PROGRESS, STAR_ORDER, TEST -> NotificationReportSeverity.INFO
        }

    val badgeEmoji: String
        get() = when (this) {
            RUN_STARTED -> "\uD83D\uDE80"
            SUCCESS -> "\u2705"
            PARTIAL -> "\u26A0\uFE0F"
            ERROR, SERVICE_DIED, SCHEDULE_FAILED -> "\u274C"
            MANUAL_STOP -> "\u23F9\uFE0F"
            TIME_LIMIT -> "\u23F0"
            PROGRESS -> "\uD83D\uDCCA"
            RADIANT_CATCH -> "\u2728"
            NO_CATCH_ALERT -> "\u26A0\uFE0F"
            RUN_ALERT -> "\uD83D\uDEA8"
            STAR_ORDER -> "\u2B50"
            TEST -> "\uD83D\uDD14"
        }

    val defaultLabel: String
        get() = when (this) {
            RUN_STARTED -> "Started"
            SUCCESS -> "Completed"
            PARTIAL -> "Partial"
            ERROR -> "Failed"
            SERVICE_DIED -> "Service Stopped"
            MANUAL_STOP -> "Stopped Manually"
            TIME_LIMIT -> "Time Limit"
            PROGRESS -> "In Progress"
            RADIANT_CATCH -> "Radiant Catch"
            NO_CATCH_ALERT -> "No-Catch Alert"
            RUN_ALERT -> "Runtime Alert"
            STAR_ORDER -> "Star Order"
            SCHEDULE_FAILED -> "Schedule Failed"
            TEST -> "Test"
        }
}

/** 渠道语义严重度：驱动 Discord Embed 颜色、KOOK Card theme、Gotify priority、Bark level。 */
enum class NotificationReportSeverity {
    SUCCESS,
    INFO,
    WARNING,
    ERROR,
}

/**
 * 本地化字段文案包：由 [NotificationCenter] 通过字符串资源解析后注入，
 * 让渠道格式化器完全保持纯 Kotlin（无 Context 依赖且不含源码中文字面量）。
 */
data class ReportLabels(
    val sectionOverview: String = "Overview",
    val sectionTasks: String = "Tasks",
    val sectionFishing: String = "Fishing Summary",
    val sectionProfit: String = "Estimated Profit",
    val sectionNotice: String = "Notice",
    val sectionLogs: String = "Recent Logs",
    val fieldStatus: String = "Status",
    val fieldProfile: String = "Profile",
    val fieldTime: String = "Time",
    val fieldDuration: String = "Duration",
    val fieldTasksProgress: String = "Task Result",
    val fieldCurrentTask: String = "Current Task",
    val fieldFishingDuration: String = "Fishing Time",
    val fieldFishingCatches: String = "Catches",
    val fieldFishingEfficiency: String = "Rate",
    val fieldFishingEvents: String = "Events",
    val fieldFishingRarity: String = "Rarity",
    val fieldFishingSpecial: String = "Special",
    val fieldFishingRareList: String = "Rare Catches",
    val fieldFishingLastCatch: String = "Last Catch",
    val fieldFishingReason: String = "Stop Reason",
    val fieldProfitDirect: String = "Direct Sell",
    val fieldProfitSoup: String = "Fish Soup",
    val fieldProfitNote: String = "Profit Note",
    val fieldTimingBottlenecks: String = "Top Bottlenecks",
    val fieldBattery: String = "Battery",
    val labelBatteryCharging: String = "Charging",
    val unitHour: String = "h",
    val unitMinute: String = "m",
    val unitSecond: String = "s",
    val unitSessions: String = "sessions",
    val unitCasts: String = "casts",
    val unitCatches: String = "catches",
    val unitPerHour: String = "/h",
    val unitPots: String = "pots",
    val unitCoins: String = "coins",
    val labelSucceeded: String = "OK",
    val labelFailed: String = "Failed",
    val labelCancelled: String = "Cancelled",
    val labelGold: String = "Gold",
    val labelPurple: String = "Purple",
    val labelNormal: String = "Normal",
    val labelUnknown: String = "Unknown",
    val labelGoldShadow: String = "Gold Shadow",
    val labelRadiant: String = "Radiant",
    val labelNewSpecies: String = "New",
    val labelEscaped: String = "Escaped",
    val labelBiteTimeouts: String = "Bite Timeouts",
    val labelReelTimeouts: String = "Reel Timeouts",
    val labelTimeouts: String = "Timeouts",
    val labelEats: String = "Bait/Food",
    val labelCatchRate: String = "Catch Rate",
    val labelMoreFormat: String = "+%1\$d more",
    val labelUnpricedFormat: String = "Excludes %1\$d unpriced/unidentified",
    val labelRadiantKeptFormat: String = "Kept %1\$d radiant",
    val labelNotRecorded: String = "Not recorded",
    val labelUnidentifiedNoticeFormat: String = "Recorded %1\$d unidentified catches; fish names and rare catch list are incomplete",
    val defaultProfitDisclaimer: String = "Estimate only (weighted by 1/2/3-star rates, not actual in-game payout)",
    val qmsgHeaderFormat: String = "[%1\$s]",
    val listSeparator: String = ", ",
    val colonSeparator: String = ": ",
    val footerBrand: String = TaskNotificationTemplateEngine.DEFAULT_BRAND,
    val attachmentHint: String = "Completion screenshot attached below",
    private val localizedRenderer: ((UiText) -> String)? = null,
) {
    fun formatMore(count: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.notification_report_label_more_fmt, count),
    ) ?: NotificationReport.safeFormatCount(labelMoreFormat, count)

    fun formatUnpriced(count: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.notification_report_label_unpriced_fmt, count),
    ) ?: NotificationReport.safeFormatCount(labelUnpricedFormat, count)

    fun formatRadiantKept(count: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.notification_report_label_radiant_kept_fmt, count),
    ) ?: NotificationReport.safeFormatCount(labelRadiantKeptFormat, count)

    fun formatUnidentifiedNotice(count: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.notification_report_unidentified_notice_fmt, count),
    ) ?: NotificationReport.safeFormatCount(labelUnidentifiedNoticeFormat, count)

    fun formatQmsgHeader(text: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.notification_report_qmsg_header_fmt, text),
    ) ?: NotificationReport.safeFormatString(qmsgHeaderFormat, text)

    companion object {
        fun resolve(renderText: (UiText) -> String): ReportLabels = ReportLabels(
            sectionOverview = renderText(uiTextOf(R.string.notification_report_section_overview)),
            sectionTasks = renderText(uiTextOf(R.string.notification_report_section_tasks)),
            sectionFishing = renderText(uiTextOf(R.string.notification_report_section_fishing)),
            sectionProfit = renderText(uiTextOf(R.string.notification_report_section_profit)),
            sectionNotice = renderText(uiTextOf(R.string.notification_report_section_notice)),
            sectionLogs = renderText(uiTextOf(R.string.notification_report_section_logs)),
            fieldStatus = renderText(uiTextOf(R.string.notification_report_field_status)),
            fieldProfile = renderText(uiTextOf(R.string.notification_report_field_profile)),
            fieldTime = renderText(uiTextOf(R.string.notification_report_field_time)),
            fieldDuration = renderText(uiTextOf(R.string.notification_report_field_duration)),
            fieldTasksProgress = renderText(uiTextOf(R.string.notification_report_field_tasks_progress)),
            fieldCurrentTask = renderText(uiTextOf(R.string.notification_report_field_current_task)),
            fieldFishingDuration = renderText(uiTextOf(R.string.notification_report_field_fishing_duration)),
            fieldFishingCatches = renderText(uiTextOf(R.string.notification_report_field_fishing_catches)),
            fieldFishingEfficiency = renderText(uiTextOf(R.string.notification_report_field_fishing_efficiency)),
            fieldFishingEvents = renderText(uiTextOf(R.string.notification_report_field_fishing_events)),
            fieldFishingRarity = renderText(uiTextOf(R.string.notification_report_field_fishing_rarity)),
            fieldFishingSpecial = renderText(uiTextOf(R.string.notification_report_field_fishing_special)),
            fieldFishingRareList = renderText(uiTextOf(R.string.notification_report_field_fishing_rare_list)),
            fieldFishingLastCatch = renderText(uiTextOf(R.string.account_last_catch_label)),
            fieldFishingReason = renderText(uiTextOf(R.string.notification_report_field_fishing_reason)),
            fieldProfitDirect = renderText(uiTextOf(R.string.notification_report_field_profit_direct)),
            fieldProfitSoup = renderText(uiTextOf(R.string.notification_report_field_profit_soup)),
            fieldProfitNote = renderText(uiTextOf(R.string.notification_report_field_profit_note)),
            fieldTimingBottlenecks = renderText(uiTextOf(R.string.notification_report_field_timing_bottlenecks)),
            fieldBattery = renderText(uiTextOf(R.string.notification_report_field_battery)),
            labelBatteryCharging = renderText(uiTextOf(R.string.notification_report_label_battery_charging)),
            unitHour = renderText(uiTextOf(R.string.notification_report_unit_hour)),
            unitMinute = renderText(uiTextOf(R.string.notification_report_unit_minute)),
            unitSecond = renderText(uiTextOf(R.string.notification_report_unit_second)),
            unitSessions = renderText(uiTextOf(R.string.notification_report_unit_sessions)),
            unitCasts = renderText(uiTextOf(R.string.notification_report_unit_casts)),
            unitCatches = renderText(uiTextOf(R.string.notification_report_unit_catches)),
            unitPerHour = renderText(uiTextOf(R.string.notification_report_unit_per_hour)),
            unitPots = renderText(uiTextOf(R.string.notification_report_unit_pots)),
            unitCoins = renderText(uiTextOf(R.string.notification_report_unit_coins)),
            labelSucceeded = renderText(uiTextOf(R.string.notification_report_label_succeeded)),
            labelFailed = renderText(uiTextOf(R.string.notification_report_label_failed)),
            labelCancelled = renderText(uiTextOf(R.string.notification_report_label_cancelled)),
            labelGold = renderText(uiTextOf(R.string.notification_report_label_gold)),
            labelPurple = renderText(uiTextOf(R.string.notification_report_label_purple)),
            labelNormal = renderText(uiTextOf(R.string.notification_report_label_normal)),
            labelUnknown = renderText(uiTextOf(R.string.notification_report_label_unknown)),
            labelGoldShadow = renderText(uiTextOf(R.string.notification_report_label_gold_shadow)),
            labelRadiant = renderText(uiTextOf(R.string.notification_report_label_radiant)),
            labelNewSpecies = renderText(uiTextOf(R.string.notification_report_label_new)),
            labelEscaped = renderText(uiTextOf(R.string.notification_report_label_escaped)),
            labelBiteTimeouts = renderText(uiTextOf(R.string.notification_report_label_bite_timeouts)),
            labelReelTimeouts = renderText(uiTextOf(R.string.notification_report_label_reel_timeouts)),
            labelTimeouts = renderText(uiTextOf(R.string.notification_report_label_timeouts)),
            labelEats = renderText(uiTextOf(R.string.notification_report_label_eats)),
            labelCatchRate = renderText(uiTextOf(R.string.notification_report_label_catch_rate)),
            labelNotRecorded = renderText(uiTextOf(R.string.notification_report_label_not_recorded)),
            defaultProfitDisclaimer = renderText(uiTextOf(R.string.notification_report_profit_disclaimer)),
            listSeparator = renderText(uiTextOf(R.string.common_list_separator)),
            colonSeparator = renderText(uiTextOf(R.string.notification_report_colon_sep)),
            footerBrand = TaskNotificationTemplateEngine.DEFAULT_BRAND,
            attachmentHint = renderText(uiTextOf(R.string.notification_report_attachment_hint)),
            localizedRenderer = renderText,
        )

        fun statusLabel(status: NotificationReportStatus, renderText: (UiText) -> String): String = when (status) {
            NotificationReportStatus.RUN_STARTED -> renderText(uiTextOf(R.string.notification_report_status_started))
            NotificationReportStatus.SUCCESS -> renderText(uiTextOf(R.string.notification_report_status_success))
            NotificationReportStatus.PARTIAL -> renderText(uiTextOf(R.string.notification_report_status_partial))
            NotificationReportStatus.ERROR -> renderText(uiTextOf(R.string.notification_report_status_error))
            NotificationReportStatus.SERVICE_DIED -> renderText(uiTextOf(R.string.notification_report_status_service_died))
            NotificationReportStatus.MANUAL_STOP -> renderText(uiTextOf(R.string.notification_report_status_manual_stop))
            NotificationReportStatus.TIME_LIMIT -> renderText(uiTextOf(R.string.notification_report_status_time_limit))
            NotificationReportStatus.PROGRESS -> renderText(uiTextOf(R.string.notification_report_status_progress))
            NotificationReportStatus.RADIANT_CATCH -> renderText(uiTextOf(R.string.notification_report_status_radiant_catch))
            NotificationReportStatus.NO_CATCH_ALERT -> renderText(uiTextOf(R.string.notification_report_status_no_catch_alert))
            NotificationReportStatus.RUN_ALERT -> renderText(uiTextOf(R.string.notification_run_alert_title))
            NotificationReportStatus.STAR_ORDER -> renderText(uiTextOf(R.string.star_order_section_title))
            NotificationReportStatus.SCHEDULE_FAILED -> renderText(uiTextOf(R.string.notification_report_status_schedule_failed))
            NotificationReportStatus.TEST -> renderText(uiTextOf(R.string.notification_report_status_test))
        }
    }
}

/**
 * 跨渠道共享的结构化通知报告模型
 *
 * 将结局语义、时间窗口、任务成败清单、钓鱼六项小结与合规收益估算行以及脱敏日志尾部
 * 统一沉淀成平台无关的数据结构，再由各渠道格式化器按各自协议渲染（HTML / Embed / Card /
 * Markdown / Multipart Email / 纯文本精排卡片 / JSON 模板）。
 */
data class NotificationReport(
    val status: NotificationReportStatus,
    val severity: NotificationReportSeverity = status.defaultSeverity,
    /** 本地时区日期前缀 `MM-DD` */
    val datePrefix: String = "",
    /** 主标题（不含品牌前缀，由各渠道按规则拼接） */
    val title: String,
    /** 一句话结论摘要 */
    val summary: String,
    /** 可读状态徽标文案 */
    val statusLabel: String = status.defaultLabel,
    /** 配置或项目名，可选 */
    val profileName: String? = null,
    val timing: Timing? = null,
    val tasks: TaskSummary? = null,
    val fishingSummary: FishingSummary? = null,
    /** 补充提示（如定时失败详情、周期进度未拿到钓鱼统计时的说明） */
    val alertDetail: String? = null,
    /** 脱敏后的运行进度日志尾部（受 `includeLogDetails` 控制，进度播报默认不附带） */
    val logTail: List<String> = emptyList(),
    /** 简洁版式开关 */
    val compact: Boolean = false,
    /** 报告生成时间戳（毫秒） */
    val timestampMs: Long = System.currentTimeMillis(),
    /** 本地化标签包 */
    val labels: ReportLabels = ReportLabels(),
    /** Phase U3：品牌名（默认 PetitMeow，可自定义） */
    val brand: String = TaskNotificationTemplateEngine.DEFAULT_BRAND,
    /** Phase U2/U3：Top-2 操作耗时瓶颈摘要 */
    val timingSummary: String? = null,
    /** Phase U2/U3：原始 Top-N 耗时瓶颈条目，供单渠道覆写 CUSTOM 模板时无损重渲染 `{timing_summary}` */
    val timingBottlenecks: List<TimingBottleneckItem> = emptyList(),
    /** Phase U3：泛型业务域附加区块（伐木/采花/星订单/烹饪/日常/拾取无侵入扩展） */
    val domainSections: List<DomainSection> = emptyList(),
    /** Phase U3：自定义模板渲染后的覆盖标题与正文（仅 CUSTOM 预设启用） */
    val customRenderedTitle: String? = null,
    val customRenderedPlainBody: String? = null,
    val customRenderedMarkdownBody: String? = null,
    val taskRef: TaskRef? = null,
    val involvedTasks: List<TaskRef> = emptyList(),
    val eventType: NotificationEventType? = null,
    val errorCode: String? = null,
    val stopReason: String? = null,
    val executionId: String = "",
    /** 发送时刻按需采样的当前手机电量（零轮询，不可观测时保持 null，绝不伪造 0%）。 */
    val deviceBattery: DeviceBattery? = null,
) {
    /** 有效品牌名（优先取 [brand]，回退 [labels.footerBrand] 与 `PetitMeow`）。 */
    fun effectiveBrand(): String =
        brand.trim().take(32).ifEmpty {
            labels.footerBrand.trim().take(32).ifEmpty { TaskNotificationTemplateEngine.DEFAULT_BRAND }
        }

    /** 有效品牌方括号前缀（如 `[PetitMeow]`）。 */
    fun effectiveBrandPrefix(): String = "[${effectiveBrand()}]"

    /** 带日期前缀与徽标的可读短标题（如 `✅ [12-15] 任务已全部完成`）。 */
    fun displayHeadline(): String = buildString {
        append(status.badgeEmoji)
        append(' ')
        if (datePrefix.isNotBlank()) {
            append('[')
            append(NotificationTextSanitizer.sanitizeInline(datePrefix, 16))
            append("] ")
        }
        if (!profileName.isNullOrBlank()) {
            append(NotificationTextSanitizer.sanitizeInline(profileName, 40))
            append(" \u00B7 ")
        }
        append(NotificationTextSanitizer.sanitizeInline(title, 120))
    }

    /** 将报告格式化为不带任何 Markdown/HTML 标记的清晰纯文本，供默认渠道实现及回退使用。 */
    fun toPlainText(zoneId: ZoneId = ZoneId.systemDefault()): Pair<String, String> {
        if (!customRenderedTitle.isNullOrBlank() && customRenderedPlainBody != null) {
            return NotificationTextSanitizer.sanitizeHeaderLine(customRenderedTitle, 160) to
                NotificationTextSanitizer.sanitizeMultiline(customRenderedPlainBody, 4000)
        }
        val headline = displayHeadline()
        val body = buildString {
            appendLine(NotificationTextSanitizer.sanitizeMultiline(summary, 500))
            timing?.let { t ->
                append(labels.fieldTime).append(labels.colonSeparator).append(formatTimeRange(t, zoneId))
                append(" (").append(formatDuration(t.durationSecs, labels)).appendLine(')')
            }
            deviceBattery?.let { bat ->
                append(labels.fieldBattery).append(labels.colonSeparator)
                appendLine(formatBattery(bat, labels))
            }
            timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                append(labels.fieldTimingBottlenecks).append(labels.colonSeparator)
                appendLine(NotificationTextSanitizer.sanitizeInline(perf, 200))
            }
            tasks?.let { ts ->
                appendLine()
                appendLine(labels.sectionTasks)
                append("  ").append(formatTaskCountLine(ts, labels)).appendLine()
                if (!compact) {
                    ts.items.take(MAX_PLAIN_TASK_ITEMS).forEach { item ->
                        val mark = if (item.success) "\u2713" else "\u2717"
                        append("  ").append(mark).append(' ').append(NotificationTextSanitizer.sanitizeInline(item.name, 80))
                        item.detail?.takeIf(String::isNotBlank)?.let {
                            append(" (").append(NotificationTextSanitizer.sanitizeInline(it, 120)).append(')')
                        }
                        appendLine()
                    }
                    if (ts.items.size > MAX_PLAIN_TASK_ITEMS) {
                        append("  ").append(labels.formatMore(ts.items.size - MAX_PLAIN_TASK_ITEMS)).appendLine()
                    }
                }
            }
            fishingSummary?.let { fish ->
                appendLine()
                appendLine(labels.sectionFishing)
                formatFishingLines(fish, labels, compact).forEach { line ->
                    append("  ").appendLine(line)
                }
            }
            if (domainSections.isNotEmpty()) {
                formatDomainSectionLines(domainSections, labels, compact).forEach { block ->
                    appendLine()
                    appendLine(block)
                }
            }
            alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
                appendLine()
                append(labels.sectionNotice).append(labels.colonSeparator)
                appendLine(NotificationTextSanitizer.sanitizeMultiline(detail, 400))
            }
            if (logTail.isNotEmpty() && !compact && status != NotificationReportStatus.PROGRESS) {
                appendLine()
                appendLine(labels.sectionLogs)
                logTail.forEach { line ->
                    appendLine(NotificationTextSanitizer.sanitizeInline(line, 240))
                }
            }
        }.trimEnd()
        return headline to body
    }

    data class Timing(
        val startedAtMs: Long,
        val endedAtMs: Long,
        val durationSecs: Long = ((endedAtMs - startedAtMs) / 1000L).coerceAtLeast(0L),
        val crossesCalendarDay: Boolean = false,
    )

    /** 手机当前电量快照（仅包含百分比与充电状态，无任何设备敏感标识）。 */
    data class DeviceBattery(
        val percent: Int,
        val charging: Boolean? = null,
    )

    data class TaskItem(
        val name: String,
        val success: Boolean,
        val detail: String? = null,
    )

    data class TaskSummary(
        val total: Int,
        val succeeded: Int,
        val failed: Int,
        val cancelled: Int = 0,
        val items: List<TaskItem> = emptyList(),
        val currentTaskName: String? = null,
    )

    data class RareCatchItem(
        val name: String,
        val rarity: String,
        val count: Int,
        val radiantCount: Int = 0,
    )

    data class ProfitEstimate(
        val directWeightedCoins: Long,
        val soupStrategyWeightedCoins: Long? = null,
        val soupPotCount: Int = 0,
        val unpricedCount: Int = 0,
        val excludedRadiantCount: Int = 0,
        val disclaimer: String? = null,
    )

    /** 钓鱼六项小结：用时、钓获效率与事件、品质与特殊、稀有鱼明细、合规收益估算行、停机原因与说明。 */
    data class FishingSummary(
        val durationSecs: Long = 0L,
        val sessions: Int = 0,
        val casts: Int = 0,
        val catches: Int = 0,
        val escaped: Int = 0,
        val biteTimeouts: Int = 0,
        val reelTimeouts: Int = 0,
        val timeouts: Int = 0,
        val eats: Int = 0,
        val catchesPerHour: Double = 0.0,
        val catchRatePct: Double = 0.0,
        val goldCount: Int = 0,
        val purpleCount: Int = 0,
        val normalCount: Int = 0,
        val unknownCount: Int = 0,
        val goldShadowCount: Int = 0,
        val radiantCount: Int = 0,
        val newCount: Int = 0,
        val unidentifiedCount: Int = 0,
        val rareSpecies: List<RareCatchItem> = emptyList(),
        val remainingRareSpeciesCount: Int = 0,
        val profitEstimate: ProfitEstimate? = null,
        val lastCatchName: String? = null,
        val stopOrInterruptReason: String? = null,
        val note: String? = null,
    )

    companion object {
        private const val MAX_PLAIN_TASK_ITEMS = 12
        private val DATE_PREFIX_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd", Locale.US)
        private val TIME_ONLY_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm", Locale.US)
        private val DATE_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm", Locale.US)

        fun datePrefixOf(epochMs: Long, zoneId: ZoneId = ZoneId.systemDefault()): String =
            Instant.ofEpochMilli(epochMs).atZone(zoneId).format(DATE_PREFIX_FMT)

        fun formatTimeRange(timing: Timing, zoneId: ZoneId = ZoneId.systemDefault()): String {
            val startZoned = Instant.ofEpochMilli(timing.startedAtMs).atZone(zoneId)
            val endZoned = Instant.ofEpochMilli(timing.endedAtMs).atZone(zoneId)
            val crossDay = timing.crossesCalendarDay || startZoned.toLocalDate() != endZoned.toLocalDate()
            val fmt = if (crossDay) DATE_TIME_FMT else TIME_ONLY_FMT
            return "${startZoned.format(fmt)} - ${endZoned.format(fmt)}"
        }

        fun formatDuration(durationSecs: Long, labels: ReportLabels): String =
            formatDurationSecs(durationSecs, labels.unitHour, labels.unitMinute, labels.unitSecond)

        /** 格式化手机当前电量文案（如 `82% (充电中)` 或 `82%`），百分比钳位至 `0..100`。 */
        fun formatBattery(battery: DeviceBattery, labels: ReportLabels): String {
            val pct = battery.percent.coerceIn(0, 100)
            return if (battery.charging == true) {
                "$pct% (${labels.labelBatteryCharging})"
            } else {
                "$pct%"
            }
        }

        /** 统一格式化秒级时长（小时/分钟/秒本地化单位），委托 core 模板引擎避免重复实现。 */
        internal fun formatDurationSecs(
            durationSecs: Long,
            unitHour: String,
            unitMinute: String,
            unitSecond: String,
        ): String = TaskNotificationTemplateEngine.formatDurationSecs(
            durationSecs = durationSecs,
            unitHour = unitHour,
            unitMinute = unitMinute,
            unitSecond = unitSecond,
        )

        fun formatTaskCountLine(tasks: TaskSummary, labels: ReportLabels): String {
            val parts = buildList {
                add("${labels.labelSucceeded} ${tasks.succeeded}/${tasks.total}")
                if (tasks.failed > 0) add("${labels.labelFailed} ${tasks.failed}")
                if (tasks.cancelled > 0) add("${labels.labelCancelled} ${tasks.cancelled}")
                tasks.currentTaskName?.takeIf(String::isNotBlank)?.let {
                    add("${labels.fieldCurrentTask}${labels.colonSeparator}${NotificationTextSanitizer.sanitizeInline(it, 60)}")
                }
            }
            return parts.joinToString(" \u00B7 ")
        }

        /** 将钓鱼六项小结整理成结构化易读行，供纯文本与多渠道格式化器共用。 */
        fun formatFishingLines(
            fish: FishingSummary,
            labels: ReportLabels,
            compact: Boolean,
        ): List<String> = buildList {
            // 1. 用时与场次
            val durationPart = buildString {
                append(formatDuration(fish.durationSecs, labels))
                if (fish.sessions > 0) {
                    append(" \u00B7 ").append(fish.sessions).append(' ').append(labels.unitSessions)
                }
            }
            add("${labels.fieldFishingDuration}${labels.colonSeparator}$durationPart")

            // 2. 抛竿/上鱼/效率/脱钩超时补食
            val coreStats = buildList {
                add("${fish.catches} ${labels.unitCatches}")
                if (fish.casts > 0) add("${fish.casts} ${labels.unitCasts}")
                if (fish.casts > 0) add("${labels.labelCatchRate} ${formatOneDecimal(fish.catchRatePct)}%")
                if (fish.catchesPerHour > 0.0) add("${formatOneDecimal(fish.catchesPerHour)}${labels.unitPerHour}")
            }.joinToString(" \u00B7 ")
            add("${labels.fieldFishingCatches}${labels.colonSeparator}$coreStats")

            val events = buildList {
                if (fish.escaped > 0) add("${labels.labelEscaped} ${fish.escaped}")
                if (fish.biteTimeouts > 0 || fish.reelTimeouts > 0) {
                    if (fish.biteTimeouts > 0) add("${labels.labelBiteTimeouts} ${fish.biteTimeouts}")
                    if (fish.reelTimeouts > 0) add("${labels.labelReelTimeouts} ${fish.reelTimeouts}")
                    val uncategorized = (fish.timeouts - fish.biteTimeouts - fish.reelTimeouts).coerceAtLeast(0)
                    if (uncategorized > 0) add("${labels.labelTimeouts} $uncategorized")
                } else if (fish.timeouts > 0) {
                    add("${labels.labelTimeouts} ${fish.timeouts}")
                }
                if (fish.eats > 0) add("${labels.labelEats} ${fish.eats}")
            }
            if (events.isNotEmpty() && !compact) {
                add("${labels.fieldFishingEvents}${labels.colonSeparator}${events.joinToString(" \u00B7 ")}")
            }

            // 3. 品质与特殊
            val rarityParts = buildList {
                add("${labels.labelGold} ${fish.goldCount}")
                add("${labels.labelPurple} ${fish.purpleCount}")
                add("${labels.labelNormal} ${fish.normalCount}")
                if (fish.unknownCount > 0) add("${labels.labelUnknown} ${fish.unknownCount}")
            }
            add("${labels.fieldFishingRarity}${labels.colonSeparator}${rarityParts.joinToString(" \u00B7 ")}")

            val specialParts = buildList {
                if (fish.goldShadowCount > 0) add("${labels.labelGoldShadow} ${fish.goldShadowCount}")
                if (fish.radiantCount > 0) add("${labels.labelRadiant} ${fish.radiantCount}")
                if (fish.newCount > 0) add("${labels.labelNewSpecies} ${fish.newCount}")
            }
            if (specialParts.isNotEmpty()) {
                add("${labels.fieldFishingSpecial}${labels.colonSeparator}${specialParts.joinToString(" \u00B7 ")}")
            }

            // 4. 稀有鱼明细（带色块标识，紧凑模式最多 3 种，详细模式最多 10 种）
            if (fish.rareSpecies.isNotEmpty()) {
                val limit = if (compact) 3 else 10
                val shown = fish.rareSpecies.take(limit).map { item ->
                    val badge = when (item.rarity.trim().lowercase(Locale.US)) {
                        "gold" -> "\uD83D\uDFE8"
                        "purple" -> "\uD83D\uDFEA"
                        else -> if (item.radiantCount > 0) "\u2728" else ""
                    }
                    val name = NotificationTextSanitizer.sanitizeInline(item.name, 40)
                    val radiantSuffix = if (item.radiantCount > 0) " (\u2728${labels.labelRadiant}x${item.radiantCount})" else ""
                    "$badge${name}x${item.count}$radiantSuffix"
                }
                val overflow = fish.remainingRareSpeciesCount + (fish.rareSpecies.size - shown.size).coerceAtLeast(0)
                val rareText = buildString {
                    append(shown.joinToString(labels.listSeparator))
                    if (overflow > 0) {
                        append(' ').append(labels.formatMore(overflow))
                    }
                }
                add("${labels.fieldFishingRareList}${labels.colonSeparator}$rareText")
            }

            // 4.5 最近钓获（可选，对齐上游 last_catch 展示）
            fish.lastCatchName?.takeIf(String::isNotBlank)?.let { lastName ->
                add(
                    "${labels.fieldFishingLastCatch}${labels.colonSeparator}" +
                        NotificationTextSanitizer.sanitizeInline(lastName, 40),
                )
            }

            // 5. 合规收益估算行（可选，合入收益引擎后直出）
            fish.profitEstimate?.let { profit ->
                val profitParts = buildList {
                    add("${labels.fieldProfitDirect} ~${profit.directWeightedCoins} ${labels.unitCoins}")
                    profit.soupStrategyWeightedCoins?.let { soupCoins ->
                        val pots = if (profit.soupPotCount > 0) " (${profit.soupPotCount} ${labels.unitPots})" else ""
                        add("${labels.fieldProfitSoup} ~$soupCoins ${labels.unitCoins}$pots")
                    }
                }
                add("${labels.sectionProfit}${labels.colonSeparator}${profitParts.joinToString(" / ")}")
                val noteParts = buildList {
                    if (profit.unpricedCount > 0) add(labels.formatUnpriced(profit.unpricedCount))
                    if (profit.excludedRadiantCount > 0) add(labels.formatRadiantKept(profit.excludedRadiantCount))
                    val disclaimer = profit.disclaimer?.takeIf(String::isNotBlank) ?: labels.defaultProfitDisclaimer
                    add(NotificationTextSanitizer.sanitizeInline(disclaimer, 140))
                }
                if (noteParts.isNotEmpty()) {
                    add("${labels.fieldProfitNote}${labels.colonSeparator}${noteParts.joinToString(" \u00B7 ")}")
                }
            }

            // 6. 停止/中断原因（无记录时明确输出本地化「未记录」，绝不留空猜测）与未识别渔获诚实提示
            val stopReasonText = fish.stopOrInterruptReason?.takeIf(String::isNotBlank)?.let {
                NotificationTextSanitizer.sanitizeInline(it, 120)
            } ?: labels.labelNotRecorded
            add("${labels.fieldFishingReason}${labels.colonSeparator}$stopReasonText")
            val effectiveUnidentified = maxOf(fish.unidentifiedCount, fish.unknownCount)
            if (effectiveUnidentified > 0) {
                add(labels.formatUnidentifiedNotice(effectiveUnidentified))
            }
            fish.note?.takeIf(String::isNotBlank)?.let { note ->
                add(NotificationTextSanitizer.sanitizeInline(note, 160))
            }
        }

        /** 将泛型 [DomainSection] 列表转为清晰纯文本块，供纯文本/卡片/Markdown 渠道复用。 */
        fun formatDomainSectionLines(
            sections: List<DomainSection>,
            labels: ReportLabels,
            compact: Boolean,
        ): List<String> = sections.mapNotNull { section ->
            val cleanTitle = NotificationTextSanitizer.sanitizeInline(section.title, 80)
            when (section) {
                is DomainSection.KeyValues -> {
                    if (section.entries.isEmpty()) return@mapNotNull null
                    val limit = if (compact) 4 else 12
                    buildString {
                        appendLine(cleanTitle)
                        section.entries.take(limit).forEach { entry ->
                            val k = NotificationTextSanitizer.sanitizeInline(entry.key, 48)
                            val v = NotificationTextSanitizer.sanitizeInline(entry.value, 160)
                            append("  ").append(k).append(labels.colonSeparator).appendLine(v)
                        }
                    }.trimEnd()
                }
                is DomainSection.ListBlock -> {
                    if (section.items.isEmpty()) return@mapNotNull null
                    val limit = if (compact) 3 else 12
                    buildString {
                        appendLine(cleanTitle)
                        section.items.take(limit).forEach { item ->
                            append("  \u2022 ").appendLine(NotificationTextSanitizer.sanitizeMultiline(item, 240))
                        }
                    }.trimEnd()
                }
                is DomainSection.Notice -> {
                    if (section.text.isBlank()) return@mapNotNull null
                    "$cleanTitle${labels.colonSeparator}${NotificationTextSanitizer.sanitizeMultiline(section.text, 300)}"
                }
            }
        }

        /** 渲染统一 10 格等宽进度条（0..1000 千分比），委托 core 模板引擎共享单一实现。 */
        fun renderProgressBar(permille: Int): String =
            TaskNotificationTemplateEngine.renderProgressBar(permille)

        internal fun formatOneDecimal(value: Double): String =
            if (value.isFinite()) String.format(Locale.US, "%.1f", value) else "0.0"

        internal fun safeFormatCount(pattern: String, count: Int): String =
            runCatching { String.format(Locale.US, pattern, count) }.getOrElse { "$pattern $count" }

        internal fun safeFormatString(pattern: String, arg: String): String =
            runCatching { String.format(Locale.US, pattern, arg) }.getOrElse { "[$arg]" }
    }
}

/**
 * 钓鱼小结只读采集器：仅消费 `FishingStatsStore` / `FishingStatsBus` 已公开只读快照与聚合函数，
 * 不修改 `stats` 模块，并通过可选 [profitEstimator] 钩子为收益估算模块预留 5 行接入位。
 */
object FishingReportSummaryCollector {
    private const val WINDOW_SLACK_MS = 2_000L
    private const val MAX_RARE_SPECIES = 10

    fun collect(
        snapshot: FishingLedgerSnapshot,
        runStartMs: Long,
        runEndMs: Long,
        renderText: (UiText) -> String,
        profitEstimator: ((List<FishingSessionRecord>) -> NotificationReport.ProfitEstimate?)? = null,
        lastCatchName: String? = null,
    ): NotificationReport.FishingSummary? {
        if (snapshot.allSessions.isEmpty()) return null
        val matched = snapshot.allSessions.filter { session ->
            val endMs = session.endedAtMs ?: session.updatedAtMs
            endMs >= runStartMs - WINDOW_SLACK_MS && session.startedAtMs <= runEndMs + WINDOW_SLACK_MS
        }
        if (matched.isEmpty()) return null

        val agg = FishingStatsAggregator.aggregateSessions(matched)
        val allRare = agg.speciesBreakdown.filter {
            it.rarity == FishRarity.GOLD || it.rarity == FishRarity.PURPLE
        }
        val topRare = allRare.take(MAX_RARE_SPECIES).map { item ->
            NotificationReport.RareCatchItem(
                name = NotificationTextSanitizer.sanitizeInline(item.name, 40),
                rarity = item.rarity.name.lowercase(Locale.US),
                count = item.count,
                radiantCount = item.radiantCount,
            )
        }

        val latestInterrupt = matched
            .sortedByDescending { it.updatedAtMs }
            .firstOrNull { !it.interruptReason.isNullOrBlank() }
            ?.interruptReason
            ?.let { resolveInterruptReason(it, renderText) }

        return NotificationReport.FishingSummary(
            durationSecs = agg.totalDurationSecs,
            sessions = agg.totalSessions,
            casts = agg.totalCasts,
            catches = agg.totalCatches,
            escaped = agg.totalEscaped,
            biteTimeouts = agg.totalBiteTimeouts,
            reelTimeouts = agg.totalReelTimeouts,
            timeouts = agg.totalTimeouts,
            eats = agg.totalEats,
            catchesPerHour = agg.estimatedCatchesPerHour,
            catchRatePct = agg.catchRatePct,
            goldCount = agg.goldRarityCatches,
            purpleCount = agg.purpleRarityCatches,
            normalCount = agg.normalRarityCatches,
            unknownCount = agg.unknownRarityCatches,
            goldShadowCount = agg.goldShadowCatches,
            radiantCount = agg.radiantCatches,
            newCount = agg.newCatches,
            unidentifiedCount = agg.unidentifiedCatches,
            rareSpecies = topRare,
            remainingRareSpeciesCount = (allRare.size - topRare.size).coerceAtLeast(0),
            profitEstimate = profitEstimator?.invoke(matched),
            lastCatchName = lastCatchName?.takeIf(String::isNotBlank),
            stopOrInterruptReason = latestInterrupt,
        )
    }

    /** 跨通知报告与 QQ Bot 共享的钓鱼停机/中断原因本地化解析入口。 */
    internal fun resolveInterruptReason(raw: String, renderText: ((UiText) -> String)?): String {
        val resId = com.aliothmoon.maafw.stats.EatDiagnostics.resolveLabelRes(raw)
            ?: when (raw.trim().lowercase(Locale.US)) {
                FishingSessionRecord.REASON_NO_CATCH_TIMEOUT -> R.string.fishing_stats_interrupt_no_catch_timeout
                FishingSessionRecord.REASON_COAST_SEARCH_FAILED -> R.string.fishing_stats_interrupt_coast_search_failed
                FishingSessionRecord.REASON_VISIT_RECOVERY_FAILED -> R.string.fishing_stats_interrupt_visit_recovery_failed
                FishingSessionRecord.REASON_NETWORK_FATAL -> R.string.fishing_stats_interrupt_network_fatal
                FishingSessionRecord.REASON_BAG_FULL -> R.string.fishing_stats_interrupt_bag_full
                FishingSessionRecord.REASON_STAMINA_EMPTY -> R.string.fishing_stats_interrupt_stamina_empty
                FishingSessionRecord.REASON_HUD_LOST -> R.string.fishing_stats_interrupt_hud_lost
                else -> null
            }
        return if (resId != null && renderText != null) {
            renderText(uiTextOf(resId))
        } else {
            NotificationTextSanitizer.sanitizeInline(raw, 80)
        }
    }
}
