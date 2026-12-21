package com.aliothmoon.maafw.security

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import timber.log.Timber
import java.nio.charset.StandardCharsets
import java.security.KeyStore
import java.security.SecureRandom
import java.security.Security
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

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
        private const val KEYSTORE_PROVIDER: String = "AndroidKeyStore"
        private const val DEFAULT_KEY_ALIAS: String = "petitmeow_credential_cipher_v1"
        private const val TRANSFORMATION: String = "AES/GCM/NoPadding"
        private const val GCM_IV_BYTES: Int = 12
        private const val GCM_TAG_BITS: Int = 128
        private const val AES_KEY_BYTES: Int = 32

        private val sharedDefault: CredentialCipher by lazy {
            val backend = createDefaultBackend()
            CredentialCipher(backend)
        }

        fun default(): CredentialCipher = sharedDefault

        /** JVM 单元测试与无 Keystore 环境专用的内存 AES-256-GCM 加解密实例。 */
        fun inMemoryForTest(rawKey: ByteArray? = null): CredentialCipher {
            val keyBytes = rawKey?.copyOf(AES_KEY_BYTES) ?: ByteArray(AES_KEY_BYTES).also {
                SecureRandom().nextBytes(it)
            }
            val key = SecretKeySpec(keyBytes, "AES")
            return CredentialCipher(SoftwareAesGcmBackend(key))
        }

        private fun isAndroidRuntime(): Boolean {
            val vmName = System.getProperty("java.vm.name").orEmpty()
            val vendor = System.getProperty("java.vendor").orEmpty()
            return vmName.contains("Dalvik", ignoreCase = true) ||
                vendor.contains("Android", ignoreCase = true)
        }

        /**
         * 生产 Android 运行时必须绑定 AndroidKeyStore，绝不静默降级至进程内随机密钥；
         * 仅在纯宿主 JVM 单测环境（未注册 AndroidKeyStore Provider）下显式使用软件 AES-256-GCM 后端。
         */
        private fun createDefaultBackend(): CredentialCipherBackend {
            if (Security.getProvider(KEYSTORE_PROVIDER) != null) {
                val ks = KeyStore.getInstance(KEYSTORE_PROVIDER)
                ks.load(null)
                return AndroidKeystoreBackend(DEFAULT_KEY_ALIAS)
            }
            if (isAndroidRuntime()) {
                throw IllegalStateException("AndroidKeyStore provider is unavailable on Android runtime")
            }
            Timber.w("CredentialCipher: AndroidKeyStore provider unavailable on host JVM; using in-memory AES-256-GCM backend")
            val fallbackBytes = ByteArray(AES_KEY_BYTES).also { SecureRandom().nextBytes(it) }
            return SoftwareAesGcmBackend(SecretKeySpec(fallbackBytes, "AES"))
        }

        internal fun encryptWithKey(
            plaintext: String,
            key: SecretKey,
            explicitIv: ByteArray?,
        ): String {
            val cipher = Cipher.getInstance(TRANSFORMATION)
            if (explicitIv != null) {
                cipher.init(Cipher.ENCRYPT_MODE, key, GCMParameterSpec(GCM_TAG_BITS, explicitIv))
            } else {
                cipher.init(Cipher.ENCRYPT_MODE, key)
            }
            val iv = cipher.iv
                ?: throw IllegalStateException("AES-GCM cipher did not produce an IV")
            require(iv.size == GCM_IV_BYTES) { "Unexpected GCM IV length: ${iv.size}" }
            val plainBytes = plaintext.toByteArray(StandardCharsets.UTF_8)
            val encrypted = try {
                cipher.doFinal(plainBytes)
            } finally {
                plainBytes.fill(0)
            }
            val combined = ByteArray(iv.size + encrypted.size)
            System.arraycopy(iv, 0, combined, 0, iv.size)
            System.arraycopy(encrypted, 0, combined, iv.size, encrypted.size)
            return Base64.getEncoder().encodeToString(combined)
        }

        internal fun decryptWithKey(payload: String, key: SecretKey): String {
            val combined = Base64.getDecoder().decode(payload)
            require(combined.size > GCM_IV_BYTES) { "Encrypted credential payload is truncated" }
            val iv = combined.copyOfRange(0, GCM_IV_BYTES)
            val body = combined.copyOfRange(GCM_IV_BYTES, combined.size)
            val cipher = Cipher.getInstance(TRANSFORMATION)
            cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(GCM_TAG_BITS, iv))
            val plainBytes = cipher.doFinal(body)
            return try {
                String(plainBytes, StandardCharsets.UTF_8)
            } finally {
                plainBytes.fill(0)
            }
        }
    }

    private class SoftwareAesGcmBackend(
        private val secretKey: SecretKey,
        private val random: SecureRandom = SecureRandom(),
    ) : CredentialCipherBackend {
        override fun encrypt(plaintext: String): String {
            val iv = ByteArray(GCM_IV_BYTES).also { random.nextBytes(it) }
            return encryptWithKey(plaintext, secretKey, explicitIv = iv)
        }

        override fun decrypt(ciphertext: String): String =
            decryptWithKey(ciphertext, secretKey)
    }

    private class AndroidKeystoreBackend(
        private val keyAlias: String,
    ) : CredentialCipherBackend {
        private val lock = Any()

        private fun getOrCreateKey(): SecretKey = synchronized(lock) {
            val keyStore = KeyStore.getInstance(KEYSTORE_PROVIDER).apply { load(null) }
            val existing = keyStore.getKey(keyAlias, null) as? SecretKey
            if (existing != null) return existing
            val keyGenerator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE_PROVIDER)
            val spec = KeyGenParameterSpec.Builder(
                keyAlias,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .setRandomizedEncryptionRequired(true)
                .build()
            keyGenerator.init(spec)
            keyGenerator.generateKey()
        }

        override fun encrypt(plaintext: String): String =
            encryptWithKey(plaintext, getOrCreateKey(), explicitIv = null)

        override fun decrypt(ciphertext: String): String =
            decryptWithKey(ciphertext, getOrCreateKey())
    }
}
