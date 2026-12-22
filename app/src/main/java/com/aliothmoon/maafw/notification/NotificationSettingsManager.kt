package com.aliothmoon.maafw.notification

import android.content.Context
import androidx.datastore.core.DataStore
import androidx.datastore.core.handlers.ReplaceFileCorruptionHandler
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.emptyPreferences
import androidx.datastore.preferences.preferencesDataStore
import com.aliothmoon.maafw.bot.BotTokenVault
import com.aliothmoon.maafw.security.CredentialCipher
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplateConfig
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import io.github.huanxin886.petitmeow.core.notification.NotificationThrottleRule
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import io.github.huanxin886.petitmeow.core.notification.UnifiedNotificationPolicyConfig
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
    private val botTokenVault: BotTokenVault? = null,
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

        private data class DecryptionOutcome(
            val settings: NotificationSettings,
            val needsMigration: Boolean,
            val failedFields: Set<String>,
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
            val outcome = decryptSecretsWithAudit(stored, cipher)
            return outcome.settings to outcome.needsMigration
        }

        private fun decryptSecretsWithAudit(
            stored: NotificationSettings,
            cipher: CredentialCipher,
        ): DecryptionOutcome {
            var needsMigration = false
            val failedFields = LinkedHashSet<String>()
            fun dec(field: String, raw: String): String {
                if (raw.isEmpty()) return ""
                val res = try {
                    cipher.decryptDetailed(raw)
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.e(e, "Failed to decrypt notification credential field=%s", field)
                    failedFields += field
                    return ""
                }
                if (res.migratedFromLegacyPlaintext) needsMigration = true
                return res.plaintext
            }
            val decrypted = stored.copy(
                serverChanSendKey = dec("serverChanSendKey", stored.serverChanSendKey),
                discordBotToken = dec("discordBotToken", stored.discordBotToken),
                discordWebhookUrl = dec("discordWebhookUrl", stored.discordWebhookUrl),
                smtpPassword = dec("smtpPassword", stored.smtpPassword),
                barkSendKey = dec("barkSendKey", stored.barkSendKey),
                telegramBotToken = dec("telegramBotToken", stored.telegramBotToken),
                dingTalkAccessToken = dec("dingTalkAccessToken", stored.dingTalkAccessToken),
                dingTalkSecret = dec("dingTalkSecret", stored.dingTalkSecret),
                kookBotToken = dec("kookBotToken", stored.kookBotToken),
                qmsgKey = dec("qmsgKey", stored.qmsgKey),
                qmsgV3Key = dec("qmsgV3Key", stored.qmsgV3Key),
                gotifyToken = dec("gotifyToken", stored.gotifyToken),
                customWebhookUrl = dec("customWebhookUrl", stored.customWebhookUrl),
                customWebhookHeaders = dec("customWebhookHeaders", stored.customWebhookHeaders),
            )
            return DecryptionOutcome(decrypted, needsMigration, failedFields)
        }

        /**
         * 当某字段发生解密异常时，若调用方未主动改写该字段（维持空串），
         * 则保留磁盘原有密文，避免单次瞬态 Keystore 失败在部分更新或迁移时永久抹除其他渠道凭据。
         */
        private fun preserveUndecryptedFields(
            encryptedNext: NotificationSettings,
            stored: NotificationSettings,
            failedFields: Set<String>,
        ): NotificationSettings {
            if (failedFields.isEmpty()) return encryptedNext
            fun keep(field: String, nextVal: String, storedVal: String): String =
                if (field in failedFields && nextVal.isEmpty()) storedVal else nextVal
            return encryptedNext.copy(
                serverChanSendKey = keep("serverChanSendKey", encryptedNext.serverChanSendKey, stored.serverChanSendKey),
                discordBotToken = keep("discordBotToken", encryptedNext.discordBotToken, stored.discordBotToken),
                discordWebhookUrl = keep("discordWebhookUrl", encryptedNext.discordWebhookUrl, stored.discordWebhookUrl),
                smtpPassword = keep("smtpPassword", encryptedNext.smtpPassword, stored.smtpPassword),
                barkSendKey = keep("barkSendKey", encryptedNext.barkSendKey, stored.barkSendKey),
                telegramBotToken = keep("telegramBotToken", encryptedNext.telegramBotToken, stored.telegramBotToken),
                dingTalkAccessToken = keep("dingTalkAccessToken", encryptedNext.dingTalkAccessToken, stored.dingTalkAccessToken),
                dingTalkSecret = keep("dingTalkSecret", encryptedNext.dingTalkSecret, stored.dingTalkSecret),
                kookBotToken = keep("kookBotToken", encryptedNext.kookBotToken, stored.kookBotToken),
                qmsgKey = keep("qmsgKey", encryptedNext.qmsgKey, stored.qmsgKey),
                qmsgV3Key = keep("qmsgV3Key", encryptedNext.qmsgV3Key, stored.qmsgV3Key),
                gotifyToken = keep("gotifyToken", encryptedNext.gotifyToken, stored.gotifyToken),
                customWebhookUrl = keep("customWebhookUrl", encryptedNext.customWebhookUrl, stored.customWebhookUrl),
                customWebhookHeaders = keep("customWebhookHeaders", encryptedNext.customWebhookHeaders, stored.customWebhookHeaders),
            )
        }

        /** 事务内迁移历史明文凭据：重读最新磁盘快照，仅加密明文字段并保留任何解密失败字段的原密文。 */
        internal fun migrateStoredSecrets(
            stored: NotificationSettings,
            cipher: CredentialCipher,
        ): NotificationSettings {
            val latestOutcome = decryptSecretsWithAudit(stored, cipher)
            if (!latestOutcome.needsMigration) return stored
            return preserveUndecryptedFields(
                encryptedNext = encryptSecrets(latestOutcome.settings, cipher),
                stored = stored,
                failedFields = latestOutcome.failedFields,
            )
        }

        /** 事务内合并写入：加密 [nextPlain] 并对未改写的解密失败字段保留磁盘原密文。 */
        internal fun mergeForWrite(
            stored: NotificationSettings,
            nextPlain: NotificationSettings,
            cipher: CredentialCipher,
        ): NotificationSettings {
            val outcome = decryptSecretsWithAudit(stored, cipher)
            val encryptedNext = encryptSecrets(nextPlain, cipher)
            return preserveUndecryptedFields(encryptedNext, stored, outcome.failedFields)
        }
    }

    val settings: Flow<NotificationSettings> =
        with(NotificationSettingsSchema) { context.notificationDataStore.flow }.map { raw ->
            val outcome = decryptSecretsWithAudit(raw, cipher)
            if (outcome.needsMigration) {
                try {
                    with(NotificationSettingsSchema) {
                        context.notificationDataStore.update { stored ->
                            migrateStoredSecrets(stored, cipher)
                        }
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.e(e, "Failed to migrate legacy plaintext notification secrets")
                }
            }
            var resolved = outcome.settings
            val vault = botTokenVault
            if (vault != null && vault.hasPendingLegacyTokens(resolved)) {
                try {
                    val report = vault.migrateLegacyTokensIfNeeded(resolved) { transform ->
                        with(NotificationSettingsSchema) {
                            context.notificationDataStore.update { stored ->
                                val latest = decryptSecretsWithAudit(stored, cipher)
                                val encryptedNext = encryptSecrets(transform(latest.settings), cipher)
                                preserveUndecryptedFields(encryptedNext, stored, latest.failedFields)
                            }
                        }
                    }
                    if (report.clearedLegacyPlatforms.isNotEmpty()) {
                        resolved = resolved.copy(
                            telegramBotToken = if (com.aliothmoon.maafw.bot.BotPlatformIds.TELEGRAM in report.clearedLegacyPlatforms) "" else resolved.telegramBotToken,
                            discordBotToken = if (com.aliothmoon.maafw.bot.BotPlatformIds.DISCORD in report.clearedLegacyPlatforms) "" else resolved.discordBotToken,
                            kookBotToken = if (com.aliothmoon.maafw.bot.BotPlatformIds.KOOK in report.clearedLegacyPlatforms) "" else resolved.kookBotToken,
                        )
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.w(e, "Failed to migrate legacy bot tokens to BotTokenVault; keeping fallback")
                }
            }
            resolved
        }

    suspend fun current(): NotificationSettings = settings.first()

    suspend fun update(new: NotificationSettings) =
        with(NotificationSettingsSchema) {
            context.notificationDataStore.update { stored ->
                mergeForWrite(stored, new, cipher)
            }
        }

    suspend fun update(transform: (NotificationSettings) -> NotificationSettings) =
        with(NotificationSettingsSchema) {
            context.notificationDataStore.update { stored ->
                val outcome = decryptSecretsWithAudit(stored, cipher)
                val encryptedNext = encryptSecrets(transform(outcome.settings), cipher)
                preserveUndecryptedFields(encryptedNext, stored, outcome.failedFields)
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

/** 完成推送附图是否自动涂黑右下角 UID（默认开启，老配置无此键时自动回落 true 保护隐私）。 */
fun NotificationSettings.shouldMaskNotificationScreenshotUid(): Boolean =
    maskNotificationScreenshotUid.toPrefBoolean(default = true)

/**
 * 解析 [NotificationSettings] 为权威统一通知策略配置：
 * - 当 `unifiedPolicyJson` 非空时直接作为单一权威源，消除顶层默认值回退覆盖歧义；
 * - 当 `unifiedPolicyJson` 为空（老配置升级）时按顶层历史字段平滑构造，100% 兼容旧行为。
 */
fun NotificationSettings.resolvedUnifiedPolicy(): UnifiedNotificationPolicyConfig {
    if (unifiedPolicyJson.isNotBlank()) {
        return UnifiedNotificationPolicyConfig.fromJsonOrDefault(unifiedPolicyJson).normalized()
    }
    val explicitPreset = templatePreset.trim()
    val effectivePreset = when {
        explicitPreset.equals(NotificationTemplatePreset.CUSTOM.wireName, ignoreCase = true) ->
            NotificationTemplatePreset.CUSTOM
        explicitPreset.equals(NotificationTemplatePreset.DETAILED.wireName, ignoreCase = true) ->
            NotificationTemplatePreset.DETAILED
        explicitPreset.equals(NotificationTemplatePreset.COMPACT.wireName, ignoreCase = true) ->
            NotificationTemplatePreset.COMPACT
        compactReport.toPrefBoolean() -> NotificationTemplatePreset.COMPACT
        explicitPreset.isNotEmpty() -> NotificationTemplatePreset.fromWire(explicitPreset)
        else -> NotificationTemplatePreset.DEFAULT
    }
    val effectiveBrand = brandPrefix.trim().take(32)
        .ifEmpty { TaskNotificationTemplateEngine.DEFAULT_BRAND }
    return UnifiedNotificationPolicyConfig(
        throttle = NotificationThrottleRule(
            progressIntervalMin = ProgressNotifyInterval.parse(progressNotifyIntervalMinutes),
        ),
        template = NotificationTemplateConfig(
            preset = effectivePreset,
            brand = effectiveBrand,
            customTitleTemplate = customTitleTemplate,
            customBodyTemplate = customBodyTemplate,
        ),
        sendOnStart = sendOnStart.toPrefBoolean(default = false),
        externalAlertPushEnabled = externalAlertPushEnabled.toPrefBoolean(default = false),
        externalTimeLimitPushEnabled = externalTimeLimitPushEnabled.toPrefBoolean(default = false),
    ).normalized()
}

/** 原子更新统一通知策略并同步回写顶层镜像字段，确保新旧读取路径始终一致。 */
fun NotificationSettings.withUnifiedPolicy(
    transform: (UnifiedNotificationPolicyConfig) -> UnifiedNotificationPolicyConfig,
): NotificationSettings {
    val next = transform(resolvedUnifiedPolicy()).normalized()
    return copy(
        unifiedPolicyJson = next.toJson(),
        sendOnStart = next.sendOnStart.toString(),
        externalAlertPushEnabled = next.externalAlertPushEnabled.toString(),
        externalTimeLimitPushEnabled = next.externalTimeLimitPushEnabled.toString(),
        brandPrefix = next.template.effectiveBrand(),
        templatePreset = next.template.preset.wireName,
        customTitleTemplate = next.template.customTitleTemplate,
        customBodyTemplate = next.template.customBodyTemplate,
        progressNotifyIntervalMinutes = ProgressNotifyInterval.normalize(next.throttle.progressIntervalMin).toString(),
        compactReport = (next.template.preset == NotificationTemplatePreset.COMPACT).toString(),
    )
}
