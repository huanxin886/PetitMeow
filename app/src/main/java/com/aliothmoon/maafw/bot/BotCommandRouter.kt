package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import timber.log.Timber
import java.time.ZoneId
import java.util.Locale

enum class BotButtonStyle { PRIMARY, SECONDARY, DANGER }

enum class BotReplySeverity { INFO, SUCCESS, WARNING, ERROR }

data class BotActionButton(
    val id: String,
    val label: String,
    val command: String,
    val style: BotButtonStyle = BotButtonStyle.SECONDARY,
)

/** 渠道无关的快捷键盘意图提示，供 QQ Inline Keyboard 等平台薄适配器直接转换。 */
sealed interface BotKeyboardHint {
    data object None : BotKeyboardHint
    data object UnboundHelp : BotKeyboardHint
    data class QuickActions(val isRunning: Boolean) : BotKeyboardHint
    data class Menu(val profiles: List<BotProfileItem>) : BotKeyboardHint
}

/** 统一跨平台指令处理结果枚举（含 `countsAsHandledCommand` 语义标识，杜绝漏计）。 */
enum class BotCommandOutcome(val countsAsHandledCommand: Boolean) {
    IGNORED_BOT(false),
    IGNORED_DUPLICATE(false),
    IGNORED_EMPTY(false),
    IGNORED_UNKNOWN_UNAUTH(false),
    REPLIED_INFO(true),
    REPLIED_STATUS(true),
    REPLIED_MENU(true),
    REPLIED_PROFILES(true),
    REPLIED_FLOW(true),
    REPLIED_SWITCH_PROFILE(true),
    REPLIED_TOGGLE_TASK(true),
    REPLIED_MOVE_TASK(true),
    REPLIED_RUN_SINGLE(true),
    REPLIED_START(true),
    REPLIED_STOP(true),
    REPLIED_FISHING_PROGRESS(true),
    REPLIED_FISHING_SUMMARY(true),
    REPLIED_DENIED_NOT_CONFIGURED(false),
    REPLIED_DENIED_UNAUTHORIZED(false),
    REPLIED_HELP(true),
}

/** 归一化后的指令词与可选参数。 */
data class ParsedBotCommand(
    val token: String,
    val arg: String = "",
)

/** 渠道无关的入站指令请求。 */
data class BotCommandRequest(
    val messageId: String,
    val senderId: String,
    val ownerId: String,
    val rawContent: String,
    val isBotSender: Boolean = false,
    val channelOnline: Boolean = true,
    /** 来源平台标识（用于跨平台去重命名空间隔离，防止 QQ/WeChat 裸 ID 碰撞）。 */
    val platformId: String = "",
)

/** 渠道无关的指令渲染回复（Markdown / 纯文本 / Telegram HTML / 交互按钮 / 键盘意图）。 */
data class BotCommandReply(
    val outcome: BotCommandOutcome,
    val title: String,
    val markdown: String,
    val plainText: String,
    val telegramHtml: String,
    val severity: BotReplySeverity = BotReplySeverity.INFO,
    val actionRows: List<List<BotActionButton>> = emptyList(),
    val keyboardHint: BotKeyboardHint = BotKeyboardHint.None,
    val labels: BotCommandLabels = BotCommandLabels(),
)

/** 完整路由结果：始终携带明确的 [outcome]，仅在需要向平台回复时携带非空 [reply]。 */
data class BotRouteResult(
    val outcome: BotCommandOutcome,
    val reply: BotCommandReply? = null,
)

/**
 * 全平台唯一的远程指令解析、恒定时间鉴权、10 分钟去重与分发核心（QQ / WeChat / Telegram / Discord / KOOK 共用）。
 *
 * 彻底合并历史平行的 `QqBotCommandHandler` 与 `RemoteCommandEngine`：
 * - 各平台仅保留薄适配器层对接平台收发与原生键盘/被动回复包装；
 * - 鉴权铁律统一：过滤 bot -> 判空 -> 10 分钟 LRU 去重 -> `/info` 仅回脱敏身份 -> 未绑定仅导绑零泄露 ->
 *   已绑定使用 [constantTimeEquals] 校验并按指令路由至 [BotStatusProvider] 与 [BotControlPort]。
 */
