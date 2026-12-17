package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.notification.remote.RemoteCommandReply

/**
 * 微信 ClawBot 渠道回复适配器：将渠道无关的 [RemoteCommandReply] 转为分段纯文本并逐段发送。
 *
 * 每段发送前均回调 [canSendNow] 复核渠道开关与绑定状态，防止停机或撤销后的越权外发。
 */
class WeChatReplyAdapter(
    private val apiClient: WeChatClawBotApiClient,
) {
    suspend fun deliverReply(
        baseUrl: String,
        botToken: String,
        recipientId: String,
        reply: RemoteCommandReply,
        canSendNow: () -> Boolean,
    ): WeChatSendResult {
        val bodyText = reply.plainText.ifBlank { reply.markdown }.trim()
        if (bodyText.isEmpty()) return WeChatSendResult(ok = true)

        val chunks = WeChatClawBotApiClient.chunkReplyText(bodyText, WeChatClawBotApiClient.MAX_CHUNK_CHARS)
        var lastResult = WeChatSendResult(ok = true)
        for (chunk in chunks) {
            if (!canSendNow()) {
                return WeChatSendResult(ok = false)
            }
            lastResult = apiClient.sendMessage(
                baseUrl = baseUrl,
                botToken = botToken,
                recipientId = recipientId,
                text = chunk,
            )
            if (!lastResult.ok) {
                return lastResult
            }
        }
        return lastResult
    }
}
