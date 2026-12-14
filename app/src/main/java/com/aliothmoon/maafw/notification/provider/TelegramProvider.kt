package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import okhttp3.MultipartBody
import timber.log.Timber

class TelegramProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "Telegram"

    override val supportsImage = true

    /** sendPhoto 的 caption 只有 1024 字，放不下日志，文字和图片分两条发 */
    override suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult {
        val settings = settingsManager.current()
        return sendPrimaryThenAttach(
            sendPrimary = { sendMessage(text = "$title: $content".fitChars(MAX_TEXT_LENGTH), parseMode = null, settings = settings) },
            attach = { sendPhoto(image, settings) },
        )
    }

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendMessage(
            text = "$title: $content".fitChars(MAX_TEXT_LENGTH),
            parseMode = null,
            settings = settingsManager.current(),
        )

    /**
     * 结构化通知采用 `parse_mode = HTML`；全程透传同一份 [frozenSettings]（绝不二次读盘），
     * 并在发图前再次复核 [canAttachImage]（Astra 05-05）。
     */
    override suspend fun send(
        report: NotificationReport,
        image: NotificationImage?,
        frozenSettings: NotificationSettings?,
        canAttachImage: (suspend () -> Boolean)?,
    ): NotificationSendResult {
        val settings = frozenSettings ?: settingsManager.current()
        val payload = NotificationChannelFormatters.formatTelegramHtml(report)
        if (image == null) {
            return sendMessage(text = payload.text, parseMode = payload.parseMode, settings = settings)
        }
        return sendPrimaryThenAttach(
            sendPrimary = { sendMessage(text = payload.text, parseMode = payload.parseMode, settings = settings) },
            canAttachImage = canAttachImage,
            attach = { sendPhoto(image, settings) },
        )
    }

    private suspend fun sendPhoto(image: NotificationImage, settings: NotificationSettings) {
        val botToken = settings.telegramBotToken.takeIf { it.isNotEmpty() } ?: return
        val chatId = settings.telegramChatId.takeIf { it.isNotEmpty() } ?: return
        val body = MultipartBody.Builder()
            .setType(MultipartBody.FORM)
            .addFormDataPart("chat_id", chatId)
            .apply {
                settings.telegramTopicId.takeIf { it.isNotEmpty() }?.let { addFormDataPart("message_thread_id", it) }
            }
            .addFormDataPart("photo", image.fileName, image.toRequestBody())
            .build()
        runCatching {
            httpClient.postMultipart("https://api.telegram.org/bot$botToken/sendPhoto", body)
                .use { response ->
                    val responseBody = response.body.string()
                    val ok = runCatching { providerJson.decodeFromString<TelegramResponse>(responseBody).ok }
                        .getOrDefault(false)
                    if (!response.isSuccessful || !ok) {
                        Timber.w("Telegram sendPhoto rejected: HTTP %d, body=%s", response.code, responseBody)
                    }
                }
        }.onFailure { Timber.e(it, "Telegram sendPhoto failed") }
    }

    private suspend fun sendMessage(
        text: String,
        parseMode: String?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val botToken = settings.telegramBotToken.takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_telegram_token_empty),
            )
        val chatId = settings.telegramChatId.takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_telegram_chat_empty),
            )

        val url = "https://api.telegram.org/bot$botToken/sendMessage"
        val body = providerJson.encodeToString(
            TelegramRequest(
                chatId = chatId,
                text = text,
                parseMode = parseMode,
                messageThreadId = settings.telegramTopicId.takeIf { it.isNotEmpty() },
            ),
        )

        return runCatching {
            httpClient.post(url, body).use { response ->
                val responseBody = response.body.string()
                if (response.isSuccessful &&
                    providerJson.decodeFromString<TelegramResponse>(responseBody).ok
                ) {
                    NotificationSendResult.Success
                } else {
                    Timber.w("Telegram rejected: HTTP %d, body=%s", response.code, responseBody)
                    NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_http_status, response.code),
                    )
                }
            }
        }.getOrElse {
            Timber.e(it, "Telegram send failed")
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }
    }

    @Serializable
    private data class TelegramRequest(
        @SerialName("chat_id") val chatId: String,
        val text: String,
        @SerialName("parse_mode") val parseMode: String? = null,
        @SerialName("message_thread_id") val messageThreadId: String? = null,
    )

    @Serializable
    private data class TelegramResponse(val ok: Boolean = false)

    private companion object {
        /** sendMessage 的 text 上限，超了直接 400 整条发不出去 */
        const val MAX_TEXT_LENGTH = 4096
    }
}
