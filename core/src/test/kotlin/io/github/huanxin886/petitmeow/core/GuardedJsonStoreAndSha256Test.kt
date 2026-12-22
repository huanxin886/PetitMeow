package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.crypto.sha256WithSize
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import java.io.ByteArrayInputStream
import java.io.File
import java.nio.file.Files
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GuardedJsonStoreAndSha256Test {

    @Serializable
    private data class SampleDoc(
        val schemaVersion: Int = 1,
        val count: Int = 0,
        val label: String = "",
    )

    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
    }

    private fun newStore(file: File, clock: () -> Long = { 10_000L }): GuardedJsonStore<SampleDoc> =
        GuardedJsonStore(
            storeName = "SampleStore",
            fileProvider = { file },
            decoder = { raw ->
                val parsed = json.decodeFromString<SampleDoc>(raw)
                require(parsed.schemaVersion > 0) { "Invalid schemaVersion" }
                parsed
            },
            encoder = { doc -> json.encodeToString(doc) },
            clock = clock,
        )

    @Test
    fun guardedJsonStore_handlesNormalLoadSave_singleBackupRecovery_dualBlock_andClearUnblock() {
        val dir = Files.createTempDirectory("guarded-json-store-").toFile()
        try {
            val file = File(dir, "sample.json")
            val bakFile = AtomicFileStore.backupFileFor(file)
            var nowMs = 100_000L
            val store = newStore(file) { nowMs }

            // 1. 首次空盘加载：不阻塞、无错误
            assertNull(store.load())
            assertFalse(store.isPersistBlocked)
            assertNull(store.lastStorageError.value)

            // 2. 连续两次写入，主文件为 v2，.bak 为上一版合法状态 v1
            assertTrue(store.save(SampleDoc(count = 1, label = "v1")))
            assertTrue(store.save(SampleDoc(count = 2, label = "v2")))
            assertEquals(SampleDoc(count = 2, label = "v2"), store.load())
            assertFalse(store.isPersistBlocked)
            assertNull(store.lastStorageError.value)

            // 3. 单主文件损坏 -> 从 .bak 自动恢复 v1 并修复主文件，不阻断后续写盘
            file.writeText("{truncated-json", Charsets.UTF_8)
            nowMs += 1_000L
            val recovered = store.load()
            assertEquals(SampleDoc(count = 1, label = "v1"), recovered)
            assertFalse(store.isPersistBlocked)
            assertEquals(StorageErrorCode.PRIMARY_CORRUPT_RECOVERED, store.lastStorageError.value?.errorCode)
            assertTrue(store.save(SampleDoc(count = 3, label = "v3")))

            // 4. 主备双损坏 -> 隔离留证、置位 isPersistBlocked、拦截后续自动写盘
            file.writeText("{bad-primary", Charsets.UTF_8)
            bakFile.writeText("{bad-bak", Charsets.UTF_8)
            nowMs += 2_000L
            assertNull(store.load())
            assertTrue(store.isPersistBlocked)
            val err = store.lastStorageError.value
            assertNotNull(err)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, err!!.errorCode)
            assertNotNull(err.quarantinePath)
            assertNotNull(err.backupQuarantinePath)
            assertFalse(file.exists())

            val blockedSave = store.saveResult(SampleDoc(count = 99, label = "blocked"))
            assertTrue(blockedSave.isFailure)
            assertFalse(file.exists())

            // 5. 显式 clearAndUnblock 解除阻塞并清零错误
            nowMs += 3_000L
            assertTrue(store.clearAndUnblock(SampleDoc(count = 0, label = "reset")))
            assertFalse(store.isPersistBlocked)
            assertNull(store.lastStorageError.value)
            assertEquals(SampleDoc(count = 0, label = "reset"), store.load())
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun guardedJsonStore_singleFileCorruptionWithoutBackup_doesNotPermanentlyBlockWrites() {
        val dir = Files.createTempDirectory("guarded-single-corrupt-").toFile()
        try {
            val file = File(dir, "legacy.json")
            file.writeText("{broken-only-primary", Charsets.UTF_8)
            val store = newStore(file)

            assertNull(store.load())
            assertFalse("Single-file corruption without .bak must not deadlock writes", store.isPersistBlocked)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, store.lastStorageError.value?.errorCode)
            assertTrue(store.save(SampleDoc(count = 5, label = "recovered")))
            assertEquals(SampleDoc(count = 5, label = "recovered"), store.load())
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun guardedJsonStore_clearAndUnblockRollsBackBlockStateWhenWriteFails() {
        val dir = Files.createTempDirectory("guarded-unblock-fail-").toFile()
        try {
            val file = File(dir, "blocked.json")
            val bakFile = AtomicFileStore.backupFileFor(file)
            file.writeText("{bad-1", Charsets.UTF_8)
            bakFile.writeText("{bad-2", Charsets.UTF_8)
            val store = newStore(file)

            assertNull(store.load())
            assertTrue(store.isPersistBlocked)

            // 将目标路径替换为同名目录制造原子写盘失败，校验阻塞态回滚
            assertTrue(file.mkdirs())
            val res = store.clearAndUnblockResult(SampleDoc(count = 0, label = "empty"))
            assertTrue(res.isFailure)
            assertTrue("Persist block must be restored after failed clearAndUnblock", store.isPersistBlocked)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun sha256Hex_matchesRfcVectorsAcrossBytesStringFileStreamAndShortLengths() {
        val emptyExpected = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        val abcExpected = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"

        assertEquals(emptyExpected, sha256Hex(ByteArray(0)))
        assertEquals(emptyExpected, sha256Hex(""))
        assertEquals(abcExpected, sha256Hex("abc"))
        assertEquals(abcExpected, sha256Hex("abc".toByteArray(Charsets.UTF_8)))
        assertEquals(abcExpected.take(16), sha256ShortHex("abc", 16))
        assertEquals(abcExpected.take(12), sha256ShortHex("abc", 12))
        assertEquals(abcExpected.take(15), sha256ShortHex("abc", 15))
        assertEquals("0f1a", byteArrayOf(0x0F, 0x1A).toLowerHex())
        assertEquals("0f1", byteArrayOf(0x0F, 0x1A).toLowerHex(3))

        val (size, streamHex) = sha256WithSize(ByteArrayInputStream("abc".toByteArray(Charsets.UTF_8)))
        assertEquals(3L, size)
        assertEquals(abcExpected, streamHex)

        val tmpFile = Files.createTempFile("sha256-file-", ".bin").toFile()
        try {
            tmpFile.writeBytes("abc".toByteArray(Charsets.UTF_8))
            assertEquals(abcExpected, sha256Hex(tmpFile))
        } finally {
            tmpFile.delete()
        }

        val badLen = runCatching { sha256ShortHex("abc", 0) }
        assertTrue(badLen.isFailure)
        val tooLong = runCatching { sha256ShortHex("abc", 65) }
        assertTrue(tooLong.isFailure)

        assertEquals(abcExpected, normalizeSha256Hex("  SHA256:${abcExpected.uppercase()}  "))
        assertEquals(abcExpected, normalizeSha256Hex(abcExpected))
        assertNull(normalizeSha256Hex(null))
        assertNull(normalizeSha256Hex("   "))
        assertNull(normalizeSha256Hex("sha256:short"))
        assertNull(normalizeSha256Hex("g".repeat(64)))
    }
}
