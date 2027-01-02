package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationReport
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import java.util.Locale

/** 同时产出跨平台原生 Markdown 与精排纯文本降级卡片，保证自动降级无需重新采集快照。 */
data class BotRenderedMessage(
    val markdown: String,
    val plainText: String,
)

/** 跨平台 Bot Markdown 安全转义与限幅工具（QQ / Discord / KOOK / WeChat / Telegram 共用）。 */
object BotMarkdownEscaper {
    const val MARKDOWN_MAX_CHARS: Int = 3_800
    const val PLAIN_MAX_CHARS: Int = 1_800
    const val PLAIN_DIVIDER: String = TaskNotificationTemplateEngine.PLAIN_DIVIDER

    fun renderProgressBar(permille: Int): String =
        TaskNotificationTemplateEngine.renderProgressBar(permille)

    /** 转义原生 Markdown 敏感符号（保留普通括号以免英文/数值备注出现多余反斜杠）。 */
    fun escapeMarkdown(text: String): String {
        if (text.isEmpty()) return ""
        return buildString(text.length + 8) {
            for (ch in text) {
                if (ch in "\\*_`[]<>#~") append('\\')
                append(ch)
            }
        }
    }
}

/**
 * 多平台 Bot 交互指令（`/信息`、`/状态`、`/菜单`、`/方案`、`/任务流`、钓鱼、权限拒绝、帮助）的本地化词表包。
 *
 * 全部中文与英文文案来自 `strings.xml`，由 DI 注入的 `renderText` 解析；
 * 纯 JVM 单测可直接使用英文默认值，零 Android Context 依赖且源码零中文字面量。
 */
