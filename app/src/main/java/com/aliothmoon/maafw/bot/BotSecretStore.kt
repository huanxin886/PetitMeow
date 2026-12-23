package com.aliothmoon.maafw.bot

import android.content.Context
import android.content.SharedPreferences
import com.aliothmoon.maafw.ai.AndroidKeystoreSecretCipher
import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.notification.NotificationSettings
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/** 远程通知凭据专用轻量键值对抽象：生产委托独立 [SharedPreferences] 同步 `commit()`，单测注入 [InMemoryKeyValueStore]。 */
interface KeyValueStore {
    fun getString(key: String): String?
    fun putString(key: String, value: String): Boolean
    fun remove(key: String): Boolean
}

/** 独立于 DataStore 与云备份的 SharedPreferences 后端（[prefsName] 须已在备份排除规则中声明，写删走同步 `commit()`）。 */
class SharedPrefsKeyValueStore(context: Context, prefsName: String) : KeyValueStore {
    private val prefs: SharedPreferences =
        context.applicationContext.getSharedPreferences(prefsName, Context.MODE_PRIVATE)

    override fun getString(key: String): String? = prefs.getString(key, null)
    override fun putString(key: String, value: String): Boolean = prefs.edit().putString(key, value).commit()
    override fun remove(key: String): Boolean = prefs.edit().remove(key).commit()
}

/** 线程安全的纯内存实现，供 JVM 单测使用（支持 [failWrites] 模拟磁盘 commit 失败）。 */
class InMemoryKeyValueStore(
    @Volatile var failWrites: Boolean = false,
) : KeyValueStore {
    private val map = LinkedHashMap<String, String>()
    override fun getString(key: String): String? = synchronized(map) { map[key] }
    override fun putString(key: String, value: String): Boolean = synchronized(map) {
        if (failWrites) return@synchronized false
        map[key] = value
        true
    }
    override fun remove(key: String): Boolean = synchronized(map) {
        if (failWrites) return@synchronized false
        map.remove(key)
        true
    }
}

/**
 * 远程通知渠道单密钥加密凭据库通用内核（QQ / 微信 / Telegram / Discord / KOOK 统一复用）。
 * 对外仅暴露存在态与不可逆 SHA-256 短指纹，绝不向 UI 或日志泄露明文。
 */
class NotificationSecretStore(
    private val kvStore: KeyValueStore,
    private val cipher: SecretCipher,
    private val sealedKey: String,
    private val fingerprintKey: String,
    private val fingerprintHexLength: Int,
    private val logTag: String,
    private val backfillFingerprintOnInit: Boolean = true,
) {
    private val lock = Any()
    private val _hasSecret = MutableStateFlow(!kvStore.getString(sealedKey).isNullOrBlank())
    val hasSecret: StateFlow<Boolean> = _hasSecret.asStateFlow()

    private val _secretFingerprintFlow = MutableStateFlow(computeFingerprintLocked())
    val secretFingerprintFlow: StateFlow<String> = _secretFingerprintFlow.asStateFlow()

    fun setSecret(rawSecret: String): Boolean {
        val normalized = rawSecret.trim()
        if (normalized.isEmpty()) {
            return clearSecret()
        }
        return synchronized(lock) {
            val sealed = cipher.encrypt(normalized)
            val fingerprint = sha256ShortHex(normalized, fingerprintHexLength)
            val previousSealed = kvStore.getString(sealedKey)
            val previousFp = kvStore.getString(fingerprintKey)
            if (!kvStore.putString(sealedKey, sealed)) {
                Timber.w("%s: failed to commit sealed secret to kvStore", logTag)
                return@synchronized false
            }
            if (!kvStore.putString(fingerprintKey, fingerprint)) {
                Timber.w("%s: failed to commit secret fingerprint; rolling back sealed entry", logTag)
                if (previousSealed != null) kvStore.putString(sealedKey, previousSealed) else kvStore.remove(sealedKey)
                if (previousFp != null) kvStore.putString(fingerprintKey, previousFp) else kvStore.remove(fingerprintKey)
                return@synchronized false
            }
            _hasSecret.value = true
            _secretFingerprintFlow.value = fingerprint
            true
        }
    }

    fun clearSecret(): Boolean {
        return synchronized(lock) {
            val removedSealed = kvStore.remove(sealedKey)
            val removedFp = kvStore.remove(fingerprintKey)
            if (!removedSealed || !removedFp) {
                Timber.w("%s: failed to commit clearSecret (sealed=%s, fp=%s)", logTag, removedSealed, removedFp)
                return@synchronized false
            }
            _hasSecret.value = false
            _secretFingerprintFlow.value = ""
            true
        }
    }

    fun readSecretOrNull(): String? = synchronized(lock) {
        val sealed = kvStore.getString(sealedKey)?.trim().orEmpty()
        if (sealed.isEmpty()) return null
        return try {
            cipher.decrypt(sealed).trim().takeIf(String::isNotEmpty)
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("%s: failed to decrypt stored secret (%s)", logTag, e.javaClass.simpleName)
            null
        }
    }

    fun secretFingerprint(): String = _secretFingerprintFlow.value

    private fun computeFingerprintLocked(): String {
        val stored = kvStore.getString(fingerprintKey)?.trim().orEmpty()
        if (stored.isNotEmpty() || !backfillFingerprintOnInit) return stored
        val plain = readSecretOrNull() ?: return ""
        val computed = sha256ShortHex(plain, fingerprintHexLength)
        kvStore.putString(fingerprintKey, computed)
        return computed
    }

    override fun toString(): String =
        "$logTag(hasSecret=${_hasSecret.value}, fp=${_secretFingerprintFlow.value.take(6)})"
}

