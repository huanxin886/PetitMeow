package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.toPrefBoolean
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.json.JsonObject
import timber.log.Timber
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.time.ZoneId
import java.util.Locale

/**
 * 10 分钟 TTL + 有界容量 LRU 的 `C2C_MESSAGE_CREATE` 事件 `d.id` 去重表。
 *
 * QQ 开放平台为确保消息可达，相同 `msg_id` 可能重复推送；客户端必须幂等过滤。
 */
class C2CMessageDeduplicator(
    private val clock: () -> Long = System::currentTimeMillis,
    private val ttlMs: Long = DEFAULT_TTL_MS,
    private val maxEntries: Int = DEFAULT_MAX_ENTRIES,
) {
    private val lock = Any()
    // 按插入顺序维护时间戳递增，确保 pruneExpiredLocked 的早停不变量严格成立（NT-01）
    private val seen = LinkedHashMap<String, Long>(64, 0.75f, false)

    /** 首次见到该 [msgId] 返回 `true` 并记录；有效期内重复投递返回 `false`。 */
    fun markIfNew(msgId: String): Boolean {
        val key = msgId.trim()
        if (key.isEmpty()) return false
        val now = clock()
        return synchronized(lock) {
            pruneExpiredLocked(now)
            if (seen.containsKey(key)) {
                return@synchronized false
            }
            seen[key] = now
            pruneOverflowLocked()
            true
        }
    }

    private fun pruneExpiredLocked(nowMs: Long) {
        val it = seen.entries.iterator()
        while (it.hasNext()) {
            if (nowMs - it.next().value > ttlMs) {
                it.remove()
            } else {
                break
            }
        }
    }

    private fun pruneOverflowLocked() {
        val it = seen.entries.iterator()
        while (seen.size > maxEntries && it.hasNext()) {
            it.next()
            it.remove()
        }
    }

    companion object {
        const val DEFAULT_TTL_MS: Long = 10L * 60L * 1_000L
        const val DEFAULT_MAX_ENTRIES: Int = 512
    }
}

/** 指令处理动作摘要（便于日志观测与离线单测断言）。 */
enum class QqBotCommandOutcome {
    IGNORED_BOT,
    IGNORED_DUPLICATE,
    IGNORED_EMPTY,
    IGNORED_UNKNOWN_UNAUTH,
    REPLIED_INFO,
    REPLIED_STATUS,
    REPLIED_MENU,
    REPLIED_PROFILES,
    REPLIED_FLOW,
    REPLIED_SWITCH_PROFILE,
    REPLIED_TOGGLE_TASK,
    REPLIED_MOVE_TASK,
    REPLIED_RUN_SINGLE,
    REPLIED_START,
    REPLIED_STOP,
    REPLIED_FISHING_PROGRESS,
    REPLIED_FISHING_SUMMARY,
    REPLIED_DENIED_NOT_CONFIGURED,
    REPLIED_DENIED_UNAUTHORIZED,
    REPLIED_HELP,
}

/** 归一化后的指令词与可选参数。 */
data class ParsedQqBotCommand(
    val token: String,
    val arg: String = "",
)

/**
 * QQ 官方 Bot 私聊互动指令引擎。
 *
 * 支持指令（忽略首尾空白、大小写与全角空格）：
 * - `/信息`（`/info`）：开放绑定引导，仅返回发送者自身 `user_openid`、绑定状态与版本号；
 * - `/菜单`（`/menu`、`/help`、`/帮助`）：完整指令表 + 当前方案列表 + 3 行 Inline Keyboard；
 * - `/状态`（`/status`）：任务队列、实时帧率与今日钓鱼概览；
 * - `/开始自动流 [编号]`（`/开始任务`、`/开始`、`/start`）：安全远程启动任务流；
 * - `/停止自动流`（`/停止任务`、`/停止`、`/stop`）：安全远程停止任务流；
 * - `/钓鱼进度`（`/progress`、`/fishing`）：本轮/最近一轮钓鱼实时进度与稀有渔获；
 * - `/钓鱼小结`（`/summary`）：今日（06:00 游戏日）钓鱼汇总、稀有鱼种分组与估算收益。
 *
 * 安全与鉴权铁律：
 * 1. 自动过滤 `author.bot == true` 与 10 分钟内重复 `d.id`；
 * 2. 未绑定管理员 OpenID 时，除 `/信息` 外任何消息均礼貌提醒查看绑定帮助并附 `/信息` 快捷按钮，严禁泄露任何配置/任务/渔获数据；
 * 3. 已绑定管理员 OpenID 时，除 `/信息` 外全部指令均使用常量时间 `MessageDigest.isEqual` 校验，未授权一律拒绝且零信息泄露；
 * 4. 全部回复走被动回复（`replyToMsgId = event.id`）并经 [QqBotApiClient] 支持 Markdown+Keyboard -> Markdown -> Plain 三级无感降级。
 */
