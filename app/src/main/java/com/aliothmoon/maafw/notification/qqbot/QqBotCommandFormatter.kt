package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

/**
 * QQ Bot 私聊交互指令（`/信息`、`/状态`、权限拒绝、帮助）的本地化文案包。
 *
 * 全部中文与英文文案来自 `strings.xml`，由 DI 注入的 `renderText` 解析；
 * 纯 JVM 单测可直接使用英文默认值，零 Android Context 依赖且源码零中文字面量。
 */
data class QqBotCommandLabels(
    val brandTitle: String = "PetitMeow",
    val colonSep: String = ": ",
    val unitHour: String = "h",
    val unitMinute: String = "m",
    val unitSecond: String = "s",
    val infoTitle: String = "PetitMeow Bot Info",
    val infoSubtitle: String = "Current sender identity and gateway overview (credentials hidden)",
    val infoFieldOpenId: String = "Your OpenID",
    val infoFieldBinding: String = "Binding Status",
    val infoFieldVersion: String = "App Version",
    val infoFieldGateway: String = "Gateway",
    val infoFieldOverview: String = "Runtime Overview",
    val infoBindingNotConfigured: String = "Not bound yet (paste the OpenID above into App Notification Settings -> QQ Official Bot -> Bound Receiver OpenID)",
    val infoBindingMatched: String = "Bound as authorized receiver",
    val infoBindingUnauthorized: String = "Not authorized (another OpenID is currently bound; /status is restricted)",
    val infoGatewayOnline: String = "WebSocket Online",
    val infoGatewayOffline: String = "WebSocket Offline",
    val infoOverviewIdleHint: String = "Idle (send /status for details)",
    val infoOverviewRunningHint: String = "Running (send /status for live progress)",
    val deniedTitle: String = "Access Denied",
    val deniedNotConfigured: String = "Receiver OpenID is not configured yet. Send /info first to get your OpenID and paste it into App Notification Settings.",
    val deniedUnauthorized: String = "Access denied: this account is not authorized to query /status.",
    val helpTitle: String = "PetitMeow Bot Commands",
    val helpSubtitle: String = "Available private-chat commands",
    val helpCmdInfo: String = "/info - Show your OpenID and binding status",
    val helpCmdStatus: String = "/status - Show live run progress, display health, and fishing summary",
    val statusTitlePrefix: String = "PetitMeow Status",
    val phaseIdle: String = "Idle",
    val phasePreparing: String = "Preparing",
    val phaseRunning: String = "Running",
    val phaseStopping: String = "Stopping",
    val phaseEnded: String = "Ended",
    val outcomeCompleted: String = "Completed",
    val outcomePartial: String = "Completed with Failures",
    val outcomeFailed: String = "Failed",
    val outcomeCancelled: String = "Cancelled",
    val outcomeInterrupted: String = "Interrupted",
    val outcomeNotRun: String = "Not Run",
    val outcomePending: String = "Pending",
    val modeBackground: String = "Background Virtual Display",
    val modeForeground: String = "Foreground",
    val backendShizuku: String = "Shizuku",
    val backendRoot: String = "Root",
    val backendAccessibility: String = "Accessibility",
    val privConnected: String = "Connected",
    val privConnecting: String = "Connecting",
    val privDisconnected: String = "Disconnected",
    val privDied: String = "Died",
    val privError: String = "Error",
    val statusIdleQuote: String = "No task is currently running",
    val statusDefaultProfile: String = "Default Profile",
    val statusElapsedLabel: String = "Elapsed",
    val statusSectionQueue: String = "Queue Progress",
    val statusQueueUnplanned: String = "No task queue planned yet",
    val statusQueueSettledLabel: String = "Settled",
    val statusFieldCounts: String = "Counts",
    val statusCountOk: String = "OK",
    val statusCountFailed: String = "Failed",
    val statusCountBlocked: String = "Blocked",
    val statusCountSkipped: String = "Skipped",
    val statusCountCancelled: String = "Cancelled",
    val statusCountRetries: String = "Retries",
    val statusFieldCurrentTask: String = "Current Task",
    val statusAttemptFmt: String = "Attempt %1\$d",
    val statusRetryTagFmt: String = "Retry %1\$d",
    val statusFieldSubProgress: String = "Sub-progress",
    val statusWaitProgressFmt: String = "%1\$s - waited %2\$s / limit %3\$s",
    val statusUnboundedFmt: String = "%1\$s - elapsed %2\$s",
    val statusPatrolFmt: String = "Laps %1\$s (round trips %2\$d)",
    val statusCustomActionFmt: String = "Step %1\$s (%2\$s) - inputs %3\$d, skipped %4\$d",
    val statusSectionTasks: String = "Task Breakdown",
    val statusTaskMoreFmt: String = "+%1\$d more tasks",
    val statusTaskRunning: String = "Running",
    val statusTaskPlanned: String = "Planned",
    val statusSectionFailure: String = "Primary Failure",
    val statusDiagnosticsDegraded: String = "Diagnostics degraded: some log events were dropped",
    val statusSectionDisplay: String = "Display & Frame Health",
    val statusFieldDisplay: String = "Virtual Display",
    val statusFieldFrame: String = "Live FPS",
    val statusDisplayForegroundNone: String = "Foreground mode (no virtual display)",
    val statusDisplayDisconnected: String = "Privileged service not connected",
    val statusDisplayInputReady: String = "Input Ready",
    val statusDisplayInputNotReady: String = "Input Not Ready",
    val statusDisplayFrameAgeFmt: String = "Frame age %1\$dms",
    val statusFpsLineFmt: String = "%1\$s FPS (avg %2\$s / P95 %3\$s)",
    val statusFpsNoSamples: String = "No FPS samples yet",
    val statusSectionLastRun: String = "Latest Run Summary",
    val statusNoLastRun: String = "No historical run record found",
    val statusFieldOutcome: String = "Outcome",
    val statusFieldTimeDuration: String = "Time & Duration",
    val statusFieldTaskStats: String = "Tasks",
    val statusFieldHistoryFps: String = "Avg FPS",
    val statusSectionFishing: String = "Fishing Summary",
    val statusFieldFishingToday: String = "Today (06:00 day)",
    val statusFieldFishingTotal: String = "All-time",
    val statusFishingTodayFmt: String = "%1\$d sessions - %2\$d/%3\$d (%4\$s%%)",
    val statusFishingRarityFmt: String = "Gold %1\$d - Purple %2\$d - Normal %3\$d - Radiant %4\$d",
    val statusFishingTotalFmt: String = "%1\$d days - %2\$d sessions - %3\$d catches (Radiant %4\$d)",
    private val localizedRenderer: ((UiText) -> String)? = null,
) {
    fun formatAttempt(attempt: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_attempt_fmt, attempt),
    ) ?: safeFmt(statusAttemptFmt, attempt)

    fun formatRetryTag(retries: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_retry_tag_fmt, retries),
    ) ?: safeFmt(statusRetryTagFmt, retries)

    fun formatWaitProgress(stage: String, waited: String, limit: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_wait_progress_fmt, stage, waited, limit),
    ) ?: safeFmt(statusWaitProgressFmt, stage, waited, limit)

    fun formatUnbounded(status: String, elapsed: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_unbounded_fmt, status, elapsed),
    ) ?: safeFmt(statusUnboundedFmt, status, elapsed)

    fun formatPatrol(lapsText: String, roundTrips: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_patrol_fmt, lapsText, roundTrips),
    ) ?: safeFmt(statusPatrolFmt, lapsText, roundTrips)

    fun formatCustomAction(stepText: String, kind: String, inputs: Int, skipped: Int): String =
        localizedRenderer?.invoke(
            uiTextOf(R.string.qqbot_status_custom_action_fmt, stepText, kind, inputs, skipped),
        ) ?: safeFmt(statusCustomActionFmt, stepText, kind, inputs, skipped)

    fun formatTaskMore(remaining: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_task_more_fmt, remaining),
    ) ?: safeFmt(statusTaskMoreFmt, remaining)

    fun formatFrameAge(ageMs: Long): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_display_frame_age_fmt, ageMs.toInt()),
    ) ?: safeFmt(statusDisplayFrameAgeFmt, ageMs)

    fun formatFpsLine(cur: String, avg: String, p95: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_status_fps_line_fmt, cur, avg, p95),
    ) ?: safeFmt(statusFpsLineFmt, cur, avg, p95)

    fun formatFishingToday(sessions: Int, catches: Int, casts: Int, rateText: String): String =
        localizedRenderer?.invoke(
            uiTextOf(R.string.qqbot_status_fishing_today_fmt, sessions, catches, casts, rateText),
        ) ?: safeFmt(statusFishingTodayFmt, sessions, catches, casts, rateText)

    fun formatFishingRarity(gold: Int, purple: Int, normal: Int, radiant: Int): String =
        localizedRenderer?.invoke(
            uiTextOf(R.string.qqbot_status_fishing_rarity_fmt, gold, purple, normal, radiant),
        ) ?: safeFmt(statusFishingRarityFmt, gold, purple, normal, radiant)

    fun formatFishingTotal(days: Int, sessions: Int, catches: Int, radiant: Int): String =
        localizedRenderer?.invoke(
            uiTextOf(R.string.qqbot_status_fishing_total_fmt, days, sessions, catches, radiant),
        ) ?: safeFmt(statusFishingTotalFmt, days, sessions, catches, radiant)

    private fun safeFmt(pattern: String, vararg args: Any): String =
        runCatching { String.format(Locale.US, pattern, *args) }.getOrElse { args.joinToString(" ") }

    companion object {
        fun resolve(renderText: (UiText) -> String): QqBotCommandLabels = QqBotCommandLabels(
            brandTitle = "PetitMeow",
            colonSep = renderText(uiTextOf(R.string.notification_report_colon_sep)),
            unitHour = renderText(uiTextOf(R.string.notification_report_unit_hour)),
            unitMinute = renderText(uiTextOf(R.string.notification_report_unit_minute)),
            unitSecond = renderText(uiTextOf(R.string.notification_report_unit_second)),
            infoTitle = renderText(uiTextOf(R.string.qqbot_info_title)),
            infoSubtitle = renderText(uiTextOf(R.string.qqbot_info_subtitle)),
            infoFieldOpenId = renderText(uiTextOf(R.string.qqbot_info_field_openid)),
            infoFieldBinding = renderText(uiTextOf(R.string.qqbot_info_field_binding)),
            infoFieldVersion = renderText(uiTextOf(R.string.qqbot_info_field_version)),
            infoFieldGateway = renderText(uiTextOf(R.string.qqbot_info_field_gateway)),
            infoFieldOverview = renderText(uiTextOf(R.string.qqbot_info_field_overview)),
            infoBindingNotConfigured = renderText(uiTextOf(R.string.qqbot_info_binding_not_configured)),
            infoBindingMatched = renderText(uiTextOf(R.string.qqbot_info_binding_matched)),
            infoBindingUnauthorized = renderText(uiTextOf(R.string.qqbot_info_binding_unauthorized)),
            infoGatewayOnline = renderText(uiTextOf(R.string.qqbot_info_gateway_online)),
            infoGatewayOffline = renderText(uiTextOf(R.string.qqbot_info_gateway_offline)),
            infoOverviewIdleHint = renderText(uiTextOf(R.string.qqbot_info_overview_idle)),
            infoOverviewRunningHint = renderText(uiTextOf(R.string.qqbot_info_overview_running)),
            deniedTitle = renderText(uiTextOf(R.string.qqbot_denied_title)),
            deniedNotConfigured = renderText(uiTextOf(R.string.qqbot_denied_not_configured)),
            deniedUnauthorized = renderText(uiTextOf(R.string.qqbot_denied_unauthorized)),
            helpTitle = renderText(uiTextOf(R.string.qqbot_help_title)),
            helpSubtitle = renderText(uiTextOf(R.string.qqbot_help_subtitle)),
            helpCmdInfo = renderText(uiTextOf(R.string.qqbot_help_cmd_info)),
            helpCmdStatus = renderText(uiTextOf(R.string.qqbot_help_cmd_status)),
            statusTitlePrefix = renderText(uiTextOf(R.string.qqbot_status_title_prefix)),
            phaseIdle = renderText(uiTextOf(R.string.qqbot_phase_idle)),
            phasePreparing = renderText(uiTextOf(R.string.qqbot_phase_preparing)),
            phaseRunning = renderText(uiTextOf(R.string.qqbot_phase_running)),
            phaseStopping = renderText(uiTextOf(R.string.qqbot_phase_stopping)),
            phaseEnded = renderText(uiTextOf(R.string.qqbot_phase_ended)),
            outcomeCompleted = renderText(uiTextOf(R.string.qqbot_outcome_completed)),
            outcomePartial = renderText(uiTextOf(R.string.qqbot_outcome_partial)),
            outcomeFailed = renderText(uiTextOf(R.string.qqbot_outcome_failed)),
            outcomeCancelled = renderText(uiTextOf(R.string.qqbot_outcome_cancelled)),
            outcomeInterrupted = renderText(uiTextOf(R.string.qqbot_outcome_interrupted)),
            outcomeNotRun = renderText(uiTextOf(R.string.qqbot_outcome_not_run)),
            outcomePending = renderText(uiTextOf(R.string.qqbot_outcome_pending)),
            modeBackground = renderText(uiTextOf(R.string.qqbot_mode_background)),
            modeForeground = renderText(uiTextOf(R.string.qqbot_mode_foreground)),
            backendShizuku = renderText(uiTextOf(R.string.qqbot_backend_shizuku)),
            backendRoot = renderText(uiTextOf(R.string.qqbot_backend_root)),
            backendAccessibility = renderText(uiTextOf(R.string.qqbot_backend_accessibility)),
            privConnected = renderText(uiTextOf(R.string.qqbot_priv_connected)),
            privConnecting = renderText(uiTextOf(R.string.qqbot_priv_connecting)),
            privDisconnected = renderText(uiTextOf(R.string.qqbot_priv_disconnected)),
            privDied = renderText(uiTextOf(R.string.qqbot_priv_died)),
            privError = renderText(uiTextOf(R.string.qqbot_priv_error)),
            statusIdleQuote = renderText(uiTextOf(R.string.qqbot_status_idle_quote)),
            statusDefaultProfile = renderText(uiTextOf(R.string.qqbot_status_default_profile)),
            statusElapsedLabel = renderText(uiTextOf(R.string.qqbot_status_elapsed_label)),
            statusSectionQueue = renderText(uiTextOf(R.string.qqbot_status_section_queue)),
            statusQueueUnplanned = renderText(uiTextOf(R.string.qqbot_status_queue_unplanned)),
            statusQueueSettledLabel = renderText(uiTextOf(R.string.qqbot_status_queue_settled_label)),
            statusFieldCounts = renderText(uiTextOf(R.string.qqbot_status_field_counts)),
            statusCountOk = renderText(uiTextOf(R.string.qqbot_status_count_ok)),
            statusCountFailed = renderText(uiTextOf(R.string.qqbot_status_count_failed)),
            statusCountBlocked = renderText(uiTextOf(R.string.qqbot_status_count_blocked)),
            statusCountSkipped = renderText(uiTextOf(R.string.qqbot_status_count_skipped)),
            statusCountCancelled = renderText(uiTextOf(R.string.qqbot_status_count_cancelled)),
            statusCountRetries = renderText(uiTextOf(R.string.qqbot_status_count_retries)),
            statusFieldCurrentTask = renderText(uiTextOf(R.string.qqbot_status_field_current_task)),
            statusFieldSubProgress = renderText(uiTextOf(R.string.qqbot_status_field_sub_progress)),
            statusSectionTasks = renderText(uiTextOf(R.string.qqbot_status_section_tasks)),
            statusTaskRunning = renderText(uiTextOf(R.string.qqbot_status_task_running)),
            statusTaskPlanned = renderText(uiTextOf(R.string.qqbot_status_task_planned)),
            statusSectionFailure = renderText(uiTextOf(R.string.qqbot_status_section_failure)),
            statusDiagnosticsDegraded = renderText(uiTextOf(R.string.qqbot_status_diagnostics_degraded)),
            statusSectionDisplay = renderText(uiTextOf(R.string.qqbot_status_section_display)),
            statusFieldDisplay = renderText(uiTextOf(R.string.qqbot_status_field_display)),
            statusFieldFrame = renderText(uiTextOf(R.string.qqbot_status_field_frame)),
            statusDisplayForegroundNone = renderText(uiTextOf(R.string.qqbot_status_display_foreground_none)),
            statusDisplayDisconnected = renderText(uiTextOf(R.string.qqbot_status_display_disconnected)),
            statusDisplayInputReady = renderText(uiTextOf(R.string.qqbot_status_display_input_ready)),
            statusDisplayInputNotReady = renderText(uiTextOf(R.string.qqbot_status_display_input_not_ready)),
            statusFpsNoSamples = renderText(uiTextOf(R.string.qqbot_status_fps_no_samples)),
            statusSectionLastRun = renderText(uiTextOf(R.string.qqbot_status_section_last_run)),
            statusNoLastRun = renderText(uiTextOf(R.string.qqbot_status_no_last_run)),
            statusFieldOutcome = renderText(uiTextOf(R.string.qqbot_status_field_outcome)),
            statusFieldTimeDuration = renderText(uiTextOf(R.string.qqbot_status_field_time_duration)),
            statusFieldTaskStats = renderText(uiTextOf(R.string.qqbot_status_field_task_stats)),
            statusFieldHistoryFps = renderText(uiTextOf(R.string.qqbot_status_field_history_fps)),
            statusSectionFishing = renderText(uiTextOf(R.string.qqbot_status_section_fishing)),
            statusFieldFishingToday = renderText(uiTextOf(R.string.qqbot_status_field_fishing_today)),
            statusFieldFishingTotal = renderText(uiTextOf(R.string.qqbot_status_field_fishing_total)),
            localizedRenderer = renderText,
        )
    }
}

