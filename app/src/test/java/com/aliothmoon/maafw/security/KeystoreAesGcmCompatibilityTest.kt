package com.aliothmoon.maafw.security

import com.aliothmoon.maafw.ai.AndroidKeystoreSecretCipher
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.FishingHourlyFile
import java.io.File
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.time.ZoneId
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * K2 密文线格式历史兼容回归测试 + K1 `AccountScopedStats` hourly 单损坏不锁死回归测试。
 */
class KeystoreAesGcmCompatibilityTest {

    private val fixedKeyBytes = ByteArray(32) { (it + 11).toByte() }
    private val fixedIv = ByteArray(12) { (it + 31).toByte() }

    private fun rawEncrypt(plaintext: String): ByteArray {
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        val key = SecretKeySpec(fixedKeyBytes, "AES")
        cipher.init(Cipher.ENCRYPT_MODE, key, GCMParameterSpec(128, fixedIv))
        return cipher.doFinal(plaintext.toByteArray(StandardCharsets.UTF_8))
    }

    @Test
    fun allThreeLegacyWireFormatsDecodeAndEncodeBitIdentically() {
        val key = KeystoreAesGcm.createSoftwareKey(fixedKeyBytes)
        val plaintext = "sk-legacy-测试密码-!@#123456"
        val legacyRawCt = rawEncrypt(plaintext)

        // 1. AiSecretCipher 旧线格式: v1:<b64_no_pad(iv)>:<b64_no_pad(ct)>
        val noPadEnc = Base64.getEncoder().withoutPadding()
        val legacyAiWire = "${AndroidKeystoreSecretCipher.FORMAT_PREFIX}:${noPadEnc.encodeToString(fixedIv)}:${noPadEnc.encodeToString(legacyRawCt)}"
        val decodedAiParts = KeystoreAesGcm.decodeSplit(AndroidKeystoreSecretCipher.FORMAT_PREFIX, legacyAiWire)
        assertEquals(plaintext, KeystoreAesGcm.decryptParts(decodedAiParts.iv, decodedAiParts.ciphertext, key))
        val reEncodedAi = KeystoreAesGcm.encodeSplitNoPad(
            AndroidKeystoreSecretCipher.FORMAT_PREFIX,
            KeystoreAesGcm.encryptParts(plaintext, key, explicitIv = fixedIv),
        )
        assertEquals(legacyAiWire, reEncodedAi)

        // 2. OptionSecretCipher 旧线格式: v1:<b64_padded(iv || ct)>
        val legacyOptionWire = "v1:" + Base64.getEncoder().encodeToString(fixedIv + legacyRawCt)
        val decodedOptionParts = KeystoreAesGcm.decodeCombinedBase64(legacyOptionWire.removePrefix("v1:"))
        assertEquals(plaintext, KeystoreAesGcm.decryptParts(decodedOptionParts.iv, decodedOptionParts.ciphertext, key))
        val reEncodedOption = "v1:" + KeystoreAesGcm.encodeCombinedBase64(
            KeystoreAesGcm.encryptParts(plaintext, key, explicitIv = fixedIv),
        )
        assertEquals(legacyOptionWire, reEncodedOption)

        // 3. CredentialCipher 旧线格式: enc:v1:<b64_padded(iv || ct)>
        val legacyCredWire = CredentialCipher.PREFIX_V1 + Base64.getEncoder().encodeToString(fixedIv + legacyRawCt)
        val credCipher = CredentialCipher.inMemoryForTest(fixedKeyBytes)
        val detailed = credCipher.decryptDetailed(legacyCredWire)
        assertEquals(plaintext, detailed.plaintext)
        assertFalse(detailed.migratedFromLegacyPlaintext)

        val sealed = credCipher.encrypt(plaintext)
        assertTrue(sealed.startsWith(CredentialCipher.PREFIX_V1))
        assertNotEquals(legacyCredWire, sealed) // 随机 IV 保证同明文不同密文
        assertEquals(plaintext, credCipher.decrypt(sealed))

        // 历史明文透明迁移
        val legacyPlain = credCipher.decryptDetailed("plain-legacy-token")
        assertEquals("plain-legacy-token", legacyPlain.plaintext)
        assertTrue(legacyPlain.migratedFromLegacyPlaintext)
    }