class BotCommandRouter(
    private val statusProvider: BotStatusProvider,
    private val controlPort: BotControlPort = NoOpBotControlPort,
    private val appVersion: String,
    private val renderText: ((UiText) -> String)? = null,
    private val deduplicator: BotMessageDeduplicator = BotMessageDeduplicator(),
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val authorizeControl: (suspend (BotCommandRequest) -> Boolean)? = null,
) {
    /** 路由入站指令并返回完整 [BotRouteResult]（含终态枚举与可选平台回复载荷）。 */
    suspend fun route(request: BotCommandRequest): BotRouteResult {
        if (request.isBotSender) return BotRouteResult(BotCommandOutcome.IGNORED_BOT)

        val msgId = request.messageId.trim()
        val senderId = request.senderId.trim()
        if (senderId.isEmpty() || (msgId.isEmpty() && request.rawContent.isBlank())) {
            return BotRouteResult(BotCommandOutcome.IGNORED_EMPTY)
        }

        val parsed = parseCommand(request.rawContent)
        val dedupKey = if (msgId.isNotEmpty()) {
            if (request.platformId.isNotBlank()) "${request.platformId.trim()}:$msgId" else msgId
        } else {
            val canonicalCmd = if (parsed.arg.isEmpty()) parsed.token else "${parsed.token} ${parsed.arg}"
            deduplicator.buildFallbackKey(
                platformId = request.platformId,
                senderId = senderId,
                normalizedContent = canonicalCmd.ifBlank { request.rawContent.trim() },
            )
        }
        if (!deduplicator.claim(dedupKey)) {
            Timber.d("BotCommandRouter: duplicate event dropped (id=%s)", dedupKey.take(20))
            return BotRouteResult(BotCommandOutcome.IGNORED_DUPLICATE)
        }
        return try {
            val result = routeClaimed(request, senderId, parsed)
            deduplicator.commit(dedupKey)
            result
        } catch (t: Throwable) {
            deduplicator.release(dedupKey)
            throw t
        }
    }

    private suspend fun routeClaimed(
        request: BotCommandRequest,
        senderId: String,
        parsed: ParsedBotCommand,
    ): BotRouteResult {
        val ownerId = request.ownerId.trim()
        val hasConfiguredOwner = parseOwnerAllowlist(ownerId).isNotEmpty()
        val isBoundOwner = isAuthorizedSender(ownerId, senderId)
        val labels = renderText?.let(BotCommandLabels::resolve) ?: BotCommandLabels()

        // /info (/信息) 开放绑定引导，仅返回发送者自身 ID，绝不向未授权账号泄露任何运行状态
        if (parsed.token in INFO_COMMANDS) {
            val bindingState = when {
                !hasConfiguredOwner -> BotInfoSnapshot.BindingState.NOT_CONFIGURED
                isBoundOwner -> BotInfoSnapshot.BindingState.BOUND_MATCHED
                else -> BotInfoSnapshot.BindingState.UNAUTHORIZED
            }
            val currentPhase = if (isBoundOwner) statusProvider.currentPhase() else null
            val infoSnapshot = BotInfoSnapshot(
                senderOpenId = senderId,
                bindingState = bindingState,
                appVersion = appVersion,
                gatewayOnline = request.channelOnline,
                authorizedPhaseSummary = currentPhase,
            )
            val rendered = BotCommandFormatter.formatInfoReply(infoSnapshot, labels)
            val isRunning = currentPhase == SessionLifecyclePhase.RUNNING
            val rows = if (isBoundOwner) buildQuickActionRows(isRunning, labels) else emptyList()
            val keyboardHint = if (isBoundOwner) BotKeyboardHint.QuickActions(isRunning) else BotKeyboardHint.None
            return replied(
                outcome = BotCommandOutcome.REPLIED_INFO,
                title = labels.infoTitle,
                rendered = rendered,
                severity = if (isBoundOwner) BotReplySeverity.SUCCESS else BotReplySeverity.INFO,
                actionRows = rows,
                keyboardHint = keyboardHint,
                labels = labels,
            )
        }

        // 未绑定管理员 ID 时，任何消息均礼貌提醒查看绑定帮助并附 /info 按钮，严禁泄露内部状态
        if (!hasConfiguredOwner) {
            val rendered = BotCommandFormatter.formatAccessDeniedReply(notConfigured = true, labels = labels)
            return replied(
                outcome = BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED,
                title = labels.deniedTitle,
                rendered = rendered,
                severity = BotReplySeverity.WARNING,
                actionRows = listOf(
                    listOf(
                        BotActionButton(
                            id = "unbound_info",
                            label = labels.btnInfo,
                            command = labels.cmdDataInfo,
                            style = BotButtonStyle.PRIMARY,
                        ),
                    ),
                ),
                keyboardHint = BotKeyboardHint.UnboundHelp,
                labels = labels,
            )
        }

        // 已绑定管理员 ID 时，对所有受保护指令执行恒定时间鉴权
        if (!isBoundOwner) {
            return if (parsed.token in PRIVILEGED_COMMANDS) {
                Timber.w(
                    "BotCommandRouter: unauthorized command rejected (cmd=%s, senderPrefix=%s)",
                    parsed.token,
                    senderId.take(6),
                )
                val rendered = BotCommandFormatter.formatAccessDeniedReply(notConfigured = false, labels = labels)
                replied(
                    outcome = BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED,
                    title = labels.deniedTitle,
                    rendered = rendered,
                    severity = BotReplySeverity.ERROR,
                    actionRows = emptyList(),
                    keyboardHint = BotKeyboardHint.None,
                    labels = labels,
                )
            } else {
                BotRouteResult(BotCommandOutcome.IGNORED_UNKNOWN_UNAUTH)
            }
        }

        return dispatchAuthorizedCommand(request, parsed, labels)
    }

    /** 便捷入口：直接返回需投递的 [BotCommandReply]；无需回复时返回 `null`。 */
    suspend fun handle(request: BotCommandRequest): BotCommandReply? = route(request).reply

    private suspend fun dispatchAuthorizedCommand(
        request: BotCommandRequest,
        parsed: ParsedBotCommand,
        labels: BotCommandLabels,
    ): BotRouteResult {
        val runningNow = statusProvider.currentPhase() == SessionLifecyclePhase.RUNNING

        return when (parsed.token) {
            in STATUS_COMMANDS -> {
                val snapshot = statusProvider.capture()
                val rendered = BotCommandFormatter.formatStatusReply(snapshot, labels, zoneId)
                val isRunning = snapshot.phase == SessionLifecyclePhase.RUNNING
                replied(
                    outcome = BotCommandOutcome.REPLIED_STATUS,
                    title = labels.statusTitlePrefix,
                    rendered = rendered,
                    severity = BotReplySeverity.INFO,
                    actionRows = buildQuickActionRows(isRunning, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(isRunning),
                    labels = labels,
                    expandableHtmlTail = snapshot.tasks.size > 4,
                )
            }

            in MENU_COMMANDS -> {
                val profiles = controlPort.listProfiles()
                val rendered = BotCommandFormatter.formatMenuReply(profiles, labels)
                replied(
                    outcome = BotCommandOutcome.REPLIED_MENU,
                    title = labels.menuTitle,
                    rendered = rendered,
                    severity = BotReplySeverity.INFO,
                    actionRows = buildMenuActionRows(profiles, labels),
                    keyboardHint = BotKeyboardHint.Menu(profiles),
                    labels = labels,
                    expandableHtmlTail = true,
                )
            }

            in PROFILES_COMMANDS -> {
                val profiles = controlPort.listProfiles()
                val rendered = BotFlowFormatter.formatProfilesReply(profiles, labels)
                replied(
                    outcome = BotCommandOutcome.REPLIED_PROFILES,
                    title = labels.profilesTitle,
                    rendered = rendered,
                    severity = BotReplySeverity.INFO,
                    actionRows = buildMenuActionRows(profiles, labels),
                    keyboardHint = BotKeyboardHint.Menu(profiles),
                    labels = labels,
                )
            }

            in FLOW_COMMANDS -> {
                val arg = parsed.arg
                val flow = if (arg.isEmpty()) {
                    controlPort.inspectProfileTasks(null)
                } else {
                    val idx = arg.toIntOrNull()
                    if (idx == null) {
                        val rendered = BotFlowFormatter.formatInvalidFlowArgReply(arg, labels)
                        return replied(
                            outcome = BotCommandOutcome.REPLIED_FLOW,
                            title = labels.ctrlStartBlockedTitle,
                            rendered = rendered,
                            severity = BotReplySeverity.WARNING,
                            actionRows = buildQuickActionRows(runningNow, labels),
                            keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                            labels = labels,
                        )
                    }
                    controlPort.inspectProfileTasks(idx)
                }
                val rendered = BotFlowFormatter.formatFlowReply(flow, labels)
                val isRunning = flow?.isRunning ?: runningNow
                replied(
                    outcome = BotCommandOutcome.REPLIED_FLOW,
                    title = flow?.let { labels.formatFlowTitle(it.profileName) } ?: labels.ctrlStartBlockedTitle,
                    rendered = rendered,
                    severity = if (flow != null) BotReplySeverity.INFO else BotReplySeverity.WARNING,
                    actionRows = buildQuickActionRows(isRunning, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(isRunning),
                    labels = labels,
                    expandableHtmlTail = (flow?.tasks?.size ?: 0) > 6,
                )
            }

            in SWITCH_PROFILE_COMMANDS -> {
                val idx = parsed.arg.toIntOrNull()
                if (idx == null) {
                    val rendered = BotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_SWITCH_PROFILE,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = BotReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                } else {
                    val result = controlPort.switchActiveProfile(idx)
                    val rendered = BotCommandFormatter.formatStartResultReply(result, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_SWITCH_PROFILE,
                        title = labels.ctrlFlowUpdatedTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                }
            }

            in ENABLE_TASK_COMMANDS, in DISABLE_TASK_COMMANDS -> {
                val enable = parsed.token in ENABLE_TASK_COMMANDS
                val nums = parseIntArgs(parsed.arg)
                if (nums == null || nums.isEmpty()) {
                    val rendered = BotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_TOGGLE_TASK,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = BotReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                } else {
                    val result = controlPort.setTaskEnabled(nums[0], enable, nums.getOrNull(1))
                    val rendered = BotCommandFormatter.formatStartResultReply(result, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_TOGGLE_TASK,
                        title = labels.ctrlFlowUpdatedTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                }
            }

            in MOVE_TASK_COMMANDS -> {
                val nums = parseIntArgs(parsed.arg)
                if (nums == null || nums.size < 2) {
                    val rendered = BotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_MOVE_TASK,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = BotReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                } else {
                    val result = controlPort.moveTask(nums[0], nums[1], nums.getOrNull(2))
                    val rendered = BotCommandFormatter.formatStartResultReply(result, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_MOVE_TASK,
                        title = labels.ctrlFlowUpdatedTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                }
            }

            in RUN_SINGLE_COMMANDS -> {
                val nums = parseIntArgs(parsed.arg)
                if (nums == null || nums.isEmpty()) {
                    val rendered = BotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    replied(
                        outcome = BotCommandOutcome.REPLIED_RUN_SINGLE,
                        title = labels.ctrlStartBlockedTitle,
                        rendered = rendered,
                        severity = BotReplySeverity.WARNING,
                        actionRows = buildQuickActionRows(runningNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                        labels = labels,
                    )
                } else {
                    val result = controlPort.runSingleTask(nums[0], nums.getOrNull(1))
                    val rendered = BotCommandFormatter.formatStartResultReply(result, labels)
                    val isBusyNow = result is BotControlResult.SingleTaskStarted ||
                        result is BotControlResult.AlreadyRunning
                    replied(
                        outcome = BotCommandOutcome.REPLIED_RUN_SINGLE,
                        title = labels.ctrlStartTitle,
                        rendered = rendered,
                        severity = severityForControl(result),
                        actionRows = buildQuickActionRows(isBusyNow, labels),
                        keyboardHint = BotKeyboardHint.QuickActions(isBusyNow),
                        labels = labels,
                    )
                }
            }

            in START_COMMANDS -> {
                val arg = parsed.arg
                val result: BotControlResult?
                val rendered: BotRenderedMessage
                if (arg.isEmpty()) {
                    result = controlPort.startProfile(null)
                    rendered = BotCommandFormatter.formatStartResultReply(result, labels)
                } else {
                    val idx = arg.toIntOrNull()
                    if (idx == null) {
                        result = null
                        rendered = BotCommandFormatter.formatInvalidStartArgReply(arg, labels)
                    } else {
                        result = controlPort.startProfile(idx)
                        rendered = BotCommandFormatter.formatStartResultReply(result, labels)
                    }
                }
                val isBusyNow = if (result != null) {
                    result is BotControlResult.Started || result is BotControlResult.AlreadyRunning
                } else {
                    runningNow
                }
                replied(
                    outcome = BotCommandOutcome.REPLIED_START,
                    title = labels.ctrlStartTitle,
                    rendered = rendered,
                    severity = result?.let(::severityForControl) ?: BotReplySeverity.WARNING,
                    actionRows = buildQuickActionRows(isBusyNow, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(isBusyNow),
                    labels = labels,
                )
            }

            in STOP_COMMANDS -> {
                val arg = parsed.arg.trim()
                val recheck: suspend () -> Boolean = {
                    val allowedByOwner = isAuthorizedSender(request.ownerId.trim(), request.senderId.trim())
                    allowedByOwner && (authorizeControl?.invoke(request) ?: true)
                }
                val result: BotControlResult = if (arg.isEmpty()) {
                    controlPort.stopRun(oneBasedIndex = null, recheckAuth = recheck)
                } else {
                    val parsedIndex = arg.toIntOrNull()
                    if (parsedIndex == null || parsedIndex <= 0) {
                        BotControlResult.Rejected(labels.formatCtrlStartInvalidArg(arg))
                    } else {
                        controlPort.stopRun(oneBasedIndex = parsedIndex, recheckAuth = recheck)
                    }
                }
                val rendered = BotCommandFormatter.formatStopResultReply(result, labels)
                val stillRunning = runningNow &&
                    result !is BotControlResult.Stopped &&
                    result !is BotControlResult.NotRunning
                replied(
                    outcome = BotCommandOutcome.REPLIED_STOP,
                    title = labels.ctrlStopTitle,
                    rendered = rendered,
                    severity = severityForControl(result),
                    actionRows = buildQuickActionRows(stillRunning, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(stillRunning),
                    labels = labels,
                )
            }

            in FISHING_PROGRESS_COMMANDS -> {
                val snapshot = statusProvider.captureFishingProgress(renderText)
                val rendered = BotFishingFormatter.formatFishingProgressReply(snapshot, labels)
                val isRunning = snapshot?.isRunning == true
                replied(
                    outcome = BotCommandOutcome.REPLIED_FISHING_PROGRESS,
                    title = labels.fishProgressTitle,
                    rendered = rendered,
                    severity = BotReplySeverity.INFO,
                    actionRows = buildQuickActionRows(isRunning, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(isRunning),
                    labels = labels,
                )
            }

            in FISHING_SUMMARY_COMMANDS -> {
                val snapshot = statusProvider.captureFishingSummary()
                val rendered = BotFishingFormatter.formatFishingSummaryReply(snapshot, labels)
                replied(
                    outcome = BotCommandOutcome.REPLIED_FISHING_SUMMARY,
                    title = labels.fishSummaryTitle,
                    rendered = rendered,
                    severity = BotReplySeverity.INFO,
                    actionRows = buildQuickActionRows(runningNow, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                    labels = labels,
                )
            }

            else -> {
                val rendered = BotCommandFormatter.formatHelpReply(labels)
                replied(
                    outcome = BotCommandOutcome.REPLIED_HELP,
                    title = labels.helpTitle,
                    rendered = rendered,
                    severity = BotReplySeverity.INFO,
                    actionRows = buildQuickActionRows(runningNow, labels),
                    keyboardHint = BotKeyboardHint.QuickActions(runningNow),
                    labels = labels,
                )
            }
        }
    }

    private fun severityForControl(result: BotControlResult): BotReplySeverity = when (result) {
        is BotControlResult.Started,
        is BotControlResult.SingleTaskStarted,
        is BotControlResult.Stopped,
        is BotControlResult.ProfileSwitched,
        is BotControlResult.TaskToggled,
        is BotControlResult.TaskMoved,
        -> BotReplySeverity.SUCCESS

        is BotControlResult.AlreadyRunning,
        is BotControlResult.BusyCannotModify,
        is BotControlResult.InvalidIndex,
        is BotControlResult.InvalidTaskIndex,
        BotControlResult.NoProfiles,
        is BotControlResult.NoTasks,
        BotControlResult.NotRunning,
        -> BotReplySeverity.WARNING

        is BotControlResult.Rejected -> BotReplySeverity.ERROR
    }

    private fun buildMenuActionRows(
        profiles: List<BotProfileItem>,
        labels: BotCommandLabels,
    ): List<List<BotActionButton>> {
        val rows = mutableListOf<List<BotActionButton>>()
        val visibleProfiles = profiles.take(BotCommandFormatter.MENU_MAX_PROFILE_BUTTONS)
        val startRow = visibleProfiles.map { p ->
            BotActionButton(
                id = "menu_start_${p.oneBasedIndex}",
                label = labels.formatBtnStart(p.oneBasedIndex),
                command = "${labels.cmdDataStartPrefix} ${p.oneBasedIndex}",
                style = if (p.isRunning) BotButtonStyle.SECONDARY else BotButtonStyle.PRIMARY,
            )
        }
        if (startRow.isNotEmpty()) {
            rows += startRow
            // PR #1761：停止按钮按方案逐个编号，避免无编号停止按钮误停非目标自动流
            rows += visibleProfiles.map { p ->
                BotActionButton(
                    id = "menu_stop_${p.oneBasedIndex}",
                    label = labels.formatBtnStop(p.oneBasedIndex),
                    command = "${labels.cmdDataStop} ${p.oneBasedIndex}",
                    style = BotButtonStyle.DANGER,
                )
            }
        }
        rows += listOf(
            BotActionButton("menu_status", labels.btnStatus, labels.cmdDataStatus, BotButtonStyle.PRIMARY),
            BotActionButton("menu_flow", labels.btnFlow, labels.cmdDataFlow, BotButtonStyle.SECONDARY),
            BotActionButton("menu_refresh", labels.btnMenu, labels.cmdDataMenu),
        )
        rows += listOf(
            BotActionButton("menu_fish_prog", labels.btnFishingProgress, labels.cmdDataFishingProgress),
            BotActionButton("menu_fish_sum", labels.btnFishingSummary, labels.cmdDataFishingSummary),
        )
        return rows
    }

    private fun buildQuickActionRows(
        isRunning: Boolean,
        labels: BotCommandLabels,
    ): List<List<BotActionButton>> {
        val row = buildList {
            if (isRunning) {
                add(BotActionButton("quick_stop", labels.btnStop, labels.cmdDataStop, BotButtonStyle.DANGER))
            }
            add(BotActionButton("quick_status", labels.btnStatus, labels.cmdDataStatus, BotButtonStyle.PRIMARY))
            add(BotActionButton("quick_flow", labels.btnFlow, labels.cmdDataFlow, BotButtonStyle.SECONDARY))
            add(BotActionButton("quick_fish", labels.btnFishingProgress, labels.cmdDataFishingProgress))
            add(BotActionButton("quick_menu", labels.btnMenu, labels.cmdDataMenu))
        }
        return listOf(row)
    }

    private fun replied(
        outcome: BotCommandOutcome,
        title: String,
        rendered: BotRenderedMessage,
        severity: BotReplySeverity,
        actionRows: List<List<BotActionButton>>,
        keyboardHint: BotKeyboardHint,
        labels: BotCommandLabels,
        expandableHtmlTail: Boolean = false,
    ): BotRouteResult {
        val html = plainToTelegramHtml(
            title = title,
            plainText = rendered.plainText,
            expandableTail = expandableHtmlTail,
        )
        return BotRouteResult(
            outcome = outcome,
            reply = BotCommandReply(
                outcome = outcome,
                title = title,
                markdown = rendered.markdown,
                plainText = rendered.plainText,
                telegramHtml = html,
                severity = severity,
                actionRows = actionRows,
                keyboardHint = keyboardHint,
                labels = labels,
            ),
        )
    }

    companion object {
        private const val TELEGRAM_HTML_LIMIT = 3_900

        // 使用 Unicode 转义保持中英全匹配且满足源码零中文硬编码门禁
        private const val CMD_INFO_EN: String = "/info"
        private const val CMD_INFO_ZH: String = "/\u4FE1\u606F"

        private const val CMD_STATUS_EN: String = "/status"
        private const val CMD_STATUS_ZH: String = "/\u72B6\u6001"

        private const val CMD_MENU_EN: String = "/menu"
        private const val CMD_HELP_EN: String = "/help"
        private const val CMD_MENU_ZH: String = "/\u83DC\u5355"
        private const val CMD_HELP_ZH: String = "/\u5E2E\u52A9"

        private const val CMD_START_EN: String = "/start"
        private const val CMD_START_FLOW_ZH: String = "/\u5F00\u59CB\u81EA\u52A8\u6D41"
        private const val CMD_START_TASK_ZH: String = "/\u5F00\u59CB\u4EFB\u52A1"
        private const val CMD_START_SHORT_ZH: String = "/\u5F00\u59CB"

        private const val CMD_STOP_EN: String = "/stop"
        private const val CMD_STOP_FLOW_ZH: String = "/\u505C\u6B62\u81EA\u52A8\u6D41"
        private const val CMD_STOP_TASK_ZH: String = "/\u505C\u6B62\u4EFB\u52A1"
        private const val CMD_STOP_SHORT_ZH: String = "/\u505C\u6B62"

        private const val CMD_PROGRESS_EN: String = "/progress"
        private const val CMD_FISHING_EN: String = "/fishing"
        private const val CMD_FISHING_PROGRESS_ZH: String = "/\u9493\u9C7C\u8FDB\u5EA6"

        private const val CMD_SUMMARY_EN: String = "/summary"
        private const val CMD_FISHING_SUMMARY_ZH: String = "/\u9493\u9C7C\u5C0F\u7ED3"

        private const val CMD_PROFILES_EN: String = "/profiles"
        private const val CMD_FLOWS_EN: String = "/flows"
        private const val CMD_PROFILES_ZH: String = "/\u65B9\u6848"

        private const val CMD_FLOW_EN: String = "/flow"
        private const val CMD_TASKS_EN: String = "/tasks"
        private const val CMD_FLOW_ZH: String = "/\u4EFB\u52A1\u6D41"
        private const val CMD_CURRENT_FLOW_ZH: String = "/\u5F53\u524D\u4EFB\u52A1\u6D41"

        private const val CMD_SWITCH_EN: String = "/switch"
        private const val CMD_SELECT_EN: String = "/select"
        private const val CMD_SWITCH_ZH: String = "/\u5207\u6362\u65B9\u6848"

        private const val CMD_ENABLE_EN: String = "/enable"
        private const val CMD_ENABLE_ZH: String = "/\u542F\u7528\u4EFB\u52A1"

        private const val CMD_DISABLE_EN: String = "/disable"
        private const val CMD_DISABLE_ZH: String = "/\u7981\u7528\u4EFB\u52A1"

        private const val CMD_MOVE_EN: String = "/move"
        private const val CMD_MOVE_ZH: String = "/\u79FB\u52A8\u4EFB\u52A1"

        private const val CMD_RUN_EN: String = "/run"
        private const val CMD_RUN_SINGLE_ZH: String = "/\u5355\u8DD1\u4EFB\u52A1"
        private const val CMD_LAUNCH_TASK_ZH: String = "/\u542F\u52A8\u4EFB\u52A1"

        val INFO_COMMANDS: Set<String> = setOf(CMD_INFO_EN, CMD_INFO_ZH)
        val STATUS_COMMANDS: Set<String> = setOf(CMD_STATUS_EN, CMD_STATUS_ZH)
        val MENU_COMMANDS: Set<String> = setOf(CMD_MENU_EN, CMD_HELP_EN, CMD_MENU_ZH, CMD_HELP_ZH)
        val START_COMMANDS: Set<String> = setOf(CMD_START_EN, CMD_START_FLOW_ZH, CMD_START_TASK_ZH, CMD_START_SHORT_ZH)
        val STOP_COMMANDS: Set<String> = setOf(CMD_STOP_EN, CMD_STOP_FLOW_ZH, CMD_STOP_TASK_ZH, CMD_STOP_SHORT_ZH)
        val FISHING_PROGRESS_COMMANDS: Set<String> = setOf(CMD_PROGRESS_EN, CMD_FISHING_EN, CMD_FISHING_PROGRESS_ZH)
        val FISHING_SUMMARY_COMMANDS: Set<String> = setOf(CMD_SUMMARY_EN, CMD_FISHING_SUMMARY_ZH)
        val PROFILES_COMMANDS: Set<String> = setOf(CMD_PROFILES_EN, CMD_FLOWS_EN, CMD_PROFILES_ZH)
        val FLOW_COMMANDS: Set<String> = setOf(CMD_FLOW_EN, CMD_TASKS_EN, CMD_FLOW_ZH, CMD_CURRENT_FLOW_ZH)
        val SWITCH_PROFILE_COMMANDS: Set<String> = setOf(CMD_SWITCH_EN, CMD_SELECT_EN, CMD_SWITCH_ZH)
        val ENABLE_TASK_COMMANDS: Set<String> = setOf(CMD_ENABLE_EN, CMD_ENABLE_ZH)
        val DISABLE_TASK_COMMANDS: Set<String> = setOf(CMD_DISABLE_EN, CMD_DISABLE_ZH)
        val MOVE_TASK_COMMANDS: Set<String> = setOf(CMD_MOVE_EN, CMD_MOVE_ZH)
        val RUN_SINGLE_COMMANDS: Set<String> = setOf(CMD_RUN_EN, CMD_RUN_SINGLE_ZH, CMD_LAUNCH_TASK_ZH)

        val PRIVILEGED_COMMANDS: Set<String> = STATUS_COMMANDS +
            MENU_COMMANDS +
            PROFILES_COMMANDS +
            FLOW_COMMANDS +
            SWITCH_PROFILE_COMMANDS +
            ENABLE_TASK_COMMANDS +
            DISABLE_TASK_COMMANDS +
            MOVE_TASK_COMMANDS +
            RUN_SINGLE_COMMANDS +
            START_COMMANDS +
            STOP_COMMANDS +
            FISHING_PROGRESS_COMMANDS +
            FISHING_SUMMARY_COMMANDS

        private val MENTION_PREFIX_RE = Regex("""^(?:<@!?\w+>\s*)+""")
        private val WHITESPACE_RE = Regex("""[\s\u3000]+""")

        fun parseIntArgs(rawArg: String): List<Int>? {
            val trimmed = rawArg.replace('\u3000', ' ').trim()
            if (trimmed.isEmpty()) return emptyList()
            val tokens = trimmed.split(WHITESPACE_RE)
            return tokens.map { it.toIntOrNull() ?: return null }
        }

        /**
         * 解析管理员白名单（支持单个 ID，或以逗号/分号分隔的多个管理员用户 ID）。
         */
        fun parseOwnerAllowlist(rawOwnerIds: String): List<String> =
            rawOwnerIds.split(',', '\uFF0C', ';', '\uFF1B')
                .map(String::trim)
                .filter(String::isNotEmpty)

        /** 统一委托 [constantTimeEquals] 执行管理员身份恒定时间校验（全量遍历白名单无短路）。 */
        fun isAuthorizedSender(ownerId: String, senderId: String): Boolean {
            val trimmedSender = senderId.trim()
            if (trimmedSender.isEmpty()) return false
            val allowlist = parseOwnerAllowlist(ownerId)
            if (allowlist.isEmpty()) return false
            var matched = false
            for (candidate in allowlist) {
                if (constantTimeEquals(candidate, trimmedSender)) {
                    matched = true
                }
            }
            return matched
        }

        /** 判断原始文本是否为已识别指令（含 /info 与受保护指令，用于群聊/频道未配置白名单时过滤闲聊）。 */
        fun isRecognizedCommand(rawContent: String): Boolean {
            val token = parseCommand(rawContent).token
            return token in INFO_COMMANDS || token in PRIVILEGED_COMMANDS
        }

        /** 清洗文本（含全角空格与全角斜杠归一化）、剥离残留提及前缀并提取首个指令词。 */
        fun extractCommandToken(rawContent: String): String = parseCommand(rawContent).token

        /** 解析指令词与可选参数（忽略首尾空白、大小写、全角空格与全角前导斜杠）。 */
        fun parseCommand(rawContent: String): ParsedBotCommand {
            val normalizedSpaces = rawContent.replace('\u3000', ' ')
            val cleaned = NotificationTextSanitizer.sanitizeInline(normalizedSpaces, 200)
                .replace(MENTION_PREFIX_RE, "")
                .trim()
                .let { if (it.startsWith('\uFF0F')) "/" + it.substring(1) else it }
            if (cleaned.isEmpty()) return ParsedBotCommand(token = "", arg = "")
            val parts = cleaned.split(WHITESPACE_RE, limit = 2)
            val token = parts[0].trim().lowercase(Locale.ROOT)
            val arg = parts.getOrNull(1)?.trim().orEmpty()
            return ParsedBotCommand(token = token, arg = arg)
        }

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
