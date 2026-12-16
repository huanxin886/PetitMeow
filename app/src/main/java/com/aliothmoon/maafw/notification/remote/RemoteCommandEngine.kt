package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.qqbot.C2CMessageDeduplicator
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandFormatter
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandHandler
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandLabels
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandOutcome
import com.aliothmoon.maafw.notification.qqbot.QqBotControlResult
import com.aliothmoon.maafw.notification.qqbot.QqBotFishingFormatter
import com.aliothmoon.maafw.notification.qqbot.QqBotFlowFormatter
import com.aliothmoon.maafw.notification.qqbot.QqBotInfoSnapshot
import com.aliothmoon.maafw.notification.qqbot.QqBotKeyboardBuilder
import com.aliothmoon.maafw.notification.qqbot.QqBotProfileItem
import com.aliothmoon.maafw.notification.qqbot.QqBotRemoteControlPort
import com.aliothmoon.maafw.notification.qqbot.QqBotRenderedMessage
import com.aliothmoon.maafw.notification.qqbot.QqBotStatusSnapshotProvider
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import java.time.ZoneId

enum class RemoteButtonStyle { PRIMARY, SECONDARY, DANGER }

enum class RemoteReplySeverity { INFO, SUCCESS, WARNING, ERROR }

data class RemoteActionButton(
    val id: String,
    val label: String,
    val command: String,
    val style: RemoteButtonStyle = RemoteButtonStyle.SECONDARY,
)

data class RemoteCommandRequest(
    val messageId: String,
    val senderId: String,
    val ownerId: String,
    val rawContent: String,
    val isBotSender: Boolean = false,
    val channelOnline: Boolean = true,
)

data class RemoteCommandReply(
    val outcome: QqBotCommandOutcome,
    val title: String,
    val markdown: String,
    val plainText: String,
    val telegramHtml: String,
    val severity: RemoteReplySeverity = RemoteReplySeverity.INFO,
    val actionRows: List<List<RemoteActionButton>> = emptyList(),
)

/**
 * 跨渠道统一的远程指令调度引擎（供 Telegram / Discord / KOOK 双向监听共用）。
 *
 * - 复用 `QqBotCommandHandler` 的中英别名解析、常量时间鉴权与 10 分钟去重表；
 * - 复用 `QqBotRemoteControlPort` 权威任务流启停与修改管线；
 * - 输出渠道无关的 [RemoteCommandReply]（含 Markdown / 纯文本 / Telegram HTML `<blockquote expandable>` / 通用交互按钮行），
 *   由各渠道适配器映射为平台原生最佳形态。
 */
