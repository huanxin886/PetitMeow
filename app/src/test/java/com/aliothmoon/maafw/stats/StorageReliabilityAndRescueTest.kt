package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationEngine
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationException
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationResult
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/**
 * M0 统计存储可靠性、双损坏写保护、旧账本无感救回故障注入与 `AccountScopedStats` 边界单测。
 */
class StorageReliabilityAndRescueTest {

    private val shanghai: ZoneId = ZoneId.of("Asia/Shanghai")

    @After
    fun tearDown() {
        FishingStatsBus.resetForTest()
        HarvestStatsBus.resetForTest()
        AccountScopedStatsBus.resetForTest()
    }

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    // ---- a) FishingStatsStore 写 .bak、主坏精准从 .bak 恢复、双损坏留证并阻断后续自动写盘 ----

    @Test
    fun fishingStatsStore_writesBak_recoversExactState_andBlocksWritesAfterDualCorruption() {
        val dir = tempDir("fish-reliability-")
        try {
            var nowMs = 1_765_872_000_000L
            val store = FishingStatsStore(storageDir = dir, clock = { nowMs }, zoneId = shanghai)

            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s1", "mode" to "coastal"),
                ),
            )
            nowMs += 5_000L
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    extras = mapOf("session_id" to "s1", "mode" to "coastal", "fish_name" to "锦鲤"),
                    counters = mapOf("catches" to 1.0, "casts" to 2.0, "duration_s" to 30.0),
                ),
            )
            nowMs += 5_000L
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    extras = mapOf("session_id" to "s1", "mode" to "coastal", "fish_name" to "草鱼"),
                    counters = mapOf("catches" to 2.0, "casts" to 4.0, "duration_s" to 60.0),
                ),
            )

            val ledgerFile = File(dir, FishingStatsStore.LEDGER_FILE_NAME)
            val bakFile = AtomicFileStore.backupFileFor(ledgerFile)
            assertTrue("Primary ledger must exist", ledgerFile.isFile)
            assertTrue("Normal write path must maintain .bak", bakFile.isFile)

            // 主文件截断损坏 -> reload 精确从 .bak 恢复上一版（1 条锦鲤）并自动修复主文件
            ledgerFile.writeText("""{"schemaVersion":1,"sessions":[{"sessionId":"s1""", Charsets.UTF_8)
            nowMs += 1_000L
            val recovered = FishingStatsStore(storageDir = dir, clock = { nowMs }, zoneId = shanghai)
            assertEquals(1, recovered.snapshot().totalCatches)
            assertEquals(1, recovered.snapshot().days.values.single().sessions.single().fishCounts["锦鲤"])
            assertEquals(StorageErrorCode.PRIMARY_CORRUPT_RECOVERED, recovered.lastStorageError.value?.errorCode)
            assertFalse(recovered.isPersistBlocked)

            // 主文件与 .bak 双双损坏 -> 改名 .corrupt.* 留证、置 persistBlocked=true，阻止后续自动写盘静默覆写原路径
            val corruptPrimaryRaw = "{broken-primary"
            val corruptBakRaw = "{broken-bak"
            ledgerFile.writeText(corruptPrimaryRaw, Charsets.UTF_8)
            bakFile.writeText(corruptBakRaw, Charsets.UTF_8)
            nowMs += 2_000L
            val afterDual = FishingStatsStore(storageDir = dir, clock = { nowMs }, zoneId = shanghai)

            assertTrue("Dual corruption must set persistBlocked", afterDual.isPersistBlocked)
            assertFalse("Primary ledger must NOT be silently overwritten", ledgerFile.exists())
            assertFalse("Corrupt .bak must be quarantined by rename", bakFile.exists())
            val err = afterDual.lastStorageError.value!!
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, err.errorCode)
            assertEquals(corruptPrimaryRaw, File(err.quarantinePath!!).readText(Charsets.UTF_8))
            assertEquals(corruptBakRaw, File(err.backupQuarantinePath!!).readText(Charsets.UTF_8))

            // 双损坏后收到新的 onMetric 必须被 persistBlocked 拦截，不写空/单条文件覆盖原路径
            afterDual.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s_after_corrupt", "mode" to "spot"),
                ),
            )
            assertFalse("Auto persist after dual corruption must stay blocked", ledgerFile.exists())
            assertTrue("Persist failure must be counted", afterDual.persistFailureCount >= 1)

            // 仅用户显式 clearAll() 后解除写保护
            assertTrue(afterDual.clearAll())
            assertFalse(afterDual.isPersistBlocked)
            assertTrue(ledgerFile.isFile)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun harvestAndAlbumStores_quarantineDualCorruptionAndBlockAutoPersistUntilExplicitClear() {
        val dir = tempDir("harvest-album-corrupt-")
        try {
            val hDir = File(dir, "harvest").apply { mkdirs() }
            File(hDir, HarvestStatsStore.LEDGER_FILE_NAME).writeText("{bad-h", Charsets.UTF_8)
            File(hDir, "${HarvestStatsStore.LEDGER_FILE_NAME}.bak").writeText("{bad-h-bak", Charsets.UTF_8)
            val hStore = HarvestStatsStore(hDir, clock = { 10_000L }, zoneId = shanghai)
            assertTrue(hStore.isPersistBlocked)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, hStore.lastStorageError.value?.errorCode)
            hStore.recordHarvestItem("未知测试项")
            assertFalse(File(hDir, HarvestStatsStore.LEDGER_FILE_NAME).exists())
            assertTrue(hStore.clearAll())
            assertFalse(hStore.isPersistBlocked)

            val aDir = File(dir, "album").apply { mkdirs() }
            File(aDir, AlbumProgressStore.PROGRESS_FILE_NAME).writeText("{bad-a", Charsets.UTF_8)
            File(aDir, "${AlbumProgressStore.PROGRESS_FILE_NAME}.bak").writeText("{bad-a-bak", Charsets.UTF_8)
            val catalog = HarvestCatalog(
                sets = listOf(HarvestSetSpec(id = "set1", name = "测试套", kind = "fish")),
                species = listOf(HarvestSpeciesSpec(id = "sp1", name = "锦鲤", kind = "fish", set = "set1", rarity = "gold")),
            )
            val aStore = AlbumProgressStore(aDir, catalog, clock = { 10_000L })
            assertTrue(aStore.isPersistBlocked)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, aStore.lastStorageError.value?.errorCode)
            aStore.toggleCollected("sp1")
            assertFalse(File(aDir, AlbumProgressStore.PROGRESS_FILE_NAME).exists())
            assertTrue(aStore.clearAll())
            assertFalse(aStore.isPersistBlocked)
        } finally {
            dir.deleteRecursively()
        }
    }

    // ---- b) 孤儿旧账本 + album + hourly + unrecognized 无感合并救回（幂等） + 首次建档钩子 ----

    @Test
    fun legacyStatsRescueMigrator_mergesAllFourCategoriesIdempotentlyAndTriggersOnFirstRealAccount() {
        val root = tempDir("legacy-rescue-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val nowMs = 1_765_900_000_000L

            val legacyFish = FishingLedgerFile(
                schemaVersion = FISHING_STATS_SCHEMA_VERSION,
                updatedAtMs = nowMs - 10_000L,
                sessions = listOf(
                    FishingSessionRecord(
                        sessionId = "s_old_1",
                        dayKey = "2026-12-10",
                        mode = "coastal",
                        startedAtMs = nowMs - 50_000L,
                        updatedAtMs = nowMs - 40_000L,
                        endedAtMs = nowMs - 40_000L,
                        durationSecs = 300L,
                        status = FishingSessionRecord.STATUS_COMPLETED,
                        casts = 10,
                        catches = 6,
                        fishCounts = mapOf("锦鲤" to 6),
                    ),
                    FishingSessionRecord(
                        sessionId = "s_shared",
                        dayKey = "2026-12-11",
                        mode = "pond",
                        startedAtMs = nowMs - 30_000L,
                        updatedAtMs = nowMs - 20_000L,
                        endedAtMs = nowMs - 20_000L,
                        durationSecs = 120L,
                        status = FishingSessionRecord.STATUS_COMPLETED,
                        casts = 5,
                        catches = 4,
                        fishCounts = mapOf("草鱼" to 4),
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                File(layout.legacyFishingStatsDir, FishingStatsStore.LEDGER_FILE_NAME),
                FishingStatsJson.encodeToString(FishingLedgerFile.serializer(), legacyFish),
            )

            val legacyHarvest = HarvestLedgerFile(
                schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
                updatedAtMs = nowMs - 10_000L,
                sessions = listOf(
                    HarvestSessionRecord(
                        sessionId = "h_old_1",
                        dayKey = "2026-12-10",
                        kind = "shore",
                        startedAtMs = nowMs - 50_000L,
                        updatedAtMs = nowMs - 40_000L,
                        totalCount = 3,
                        speciesCounts = mapOf("盘鲍" to 3),
                    ),
                ),
                unrecognized = listOf(UnrecognizedHarvestEntry(rawText = "神秘贝壳", count = 2, lastSeenAtMs = nowMs - 1000L)),
            )
            AtomicFileStore.writeTextAtomic(
                File(layout.legacyHarvestStatsDir, HarvestStatsStore.LEDGER_FILE_NAME),
                HarvestStatsJson.encodeToString(HarvestLedgerFile.serializer(), legacyHarvest),
            )

            // 默认图鉴与时段统计
            AtomicFileStore.writeTextAtomic(
                File(layout.defaultAlbumDir, AlbumProgressStore.PROGRESS_FILE_NAME),
                """{"schemaVersion":1,"updatedAtMs":100,"collectedIds":["sp_1","sp_2"]}""",
            )
            val legacyHourly = FishingHourlyFile(
                schemaVersion = 1,
                updatedAtMs = nowMs - 5_000L,
                hourlyCounts = List(24) { if (it == 14) 5 else 0 },
                lastCatch = LastCatchRecord(fishName = "锦鲤", rarity = "gold", timestampMs = nowMs - 5_000L),
            )
            AtomicFileStore.writeTextAtomic(
                layout.defaultHourlyStatsFile,
                AccountStatsJson.encodeToString(FishingHourlyFile.serializer(), legacyHourly),
            )

            // 历史索引曾被误切持久化为 unrecognized，且 unrecognized/ 下有数据
            val validAcct = "acct_1111222233334444"
            val corruptedIndex = AccountIndexFile(
                schemaVersion = ACCOUNT_INDEX_SCHEMA_VERSION,
                multiAccountEnabled = true,
                activeAccountKey = AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY,
                nextSlotNumber = 2,
                accounts = listOf(
                    AccountProfileEntry(
                        accountKey = validAcct,
                        slotNumber = 1,
                        createdAtMs = nowMs - 60_000L,
                        lastSeenAtMs = nowMs - 5_000L,
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                layout.accountIndexFile,
                AccountStatsJson.encodeToString(AccountIndexFile.serializer(), corruptedIndex),
            )

            val unrecFish = FishingLedgerFile(
                schemaVersion = FISHING_STATS_SCHEMA_VERSION,
                updatedAtMs = nowMs - 2_000L,
                sessions = listOf(
                    FishingSessionRecord(
                        sessionId = "s_unrec_1",
                        dayKey = "2026-12-12",
                        mode = "river",
                        startedAtMs = nowMs - 15_000L,
                        updatedAtMs = nowMs - 2_000L,
                        endedAtMs = nowMs - 2_000L,
                        durationSecs = 180L,
                        status = FishingSessionRecord.STATUS_COMPLETED,
                        casts = 8,
                        catches = 5,
                        fishCounts = mapOf("蓝鳍金枪鱼" to 5),
                    ),
                    FishingSessionRecord(
                        sessionId = "s_shared",
                        dayKey = "2026-12-11",
                        mode = "pond",
                        startedAtMs = nowMs - 30_000L,
                        updatedAtMs = nowMs - 25_000L,
                        durationSecs = 60L,
                        status = FishingSessionRecord.STATUS_RUNNING,
                        casts = 2,
                        catches = 2,
                        fishCounts = mapOf("草鱼" to 2),
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                File(File(layout.unrecognizedAccountDir, "fishing"), FishingStatsStore.LEDGER_FILE_NAME),
                FishingStatsJson.encodeToString(FishingLedgerFile.serializer(), unrecFish),
            )
            AtomicFileStore.writeTextAtomic(
                File(File(layout.unrecognizedAccountDir, "album"), AlbumProgressStore.PROGRESS_FILE_NAME),
                """{"schemaVersion":1,"updatedAtMs":200,"collectedIds":["sp_2","sp_3"]}""",
            )
            val unrecHourly = FishingHourlyFile(
                schemaVersion = 1,
                updatedAtMs = nowMs - 1_000L,
                hourlyCounts = List(24) { if (it == 14) 2 else 0 },
                lastCatch = LastCatchRecord(fishName = "蓝鳍金枪鱼", rarity = "purple", timestampMs = nowMs - 1_000L),
            )
            AtomicFileStore.writeTextAtomic(
                File(layout.unrecognizedAccountDir, AccountScopedStats.HOURLY_FILE_NAME),
                AccountStatsJson.encodeToString(FishingHourlyFile.serializer(), unrecHourly),
            )

            val engine = StorageMigrationEngine(
                layout = layout,
                steps = listOf(LegacyStatsRescueMigrator.createMigrationStep(clock = { nowMs })),
                clock = { nowMs },
            )
            val migResult = engine.migrateToLatest()
            assertTrue("Expected Migrated, got $migResult", migResult is StorageMigrationResult.Migrated)

            val mgr = AccountScopedStats(
                statsRootDir = layout.accountStatsDir,
                legacyFishingDir = layout.legacyFishingStatsDir,
                legacyHarvestDir = layout.legacyHarvestStatsDir,
            )
            assertEquals(validAcct, mgr.activeAccountKey())
            assertFalse("unrecognized dir should be archived after verified rescue", layout.unrecognizedAccountDir.exists())
            assertEquals(7, mgr.hourlyState.value.hourlyCounts[14])
            assertEquals("蓝鳍金枪鱼", mgr.hourlyState.value.lastCatch?.fishName)

            val rescuedFishingStore = FishingStatsStore(mgr.fishingDirFor(validAcct), clock = { nowMs }, zoneId = shanghai)
            assertEquals(3, rescuedFishingStore.snapshot().totalSessions)
            assertEquals(15, rescuedFishingStore.snapshot().totalCatches)

            val rescuedHarvestStore = HarvestStatsStore(mgr.harvestDirFor(validAcct), clock = { nowMs }, zoneId = shanghai)
            assertEquals(1, rescuedHarvestStore.snapshot().sessions.size)
            assertEquals(1, rescuedHarvestStore.snapshot().unrecognized.size)

            val rescuedAlbumRaw = File(mgr.albumDirFor(validAcct), AlbumProgressStore.PROGRESS_FILE_NAME).readText(Charsets.UTF_8)
            assertTrue(rescuedAlbumRaw.contains("sp_1") && rescuedAlbumRaw.contains("sp_2") && rescuedAlbumRaw.contains("sp_3"))

            // 重复运行严格幂等：钓鱼、收获、图鉴与 24h 时段计数均不翻倍
            val secondReport = LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs + 1_000L })
            assertEquals(0, secondReport.rescuedFishingSessions)
            assertEquals(0, secondReport.rescuedHourlySources)
            val reloadedMgr = AccountScopedStats(
                statsRootDir = layout.accountStatsDir,
                legacyFishingDir = layout.legacyFishingStatsDir,
                legacyHarvestDir = layout.legacyHarvestStatsDir,
            )
            assertEquals(7, reloadedMgr.hourlyState.value.hourlyCounts[14])
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun legacyStatsRescueMigrator_preservesUnrecognizedDirAndThrowsWhenBackupOrWriteFails() {
        val root = tempDir("legacy-rescue-fail-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val nowMs = 1_765_910_000_000L
            val unrecFishFile = File(File(layout.unrecognizedAccountDir, "fishing"), FishingStatsStore.LEDGER_FILE_NAME)
            val unrecFish = FishingLedgerFile(
                schemaVersion = FISHING_STATS_SCHEMA_VERSION,
                updatedAtMs = nowMs,
                sessions = listOf(
                    FishingSessionRecord(
                        sessionId = "s_only_in_unrec",
                        dayKey = "2026-12-12",
                        mode = "spot",
                        startedAtMs = nowMs - 1000L,
                        updatedAtMs = nowMs,
                        catches = 9,
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                unrecFishFile,
                FishingStatsJson.encodeToString(FishingLedgerFile.serializer(), unrecFish),
            )

            // 故障注入：用普通文件占住 rescue_backups 路径，使备份目录创建失败
            layout.rescueBackupsDir.parentFile!!.mkdirs()
            layout.rescueBackupsDir.writeText("blocker-file", Charsets.UTF_8)

            try {
                LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs })
                fail("Expected StorageMigrationException when rescue backup fails")
            } catch (e: StorageMigrationException) {
                assertEquals(StorageErrorCode.LEGACY_RESCUE_FAILED, e.errorCode)
            }
            // 核心红线：备份失败绝不能删除 accounts/unrecognized/，也不能污染 rescue_history.json
            assertTrue("accounts/unrecognized must remain intact on backup failure", unrecFishFile.isFile)
            assertFalse("rescue_history.json must not be committed on failure", layout.rescueHistoryFile.exists())

            // 故障注入 2：解除备份阻塞，改为普通文件占住目标账本父目录使写盘失败 -> 同样绝不删 unrecognized/
            assertTrue(layout.rescueBackupsDir.delete())
            layout.legacyFishingStatsDir.writeText("target-dir-blocker", Charsets.UTF_8)
            try {
                LegacyStatsRescueMigrator.rescueIfNeeded(layout, clock = { nowMs + 100L })
                fail("Expected StorageMigrationException when merged target write fails")
            } catch (e: StorageMigrationException) {
                assertEquals(StorageErrorCode.LEGACY_RESCUE_FAILED, e.errorCode)
            }
            assertTrue("accounts/unrecognized must remain intact on target write failure", unrecFishFile.isFile)
            assertFalse("rescue_history.json must not be committed on target write failure", layout.rescueHistoryFile.exists())
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun accountScopedStats_onFirstRealAccountCreated_rescuesLegacyLedgerAutomatically() {
        val root = tempDir("first-real-acct-rescue-")
        try {
            val layout = StorageLayout(externalRoot = root)
            val nowMs = 1_765_920_000_000L
            val legacyFish = FishingLedgerFile(
                schemaVersion = FISHING_STATS_SCHEMA_VERSION,
                updatedAtMs = nowMs,
                sessions = listOf(
                    FishingSessionRecord(
                        sessionId = "s_pre_upgrade",
                        dayKey = "2026-12-12",
                        mode = "fixed",
                        startedAtMs = nowMs - 10_000L,
                        updatedAtMs = nowMs,
                        catches = 11,
                        fishCounts = mapOf("锦鲤" to 11),
                    ),
                ),
            )
            AtomicFileStore.writeTextAtomic(
                File(layout.legacyFishingStatsDir, FishingStatsStore.LEDGER_FILE_NAME),
                FishingStatsJson.encodeToString(FishingLedgerFile.serializer(), legacyFish),
            )

            var activeFishDir = layout.legacyFishingStatsDir
            val mgr = AccountScopedStats(
                statsRootDir = layout.accountStatsDir,
                legacyFishingDir = layout.legacyFishingStatsDir,
                legacyHarvestDir = layout.legacyHarvestStatsDir,
                clock = { nowMs },
                onSwitchAccountDirs = { f, _, _ -> activeFishDir = f },
                onFirstRealAccountCreated = { acctKey, _, _, _ ->
                    LegacyStatsRescueMigrator.rescueIfNeeded(
                        layout = layout,
                        targetAccountKeyOverride = acctKey,
                        clock = { nowMs },
                    )
                },
            )

            // 升级后首次识别到真实 9 位 UID：首个真实账号自动无感继承老版本钓鱼账本，零数据丢失
            val firstKey = mgr.onRawUidDetected("123456789")
            assertEquals(mgr.fishingDirFor(firstKey).canonicalPath, activeFishDir.canonicalPath)
            val firstStore = FishingStatsStore(activeFishDir, clock = { nowMs }, zoneId = shanghai)
            assertEquals(11, firstStore.snapshot().totalCatches)

            // 第二个小号建档绝不复制第一个号的老账本（防串号）
            val secondKey = mgr.onRawUidDetected("987654321")
            val secondStore = FishingStatsStore(mgr.fishingDirFor(secondKey), clock = { nowMs }, zoneId = shanghai)
            assertEquals(0, secondStore.snapshot().totalCatches)
        } finally {
            root.deleteRecursively()
        }
    }

    // ---- c) AccountScopedStats 拒绝劫持、运行期保护返回 false、account_salt.bin 双损坏不重建 ----

    @Test
    fun accountScopedStats_blocksRunActiveMutations_protectsSaltDualCorruption_andKeepsBusSwitchIdempotent() {
        val root = tempDir("acct-guard-")
        try {
            var running = false
            var switchCalls = 0
            val statsRoot = File(root, "account_stats")
            val legacyFish = File(root, "fishing_stats")
            val legacyHarvest = File(root, "harvest_stats")
            val mgr = AccountScopedStats(
                statsRootDir = statsRoot,
                legacyFishingDir = legacyFish,
                legacyHarvestDir = legacyHarvest,
                isRunActive = { running },
                onSwitchAccountDirs = { _, _, _ -> switchCalls++ },
            )

            val validKey = mgr.onRawUidDetected("123456789")
            assertEquals(validKey, mgr.activeAccountKey())
            val saltFile = mgr.ensureSaltFile()!!
            assertTrue("account_salt.bin must maintain .bak", AtomicFileStore.backupFileFor(saltFile).isFile)
            val originalSalt = saltFile.readText(Charsets.UTF_8).trim()

            // OCR MalformedOrTruncated / unrecognized 绝不劫持目录
            val switchesBeforeBad = switchCalls
            assertEquals(validKey, mgr.onRawUidDetected("12345"))
            assertEquals(validKey, mgr.onSaltedAccountHashDetected("unrecognized"))
            mgr.onMetric(
                ParsedMetricPayload(
                    phase = AccountScopedStats.PHASE_ACCOUNT_UID,
                    extras = mapOf("status" to "MalformedOrTruncated", "uid" to "1234"),
                ),
            )
            assertEquals(validKey, mgr.activeAccountKey())
            assertEquals(switchesBeforeBad, switchCalls)

            // 运行期调用 reload() 与 setMultiAccountEnabled(false) 返回 false 且不改状态
            running = true
            val switchesWhileRunning = switchCalls
            assertFalse("reload() must be blocked during active run", mgr.reload())
            assertFalse("setMultiAccountEnabled must return false during active run", mgr.setMultiAccountEnabled(false))
            assertTrue(mgr.registryState.value.multiAccountEnabled)
            assertEquals(validKey, mgr.activeAccountKey())
            assertEquals(switchesWhileRunning, switchCalls)

            // 运行结束：破坏主 salt 文件可从 .bak 自动恢复同一盐值
            running = false
            saltFile.writeText("corrupt", Charsets.UTF_8)
            assertEquals(validKey, mgr.onRawUidDetected("123456789"))
            assertEquals(originalSalt, saltFile.readText(Charsets.UTF_8).trim())

            // 双损坏 account_salt.bin：严禁重新生成随机盐覆写，必须隔离留证并退回 default
            saltFile.writeText("bad-salt-1", Charsets.UTF_8)
            AtomicFileStore.backupFileFor(saltFile).writeText("bad-salt-2", Charsets.UTF_8)
            assertNull("Dual-corrupted salt must not be regenerated", mgr.ensureSaltFile())
            assertTrue(mgr.isSaltCorrupted)
            assertFalse("Salt file must not be recreated after dual corruption", saltFile.exists())
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, mgr.lastStorageError.value?.errorCode)
            assertEquals(AccountScopedStats.DEFAULT_ACCOUNT_KEY, mgr.onRawUidDetected("987654321"))

            // 空闲期切换多账号开关返回 true
            assertTrue(mgr.setMultiAccountEnabled(false))
            assertFalse(mgr.registryState.value.multiAccountEnabled)
            assertEquals(AccountScopedStats.DEFAULT_ACCOUNT_KEY, mgr.activeAccountKey())

            // Bus 同目录 switchStorageDir 幂等复用同一 Store 实例，不丢失运行期内存态
            val firstFishStore = FishingStatsBus.initialize(legacyFish)
            assertSame(firstFishStore, FishingStatsBus.switchStorageDir(legacyFish))
            val firstHarvestStore = HarvestStatsBus.initialize(legacyHarvest)
            assertSame(firstHarvestStore, HarvestStatsBus.switchStorageDir(legacyHarvest))
        } finally {
            root.deleteRecursively()
        }
    }
}
