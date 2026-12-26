package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.crypto.sha256WithSize
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import java.io.ByteArrayInputStream
import java.io.File
import java.io.IOException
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
            assertTrue(
                "Dual-corruption sentinel must survive failed clearAndUnblock",
                AtomicFileStore.dualCorruptionSentinelFileFor(file).isFile,
            )
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun guardedJsonStore_dualCorruptionPersistsAcrossRestartReloadAndSwitchDir_andClearsOnlyOnUnblockOrValidLoad() {
        val root = Files.createTempDirectory("guarded-dual-persist-").toFile()
        try {
            val dirA = File(root, "accA").apply { mkdirs() }
            val dirB = File(root, "accB").apply { mkdirs() }
            val fileA = File(dirA, "stats.json")
            val bakA = AtomicFileStore.backupFileFor(fileA)
            val fileB = File(dirB, "stats.json")
            val sentinelA = AtomicFileStore.dualCorruptionSentinelFileFor(fileA)

            fileA.writeText("{corrupt-a-primary", Charsets.UTF_8)
            bakA.writeText("{corrupt-a-backup", Charsets.UTF_8)

            var activeFile = fileA
            var nowMs = 500_000L
            fun createStore() = GuardedJsonStore(
                storeName = "AccountStats",
                fileProvider = { activeFile },
                decoder = { raw -> json.decodeFromString<SampleDoc>(raw) },
                encoder = { doc -> json.encodeToString(doc) },
                clock = { nowMs },
            )

            // 1. 首次触发主备双损坏：写入哨兵、阻塞写入并保留隔离证物路径
            val store1 = createStore()
            assertNull(store1.load())
            assertTrue(store1.isPersistBlocked)
            assertTrue("Dual-corruption sentinel must be persisted", sentinelA.isFile)
            val err1 = store1.lastStorageError.value
            assertNotNull(err1)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, err1!!.errorCode)
            assertNotNull(err1.quarantinePath)
            assertNotNull(err1.backupQuarantinePath)

            // 2. 模拟进程重启 / reload()：原文件与 .bak 均已移走，但哨兵仍在 -> 必须保持 persistBlocked=true 与错误告警
            nowMs += 1_000L
            val restartedStore = createStore()
            assertNull(restartedStore.load())
            assertTrue("Restarted store must remain persistBlocked after dual corruption", restartedStore.isPersistBlocked)
            val err2 = restartedStore.lastStorageError.value
            assertNotNull(err2)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, err2!!.errorCode)
            assertEquals(err1.quarantinePath, err2.quarantinePath)
            assertEquals(err1.backupQuarantinePath, err2.backupQuarantinePath)
            assertTrue("Auto-save must remain blocked across restart", restartedStore.saveResult(SampleDoc(count = 1)).isFailure)
            assertFalse(fileA.exists())

            // 3. 模拟 switchDir() 切到健康目录 B（先 load 新目录解除写保护），再切回受损目录 A 必须重新锁定 persistBlocked=true
            activeFile = fileB
            assertNull(restartedStore.load())
            assertFalse(restartedStore.isPersistBlocked)
            assertTrue(restartedStore.save(SampleDoc(count = 7, label = "dirB")))
            assertEquals(SampleDoc(count = 7, label = "dirB"), restartedStore.load())
            assertFalse(restartedStore.isPersistBlocked)

            activeFile = fileA
            assertNull(restartedStore.load())
            assertTrue("Switching back to dual-corrupted dir must restore persistBlocked", restartedStore.isPersistBlocked)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, restartedStore.lastStorageError.value?.errorCode)

            // 4. 外部放回合法主文件后 load() 干净 Loaded -> 自动解除哨兵与写保护
            fileA.writeText(json.encodeToString(SampleDoc(count = 42, label = "restored")), Charsets.UTF_8)
            assertEquals(SampleDoc(count = 42, label = "restored"), restartedStore.load())
            assertFalse(restartedStore.isPersistBlocked)
            assertNull(restartedStore.lastStorageError.value)
            assertFalse("Sentinel must be cleared once valid external file is Loaded", sentinelA.exists())

            // 5. 再次双损坏后通过 clearAndUnblockResult 解除：清哨兵，即使后续删文件也不误报
            fileA.writeText("{corrupt-again-1", Charsets.UTF_8)
            bakA.writeText("{corrupt-again-2", Charsets.UTF_8)
            assertNull(restartedStore.load())
            assertTrue(restartedStore.isPersistBlocked)
            assertTrue(sentinelA.isFile)

            assertTrue(restartedStore.clearAndUnblockResult(SampleDoc(count = 0, label = "fresh")).isSuccess)
            assertFalse(restartedStore.isPersistBlocked)
            assertFalse("Sentinel must be cleared after successful clearAndUnblockResult", sentinelA.exists())
            assertTrue(AtomicFileStore.deleteWithBackup(fileA))
            assertNull(restartedStore.load())
            assertFalse(restartedStore.isPersistBlocked)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun atomicFileStore_recordsPreRenameDualExistenceEvenWhenQuarantineFails() {
        val dir = Files.createTempDirectory("atomic-dual-pre-rename-").toFile()
        try {
            val file = File(dir, "locked.json")
            val bakFile = AtomicFileStore.backupFileFor(file)
            file.writeText("{corrupt-primary", Charsets.UTF_8)
            // 将 .bak 设为目录使 quarantineByRename 跳过/无法归档 .bak，验证仍按改名前双存在判为 isDualCorruption=true
            assertTrue(bakFile.mkdirs())

            val result = AtomicFileStore.readText(file, nowEpochMs = 999L) { raw ->
                json.decodeFromString<SampleDoc>(raw)
            }
            assertTrue("Expected Corrupted, got $result", result is AtomicReadResult.Corrupted)
            val corrupted = result as AtomicReadResult.Corrupted
            assertNull(corrupted.backupQuarantineFile)
            assertTrue("hadBothFilesCorrupted must reflect pre-rename existence", corrupted.hadBothFilesCorrupted)
            assertTrue("isDualCorruption must remain true even if quarantineByRename returned null", corrupted.isDualCorruption)

            val direct = AtomicReadResult.Corrupted(
                primaryFile = file,
                backupFile = bakFile,
                primaryQuarantineFile = null,
                backupQuarantineFile = null,
                primaryError = IOException("p"),
                backupError = IOException("b"),
                message = "both existed before rename failed",
                hadBothFilesCorrupted = true,
            )
            assertTrue(direct.isDualCorruption)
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
