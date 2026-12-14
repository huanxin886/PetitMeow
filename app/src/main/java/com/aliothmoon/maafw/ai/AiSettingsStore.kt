package com.aliothmoon.maafw.ai

import android.content.Context
import android.content.SharedPreferences
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber
import java.net.URI
import java.util.Locale

/** VLM 慢通路兜底动作策略（默认仅建议，绝不自动触控）。 */
enum class VlmActionPolicy {
    ADVISE_ONLY,
    SAFE_DISMISS,
}

/** Base URL 校验失败原因（供 UI 映射到 `ai_error_url_*` 字符串资源）。 */
enum class BaseUrlInvalidReason {
    BLANK,
    MALFORMED,
    USERINFO_FORBIDDEN,
    UNSUPPORTED_SCHEME,
    INSECURE_REMOTE_HTTP,
    MISSING_HOST,
    INVALID_PORT,
    QUERY_OR_FRAGMENT_FORBIDDEN,
}

sealed interface BaseUrlValidationResult {
    data class Valid(val normalizedUrl: String) : BaseUrlValidationResult
    data class Invalid(val reason: BaseUrlInvalidReason) : BaseUrlValidationResult
}

private val LOOPBACK_HTTP_HOSTS = setOf("127.0.0.1", "localhost", "[::1]", "::1")

/**
 * 校验并归一化 OpenAI-Compatible Base URL。
 *
 * 安全不变量：
 * 1. 仅允许 `https://`，或显式本机回环 `http://127.0.0.1` / `http://localhost` / `http://[::1]`；
 * 2. 拒绝任何明文远程 HTTP（防止 `Authorization: Bearer` 密钥在网络上明文暴露）；
 * 3. 拒绝任何 URL userinfo (`@`)、query (`?`) 与 fragment (`#`)，防止凭证拼接或路径注入。
 */
fun validateBaseUrl(raw: String): BaseUrlValidationResult {
    val trimmed = raw.trim()
    if (trimmed.isEmpty()) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.BLANK)
    }
    if (trimmed.any { it.isWhitespace() || it.code < 0x20 || it.code == 0x7F }) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.MALFORMED)
    }
    val schemeSep = trimmed.indexOf("://")
    if (schemeSep <= 0) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.MALFORMED)
    }
    // 解析 URI 前先拦截 authority 段里的 `@`，防止畸形 URL 绕过 rawUserInfo
    val afterScheme = trimmed.substring(schemeSep + 3)
    val authorityEnd = afterScheme.indexOfAny(charArrayOf('/', '?', '#')).let {
        if (it < 0) afterScheme.length else it
    }
    val rawAuthoritySlice = afterScheme.substring(0, authorityEnd)
    if (rawAuthoritySlice.contains('@')) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.USERINFO_FORBIDDEN)
    }

    val uri = try {
        URI(trimmed)
    } catch (_: Exception) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.MALFORMED)
    }

    val scheme = uri.scheme?.lowercase(Locale.ROOT)
        ?: return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.MALFORMED)
    if (scheme != "https" && scheme != "http") {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.UNSUPPORTED_SCHEME)
    }
    if (uri.rawUserInfo != null || uri.rawAuthority?.contains('@') == true) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.USERINFO_FORBIDDEN)
    }
    if (uri.rawQuery != null || uri.rawFragment != null) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.QUERY_OR_FRAGMENT_FORBIDDEN)
    }
    val host = uri.host?.lowercase(Locale.ROOT)?.takeIf { it.isNotEmpty() }
        ?: return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.MISSING_HOST)
    // 禁止包含反斜杠或非法 host 字符
    if (host.contains('\\') || rawAuthoritySlice.contains('\\')) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.MALFORMED)
    }
    if (uri.port != -1 && uri.port !in 1..65535) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.INVALID_PORT)
    }
    if (scheme == "http" && host !in LOOPBACK_HTTP_HOSTS) {
        return BaseUrlValidationResult.Invalid(BaseUrlInvalidReason.INSECURE_REMOTE_HTTP)
    }

    val formattedHost = if (host.contains(':') && !host.startsWith('[')) "[$host]" else host
    val portPart = if (uri.port != -1) ":${uri.port}" else ""
    val rawPath = (uri.rawPath ?: "").trimEnd('/')
    return BaseUrlValidationResult.Valid("$scheme://$formattedHost$portPart$rawPath")
}

/**
 * BYOK AI 助手设置快照。
 *
 * 刻意**不持有**明文或密文 API Key，仅暴露 [hasApiKey]，避免 `toString()`、
 * 状态快照或崩溃现场意外泄露凭证。
 */
