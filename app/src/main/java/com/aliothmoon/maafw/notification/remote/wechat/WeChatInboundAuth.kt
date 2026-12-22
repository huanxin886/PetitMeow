package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.bot.constantTimeEquals

/**
 * 微信 ClawBot 入站消息过滤与管理员鉴权模块（独立于协议层与指令执行层）。
 *
 * - 仅响应以 `/` 或全角 `\uFF0F` 开头的指令文本，忽略普通闲聊；
 * - 管理员身份校验委托 `bot/` 统一恒定时间字节比较 [constantTimeEquals]，消除重复实现；
 * - 严格要求实例编号从 `1..=N` 计数，拒绝 `0` 或负数。
 */
object WeChatInboundAuth {

    enum class BindingDecision {
        ALLOWED,
        CHANNEL_DISABLED,
        BINDING_REVOKED,
        OWNER_NOT_BOUND,
        UNAUTHORIZED_SENDER,
    }

    /** 仅当消息去除首尾空白后以 ASCII `/` 或全角 `／` (`\uFF0F`) 开头时视为远程指令。 */
    fun isSlashCommand(rawText: String?): Boolean {
        val trimmed = rawText?.trim().orEmpty()
        if (trimmed.isEmpty()) return false
        return trimmed.startsWith('/') || trimmed.startsWith('\uFF0F')
    }

    /** 规范化全角斜杠为标准 ASCII `/` 以便交由统一 `BotCommandRouter` 解析。 */
    fun normalizeCommandText(rawText: String): String {
        val trimmed = rawText.trim()
        return if (trimmed.startsWith('\uFF0F')) {
            "/" + trimmed.substring(1)
        } else {
            trimmed
        }
    }

    /** 恒定时间字符串比对（委托统一 [constantTimeEquals]）。 */
    fun isConstantTimeEqual(expected: String, actual: String): Boolean =
        constantTimeEquals(expected, actual)

    /** 在执行指令前与发送回复前均需复核开关、撤销状态与管理员绑定。 */
    fun verifyBinding(
        channelEnabled: Boolean,
        bindingRevoked: Boolean,
        boundOwnerId: String,
        senderId: String,
    ): BindingDecision {
        if (!channelEnabled) return BindingDecision.CHANNEL_DISABLED
        if (bindingRevoked) return BindingDecision.BINDING_REVOKED
        val owner = boundOwnerId.trim()
        if (owner.isEmpty()) return BindingDecision.OWNER_NOT_BOUND
        return if (isConstantTimeEqual(owner, senderId)) {
            BindingDecision.ALLOWED
        } else {
            BindingDecision.UNAUTHORIZED_SENDER
        }
    }

    /** 实例序号合法性校验（严格 1..=totalCount，拒绝 0）。 */
    fun isValidOneBasedInstanceIndex(index: Int, totalCount: Int): Boolean {
        return totalCount > 0 && index in 1..totalCount
    }
}
