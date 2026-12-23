package com.aliothmoon.maafw.security

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.nio.charset.StandardCharsets
import java.security.KeyStore
import java.security.SecureRandom
import java.security.Security
import java.util.Base64
import java.util.concurrent.ConcurrentHashMap
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * 统一的 `AndroidKeyStore` AES-256-GCM 底层原语与历史线格式编解码助手。
 *
 * - 由调用方显式指定既有 alias，严禁混用或改动老用户密钥别名；
 * - 所有加解密在 `finally` 中零化临时 UTF-8 明文字节；
 * - Android 生产环境缺少 `AndroidKeyStore` 时绝不静默降级至内存密钥；
 * - 兼容全仓三套历史密文线格式：`AiSecretCipher`（split 无填充 Base64）、
 *   `OptionSecretCipher`（`v1:` + combined Base64）、`CredentialCipher`（`enc:v1:` + combined Base64）。
 */
object KeystoreAesGcm {
    const val KEYSTORE_PROVIDER: String = "AndroidKeyStore"
    const val TRANSFORMATION: String = "AES/GCM/NoPadding"
    const val GCM_IV_BYTES: Int = 12
    const val GCM_TAG_BITS: Int = 128
    const val GCM_TAG_BYTES: Int = GCM_TAG_BITS / 8
    const val KEY_SIZE_BITS: Int = 256
    const val AES_KEY_BYTES: Int = KEY_SIZE_BITS / 8

    private val aliasLocks = ConcurrentHashMap<String, Any>()

    class SealedParts(val iv: ByteArray, val ciphertext: ByteArray)

    fun isAndroidKeyStoreAvailable(): Boolean = Security.getProvider(KEYSTORE_PROVIDER) != null

    fun isAndroidRuntime(): Boolean {
        val vmName = System.getProperty("java.vm.name").orEmpty()
        val vendor = System.getProperty("java.vendor").orEmpty()
        return vmName.contains("Dalvik", ignoreCase = true) || vendor.contains("Android", ignoreCase = true)
    }

    /** 加载既有 Keystore 密钥；不存在时返回 null（解密路径不顺手新建密钥）。 */
    fun loadExistingKey(alias: String): SecretKey? = synchronized(lockFor(alias)) {
        KeyStore.getInstance(KEYSTORE_PROVIDER).apply { load(null) }.getKey(alias, null) as? SecretKey
    }

    fun getOrCreateKey(alias: String): SecretKey = synchronized(lockFor(alias)) {
        val ks = KeyStore.getInstance(KEYSTORE_PROVIDER).apply { load(null) }
        (ks.getKey(alias, null) as? SecretKey)?.let { return it }
        val spec = KeyGenParameterSpec.Builder(alias, KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(KEY_SIZE_BITS)
            .setRandomizedEncryptionRequired(true)
            .build()
        KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE_PROVIDER).apply { init(spec) }.generateKey()
    }

    /** 构造纯内存 AES-256 软件密钥（仅限宿主 JVM 单测使用）。 */
    fun createSoftwareKey(rawKey: ByteArray? = null, random: SecureRandom = SecureRandom()): SecretKey {
        val bytes = rawKey?.copyOf(AES_KEY_BYTES) ?: ByteArray(AES_KEY_BYTES).also(random::nextBytes)
        return SecretKeySpec(bytes, "AES")
    }

    fun encryptParts(plaintext: String, key: SecretKey, explicitIv: ByteArray? = null): SealedParts {
        val cipher = Cipher.getInstance(TRANSFORMATION)
        if (explicitIv != null) {
            require(explicitIv.size == GCM_IV_BYTES) { "Invalid explicit GCM IV length: ${explicitIv.size}" }
            cipher.init(Cipher.ENCRYPT_MODE, key, GCMParameterSpec(GCM_TAG_BITS, explicitIv))
        } else {
            // Keystore setRandomizedEncryptionRequired(true) 下必须由系统生成随机 IV
            cipher.init(Cipher.ENCRYPT_MODE, key)
        }
        val iv = cipher.iv ?: throw IllegalStateException("AES-GCM cipher did not produce an IV")
        require(iv.size == GCM_IV_BYTES) { "Unexpected GCM IV length: ${iv.size}" }
        val plainBytes = plaintext.toByteArray(StandardCharsets.UTF_8)
        val ciphertext = try {
            cipher.doFinal(plainBytes)
        } finally {
            plainBytes.fill(0)
        }
        return SealedParts(iv = iv, ciphertext = ciphertext)
    }

    fun decryptParts(iv: ByteArray, ciphertext: ByteArray, key: SecretKey): String {
        require(iv.size == GCM_IV_BYTES) { "Invalid GCM IV length: ${iv.size}" }
        require(ciphertext.size >= GCM_TAG_BYTES) { "Truncated GCM ciphertext" }
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(GCM_TAG_BITS, iv))
        val plainBytes = cipher.doFinal(ciphertext)
        return try {
            String(plainBytes, StandardCharsets.UTF_8)
        } finally {
            plainBytes.fill(0)
        }
    }

    fun encryptWithKeystore(alias: String, plaintext: String): SealedParts =
        synchronized(lockFor(alias)) { encryptParts(plaintext, getOrCreateKey(alias), explicitIv = null) }

    fun decryptWithKeystore(alias: String, parts: SealedParts): String = synchronized(lockFor(alias)) {
        val key = loadExistingKey(alias) ?: throw IllegalStateException("Keystore key alias is missing.")
        decryptParts(parts.iv, parts.ciphertext, key)
    }

    fun encodeCombinedBase64(parts: SealedParts): String {
        val combined = ByteArray(parts.iv.size + parts.ciphertext.size)
        System.arraycopy(parts.iv, 0, combined, 0, parts.iv.size)
        System.arraycopy(parts.ciphertext, 0, combined, parts.iv.size, parts.ciphertext.size)
        return Base64.getEncoder().encodeToString(combined)
    }

    fun decodeCombinedBase64(payload: String): SealedParts {
        val combined = Base64.getDecoder().decode(payload)
        require(combined.size >= GCM_IV_BYTES + GCM_TAG_BYTES) { "Encrypted payload is truncated" }
        return SealedParts(combined.copyOfRange(0, GCM_IV_BYTES), combined.copyOfRange(GCM_IV_BYTES, combined.size))
    }

    fun encodeSplitNoPad(prefix: String, parts: SealedParts): String {
        val encoder = Base64.getEncoder().withoutPadding()
        return "$prefix:${encoder.encodeToString(parts.iv)}:${encoder.encodeToString(parts.ciphertext)}"
    }

    fun decodeSplit(prefix: String, sealed: String): SealedParts {
        val parts = sealed.split(':')
        require(parts.size == 3 && parts[0] == prefix) { "Unsupported sealed secret format." }
        val decoder = Base64.getDecoder()
        val iv = decoder.decode(parts[1])
        require(iv.size == GCM_IV_BYTES) { "Invalid sealed GCM IV length: ${iv.size}." }
        val ciphertext = decoder.decode(parts[2])
        require(ciphertext.size >= GCM_TAG_BYTES) { "Truncated sealed ciphertext." }
        return SealedParts(iv, ciphertext)
    }

    private fun lockFor(alias: String): Any = aliasLocks.computeIfAbsent(alias) { Any() }
}