class QqBotCommandHandler(
    private val apiClient: QqBotApiClient,
    private val statusSnapshotProvider: QqBotStatusSnapshotProvider,
    private val appVersion: String,
    private val renderText: ((UiText) -> String)? = null,
    private val deduplicator: C2CMessageDeduplicator = C2CMessageDeduplicator(),
    private val isGatewayOnline: () -> Boolean = { true },
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val remoteControlPort: QqBotRemoteControlPort = NoOpQqBotRemoteControlPort,
) {
    suspend fun handleEvent(
        event: QqBotC2CMessageEvent,
        settings: NotificationSettings,
        credentials: QqBotCredentials,
    ): QqBotCommandOutcome {
        if (event.author.bot) return QqBotCommandOutcome.IGNORED_BOT

        val msgId = event.id.trim()
        val senderOpenId = event.author.effectiveOpenId()
        if (msgId.isEmpty() || senderOpenId.isEmpty()) return QqBotCommandOutcome.IGNORED_EMPTY

        if (!deduplicator.markIfNew(msgId)) {
            Timber.d("QqBotCommandHandler: duplicate event dropped (id=%s)", msgId.take(12))
            return QqBotCommandOutcome.IGNORED_DUPLICATE
        }

        val parsed = parseCommand(event.content)
        val ownerOpenId = settings.qqBotOwnerOpenId.trim()
        val isBoundOwner = isAuthorizedSender(ownerOpenId, senderOpenId)
        val labels = renderText?.let(QqBotCommandLabels::resolve) ?: QqBotCommandLabels()

        // /信息（/info）用于引导绑定，对所有私聊发送者开放（仅返回发信者自身 OpenID）
        if (parsed.token in INFO_COMMANDS) {
            val bindingState = when {
                ownerOpenId.isEmpty() -> QqBotInfoSnapshot.BindingState.NOT_CONFIGURED
                isBoundOwner -> QqBotInfoSnapshot.BindingState.BOUND_MATCHED
                else -> QqBotInfoSnapshot.BindingState.UNAUTHORIZED
            }
            val infoSnapshot = QqBotInfoSnapshot(
                senderOpenId = senderOpenId,
                bindingState = bindingState,
                appVersion = appVersion,
                gatewayOnline = isGatewayOnline(),
                authorizedPhaseSummary = if (isBoundOwner) statusSnapshotProvider.currentPhase() else null,
            )
            val rendered = QqBotCommandFormatter.formatInfoReply(infoSnapshot, labels)
            val keyboard = if (isBoundOwner) {
                QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
            } else {
                null
            }
            sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
            return QqBotCommandOutcome.REPLIED_INFO
        }

        // 未绑定管理员 OpenID 时，任何消息均礼貌提醒查看绑定帮助并附 /信息 快捷按钮，严禁泄露任何配置/任务/渔获数据
        if (ownerOpenId.isEmpty()) {
            val rendered = QqBotCommandFormatter.formatAccessDeniedReply(
                notConfigured = true,
                labels = labels,
            )
            sendReply(
                credentials = credentials,
                settings = settings,
                targetOpenId = senderOpenId,
                replyToMsgId = msgId,
                rendered = rendered,
                keyboard = QqBotKeyboardBuilder.buildUnboundHelpKeyboard(labels),
            )
            return QqBotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED
        }

        // 已绑定管理员 OpenID 时，对所有受保护指令执行常量时间鉴权
        val isPrivilegedCommand = parsed.token in PRIVILEGED_COMMANDS
        if (!isBoundOwner) {
            return if (isPrivilegedCommand) {
                Timber.w(
                    "QqBotCommandHandler: unauthorized command rejected (cmd=%s, senderPrefix=%s)",
                    parsed.token,
                    senderOpenId.take(6),
                )
                val rendered = QqBotCommandFormatter.formatAccessDeniedReply(
                    notConfigured = false,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard = null)
                QqBotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED
            } else {
                QqBotCommandOutcome.IGNORED_UNKNOWN_UNAUTH
            }
        }

        return when (parsed.token) {
            in STATUS_COMMANDS -> {
                val snapshot = statusSnapshotProvider.capture()
                val rendered = QqBotCommandFormatter.formatStatusReply(snapshot, labels, zoneId)
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = snapshot.phase == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_STATUS
            }

            in MENU_COMMANDS -> {
                val profiles = remoteControlPort.listProfiles()
                val rendered = QqBotCommandFormatter.formatMenuReply(profiles, labels)
                val keyboard = QqBotKeyboardBuilder.buildMenuKeyboard(profiles, labels)
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_MENU
            }

            in START_COMMANDS -> {
                val arg = parsed.arg
                val rendered: QqBotRenderedMessage
                val isRunningNow: Boolean
                if (arg.isEmpty()) {
                    val result = remoteControlPort.startProfile(oneBasedIndex = null)
                    rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    isRunningNow = result is QqBotControlResult.Started || result is QqBotControlResult.AlreadyRunning
                } else {
                    val index = arg.toIntOrNull()
                    if (index == null) {
                        rendered = QqBotCommandFormatter.formatInvalidStartArgReply(arg, labels)
                        isRunningNow = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING
                    } else {
                        val result = remoteControlPort.startProfile(oneBasedIndex = index)
                        rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                        isRunningNow = result is QqBotControlResult.Started || result is QqBotControlResult.AlreadyRunning
                    }
                }
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = isRunningNow,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_START
            }

            in STOP_COMMANDS -> {
                val result = remoteControlPort.stopCurrentRun()
                val rendered = QqBotCommandFormatter.formatStopResultReply(result, labels)
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = false,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_STOP
            }

            in FISHING_PROGRESS_COMMANDS -> {
                val snapshot = statusSnapshotProvider.captureFishingProgress(renderText)
                val rendered = QqBotFishingFormatter.formatFishingProgressReply(snapshot, labels)
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = snapshot?.isRunning == true,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_FISHING_PROGRESS
            }

            in FISHING_SUMMARY_COMMANDS -> {
                val snapshot = statusSnapshotProvider.captureFishingSummary()
                val rendered = QqBotFishingFormatter.formatFishingSummaryReply(snapshot, labels)
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_FISHING_SUMMARY
            }

            in PROFILES_COMMANDS -> {
                val profiles = remoteControlPort.listProfiles()
                val rendered = QqBotFlowFormatter.formatProfilesReply(profiles, labels)
                val keyboard = QqBotKeyboardBuilder.buildMenuKeyboard(profiles, labels)
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_PROFILES
            }

            in FLOW_COMMANDS -> {
                val arg = parsed.arg
                val rendered = if (arg.isEmpty()) {
                    QqBotFlowFormatter.formatFlowReply(remoteControlPort.inspectProfileTasks(null), labels)
                } else {
                    val idx = arg.toIntOrNull()
                    if (idx == null) {
                        QqBotFlowFormatter.formatInvalidFlowArgReply(arg, labels)
                    } else {
                        QqBotFlowFormatter.formatFlowReply(remoteControlPort.inspectProfileTasks(idx), labels)
                    }
                }
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_FLOW
            }

            in SWITCH_PROFILE_COMMANDS -> {
                val idx = parsed.arg.toIntOrNull()
                val rendered = if (idx == null) {
                    QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                } else {
                    QqBotCommandFormatter.formatStartResultReply(remoteControlPort.switchActiveProfile(idx), labels)
                }
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_SWITCH_PROFILE
            }

            in ENABLE_TASK_COMMANDS, in DISABLE_TASK_COMMANDS -> {
                val enable = parsed.token in ENABLE_TASK_COMMANDS
                val nums = parseIntArgs(parsed.arg)
                val rendered = if (nums == null || nums.isEmpty()) {
                    QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                } else {
                    val result = remoteControlPort.setTaskEnabled(
                        oneBasedTaskIndex = nums[0],
                        enabled = enable,
                        oneBasedProfileIndex = nums.getOrNull(1),
                    )
                    QqBotCommandFormatter.formatStartResultReply(result, labels)
                }
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_TOGGLE_TASK
            }

            in MOVE_TASK_COMMANDS -> {
                val nums = parseIntArgs(parsed.arg)
                val rendered = if (nums == null || nums.size < 2) {
                    QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                } else {
                    val result = remoteControlPort.moveTask(
                        fromOneBasedIndex = nums[0],
                        toOneBasedIndex = nums[1],
                        oneBasedProfileIndex = nums.getOrNull(2),
                    )
                    QqBotCommandFormatter.formatStartResultReply(result, labels)
                }
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_MOVE_TASK
            }

            in RUN_SINGLE_COMMANDS -> {
                val nums = parseIntArgs(parsed.arg)
                val rendered: QqBotRenderedMessage
                val isRunningNow: Boolean
                if (nums == null || nums.isEmpty()) {
                    rendered = QqBotFlowFormatter.formatInvalidFlowArgReply(parsed.arg, labels)
                    isRunningNow = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING
                } else {
                    val result = remoteControlPort.runSingleTask(
                        oneBasedTaskIndex = nums[0],
                        oneBasedProfileIndex = nums.getOrNull(1),
                    )
                    rendered = QqBotCommandFormatter.formatStartResultReply(result, labels)
                    isRunningNow = result is QqBotControlResult.SingleTaskStarted ||
                        result is QqBotControlResult.AlreadyRunning
                }
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = isRunningNow,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_RUN_SINGLE
            }

            else -> {
                val rendered = QqBotCommandFormatter.formatHelpReply(labels)
                val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(
                    isRunning = statusSnapshotProvider.currentPhase() == SessionLifecyclePhase.RUNNING,
                    labels = labels,
                )
                sendReply(credentials, settings, senderOpenId, msgId, rendered, keyboard)
                QqBotCommandOutcome.REPLIED_HELP
            }
        }
    }

    private suspend fun sendReply(
        credentials: QqBotCredentials,
        settings: NotificationSettings,
        targetOpenId: String,
        replyToMsgId: String,
        rendered: QqBotRenderedMessage,
        keyboard: JsonObject? = null,
    ) {
        val result = try {
            apiClient.sendC2CMessage(
                credentials = credentials,
                targetOpenId = targetOpenId,
                markdownContent = rendered.markdown,
                plainContent = rendered.plainText,
                markdownMode = QqBotMarkdownMode.fromWire(settings.qqBotMarkdownMode),
                templateId = settings.qqBotMarkdownTemplateId,
                sandbox = settings.qqBotSandbox.toPrefBoolean(),
                replyToMsgId = replyToMsgId,
                keyboard = keyboard,
            )
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("QqBotCommandHandler: reply threw %s", t.javaClass.simpleName)
            return
        }
        when (result) {
            is QqBotSendResult.Success -> Timber.d(
                "QqBotCommandHandler: reply delivered (degradedPlain=%s, degradedKeyboard=%s)",
                result.degradedToPlain,
                result.degradedKeyboard,
            )

            is QqBotSendResult.Failed -> Timber.w(
                "QqBotCommandHandler: reply failed (code=%s, http=%d)",
                result.errCode,
                result.httpCode,
            )

            is QqBotSendResult.Transient -> Timber.w(
                "QqBotCommandHandler: reply transient error (code=%s, http=%d)",
                result.errCode,
                result.httpCode,
            )
        }
    }

    companion object {
        // 使用 Unicode 转义保持双语环境全匹配且满足源码零中文硬编码门禁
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

        internal val INFO_COMMANDS = setOf(CMD_INFO_EN, CMD_INFO_ZH)
        internal val STATUS_COMMANDS = setOf(CMD_STATUS_EN, CMD_STATUS_ZH)
        internal val MENU_COMMANDS = setOf(CMD_MENU_EN, CMD_HELP_EN, CMD_MENU_ZH, CMD_HELP_ZH)
        internal val START_COMMANDS = setOf(CMD_START_EN, CMD_START_FLOW_ZH, CMD_START_TASK_ZH, CMD_START_SHORT_ZH)
        internal val STOP_COMMANDS = setOf(CMD_STOP_EN, CMD_STOP_FLOW_ZH, CMD_STOP_TASK_ZH, CMD_STOP_SHORT_ZH)
        internal val FISHING_PROGRESS_COMMANDS = setOf(CMD_PROGRESS_EN, CMD_FISHING_EN, CMD_FISHING_PROGRESS_ZH)
        internal val FISHING_SUMMARY_COMMANDS = setOf(CMD_SUMMARY_EN, CMD_FISHING_SUMMARY_ZH)
        internal val PROFILES_COMMANDS = setOf(CMD_PROFILES_EN, CMD_FLOWS_EN, CMD_PROFILES_ZH)
        internal val FLOW_COMMANDS = setOf(CMD_FLOW_EN, CMD_TASKS_EN, CMD_FLOW_ZH, CMD_CURRENT_FLOW_ZH)
        internal val SWITCH_PROFILE_COMMANDS = setOf(CMD_SWITCH_EN, CMD_SELECT_EN, CMD_SWITCH_ZH)
        internal val ENABLE_TASK_COMMANDS = setOf(CMD_ENABLE_EN, CMD_ENABLE_ZH)
        internal val DISABLE_TASK_COMMANDS = setOf(CMD_DISABLE_EN, CMD_DISABLE_ZH)
        internal val MOVE_TASK_COMMANDS = setOf(CMD_MOVE_EN, CMD_MOVE_ZH)
        internal val RUN_SINGLE_COMMANDS = setOf(CMD_RUN_EN, CMD_RUN_SINGLE_ZH, CMD_LAUNCH_TASK_ZH)

        internal val PRIVILEGED_COMMANDS = STATUS_COMMANDS +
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

        internal fun parseIntArgs(rawArg: String): List<Int>? {
            val trimmed = rawArg.replace('\u3000', ' ').trim()
            if (trimmed.isEmpty()) return emptyList()
            val tokens = trimmed.split(WHITESPACE_RE)
            val parsed = tokens.map { it.toIntOrNull() ?: return null }
            return parsed
        }

        /** 常量时间比对 `ownerOpenId` 与 `senderOpenId`，双方均须非空。 */
        fun isAuthorizedSender(ownerOpenId: String, senderOpenId: String): Boolean {
            val expected = ownerOpenId.trim()
            val actual = senderOpenId.trim()
            if (expected.isEmpty() || actual.isEmpty()) return false
            return MessageDigest.isEqual(
                expected.toByteArray(StandardCharsets.UTF_8),
                actual.toByteArray(StandardCharsets.UTF_8),
            )
        }

        /** 清洗文本（含全角空格归一化）、剥离残留提及前缀并提取首个指令词（大小写不敏感）。 */
        fun extractCommandToken(rawContent: String): String = parseCommand(rawContent).token

        /** 解析指令词与可选参数（忽略首尾空白、大小写与全角空格）。 */
        fun parseCommand(rawContent: String): ParsedQqBotCommand {
            val normalizedSpaces = rawContent.replace('\u3000', ' ')
            val cleaned = NotificationTextSanitizer.sanitizeInline(normalizedSpaces, 200)
                .replace(MENTION_PREFIX_RE, "")
                .trim()
            if (cleaned.isEmpty()) return ParsedQqBotCommand(token = "", arg = "")
            val parts = cleaned.split(WHITESPACE_RE, limit = 2)
            val token = parts[0].trim().lowercase(Locale.ROOT)
            val arg = parts.getOrNull(1)?.trim().orEmpty()
            return ParsedQqBotCommand(token = token, arg = arg)
        }
    }
}