data class AiSettings(
    val enabled: Boolean = false,
    val consentAccepted: Boolean = false,
    val baseUrl: String = AiSettingsStore.DEFAULT_BASE_URL,
    val hasApiKey: Boolean = false,
    val textModel: String = "",
    val visionModel: String = "",
    val timeoutSeconds: Int = AiSettingsStore.DEFAULT_TIMEOUT_SECONDS,
    val dailyCallLimit: Int = AiSettingsStore.DEFAULT_DAILY_CALL_LIMIT,
    val chatAssistantEnabled: Boolean = true,
    val logDiagnosisEnabled: Boolean = true,
    val redeemExtractorEnabled: Boolean = true,
    val vlmFallbackEnabled: Boolean = false,
    val vlmPolicy: VlmActionPolicy = VlmActionPolicy.ADVISE_ONLY,
) {
    /** 总开关与知情同意同时满足才允许任何外部 AI 调用。 */
    val isMasterActive: Boolean
        get() = enabled && consentAccepted

    val isChatReady: Boolean
        get() = isMasterActive && chatAssistantEnabled

    val isLogDiagnosisReady: Boolean
        get() = isMasterActive && logDiagnosisEnabled

    val isRedeemExtractorReady: Boolean
        get() = isMasterActive && redeemExtractorEnabled

    val isVlmFallbackReady: Boolean
        get() = isMasterActive && vlmFallbackEnabled && visionModel.isNotBlank()
}

/**
 * 独立 AI 设置存储（`SharedPreferences("petit_ai_settings")`）。
 *
 * 与主配置 DataStore（`PORTABLE_SETTINGS`）及 `mcp/` 完全隔离，绝不随主配置导出；
 * API Key 经 [SecretCipher] 加密后写入 `api_key_sealed`，仅在发请求时按需解密到内存。
 */
