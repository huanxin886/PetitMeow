package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.security.KeystoreAesGcm
import kotlinx.coroutines.CancellationException
import timber.log.Timber

/**
 * PI password 字段的落盘加密：AndroidKeyStore 里一把不可导出的 AES-GCM 密钥（alias 固定为 `maafw.option-secrets`）。
 *
 * 密钥不随备份走：云备份恢复到新机、清数据后恢复出来的密文都解不开，[open] 返回 null，
 * 调用方当作没填、让用户重输一次。协议不要求密文跨设备可解。
 */
object OptionSecretCipher {

    private const val KEY_ALIAS = "maafw.option-secrets"

    /** 密文格式带版本前缀 `v1:<b64(iv||ct)>`，换算法时旧密文还认得出来。 */
    private const val FORMAT_PREFIX = "v1:"

    fun seal(plain: String): String? = try {
        val parts = KeystoreAesGcm.encryptWithKeystore(KEY_ALIAS, plain)
        FORMAT_PREFIX + KeystoreAesGcm.encodeCombinedBase64(parts)
    } catch (ce: CancellationException) {
        throw ce
    } catch (e: Exception) {
        Timber.e(e, "Seal option secret failed")
        null
    }

    fun open(sealed: String): String? {
        if (!sealed.startsWith(FORMAT_PREFIX)) {
            Timber.w("Unknown option secret format, dropped")
            return null
        }
        return try {
            val parts = KeystoreAesGcm.decodeCombinedBase64(sealed.removePrefix(FORMAT_PREFIX))
            KeystoreAesGcm.decryptWithKeystore(KEY_ALIAS, parts)
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "Open option secret failed, treating it as unset")
            null
        }
    }
}
