package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.config.backup.FullDataBackupHelper
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationException
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/**
 * 包 3（P1-11 / P1-14 / P1-15）数据完整性与存储 Fail-Closed 回归测试：
 * - P1-11 (V26): AccountScopedStats 统一导出 pickup/daily_todo/neighbors 默认目录与备份白名单 100% 对齐 + 历史分裂目录一次性无损合并；
 * - P1-14 (V27e): LegacyStatsRescueMigrator 遇损坏立即中止绝不覆写 + 已迁移 legacy 源写完成标记防止清空后重复复活；
 * - P1-15 (V27f): loadOrCreateSaltLocked 写盐失败返回 null；removeAccount 先持久化索引成功再删目录，落盘失败回滚内存。
 */
class StorageFailClosedAuditRegressionTest {

    private val shanghai = ZoneId.of("Asia/Shanghai")

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    // ── P1-11 (V26): 默认账号目录对齐全量备份白名单 + 历史分裂目录一次性无损启动合并 ──

    @Test
    fun p1_11_defaultAccountScopedDirsAlignWithFullDataBackupWhitelist() {
        val root = tempDir("p11-align-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val dispatched = mutableListOf<AccountScopedDirs>()
            val mgr = AccountScopedStats(
                statsRootDir = layout.accountStatsDir,
                legacyFishingDir = layout.legacyFishingStatsDir,
                legacyHarvestDir = layout.legacyHarvestStatsDir,
                onSwitchAccountScopedDirs = { dirs -> dispatched += dirs },
            )

            val defaultDirs = mgr.dirsFor(AccountScopedStats.DEFAULT_ACCOUNT_KEY)
            assertEquals(File(layout.accountStatsDir, "pickup_default").canonicalPath, defaultDirs.pickupDir.canonicalPath)
            assertEquals(File(layout.accountStatsDir, "daily_todo_default").canonicalPath, defaultDirs.dailyTodoDir.canonicalPath)
            assertEquals(File(layout.accountStatsDir, "neighbors_default").canonicalPath, defaultDirs.neighborsDir.canonicalPath)
            assertEquals(File(layout.accountStatsDir, "album_default").canonicalPath, defaultDirs.albumDir.canonicalPath)

            // 初始化分发也必须使用 *_default，绝不退回 pickup/daily_todo/neighbors 分裂路径
            assertTrue(dispatched.isNotEmpty())
            assertEquals(defaultDirs.pickupDir.canonicalPath, dispatched.last().pickupDir.canonicalPath)
            assertEquals(defaultDirs.dailyTodoDir.canonicalPath, dispatched.last().dailyTodoDir.canonicalPath)
            assertEquals(defaultDirs.neighborsDir.canonicalPath, dispatched.last().neighborsDir.canonicalPath)

            // 写入默认账号分账数据后，全量备份 FullDataBackupHelper 必须 100% 采集到全部 3 个账本
            val pickupStore = PickupStatsStore(defaultDirs.pickupDir, clock = { 1_765_900_000_000L }, zoneId = shanghai)
            pickupStore.recordPickup("橡木", source = PickupSource.PICKUP, explicitQuantity = 3)
            val todoStore = DailyTodoStore(defaultDirs.dailyTodoDir, clock = { 1_765_900_000_000L }, zoneId = shanghai)
            assertNotNull(todoStore.addCustomItem("每日摸鱼", TodoCadence.DAILY))
            val neighborStore = SettledNeighborsStore(defaultDirs.neighborsDir, clock = { 1_765_900_000_000L })
            assertTrue(neighborStore.setSettled("glenn", true))

            val bundle = FullDataBackupHelper.collect(layout)
            assertTrue(bundle.statsFiles.containsKey("account_stats/pickup_default/pickup_ledger.json"))
            assertTrue(bundle.statsFiles.containsKey("account_stats/daily_todo_default/daily_todo.json"))
            assertTrue(bundle.statsFiles.containsKey("account_stats/neighbors_default/settled_neighbors.json"))
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun p1_11_mergeSplitDefaultStatsDirs_mergesLosslesslyAndIdempotentlyAndFailsClosedOnCorruption() {
        val root = tempDir("p11-split-merge-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val nowMs = 1_765_950_000_000L

            // 在历史误写的分裂目录 pickup/、daily_todo/、neighbors/ 写入默认账号数据
            val splitPickupFile = File(File(layout.accountStatsDir, "pickup"), PickupStatsStore.LEDGER_FILE_NAME)
            val defaultPickupFile = File(File(layout.accountStatsDir, "pickup_default"), PickupStatsStore.LEDGER_FILE_NAME)
            AtomicFileStore.writeTextAtomic(
                splitPickupFile,
                PickupStatsJson.encodeToString(
                    PickupLedgerFile.serializer(),
                    PickupLedgerFile(
                        schemaVersion = 1,
                        updatedAtMs = nowMs,
                        dailyByDay = mapOf(
                            "2026-12-20" to listOf(
                                PickupItemRecord("橡木", "pickup", count = 5, lastSeenAtMs = nowMs),
                                PickupItemRecord("海星", "shore", count = 2, lastSeenAtMs = nowMs),
                            ),
                        ),
                        allTime = listOf(
                            PickupItemRecord("橡木", "pickup", count = 5, lastSeenAtMs = nowMs),
                            PickupItemRecord("海星", "shore", count = 2, lastSeenAtMs = nowMs),
                        ),
                    ),
                ),
            )
            // 同时在 pickup_default 写入旧备份已有数据，验证双向无损累加合并
            AtomicFileStore.writeTextAtomic(
                defaultPickupFile,
                PickupStatsJson.encodeToString(
                    PickupLedgerFile.serializer(),
                    PickupLedgerFile(
                        schemaVersion = 1,
                        updatedAtMs = nowMs - 10_000L,
                        dailyByDay = mapOf(
                            "2026-12-20" to listOf(PickupItemRecord("橡木", "pickup", count = 3, lastSeenAtMs = nowMs - 10_000L)),
                        ),
                        allTime = listOf(PickupItemRecord("橡木", "pickup", count = 3, lastSeenAtMs = nowMs - 10_000L)),
                    ),
                ),
            )

            val splitTodoFile = File(File(layout.accountStatsDir, "daily_todo"), DailyTodoStore.FILE_NAME)
            val defaultTodoFile = File(File(layout.accountStatsDir, "daily_todo_default"), DailyTodoStore.FILE_NAME)
            AtomicFileStore.writeTextAtomic(
                splitTodoFile,
                DailyTodoJson.encodeToString(
                    DailyTodoFile.serializer(),
                    DailyTodoFile(
                        schemaVersion = 1,
                        updatedAtMs = nowMs,
                        dayKey = "2026-12-20",
                        weekKey = "2026-12-14",
                        neighborProgress = listOf(NeighborDailyProgress("glenn", talked = true, gifted = false)),
                        items = listOf(CustomTodoItem("custom_split", "分裂目录待办", "daily", completed = true)),
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                defaultTodoFile,
                DailyTodoJson.encodeToString(
                    DailyTodoFile.serializer(),
                    DailyTodoFile(
                        schemaVersion = 1,
                        updatedAtMs = nowMs - 5_000L,
                        dayKey = "2026-12-20",
                        weekKey = "2026-12-14",
                        neighborProgress = listOf(NeighborDailyProgress("glenn", talked = false, gifted = true)),
                        items = listOf(CustomTodoItem("custom_default", "默认目录待办", "daily", completed = false)),
                    ),
                ),
            )

            val splitNeighborsFile = File(File(layout.accountStatsDir, "neighbors"), SettledNeighborsStore.FILE_NAME)
            val defaultNeighborsFile = File(File(layout.accountStatsDir, "neighbors_default"), SettledNeighborsStore.FILE_NAME)
            AtomicFileStore.writeTextAtomic(
                splitNeighborsFile,
                NeighborStoreJson.encodeToString(
                    SettledNeighborsFile.serializer(),
                    SettledNeighborsFile(schemaVersion = 1, updatedAtMs = nowMs, metIds = listOf("glenn", "morse"), settledIds = listOf("morse")),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                defaultNeighborsFile,
                NeighborStoreJson.encodeToString(
                    SettledNeighborsFile.serializer(),
                    SettledNeighborsFile(schemaVersion = 1, updatedAtMs = nowMs - 1_000L, metIds = listOf("glenn"), settledIds = listOf("glenn")),
                ),
            )

            val report1 = LegacyStatsRescueMigrator.mergeSplitDefaultStatsDirsIfNeeded(layout, clock = { nowMs })
            assertTrue(report1.mergedPickup)
            assertTrue(report1.mergedDailyTodo)
            assertTrue(report1.mergedNeighbors)
            assertFalse(splitPickupFile.exists())
            assertFalse(splitTodoFile.exists())
            assertFalse(splitNeighborsFile.exists())

            val mergedPickup = PickupStatsJson.decodeFromString(PickupLedgerFile.serializer(), defaultPickupFile.readText(Charsets.UTF_8))
            val oakAll = mergedPickup.allTime.first { it.itemName == "橡木" }
            val starAll = mergedPickup.allTime.first { it.itemName == "海星" }
            assertEquals(8, oakAll.count)
            assertEquals(2, starAll.count)

            val mergedTodo = DailyTodoJson.decodeFromString(DailyTodoFile.serializer(), defaultTodoFile.readText(Charsets.UTF_8))
            val glennProg = mergedTodo.neighborProgress.first { it.neighborId == "glenn" }
            assertTrue(glennProg.talked && glennProg.gifted)
            assertEquals(setOf("custom_split", "custom_default"), mergedTodo.items.map { it.id }.toSet())

            val mergedNeighbors = NeighborStoreJson.decodeFromString(SettledNeighborsFile.serializer(), defaultNeighborsFile.readText(Charsets.UTF_8))
            assertEquals(setOf("glenn", "morse"), mergedNeighbors.settledIds.toSet())
            assertEquals(setOf("glenn", "morse"), mergedNeighbors.metIds.toSet())

            // 第二次运行严格幂等，不重复累加
            val report2 = LegacyStatsRescueMigrator.mergeSplitDefaultStatsDirsIfNeeded(layout, clock = { nowMs + 1_000L })
            assertFalse(report2.didMergeAny)
            val pickupAfterSecond = PickupStatsJson.decodeFromString(PickupLedgerFile.serializer(), defaultPickupFile.readText(Charsets.UTF_8))
            assertEquals(8, pickupAfterSecond.allTime.first { it.itemName == "橡木" }.count)

            // 故障注入：若目标 pickup_default 双损，必须 Fail-Closed 抛异常拒绝覆写且保留旧分裂源文件
            defaultPickupFile.writeText("{corrupt-default", Charsets.UTF_8)
            AtomicFileStore.backupFileFor(defaultPickupFile).writeText("{corrupt-default-bak", Charsets.UTF_8)
            AtomicFileStore.writeTextAtomic(
                splitPickupFile,
                PickupStatsJson.encodeToString(
                    PickupLedgerFile.serializer(),
                    PickupLedgerFile(schemaVersion = 1, updatedAtMs = nowMs + 2_000L, allTime = listOf(PickupItemRecord("松果", "pickup", 1, nowMs))),
                ),
            )
            try {
                LegacyStatsRescueMigrator.mergeSplitDefaultStatsDirsIfNeeded(layout, clock = { nowMs + 3_000L })
                fail("Expected StorageMigrationException when default target is corrupted")
            } catch (e: StorageMigrationException) {
                assertEquals(StorageErrorCode.LEGACY_RESCUE_FAILED, e.errorCode)
            }
            assertTrue("Split source must remain untouched on target corruption", splitPickupFile.isFile)
            assertFalse("Corrupted target must not be silently overwritten", defaultPickupFile.exists())
        } finally {
            root.deleteRecursively()
        }
    }

    // ── P1-14 (V27e): 遇损坏立即失败中止迁移 + legacy 源完成标记防止重复复活 ──

    @Test
    fun p1_14_legacyRescueAbortsOnCorruptedTargetOrMetadataAndPreventsResurrectionAfterClear() {
        val root = tempDir("p14-rescue-failclosed-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val nowMs = 1_765_960_000_000L
            val acctKey = "acct_aaaa1111bbbb2222"

            // 准备合法 legacy 钓鱼账本与有效账号索引
            val legacyFishFile = File(layout.legacyFishingStatsDir, FishingStatsStore.LEDGER_FILE_NAME)
            AtomicFileStore.writeTextAtomic(
                legacyFishFile,
                FishingStatsJson.encodeToString(
                    FishingLedgerFile.serializer(),
                    FishingLedgerFile(
                        schemaVersion = FISHING_STATS_SCHEMA_VERSION,
                        updatedAtMs = nowMs,
                        sessions = listOf(
                            FishingSessionRecord(
                                sessionId = "s_legacy_only",
                                dayKey = "2026-12-19",
                                mode = "coastal",
                                startedAtMs = nowMs - 10_000L,
                                updatedAtMs = nowMs,
                                catches = 7,
                                fishCounts = mapOf("锦鲤" to 7),
                            ),
                        ),
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                layout.accountIndexFile,
                AccountStatsJson.encodeToString(
                    AccountIndexFile.serializer(),
                    AccountIndexFile(
                        schemaVersion = ACCOUNT_INDEX_SCHEMA_VERSION,
                        multiAccountEnabled = true,
                        activeAccountKey = acctKey,
                        nextSlotNumber = 2,
                        accounts = listOf(AccountProfileEntry(acctKey, 1, createdAtMs = nowMs, lastSeenAtMs = nowMs)),
                    ),
                ),
            )

            // 1. 目标钓鱼账本双损坏 -> 必须抛 StorageMigrationException 中止，绝不当作空文件覆盖，且不写 .migrated 标记
            val targetFishFile = File(File(File(layout.accountsDir, acctKey), "fishing"), FishingStatsStore.LEDGER_FILE_NAME)
            targetFishFile.parentFile!!.mkdirs()
            targetFishFile.writeText("{corrupt-target", Charsets.UTF_8)
            AtomicFileStore.backupFileFor(targetFishFile).writeText("{corrupt-target-bak", Charsets.UTF_8)

            try {
                LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs })
                fail("Expected rescueIfNeeded to abort on corrupted target fishing ledger")
            } catch (e: StorageMigrationException) {
                assertEquals(StorageErrorCode.LEGACY_RESCUE_FAILED, e.errorCode)
            }
            assertFalse("Corrupted target must not be overwritten with empty+legacy", targetFishFile.exists())
            assertFalse("Marker must not be written when rescue fails", LegacyStatsRescueMigrator.legacyMigratedMarkerFileFor(legacyFishFile).exists())

            // 2. 即使目标主备已被隔离移走，只要目录内残留 .corrupt.* 证物，再次运行依然必须中止拒绝覆写
            try {
                LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs + 1_000L })
                fail("Expected rescueIfNeeded to abort while quarantined .corrupt.* artifacts exist")
            } catch (e: StorageMigrationException) {
                assertEquals(StorageErrorCode.LEGACY_RESCUE_FAILED, e.errorCode)
            }
            assertFalse(targetFishFile.exists())

            // 3. 人工清理损坏证物后恢复正常迁移 -> 成功合并并为 legacy 源写入完成标记
            targetFishFile.parentFile!!.listFiles().orEmpty().forEach { it.delete() }
            val report = LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs + 2_000L })
            assertEquals(1, report.rescuedFishingSessions)
            assertTrue(LegacyStatsRescueMigrator.legacyMigratedMarkerFileFor(legacyFishFile).isFile)

            // 4. 模拟用户清空目标账号钓鱼账本，甚至删掉 rescue_history.json 后重启再次执行 rescueIfNeeded：
            // 因为 legacy 源已打完成标记，历史 legacy 数据绝不可重复复活！
            val fishStore = FishingStatsStore(targetFishFile.parentFile!!, clock = { nowMs + 3_000L }, zoneId = shanghai)
            assertEquals(7, fishStore.snapshot().totalCatches)
            assertTrue(fishStore.clearAll())
            assertEquals(0, fishStore.snapshot().totalCatches)
            AtomicFileStore.deleteWithBackup(layout.rescueHistoryFile)

            val afterClearReport = LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs + 4_000L })
            assertEquals(0, afterClearReport.rescuedFishingSessions)
            val reloadedStore = FishingStatsStore(targetFishFile.parentFile!!, clock = { nowMs + 5_000L }, zoneId = shanghai)
            assertEquals("Migrated legacy source must never resurrect after user clearAll()", 0, reloadedStore.snapshot().totalCatches)

            // 5. rescue_history.json 损坏同样必须 Fail-Closed 中止
            layout.rescueHistoryFile.parentFile!!.mkdirs()
            layout.rescueHistoryFile.writeText("{corrupt-history", Charsets.UTF_8)
            AtomicFileStore.backupFileFor(layout.rescueHistoryFile).writeText("{corrupt-history-bak", Charsets.UTF_8)
            try {
                LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs + 6_000L })
                fail("Expected rescueIfNeeded to abort on corrupted rescue_history.json")
            } catch (e: StorageMigrationException) {
                assertEquals(StorageErrorCode.LEGACY_RESCUE_FAILED, e.errorCode)
            }
        } finally {
            root.deleteRecursively()
        }
    }

    // ── P1-15 (V27f): 写盐失败返回 null；removeAccount 先持久化索引成功再删目录，失败回滚内存 ──

    @Test
    fun p1_15_saltPersistFailureReturnsNull_andRemoveAccountRollsBackMemoryWhenIndexPersistFails() {
        val root = tempDir("p15-salt-remove-")
        try {
            // 1. 故障注入：用目录占住 account_salt.bin 使写盐落盘失败 -> 必须返回 null 且不创建幽灵账号
            val saltFailStatsRoot = File(root, "salt_fail_stats").apply { mkdirs() }
            val blockingSaltDir = File(saltFailStatsRoot, AccountScopedStats.SALT_FILE_NAME).apply { mkdirs() }
            assertTrue(blockingSaltDir.isDirectory)

            val saltFailMgr = AccountScopedStats(
                statsRootDir = saltFailStatsRoot,
                legacyFishingDir = File(root, "sf_fish"),
                legacyHarvestDir = File(root, "sf_harvest"),
            )
            assertNull("Salt write failure must return null instead of unpersisted hex", saltFailMgr.getOrCreateSaltHex())
            assertNull("ensureSaltFile must return null on persist failure", saltFailMgr.ensureSaltFile())
            assertEquals(
                "onRawUidDetected must fall back to default ledger when salt cannot be persisted",
                AccountScopedStats.DEFAULT_ACCOUNT_KEY,
                saltFailMgr.onRawUidDetected("123456789"),
            )
            assertTrue(saltFailMgr.registryState.value.accounts.isEmpty())
            assertNotNull(saltFailMgr.lastStorageError.value)

            // 2. removeAccount 先 persistIndexLocked 成功再删目录；若索引落盘失败，必须回滚内存且保留磁盘目录
            val removeStatsRoot = File(root, "remove_stats")
            val mgr = AccountScopedStats(
                statsRootDir = removeStatsRoot,
                legacyFishingDir = File(root, "rm_fish"),
                legacyHarvestDir = File(root, "rm_harvest"),
            )
            val key1 = mgr.onRawUidDetected("111222333")
            val key2 = mgr.onRawUidDetected("444555666")
            val acct1Data = File(mgr.fishingDirFor(key1), "ledger.json").apply {
                parentFile!!.mkdirs()
                writeText("""{"schemaVersion":1,"sessions":[]}""", Charsets.UTF_8)
            }
            assertTrue(acct1Data.isFile)
            assertEquals(key2, mgr.activeAccountKey())

            // 用目录替换 account_index.json 迫使 persistIndexLocked() 失败
            val indexFile = File(removeStatsRoot, AccountScopedStats.INDEX_FILE_NAME)
            AtomicFileStore.deleteWithBackup(indexFile)
            assertTrue(indexFile.mkdirs())

            assertFalse("removeAccount must return false when index persistence fails", mgr.removeAccount(key1))
            assertTrue("Account directory must NOT be deleted when index persistence fails", acct1Data.isFile)
            assertTrue(
                "In-memory account map must roll back on index persistence failure",
                mgr.registryState.value.accounts.any { it.accountKey == key1 },
            )
            assertEquals(key2, mgr.activeAccountKey())

            // 移除活跃账号 key2 同样在写盘失败时回滚 activeAccountKey 且保留目录
            val acct2Data = File(mgr.fishingDirFor(key2), "ledger.json").apply {
                parentFile!!.mkdirs()
                writeText("""{"schemaVersion":1,"sessions":[]}""", Charsets.UTF_8)
            }
            assertFalse(mgr.removeAccount(key2))
            assertTrue(acct2Data.isFile)
            assertEquals(key2, mgr.activeAccountKey())
            assertTrue(mgr.registryState.value.accounts.any { it.accountKey == key2 })

            // 解除阻塞后正常移除成功，先写索引再删目录
            assertTrue(indexFile.delete())
            assertTrue(mgr.removeAccount(key1))
            assertFalse(acct1Data.exists())
            assertFalse(mgr.registryState.value.accounts.any { it.accountKey == key1 })
        } finally {
            root.deleteRecursively()
        }
    }
}
