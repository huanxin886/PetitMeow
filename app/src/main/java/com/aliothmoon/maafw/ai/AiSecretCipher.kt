package com.aliothmoon.maafw.ai

import com.aliothmoon.maafw.domain.SECRET_MASK
import com.aliothmoon.maafw.security.KeystoreAesGcm
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import kotlinx.coroutines.CancellationException

/**
 * BYOK API Key 加解密抽象。
 *
 * 生产环境使用 [AndroidKeystoreSecretCipher] 绑定设备 Keystore；
 * 纯 JVM 单测可注入内存 fake 实现，避免依赖 Robolectric。
 */
interface SecretCipher {
    fun encrypt(plaintext: String): String
    fun decrypt(sealed: String): String
}

/** 密钥加解密失败异常（消息严禁包含明文或密文片段）。 */
class SecretCipherException(
    message: String,
    cause: Throwable? = null,
) : RuntimeException(message, cause)

/**
 * 基于 `AndroidKeyStore` 的 `AES/GCM/NoPadding` 密钥封装器。
 *
 * - 密钥别名固定为 `maafw.ai-byok-key`（256-bit，开启随机化加密）；
 * - 每次加密由 Keystore 自动生成 12-byte 随机 IV（不可手工传 IV，否则 API 23+ Keystore 抛异常）；
 * - 持久化格式：`v1:<base64(iv)>:<base64(ciphertext_with_128bit_tag)>`；
 * - 使用 `java.util.Base64`（minSdk=28 原生支持），避免 `android.util.Base64` 在纯 JVM 单测下返回 null。
 */
class AndroidKeystoreSecretCipher(
    private val keyAlias: String = DEFAULT_KEY_ALIAS,
) : SecretCipher {

    override fun encrypt(plaintext: String): String {
        if (plaintext.isEmpty()) return ""
        return try {
            val parts = KeystoreAesGcm.encryptWithKeystore(keyAlias, plaintext)
            KeystoreAesGcm.encodeSplitNoPad(FORMAT_PREFIX, parts)
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: SecretCipherException) {
            throw e
        } catch (e: Exception) {
            throw SecretCipherException("Failed to encrypt secret via AndroidKeyStore.", e)
        }
    }

    override fun decrypt(sealed: String): String {
        if (sealed.isEmpty()) return ""
        return try {
            val parts = KeystoreAesGcm.decodeSplit(FORMAT_PREFIX, sealed)
            KeystoreAesGcm.decryptWithKeystore(keyAlias, parts)
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: SecretCipherException) {
            throw e
        } catch (e: Exception) {
            throw SecretCipherException("Failed to decrypt secret via AndroidKeyStore.", e)
        }
    }

    companion object {
        const val DEFAULT_KEY_ALIAS = "maafw.ai-byok-key"
        const val FORMAT_PREFIX = "v1"
        const val GCM_IV_BYTES = KeystoreAesGcm.GCM_IV_BYTES
        const val GCM_TAG_BITS = KeystoreAesGcm.GCM_TAG_BITS
    }
}

/**
 * AI 模块统一脱敏出口。
 *
 * 底层直接委托 [UnifiedRedactor]（[RedactionProfile.EXTERNAL_TELEMETRY]），
 * 确保 API Key、Bearer Token、UID、昵称、路径、兑换码、设备地址等绝不出现在日志、异常或 UI 错误条中。
 */
object AiSecretScrubber {

    /** 全量脱敏（用于日志诊断、错误消息、工具输出与审批摘要）。 */
    fun scrub(input: String, vararg dynamicSecrets: String?): String {
        if (input.isEmpty()) return input
        val secrets = dynamicSecrets
            .asSequence()
            .filterNotNull()
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .distinct()
            .toList()
        return UnifiedRedactor.redactText(
            input = input,
            profile = RedactionProfile.EXTERNAL_TELEMETRY,
            dynamicSecrets = secrets,
            dynamicSecretMask = SECRET_MASK,
        )
    }

    /** 截断并脱敏异常文本，防止第三方服务端返回大段 HTML 或回显密钥。 */
    fun scrubError(
        rawMessage: String?,
        fallback: String,
        apiKey: String? = null,
        maxLength: Int = DEFAULT_ERROR_MAX_LEN,
    ): String {
        val base = rawMessage?.trim().takeUnless { it.isNullOrEmpty() } ?: fallback
        val clean = scrub(base, apiKey).replace(Regex("""\s+"""), " ").trim()
        if (clean.isEmpty()) return fallback
        return if (clean.length <= maxLength) clean else clean.take(maxLength) + "..."
    }

    private const val DEFAULT_ERROR_MAX_LEN = 360
}