/** 单次旧版 DataStore Bot 令牌迁移审计结果。 */
data class BotTokenMigrationReport(
    val migratedPlatforms: Set<String> = emptySet(),
    val clearedLegacyPlatforms: Set<String> = emptySet(),
    val failedPlatforms: Set<String> = emptySet(),
) {
    val hasChanges: Boolean get() = migratedPlatforms.isNotEmpty() || clearedLegacyPlatforms.isNotEmpty()
}

/**
 * Telegram / Discord / KOOK 统一 Keystore 加密凭据仓库（与 QQ / WeChat 同等级安全与备份排除）。
 *
 * 迁移不变量：
 * 1. 当 [NotificationSecretStore] 为空而旧 DataStore [NotificationSettings] 存在已解密令牌时，
 *    先加密写入独立 Keystore 凭据库并回读校验一致，确认无损后再清空旧 DataStore 镜像字段；
 * 2. 若 Keystore 写入或回读校验失败，严禁清空旧 DataStore 字段，读取端自动无损回退旧字段；
 * 3. 若 [NotificationSecretStore] 已有新令牌且旧 DataStore 残留老值，只清残留绝不覆写新令牌。
 */
class BotTokenVault(
    val telegramStore: NotificationSecretStore,
    val discordStore: NotificationSecretStore,
    val kookStore: NotificationSecretStore,
) {
    private val migrationLock = Any()

    fun storeFor(platformId: String): NotificationSecretStore? = when (platformId) {
        BotPlatformIds.TELEGRAM -> telegramStore
        BotPlatformIds.DISCORD -> discordStore
        BotPlatformIds.KOOK -> kookStore
        else -> null
    }

    fun hasToken(platformId: String): Boolean = storeFor(platformId)?.hasSecret?.value == true

    fun readTokenOrNull(platformId: String): String? = storeFor(platformId)?.readSecretOrNull()

    fun setToken(platformId: String, rawToken: String): Boolean = synchronized(migrationLock) {
        val store = storeFor(platformId) ?: return@synchronized false
        val normalized = rawToken.trim()
        if (normalized.isEmpty()) return@synchronized store.clearSecret()
        store.setSecret(normalized) && store.readSecretOrNull() == normalized
    }

    fun clearToken(platformId: String): Boolean = synchronized(migrationLock) {
        storeFor(platformId)?.clearSecret() ?: false
    }

    fun fingerprint(platformId: String): String = storeFor(platformId)?.secretFingerprint().orEmpty()

    /**
     * 解析指定渠道的当前有效令牌：优先读取 Keystore [NotificationSecretStore]，
     * 若尚未迁移或写入失败则无损回落至旧版 [NotificationSettings] 字段。
     */
    fun resolveEffectiveToken(platformId: String, settings: NotificationSettings): String? {
        val fromStore = readTokenOrNull(platformId)?.takeIf(String::isNotBlank)
        if (fromStore != null) return fromStore
        return legacyTokenFrom(platformId, settings).takeIf(String::isNotEmpty)
    }

    /** 检查是否携带待迁移/待清理的旧 DataStore 令牌镜像字段。 */
    fun hasPendingLegacyTokens(settings: NotificationSettings): Boolean =
        settings.telegramBotToken.isNotBlank() ||
            settings.discordBotToken.isNotBlank() ||
            settings.kookBotToken.isNotBlank()

    /**
     * 一次性平滑零损迁移旧 DataStore 中的 TG / DC / KOOK 令牌到独立 Keystore [NotificationSecretStore]。
     *
     * @param settings 已由 `NotificationSettingsManager` 解密后的最新配置快照
     * @param clearLegacyFields 回调用于在确认安全落盘后原子清空对应旧 DataStore 镜像字段
     */
    suspend fun migrateLegacyTokensIfNeeded(
        settings: NotificationSettings,
        clearLegacyFields: suspend ((NotificationSettings) -> NotificationSettings) -> Unit,
    ): BotTokenMigrationReport {
        if (!hasPendingLegacyTokens(settings)) return BotTokenMigrationReport()

        val migrated = LinkedHashSet<String>()
        val toClear = LinkedHashSet<String>()
        val failed = LinkedHashSet<String>()

        synchronized(migrationLock) {
            migrateSingleLocked(BotPlatformIds.TELEGRAM, settings.telegramBotToken, telegramStore, migrated, toClear, failed)
            migrateSingleLocked(BotPlatformIds.DISCORD, settings.discordBotToken, discordStore, migrated, toClear, failed)
            migrateSingleLocked(BotPlatformIds.KOOK, settings.kookBotToken, kookStore, migrated, toClear, failed)
        }

        if (toClear.isNotEmpty()) {
            try {
                clearLegacyFields { current ->
                    current.copy(
                        telegramBotToken = if (BotPlatformIds.TELEGRAM in toClear) "" else current.telegramBotToken,
                        discordBotToken = if (BotPlatformIds.DISCORD in toClear) "" else current.discordBotToken,
                        kookBotToken = if (BotPlatformIds.KOOK in toClear) "" else current.kookBotToken,
                    )
                }
            } catch (ce: CancellationException) {
                throw ce
            } catch (e: Exception) {
                Timber.w("BotTokenVault: failed to clear migrated legacy mirror fields (%s)", e.javaClass.simpleName)
                return BotTokenMigrationReport(
                    migratedPlatforms = migrated,
                    clearedLegacyPlatforms = emptySet(),
                    failedPlatforms = failed,
                )
            }
        }
        return BotTokenMigrationReport(
            migratedPlatforms = migrated,
            clearedLegacyPlatforms = toClear,
            failedPlatforms = failed,
        )
    }

    private fun migrateSingleLocked(
        platformId: String,
        legacyRaw: String,
        store: NotificationSecretStore,
        migrated: MutableSet<String>,
        toClear: MutableSet<String>,
        failed: MutableSet<String>,
    ) {
        val legacyToken = legacyRaw.trim()
        if (legacyToken.isEmpty()) return

        if (store.hasSecret.value && store.readSecretOrNull() != null) {
            // 新库已存在有效令牌，不覆写新令牌，仅清理旧 DataStore 残留镜像
            toClear += platformId
            return
        }

        try {
            val committed = store.setSecret(legacyToken)
            val verified = if (committed) store.readSecretOrNull() else null
            if (committed && verified == legacyToken) {
                migrated += platformId
                toClear += platformId
                Timber.i("BotTokenVault: migrated %s bot token to encrypted secret store", platformId)
            } else {
                Timber.w(
                    "BotTokenVault: commit/verification failed after migrating %s token (committed=%s); keeping legacy fallback",
                    platformId,
                    committed,
                )
                failed += platformId
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("BotTokenVault: failed to migrate %s token (%s); keeping legacy fallback", platformId, e.javaClass.simpleName)
            failed += platformId
        }
    }

    companion object {
        const val TELEGRAM_KEY_ALIAS: String = "maafw.notification-telegram-key"
        const val TELEGRAM_PREFS_NAME: String = "petit_telegram_secrets"
        private const val TELEGRAM_SEALED_KEY: String = "telegram_bot_token_sealed"
        private const val TELEGRAM_FP_KEY: String = "telegram_bot_token_fp"

        const val DISCORD_KEY_ALIAS: String = "maafw.notification-discord-key"
        const val DISCORD_PREFS_NAME: String = "petit_discord_secrets"
        private const val DISCORD_SEALED_KEY: String = "discord_bot_token_sealed"
        private const val DISCORD_FP_KEY: String = "discord_bot_token_fp"

        const val KOOK_KEY_ALIAS: String = "maafw.notification-kook-key"
        const val KOOK_PREFS_NAME: String = "petit_kook_secrets"
        private const val KOOK_SEALED_KEY: String = "kook_bot_token_sealed"
        private const val KOOK_FP_KEY: String = "kook_bot_token_fp"

        const val FINGERPRINT_HEX_LENGTH: Int = 16

        fun create(context: Context): BotTokenVault = BotTokenVault(
            telegramStore = NotificationSecretStore(
                kvStore = SharedPrefsKeyValueStore(context, TELEGRAM_PREFS_NAME),
                cipher = AndroidKeystoreSecretCipher(keyAlias = TELEGRAM_KEY_ALIAS),
                sealedKey = TELEGRAM_SEALED_KEY,
                fingerprintKey = TELEGRAM_FP_KEY,
                fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
                logTag = "TelegramSecretStore",
            ),
            discordStore = NotificationSecretStore(
                kvStore = SharedPrefsKeyValueStore(context, DISCORD_PREFS_NAME),
                cipher = AndroidKeystoreSecretCipher(keyAlias = DISCORD_KEY_ALIAS),
                sealedKey = DISCORD_SEALED_KEY,
                fingerprintKey = DISCORD_FP_KEY,
                fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
                logTag = "DiscordSecretStore",
            ),
            kookStore = NotificationSecretStore(
                kvStore = SharedPrefsKeyValueStore(context, KOOK_PREFS_NAME),
                cipher = AndroidKeystoreSecretCipher(keyAlias = KOOK_KEY_ALIAS),
                sealedKey = KOOK_SEALED_KEY,
                fingerprintKey = KOOK_FP_KEY,
                fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
                logTag = "KookSecretStore",
            ),
        )

        fun createInMemory(
            cipher: SecretCipher,
            telegramKv: KeyValueStore = InMemoryKeyValueStore(),
            discordKv: KeyValueStore = InMemoryKeyValueStore(),
            kookKv: KeyValueStore = InMemoryKeyValueStore(),
        ): BotTokenVault = BotTokenVault(
            telegramStore = NotificationSecretStore(
                kvStore = telegramKv,
                cipher = cipher,
                sealedKey = TELEGRAM_SEALED_KEY,
                fingerprintKey = TELEGRAM_FP_KEY,
                fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
                logTag = "TelegramSecretStore",
            ),
            discordStore = NotificationSecretStore(
                kvStore = discordKv,
                cipher = cipher,
                sealedKey = DISCORD_SEALED_KEY,
                fingerprintKey = DISCORD_FP_KEY,
                fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
                logTag = "DiscordSecretStore",
            ),
            kookStore = NotificationSecretStore(
                kvStore = kookKv,
                cipher = cipher,
                sealedKey = KOOK_SEALED_KEY,
                fingerprintKey = KOOK_FP_KEY,
                fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
                logTag = "KookSecretStore",
            ),
        )

        fun legacyTokenFrom(platformId: String, settings: NotificationSettings): String = when (platformId) {
            BotPlatformIds.TELEGRAM -> settings.telegramBotToken.trim()
            BotPlatformIds.DISCORD -> settings.discordBotToken.trim()
            BotPlatformIds.KOOK -> settings.kookBotToken.trim()
            else -> ""
        }
    }
}
