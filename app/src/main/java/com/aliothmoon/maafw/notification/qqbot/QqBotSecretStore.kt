package com.aliothmoon.maafw.notification.qqbot

import android.content.Context
import com.aliothmoon.maafw.ai.AndroidKeystoreSecretCipher
import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.bot.InMemoryKeyValueStore
import com.aliothmoon.maafw.bot.KeyValueStore
import com.aliothmoon.maafw.bot.NotificationSecretStore
import com.aliothmoon.maafw.bot.SharedPrefsKeyValueStore
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex as coreSha256ShortHex
import kotlinx.coroutines.flow.StateFlow

typealias QqBotKeyValueStore = KeyValueStore
typealias InMemoryQqBotKeyValueStore = InMemoryKeyValueStore

/**
 * QQ 官方 Bot `AppSecret` 独立加密凭据库。
 *
 * - 复用 [AndroidKeystoreSecretCipher]（独立 Keystore 别名 `maafw.notification-qqbot-key`）；
 * - 密文独立落盘至 `petit_qqbot_secrets.xml`（已在 backup_rules / data_extraction_rules 排除）；
 * - 对外状态流仅暴露布尔 [hasAppSecret] 与 16 位不可逆摘要 [secretFingerprintFlow]。
 */
class QqBotSecretStore(
    kvStore: KeyValueStore,
    cipher: SecretCipher = AndroidKeystoreSecretCipher(keyAlias = KEY_ALIAS),
) {
    private val delegate = NotificationSecretStore(
        kvStore = kvStore,
        cipher = cipher,
        sealedKey = KEY_APP_SECRET_SEALED,
        fingerprintKey = KEY_APP_SECRET_FINGERPRINT,
        fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
        logTag = "QqBotSecretStore",
        backfillFingerprintOnInit = true,
    )

    val hasAppSecret: StateFlow<Boolean> = delegate.hasSecret
    val secretFingerprintFlow: StateFlow<String> = delegate.secretFingerprintFlow

    fun setAppSecret(rawSecret: String) {
        if (!delegate.setSecret(rawSecret)) {
            throw IllegalStateException("Failed to persist QQ Bot AppSecret")
        }
    }

    fun clearAppSecret() {
        delegate.clearSecret()
    }

    fun readAppSecretOrNull(): String? = delegate.readSecretOrNull()

    fun secretFingerprint(): String = delegate.secretFingerprint()

    override fun toString(): String = delegate.toString()

    companion object {
        const val KEY_ALIAS: String = "maafw.notification-qqbot-key"
        const val PREFS_NAME: String = "petit_qqbot_secrets"
        private const val KEY_APP_SECRET_SEALED: String = "qqbot_app_secret_sealed"
        private const val KEY_APP_SECRET_FINGERPRINT: String = "qqbot_app_secret_fp"
        private const val FINGERPRINT_HEX_LENGTH: Int = 16

        fun create(context: Context): QqBotSecretStore = QqBotSecretStore(
            kvStore = SharedPrefsKeyValueStore(context, PREFS_NAME),
            cipher = AndroidKeystoreSecretCipher(keyAlias = KEY_ALIAS),
        )

        internal fun sha256ShortHex(input: String): String =
            coreSha256ShortHex(input, FINGERPRINT_HEX_LENGTH)
    }
}
