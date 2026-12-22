package com.aliothmoon.maafw.security

import java.security.KeyStore
import java.security.SecureRandom
import javax.crypto.SecretKey
import timber.log.Timber

/**
 * 05-08：敏感凭据加解密后端抽象，便于在 Android Keystore（生产）与内存 AES-GCM（JVM 单测）间无缝切换。
 */
interface CredentialCipherBackend {
    fun encrypt(plaintext: String): String
    fun decrypt(ciphertext: String): String
}

/**
 * 05-08：基于 Android Keystore AES-256-GCM 的凭据加解密助手，支持旧版明文透明迁移。
 *
 * 密文格式：`enc:v1:<base64(12-byte IV || ciphertext+16-byte GCM tag)>`；
 * 读取时若不带 `enc:v1:` 前缀，视为历史明文，返回明文并标记 `migratedFromLegacyPlaintext = true` 供调用方回写密文。
 */
class CredentialCipher(
    private val backend: CredentialCipherBackend,
) {
    data class DecryptResult(
        val plaintext: String,
        val migratedFromLegacyPlaintext: Boolean,
    )

    fun isEncrypted(stored: String?): Boolean =
        !stored.isNullOrEmpty() && stored.startsWith(PREFIX_V1)

    fun encrypt(plaintext: String): String {
        if (plaintext.isEmpty()) return ""
        if (isEncrypted(plaintext)) return plaintext
        return PREFIX_V1 + backend.encrypt(plaintext)
    }

    fun decryptDetailed(stored: String?): DecryptResult {
        if (stored.isNullOrEmpty()) {
            return DecryptResult(plaintext = "", migratedFromLegacyPlaintext = false)
        }
        if (!stored.startsWith(PREFIX_V1)) {
            return DecryptResult(plaintext = stored, migratedFromLegacyPlaintext = true)
        }
        val payload = stored.removePrefix(PREFIX_V1)
        val plain = backend.decrypt(payload)
        return DecryptResult(plaintext = plain, migratedFromLegacyPlaintext = false)
    }

    fun decrypt(stored: String?): String = decryptDetailed(stored).plaintext

    companion object {
        const val PREFIX_V1: String = "enc:v1:"
        private const val DEFAULT_KEY_ALIAS: String = "petitmeow_credential_cipher_v1"

        private val sharedDefault: CredentialCipher by lazy {
            CredentialCipher(createDefaultBackend())
        }

        fun default(): CredentialCipher = sharedDefault

        /** JVM 单元测试与无 Keystore 环境专用的内存 AES-256-GCM 加解密实例。 */
        fun inMemoryForTest(rawKey: ByteArray? = null): CredentialCipher =
            CredentialCipher(SoftwareAesGcmBackend(KeystoreAesGcm.createSoftwareKey(rawKey)))

        /**
         * 生产 Android 运行时必须绑定 AndroidKeyStore，绝不静默降级至进程内随机密钥；
         * 仅在纯宿主 JVM 单测环境（未注册 AndroidKeyStore Provider）下显式使用软件 AES-256-GCM 后端。
         */
        private fun createDefaultBackend(): CredentialCipherBackend {
            if (KeystoreAesGcm.isAndroidKeyStoreAvailable()) {
                KeyStore.getInstance(KeystoreAesGcm.KEYSTORE_PROVIDER).load(null)
                return AndroidKeystoreBackend(DEFAULT_KEY_ALIAS)
            }
            if (KeystoreAesGcm.isAndroidRuntime()) {
                throw IllegalStateException("AndroidKeyStore provider is unavailable on Android runtime")
            }
            Timber.w("CredentialCipher: AndroidKeyStore provider unavailable on host JVM; using in-memory AES-256-GCM backend")
            return SoftwareAesGcmBackend(KeystoreAesGcm.createSoftwareKey())
        }
    }

    private class SoftwareAesGcmBackend(
        private val secretKey: SecretKey,
        private val random: SecureRandom = SecureRandom(),
    ) : CredentialCipherBackend {
        override fun encrypt(plaintext: String): String {
            val iv = ByteArray(KeystoreAesGcm.GCM_IV_BYTES).also { random.nextBytes(it) }
            return KeystoreAesGcm.encodeCombinedBase64(
                KeystoreAesGcm.encryptParts(plaintext, secretKey, explicitIv = iv),
            )
        }

        override fun decrypt(ciphertext: String): String {
            val parts = KeystoreAesGcm.decodeCombinedBase64(ciphertext)
            return KeystoreAesGcm.decryptParts(parts.iv, parts.ciphertext, secretKey)
        }
    }

    private class AndroidKeystoreBackend(
        private val keyAlias: String,
    ) : CredentialCipherBackend {
        override fun encrypt(plaintext: String): String =
            KeystoreAesGcm.encodeCombinedBase64(KeystoreAesGcm.encryptWithKeystore(keyAlias, plaintext))

        override fun decrypt(ciphertext: String): String =
            KeystoreAesGcm.decryptWithKeystore(keyAlias, KeystoreAesGcm.decodeCombinedBase64(ciphertext))
    }
}