/**
 * `/信息`、`/状态`、权限拒绝与指令帮助的大厂级双模态排版器（Markdown + 精排纯文本降级）。
 */
object QqBotCommandFormatter {

    private const val PLAIN_DIVIDER: String = "\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500"
    private const val MAX_DISPLAY_TASKS: Int = 12
    private val DATE_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm", Locale.US)

    /** 格式化 `/信息` 回复卡片（严格脱敏，非绑定者绝不暴露运行概览）。 */
    fun formatInfoReply(
        info: QqBotInfoSnapshot,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val openId = NotificationTextSanitizer.sanitizeInline(info.senderOpenId, 96).replace('`', '\'')
        val version = NotificationTextSanitizer.sanitizeInline(info.appVersion, 48)
        val bindingIcon = when (info.bindingState) {
            QqBotInfoSnapshot.BindingState.BOUND_MATCHED -> "\u2705"
            QqBotInfoSnapshot.BindingState.NOT_CONFIGURED -> "\u2139\uFE0F"
            QqBotInfoSnapshot.BindingState.UNAUTHORIZED -> "\u26A0\uFE0F"
        }
        val bindingText = when (info.bindingState) {
            QqBotInfoSnapshot.BindingState.BOUND_MATCHED -> labels.infoBindingMatched
            QqBotInfoSnapshot.BindingState.NOT_CONFIGURED -> labels.infoBindingNotConfigured
            QqBotInfoSnapshot.BindingState.UNAUTHORIZED -> labels.infoBindingUnauthorized
        }
        val gatewayBadge = if (info.gatewayOnline) "\uD83D\uDFE2 ${labels.infoGatewayOnline}" else "\u26AA ${labels.infoGatewayOffline}"
        val overviewText = info.authorizedPhaseSummary?.let { phase ->
            when (phase) {
                SessionLifecyclePhase.PREPARING,
                SessionLifecyclePhase.RUNNING,
                SessionLifecyclePhase.STOPPING,
                -> labels.infoOverviewRunningHint
                else -> labels.infoOverviewIdleHint
            }
        }

        val md = buildString {
            append("## \uD83E\uDD16 ").append(e(labels.infoTitle)).append("\n\n")
            append("> ").append(e(labels.infoSubtitle)).append("\n\n")
            append("***\n\n")
            append("- **").append(e(labels.infoFieldOpenId)).append("**").append(e(labels.colonSep)).append('`').append(openId).append("`\n")
            append("- **").append(e(labels.infoFieldBinding)).append("**").append(e(labels.colonSep)).append(bindingIcon).append(' ').append(e(bindingText)).append('\n')
            append("- **").append(e(labels.infoFieldVersion)).append("**").append(e(labels.colonSep)).append("`v").append(version).append("`\n")
            append("- **").append(e(labels.infoFieldGateway)).append("**").append(e(labels.colonSep)).append(e(gatewayBadge)).append('\n')
            if (overviewText != null) {
                append("- **").append(e(labels.infoFieldOverview)).append("**").append(e(labels.colonSep)).append(e(overviewText)).append('\n')
            }
        }.trimEnd()

        val plain = buildString {
            append('[').append(labels.infoTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append("\u2022 ").append(labels.infoFieldOpenId).append(labels.colonSep).append(openId).append('\n')
            append("\u2022 ").append(labels.infoFieldBinding).append(labels.colonSep).append(bindingIcon).append(' ').append(bindingText).append('\n')
            append("\u2022 ").append(labels.infoFieldVersion).append(labels.colonSep).append('v').append(version).append('\n')
            append("\u2022 ").append(labels.infoFieldGateway).append(labels.colonSep).append(gatewayBadge).append('\n')
            if (overviewText != null) {
                append("\u2022 ").append(labels.infoFieldOverview).append(labels.colonSep).append(overviewText).append('\n')
            }
        }.trimEnd()

        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/状态` 权限拒绝卡片（严禁泄露任何运行状态或设备细节）。 */
    fun formatAccessDeniedReply(
        notConfigured: Boolean,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val reason = if (notConfigured) labels.deniedNotConfigured else labels.deniedUnauthorized
        val md = buildString {
            append("## \uD83D\uDD12 ").append(e(labels.deniedTitle)).append("\n\n")
            append("> ").append(e(reason))
        }
        val plain = buildString {
            append('[').append(labels.deniedTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append(reason)
        }
        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化极简指令帮助卡片（仅对已绑定接收者发送）。 */
    fun formatHelpReply(
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val md = buildString {
            append("## \uD83E\uDD16 ").append(e(labels.helpTitle)).append("\n\n")
            append("> ").append(e(labels.helpSubtitle)).append("\n\n")
            append("***\n\n")
            append("- ").append(e(labels.helpCmdInfo)).append('\n')
            append("- ").append(e(labels.helpCmdStatus))
        }
        val plain = buildString {
            append('[').append(labels.helpTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append("\u2022 ").append(labels.helpCmdInfo).append('\n')
            append("\u2022 ").append(labels.helpCmdStatus)
        }
        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/状态` 完整运行状态卡片（运行中与空闲态分流，严格零伪造）。 */
    fun formatStatusReply(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): QqBotRenderedMessage = QqBotRenderedMessage(
        markdown = formatStatusMarkdown(snapshot, labels, zoneId),
        plainText = formatStatusPlain(snapshot, labels, zoneId),
    )

    private fun formatStatusMarkdown(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
        zoneId: ZoneId,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val blocks = mutableListOf<String>()
        val phaseIcon = phaseIcon(snapshot.phase)
        val phaseText = phaseLabel(snapshot.phase, labels)
        blocks += "## $phaseIcon ${e(labels.statusTitlePrefix)} \u00B7 ${e(phaseText)}"

        val profileLabel = snapshot.profileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile
        val modeText = modeLabel(snapshot.effectiveRunMode, labels)
        val backendText = backendLabel(snapshot.backend, labels)
        val isIdleNoRun = snapshot.phase == SessionLifecyclePhase.IDLE && snapshot.executionId == null

        if (isIdleNoRun) {
            val quoteParts = buildList {
                add(e(labels.statusIdleQuote))
                add("${e(modeText)} (${e(backendText)})")
                snapshot.runnerUnavailableReason?.takeIf(String::isNotBlank)?.let {
                    add(e(NotificationTextSanitizer.sanitizeInline(it, 100)))
                }
            }
            blocks += "> " + quoteParts.joinToString(" \u00B7 ")
        } else {
            val quoteParts = buildList {
                add("**${e(NotificationTextSanitizer.sanitizeInline(profileLabel, 48))}**")
                add("${e(modeText)} (${e(backendText)})")
                snapshot.elapsedMs?.let { elapsed ->
                    add("${e(labels.statusElapsedLabel)} `${formatDurationMs(elapsed, labels)}`")
                }
                if (snapshot.phase == SessionLifecyclePhase.ENDED) {
                    add(e(outcomeLabel(snapshot.outcome, labels)))
                }
            }
            blocks += "> " + quoteParts.joinToString(" \u00B7 ")
        }
        blocks += "***"

        if (!isIdleNoRun) {
            blocks += buildQueueBlockMarkdown(snapshot, labels)
            if (snapshot.tasks.isNotEmpty()) {
                blocks += buildTasksBlockMarkdown(snapshot.tasks, labels)
            }
            snapshot.primaryFailure?.let { failure ->
                val detail = buildString {
                    append('`').append(NotificationTextSanitizer.sanitizeInline(failure.errorCode, 64)).append('`')
                    if (failure.stage.isNotBlank()) {
                        append(" \u00B7 ").append(e(NotificationTextSanitizer.sanitizeInline(failure.stage, 48)))
                    }
                    if (failure.module.isNotBlank()) {
                        append(" (").append(e(NotificationTextSanitizer.sanitizeInline(failure.module, 48))).append(')')
                    }
                }
                blocks += "### \u26A0\uFE0F ${e(labels.statusSectionFailure)}\n- $detail"
            }
            if (snapshot.diagnosticsDegraded) {
                blocks += "> \u26A0\uFE0F ${e(labels.statusDiagnosticsDegraded)}"
            }
            blocks += "***"
        } else {
            blocks += buildLastRunBlockMarkdown(snapshot.lastRunSummary, labels, zoneId)
        }

        blocks += buildDisplayBlockMarkdown(snapshot, labels)

        snapshot.fishing?.let { fish ->
            blocks += buildFishingBlockMarkdown(fish, labels)
        }

        return NotificationTextSanitizer.safeTruncateChars(
            blocks.filter(String::isNotBlank).joinToString("\n\n"),
            QqBotMessageFormatter.MARKDOWN_MAX_CHARS,
        )
    }

    private fun buildQueueBlockMarkdown(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val q = snapshot.queue
        val lines = mutableListOf("### \uD83D\uDCCA ${e(labels.statusSectionQueue)}")
        if (q.planned > 0 && q.settledPermille != null) {
            lines += "`${QqBotMessageFormatter.renderProgressBar(q.settledPermille)}` \u00B7 ${e(labels.statusQueueSettledLabel)} **${q.settledCount} / ${q.planned}**"
        } else {
            lines += "- ${e(labels.statusQueueUnplanned)}"
        }

        val countParts = buildList {
            add("${labels.statusCountOk} ${q.succeeded}")
            add("${labels.statusCountFailed} ${q.failed}")
            if (q.blocked > 0) add("${labels.statusCountBlocked} ${q.blocked}")
            if (q.skipped > 0) add("${labels.statusCountSkipped} ${q.skipped}")
            if (q.cancelled > 0) add("${labels.statusCountCancelled} ${q.cancelled}")
            if (q.totalRetries > 0) add("${labels.statusCountRetries} ${q.totalRetries}")
        }
        if (q.planned > 0 || q.settledCount > 0) {
            lines += "- **${e(labels.statusFieldCounts)}**${e(labels.colonSep)}${e(countParts.joinToString(" \u00B7 "))}"
        }

        q.currentTaskLabel?.takeIf(String::isNotBlank)?.let { label ->
            val indexPart = if (q.currentTaskOneBasedIndex != null && q.planned > 0) {
                "#${q.currentTaskOneBasedIndex}/${q.planned} "
            } else {
                ""
            }
            val attemptMeta = buildList {
                q.currentTaskAttempt?.takeIf { it > 0 }?.let { add(labels.formatAttempt(it)) }
                if (q.currentTaskRetryCount > 0) add(labels.formatRetryTag(q.currentTaskRetryCount))
            }
            val attemptSuffix = if (attemptMeta.isNotEmpty()) {
                " (${e(attemptMeta.joinToString(" \u00B7 "))})"
            } else {
                ""
            }
            lines += "- **${e(labels.statusFieldCurrentTask)}**${e(labels.colonSep)}${indexPart}**${e(NotificationTextSanitizer.sanitizeInline(label, 64))}**$attemptSuffix"
        }

        snapshot.currentTaskProgress?.let { sub ->
            val subText = formatSubProgress(sub, labels)
            if (subText.isNotBlank()) {
                lines += "- **${e(labels.statusFieldSubProgress)}**${e(labels.colonSep)}${e(subText)}"
            }
        }
        return lines.joinToString("\n")
    }

    private fun buildTasksBlockMarkdown(
        tasks: List<QqBotStatusSnapshot.TaskItemView>,
        labels: QqBotCommandLabels,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val lines = mutableListOf("### \uD83D\uDCCB ${e(labels.statusSectionTasks)}")
        tasks.take(MAX_DISPLAY_TASKS).forEach { task ->
            val icon = taskStatusIcon(task.status)
            val name = e(NotificationTextSanitizer.sanitizeInline(task.label, 64))
            val meta = buildTaskMeta(task, labels)
            val suffix = if (meta.isNotBlank()) " (${e(meta)})" else ""
            lines += "- $icon ${task.planIndexOneBased}. $name$suffix"
        }
        if (tasks.size > MAX_DISPLAY_TASKS) {
            lines += "- ${e(labels.formatTaskMore(tasks.size - MAX_DISPLAY_TASKS))}"
        }
        return lines.joinToString("\n")
    }

    private fun buildLastRunBlockMarkdown(
        last: QqBotStatusSnapshot.LastRunSummaryView?,
        labels: QqBotCommandLabels,
        zoneId: ZoneId,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val lines = mutableListOf("### \uD83D\uDD52 ${e(labels.statusSectionLastRun)}")
        if (last == null) {
            lines += "- ${e(labels.statusNoLastRun)}"
            return lines.joinToString("\n")
        }
        val outcomeIcon = diagnosticOutcomeIcon(last.outcome)
        val outcomeText = diagnosticOutcomeLabel(last.outcome, labels)
        val startStr = Instant.ofEpochMilli(last.startedAtMs).atZone(zoneId).format(DATE_TIME_FMT)
        val durStr = formatDurationMs(last.durationMs, labels)
        lines += "- **${e(labels.statusFieldOutcome)}**${e(labels.colonSep)}$outcomeIcon ${e(outcomeText)}"
        lines += "- **${e(labels.statusFieldTimeDuration)}**${e(labels.colonSep)}`$startStr` \u00B7 `${durStr}`"
        val statParts = buildList {
            add("${labels.statusCountOk} ${last.succeeded}/${last.totalTasks}")
            if (last.failed > 0) add("${labels.statusCountFailed} ${last.failed}")
            if (last.blocked > 0) add("${labels.statusCountBlocked} ${last.blocked}")
            if (last.skipped > 0) add("${labels.statusCountSkipped} ${last.skipped}")
            if (last.totalRetries > 0) add("${labels.statusCountRetries} ${last.totalRetries}")
        }
        lines += "- **${e(labels.statusFieldTaskStats)}**${e(labels.colonSep)}${e(statParts.joinToString(" \u00B7 "))}"
        last.primaryErrorCode?.let { err ->
            lines += "- **${e(labels.statusSectionFailure)}**${e(labels.colonSep)}`${NotificationTextSanitizer.sanitizeInline(err, 64)}`"
        }
        last.fpsAvg?.let { fps ->
            lines += "- **${e(labels.statusFieldHistoryFps)}**${e(labels.colonSep)}`${formatOneDecimal(fps)} FPS`"
        }
        return lines.joinToString("\n")
    }

    private fun buildDisplayBlockMarkdown(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val lines = mutableListOf("### \uD83D\uDDA5\uFE0F ${e(labels.statusSectionDisplay)}")
        val displayLine = formatDisplaySummaryMarkdown(snapshot, labels)
        lines += "- **${e(labels.statusFieldDisplay)}**${e(labels.colonSep)}$displayLine"
        val frameLine = formatFrameSummaryMarkdown(snapshot, labels)
        lines += "- **${e(labels.statusFieldFrame)}**${e(labels.colonSep)}$frameLine"
        return lines.joinToString("\n")
    }

    private fun formatDisplaySummaryMarkdown(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        if (snapshot.effectiveRunMode == RunMode.FOREGROUND || snapshot.backend == RemoteBackend.ACCESSIBILITY) {
            return e(labels.statusDisplayForegroundNone)
        }
        val d = snapshot.display
        if (d == null) {
            return if (snapshot.privilegedState != PrivilegedServiceState.Connected) {
                e("${labels.statusDisplayDisconnected} (${privilegedStateLabel(snapshot.privilegedState, labels)})")
            } else {
                e(privilegedStateLabel(snapshot.privilegedState, labels))
            }
        }
        val parts = buildList {
            d.displayId?.let { add("`Display #$it`") }
            d.resolution?.let { add("`${NotificationTextSanitizer.sanitizeInline(it, 24).replace('`', '\'')}`") }
            d.readyForBusinessInput?.let { ready ->
                add(if (ready) "${e(labels.statusDisplayInputReady)} \u2705" else "${e(labels.statusDisplayInputNotReady)} \u26A0\uFE0F")
            }
            d.frameAgeMs?.let { age -> add("`${labels.formatFrameAge(age)}`") }
            d.errorCode?.takeIf(String::isNotBlank)?.let { add("`${NotificationTextSanitizer.sanitizeInline(it, 48).replace('`', '\'')}`") }
        }
        return if (parts.isNotEmpty()) {
            parts.joinToString(" \u00B7 ")
        } else {
            e(privilegedStateLabel(snapshot.privilegedState, labels))
        }
    }

    private fun formatFrameSummaryMarkdown(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val fps = snapshot.liveFps ?: return e(labels.statusFpsNoSamples)
        return e(
            labels.formatFpsLine(
                cur = formatOneDecimal(fps.current),
                avg = formatOneDecimal(fps.avg),
                p95 = formatOneDecimal(fps.p95),
            ),
        )
    }

    private fun buildFishingBlockMarkdown(
        fish: QqBotStatusSnapshot.FishingOverviewView,
        labels: QqBotCommandLabels,
    ): String {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val lines = mutableListOf("### \uD83C\uDFA3 ${e(labels.statusSectionFishing)}")
        fish.today?.let { today ->
            val summary = labels.formatFishingToday(
                sessions = today.sessions,
                catches = today.catches,
                casts = today.casts,
                rateText = formatOneDecimal(today.catchRatePct),
            )
            val rateSuffix = if (today.estimatedCatchesPerHour > 0.0) {
                " \u00B7 ${formatOneDecimal(today.estimatedCatchesPerHour)}/h"
            } else {
                ""
            }
            lines += "- **${e(labels.statusFieldFishingToday)}**${e(labels.colonSep)}${e(summary + rateSuffix)}"
            val rarity = labels.formatFishingRarity(
                gold = today.goldCount,
                purple = today.purpleCount,
                normal = today.normalCount,
                radiant = today.radiantCount,
            )
            lines += "  - ${e(rarity)}"
        }
        fish.total?.let { total ->
            val totalStr = labels.formatFishingTotal(
                days = total.activeDays,
                sessions = total.totalSessions,
                catches = total.totalCatches,
                radiant = total.radiantCount,
            )
            lines += "- **${e(labels.statusFieldFishingTotal)}**${e(labels.colonSep)}${e(totalStr)}"
        }
        return lines.joinToString("\n")
    }

    private fun formatStatusPlain(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
        zoneId: ZoneId,
    ): String {
        val sections = mutableListOf<String>()
        val phaseText = phaseLabel(snapshot.phase, labels)
        val profileLabel = snapshot.profileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile
        val modeText = modeLabel(snapshot.effectiveRunMode, labels)
        val backendText = backendLabel(snapshot.backend, labels)
        val isIdleNoRun = snapshot.phase == SessionLifecyclePhase.IDLE && snapshot.executionId == null

        val top = buildList {
            add("[${labels.statusTitlePrefix} \u00B7 $phaseText]")
            add(PLAIN_DIVIDER)
            if (isIdleNoRun) {
                add(labels.statusIdleQuote)
                add("$modeText ($backendText)")
            } else {
                add("${NotificationTextSanitizer.sanitizeInline(profileLabel, 48)} \u00B7 $modeText ($backendText)")
                snapshot.elapsedMs?.let { elapsed ->
                    add("${labels.statusElapsedLabel}${labels.colonSep}${formatDurationMs(elapsed, labels)}")
                }
            }
        }
        sections += top.joinToString("\n")

        if (!isIdleNoRun) {
            val q = snapshot.queue
            val queueLines = buildList {
                add("[${labels.statusSectionQueue}]")
                if (q.planned > 0 && q.settledPermille != null) {
                    add("${QqBotMessageFormatter.renderProgressBar(q.settledPermille)} (${q.settledCount}/${q.planned})")
                } else {
                    add(labels.statusQueueUnplanned)
                }
                val counts = buildList {
                    add("${labels.statusCountOk} ${q.succeeded}")
                    add("${labels.statusCountFailed} ${q.failed}")
                    if (q.blocked > 0) add("${labels.statusCountBlocked} ${q.blocked}")
                    if (q.skipped > 0) add("${labels.statusCountSkipped} ${q.skipped}")
                    if (q.totalRetries > 0) add("${labels.statusCountRetries} ${q.totalRetries}")
                }
                if (q.planned > 0 || q.settledCount > 0) {
                    add("\u2022 ${counts.joinToString(" \u00B7 ")}")
                }
                q.currentTaskLabel?.takeIf(String::isNotBlank)?.let { label ->
                    val idxPart = if (q.currentTaskOneBasedIndex != null && q.planned > 0) {
                        "#${q.currentTaskOneBasedIndex}/${q.planned} "
                    } else {
                        ""
                    }
                    add("\u2022 ${labels.statusFieldCurrentTask}${labels.colonSep}$idxPart${NotificationTextSanitizer.sanitizeInline(label, 60)}")
                }
                snapshot.currentTaskProgress?.let { sub ->
                    val subText = formatSubProgress(sub, labels)
                    if (subText.isNotBlank()) {
                        add("\u2022 ${labels.statusFieldSubProgress}${labels.colonSep}$subText")
                    }
                }
            }
            sections += queueLines.joinToString("\n")

            if (snapshot.tasks.isNotEmpty()) {
                val taskLines = buildList {
                    add("[${labels.statusSectionTasks}]")
                    snapshot.tasks.take(10).forEach { task ->
                        val mark = taskStatusPlainMark(task.status)
                        val meta = buildTaskMeta(task, labels)
                        val suffix = if (meta.isNotBlank()) " ($meta)" else ""
                        add("$mark ${task.planIndexOneBased}. ${NotificationTextSanitizer.sanitizeInline(task.label, 56)}$suffix")
                    }
                    if (snapshot.tasks.size > 10) {
                        add(labels.formatTaskMore(snapshot.tasks.size - 10))
                    }
                }
                sections += taskLines.joinToString("\n")
            }

            snapshot.primaryFailure?.let { failure ->
                sections += "[${labels.statusSectionFailure}]\n${NotificationTextSanitizer.sanitizeInline(failure.errorCode, 64)}"
            }
        } else {
            val last = snapshot.lastRunSummary
            val lastLines = buildList {
                add("[${labels.statusSectionLastRun}]")
                if (last == null) {
                    add(labels.statusNoLastRun)
                } else {
                    val startStr = Instant.ofEpochMilli(last.startedAtMs).atZone(zoneId).format(DATE_TIME_FMT)
                    add("\u2022 ${labels.statusFieldOutcome}${labels.colonSep}${diagnosticOutcomeLabel(last.outcome, labels)}")
                    add("\u2022 ${labels.statusFieldTimeDuration}${labels.colonSep}$startStr \u00B7 ${formatDurationMs(last.durationMs, labels)}")
                    add("\u2022 ${labels.statusFieldTaskStats}${labels.colonSep}${labels.statusCountOk} ${last.succeeded}/${last.totalTasks} \u00B7 ${labels.statusCountFailed} ${last.failed}")
                    last.fpsAvg?.let { fps ->
                        add("\u2022 ${labels.statusFieldHistoryFps}${labels.colonSep}${formatOneDecimal(fps)} FPS")
                    }
                }
            }
            sections += lastLines.joinToString("\n")
        }

        sections += buildString {
            append('[').append(labels.statusSectionDisplay).append("]\n")
            append("\u2022 ").append(formatDisplaySummaryText(snapshot, labels)).append('\n')
            append("\u2022 ").append(formatFrameSummaryText(snapshot, labels))
        }

        snapshot.fishing?.let { fish ->
            val fishLines = buildList {
                add("[${labels.statusSectionFishing}]")
                fish.today?.let { today ->
                    add("\u2022 ${labels.statusFieldFishingToday}${labels.colonSep}${labels.formatFishingToday(today.sessions, today.catches, today.casts, formatOneDecimal(today.catchRatePct))}")
                    add("  ${labels.formatFishingRarity(today.goldCount, today.purpleCount, today.normalCount, today.radiantCount)}")
                }
                fish.total?.let { total ->
                    add("\u2022 ${labels.statusFieldFishingTotal}${labels.colonSep}${labels.formatFishingTotal(total.activeDays, total.totalSessions, total.totalCatches, total.radiantCount)}")
                }
            }
            sections += fishLines.joinToString("\n")
        }

        return NotificationTextSanitizer.safeTruncateChars(
            sections.joinToString("\n\n"),
            QqBotMessageFormatter.PLAIN_MAX_CHARS,
        )
    }

    /**
     * 严守细粒度子进度零伪造原则：
     * - 仅 `Determinate` / 带 `targetLaps` 的 `Patrol` / 带 `totalSteps` 的 `CustomAction` 呈现真实百分比；
     * - `BoundedWait` 与 `Unbounded` 恒不输出百分比或假进度条。
     */
    private fun formatSubProgress(progress: CurrentTaskProgress, labels: QqBotCommandLabels): String = when (progress) {
        is CurrentTaskProgress.Determinate -> {
            val pct = progress.percent
            val head = progress.stepLabel?.takeIf(String::isNotBlank)?.let {
                "${NotificationTextSanitizer.sanitizeInline(it, 48)} \u00B7 "
            }.orEmpty()
            val pctPart = if (pct != null) " ($pct%)" else ""
            "$head${progress.completedUnits}/${progress.totalUnits}$pctPart"
        }

        is CurrentTaskProgress.BoundedWait -> labels.formatWaitProgress(
            stage = NotificationTextSanitizer.sanitizeInline(progress.stage, 48),
            waited = formatDurationMs(progress.waitedMs, labels),
            limit = formatDurationMs(progress.timeoutMs, labels),
        )

        is CurrentTaskProgress.Unbounded -> {
            val base = labels.formatUnbounded(
                status = NotificationTextSanitizer.sanitizeInline(progress.status, 48),
                elapsed = formatDurationMs(progress.elapsedMs, labels),
            )
            val extra = progress.lastValidProgress?.takeIf(String::isNotBlank)?.let {
                " \u00B7 ${NotificationTextSanitizer.sanitizeInline(it, 48)}"
            }.orEmpty()
            base + extra
        }

        is CurrentTaskProgress.Patrol -> {
            val laps = if (progress.targetLaps != null && progress.targetLaps!! > 0) {
                "${progress.completedLaps}/${progress.targetLaps}"
            } else {
                progress.completedLaps.toString()
            }
            val cp = progress.checkpoint?.takeIf(String::isNotBlank)?.let {
                " \u00B7 ${NotificationTextSanitizer.sanitizeInline(it, 32)}"
            }.orEmpty()
            labels.formatPatrol(laps, progress.fullRoundTrips) + cp
        }

        is CurrentTaskProgress.CustomAction -> {
            val stepText = if (progress.totalSteps != null && progress.totalSteps!! > 0) {
                "${progress.currentStepOneBased}/${progress.totalSteps}"
            } else {
                "#${progress.currentStepOneBased}"
            }
            labels.formatCustomAction(
                stepText = stepText,
                kind = NotificationTextSanitizer.sanitizeInline(progress.stepKind, 32),
                inputs = progress.actualInjections,
                skipped = progress.ocrSkippedCount,
            )
        }
    }

    private fun formatDisplaySummaryText(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
    ): String {
        if (snapshot.effectiveRunMode == RunMode.FOREGROUND || snapshot.backend == RemoteBackend.ACCESSIBILITY) {
            return labels.statusDisplayForegroundNone
        }
        val d = snapshot.display
        if (d == null) {
            return if (snapshot.privilegedState != PrivilegedServiceState.Connected) {
                "${labels.statusDisplayDisconnected} (${privilegedStateLabel(snapshot.privilegedState, labels)})"
            } else {
                privilegedStateLabel(snapshot.privilegedState, labels)
            }
        }
        val parts = buildList {
            d.displayId?.let { add("Display #$it") }
            d.resolution?.let { add(NotificationTextSanitizer.sanitizeInline(it, 24)) }
            d.readyForBusinessInput?.let { ready ->
                add(if (ready) labels.statusDisplayInputReady else labels.statusDisplayInputNotReady)
            }
            d.frameAgeMs?.let { age -> add(labels.formatFrameAge(age)) }
            d.errorCode?.takeIf(String::isNotBlank)?.let { add(NotificationTextSanitizer.sanitizeInline(it, 48)) }
        }
        return if (parts.isNotEmpty()) {
            parts.joinToString(" \u00B7 ")
        } else {
            privilegedStateLabel(snapshot.privilegedState, labels)
        }
    }

    private fun formatFrameSummaryText(
        snapshot: QqBotStatusSnapshot,
        labels: QqBotCommandLabels,
    ): String {
        val fps = snapshot.liveFps ?: return labels.statusFpsNoSamples
        return labels.formatFpsLine(
            cur = formatOneDecimal(fps.current),
            avg = formatOneDecimal(fps.avg),
            p95 = formatOneDecimal(fps.p95),
        )
    }

    private fun buildTaskMeta(
        task: QqBotStatusSnapshot.TaskItemView,
        labels: QqBotCommandLabels,
    ): String = buildList {
        when (task.status) {
            TaskLifecycleStatus.RUNNING -> add(labels.statusTaskRunning)
            TaskLifecycleStatus.PLANNED -> add(labels.statusTaskPlanned)
            TaskLifecycleStatus.SKIPPED -> add(labels.statusCountSkipped)
            TaskLifecycleStatus.BLOCKED -> add(labels.statusCountBlocked)
            TaskLifecycleStatus.CANCELLED -> add(labels.statusCountCancelled)
            TaskLifecycleStatus.SUCCEEDED, TaskLifecycleStatus.FAILED -> Unit
        }
        task.durationMs?.takeIf { it > 0L }?.let { add(formatDurationMs(it, labels)) }
        if (task.retryCount > 0) add(labels.formatRetryTag(task.retryCount))
        task.errorCode?.takeIf(String::isNotBlank)?.let { add(NotificationTextSanitizer.sanitizeInline(it, 48)) }
    }.joinToString(" \u00B7 ")

    private fun formatDurationMs(durationMs: Long, labels: QqBotCommandLabels): String {
        val secs = (durationMs / 1_000L).coerceAtLeast(0L)
        val hours = secs / 3_600L
        val mins = (secs % 3_600L) / 60L
        val remSecs = secs % 60L
        return when {
            hours > 0L && mins > 0L -> "$hours${labels.unitHour}$mins${labels.unitMinute}"
            hours > 0L -> "$hours${labels.unitHour}"
            mins > 0L && remSecs > 0L -> "$mins${labels.unitMinute}$remSecs${labels.unitSecond}"
            mins > 0L -> "$mins${labels.unitMinute}"
            else -> "$remSecs${labels.unitSecond}"
        }
    }

    private fun formatOneDecimal(value: Double): String =
        if (value.isFinite()) String.format(Locale.US, "%.1f", value) else "0.0"

    private fun phaseIcon(phase: SessionLifecyclePhase): String = when (phase) {
        SessionLifecyclePhase.RUNNING -> "\uD83D\uDFE2"
        SessionLifecyclePhase.PREPARING -> "\uD83D\uDFE1"
        SessionLifecyclePhase.STOPPING -> "\uD83D\uDFE0"
        SessionLifecyclePhase.ENDED -> "\uD83D\uDD35"
        SessionLifecyclePhase.IDLE -> "\u26AA"
    }

    private fun phaseLabel(phase: SessionLifecyclePhase, labels: QqBotCommandLabels): String = when (phase) {
        SessionLifecyclePhase.IDLE -> labels.phaseIdle
        SessionLifecyclePhase.PREPARING -> labels.phasePreparing
        SessionLifecyclePhase.RUNNING -> labels.phaseRunning
        SessionLifecyclePhase.STOPPING -> labels.phaseStopping
        SessionLifecyclePhase.ENDED -> labels.phaseEnded
    }

    private fun outcomeLabel(outcome: SessionOutcome, labels: QqBotCommandLabels): String = when (outcome) {
        SessionOutcome.COMPLETED -> labels.outcomeCompleted
        SessionOutcome.COMPLETED_WITH_FAILURES -> labels.outcomePartial
        SessionOutcome.FAILED -> labels.outcomeFailed
        SessionOutcome.CANCELLED -> labels.outcomeCancelled
        SessionOutcome.INTERRUPTED -> labels.outcomeInterrupted
        SessionOutcome.NOT_RUN -> labels.outcomeNotRun
        SessionOutcome.PENDING -> labels.outcomePending
    }

    private fun diagnosticOutcomeIcon(outcome: String): String = when (outcome) {
        RunDiagnosticReport.OUTCOME_OK -> "\u2705"
        RunDiagnosticReport.OUTCOME_PARTIAL -> "\u26A0\uFE0F"
        RunDiagnosticReport.OUTCOME_CANCELLED -> "\u23F9\uFE0F"
        RunDiagnosticReport.OUTCOME_NOT_RUN -> "\u26AA"
        else -> "\u274C"
    }

    private fun diagnosticOutcomeLabel(outcome: String, labels: QqBotCommandLabels): String = when (outcome) {
        RunDiagnosticReport.OUTCOME_OK -> labels.outcomeCompleted
        RunDiagnosticReport.OUTCOME_PARTIAL -> labels.outcomePartial
        RunDiagnosticReport.OUTCOME_CANCELLED -> labels.outcomeCancelled
        RunDiagnosticReport.OUTCOME_INTERRUPTED -> labels.outcomeInterrupted
        RunDiagnosticReport.OUTCOME_NOT_RUN -> labels.outcomeNotRun
        else -> labels.outcomeFailed
    }

    private fun modeLabel(mode: RunMode, labels: QqBotCommandLabels): String = when (mode) {
        RunMode.BACKGROUND -> labels.modeBackground
        RunMode.FOREGROUND -> labels.modeForeground
    }

    private fun backendLabel(backend: RemoteBackend, labels: QqBotCommandLabels): String = when (backend) {
        RemoteBackend.SHIZUKU -> labels.backendShizuku
        RemoteBackend.ROOT -> labels.backendRoot
        RemoteBackend.ACCESSIBILITY -> labels.backendAccessibility
    }

    private fun privilegedStateLabel(state: PrivilegedServiceState, labels: QqBotCommandLabels): String = when (state) {
        PrivilegedServiceState.Connected -> labels.privConnected
        PrivilegedServiceState.Connecting -> labels.privConnecting
        PrivilegedServiceState.Disconnected -> labels.privDisconnected
        PrivilegedServiceState.Died -> labels.privDied
        PrivilegedServiceState.Error -> labels.privError
    }

    private fun taskStatusIcon(status: TaskLifecycleStatus): String = when (status) {
        TaskLifecycleStatus.SUCCEEDED -> "\u2705"
        TaskLifecycleStatus.FAILED -> "\u274C"
        TaskLifecycleStatus.RUNNING -> "\u23F3"
        TaskLifecycleStatus.SKIPPED -> "\u23ED\uFE0F"
        TaskLifecycleStatus.BLOCKED -> "\u26D4"
        TaskLifecycleStatus.CANCELLED -> "\u23F9\uFE0F"
        TaskLifecycleStatus.PLANNED -> "\u25CB"
    }

    private fun taskStatusPlainMark(status: TaskLifecycleStatus): String = when (status) {
        TaskLifecycleStatus.SUCCEEDED -> "\u2713"
        TaskLifecycleStatus.FAILED -> "\u2717"
        TaskLifecycleStatus.RUNNING -> "\u25B6"
        TaskLifecycleStatus.SKIPPED -> "\u21B7"
        TaskLifecycleStatus.BLOCKED -> "!"
        TaskLifecycleStatus.CANCELLED -> "\u25A0"
        TaskLifecycleStatus.PLANNED -> "\u25CB"
    }
}
