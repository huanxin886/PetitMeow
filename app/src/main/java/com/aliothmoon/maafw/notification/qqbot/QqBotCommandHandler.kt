package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.bot.BotCommandOutcome
import com.aliothmoon.maafw.bot.BotCommandReply
import com.aliothmoon.maafw.bot.BotCommandRequest
import com.aliothmoon.maafw.bot.BotCommandRouter
import com.aliothmoon.maafw.bot.BotControlPort
import com.aliothmoon.maafw.bot.BotKeyboardHint
import com.aliothmoon.maafw.bot.BotMessageDeduplicator
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotStatusProvider
import com.aliothmoon.maafw.bot.NoOpBotControlPort
import com.aliothmoon.maafw.bot.ParsedBotCommand
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.toPrefBoolean
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.json.JsonObject
import timber.log.Timber
import java.time.ZoneId

/** Phase U4 兼容别名：权威去重器、结果枚举与解析模型已统一迁至 `com.aliothmoon.maafw.bot`。 */
typealias C2CMessageDeduplicator = BotMessageDeduplicator
typealias QqBotCommandOutcome = BotCommandOutcome
typealias ParsedQqBotCommand = ParsedBotCommand

/**
 * QQ 官方 Bot 私聊指令薄适配器层。
 *
 * 所有指令解析、恒定时间鉴权、10 分钟 LRU 去重与业务路由全部委托唯一核心 [BotCommandRouter]；
 * 本类仅负责：
 * 1. 将 `C2C_MESSAGE_CREATE` 载荷封装为渠道无关 [BotCommandRequest]；
 * 2. 将 [BotCommandReply.keyboardHint] 映射为 QQ 原生 Inline Keyboard JSON；
 * 3. 通过 [QqBotApiClient.sendC2CMessage] 执行被动回复与三级无感降级投递。
 */
class QqBotCommandHandler(
    private val apiClient: QqBotApiClient,
    private val statusSnapshotProvider: BotStatusProvider,
    private val appVersion: String,
    private val renderText: ((UiText) -> String)? = null,
    private val deduplicator: BotMessageDeduplicator = BotMessageDeduplicator(),
    private val isGatewayOnline: () -> Boolean = { true },
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val remoteControlPort: BotControlPort = NoOpBotControlPort,
    router: BotCommandRouter? = null,
) {
    private val commandRouter: BotCommandRouter = router ?: BotCommandRouter(
        statusProvider = statusSnapshotProvider,
        controlPort = remoteControlPort,
        appVersion = appVersion,
        renderText = renderText,
        deduplicator = deduplicator,
        zoneId = zoneId,
    )

    suspend fun handleEvent(
        event: QqBotC2CMessageEvent,
        settings: NotificationSettings,
        credentials: QqBotCredentials,
    ): BotCommandOutcome {
        val msgId = event.id.trim()
        val senderOpenId = event.author.effectiveOpenId()
        val routed = commandRouter.route(
            BotCommandRequest(
                messageId = msgId,
                senderId = senderOpenId,
                ownerId = settings.qqBotOwnerOpenId.trim(),
                rawContent = event.content,
                isBotSender = event.author.bot,
                channelOnline = isGatewayOnline(),
                platformId = BotPlatformIds.QQ,
            ),
        )
        val reply = routed.reply ?: return routed.outcome
        val keyboard = buildKeyboardFor(reply)
        sendReply(
            credentials = credentials,
            settings = settings,
            targetOpenId = senderOpenId,
            replyToMsgId = msgId,
            reply = reply,
            keyboard = keyboard,
        )
        return routed.outcome
    }

    private fun buildKeyboardFor(reply: BotCommandReply): JsonObject? = when (val hint = reply.keyboardHint) {
        BotKeyboardHint.None -> null
        BotKeyboardHint.UnboundHelp -> QqBotKeyboardBuilder.buildUnboundHelpKeyboard(reply.labels)
        is BotKeyboardHint.QuickActions -> QqBotKeyboardBuilder.buildQuickActionsKeyboard(
            isRunning = hint.isRunning,
            labels = reply.labels,
        )
        is BotKeyboardHint.Menu -> QqBotKeyboardBuilder.buildMenuKeyboard(
            profiles = hint.profiles,
            labels = reply.labels,
        )
    }

    private suspend fun sendReply(
        credentials: QqBotCredentials,
        settings: NotificationSettings,
        targetOpenId: String,
        replyToMsgId: String,
        reply: BotCommandReply,
        keyboard: JsonObject? = null,
    ) {
        val result = try {
            apiClient.sendC2CMessage(
                credentials = credentials,
                targetOpenId = targetOpenId,
                markdownContent = reply.markdown,
                plainContent = reply.plainText,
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
        fun isAuthorizedSender(ownerOpenId: String, senderOpenId: String): Boolean =
            BotCommandRouter.isAuthorizedSender(ownerOpenId, senderOpenId)

        fun extractCommandToken(rawContent: String): String =
            BotCommandRouter.extractCommandToken(rawContent)

        fun parseCommand(rawContent: String): ParsedBotCommand =
            BotCommandRouter.parseCommand(rawContent)
    }
}
