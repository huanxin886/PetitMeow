package com.aliothmoon.maafw.notification.remote.wechat

import android.content.Context
import com.aliothmoon.maafw.ai.AndroidKeystoreSecretCipher
import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.bot.KeyValueStore
import com.aliothmoon.maafw.bot.NotificationSecretStore
import com.aliothmoon.maafw.bot.SharedPrefsKeyValueStore
import kotlinx.coroutines.flow.StateFlow

/**
 * 微信 ClawBot 独立加密凭据存储。
 *
 * - 使用独立 Android Keystore 别名 `maafw.notification-wechat-key` 加密 `bot_token`；
 * - 密文落盘于独立 `petit_wechat_secrets.xml`（已在 backup_rules / data_extraction_rules 排除）；
 * - 对外仅暴露 `hasToken` 布尔值与 12 位短 SHA-256 指纹，彻底解除对 `qqbot` 包的耦合。
 */
class WeChatSecretStore(
    kvStore: KeyValueStore,
    cipher: SecretCipher = AndroidKeystoreSecretCipher(keyAlias = KEY_ALIAS),
) {
    private val delegate = NotificationSecretStore(
        kvStore = kvStore,
        cipher = cipher,
        sealedKey = KEY_BOT_TOKEN_SEALED,
        fingerprintKey = KEY_BOT_TOKEN_FINGERPRINT,
        fingerprintHexLength = FINGERPRINT_HEX_LENGTH,
        logTag = "WeChatSecretStore",
        backfillFingerprintOnInit = false,
    )

    val hasToken: StateFlow<Boolean> = delegate.hasSecret
    val tokenFingerprintFlow: StateFlow<String> = delegate.secretFingerprintFlow

    fun setBotToken(rawToken: String) {
        if (!delegate.setSecret(rawToken)) {
            throw IllegalStateException("Failed to persist WeChat bot token")
        }
    }

    fun readBotToken(): String? = delegate.readSecretOrNull()

    fun clearBotToken() {
        delegate.clearSecret()
    }

    override fun toString(): String = delegate.toString()

    companion object {
        const val KEY_ALIAS: String = "maafw.notification-wechat-key"
        const val PREFS_NAME: String = "petit_wechat_secrets"
        private const val KEY_BOT_TOKEN_SEALED: String = "wechat_bot_token_sealed"
        private const val KEY_BOT_TOKEN_FINGERPRINT: String = "wechat_bot_token_fp"
        private const val FINGERPRINT_HEX_LENGTH: Int = 12

        fun create(context: Context): WeChatSecretStore = WeChatSecretStore(
            kvStore = SharedPrefsKeyValueStore(context, PREFS_NAME),
        )
    }
}