class RemoteCommandEngine(
    private val statusSnapshotProvider: QqBotStatusSnapshotProvider,
    private val remoteControlPort: QqBotRemoteControlPort,
    private val appVersion: String,
    private val renderText: ((UiText) -> String)? = null,
    private val deduplicator: C2CMessageDeduplicator = C2CMessageDeduplicator(),
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {

    suspend fun handle(request: RemoteCommandRequest): RemoteCommandReply? {
        if (request.isBotSender) return null
        val msgId = request.messageId.trim()
        val senderId = request.senderId.trim()
        if (msgId.isEmpty() || senderId.isEmpty()) return null
        if (!deduplicator.markIfNew(msgId)) return null

        val parsed = QqBotCommandHandler.parseCommand(request.rawContent)
        val ownerId = request.ownerId.trim()
        val isBoundOwner = QqBotCommandHandler.isAuthorizedSender(ownerId, senderId)
        val labels = renderText?.let(QqBotCommandLabels::resolve) ?: QqBotCommandLabels()

        // /info (/信息) 开放绑定引导，仅返回发送者自身 ID
        if (parsed.token in QqBotCommandHandler.INFO_COMMANDS) {
            val bindingState = when {
                ownerId.isEmpty() -> QqBotInfoSnapshot.BindingState.NOT_CONFIGURED
                isBoundOwner -> QqBotInfoSnapshot.BindingState.BOUND_MATCHED
                else -> QqBotInfoSnapshot.BindingState.UNAUTHORIZED
            }
            val infoSnapshot = QqBotInfoSnapshot(
                senderOpenId = senderId,
                bindingState = bindingState,
                appVersion = appVersion,
                gatewayOnline = request.channelOnline,
                authorizedPhaseSummary = if (isBoundOwner) statusSnapshotProvider.currentPhase() else null,
            )
            val rendered = QqBotCommandFormatter.formatInfoReply(infoSnapshot, labels)
            val rows = if (isBoundOwner) {
                buildQuickActionRows(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
            } else {
                emptyList()
            }
            return toReply(
                outcome = QqBotCommandOutcome.REPLIED_INFO,
                title = labels.infoTitle,
                rendered = rendered,
                severity = if (isBoundOwner) RemoteReplySeverity.SUCCESS else RemoteReplySeverity.INFO,
                actionRows = rows,
            )
        }

        // 未绑定管理员 ID 时，礼貌提醒查看绑定帮助并附 /info 按钮，严禁泄露任何内部状态
        if (ownerId.isEmpty()) {
            val rendered = QqBotCommandFormatter.formatAccessDeniedReply(
                notConfigured = true,
                labels = labels,
            )
            return toReply(
                outcome = QqBotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED,
                title = labels.deniedTitle,
                rendered = rendered,
                severity = RemoteReplySeverity.WARNING,
                actionRows = listOf(
                    listOf(
                        RemoteActionButton(
                            id = "unbound_info",
                            label = labels.btnInfo,
                            command = labels.cmdDataInfo,
                            style = RemoteButtonStyle.PRIMARY,
                        ),
                    ),
                ),
            )
        }

        // 已绑定管理员 ID 时，对所有受保护指令执行常量时间鉴权
        if (!isBoundOwner) {
            return if (parsed.token in QqBotCommandHandler.PRIVILEGED_COMMANDS) {
                val rendered = QqBotCommandFormatter.formatAccessDeniedReply(
                    notConfigured = false,
                    labels = labels,
                )
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED,
                    title = labels.deniedTitle,
                    rendered = rendered,
                    severity = RemoteReplySeverity.ERROR,
                    actionRows = emptyList(),
                )
            } else {
                null
            }
        }

        val runningNow = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING

        return when (parsed.token) {
            in QqBotCommandHandler.STATUS_COMMANDS -> {
                val snapshot = statusSnapshotProvider.capture()
                val rendered = QqBotCommandFormatter.formatStatusReply(snapshot, labels, zoneId)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_STATUS,
                    title = labels.statusTitlePrefix,
                    rendered = rendered,
                    severity = RemoteReplySeverity.INFO,
                    actionRows = buildQuickActionRows(snapshot.phase == SessionLifecyclePhase.RUNNING, labels),
                    expandableHtmlTail = snapshot.tasks.size > 4,
                )
            }

            in QqBotCommandHandler.MENU_COMMANDS -> {
                val profiles = remoteControlPort.listProfiles()
                val rendered = QqBotCommandFormatter.formatMenuReply(profiles, labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_MENU,
                    title = labels.menuTitle,
                    rendered = rendered,
                    severity = RemoteReplySeverity.INFO,
                    actionRows = buildMenuActionRows(profiles, labels),
                    expandableHtmlTail = true,
                )
            }

            in QqBotCommandHandler.PROFILES_COMMANDS -> {
                val profiles = remoteControlPort.listProfiles()
                val rendered = QqBotFlowFormatter.formatProfilesReply(profiles, labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_PROFILES,
                    title = labels.profilesTitle,
                    rendered = rendered,
                    severity = RemoteReplySeverity.INFO,
                    actionRows = buildMenuActionRows(profiles, labels),
                )
            }

            in QqBotCommandHandler.FLOW_COMMANDS -> {
                val arg = parsed.arg
                val flow = if (arg.isEmpty()) {
                    remoteControlPort.inspectProfileTasks(null)
                } else {
                    val idx = arg.toIntOrNull()
                    if (idx == null) {
                        val rendered = QqBotFlowFormatter.formatInvalidFlowArgReply(arg, labels)
                        return toReply(
                            outcome = QqBotCommandOutcome.REPLIED_FLOW,
                            title = labels.ctrlStartBlockedTitle,
                            rendered = rendered,
                            severity = RemoteReplySeverity.WARNING,
                            actionRows = buildQuickActionRows(runningNow, labels),
                        )
                    }
                    remoteControlPort.inspectProfileTasks(idx)
                }
                val rendered = QqBotFlowFormatter.formatFlowReply(flow, labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_FLOW,
                    title = flow?.let { labels.formatFlowTitle(it.profileName) } ?: labels.ctrlStartBlockedTitle,
                    rendered = rendered,
                    severity = if (flow != null) RemoteReplySeverity.INFO else RemoteReplySeverity.WARNING,
                    actionRows = buildQuickActionRows(flow?.isRunning ?: runningNow, labels),
                    expandableHtmlTail = (flow?.tasks?.size ?: 0) > 6,
                )
            }

            in QqBotCommandHandler.SWITCH_PROFILE_COMMANDS -> {
                val idx = parsed.arg.toIntOrNull()
                if (idx == null) {
                    val rendered = QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_SWITCH_PROFILE,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = RemoteReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                } else {
                    val result = remoteControlPort.switchActiveProfile(idx)
                    val rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_SWITCH_PROFILE,
                        title = labels.ctrlFlowUpdatedTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                }
            }

            in QqBotCommandHandler.ENABLE_TASK_COMMANDS, in QqBotCommandHandler.DISABLE_TASK_COMMANDS -> {
                val enable = parsed.token in QqBotCommandHandler.ENABLE_TASK_COMMANDS
                val nums = QqBotCommandHandler.parseIntArgs(parsed.arg)
                if (nums == null || nums.isEmpty()) {
                    val rendered = QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_TOGGLE_TASK,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = RemoteReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                } else {
                    val result = remoteControlPort.setTaskEnabled(nums[0], enable, nums.getOrNull(1))
                    val rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_TOGGLE_TASK,
                        title = labels.ctrlFlowUpdatedTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                }
            }

            in QqBotCommandHandler.MOVE_TASK_COMMANDS -> {
                val nums = QqBotCommandHandler.parseIntArgs(parsed.arg)
                if (nums == null || nums.size < 2) {
                    val rendered = QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_MOVE_TASK,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = RemoteReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                } else {
                    val result = remoteControlPort.moveTask(nums[0], nums[1], nums.getOrNull(2))
                    val rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_MOVE_TASK,
                        title = labels.ctrlFlowUpdatedTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                }
            }

            in QqBotCommandHandler.RUN_SINGLE_COMMANDS -> {
                val nums = QqBotCommandHandler.parseIntArgs(parsed.arg)
                if (nums == null || nums.isEmpty()) {
                    val rendered = QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_RUN_SINGLE,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = RemoteReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                    )
                } else {
                    val result = remoteControlPort.runSingleTask(nums[0], nums.getOrNull(1))
                    val rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    val isBusyNow = result is QqBotControlResult.SingleTaskStarted ||
                        result is QqBotControlResult.AlreadyRunning
                    toReply(
                        outcome = QqBotCommandOutcome.REPLIED_RUN_SINGLE,
                        title = labels.ctrlStartTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(isBusyNow, labels),
                    )
                }
            }

            in QqBotCommandHandler.START_COMMANDS -> {
                val arg = parsed.arg
                val result: QqBotControlResult?
                val rendered: QqBotRenderedMessage
                if (arg.isEmpty()) {
                    result = remoteControlPort.startProfile(null)
                    rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                } else {
                    val idx = arg.toIntOrNull()
                    if (idx == null) {
                        result = null
                        rendered = QqBotCommandFormatter.formatInvalidStartArgReply(arg, labels)
                    } else {
                        result = remoteControlPort.startProfile(idx)
                        rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    }
                }
                val isBusyNow = result is QqBotControlResult.Started || result is QqBotControlResult.AlreadyRunning
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_START,
                    title = labels.ctrlStartTitle,
                    rendered = rendered,
                    severity = result?.let(::severityForControl) ?: RemoteReplySeverity.WARNING,
                    actionRows = buildQuickActionRows(isBusyNow, labels),
                )
            }

            in QqBotCommandHandler.STOP_COMMANDS -> {
                val result = remoteControlPort.stopCurrentRun()
                val rendered = QqBotCommandFormatter.formatStopResultReply(result, labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_STOP,
                    title = labels.ctrlStopTitle,
                    rendered = rendered,
                    severity = if (result is QqBotControlResult.Stopped) RemoteReplySeverity.SUCCESS else RemoteReplySeverity.INFO,
                    actionRows = buildQuickActionRows(false, labels),
                )
            }

            in QqBotCommandHandler.FISHING_PROGRESS_COMMANDS -> {
                val snapshot = statusSnapshotProvider.captureFishingProgress(renderText)
                val rendered = QqBotFishingFormatter.formatFishingProgressReply(snapshot, labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_FISHING_PROGRESS,
                    title = labels.fishProgressTitle,
                    rendered = rendered,
                    severity = RemoteReplySeverity.INFO,
                    actionRows = buildQuickActionRows(snapshot?.isRunning == true, labels),
                )
            }

            in QqBotCommandHandler.FISHING_SUMMARY_COMMANDS -> {
                val snapshot = statusSnapshotProvider.captureFishingSummary()
                val rendered = QqBotFishingFormatter.formatFishingSummaryReply(snapshot, labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_FISHING_SUMMARY,
                    title = labels.fishSummaryTitle,
                    rendered = rendered,
                    severity = RemoteReplySeverity.INFO,
                    actionRows = buildQuickActionRows(runningNow, labels),
                )
            }

            else -> {
                val rendered = QqBotCommandFormatter.formatHelpReply(labels)
                toReply(
                    outcome = QqBotCommandOutcome.REPLIED_HELP,
                    title = labels.helpTitle,
                    rendered = rendered,
                    severity = RemoteReplySeverity.INFO,
                    actionRows = buildQuickActionRows(runningNow, labels),
                )
            }
        }
    }

    private fun severityForControl(result: QqBotControlResult): RemoteReplySeverity = when (result) {
        is QqBotControlResult.Started,
        is QqBotControlResult.SingleTaskStarted,
        is QqBotControlResult.Stopped,
        is QqBotControlResult.ProfileSwitched,
        is QqBotControlResult.TaskToggled,
        is QqBotControlResult.TaskMoved,
        -> RemoteReplySeverity.SUCCESS

        is QqBotControlResult.AlreadyRunning,
        is QqBotControlResult.BusyCannotModify,
        is QqBotControlResult.InvalidIndex,
        is QqBotControlResult.InvalidTaskIndex,
        QqBotControlResult.NoProfiles,
        is QqBotControlResult.NoTasks,
        QqBotControlResult.NotRunning,
        -> RemoteReplySeverity.WARNING

        is QqBotControlResult.Rejected -> RemoteReplySeverity.ERROR
    }

    private fun buildMenuActionRows(
        profiles: List<QqBotProfileItem>,
        labels: QqBotCommandLabels,
    ): List<List<RemoteActionButton>> {
        val rows = mutableListOf<List<RemoteActionButton>>()
        val startRow = profiles.take(QqBotKeyboardBuilder.MENU_MAX_PROFILE_BUTTONS).map { p ->
            RemoteActionButton(
                id = "menu_start_${p.oneBasedIndex}",
                label = labels.formatBtnStart(p.oneBasedIndex),
                command = "${labels.cmdDataStartPrefix} ${p.oneBasedIndex}",
                style = if (p.isRunning) RemoteButtonStyle.SECONDARY else RemoteButtonStyle.PRIMARY,
            )
        }
        if (startRow.isNotEmpty()) rows += startRow
        rows += listOf(
            RemoteActionButton("menu_stop", labels.btnStop, labels.cmdDataStop, RemoteButtonStyle.DANGER),
            RemoteActionButton("menu_status", labels.btnStatus, labels.cmdDataStatus, RemoteButtonStyle.PRIMARY),
            RemoteActionButton("menu_flow", labels.btnFlow, labels.cmdDataFlow, RemoteButtonStyle.SECONDARY),
        )
        rows += listOf(
            RemoteActionButton("menu_fish_prog", labels.btnFishingProgress, labels.cmdDataFishingProgress),
            RemoteActionButton("menu_fish_sum", labels.btnFishingSummary, labels.cmdDataFishingSummary),
            RemoteActionButton("menu_refresh", labels.btnMenu, labels.cmdDataMenu),
        )
        return rows
    }

    private fun buildQuickActionRows(
        isRunning: Boolean,
        labels: QqBotCommandLabels,
    ): List<List<RemoteActionButton>> {
        val row = buildList {
            if (isRunning) {
                add(RemoteActionButton("quick_stop", labels.btnStop, labels.cmdDataStop, RemoteButtonStyle.DANGER))
            }
            add(RemoteActionButton("quick_status", labels.btnStatus, labels.cmdDataStatus, RemoteButtonStyle.PRIMARY))
            add(RemoteActionButton("quick_flow", labels.btnFlow, labels.cmdDataFlow, RemoteButtonStyle.SECONDARY))
            add(RemoteActionButton("quick_fish", labels.btnFishingProgress, labels.cmdDataFishingProgress))
            add(RemoteActionButton("quick_menu", labels.btnMenu, labels.cmdDataMenu))
        }
        return listOf(row)
    }

    private fun toReply(
        outcome: QqBotCommandOutcome,
        title: String,
        rendered: QqBotRenderedMessage,
        severity: RemoteReplySeverity,
        actionRows: List<List<RemoteActionButton>>,
        expandableHtmlTail: Boolean = false,
    ): RemoteCommandReply {
        val html = plainToTelegramHtml(
            title = title,
            plainText = rendered.plainText,
            expandableTail = expandableHtmlTail,
        )
        return RemoteCommandReply(
            outcome = outcome,
            title = title,
            markdown = rendered.markdown,
            plainText = rendered.plainText,
            telegramHtml = html,
            severity = severity,
            actionRows = actionRows,
        )
    }

    companion object {
        private const val TELEGRAM_HTML_LIMIT = 3_900

        /**
         * 将结构化纯文本安全转换为 Telegram HTML；当 [expandableTail] 为 true 且正文较长时，
         * 将后半段详情折叠进 `<blockquote expandable>`，避免长列表刷屏。
         */
        fun plainToTelegramHtml(
            title: String,
            plainText: String,
            expandableTail: Boolean = false,
        ): String {
            val e = NotificationTextSanitizer::escapeTelegramHtml
            val lines = plainText.lines()
            if (lines.size <= 1) {
                return "<b>${e(title)}</b>\n${e(plainText)}".take(TELEGRAM_HTML_LIMIT)
            }
            val headLines = if (expandableTail && lines.size > 8) lines.take(5) else lines
            val tailLines = if (expandableTail && lines.size > 8) lines.drop(5) else emptyList()
            val html = buildString {
                headLines.forEachIndexed { idx, line ->
                    if (idx == 0) {
                        append("<b>").append(e(line)).append("</b>")
                    } else {
                        append('\n').append(e(line))
                    }
                }
                if (tailLines.isNotEmpty()) {
                    append("\n<blockquote expandable>")
                    append(tailLines.joinToString("\n") { e(it) })
                    append("</blockquote>")
                }
            }
            return if (html.length <= TELEGRAM_HTML_LIMIT) {
                html
            } else {
                "<b>${e(title)}</b>\n${e(NotificationTextSanitizer.safeTruncateChars(plainText, TELEGRAM_HTML_LIMIT - title.length - 20))}"
            }
        }
    }
}
