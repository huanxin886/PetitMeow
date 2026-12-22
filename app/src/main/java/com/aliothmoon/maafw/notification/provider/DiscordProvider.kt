package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.NotificationSecretStore
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber

/**
 * Discord 机器人私信
 *
 * 两跳：先拿 bot token 为目标用户开一条私信频道，再往那个频道发消息。
 * 频道 id 不缓存——用户可能换 bot 或换收件人，缓存过期时的表现是「发到了别处」。
 * 结构化通知走 JSON Embed + `allowed_mentions: {"parse": []}`，附图内嵌 `attachment://screenshot.jpg`。
 */
class DiscordProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
    private val tokenStore: NotificationSecretStore? = null,
) : NotificationProvider {

    override val id = "Discord"

    override val supportsImage = true

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendLegacyInternal(title, content, image = null, settings = settingsManager.current())

    override suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult {
        val settings = settingsManager.current()
        return sendPrimaryWithTextFallback(
            sendWithImage = { sendLegacyInternal(title, content, image, settings) },
            sendTextOnly = { sendLegacyInternal(title, content, image = null, settings = settings) },
        )
    }

    override suspend fun send(
        report: NotificationReport,
        image: NotificationImage?,
        frozenSettings: NotificationSettings?,
        canAttachImage: (suspend () -> Boolean)?,
    ): NotificationSendResult = send(
        report = report,
        image = image,
        frozenSettings = frozenSettings,
        canAttachImage = canAttachImage,
        deliveryGuard = null,
    )

    override suspend fun send(
        report: NotificationReport,
        image: NotificationImage?,
        frozenSettings: NotificationSettings?,
        canAttachImage: (suspend () -> Boolean)?,
        deliveryGuard: NotificationDeliveryGuard?,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val settings = frozenSettings ?: settingsManager.current()
        val attachedImage = image?.takeIf { canAttachImage?.invoke() != false }
        if (attachedImage == null) {
            return sendEmbedInternal(
                payloadJson = NotificationChannelFormatters.formatDiscordEmbedJson(report),
                image = null,
                settings = settings,
                deliveryGuard = deliveryGuard,
            )
        }
        return sendPrimaryWithTextFallback(
            deliveryGuard = deliveryGuard,
            sendWithImage = {
                sendEmbedInternal(
                    payloadJson = NotificationChannelFormatters.formatDiscordEmbedJson(
                        report = report,
                        attachmentFileName = attachedImage.fileName,
                    ),
                    image = attachedImage,
                    settings = settings,
                    deliveryGuard = deliveryGuard,
                )
            },
            sendTextOnly = {
                sendEmbedInternal(
                    payloadJson = NotificationChannelFormatters.formatDiscordEmbedJson(report),
                    image = null,
                    settings = settings,
                    deliveryGuard = deliveryGuard,
                )
            },
        )
    }

    private fun resolveBotToken(settings: NotificationSettings): String? =
        tokenStore?.readSecretOrNull()?.takeIf(String::isNotBlank)
            ?: settings.discordBotToken.trim().takeIf(String::isNotEmpty)

    private suspend fun sendEmbedInternal(
        payloadJson: String,
        image: NotificationImage?,
        settings: NotificationSettings,
        deliveryGuard: NotificationDeliveryGuard? = null,
    ): NotificationSendResult {
        val botToken = resolveBotToken(settings)
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_token_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        val userId = settings.discordUserId.takeIf { it.isNotBlank() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_user_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        val channelId = when (val dm = createDmChannel(botToken, userId)) {
            is DmChannelResult.Success -> dm.channelId
            DmChannelResult.Rejected -> return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_dm_failed),
                evidenceOverride = DeliveryEvidence.Failed("dm_channel_rejected"),
            )
            DmChannelResult.NetworkError ->
                return NotificationSendResult.Transient(
                    uiTextOf(R.string.notification_err_network),
                    evidenceOverride = DeliveryEvidence.Unknown,
                )
        }
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val url = "https://discord.com/api/v9/channels/$channelId/messages"
        return try {
            if (image == null) {
                // Embed 必须走 JSON body，postForm 不支持 embeds 数组
                httpClient.post(url, payloadJson, headers = discordHeaders(botToken))
            } else {
                httpClient.postMultipart(url, discordEmbedMultipart(payloadJson, image), discordHeaders(botToken))
            }.use { response ->
                if (response.isSuccessful) {
                    NotificationSendResult.Success
                } else {
                    Timber.w("Discord rejected embed: HTTP %d", response.code)
                    if (response.code == 429 || response.code in 500..599) {
                        NotificationSendResult.Transient(
                            uiTextOf(R.string.notification_err_http_status, response.code),
                            evidenceOverride = DeliveryEvidence.Unknown,
                        )
                    } else {
                        NotificationSendResult.Failed(
                            uiTextOf(R.string.notification_err_http_status, response.code),
                            evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
                        )
                    }
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (abort: DeliveryAbortedByGuardException) {
            throw abort
        } catch (t: Throwable) {
            Timber.w("Discord send failed: %s", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    private suspend fun sendLegacyInternal(
        title: String,
        content: String,
        image: NotificationImage?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val botToken = resolveBotToken(settings)
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_token_empty),
            )
        val userId = settings.discordUserId.takeIf { it.isNotBlank() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_user_empty),
            )

        val channelId = when (val dm = createDmChannel(botToken, userId)) {
            is DmChannelResult.Success -> dm.channelId
            DmChannelResult.Rejected -> return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_dm_failed),
            )
            DmChannelResult.NetworkError ->
                return NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }

        val url = "https://discord.com/api/v9/channels/$channelId/messages"
        val text = "$title\n$content".fitChars(MAX_CONTENT_LENGTH)
        return try {
            if (image == null) {
                httpClient.postForm(url, mapOf("content" to text), discordHeaders(botToken))
            } else {
                httpClient.postMultipart(url, discordMultipart(text, image), discordHeaders(botToken))
            }.use { response ->
                if (response.isSuccessful) {
                    NotificationSendResult.Success
                } else {
                    Timber.w("Discord rejected legacy: HTTP %d", response.code)
                    if (response.code == 429 || response.code in 500..599) {
                        NotificationSendResult.Transient(
                            uiTextOf(R.string.notification_err_http_status, response.code),
                        )
                    } else {
                        NotificationSendResult.Failed(
                            uiTextOf(R.string.notification_err_http_status, response.code),
                        )
                    }
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("Discord send failed: %s", t.javaClass.simpleName)
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }
    }

    private suspend fun createDmChannel(botToken: String, userId: String): DmChannelResult {
        val body = providerJson.encodeToString(DiscordCreateChannelRequest(recipientId = userId))

        return try {
            httpClient.post(
                url = "https://discord.com/api/v9/users/@me/channels",
                body = body,
                headers = discordHeaders(botToken),
            ).use { response ->
                if (!response.isSuccessful) {
                    return@use if (response.code == 429 || response.code in 500..599) {
                        DmChannelResult.NetworkError
                    } else {
                        DmChannelResult.Rejected
                    }
                }

                val id = providerJson
                    .decodeFromString<DiscordCreateChannelResponse>(response.body.string()).id
                if (id != null) DmChannelResult.Success(id) else DmChannelResult.Rejected
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("Discord create DM channel failed: %s", t.javaClass.simpleName)
            DmChannelResult.NetworkError
        }
    }

    /** 不带 User-Agent 会被 Cloudflare 拦在门外 */
    private fun discordHeaders(botToken: String): Map<String, String> = mapOf(
        "Authorization" to "Bot $botToken",
        "User-Agent" to "DiscordBot",
    )

    private sealed interface DmChannelResult {
        data class Success(val channelId: String) : DmChannelResult
        data object Rejected : DmChannelResult
        data object NetworkError : DmChannelResult
    }

    @Serializable
    private data class DiscordCreateChannelRequest(
        @SerialName("recipient_id") val recipientId: String,
    )

    @Serializable
    private data class DiscordCreateChannelResponse(val id: String? = null)

    private companion object {
        /** content 上限，超了接口回 400 */
        const val MAX_CONTENT_LENGTH = 2000
    }
}
