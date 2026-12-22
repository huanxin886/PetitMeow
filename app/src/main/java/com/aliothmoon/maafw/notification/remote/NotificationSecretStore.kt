package com.aliothmoon.maafw.notification.remote

import android.content.Context
import android.content.SharedPreferences
import com.aliothmoon.maafw.ai.SecretCipher
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/** 远程通知凭据专用轻量键值对抽象：生产委托独立 [SharedPreferences]，单测注入 [InMemoryKeyValueStore]。 */
interface KeyValueStore {
    fun getString(key: String): String?
    fun putString(key: String, value: String)
    fun remove(key: String)
}

/** 独立于 DataStore 与云备份的 SharedPreferences 后端（[prefsName] 须已在备份排除规则中声明）。 */
class SharedPrefsKeyValueStore(context: Context, prefsName: String) : KeyValueStore {
    private val prefs: SharedPreferences =
        context.applicationContext.getSharedPreferences(prefsName, Context.MODE_PRIVATE)

    override fun getString(key: String): String? = prefs.getString(key, null)
    override fun putString(key: String, value: String) = prefs.edit().putString(key, value).apply()
    override fun remove(key: String) = prefs.edit().remove(key).apply()
}

/** 线程安全的纯内存实现，供 JVM 单测使用。 */
class InMemoryKeyValueStore : KeyValueStore {
    private val map = LinkedHashMap<String, String>()
    override fun getString(key: String): String? = synchronized(map) { map[key] }
    override fun putString(key: String, value: String) = synchronized(map) { map[key] = value }
    override fun remove(key: String) { synchronized(map) { map.remove(key) } }
}

/**
 * 远程通知渠道单密钥加密凭据库通用内核（供 QQ Bot / 微信 ClawBot 复用）。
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

    fun setSecret(rawSecret: String) {
        val normalized = rawSecret.trim()
        if (normalized.isEmpty()) {
            clearSecret()
            return
        }
        synchronized(lock) {
            val sealed = cipher.encrypt(normalized)
            val fingerprint = sha256ShortHex(normalized, fingerprintHexLength)
            kvStore.putString(sealedKey, sealed)
            kvStore.putString(fingerprintKey, fingerprint)
            _hasSecret.value = true
            _secretFingerprintFlow.value = fingerprint
        }
    }

    fun clearSecret() {
        synchronized(lock) {
            kvStore.remove(sealedKey)
            kvStore.remove(fingerprintKey)
            _hasSecret.value = false
            _secretFingerprintFlow.value = ""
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
