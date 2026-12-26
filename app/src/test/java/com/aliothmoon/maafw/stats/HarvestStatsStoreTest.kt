package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class HarvestStatsStoreTest {

    private fun loadRepoCatalog(): HarvestCatalog {
        val candidates = listOf(
            File("src/main/assets/data/harvest_catalog.json"),
            File("app/src/main/assets/data/harvest_catalog.json"),
            File("../app/src/main/assets/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found in test working directory")
        return HarvestCatalog.fromFile(file)
    }

    @Test
    fun catalogHas317SpeciesAnd27SetsWithExactCategoryCounts() {
        val catalog = loadRepoCatalog()
        assertEquals(317, catalog.species.size)
        assertEquals(27, catalog.sets.size)
        assertEquals(139, catalog.countByKind(HarvestKind.FISH))
        assertEquals(82, catalog.countByKind(HarvestKind.SHORE))
        assertEquals(96, catalog.countByKind(HarvestKind.INSECT))
    }

    @Test
    fun catalogNormalizesToastTraditionalAndEnglishAndKeepsUnrecognized() {
        val catalog = loadRepoCatalog()

        val fish = catalog.match("获得了 红纹刺鳅 ×1")
        assertTrue(fish.matched)
        assertEquals("红纹刺鳅", fish.species?.name)
        assertEquals(HarvestKind.FISH, fish.species?.harvestKind)

        val shore = catalog.match("九孔")
        assertTrue(shore.matched)
        assertEquals("盘鲍", shore.species?.name)
        assertEquals(HarvestKind.SHORE, shore.species?.harvestKind)

        val insect = catalog.match("獲得 蘭花螳螂 ×2")
        assertTrue(insect.matched)
        assertEquals("兰花螳螂", insect.species?.name)
        assertEquals(HarvestKind.INSECT, insect.species?.harvestKind)

        val unmatched = catalog.match("获得 苹果 ×3")
        assertFalse(unmatched.matched)
        assertEquals("获得 苹果 ×3", unmatched.rawText)
    }

    @Test
    fun storeRecordsByKindPersistsAndRetainsUnrecognizedRawText() {
        val catalog = loadRepoCatalog()
        val tempDir = Files.createTempDirectory("harvest_stats_test").toFile()
        try {
            val fixedMs = 1_765_872_000_000L // 2025-12-16 08:00 UTC
            val zone = ZoneId.of("UTC")
            val store = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = zone,
            )

            assertTrue(store.recordHarvestItem("九孔", isRadiant = true, isNew = true))
            assertTrue(store.recordHarvestItem("獲得 蘭花螳螂 ×2"))
            assertFalse(store.recordHarvestItem("未知新生物X"))

            val reloaded = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = zone,
            )
            val snap = reloaded.snapshot()
            val shoreSummary = snap.summarize(HarvestKind.SHORE, catalog = catalog)
            val insectSummary = snap.summarize(HarvestKind.INSECT, catalog = catalog)

            assertEquals(1, shoreSummary.totalCount)
            assertEquals(1, shoreSummary.radiantCount)
            assertEquals(1, shoreSummary.newCount)
            assertEquals(1, shoreSummary.speciesCounts["盘鲍"])
            assertEquals(8, shoreSummary.bestHour)

            assertEquals(1, insectSummary.totalCount)
            assertEquals(1, insectSummary.speciesCounts["兰花螳螂"])

            assertEquals(1, snap.unrecognized.size)
            assertEquals("未知新生物X", snap.unrecognized.first().rawText)

            assertTrue(reloaded.clearKind(HarvestKind.SHORE))
            assertEquals(0, reloaded.snapshot().summarize(HarvestKind.SHORE).totalCount)
            assertEquals(1, reloaded.snapshot().summarize(HarvestKind.INSECT).totalCount)
        } finally {
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun monotonicRevisionRolloverSplitAndRollbackOnPersistFailure() {
        val catalog = loadRepoCatalog()
        val tempDir = Files.createTempDirectory("harvest_b1_test").toFile()
        try {
            val zone = ZoneId.of("UTC")
            // 2026-12-20 05:50 UTC -> belongs to game day 2026-12-19 (before 06:00 reset)
            val beforeResetMs = java.time.ZonedDateTime.of(2026, 12, 20, 5, 50, 0, 0, zone).toInstant().toEpochMilli()
            // 2026-12-20 06:10 UTC -> belongs to game day 2026-12-20 (after 06:00 reset)
            val afterResetMs = java.time.ZonedDateTime.of(2026, 12, 20, 6, 10, 0, 0, zone).toInstant().toEpochMilli()

            val store = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { beforeResetMs },
                zoneId = zone,
            )

            assertTrue(store.recordHarvestItem("九孔", sessionId = "shore-abc", timestampMs = beforeResetMs, runId = "run-1"))
            val s1 = store.snapshot().sessions.single { it.sessionId == "shore-abc" }
            assertEquals(1L, s1.revision)
            assertEquals("2026-12-19", s1.dayKey)
            assertEquals("run-1", s1.runId)

            // Upgrade bumps revision to 2
            assertTrue(store.upgradeHarvestItem("九孔", isRadiant = true, sessionId = "shore-abc", timestampMs = beforeResetMs + 1000L))
            val s1Up = store.snapshot().sessions.single { it.sessionId == "shore-abc" }
            assertEquals(2L, s1Up.revision)
            assertEquals(1, s1Up.radiantCount)

            // Cross 06:00 game day with same sessionId -> closes old slice (rev=3, rolloverSplit=true) and opens new day slice (rev=1)
            assertTrue(store.recordHarvestItem("九孔", sessionId = "shore-abc", timestampMs = afterResetMs, runId = "run-1"))
            val closedOld = store.snapshot().sessions.single { it.sessionId == "shore-abc" }
            val newSlice = store.snapshot().sessions.single { it.sessionId == "shore-abc__d2026-12-20" }
            assertEquals(3L, closedOld.revision)
            assertTrue(closedOld.rolloverSplit)
            assertEquals(FishingSessionRecord.STATUS_COMPLETED, closedOld.status)
            assertEquals(1L, newSlice.revision)
            assertEquals("2026-12-20", newSlice.dayKey)
            assertEquals("shore-abc", newSlice.parentSessionId)

            // Simulate persist failure: replace storageDir/harvest_ledger.json with a directory so atomic write fails
            val ledgerPath = File(tempDir, HarvestStatsStore.LEDGER_FILE_NAME)
            assertTrue(ledgerPath.delete())
            assertTrue(ledgerPath.mkdir())
            val beforeFailTotal = store.snapshot().summarize(HarvestKind.SHORE).totalCount
            assertFalse(store.recordHarvestItem("九孔", sessionId = "shore-abc__d2026-12-20", timestampMs = afterResetMs + 5000L))
            assertEquals(1, store.persistFailureCount)
            assertEquals(beforeFailTotal, store.snapshot().summarize(HarvestKind.SHORE).totalCount)
        } finally {
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun harvestMetricWatermarkAdvancesForUnrecognizedAndRollsBackOnPersistFailure() {
        val catalog = loadRepoCatalog()
        val tempDir = Files.createTempDirectory("harvest_watermark_atomic_test").toFile()
        try {
            val zone = ZoneId.of("UTC")
            val fixedMs = 1_765_872_000_000L
            val store = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = zone,
            )

            // 1. 未识别项成功落盘后推进 at_us 游标，同游标重放不得重复累加
            val unrecPayload = ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 10_000.0),
                extras = mapOf("kind" to "shore", "raw_text" to "神秘未识别贝壳"),
            )
            store.onMetric(unrecPayload)
            store.onMetric(unrecPayload)
            val unrec = store.snapshot().unrecognized.single { it.rawText == "神秘未识别贝壳" }
            assertEquals(1, unrec.count)

            // 2. 写盘失败时不得推进 at_us 游标，磁盘恢复后相同 at_us 必须可重试成功
            val ledgerPath = File(tempDir, HarvestStatsStore.LEDGER_FILE_NAME)
            assertTrue(ledgerPath.delete())
            assertTrue(ledgerPath.mkdir())
            val validPayload = ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 20_000.0),
                extras = mapOf("kind" to "shore", "species" to "九孔", "session_id" to "s_retry"),
            )
            store.onMetric(validPayload)
            assertEquals(0, store.snapshot().summarize(HarvestKind.SHORE).totalCount)
            assertTrue(store.persistFailureCount >= 1)

            // 恢复磁盘后同 at_us=20000 必须正常入账并持久化水位
            assertTrue(ledgerPath.delete())
            store.onMetric(validPayload)
            assertEquals(1, store.snapshot().summarize(HarvestKind.SHORE).totalCount)

            val reloaded = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = zone,
            )
            reloaded.onMetric(validPayload)
            assertEquals(1, reloaded.snapshot().summarize(HarvestKind.SHORE).totalCount)
        } finally {
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun legacyRescuePreservesHarvestWatermarkAndAlbumExtendedCategories() {
        val root = Files.createTempDirectory("legacy_rescue_p4_fields_").toFile()
        try {
            val layout = StorageLayout(externalRoot = root)
            val targetAccount = "acct_0123456789abcdef"
            assertTrue(AccountScopedStats.isValidAccountKey(targetAccount))
            val nowMs = 1_765_900_000_000L
            val pretty = Json { ignoreUnknownKeys = true; encodeDefaults = true }

            val targetHarvestFile = File(File(File(layout.accountsDir, targetAccount), "harvest"), HarvestStatsStore.LEDGER_FILE_NAME)
            val legacyHarvestFile = File(layout.legacyHarvestStatsDir, HarvestStatsStore.LEDGER_FILE_NAME)
            assertTrue(
                AtomicFileStore.writeTextAtomic(
                    target = targetHarvestFile,
                    content = HarvestStatsJson.encodeToString(
                        HarvestLedgerFile(
                            schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
                            updatedAtMs = nowMs - 10_000L,
                            lastAcceptedAtUs = 50_000L,
                            sessions = listOf(
                                HarvestSessionRecord("s_target", "2026-12-20", "shore", nowMs - 20_000L, nowMs - 10_000L, totalCount = 1),
                            ),
                        ),
                    ),
                ).ok,
            )
            assertTrue(
                AtomicFileStore.writeTextAtomic(
                    target = legacyHarvestFile,
                    content = HarvestStatsJson.encodeToString(
                        HarvestLedgerFile(
                            schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
                            updatedAtMs = nowMs - 5_000L,
                            lastAcceptedAtUs = 99_000L,
                            sessions = listOf(
                                HarvestSessionRecord("s_legacy", "2026-12-19", "insect", nowMs - 15_000L, nowMs - 5_000L, totalCount = 2),
                            ),
                        ),
                    ),
                ).ok,
            )

            val targetAlbumFile = File(File(File(layout.accountsDir, targetAccount), "album"), AlbumProgressStore.PROGRESS_FILE_NAME)
            val legacyAlbumFile = File(layout.defaultAlbumDir, AlbumProgressStore.PROGRESS_FILE_NAME)
            assertTrue(
                AtomicFileStore.writeTextAtomic(
                    target = targetAlbumFile,
                    content = pretty.encodeToString(
                        AlbumProgressFile(
                            schemaVersion = 1,
                            updatedAtMs = nowMs - 10_000L,
                            collectedIds = listOf("sp_target"),
                            extendedCategories = mapOf(
                                "furniture" to AlbumMajorCategoryRecord(
                                    major = "furniture",
                                    subCategories = mapOf(
                                        "起居" to AlbumSubCategoryRecord("起居", collected = 10, total = 50, unlockedNames = listOf("藤编单人椅")),
                                    ),
                                    updatedAtMs = nowMs - 10_000L,
                                ),
                                "plant" to AlbumMajorCategoryRecord(
                                    major = "plant",
                                    subCategories = mapOf(
                                        "plant" to AlbumSubCategoryRecord("plant", collected = 3, total = 20, unlockedNames = listOf("玫瑰")),
                                    ),
                                    updatedAtMs = nowMs - 10_000L,
                                ),
                            ),
                        ),
                    ),
                ).ok,
            )
            assertTrue(
                AtomicFileStore.writeTextAtomic(
                    target = legacyAlbumFile,
                    content = pretty.encodeToString(
                        AlbumProgressFile(
                            schemaVersion = 1,
                            updatedAtMs = nowMs - 5_000L,
                            collectedIds = listOf("sp_legacy"),
                            extendedCategories = mapOf(
                                "furniture" to AlbumMajorCategoryRecord(
                                    major = "furniture",
                                    subCategories = mapOf(
                                        "起居" to AlbumSubCategoryRecord("起居", collected = 15, total = 60, unlockedNames = listOf("田园木制书桌")),
                                    ),
                                    updatedAtMs = nowMs - 5_000L,
                                ),
                            ),
                        ),
                    ),
                ).ok,
            )

            val report = LegacyStatsRescueMigrator.rescueIfNeeded(
                layout = layout,
                targetAccountKeyOverride = targetAccount,
                clock = { nowMs },
            )
            assertEquals(1, report.rescuedHarvestSessions)
            assertEquals(1, report.rescuedAlbumSpecies)

            val rescuedHarvest = HarvestStatsJson.decodeFromString<HarvestLedgerFile>(targetHarvestFile.readText(Charsets.UTF_8))
            assertEquals(99_000L, rescuedHarvest.lastAcceptedAtUs)
            assertEquals(2, rescuedHarvest.sessions.size)

            val rescuedAlbum = pretty.decodeFromString<AlbumProgressFile>(targetAlbumFile.readText(Charsets.UTF_8))
            assertTrue("sp_target" in rescuedAlbum.collectedIds && "sp_legacy" in rescuedAlbum.collectedIds)
            val furn = rescuedAlbum.extendedCategories["furniture"]
            assertNotNull(furn)
            assertEquals(15, furn!!.subCategories["起居"]?.collected)
            assertEquals(60, furn.subCategories["起居"]?.total)
            assertTrue(furn.allUnlockedNames().containsAll(listOf("藤编单人椅", "田园木制书桌")))
            assertNotNull(rescuedAlbum.extendedCategories["plant"])

            // 幂等验证：二次调用不再重复写入
            val secondReport = LegacyStatsRescueMigrator.rescueIfNeeded(
                layout = layout,
                targetAccountKeyOverride = targetAccount,
                clock = { nowMs + 1000L },
            )
            assertEquals(0, secondReport.rescuedHarvestSessions)
            assertEquals(0, secondReport.rescuedAlbumSpecies)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun shoreSessionLifecycleTracksYieldShellCoralShoalsAndHourlyEstimates() {
        val catalog = loadRepoCatalog()
        val tempDir = Files.createTempDirectory("harvest_shore_session_test").toFile()
        try {
            val zone = ZoneId.of("UTC")
            var nowMs = 1_766_700_000_000L
            val store = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { nowMs },
                zoneId = zone,
            )

            // 1. 启动赶海场次
            store.onMetric(
                ParsedMetricPayload(
                    phase = HarvestStatsStore.PHASE_HARVEST_SESSION_START,
                    task = "coastal_pickup",
                    extras = mapOf(
                        "kind" to "shore",
                        "session_id" to "shore_run_1",
                        "nav_mode" to "hybrid_pd_map",
                    ),
                    counters = mapOf("at_us" to 1000.0),
                ),
            )

            // 2. 贝壳与珊瑚枝（无论带 item_type 还是仅传 OCR 原文）直入对应计数，绝不进入未识别列表
            store.onMetric(
                ParsedMetricPayload(
                    phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                    extras = mapOf(
                        "kind" to "shore",
                        "item_type" to "shell",
                        "species" to "贝壳",
                        "raw_text" to "碎贝壳",
                        "session_id" to "shore_run_1",
                    ),
                    counters = mapOf("at_us" to 2000.0),
                ),
            )
            assertTrue(store.recordHarvestItem("贝壳", kindHint = HarvestKind.SHORE, sessionId = "shore_run_1", timestampMs = nowMs + 5_000L))
            assertTrue(store.recordHarvestItem("珊瑚枝", kindHint = HarvestKind.SHORE, sessionId = "shore_run_1", timestampMs = nowMs + 10_000L))

            // 3. 真实海洋生物（含「深海珊瑚蟹」不得被误归类为珊瑚枝！）
            assertTrue(store.recordHarvestItem("盘鲍", kindHint = HarvestKind.SHORE, isRadiant = true, sessionId = "shore_run_1", timestampMs = nowMs + 20_000L))
            assertTrue(store.recordHarvestItem("深海珊瑚蟹", kindHint = HarvestKind.SHORE, sessionId = "shore_run_1", timestampMs = nowMs + 30_000L))

            // 4. 场次结束（300 秒 = 5 分钟，钳获 5 只、贝壳 6 个、珊瑚枝 3 个、扫滩 2 片）
            nowMs += 300_000L
            store.onMetric(
                ParsedMetricPayload(
                    phase = HarvestStatsStore.PHASE_HARVEST_SESSION_END,
                    task = "coastal_pickup",
                    extras = mapOf(
                        "kind" to "shore",
                        "session_id" to "shore_run_1",
                        "nav_mode" to "hybrid_pd_map",
                        "status" to FishingSessionRecord.STATUS_COMPLETED,
                    ),
                    counters = mapOf(
                        "at_us" to 9000.0,
                        "duration_s" to 300.0,
                        "tongs_caught" to 5.0,
                        "shells_picked" to 6.0,
                        "corals_picked" to 3.0,
                        "shoals_swept" to 2.0,
                        "cycles_completed" to 1.0,
                    ),
                ),
            )

            // 验证目录对非生物的原有契约未破坏
            assertFalse(catalog.match("贝壳").matched)
            assertTrue(catalog.match("深海珊瑚蟹").matched)

            val snap = store.snapshot()
            // 关键断言：贝壳与珊瑚枝绝不得落入未识别 OCR 列表！
            assertTrue("Shell/coral must never pollute unrecognized list", snap.unrecognized.isEmpty())

            val summary = snap.summarize(HarvestKind.SHORE, sessionId = "shore_run_1", catalog = catalog)
            assertEquals(1, summary.sessionCount)
            assertEquals(300L, summary.durationSecs)
            assertEquals(2, summary.totalCount)      // 目录识别 2 只生物（盘鲍 + 深海珊瑚蟹）
            assertEquals(5, summary.tongsCaught)     // 钳子实测捕获 5 只
            assertEquals(5, summary.creatureCount)   // max(2, 5) = 5 只生物
            assertEquals(6, summary.shellsPicked)
            assertEquals(3, summary.coralsPicked)
            assertEquals(14, summary.totalYieldCount) // 5 + 6 + 3 = 14
            assertEquals(2, summary.shoalsSwept)
            assertTrue("Estimated coins should use catalog prices", summary.estimatedCoins > 0L)

            // 5 分钟（1/12 小时）换算每小时预估：总 168/时，生物 60/时，贝壳 72/时，珊瑚枝 36/时
            assertEquals(168.0, summary.estimatedYieldPerHour, 0.1)
            assertEquals(60.0, summary.estimatedCreaturesPerHour, 0.1)
            assertEquals(72.0, summary.estimatedShellsPerHour, 0.1)
            assertEquals(36.0, summary.estimatedCoralsPerHour, 0.1)
            assertEquals(2.8, summary.yieldPerMinute, 0.01)

            // 验证磁盘持久化与重启后字段无损恢复
            val reloaded = HarvestStatsStore(storageDir = tempDir, catalogProvider = { catalog }, clock = { nowMs }, zoneId = zone)
            val reRec = reloaded.snapshot().sessions.single()
            assertEquals("hybrid_pd_map", reRec.navMode)
            assertEquals(300L, reRec.durationSecs)
            assertEquals(6, reRec.shellsPicked)
            assertEquals(3, reRec.coralsPicked)
            assertEquals(2, reRec.shoalsSwept)
            assertTrue(reloaded.deleteSession("shore_run_1"))
            assertTrue(reloaded.snapshot().sessions.isEmpty())
        } finally {
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun legacyHarvestLedgerWithoutShoreFieldsDeserializesCleanly() {
        val raw = """
            {
              "schemaVersion": 1,
              "updatedAtMs": 1766700000000,
              "sessions": [
                {
                  "sessionId": "legacy_shore_1",
                  "dayKey": "2026-12-26",
                  "kind": "shore",
                  "startedAtMs": 1766700000000,
                  "updatedAtMs": 1766700120000,
                  "totalCount": 3,
                  "speciesCounts": {"盘鲍": 3}
                }
              ],
              "unrecognized": []
            }
        """.trimIndent()
        val parsed = HarvestStatsJson.decodeFromString<HarvestLedgerFile>(raw)
        val rec = parsed.sessions.single()
        assertEquals(0L, rec.durationSecs)
        assertEquals(120L, rec.effectiveDurationSecs)
        assertEquals(0, rec.shellsPicked)
        assertEquals(0, rec.coralsPicked)
        assertEquals(3, rec.creatureCount)
        assertEquals(3, rec.totalYieldCount)
        assertEquals(90.0, rec.estimatedYieldPerHour, 0.1)
    }

    @Test
    fun wikiIconsCoversAll82ShoreSpeciesPlusShellCoralTongsAndCoralAlias() {
        val catalog = loadRepoCatalog()
        val candidates = listOf(
            File("src/main/assets/data/wiki_icons.json"),
            File("app/src/main/assets/data/wiki_icons.json"),
            File("../app/src/main/assets/data/wiki_icons.json"),
        )
        val iconFile = candidates.firstOrNull { it.exists() }
            ?: error("wiki_icons.json not found in test working directory")
        val iconCatalog = com.aliothmoon.maafw.ui.handbook.HandbookIconCatalog.fromJson(iconFile.readText(Charsets.UTF_8))

        assertNotNull("Shell icon missing", iconCatalog.resolveIconSpec(HarvestCatalog.ICON_KEY_SHELL))
        assertNotNull("Coral branch icon missing", iconCatalog.resolveIconSpec(HarvestCatalog.ICON_KEY_CORAL))
        assertNotNull("Tongs icon missing", iconCatalog.resolveIconSpec(HarvestCatalog.ICON_KEY_TONGS))
        assertNotNull("Coral alias missing", iconCatalog.resolveIconSpec("珊瑚"))
        assertEquals(
            iconCatalog.resolveIconSpec(HarvestCatalog.ICON_KEY_CORAL)?.url,
            iconCatalog.resolveIconSpec("珊瑚")?.url,
        )

        val missingShore = catalog.species
            .filter { it.harvestKind == HarvestKind.SHORE }
            .filter { iconCatalog.resolveIconSpec(it.name) == null }
            .map { it.name }
        assertTrue("Missing shore species icons: $missingShore", missingShore.isEmpty())
    }
}
