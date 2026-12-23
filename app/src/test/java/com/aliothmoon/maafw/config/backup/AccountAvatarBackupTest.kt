package com.aliothmoon.maafw.config.backup

import com.aliothmoon.maafw.stats.AccountScopedStats
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/** 账号自定义头像二进制备份、PNG 魔数校验、路径白名单拦截与事务回滚单测。 */
class AccountAvatarBackupTest {

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    private fun samplePng(tag: Int, width: Int = 256, height: Int = 256): ByteArray = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D,
        0x49, 0x48, 0x44, 0x52, // IHDR
        ((width ushr 24) and 0xFF).toByte(),
        ((width ushr 16) and 0xFF).toByte(),
        ((width ushr 8) and 0xFF).toByte(),
        (width and 0xFF).toByte(),
        ((height ushr 24) and 0xFF).toByte(),
        ((height ushr 16) and 0xFF).toByte(),
        ((height ushr 8) and 0xFF).toByte(),
        (height and 0xFF).toByte(),
        0x08, 0x06, 0x00, 0x00, 0x00, tag.toByte(),
    )

    private fun makeRawZip(entries: List<Pair<String, ByteArray>>): ByteArray {
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            for ((name, bytes) in entries) {
                zos.putNextEntry(ZipEntry(name))
                zos.write(bytes)
                zos.closeEntry()
            }
        }
        return bos.toByteArray()
    }

    @Test
    fun `account avatar PNG round-trips losslessly via full backup ZIP and rolls back cleanly`() {
        val srcExt = tempDir("avatar-bk-src-")
        val dstExt = tempDir("avatar-bk-dst-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcExt)
            val dstLayout = StorageLayout(externalRoot = dstExt)
            val acctKey = "acct_0123456789abcdef"
            val avatarRel = "account_stats/accounts/$acctKey/${AccountScopedStats.AVATAR_FILE_NAME}"
            val pngBytes = samplePng(0x5A)

            val indexJson = """{"schemaVersion":1,"multiAccountEnabled":true,"activeAccountKey":"$acctKey","nextSlotNumber":2,"accounts":[{"accountKey":"$acctKey","slotNumber":1,"alias":"大号","avatarFileName":"avatar.png","avatarIconName":"","avatarToken":777}]}"""
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/account_index.json"), indexJson)
            AtomicFileStore.writeBytesAtomic(File(srcExt, avatarRel), pngBytes)
            // 伪装坏图不应混入导出 ZIP
            AtomicFileStore.writeBytesAtomic(
                File(srcExt, "account_stats/accounts/acct_fedcba9876543210/${AccountScopedStats.AVATAR_FILE_NAME}"),
                "not-a-png".toByteArray(),
            )

            val zipBytes = FullDataBackupHelper.exportZipBytes(srcLayout)
            val decoded = FullDataBackupHelper.readZipPayload(ByteArrayInputStream(zipBytes))
            assertEquals(setOf(avatarRel), decoded.accountAvatars.keys)
            assertArrayEquals(pngBytes, decoded.accountAvatars[avatarRel])

            val tx = FullDataBackupHelper.restoreZipWithRollback(dstLayout, zipBytes)
            val restoredAvatar = File(dstExt, avatarRel)
            assertTrue(restoredAvatar.isFile)
            assertArrayEquals(pngBytes, restoredAvatar.readBytes())

            // 事务回滚应撤销新建的头像文件
            tx.rollback()
            assertFalse(restoredAvatar.exists())
        } finally {
            srcExt.deleteRecursively()
            dstExt.deleteRecursively()
        }
    }

    @Test
    fun `disallowed account avatar paths and forged magic payloads are rejected`() {
        val badZips = listOf(
            // 伪造 PNG 魔数
            "account_stats/accounts/acct_0123456789abcdef/avatar.png" to "not-a-real-png".toByteArray(),
            // 非法账号目录名
            "account_stats/accounts/default/avatar.png" to samplePng(1),
            // 非固定文件名
            "account_stats/accounts/acct_0123456789abcdef/other.png" to samplePng(2),
            // 路径穿越
            "account_stats/accounts/../avatar.png" to samplePng(3),
        )
        for ((entryName, bytes) in badZips) {
            val zip = makeRawZip(listOf(entryName to bytes))
            try {
                FullDataBackupZipCodec.readArchiveZip(ByteArrayInputStream(zip))
                fail("Expected IOException for malicious avatar entry: $entryName")
            } catch (_: IOException) {
                // expected
            }
        }
    }

    @Test
    fun `png decompression bomb IHDR is rejected during backup collect and restore`() {
        val srcExt = tempDir("avatar-bomb-src-")
        try {
            val acctKey = "acct_0123456789abcdef"
            val avatarRel = "account_stats/accounts/$acctKey/${AccountScopedStats.AVATAR_FILE_NAME}"
            val bomb16k = samplePng(tag = 0x01, width = 16384, height = 16384)
            val bomb4097 = samplePng(tag = 0x02, width = 4097, height = 256)

            // 采集阶段必须跳过 IHDR 维度超限的 PNG 解压炸弹
            AtomicFileStore.writeBytesAtomic(File(srcExt, avatarRel), bomb16k)
            val collected = FullDataBackupAssets.collectAccountAvatars(srcExt.canonicalFile)
            assertTrue("Decompression bomb avatar must not be collected", collected.isEmpty())

            // ZIP 解包与恢复校验必须直接拒绝 IHDR 维度超限载荷
            for (bomb in listOf(bomb16k, bomb4097)) {
                val zip = makeRawZip(listOf(avatarRel to bomb))
                try {
                    FullDataBackupZipCodec.readArchiveZip(ByteArrayInputStream(zip))
                    fail("Expected IOException for forged huge-dimension PNG IHDR")
                } catch (_: IOException) {
                    // expected
                }
                try {
                    FullDataBackupAssets.validateAccountAvatarPayload(avatarRel, bomb)
                    fail("Expected IOException from validateAccountAvatarPayload for forged IHDR")
                } catch (_: IOException) {
                    // expected
                }
            }
        } finally {
            srcExt.deleteRecursively()
        }
    }
}
