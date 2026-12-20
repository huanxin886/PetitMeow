package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.remote.RemoteCommandReply

/**
 * 微信 ClawBot 渠道回复适配器：将渠道无关的 [RemoteCommandReply] 转为分段纯文本并逐段发送。
 *
 * 每段发送前均回调 [canSendNow] 复核渠道开关与绑定状态，防止停机或撤销后的越权外发；
 * 若多段发送中途失败或被取消，保留已受理段数产出 [DeliveryEvidence.Partial]（R5）。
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
        for ((idx, chunk) in chunks.withIndex()) {
            if (!canSendNow()) {
                val evidence = if (idx > 0) {
                    DeliveryEvidence.Partial(idx, chunks.size)
                } else {
                    DeliveryEvidence.Failed("aborted")
                }
                return WeChatSendResult(ok = false, errorCode = "aborted", evidence = evidence)
            }
            lastResult = apiClient.sendMessage(
                baseUrl = baseUrl,
                botToken = botToken,
                recipientId = recipientId,
                text = chunk,
            )
            if (!lastResult.ok) {
                return if (idx > 0) {
                    lastResult.copy(evidence = DeliveryEvidence.Partial(idx, chunks.size))
                } else {
                    lastResult
                }
            }
        }
        return lastResult
    }
}
