package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.BotActionButton
import com.aliothmoon.maafw.bot.BotButtonStyle
import com.aliothmoon.maafw.bot.BotCommandReply
import com.aliothmoon.maafw.bot.BotCommandRequest
import com.aliothmoon.maafw.bot.BotCommandRouter
import com.aliothmoon.maafw.bot.BotControlPort
import com.aliothmoon.maafw.bot.BotMessageDeduplicator
import com.aliothmoon.maafw.bot.BotReplySeverity
import com.aliothmoon.maafw.bot.BotStatusProvider
import com.aliothmoon.maafw.i18n.UiText
import java.time.ZoneId

/** Phase U4 兼容别名：跨渠道指令载荷与按钮模型已统一收敛至 `com.aliothmoon.maafw.bot`。 */
typealias RemoteButtonStyle = BotButtonStyle
typealias RemoteReplySeverity = BotReplySeverity
typealias RemoteActionButton = BotActionButton
typealias RemoteCommandRequest = BotCommandRequest
typealias RemoteCommandReply = BotCommandReply

/**
 * 远程指令引擎兼容门面（零反向依赖 `notification/qqbot/`）。
 *
 * 所有指令解析、恒定时间鉴权、去重与分发均直接委托全平台唯一核心 [BotCommandRouter]。
 */
class RemoteCommandEngine(
    statusSnapshotProvider: BotStatusProvider,
    remoteControlPort: BotControlPort,
    appVersion: String,
    renderText: ((UiText) -> String)? = null,
    deduplicator: BotMessageDeduplicator = BotMessageDeduplicator(),
    zoneId: ZoneId = ZoneId.systemDefault(),
    router: BotCommandRouter? = null,
) {
    private val delegate: BotCommandRouter = router ?: BotCommandRouter(
        statusProvider = statusSnapshotProvider,
        controlPort = remoteControlPort,
        appVersion = appVersion,
        renderText = renderText,
        deduplicator = deduplicator,
        zoneId = zoneId,
    )

    suspend fun handle(request: RemoteCommandRequest): RemoteCommandReply? = delegate.handle(request)

    companion object {
        fun plainToTelegramHtml(
            title: String,
            plainText: String,
            expandableTail: Boolean = false,
        ): String = BotCommandRouter.plainToTelegramHtml(
            title = title,
            plainText = plainText,
            expandableTail = expandableTail,
        )
    }
}