    @Test
    fun tamperedOrTruncatedPayloadsAreRejected() {
        val key = KeystoreAesGcm.createSoftwareKey(fixedKeyBytes)
        val parts = KeystoreAesGcm.encryptParts("secret-value", key, explicitIv = fixedIv)
        val tamperedCt = parts.ciphertext.copyOf().apply { this[lastIndex] = (this[lastIndex].toInt() xor 0xFF).toByte() }

        assertTrue(runCatching { KeystoreAesGcm.decryptParts(parts.iv, tamperedCt, key) }.isFailure)
        assertTrue(runCatching { KeystoreAesGcm.decodeCombinedBase64(Base64.getEncoder().encodeToString(ByteArray(12))) }.isFailure)
        assertTrue(runCatching { KeystoreAesGcm.decodeSplit("v1", "v2:aaaa:bbbb") }.isFailure)
        assertTrue(runCatching { KeystoreAesGcm.decodeSplit("v1", "v1:short:aaaa") }.isFailure)
    }

    @Test
    fun accountScopedStatsHourlySingleCorruptionDoesNotDeadlockWritesWhileDualCorruptionBlocks() {
        val root = Files.createTempDirectory("acct-hourly-corrupt-").toFile()
        try {
            val statsRoot = File(root, "stats")
            val fishDir = File(root, "fish")
            val harvestDir = File(root, "harvest")
            statsRoot.mkdirs()

            // 单文件损坏（无 .bak）：隔离证物但不锁死 hourly 写盘（修复 AccountScopedStats:623-624）
            val hourlyFile = File(statsRoot, AccountScopedStats.HOURLY_FILE_NAME)
            hourlyFile.writeText("{corrupt-only-primary", Charsets.UTF_8)

            val mgrSingle = AccountScopedStats(
                statsRootDir = statsRoot,
                legacyFishingDir = fishDir,
                legacyHarvestDir = harvestDir,
                clock = { 1_765_872_000_000L },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            assertFalse("Single hourly corruption without .bak must not block writes", mgrSingle.isHourlyPersistBlocked)
            mgrSingle.recordFishCatch(
                fishName = "锦鲤",
                rarity = "gold",
                isRadiant = false,
                isNew = false,
                mode = "pond",
                timestampMs = 1_765_872_000_000L,
            )
            assertTrue("New hourly catch must persist after single corruption", hourlyFile.isFile)
            assertEquals(1, mgrSingle.hourlyState.value.hourlyCounts.sum())

            // 主备双损坏：必须锁死 hourly 写盘直到 clearCurrentHourly()
            val hourlyBak = File(statsRoot, "${AccountScopedStats.HOURLY_FILE_NAME}.bak")
            hourlyFile.writeText("{dual-corrupt-primary", Charsets.UTF_8)
            hourlyBak.writeText("{dual-corrupt-bak", Charsets.UTF_8)
            val mgrDual = AccountScopedStats(
                statsRootDir = statsRoot,
                legacyFishingDir = fishDir,
                legacyHarvestDir = harvestDir,
                clock = { 1_765_872_005_000L },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            assertTrue("Dual hourly corruption must block writes", mgrDual.isHourlyPersistBlocked)
            assertFalse(hourlyFile.exists())
            mgrDual.recordFishCatch(
                fishName = "草鱼",
                rarity = "normal",
                isRadiant = false,
                isNew = false,
                mode = "pond",
                timestampMs = 1_765_872_010_000L,
            )
            assertFalse("Blocked hourly must not silently recreate file", hourlyFile.exists())

            assertTrue(mgrDual.clearCurrentHourly())
            assertFalse(mgrDual.isHourlyPersistBlocked)
            assertTrue(hourlyFile.isFile)
            assertEquals(FishingHourlyFile().hourlyCounts, mgrDual.hourlyState.value.hourlyCounts)
        } finally {
            root.deleteRecursively()
        }
    }
}
