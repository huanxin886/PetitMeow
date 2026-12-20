package com.aliothmoon.maafw.notification

import java.security.MessageDigest

/**
 * R3 (#1074): 显式收件人 ID 与旧版索引回退收件人 ID 严格分域，避免跨类型碰撞或重复投递。
 */
sealed interface RecipientIdentity {
    val canonicalKey: String

    data class Explicit(val id: String) : RecipientIdentity {
        override val canonicalKey: String = "$EXPLICIT_PREFIX$id"
    }

    data class LegacyIndex(val index: Int) : RecipientIdentity {
        override val canonicalKey: String = "$LEGACY_PREFIX${index}$LEGACY_SUFFIX"
    }

    companion object {
        const val EXPLICIT_PREFIX = "__explicit__:"
        const val LEGACY_PREFIX = "__legacy_channel_idx_"
        const val LEGACY_SUFFIX = "__"

        fun fromExplicitOrLegacy(rawId: String?, fallbackIndex: Int): RecipientIdentity {
            val trimmed = rawId?.trim().orEmpty()
            return if (trimmed.isNotEmpty()) Explicit(trimmed) else LegacyIndex(fallbackIndex)
        }

        /**
         * 保留首次出现顺序去重；同时禁止同一显式 ID 与同名伪造的 legacy 键互相覆盖或重复出现。
         */
        fun <T> deduplicate(
            items: List<T>,
            idExtractor: (index: Int, item: T) -> RecipientIdentity,
        ): List<Pair<RecipientIdentity, T>> {
            val seenKeys = LinkedHashSet<String>()
            val result = ArrayList<Pair<RecipientIdentity, T>>(items.size)
            for ((idx, item) in items.withIndex()) {
                val identity = idExtractor(idx, item)
                if (seenKeys.add(identity.canonicalKey)) {
                    result.add(identity to item)
                }
            }
            return result
        }
    }
}

/**
 * Astra 05-05 单个推送渠道在运行启动时刻的冻结快照
 *
 * [destinationFingerprint] 仅保存目标路由/凭据的 SHA-256 十六进制摘要；
 * 重写 [toString] 彻底阻断任何日志意外回显明文密钥、Token 或收件人地址。
 */
data class ProviderSnapshot(
    val id: String,
    val destinationFingerprint: String,
    val frozenSettings: NotificationSettings,
    val supportsImage: Boolean,
) {
    override fun toString(): String =
        "ProviderSnapshot(id=$id, supportsImage=$supportsImage, fingerprint=${destinationFingerprint.take(12)})"
}

/**
 * Astra 05-05 单轮运行的通知与附图原子许可
 *
 * 在 `NotificationHook.engage`（运行开始前）一次性冻结：
 * - 允许自动推送的渠道清单及各自的收件人指纹 + 不可变配置快照；
 * - 启动时刻是否授权截取并发送完成截图。
 *
 * 收尾抓图、外部发信、以及先文后图渠道的二次发图均严格校验 `start ∩ current` 交集：
 * - 运行期间新启用或修改了目标收件人的渠道，绝不接收旧轮次待发报告或旧截图；
 * - 运行期间关闭附图或停用渠道时，立即取消抓图或丢弃附件；
 * - 实际发送全程透传冻结的 [ProviderSnapshot.frozenSettings]，彻底杜绝二次读盘串投。
 */
