package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationContext
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationEngine
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationException
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationResult
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationStep
import java.io.File
import java.nio.file.Files
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/** 统一存储布局、[AtomicFileStore] 与 [StorageMigrationEngine] 核心与故障注入单测。 */
class StorageCoreTest {

    private fun tempRoot(prefix: String): File =
        Files.createTempDirectory(prefix).toFile()

    private fun decodeVersion(raw: String): Int =
        Json.parseToJsonElement(raw).jsonObject["v"]!!.jsonPrimitive.int

    @Test
    fun `atomic file store writes bak, guards existingValidator, recovers from bak, and quarantines dual corruption`() {
        val dir = tempRoot("atomic-store-")
        try {
            val primary = File(dir, "ledger.json")
            val backup = AtomicFileStore.backupFileFor(primary)
            val validator: (String) -> Boolean = { runCatching { decodeVersion(it) }.isSuccess }

            // 首次写入即同时产出主文件与 .bak 镜像
            val w1 = AtomicFileStore.writeTextAtomic(primary, """{"v":1}""", maintainBackup = true, existingValidator = validator)
            assertTrue(w1.ok)
            assertTrue(primary.isFile)
            assertTrue(backup.isFile)
            assertEquals("""{"v":1}""", primary.readText(Charsets.UTF_8))
            assertEquals("""{"v":1}""", backup.readText(Charsets.UTF_8))

            // 第二次写入（带校验器）后主文件为 v2，.bak 保留上一版 v1
            val w2 = AtomicFileStore.writeTextAtomic(primary, """{"v":2}""", maintainBackup = true, existingValidator = validator)
            assertTrue(w2.ok)
            assertEquals("""{"v":2}""", primary.readText(Charsets.UTF_8))
            assertEquals("""{"v":1}""", backup.readText(Charsets.UTF_8))

            // 现有主文件已被破坏时，再写入新内容绝不用损坏主文件覆盖完好 .bak
            primary.writeText("{corrupted-before-write", Charsets.UTF_8)
            val w3 = AtomicFileStore.writeTextAtomic(primary, """{"v":3}""", maintainBackup = true, existingValidator = validator)
            assertTrue(w3.ok)
            assertEquals("""{"v":3}""", primary.readText(Charsets.UTF_8))
            assertEquals("""{"v":3}""", backup.readText(Charsets.UTF_8))

            // 省略 existingValidator 时同样不信任既有主文件，不会把坏主文件拷入 .bak
            primary.writeText("{unvalidated-corrupt", Charsets.UTF_8)
            val w4 = AtomicFileStore.writeTextAtomic(primary, """{"v":4}""", maintainBackup = true, existingValidator = null)
            assertTrue(w4.ok)
            assertEquals("""{"v":4}""", backup.readText(Charsets.UTF_8))

            // 再写 v5（带校验器）使 .bak = v4，随后截断主文件验证从 .bak 恢复并自动修复主文件
            assertTrue(AtomicFileStore.writeTextAtomic(primary, """{"v":5}""", maintainBackup = true, existingValidator = validator).ok)
            primary.writeText("""{"v":5-trunc""", Charsets.UTF_8)
            val recovered = AtomicFileStore.readText(primary, nowEpochMs = 1000L, decoder = ::decodeVersion)
            assertTrue("Expected RecoveredFromBackup, got $recovered", recovered is AtomicReadResult.RecoveredFromBackup)
            val rec = recovered as AtomicReadResult.RecoveredFromBackup
            assertEquals(4, rec.value)
            assertTrue("Primary should be repaired from backup", rec.primaryRepaired)
            assertEquals(StorageErrorCode.PRIMARY_CORRUPT_RECOVERED, rec.errorCode)
            assertNotNull(rec.primaryQuarantineFile)
            assertTrue(rec.primaryQuarantineFile!!.isFile)
            assertEquals("""{"v":4}""", primary.readText(Charsets.UTF_8))

            // 主备双损坏时，自动改名 .corrupt.<ts> 隔离留证，且严禁在原路径覆写归零
            primary.writeText("{corrupt-primary", Charsets.UTF_8)
            backup.writeText("{corrupt-backup", Charsets.UTF_8)
            val corrupted = AtomicFileStore.readText(primary, nowEpochMs = 2000L, decoder = ::decodeVersion)
            assertTrue("Expected Corrupted, got $corrupted", corrupted is AtomicReadResult.Corrupted)
            val corr = corrupted as AtomicReadResult.Corrupted
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, corr.errorCode)
            assertFalse("Primary must not be silently rewritten to empty file", primary.exists())
            assertFalse("Corrupt backup must be renamed away", backup.exists())
            assertEquals("{corrupt-primary", corr.primaryQuarantineFile!!.readText(Charsets.UTF_8))
            assertEquals("{corrupt-backup", corr.backupQuarantineFile!!.readText(Charsets.UTF_8))
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `atomic file store rethrows CancellationException without quarantining healthy files and supports bytes and deleteWithBackup`() {
        val dir = tempRoot("atomic-cancel-bytes-")
        try {
            val primary = File(dir, "healthy.json")
            assertTrue(AtomicFileStore.writeTextAtomic(primary, """{"v":7}""", maintainBackup = true).ok)

            try {
                AtomicFileStore.readText<Int>(primary, nowEpochMs = 3000L) {
                    throw CancellationException("coroutine cancelled")
                }
                fail("CancellationException must be rethrown")
            } catch (_: CancellationException) {
                // expected
            }
            // 健康主备文件绝不能因协程取消被误隔离
            assertTrue("Healthy primary must remain intact", primary.isFile)
            assertTrue("Healthy backup must remain intact", AtomicFileStore.backupFileFor(primary).isFile)
            assertTrue(dir.listFiles { f -> f.name.contains(".corrupt.") }.orEmpty().isEmpty())

            // writeBytesAtomic + deleteWithBackup + quarantineByRename 冲突不覆盖旧证物
            val binFile = File(dir, "salt.bin")
            val payload1 = byteArrayOf(1, 2, 3, 4)
            val payload2 = byteArrayOf(5, 6, 7, 8)
            assertTrue(AtomicFileStore.writeBytesAtomic(binFile, payload1, maintainBackup = true).ok)
            assertTrue(AtomicFileStore.writeBytesAtomic(binFile, payload2, maintainBackup = true).ok)
            assertArrayEquals(payload2, binFile.readBytes())
            assertArrayEquals(payload1, AtomicFileStore.backupFileFor(binFile).readBytes())
            assertTrue(AtomicFileStore.deleteWithBackup(binFile))
            assertFalse(binFile.exists())
            assertFalse(AtomicFileStore.backupFileFor(binFile).exists())

            val q1Src = File(dir, "dup.json").apply { writeText("first-corrupt", Charsets.UTF_8) }
            val q1 = AtomicFileStore.quarantineByRename(q1Src, "dup.json.corrupt.999")
            val q2Src = File(dir, "dup.json").apply { writeText("second-corrupt", Charsets.UTF_8) }
            val q2 = AtomicFileStore.quarantineByRename(q2Src, "dup.json.corrupt.999")
            assertNotNull(q1)
            assertNotNull(q2)
            assertEquals("first-corrupt", q1!!.readText(Charsets.UTF_8))
            assertEquals("second-corrupt", q2!!.readText(Charsets.UTF_8))
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `migration engine upgrades chained v0 to v2 idempotently with pre-migration snapshot`() {
        val root = tempRoot("mig-chain-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val dataFile = File(layout.legacyFishingStatsDir, "ledger.json").apply {
                parentFile!!.mkdirs()
                writeText("v0-data", Charsets.UTF_8)
            }
            val untouchedLog = File(layout.logDir, "huge.log").apply {
                parentFile!!.mkdirs()
                writeText("log-content", Charsets.UTF_8)
            }

            var step1Runs = 0
            var step2Runs = 0
            val steps = listOf(
                object : StorageMigrationStep {
                    override val fromVersion = 0
                    override val toVersion = 1
                    override val name = "step_v0_to_v1"
                    override val affectedPaths = listOf(AppStorageRegistry.DIR_FISHING_STATS)
                    override fun migrate(context: StorageMigrationContext): String {
                        step1Runs++
                        File(context.layout.legacyFishingStatsDir, "ledger.json").writeText("v1-data", Charsets.UTF_8)
                        return "upgraded to v1"
                    }
                },
                object : StorageMigrationStep {
                    override val fromVersion = 1
                    override val toVersion = 2
                    override val name = "step_v1_to_v2"
                    override val affectedPaths = listOf(AppStorageRegistry.DIR_FISHING_STATS, AppStorageRegistry.DIR_ACCOUNT_STATS)
                    override fun migrate(context: StorageMigrationContext): String {
                        step2Runs++
                        File(context.layout.legacyFishingStatsDir, "ledger.json").writeText("v2-data", Charsets.UTF_8)
                        File(context.layout.accountStatsDir, "migrated.flag").apply {
                            parentFile!!.mkdirs()
                            writeText("ok", Charsets.UTF_8)
                        }
                        return "upgraded to v2"
                    }
                },
            )

            val engine = StorageMigrationEngine(layout = layout, steps = steps, clock = { 50_000L })
            val first = engine.migrateToLatest()
            assertTrue("Expected Migrated, got $first", first is StorageMigrationResult.Migrated)
            val migrated = first as StorageMigrationResult.Migrated
            assertEquals(0, migrated.fromVersion)
            assertEquals(2, migrated.toVersion)
            assertEquals(listOf("step_v0_to_v1", "step_v1_to_v2"), migrated.appliedSteps)
            assertEquals("v2-data", dataFile.readText(Charsets.UTF_8))
            assertTrue(File(layout.accountStatsDir, "migrated.flag").isFile)
            assertEquals(2, engine.currentState().version)
            val snapDir = migrated.snapshotDir!!
            assertEquals("v0-data", File(snapDir, "fishing_stats/ledger.json").readText(Charsets.UTF_8))
            assertFalse(File(snapDir, "log/huge.log").exists())
            assertEquals("log-content", untouchedLog.readText(Charsets.UTF_8))

            // 再次运行严格幂等
            assertEquals(StorageMigrationResult.UpToDate(2), engine.migrateToLatest())
            assertEquals(1, step1Runs)
            assertEquals(1, step2Runs)

            // 降级拒绝（targetVersion = 1 < currentVersion = 2）
            val downgradeEngine = StorageMigrationEngine(layout = layout, steps = listOf(steps.first()), clock = { 60_000L })
            val downgradeRes = downgradeEngine.migrateToLatest()
            assertTrue(downgradeRes is StorageMigrationResult.Failed)
            assertEquals(
                StorageErrorCode.MIGRATION_DOWNGRADE_UNSUPPORTED,
                (downgradeRes as StorageMigrationResult.Failed).errorCode,
            )
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun `migration engine rolls back safely on step failure and rejects storage_meta self-inclusion and corrupt schema_version`() {
        val root = tempRoot("mig-rollback-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val fishFile = File(layout.legacyFishingStatsDir, "ledger.json").apply {
                parentFile!!.mkdirs()
                writeText("original-v0-ledger", Charsets.UTF_8)
            }
            val newDirMarker = File(layout.accountStatsDir, "created_in_step1.json")

            val steps = listOf(
                object : StorageMigrationStep {
                    override val fromVersion = 0
                    override val toVersion = 1
                    override val name = "step_v0_to_v1"
                    override val affectedPaths = listOf(AppStorageRegistry.DIR_FISHING_STATS, AppStorageRegistry.DIR_ACCOUNT_STATS)
                    override fun migrate(context: StorageMigrationContext): String {
                        fishFile.writeText("mutated-by-step1", Charsets.UTF_8)
                        newDirMarker.parentFile!!.mkdirs()
                        newDirMarker.writeText("""{"partial":true}""", Charsets.UTF_8)
                        return "step1 mutated"
                    }
                },
                object : StorageMigrationStep {
                    override val fromVersion = 1
                    override val toVersion = 2
                    override val name = "step_v1_to_v2_boom"
                    override val affectedPaths = listOf(AppStorageRegistry.DIR_FISHING_STATS)
                    override fun migrate(context: StorageMigrationContext): String {
                        throw StorageMigrationException(
                            errorCode = StorageErrorCode.MIGRATION_STEP_FAILED,
                            message = "simulated step 2 failure",
                        )
                    }
                },
            )

            val engine = StorageMigrationEngine(layout = layout, steps = steps, clock = { 80_000L })
            val result = engine.migrateToLatest()
            assertTrue("Expected Failed, got $result", result is StorageMigrationResult.Failed)
            val failed = result as StorageMigrationResult.Failed
            assertEquals(StorageErrorCode.MIGRATION_STEP_FAILED, failed.errorCode)
            assertEquals("step_v1_to_v2_boom", failed.failedStep)
            assertTrue("Snapshot rollback must succeed", failed.rolledBack)
            assertEquals(0, engine.currentState().version)
            assertEquals("original-v0-ledger", fishFile.readText(Charsets.UTF_8))
            assertFalse("Newly created dir in failed migration must be rolled back", layout.accountStatsDir.exists())

            // 拒绝 storage_meta 自包含与路径穿越
            val unsafeStep = object : StorageMigrationStep {
                override val fromVersion = 0
                override val toVersion = 1
                override val name = "unsafe_self_meta"
                override val affectedPaths = listOf(AppStorageRegistry.DIR_STORAGE_META)
                override fun migrate(context: StorageMigrationContext) = "never"
            }
            val unsafeRes = StorageMigrationEngine(layout = layout, steps = listOf(unsafeStep)).migrateToLatest()
            assertTrue(unsafeRes is StorageMigrationResult.Failed)
            assertEquals(StorageErrorCode.PATH_UNSAFE, (unsafeRes as StorageMigrationResult.Failed).errorCode)

            // schema_version.json 双损坏时返回 DUAL_CORRUPTION，严禁静默当 v0 重跑迁移
            layout.storageMetaDir.mkdirs()
            layout.storageVersionFile.writeText("{broken-ver", Charsets.UTF_8)
            AtomicFileStore.backupFileFor(layout.storageVersionFile).writeText("{broken-ver-bak", Charsets.UTF_8)
            var stepRan = false
            val guardedStep = object : StorageMigrationStep {
                override val fromVersion = 0
                override val toVersion = 1
                override val name = "should_not_run_on_corrupt_version"
                override val affectedPaths = listOf(AppStorageRegistry.DIR_FISHING_STATS)
                override fun migrate(context: StorageMigrationContext): String {
                    stepRan = true
                    return "bad"
                }
            }
            val corruptVerRes = StorageMigrationEngine(layout = layout, steps = listOf(guardedStep)).migrateToLatest()
            assertTrue(corruptVerRes is StorageMigrationResult.Failed)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, (corruptVerRes as StorageMigrationResult.Failed).errorCode)
            assertFalse("Migration must NOT rerun from v0 when schema_version.json is dual-corrupted", stepRan)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun `storage registry protects overrides and account_salt and registers STORAGE error codes in observability catalog`() {
        assertTrue("overrides" in AppStorageRegistry.PROTECTED_PI_ROOT_ENTRIES)
        assertTrue(AppStorageRegistry.DIR_PI_HOTFIX in AppStorageRegistry.PROTECTED_PI_ROOT_ENTRIES)
        assertTrue(AppStorageRegistry.DIR_PI_MODEL_HOTFIX in AppStorageRegistry.PROTECTED_PI_ROOT_ENTRIES)
        assertTrue("account_salt.bin" in AppStorageRegistry.PROTECTED_PI_ROOT_ENTRIES)

        val storageCodes = listOf(
            ObservabilityErrorCode.STORAGE_IO_WRITE_FAILED,
            ObservabilityErrorCode.STORAGE_BACKUP_MIRROR_FAILED,
            ObservabilityErrorCode.STORAGE_PRIMARY_CORRUPT_RECOVERED,
            ObservabilityErrorCode.STORAGE_DUAL_CORRUPTION,
            ObservabilityErrorCode.STORAGE_MIGRATION_SNAPSHOT_FAILED,
            ObservabilityErrorCode.STORAGE_MIGRATION_STEP_FAILED,
            ObservabilityErrorCode.STORAGE_MIGRATION_ROLLBACK_FAILED,
            ObservabilityErrorCode.STORAGE_MIGRATION_DOWNGRADE_UNSUPPORTED,
            ObservabilityErrorCode.STORAGE_LEGACY_RESCUE_FAILED,
            ObservabilityErrorCode.STORAGE_PATH_UNSAFE,
        )
        storageCodes.forEach { code ->
            assertNotNull("Missing STORAGE_* error code in catalog: $code", ObservabilityErrorCode.lookup(code))
        }
    }

    @Test
    fun `atomic file store OrThrow, writeStreamAtomic, and moveEntryReplacing preserve atomicity and reject failed streams`() {
        val dir = tempRoot("atomic-stream-move-")
        try {
            val txtFile = File(dir, "meta.txt")
            AtomicFileStore.writeTextAtomicOrThrow(txtFile, "hello", maintainBackup = false)
            assertEquals("hello", txtFile.readText(Charsets.UTF_8))

            val binFile = File(dir, "blob.bin")
            AtomicFileStore.writeBytesAtomicOrThrow(binFile, byteArrayOf(9, 8, 7), maintainBackup = false)
            assertArrayEquals(byteArrayOf(9, 8, 7), binFile.readBytes())

            // writeStreamAtomic: success with backup, then aborted writer keeps previous intact
            val imgFile = File(dir, "frame.bin")
            val r1 = AtomicFileStore.writeStreamAtomic(imgFile, maintainBackup = true) { out ->
                out.write(byteArrayOf(1, 2, 3))
                true
            }
            assertTrue(r1.ok)
            assertArrayEquals(byteArrayOf(1, 2, 3), imgFile.readBytes())
            assertArrayEquals(byteArrayOf(1, 2, 3), AtomicFileStore.backupFileFor(imgFile).readBytes())

            val rAbort = AtomicFileStore.writeStreamAtomic(imgFile, maintainBackup = true) { out ->
                out.write(byteArrayOf(9, 9))
                false
            }
            assertFalse(rAbort.ok)
            assertArrayEquals(byteArrayOf(1, 2, 3), imgFile.readBytes())

            val rEmpty = AtomicFileStore.writeStreamAtomic(imgFile, maintainBackup = false) { true }
            assertFalse(rEmpty.ok)
            assertArrayEquals(byteArrayOf(1, 2, 3), imgFile.readBytes())

            // moveEntryReplacing replaces destination directory cleanly
            val srcDir = File(dir, "src_dir").apply {
                mkdirs()
                File(this, "a.txt").writeText("new-a", Charsets.UTF_8)
            }
            val dstDir = File(dir, "dst_dir").apply {
                mkdirs()
                File(this, "old.txt").writeText("old", Charsets.UTF_8)
            }
            AtomicFileStore.moveEntryReplacing(srcDir, dstDir)
            assertFalse(srcDir.exists())
            assertTrue(File(dstDir, "a.txt").isFile)
            assertFalse(File(dstDir, "old.txt").exists())
            assertTrue(dir.listFiles { f -> f.name.contains(".replace_bak") }.orEmpty().isEmpty())

            // moveEntryReplacing: 源不存在时必须抛 IOException 且不破坏既有目标内容
            val missingSrc = File(dir, "missing_src_dir")
            try {
                AtomicFileStore.moveEntryReplacing(missingSrc, dstDir)
                fail("Expected IOException when moving non-existent source")
            } catch (_: java.io.IOException) {
                // expected
            }
            assertTrue("Existing destination must stay intact when source is missing", File(dstDir, "a.txt").isFile)
            assertEquals("new-a", File(dstDir, "a.txt").readText(Charsets.UTF_8))

            // writeStreamAtomic: 协程取消时必须清理已创建的 .tmp 临时文件后再透传 CancellationException
            val cancelFile = File(dir, "cancel.bin")
            try {
                AtomicFileStore.writeStreamAtomic(cancelFile, maintainBackup = false) { out ->
                    out.write(byteArrayOf(42))
                    throw CancellationException("stream cancelled")
                }
                fail("CancellationException must be rethrown")
            } catch (_: CancellationException) {
                // expected
            }
            assertFalse(cancelFile.exists())
            assertTrue(dir.listFiles { f -> f.name.endsWith(".tmp") }.orEmpty().isEmpty())
        } finally {
            dir.deleteRecursively()
        }
    }
}