data class BotCommandLabels(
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
    val statusFieldBattery: String = "Battery",
    val statusBatteryCharging: String = "Charging",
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
    val statusSectionBottlenecks: String = "Top Timing Bottlenecks",
    val statusBottleneckLiveTag: String = "Live",
    val statusBottleneckLastRunTag: String = "Last Run",
    val statusBottleneckItemFmt: String = "%1\$s: excl %2\$sms (x%3\$d, avg %4\$sms, P95 %5\$sms)",
    val statusSectionFishing: String = "Fishing Summary",
    val statusFieldFishingToday: String = "Today (06:00 day)",
    val statusFieldFishingTotal: String = "All-time",
    val statusFishingTodayFmt: String = "%1\$d sessions - %2\$d/%3\$d (%4\$s%%)",
    val statusFishingRarityFmt: String = "Gold %1\$d - Purple %2\$d - Normal %3\$d - Radiant %4\$d",
    val statusFishingTotalFmt: String = "%1\$d days - %2\$d sessions - %3\$d catches (Radiant %4\$d)",
    val deniedUnboundSectionHelp: String = "Quick Binding Help",
    val deniedUnboundGuide: String = "1. Send /info to get your OpenID\n2. Paste it into App Notification Settings -> QQ Official Bot -> Bound Receiver OpenID\n3. Send /menu to open interactive commands and quick buttons",
    val menuTitle: String = "PetitMeow Control Menu",
    val menuSubtitle: String = "Tap a quick button below or send a command to control tasks",
    val menuSectionCommands: String = "Commands",
    val menuSectionProfiles: String = "Task Flows / Profiles",
    val menuCmdMenu: String = "/menu (/help) - Show this control menu and quick buttons",
    val menuCmdStatus: String = "/status - Live queue progress, virtual display, and fishing overview",
    val menuCmdStart: String = "/start [N] - Start active flow or flow #N",
    val menuCmdStop: String = "/stop - Stop the currently running flow",
    val menuCmdFishingProgress: String = "/fishing (/progress) - Current or latest fishing session progress",
    val menuCmdFishingSummary: String = "/summary - Today's (06:00 day) fishing summary and profit",
    val menuProfileRunningTag: String = "[Running]",
    val menuProfileIdleTag: String = "[Idle]",
    val menuProfileEmpty: String = "No executable profiles configured yet",
    val menuMoreProfilesHint: String = "Profiles beyond #3 can be started via /start [N]",
    val btnStartFmt: String = "Start %1\$d",
    val btnStopFmt: String = "Stop %1\$d",
    val btnStop: String = "\u25A0 Stop Current",
    val btnStatus: String = "Status",
    val btnMenu: String = "Menu",
    val btnFishingProgress: String = "Fishing Progress",
    val btnFishingSummary: String = "Fishing Summary",
    val btnInfo: String = "Get OpenID (/info)",
    val cmdDataStartPrefix: String = "/start",
    val cmdDataStop: String = "/stop",
    val cmdDataStatus: String = "/status",
    val cmdDataMenu: String = "/menu",
    val cmdDataFishingProgress: String = "/fishing",
    val cmdDataFishingSummary: String = "/summary",
    val cmdDataInfo: String = "/info",
    val ctrlStartTitle: String = "Task Flow Started",
    val ctrlStartBlockedTitle: String = "Cannot Start Task Flow",
    val ctrlStartStartedFmt: String = "Started flow: %1\$s",
    val ctrlStartAlreadyRunningFmt: String = "A task flow is already running (%1\$s). Send /stop first before starting another.",
    val ctrlStartInvalidIndexFmt: String = "Profile index #%1\$d is out of range. Valid range: 1..%2\$d (send /menu to view).",
    val ctrlStartInvalidArgFmt: String = "Invalid argument '%1\$s'. Send /start or /start [number].",
    val ctrlStartNoProfiles: String = "No executable profiles are configured in the App.",
    val ctrlStartRejectedFmt: String = "Launch blocked: %1\$s",
    val ctrlStopTitle: String = "Stop Signal Sent",
    val ctrlStopIdleTitle: String = "No Running Task Flow",
    val ctrlStopIdleBody: String = "No task flow is currently running.",
    val ctrlStopSentFmt: String = "Stop signal dispatched for %1\$s.",
    val ctrlFieldPhase: String = "Stage",
    val fishProgressTitle: String = "Fishing Progress",
    val fishProgressNoSession: String = "No active or recent fishing session recorded yet.",
    val fishSummaryTitle: String = "Today's Fishing Summary",
    val fishSummaryNoData: String = "No fishing records found for today (06:00 game day).",
    val fishFieldMode: String = "Mode",
    val fishFieldSessionStatus: String = "Session",
    val fishFieldElapsed: String = "Elapsed",
    val fishFieldCastsCatches: String = "Casts / Catches",
    val fishFieldRateSpeed: String = "Catch Rate / Speed",
    val fishFieldRarity: String = "Rarity",
    val fishFieldRareSpecies: String = "Rare Catches",
    val fishFieldStopReason: String = "Stop Reason",
    val fishFieldTotalSessions: String = "Sessions & Time",
    val fishFieldProfit: String = "Estimated Profit",
    val fishStatusRunning: String = "Running",
    val fishStatusCompleted: String = "Completed",
    val fishStatusStopped: String = "Stopped",
    val fishStatusInterrupted: String = "Interrupted",
    val fishStopReasonNotRecorded: String = "Not recorded",
    val fishUnidentifiedNoticeFmt: String = "Recorded %1\$d unidentified catches; fish names and rare catch list are incomplete.",
    val fishModeCoastal: String = "Coastal Patrol",
    val fishModeRiver: String = "River",
    val fishModeBazaarBridge: String = "Bazaar Bridge",
    val fishModePond: String = "Inland Pond",
    val fishModeSixPond: String = "Six-Pond",
    val fishModeSpot: String = "Fixed Spot",
    val fishModeAssist: String = "Auto Reel Assist",
    val fishRarityGoldShort: String = "Gold",
    val fishRarityPurpleShort: String = "Purple",
    val fishRarityNormalShort: String = "Normal",
    val fishRarityRadiantShort: String = "Radiant",
    val fishProfitDirectFmt: String = "Direct ~%1\$d coins",
    val fishProfitSoupFmt: String = "Fish Soup ~%1\$d coins (%2\$d pots)",
    val fishSessionCountFmt: String = "%1\$d sessions",
    val fishCastsCatchesFmt: String = "%1\$d casts \u00B7 %2\$d catches",
    val fishRateSpeedFmt: String = "%1\$s%% \u00B7 est. %2\$s/h",
    val menuCmdProfiles: String = "/profiles - List all profiles and task counts",
    val menuCmdFlow: String = "/flow [N] - Inspect tasks in active or #N profile",
    val menuCmdSwitch: String = "/switch <N> - Switch the active profile",
    val menuCmdToggle: String = "/enable|/disable <taskN> [flowN] - Toggle a task",
    val menuCmdMove: String = "/move <from> <to> - Reorder a task in the flow",
    val menuCmdRunSingle: String = "/run <taskN> - Run a single task from the active flow",
    val btnFlow: String = "Task Flow",
    val cmdDataFlow: String = "/flow",
    val cmdDataProfiles: String = "/profiles",
    val profilesTitle: String = "Profiles",
    val profilesActiveTag: String = "Active",
    val profilesTaskCountFmt: String = "%1\$d/%2\$d enabled",
    val flowTitleFmt: String = "Task Flow \u00B7 %1\$s",
    val flowTaskEnabled: String = "On",
    val flowTaskDisabled: String = "Off",
    val flowEmpty: String = "No tasks configured in this profile.",
    val flowHint: String = "Use /enable <N>, /disable <N>, /move <from> <to>, /run <N>",
    val ctrlFlowUpdatedTitle: String = "Task Flow Updated",
    val ctrlSwitchOkFmt: String = "Switched active profile to #%1\$d %2\$s.",
    val ctrlTaskEnabledFmt: String = "Enabled #%2\$d %3\$s in %1\$s.",
    val ctrlTaskDisabledFmt: String = "Disabled #%2\$d %3\$s in %1\$s.",
    val ctrlTaskMovedFmt: String = "Moved %2\$s in %1\$s from #%3\$d to #%4\$d.",
    val ctrlSingleStartedFmt: String = "Started single task #%2\$d %3\$s in %1\$s.",
    val ctrlInvalidTaskIndexFmt: String = "Task index %1\$d is out of range (total %2\$d). Send /flow to check.",
    val ctrlNoTasksInProfileFmt: String = "Profile %1\$s has no tasks.",
    val ctrlBusyCannotModifyFmt: String = "%1\$s is currently running. Send /stop before editing the task flow.",
    val ctrlInvalidFlowArgFmt: String = "Invalid arguments (%1\$s). Send /menu to view command usage.",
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

    fun formatBattery(battery: NotificationReport.DeviceBattery): String {
        val pct = battery.percent.coerceIn(0, 100)
        return if (battery.charging == true) "$pct% ($statusBatteryCharging)" else "$pct%"
    }

    fun formatBottleneckItem(
        opName: String,
        exclMsText: String,
        count: Long,
        avgMsText: String,
        p95MsText: String,
    ): String = localizedRenderer?.invoke(
        uiTextOf(R.string.bot_status_bottleneck_item_fmt, opName, exclMsText, count.toInt(), avgMsText, p95MsText),
    ) ?: safeFmt(statusBottleneckItemFmt, opName, exclMsText, count, avgMsText, p95MsText)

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

    fun formatFishingStopReason(rawReason: String): String =
        BotStatusProvider.resolveFishingInterruptReason(rawReason, localizedRenderer)

    fun formatBtnStart(index: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_btn_start_fmt, index),
    ) ?: safeFmt(btnStartFmt, index)

    fun formatBtnStop(index: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_btn_stop_fmt, index),
    ) ?: safeFmt(btnStopFmt, index)

    fun formatCtrlStartStarted(profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_start_started_fmt, profileName),
    ) ?: safeFmt(ctrlStartStartedFmt, profileName)

    fun formatCtrlStartAlreadyRunning(profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_start_already_running_fmt, profileName),
    ) ?: safeFmt(ctrlStartAlreadyRunningFmt, profileName)

    fun formatCtrlStartInvalidIndex(requested: Int, total: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_start_invalid_index_fmt, requested, total),
    ) ?: safeFmt(ctrlStartInvalidIndexFmt, requested, total)

    fun formatCtrlStartInvalidArg(rawArg: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_start_invalid_arg_fmt, rawArg),
    ) ?: safeFmt(ctrlStartInvalidArgFmt, rawArg)

    fun formatCtrlStartRejected(reason: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_start_rejected_fmt, reason),
    ) ?: safeFmt(ctrlStartRejectedFmt, reason)

    fun formatCtrlStopSent(profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_stop_sent_fmt, profileName),
    ) ?: safeFmt(ctrlStopSentFmt, profileName)

    fun formatFishUnidentifiedNotice(count: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_fish_unidentified_notice_fmt, count),
    ) ?: safeFmt(fishUnidentifiedNoticeFmt, count)

    fun formatFishProfitDirect(coins: Long): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_fish_profit_direct_fmt, coins),
    ) ?: safeFmt(fishProfitDirectFmt, coins)

    fun formatFishProfitSoup(coins: Long, pots: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_fish_profit_soup_fmt, coins, pots),
    ) ?: safeFmt(fishProfitSoupFmt, coins, pots)

    fun formatFishSessionCount(sessions: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_fish_session_count_fmt, sessions),
    ) ?: safeFmt(fishSessionCountFmt, sessions)

    fun formatFishCastsCatches(casts: Int, catches: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_fish_casts_catches_fmt, casts, catches),
    ) ?: safeFmt(fishCastsCatchesFmt, casts, catches)

    fun formatFishRateSpeed(rateText: String, speedText: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_fish_rate_speed_fmt, rateText, speedText),
    ) ?: safeFmt(fishRateSpeedFmt, rateText, speedText)

    fun formatProfilesTaskCount(enabled: Int, total: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_profiles_task_count_fmt, enabled, total),
    ) ?: safeFmt(profilesTaskCountFmt, enabled, total)

    fun formatFlowTitle(profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_flow_title_fmt, profileName),
    ) ?: safeFmt(flowTitleFmt, profileName)

    fun formatCtrlSwitchOk(index: Int, profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_switch_ok_fmt, index, profileName),
    ) ?: safeFmt(ctrlSwitchOkFmt, index, profileName)

    fun formatCtrlTaskToggled(profileName: String, index: Int, taskName: String, enabled: Boolean): String =
        if (enabled) {
            localizedRenderer?.invoke(
                uiTextOf(R.string.qqbot_ctrl_task_enabled_fmt, profileName, index, taskName),
            ) ?: safeFmt(ctrlTaskEnabledFmt, profileName, index, taskName)
        } else {
            localizedRenderer?.invoke(
                uiTextOf(R.string.qqbot_ctrl_task_disabled_fmt, profileName, index, taskName),
            ) ?: safeFmt(ctrlTaskDisabledFmt, profileName, index, taskName)
        }

    fun formatCtrlTaskMoved(profileName: String, taskName: String, fromIndex: Int, toIndex: Int): String =
        localizedRenderer?.invoke(
            uiTextOf(R.string.qqbot_ctrl_task_moved_fmt, profileName, taskName, fromIndex, toIndex),
        ) ?: safeFmt(ctrlTaskMovedFmt, profileName, taskName, fromIndex, toIndex)

    fun formatCtrlSingleStarted(profileName: String, index: Int, taskName: String): String =
        localizedRenderer?.invoke(
            uiTextOf(R.string.qqbot_ctrl_single_started_fmt, profileName, index, taskName),
        ) ?: safeFmt(ctrlSingleStartedFmt, profileName, index, taskName)

    fun formatCtrlInvalidTaskIndex(requested: Int, total: Int): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_invalid_task_index_fmt, requested, total),
    ) ?: safeFmt(ctrlInvalidTaskIndexFmt, requested, total)

    fun formatCtrlNoTasksInProfile(profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_no_tasks_in_profile_fmt, profileName),
    ) ?: safeFmt(ctrlNoTasksInProfileFmt, profileName)

    fun formatCtrlBusyCannotModify(profileName: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_busy_cannot_modify_fmt, profileName),
    ) ?: safeFmt(ctrlBusyCannotModifyFmt, profileName)

    fun formatCtrlInvalidFlowArg(rawArg: String): String = localizedRenderer?.invoke(
        uiTextOf(R.string.qqbot_ctrl_invalid_flow_arg_fmt, rawArg),
    ) ?: safeFmt(ctrlInvalidFlowArgFmt, rawArg)

    private fun safeFmt(pattern: String, vararg args: Any): String =
        runCatching { String.format(Locale.US, pattern, *args) }.getOrElse { args.joinToString(" ") }

    companion object {
        fun resolve(renderText: (UiText) -> String): BotCommandLabels = BotCommandLabels(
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
            statusFieldBattery = renderText(uiTextOf(R.string.notification_report_field_battery)),
            statusBatteryCharging = renderText(uiTextOf(R.string.notification_report_label_battery_charging)),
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
            statusSectionBottlenecks = renderText(uiTextOf(R.string.bot_status_section_bottlenecks)),
            statusBottleneckLiveTag = renderText(uiTextOf(R.string.bot_status_bottleneck_live_tag)),
            statusBottleneckLastRunTag = renderText(uiTextOf(R.string.bot_status_bottleneck_last_run_tag)),
            statusSectionFishing = renderText(uiTextOf(R.string.qqbot_status_section_fishing)),
            statusFieldFishingToday = renderText(uiTextOf(R.string.qqbot_status_field_fishing_today)),
            statusFieldFishingTotal = renderText(uiTextOf(R.string.qqbot_status_field_fishing_total)),
            deniedUnboundSectionHelp = renderText(uiTextOf(R.string.qqbot_denied_unbound_section_help)),
            deniedUnboundGuide = renderText(uiTextOf(R.string.qqbot_denied_unbound_guide)),
            menuTitle = renderText(uiTextOf(R.string.qqbot_menu_title)),
            menuSubtitle = renderText(uiTextOf(R.string.qqbot_menu_subtitle)),
            menuSectionCommands = renderText(uiTextOf(R.string.qqbot_menu_section_commands)),
            menuSectionProfiles = renderText(uiTextOf(R.string.qqbot_menu_section_profiles)),
            menuCmdMenu = renderText(uiTextOf(R.string.qqbot_menu_cmd_menu)),
            menuCmdStatus = renderText(uiTextOf(R.string.qqbot_menu_cmd_status)),
            menuCmdStart = renderText(uiTextOf(R.string.qqbot_menu_cmd_start)),
            menuCmdStop = renderText(uiTextOf(R.string.qqbot_menu_cmd_stop)),
            menuCmdFishingProgress = renderText(uiTextOf(R.string.qqbot_menu_cmd_fishing_progress)),
            menuCmdFishingSummary = renderText(uiTextOf(R.string.qqbot_menu_cmd_fishing_summary)),
            menuProfileRunningTag = renderText(uiTextOf(R.string.qqbot_menu_profile_running_tag)),
            menuProfileIdleTag = renderText(uiTextOf(R.string.qqbot_menu_profile_idle_tag)),
            menuProfileEmpty = renderText(uiTextOf(R.string.qqbot_menu_profile_empty)),
            menuMoreProfilesHint = renderText(uiTextOf(R.string.qqbot_menu_more_profiles_hint)),
            btnStop = renderText(uiTextOf(R.string.qqbot_btn_stop)),
            btnStatus = renderText(uiTextOf(R.string.qqbot_btn_status)),
            btnMenu = renderText(uiTextOf(R.string.qqbot_btn_menu)),
            btnFishingProgress = renderText(uiTextOf(R.string.qqbot_btn_fishing_progress)),
            btnFishingSummary = renderText(uiTextOf(R.string.qqbot_btn_fishing_summary)),
            btnInfo = renderText(uiTextOf(R.string.qqbot_btn_info)),
            cmdDataStartPrefix = renderText(uiTextOf(R.string.qqbot_cmd_data_start_prefix)),
            cmdDataStop = renderText(uiTextOf(R.string.qqbot_cmd_data_stop)),
            cmdDataStatus = renderText(uiTextOf(R.string.qqbot_cmd_data_status)),
            cmdDataMenu = renderText(uiTextOf(R.string.qqbot_cmd_data_menu)),
            cmdDataFishingProgress = renderText(uiTextOf(R.string.qqbot_cmd_data_fishing_progress)),
            cmdDataFishingSummary = renderText(uiTextOf(R.string.qqbot_cmd_data_fishing_summary)),
            cmdDataInfo = renderText(uiTextOf(R.string.qqbot_cmd_data_info)),
            ctrlStartTitle = renderText(uiTextOf(R.string.qqbot_ctrl_start_title)),
            ctrlStartBlockedTitle = renderText(uiTextOf(R.string.qqbot_ctrl_start_blocked_title)),
            ctrlStartNoProfiles = renderText(uiTextOf(R.string.qqbot_ctrl_start_no_profiles)),
            ctrlStopTitle = renderText(uiTextOf(R.string.qqbot_ctrl_stop_title)),
            ctrlStopIdleTitle = renderText(uiTextOf(R.string.qqbot_ctrl_stop_idle_title)),
            ctrlStopIdleBody = renderText(uiTextOf(R.string.qqbot_ctrl_stop_idle_body)),
            ctrlFieldPhase = renderText(uiTextOf(R.string.qqbot_ctrl_field_phase)),
            fishProgressTitle = renderText(uiTextOf(R.string.qqbot_fish_progress_title)),
            fishProgressNoSession = renderText(uiTextOf(R.string.qqbot_fish_progress_no_session)),
            fishSummaryTitle = renderText(uiTextOf(R.string.qqbot_fish_summary_title)),
            fishSummaryNoData = renderText(uiTextOf(R.string.qqbot_fish_summary_no_data)),
            fishFieldMode = renderText(uiTextOf(R.string.qqbot_fish_field_mode)),
            fishFieldSessionStatus = renderText(uiTextOf(R.string.qqbot_fish_field_session_status)),
            fishFieldElapsed = renderText(uiTextOf(R.string.qqbot_fish_field_elapsed)),
            fishFieldCastsCatches = renderText(uiTextOf(R.string.qqbot_fish_field_casts_catches)),
            fishFieldRateSpeed = renderText(uiTextOf(R.string.qqbot_fish_field_rate_speed)),
            fishFieldRarity = renderText(uiTextOf(R.string.qqbot_fish_field_rarity)),
            fishFieldRareSpecies = renderText(uiTextOf(R.string.qqbot_fish_field_rare_species)),
            fishFieldStopReason = renderText(uiTextOf(R.string.qqbot_fish_field_stop_reason)),
            fishFieldTotalSessions = renderText(uiTextOf(R.string.qqbot_fish_field_total_sessions)),
            fishFieldProfit = renderText(uiTextOf(R.string.qqbot_fish_field_profit)),
            fishStatusRunning = renderText(uiTextOf(R.string.qqbot_fish_status_running)),
            fishStatusCompleted = renderText(uiTextOf(R.string.qqbot_fish_status_completed)),
            fishStatusStopped = renderText(uiTextOf(R.string.qqbot_fish_status_stopped)),
            fishStatusInterrupted = renderText(uiTextOf(R.string.qqbot_fish_status_interrupted)),
            fishStopReasonNotRecorded = renderText(uiTextOf(R.string.qqbot_fish_stop_reason_not_recorded)),
            fishModeCoastal = renderText(uiTextOf(R.string.qqbot_fish_mode_coastal)),
            fishModeRiver = renderText(uiTextOf(R.string.qqbot_fish_mode_river)),
            fishModeBazaarBridge = renderText(uiTextOf(R.string.qqbot_fish_mode_bazaar_bridge)),
            fishModePond = renderText(uiTextOf(R.string.qqbot_fish_mode_pond)),
            fishModeSixPond = renderText(uiTextOf(R.string.qqbot_fish_mode_six_pond)),
            fishModeSpot = renderText(uiTextOf(R.string.qqbot_fish_mode_spot)),
            fishModeAssist = renderText(uiTextOf(R.string.qqbot_fish_mode_assist)),
            fishRarityGoldShort = renderText(uiTextOf(R.string.notification_report_label_gold)),
            fishRarityPurpleShort = renderText(uiTextOf(R.string.notification_report_label_purple)),
            fishRarityNormalShort = renderText(uiTextOf(R.string.notification_report_label_normal)),
            fishRarityRadiantShort = renderText(uiTextOf(R.string.notification_report_label_radiant)),
            menuCmdProfiles = renderText(uiTextOf(R.string.qqbot_menu_cmd_profiles)),
            menuCmdFlow = renderText(uiTextOf(R.string.qqbot_menu_cmd_flow)),
            menuCmdSwitch = renderText(uiTextOf(R.string.qqbot_menu_cmd_switch)),
            menuCmdToggle = renderText(uiTextOf(R.string.qqbot_menu_cmd_toggle)),
            menuCmdMove = renderText(uiTextOf(R.string.qqbot_menu_cmd_move)),
            menuCmdRunSingle = renderText(uiTextOf(R.string.qqbot_menu_cmd_run_single)),
            btnFlow = renderText(uiTextOf(R.string.qqbot_btn_flow)),
            cmdDataFlow = renderText(uiTextOf(R.string.qqbot_cmd_data_flow)),
            cmdDataProfiles = renderText(uiTextOf(R.string.qqbot_cmd_data_profiles)),
            profilesTitle = renderText(uiTextOf(R.string.qqbot_profiles_title)),
            profilesActiveTag = renderText(uiTextOf(R.string.qqbot_profiles_active_tag)),
            flowTaskEnabled = renderText(uiTextOf(R.string.qqbot_flow_task_enabled)),
            flowTaskDisabled = renderText(uiTextOf(R.string.qqbot_flow_task_disabled)),
            flowEmpty = renderText(uiTextOf(R.string.qqbot_flow_empty)),
            flowHint = renderText(uiTextOf(R.string.qqbot_flow_hint)),
            ctrlFlowUpdatedTitle = renderText(uiTextOf(R.string.qqbot_ctrl_flow_updated_title)),
            localizedRenderer = renderText,
        )
    }
}