data class NotificationRunPermit(
    val runId: String,
    val startedAtMs: Long,
    val initialSettings: NotificationSettings,
    val initialImageAuthorized: Boolean,
    val initialRecipients: Map<String, ProviderSnapshot>,
    val secretFingerprintProvider: ((String) -> String)? = null,
) {
    /**
     * 计算 `start ∩ current` 允许投递的渠道快照（保持启动时的发送顺序）。
     * 仅当渠道在启动时已启用自动推送、当前仍处于启用且未暂停自动推送、
     * 且收件人/路由指纹完全一致时才放行，且仍返回启动时冻结的 [ProviderSnapshot]。
     */
    fun intersectRecipients(current: NotificationSettings): List<ProviderSnapshot> {
        val currentAutoIds = current.autoPushProviderIds().toSet()
        return initialRecipients.values.filter { snap ->
            snap.id in currentAutoIds &&
                snap.destinationFingerprint == destinationFingerprint(snap.id, current, secretFingerprintProvider)
        }
    }

    /** 抓图前与发图前交集校验：启动已授权、当前仍开附图与完成推送、且存在合法交集发图渠道。 */
    fun canAttachScreenshot(current: NotificationSettings): Boolean {
        if (!initialImageAuthorized) return false
        if (!current.attachScreenshot.toPrefBoolean()) return false
        if (!current.sendOnComplete.toPrefBoolean(default = true)) return false
        return intersectRecipients(current).any { it.supportsImage }
    }

    /** 单渠道二次发图（如 Telegram sendPhoto / KOOK image）前的最终交集复核。 */
    fun canAttachImageFor(providerId: String, current: NotificationSettings): Boolean {
        if (!initialImageAuthorized) return false
        if (!current.attachScreenshot.toPrefBoolean()) return false
        if (!current.sendOnComplete.toPrefBoolean(default = true)) return false
        val snap = initialRecipients[providerId] ?: return false
        if (!snap.supportsImage) return false
        return providerId in current.autoPushProviderIds() &&
            snap.destinationFingerprint == destinationFingerprint(providerId, current, secretFingerprintProvider)
    }

    override fun toString(): String =
        "NotificationRunPermit(runId=$runId, startedAtMs=$startedAtMs, initialImageAuthorized=$initialImageAuthorized, recipients=${initialRecipients.keys})"

    companion object {
        private const val FIELD_SEP = "\u001F"

        /**
         * 为指定渠道生成目标端点/凭据的不可逆 SHA-256 指纹。
         * 任何目标地址、收件人、Token、群号或路由开关变更都会产生不同指纹。
         */
        fun destinationFingerprint(
            providerId: String,
            settings: NotificationSettings,
            secretFingerprintProvider: ((String) -> String)? = null,
        ): String {
            val parts = when (providerId) {
                "ServerChan" -> listOf(providerId, settings.serverChanSendKey.trim())
                "Telegram" -> listOf(
                    providerId,
                    settings.telegramBotToken.trim(),
                    settings.telegramChatId.trim(),
                    settings.telegramTopicId.trim(),
                )
                "Discord" -> listOf(
                    providerId,
                    settings.discordBotToken.trim(),
                    settings.discordUserId.trim(),
                )
                "Discord Webhook" -> listOf(providerId, settings.discordWebhookUrl.trim())
                "DingTalk" -> listOf(
                    providerId,
                    settings.dingTalkAccessToken.trim(),
                    settings.dingTalkSecret.trim(),
                )
                "KOOK" -> listOf(
                    providerId,
                    settings.kookBotToken.trim(),
                    settings.kookTargetId.trim(),
                    settings.kookDirectMessage.toPrefBoolean().toString(),
                )
                "SMTP" -> listOf(
                    providerId,
                    settings.smtpServer.trim(),
                    settings.smtpPort.trim(),
                    settings.smtpUseSsl.toPrefBoolean().toString(),
                    settings.smtpRequireAuthentication.toPrefBoolean().toString(),
                    settings.smtpUser.trim(),
                    settings.smtpPassword,
                    settings.smtpFrom.trim(),
                    settings.smtpTo.trim(),
                )
                "Bark" -> listOf(
                    providerId,
                    settings.barkServer.trim().trimEnd('/'),
                    settings.barkSendKey.trim(),
                )
                "Qmsg" -> listOf(
                    providerId,
                    settings.qmsgServer.trim().trimEnd('/'),
                    settings.qmsgKey.trim(),
                    settings.qmsgUser.trim(),
                    settings.qmsgBot.trim(),
                )
                "QmsgV3" -> listOf(
                    providerId,
                    settings.qmsgV3Key.trim(),
                    settings.qmsgV3Group.trim(),
                )
                "Gotify" -> listOf(
                    providerId,
                    settings.gotifyServer.trim().trimEnd('/'),
                    settings.gotifyToken.trim(),
                )
                "CustomWebhook" -> listOf(
                    providerId,
                    settings.customWebhookUrl.trim(),
                    settings.customWebhookHeaders.trim(),
                    settings.customWebhookBody.trim(),
                )
                "QQBot" -> listOf(
                    providerId,
                    settings.qqBotAppId.trim(),
                    settings.qqBotOwnerOpenId.trim(),
                    settings.qqBotSandbox.toPrefBoolean().toString(),
                    settings.qqBotMarkdownMode.trim().lowercase(),
                    settings.qqBotMarkdownTemplateId.trim(),
                    secretFingerprintProvider?.invoke(providerId).orEmpty(),
                )
                "WeChatClawBot" -> listOf(
                    providerId,
                    settings.wechatApiBaseUrl.trim().trimEnd('/'),
                    settings.wechatOwnerUserId.trim(),
                    secretFingerprintProvider?.invoke(providerId).orEmpty(),
                )
                else -> listOf(providerId)
            }
            return sha256Hex(parts.joinToString(FIELD_SEP))
        }

        private fun sha256Hex(input: String): String {
            val digest = MessageDigest.getInstance("SHA-256").digest(input.toByteArray(Charsets.UTF_8))
            return buildString(digest.size * 2) {
                for (b in digest) {
                    val v = b.toInt() and 0xFF
                    append(HEX_CHARS[v ushr 4])
                    append(HEX_CHARS[v and 0x0F])
                }
            }
        }

        private const val HEX_CHARS = "0123456789abcdef"
    }
}
