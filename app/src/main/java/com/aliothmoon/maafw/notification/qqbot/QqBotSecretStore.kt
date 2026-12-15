package com.aliothmoon.maafw.notification.qqbot

import android.content.Context
import android.content.SharedPreferences
import com.aliothmoon.maafw.ai.AndroidKeystoreSecretCipher
import com.aliothmoon.maafw.ai.SecretCipher
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber
import java.security.MessageDigest

/**
 * 轻量键值对存储抽象：生产委托独立 [SharedPreferences]，纯 JVM 单测注入内存实现。
 */
interface QqBotKeyValueStore {
    fun getString(key: String): String?
    fun putString(key: String, value: String)
    fun remove(key: String)
}

/** 独立于 DataStore 与常规备份的 SharedPreferences 后端（已在 backup_rules / data_extraction_rules 排除）。 */
class SharedPrefsQqBotKeyValueStore(
    context: Context,
    prefsName: String = PREFS_NAME,
) : QqBotKeyValueStore {
    private val prefs: SharedPreferences =
        context.applicationContext.getSharedPreferences(prefsName, Context.MODE_PRIVATE)

    override fun getString(key: String): String? = prefs.getString(key, null)

    override fun putString(key: String, value: String) {
        prefs.edit().putString(key, value).apply()
    }

    override fun remove(key: String) {
        prefs.edit().remove(key).apply()
    }

    companion object {
        const val PREFS_NAME: String = "petit_qqbot_secrets"
    }
}

/** 纯内存实现，供纯 JVM 单元测试验证加解密与指纹变更逻辑。 */
class InMemoryQqBotKeyValueStore : QqBotKeyValueStore {
    private val map = LinkedHashMap<String, String>()

    override fun getString(key: String): String? = synchronized(map) { map[key] }

    override fun putString(key: String, value: String) {
        synchronized(map) { map[key] = value }
    }

    override fun remove(key: String) {
        synchronized(map) { map.remove(key) }
    }
}

/**
 * QQ 官方 Bot `AppSecret` 独立加密凭据库。
 *
 * - 复用 [AndroidKeystoreSecretCipher]（独立 Keystore 别名 `maafw.notification-qqbot-key`）；
 * - 密文独立落盘至 `petit_qqbot_secrets.xml`，不进 `NotificationSettings` 与配置备份/导出；
 * - 对外状态流仅暴露布尔 [hasAppSecret] 与不可逆摘要 [secretFingerprintFlow]，绝不在 UI State 或日志回显明文。
 */
class QqBotSecretStore(
    private val kvStore: QqBotKeyValueStore,
    private val cipher: SecretCipher = AndroidKeystoreSecretCipher(keyAlias = KEY_ALIAS),
) {
    private val lock = Any()

    private val _hasAppSecret = MutableStateFlow(computeHasSecretLocked())
    val hasAppSecret: StateFlow<Boolean> = _hasAppSecret.asStateFlow()

    private val _secretFingerprintFlow = MutableStateFlow(computeFingerprintLocked())
    val secretFingerprintFlow: StateFlow<String> = _secretFingerprintFlow.asStateFlow()

    /** 保存并加密 AppSecret；传入空白字符串等同于清除已存密钥。 */
    fun setAppSecret(rawSecret: String) {
        val normalized = rawSecret.trim()
        if (normalized.isEmpty()) {
            clearAppSecret()
            return
        }
        synchronized(lock) {
            val sealed = cipher.encrypt(normalized)
            val fingerprint = sha256ShortHex(normalized)
            kvStore.putString(KEY_APP_SECRET_SEALED, sealed)
            kvStore.putString(KEY_APP_SECRET_FINGERPRINT, fingerprint)
            _hasAppSecret.value = true
            _secretFingerprintFlow.value = fingerprint
        }
    }

    /** 彻底清除已保存的加密 AppSecret 与摘要。 */
    fun clearAppSecret() {
        synchronized(lock) {
            kvStore.remove(KEY_APP_SECRET_SEALED)
            kvStore.remove(KEY_APP_SECRET_FINGERPRINT)
            _hasAppSecret.value = false
            _secretFingerprintFlow.value = ""
        }
    }

    /**
     * 仅在鉴权换取 AccessToken 前按需解密进入内存；解密失败时记录脱敏日志并返回 null，
     * 绝不向日志或异常消息泄露密文/明文片段。
     */
    fun readAppSecretOrNull(): String? = synchronized(lock) {
        val sealed = kvStore.getString(KEY_APP_SECRET_SEALED)?.takeIf(String::isNotBlank) ?: return null
        return try {
            cipher.decrypt(sealed).trim().takeIf(String::isNotEmpty)
        } catch (t: Throwable) {
            Timber.w("QqBotSecretStore: failed to decrypt stored app secret (%s)", t.javaClass.simpleName)
            null
        }
    }

    /** 返回不可逆 SHA-256 前 16 位十六进制摘要，供运行许可指纹与网关重连感知凭据变化。 */
    fun secretFingerprint(): String = _secretFingerprintFlow.value

    private fun computeHasSecretLocked(): Boolean =
        !kvStore.getString(KEY_APP_SECRET_SEALED).isNullOrBlank()

    private fun computeFingerprintLocked(): String {
        val stored = kvStore.getString(KEY_APP_SECRET_FINGERPRINT)?.trim().orEmpty()
        if (stored.isNotEmpty()) return stored
        val plain = readAppSecretOrNull() ?: return ""
        val computed = sha256ShortHex(plain)
        kvStore.putString(KEY_APP_SECRET_FINGERPRINT, computed)
        return computed
    }

    override fun toString(): String =
        "QqBotSecretStore(hasSecret=${_hasAppSecret.value}, fp=${_secretFingerprintFlow.value.take(6)})"

    companion object {
        const val KEY_ALIAS: String = "maafw.notification-qqbot-key"
        private const val KEY_APP_SECRET_SEALED: String = "qqbot_app_secret_sealed"
        private const val KEY_APP_SECRET_FINGERPRINT: String = "qqbot_app_secret_fp"
        private const val HEX_CHARS: String = "0123456789abcdef"

        fun create(context: Context): QqBotSecretStore = QqBotSecretStore(
            kvStore = SharedPrefsQqBotKeyValueStore(context),
            cipher = AndroidKeystoreSecretCipher(keyAlias = KEY_ALIAS),
        )

        internal fun sha256ShortHex(input: String): String {
            val digest = MessageDigest.getInstance("SHA-256").digest(input.toByteArray(Charsets.UTF_8))
            return buildString(16) {
                for (i in 0 until 8) {
                    val v = digest[i].toInt() and 0xFF
                    append(HEX_CHARS[v ushr 4])
                    append(HEX_CHARS[v and 0x0F])
                }
            }
        }
    }
}
