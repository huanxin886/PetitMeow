package com.aliothmoon.maafw.notification.remote.wechat

import android.content.Context
import com.aliothmoon.maafw.ai.AndroidKeystoreSecretCipher
import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.notification.qqbot.QqBotKeyValueStore
import com.aliothmoon.maafw.notification.qqbot.SharedPrefsQqBotKeyValueStore
import java.security.MessageDigest
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/**
 * 微信 ClawBot 独立加密凭据存储（复刻 `QqBotSecretStore` 安全隔离设计）。
 *
 * - 使用独立 Android Keystore 别名 `maafw.notification-wechat-key` 加密 `bot_token`；
 * - 密文落盘于独立 `petit_wechat_secrets.xml`，严禁进入 DataStore 明文或配置备份；
 * - 对外仅暴露 `hasToken` 布尔值与短 SHA-256 指纹，绝不在 UI 或日志泄露明文凭据。
 */
class WeChatSecretStore(
    private val kvStore: QqBotKeyValueStore,
    private val cipher: SecretCipher = AndroidKeystoreSecretCipher(keyAlias = KEY_ALIAS),
) {
    private val lock = Any()

    private val _hasToken = MutableStateFlow(computeHasTokenLocked())
    val hasToken: StateFlow<Boolean> = _hasToken.asStateFlow()

    private val _tokenFingerprintFlow = MutableStateFlow(computeFingerprintLocked())
    val tokenFingerprintFlow: StateFlow<String> = _tokenFingerprintFlow.asStateFlow()

    /** 保存并加密 ClawBot 访问令牌；空白输入视为清除。 */
    fun setBotToken(rawToken: String) {
        val normalized = rawToken.trim()
        if (normalized.isEmpty()) {
            clearBotToken()
            return
        }
        synchronized(lock) {
            val sealed = cipher.encrypt(normalized)
            val fingerprint = sha256ShortHex(normalized)
            kvStore.putString(KEY_BOT_TOKEN_SEALED, sealed)
            kvStore.putString(KEY_BOT_TOKEN_FINGERPRINT, fingerprint)
            _hasToken.value = true
            _tokenFingerprintFlow.value = fingerprint
        }
    }

    /** 读取并解密 ClawBot 访问令牌；解密失败或未配置返回 null。 */
    fun readBotToken(): String? = synchronized(lock) {
        val sealed = kvStore.getString(KEY_BOT_TOKEN_SEALED)?.trim().orEmpty()
        if (sealed.isEmpty()) return null
        return runCatching { cipher.decrypt(sealed) }
            .onFailure { Timber.w("WeChatSecretStore: failed to decrypt bot token (%s)", it.javaClass.simpleName) }
            .getOrNull()
            ?.trim()
            ?.takeIf(String::isNotEmpty)
    }

    /** 彻底清除已存加密令牌与指纹。 */
    fun clearBotToken() {
        synchronized(lock) {
            kvStore.remove(KEY_BOT_TOKEN_SEALED)
            kvStore.remove(KEY_BOT_TOKEN_FINGERPRINT)
            _hasToken.value = false
            _tokenFingerprintFlow.value = ""
        }
    }

    private fun computeHasTokenLocked(): Boolean =
        !kvStore.getString(KEY_BOT_TOKEN_SEALED).isNullOrBlank()

    private fun computeFingerprintLocked(): String =
        kvStore.getString(KEY_BOT_TOKEN_FINGERPRINT).orEmpty()

    private fun sha256ShortHex(raw: String): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(raw.toByteArray(Charsets.UTF_8))
        return digest.take(6).joinToString("") { "%02x".format(it) }
    }

    companion object {
        const val KEY_ALIAS: String = "maafw.notification-wechat-key"
        const val PREFS_NAME: String = "petit_wechat_secrets"
        private const val KEY_BOT_TOKEN_SEALED: String = "wechat_bot_token_sealed"
        private const val KEY_BOT_TOKEN_FINGERPRINT: String = "wechat_bot_token_fp"

        fun create(context: Context): WeChatSecretStore {
            return WeChatSecretStore(
                kvStore = SharedPrefsQqBotKeyValueStore(context, PREFS_NAME),
            )
        }
    }
}
