package com.aliothmoon.maafw.notification

import android.content.Context
import androidx.datastore.core.DataStore
import androidx.datastore.core.handlers.ReplaceFileCorruptionHandler
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.emptyPreferences
import androidx.datastore.preferences.preferencesDataStore
import com.aliothmoon.maafw.security.CredentialCipher
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.map
import timber.log.Timber

/**
 * [NotificationSettings] 的唯一读写入口
 *
 * 与 [com.aliothmoon.maafw.settings.AppSettingsManager] 不同，这里**不做阻塞首读**：
 * 那边有 `() -> RemoteBackend` 这类拿不到挂起点的同步调用方，而推送的读取全在协程里
 * （provider 的 send、NotificationCenter 的收尾、ViewModel 的 stateIn），
 * 不必为它在启动路径上再压一次 DataStore 的同步读。
 *
 * 05-08：所有通知渠道密钥字段均经 [CredentialCipher] 加密落盘，读取时透明解密并自动迁移历史明文。
 */
class NotificationSettingsManager(
    private val context: Context,
    private val cipher: CredentialCipher = CredentialCipher.default(),
) {

    companion object {
        // 文件坏了不兜就抛 CorruptionException，每次推送都在这里失败；回落默认值
        private val Context.notificationDataStore: DataStore<Preferences> by
        preferencesDataStore(
            name = "notification_settings",
            corruptionHandler = ReplaceFileCorruptionHandler {
                Timber.e(it, "Notification settings file corrupted; resetting to defaults")
                emptyPreferences()
            },
        )

        /** 05-08：加密所有通知渠道敏感凭据字段后再写盘。 */
        internal fun encryptSecrets(
            settings: NotificationSettings,
            cipher: CredentialCipher,
        ): NotificationSettings = settings.copy(
            serverChanSendKey = cipher.encrypt(settings.serverChanSendKey),
            discordBotToken = cipher.encrypt(settings.discordBotToken),
            discordWebhookUrl = cipher.encrypt(settings.discordWebhookUrl),
            smtpPassword = cipher.encrypt(settings.smtpPassword),
            barkSendKey = cipher.encrypt(settings.barkSendKey),
            telegramBotToken = cipher.encrypt(settings.telegramBotToken),
            dingTalkAccessToken = cipher.encrypt(settings.dingTalkAccessToken),
            dingTalkSecret = cipher.encrypt(settings.dingTalkSecret),
            kookBotToken = cipher.encrypt(settings.kookBotToken),
            qmsgKey = cipher.encrypt(settings.qmsgKey),
            qmsgV3Key = cipher.encrypt(settings.qmsgV3Key),
            gotifyToken = cipher.encrypt(settings.gotifyToken),
            customWebhookUrl = cipher.encrypt(settings.customWebhookUrl),
            customWebhookHeaders = cipher.encrypt(settings.customWebhookHeaders),
        )

        /** 05-08：解密通知渠道敏感凭据；若发现历史明文则置位第二个返回值通知上层透明迁移。 */
        internal fun decryptSecrets(
            stored: NotificationSettings,
            cipher: CredentialCipher,
        ): Pair<NotificationSettings, Boolean> {
            var needsMigration = false
            fun dec(raw: String): String {
                if (raw.isEmpty()) return ""
                val res = try {
                    cipher.decryptDetailed(raw)
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.w(e, "Failed to decrypt notification credential; returning empty")
                    return ""
                }
                if (res.migratedFromLegacyPlaintext) needsMigration = true
                return res.plaintext
            }
            val decrypted = stored.copy(
                serverChanSendKey = dec(stored.serverChanSendKey),
                discordBotToken = dec(stored.discordBotToken),
                discordWebhookUrl = dec(stored.discordWebhookUrl),
                smtpPassword = dec(stored.smtpPassword),
                barkSendKey = dec(stored.barkSendKey),
                telegramBotToken = dec(stored.telegramBotToken),
                dingTalkAccessToken = dec(stored.dingTalkAccessToken),
                dingTalkSecret = dec(stored.dingTalkSecret),
                kookBotToken = dec(stored.kookBotToken),
                qmsgKey = dec(stored.qmsgKey),
                qmsgV3Key = dec(stored.qmsgV3Key),
                gotifyToken = dec(stored.gotifyToken),
                customWebhookUrl = dec(stored.customWebhookUrl),
                customWebhookHeaders = dec(stored.customWebhookHeaders),
            )
            return decrypted to needsMigration
        }
    }

    val settings: Flow<NotificationSettings> =
        with(NotificationSettingsSchema) { context.notificationDataStore.flow }.map { raw ->
            val (decrypted, needsMigration) = decryptSecrets(raw, cipher)
            if (needsMigration) {
                try {
                    with(NotificationSettingsSchema) {
                        context.notificationDataStore.update(encryptSecrets(decrypted, cipher))
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.w(e, "Failed to migrate legacy plaintext notification secrets")
                }
            }
            decrypted
        }

    suspend fun current(): NotificationSettings = settings.first()

    suspend fun update(new: NotificationSettings) =
        with(NotificationSettingsSchema) {
            context.notificationDataStore.update(encryptSecrets(new, cipher))
        }

    suspend fun update(transform: (NotificationSettings) -> NotificationSettings) =
        with(NotificationSettingsSchema) {
            context.notificationDataStore.update { stored ->
                val (decrypted, _) = decryptSecrets(stored, cipher)
                encryptSecrets(transform(decrypted), cipher)
            }
        }
}

/** 逗号分隔的已启用渠道 id；空串要滤掉，否则会多出一个 id 为 "" 的渠道 */
fun NotificationSettings.enabledProviderIds(): List<String> =
    enabledProviders.split(",").map(String::trim).filter(String::isNotBlank)

/** 逗号分隔的「暂停自动推送」渠道 id；仍保留在 [enabledProviderIds] 中以便发送测试通知 */
fun NotificationSettings.pausedAutoProviderIds(): Set<String> =
    pausedAutoProviders.split(",").map(String::trim).filter(String::isNotBlank).toSet()

/** 实际参与自动推送的渠道 id（保持启用顺序，剔除用户单独暂停自动推送的渠道） */
fun NotificationSettings.autoPushProviderIds(): List<String> {
    val paused = pausedAutoProviderIds()
    return enabledProviderIds().filterNot { it in paused }
}

/** 定时进度汇报间隔的合法区间与默认档位（与时长上限同口径，异常读盘值安全回落默认 30 分钟）。 */
object ProgressNotifyInterval {
    const val DEFAULT_MINUTES = 30
    const val MIN_MINUTES = 1
    const val MAX_MINUTES = 1440
    val PRESET_MINUTES: List<Int> = listOf(15, 30, 60, 120)

    fun normalize(minutes: Int): Int = minutes.coerceIn(MIN_MINUTES, MAX_MINUTES)

    fun parse(raw: String): Int =
        raw.trim().toIntOrNull()?.takeIf { it in MIN_MINUTES..MAX_MINUTES } ?: DEFAULT_MINUTES
}

/** 盘上是历史遗留或手改的非法值时按 false 处理，不让读取本身抛异常 */
fun String.toPrefBoolean(default: Boolean = false): Boolean =
    toBooleanStrictOrNull() ?: default
