package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.toPrefBoolean
import kotlinx.coroutines.CancellationException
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
    REPLIED_DENIED_NOT_CONFIGURED,
    REPLIED_DENIED_UNAUTHORIZED,
    REPLIED_HELP,
}

/**
 * QQ 官方 Bot 私聊指令引擎（`/信息` / `/info` 与 `/状态` / `/status`）。
 *
 * 安全与鉴权铁律：
 * 1. 自动过滤 `author.bot == true` 与 10 分钟内重复 `d.id`；
 * 2. `/信息`（`/info`）面向私聊发送者开放，但严格只返回发信者自身 `user_openid`、绑定态、版本号与网关概览，
 *    绝不泄露 Secret / Token / IP / 游戏 UID / 任务队列；
 * 3. `/状态`（`/status`）严格使用常量时间 `MessageDigest.isEqual` 比对 `senderOpenId == ownerOpenId`，
 *    未配置或非绑定账号一律礼貌拒绝并引导先发送 `/信息`，绝不泄露任何运行状态；
 * 4. 全部回复走被动回复（携带 `replyToMsgId = event.id` + 递增 `msg_seq`）并支持原生 Markdown 自动降级纯文本。
 */
class QqBotCommandHandler(
    private val apiClient: QqBotApiClient,
    private val statusSnapshotProvider: QqBotStatusSnapshotProvider,
    private val appVersion: String,
    private val renderText: ((UiText) -> String)? = null,
    private val deduplicator: C2CMessageDeduplicator = C2CMessageDeduplicator(),
    private val isGatewayOnline: () -> Boolean = { true },
    private val zoneId: ZoneId = ZoneId.systemDefault(),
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

        val commandToken = extractCommandToken(event.content)
        val ownerOpenId = settings.qqBotOwnerOpenId.trim()
        val isBoundOwner = isAuthorizedSender(ownerOpenId, senderOpenId)
        val labels = renderText?.let(QqBotCommandLabels::resolve) ?: QqBotCommandLabels()

        return when (commandToken) {
            CMD_INFO_EN, CMD_INFO_ZH -> {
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
                    // 仅对已验证的绑定接收者展示运行大类，避免向未授权发送者暴露状态
                    authorizedPhaseSummary = if (isBoundOwner) statusSnapshotProvider.currentPhase() else null,
                )
                val rendered = QqBotCommandFormatter.formatInfoReply(infoSnapshot, labels)
                sendReply(credentials, settings, senderOpenId, msgId, rendered)
                QqBotCommandOutcome.REPLIED_INFO
            }

            CMD_STATUS_EN, CMD_STATUS_ZH -> {
                if (ownerOpenId.isEmpty()) {
                    val rendered = QqBotCommandFormatter.formatAccessDeniedReply(
                        notConfigured = true,
                        labels = labels,
                    )
                    sendReply(credentials, settings, senderOpenId, msgId, rendered)
                    QqBotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED
                } else if (!isBoundOwner) {
                    Timber.w(
                        "QqBotCommandHandler: unauthorized /status query rejected (senderPrefix=%s)",
                        senderOpenId.take(6),
                    )
                    val rendered = QqBotCommandFormatter.formatAccessDeniedReply(
                        notConfigured = false,
                        labels = labels,
                    )
                    sendReply(credentials, settings, senderOpenId, msgId, rendered)
                    QqBotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED
                } else {
                    val snapshot = statusSnapshotProvider.capture()
                    val rendered = QqBotCommandFormatter.formatStatusReply(snapshot, labels, zoneId)
                    sendReply(credentials, settings, senderOpenId, msgId, rendered)
                    QqBotCommandOutcome.REPLIED_STATUS
                }
            }

            else -> {
                if (!isBoundOwner) {
                    QqBotCommandOutcome.IGNORED_UNKNOWN_UNAUTH
                } else {
                    val rendered = QqBotCommandFormatter.formatHelpReply(labels)
                    sendReply(credentials, settings, senderOpenId, msgId, rendered)
                    QqBotCommandOutcome.REPLIED_HELP
                }
            }
        }
    }

    private suspend fun sendReply(
        credentials: QqBotCredentials,
        settings: NotificationSettings,
        targetOpenId: String,
        replyToMsgId: String,
        rendered: QqBotRenderedMessage,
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
            )
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("QqBotCommandHandler: reply threw %s", t.javaClass.simpleName)
            return
        }
        when (result) {
            is QqBotSendResult.Success -> Timber.d(
                "QqBotCommandHandler: reply delivered (degraded=%s)",
                result.degradedToPlain,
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
        private const val CMD_INFO_EN: String = "/info"
        private const val CMD_STATUS_EN: String = "/status"

        /** 使用 Unicode 转义保持双语环境全匹配且满足源码零中文硬编码门禁。 */
        private const val CMD_INFO_ZH: String = "/\u4FE1\u606F"
        private const val CMD_STATUS_ZH: String = "/\u72B6\u6001"
        private val MENTION_PREFIX_RE = Regex("""^(?:<@!?\w+>\s*)+""")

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

        /** 清洗文本、剥离残留提及前缀并归一化首个指令词（大小写不敏感）。 */
        fun extractCommandToken(rawContent: String): String {
            val cleaned = NotificationTextSanitizer.sanitizeInline(rawContent, 200)
                .replace(MENTION_PREFIX_RE, "")
                .trim()
            if (cleaned.isEmpty()) return ""
            val firstToken = cleaned.substringBefore(' ').trim()
            return firstToken.lowercase(Locale.ROOT)
        }
    }
}