class AiSettingsStore(
    private val prefs: SharedPreferences,
    private val cipher: SecretCipher,
) {
    constructor(
        context: Context,
        cipher: SecretCipher = AndroidKeystoreSecretCipher(),
    ) : this(
        prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE),
        cipher = cipher,
    )

    private val lock = Any()
    private val _settings = MutableStateFlow(
        synchronized(lock) {
            ensureLegacyKeyBindingLocked()
            readSnapshot()
        },
    )
    val settings: StateFlow<AiSettings> = _settings.asStateFlow()

    fun current(): AiSettings = _settings.value

    /** 用户在独立知情同意弹窗点击同意后，原子记录同意态并开启总开关。 */
    fun acceptConsentAndEnable() = mutate {
        putBoolean(KEY_CONSENT_ACCEPTED, true)
        putBoolean(KEY_ENABLED, true)
    }

    /**
     * 切换总开关；若尚未同意知情声明且试图开启，拒绝写入并返回 `false`。
     * 在存储层强制兜底，不依赖 UI 单点拦截。
     */
    fun setEnabled(enabled: Boolean): Boolean = synchronized(lock) {
        if (enabled && !prefs.getBoolean(KEY_CONSENT_ACCEPTED, false)) {
            return false
        }
        prefs.edit().putBoolean(KEY_ENABLED, enabled).apply()
        _settings.value = readSnapshot()
        true
    }

    /** 撤回知情同意并立即关闭 AI 总开关。 */
    fun revokeConsentAndDisable() = mutate {
        putBoolean(KEY_CONSENT_ACCEPTED, false)
        putBoolean(KEY_ENABLED, false)
    }

    /** Validate and persist normalized Base URL; preserve legacy key binding to old URL before switching. */
    fun updateBaseUrl(rawUrl: String): BaseUrlValidationResult {
        val result = validateBaseUrl(rawUrl)
        if (result is BaseUrlValidationResult.Valid) {
            synchronized(lock) {
                ensureLegacyKeyBindingLocked()
                prefs.edit().putString(KEY_BASE_URL, result.normalizedUrl).apply()
                _settings.value = readSnapshot()
            }
        }
        return result
    }

    /**
     * Encrypt and persist API key bound to [targetBaseUrl] (or the currently persisted Base URL).
     * Passing blank clears both the sealed key and its endpoint binding.
     */
    fun saveApiKey(plaintext: String, targetBaseUrl: String? = null) {
        val trimmed = plaintext.trim()
        if (trimmed.isEmpty()) {
            clearApiKey()
            return
        }
        val sealed = cipher.encrypt(trimmed)
        synchronized(lock) {
            val effectiveUrl = targetBaseUrl ?: prefs.getString(KEY_BASE_URL, DEFAULT_BASE_URL).orEmpty()
            val normalizedScope = normalizeBaseUrlOrNull(effectiveUrl)
            prefs.edit().apply {
                putString(KEY_API_KEY_SEALED, sealed)
                if (normalizedScope != null) {
                    putString(KEY_API_KEY_BOUND_BASE_URL, normalizedScope)
                } else {
                    remove(KEY_API_KEY_BOUND_BASE_URL)
                }
            }.apply()
            _settings.value = readSnapshot()
        }
    }

    fun clearApiKey() = mutate {
        remove(KEY_API_KEY_SEALED)
        remove(KEY_API_KEY_BOUND_BASE_URL)
    }

    fun hasAnyStoredApiKey(): Boolean = synchronized(lock) {
        !prefs.getString(KEY_API_KEY_SEALED, null).isNullOrEmpty()
    }

    /**
     * Decrypt stored API key only when it is bound to [baseUrl] (after one-time legacy binding migration).
     * Returns null if missing, bound to a different endpoint, or decryption fails.
     */
    fun readApiKeyForBaseUrl(baseUrl: String): String? = synchronized(lock) {
        val normalizedTarget = normalizeBaseUrlOrNull(baseUrl) ?: return null
        ensureLegacyKeyBindingLocked()
        val sealed = prefs.getString(KEY_API_KEY_SEALED, null).orEmpty()
        if (sealed.isEmpty()) return null
        val boundScope = normalizeBaseUrlOrNull(prefs.getString(KEY_API_KEY_BOUND_BASE_URL, null).orEmpty())
            ?: return null
        if (boundScope != normalizedTarget) return null
        try {
            cipher.decrypt(sealed).trim().takeIf { it.isNotEmpty() }
        } catch (e: SecretCipherException) {
            Timber.w("Failed to decrypt stored BYOK API key: %s", AiSecretScrubber.scrubError(e.message, "cipher_error"))
            null
        }
    }

    /**
     * Decrypt stored API key for the currently persisted Base URL.
     */
    fun readApiKey(): String? = readApiKeyForBaseUrl(current().baseUrl)

    fun setTextModel(model: String) = mutate {
        putString(KEY_TEXT_MODEL, model.trim())
    }

    fun setVisionModel(model: String) = mutate {
        putString(KEY_VISION_MODEL, model.trim())
    }

    fun setTimeoutSeconds(seconds: Int) = mutate {
        putInt(KEY_TIMEOUT_SECONDS, seconds.coerceIn(MIN_TIMEOUT_SECONDS, MAX_TIMEOUT_SECONDS))
    }

    fun setDailyCallLimit(limit: Int) = mutate {
        putInt(KEY_DAILY_CALL_LIMIT, limit.coerceIn(MIN_DAILY_CALL_LIMIT, MAX_DAILY_CALL_LIMIT))
    }

    fun setChatAssistantEnabled(enabled: Boolean) = mutate {
        putBoolean(KEY_CHAT_ENABLED, enabled)
    }

    fun setLogDiagnosisEnabled(enabled: Boolean) = mutate {
        putBoolean(KEY_LOG_DIAG_ENABLED, enabled)
    }

    fun setRedeemExtractorEnabled(enabled: Boolean) = mutate {
        putBoolean(KEY_REDEEM_ENABLED, enabled)
    }

    fun setVlmFallbackEnabled(enabled: Boolean) = mutate {
        putBoolean(KEY_VLM_ENABLED, enabled)
    }

    fun setVlmPolicy(policy: VlmActionPolicy) = mutate {
        putString(KEY_VLM_POLICY, policy.name)
    }

    private inline fun mutate(block: SharedPreferences.Editor.() -> Unit) {
        synchronized(lock) {
            prefs.edit().apply(block).apply()
            _settings.value = readSnapshot()
        }
    }

    /**
     * One-time upgrade migration: bind a legacy sealed API key (saved before endpoint scoping existed)
     * to the Base URL that was already persisted alongside it, so existing users do not break on upgrade.
     */
    private fun ensureLegacyKeyBindingLocked() {
        val sealed = prefs.getString(KEY_API_KEY_SEALED, null).orEmpty()
        if (sealed.isEmpty()) return
        val bound = prefs.getString(KEY_API_KEY_BOUND_BASE_URL, null).orEmpty()
        if (bound.isNotEmpty()) return
        val persistedUrl = normalizeBaseUrlOrNull(prefs.getString(KEY_BASE_URL, DEFAULT_BASE_URL).orEmpty())
            ?: return
        prefs.edit().putString(KEY_API_KEY_BOUND_BASE_URL, persistedUrl).apply()
    }

    private fun normalizeBaseUrlOrNull(rawUrl: String): String? =
        (validateBaseUrl(rawUrl) as? BaseUrlValidationResult.Valid)?.normalizedUrl

    private fun readSnapshot(): AiSettings {
        val consent = prefs.getBoolean(KEY_CONSENT_ACCEPTED, false)
        // 防御性约束：若 prefs 被手动改写为 enabled=true 但未同意，强制按关闭态处理
        val enabled = consent && prefs.getBoolean(KEY_ENABLED, false)
        val storedUrl = prefs.getString(KEY_BASE_URL, DEFAULT_BASE_URL).orEmpty()
        val safeUrl = when (val checked = validateBaseUrl(storedUrl)) {
            is BaseUrlValidationResult.Valid -> checked.normalizedUrl
            // 非法值不能回落官方端点：那会把指向自建网关/内网的 key 发给 OpenAI。
            // 原值留着，由客户端每次请求前的校验拒掉（OpenAiCompatibleClient 的 validateBaseUrl）
            is BaseUrlValidationResult.Invalid -> storedUrl
        }
        val sealedKey = prefs.getString(KEY_API_KEY_SEALED, null).orEmpty()
        val boundScope = normalizeBaseUrlOrNull(prefs.getString(KEY_API_KEY_BOUND_BASE_URL, null).orEmpty())
        val hasBoundKey = sealedKey.isNotEmpty() && boundScope != null && boundScope == safeUrl
        val rawPolicy = prefs.getString(KEY_VLM_POLICY, VlmActionPolicy.ADVISE_ONLY.name)
        val policy = VlmActionPolicy.entries.firstOrNull { it.name == rawPolicy }
            ?: VlmActionPolicy.ADVISE_ONLY
        return AiSettings(
            enabled = enabled,
            consentAccepted = consent,
            baseUrl = safeUrl,
            hasApiKey = hasBoundKey,
            textModel = prefs.getString(KEY_TEXT_MODEL, "").orEmpty().trim(),
            visionModel = prefs.getString(KEY_VISION_MODEL, "").orEmpty().trim(),
            timeoutSeconds = prefs.getInt(KEY_TIMEOUT_SECONDS, DEFAULT_TIMEOUT_SECONDS)
                .coerceIn(MIN_TIMEOUT_SECONDS, MAX_TIMEOUT_SECONDS),
            dailyCallLimit = prefs.getInt(KEY_DAILY_CALL_LIMIT, DEFAULT_DAILY_CALL_LIMIT)
                .coerceIn(MIN_DAILY_CALL_LIMIT, MAX_DAILY_CALL_LIMIT),
            chatAssistantEnabled = prefs.getBoolean(KEY_CHAT_ENABLED, true),
            logDiagnosisEnabled = prefs.getBoolean(KEY_LOG_DIAG_ENABLED, true),
            redeemExtractorEnabled = prefs.getBoolean(KEY_REDEEM_ENABLED, true),
            vlmFallbackEnabled = prefs.getBoolean(KEY_VLM_ENABLED, false),
            vlmPolicy = policy,
        )
    }

    companion object {
        const val PREFS_NAME = "petit_ai_settings"
        const val DEFAULT_BASE_URL = "https://api.openai.com/v1"
        const val MIN_TIMEOUT_SECONDS = 10
        const val MAX_TIMEOUT_SECONDS = 180
        const val DEFAULT_TIMEOUT_SECONDS = 60
        const val MIN_DAILY_CALL_LIMIT = 1
        const val MAX_DAILY_CALL_LIMIT = 1000
        const val DEFAULT_DAILY_CALL_LIMIT = 100

        private const val KEY_ENABLED = "enabled"
        private const val KEY_CONSENT_ACCEPTED = "consent_accepted"
        private const val KEY_BASE_URL = "base_url"
        private const val KEY_API_KEY_SEALED = "api_key_sealed"
        private const val KEY_API_KEY_BOUND_BASE_URL = "api_key_bound_base_url"
        private const val KEY_TEXT_MODEL = "text_model"
        private const val KEY_VISION_MODEL = "vision_model"
        private const val KEY_TIMEOUT_SECONDS = "timeout_seconds"
        private const val KEY_DAILY_CALL_LIMIT = "daily_call_limit"
        private const val KEY_CHAT_ENABLED = "chat_assistant_enabled"
        private const val KEY_LOG_DIAG_ENABLED = "log_diagnosis_enabled"
        private const val KEY_REDEEM_ENABLED = "redeem_extractor_enabled"
        private const val KEY_VLM_ENABLED = "vlm_fallback_enabled"
        private const val KEY_VLM_POLICY = "vlm_policy"
    }
}
