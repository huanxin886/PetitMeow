package com.aliothmoon.maafw.gallery

import com.aliothmoon.maafw.overlay.FloatingLiveStatsCardController
import com.aliothmoon.maafw.overlay.LiveStatsCardMode
import com.aliothmoon.maafw.overlay.formatLiveStatsElapsed
import com.aliothmoon.maafw.overlay.reduceLiveStatsCardSnapshot
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.stats.AccountClearMode
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.FishHabitatFilterEngine
import com.aliothmoon.maafw.stats.FishLocationFilterState
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishRegionFilter
import com.aliothmoon.maafw.stats.FishWaterHabitatFilter
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.stats.FishingStatsStore
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestLedgerSnapshot
import com.aliothmoon.maafw.stats.HarvestSessionRecord
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.stats.HarvestStatsStore
import com.aliothmoon.maafw.stats.SpeciesStatItem
import com.aliothmoon.maafw.stats.StatsExportScope
import com.aliothmoon.maafw.stats.StatsReportExporter
import com.aliothmoon.maafw.stats.UnrecognizedHarvestEntry
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class HdStitchAndStatsExportTest {

    private val shanghai = ZoneId.of("Asia/Shanghai")

    private fun tempDir(prefix: String): File =
        Files.createTempDirectory(prefix).toFile().apply { deleteOnExit() }

    private fun createValidStitch(
        piRoot: File,
        stitchId: String,
        mode: String = HdStitchManifest.MODE_HD_DRAG,
        createdAtMs: Long = 1_776_000_000_000L,
        pngPayload: ByteArray = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4),
    ): File {
        val dir = File(piRoot, "cache/islands/_stitches/$stitchId").apply { mkdirs() }
        val img = File(dir, "map.png").apply { writeBytes(pngPayload) }
        val sha = sha256Hex(pngPayload)
        val manifest = """
            {
              "schema_version": 1,
              "stitch_id": "$stitchId",
              "mode": "$mode",
              "created_at_ms": $createdAtMs,
              "image_file": "map.png",
              "width": 3260,
              "height": 2740,
              "file_size_bytes": ${pngPayload.size},
              "sha256": "$sha",
              "tile_count": 28,
              "stitched_count": 28,
              "rows": 7,
              "cols": 4,
              "south_supplement_tiles": 2,
              "transparent_pixels": 11803,
              "min_pair_ncc": 0.72,
              "mean_pair_ncc": 0.89,
              "median_residual_px": 0.64,
              "dual_uid_masked": true
            }
        """.trimIndent()
        File(dir, "manifest.json").writeText(manifest, Charsets.UTF_8)
        return img
    }

    @Test
    fun hdStitchRepositoryScansValidBlocksTraversalAndPreservesTerrainCache() {
        val parent = tempDir("hd_stitch_repo")
        val piRoot = File(parent, "pi").apply { mkdirs() }
        val terrainMeta = File(piRoot, "cache/islands/island_nav_01/meta.json").apply {
            parentFile?.mkdirs()
            writeText("""{"island_id":"island_nav_01"}""", Charsets.UTF_8)
        }

        // 1. 合法双条拼图 + 1 条缺清单的半成品目录 + 1 条非法 image_file 穿越清单
        createValidStitch(piRoot, "20260411-100000-11111111", mode = "planar_grid", createdAtMs = 1_775_900_000_000L)
        createValidStitch(piRoot, "20260412-120000-22222222", mode = "hd_drag", createdAtMs = 1_776_000_000_000L)

        // 半成品目录（仅有 map.png 无 manifest.json）必须被忽略
        File(piRoot, "cache/islands/_stitches/20260412-130000-33333333/map.png").apply {
            parentFile?.mkdirs()
            writeBytes(ByteArray(32) { 7 })
        }

        // 恶意清单尝试引用 ../ 越界图片必须被拦截
        val evilDir = File(piRoot, "cache/islands/_stitches/20260412-140000-44444444").apply { mkdirs() }
        File(evilDir, "manifest.json").writeText(
            """{"schema_version":1,"stitch_id":"20260412-140000-44444444","image_file":"../../../secret.png"}""",
            Charsets.UTF_8,
        )
        val outsidePng = File(parent, "secret.png").apply { writeBytes(ByteArray(32) { 9 }) }

        assertFalse(HdStitchGalleryRepository.isSafeStitchId("../escape"))
        assertFalse(HdStitchGalleryRepository.isSafeStitchId(".hidden"))
        assertFalse(HdStitchGalleryRepository.isSafeBarePngFileName("../map.png"))
        assertFalse(HdStitchGalleryRepository.isSafeBarePngFileName("map.jpg"))
        assertTrue(HdStitchGalleryRepository.isSafeBarePngFileName("map.png"))

        val repo = HdStitchGalleryRepository(piRoot = piRoot, zoneId = shanghai)
        val items = repo.scanAll()
        assertEquals(2, items.size)
        assertEquals("20260412-120000-22222222", items[0].stitchId)
        assertEquals("hd_drag", items[0].mode)
        assertEquals(3260, items[0].width)
        assertEquals(2740, items[0].height)
        assertTrue(items[0].dualUidMasked)
        assertTrue(repo.verifyIntegrity(items[0]))

        assertEquals("20260411-100000-11111111", items[1].stitchId)
        assertEquals("planar_grid", items[1].mode)

        // 越界文件校验必须失败
        assertTrue(repo.validateContainedImageFile(outsidePng).isFailure)

        // 安全删除单条拼图不影响地形缓存与另一条拼图
        assertTrue(repo.deleteStitchSafely(items[0]).isSuccess)
        assertEquals(1, repo.scanAll().size)
        assertTrue(terrainMeta.isFile)
        assertEquals("""{"island_id":"island_nav_01"}""", terrainMeta.readText(Charsets.UTF_8))
    }

    @Test
    fun galleryBatchExporterSupportsSelectionIncrementalSkipAccountGroupAndCancel() = runBlocking {
        val parent = tempDir("gallery_batch_export")
        val piRoot = File(parent, "pi").apply { mkdirs() }
        val exportDir = File(parent, "out").apply { mkdirs() }

        val bytesA = ByteArray(128) { (it * 3 % 251).toByte() }
        val bytesB = ByteArray(256) { (it * 7 % 251).toByte() }
        createValidStitch(piRoot, "20260412-080000-aaaaaaaa", pngPayload = bytesA)
        createValidStitch(piRoot, "20260412-090000-bbbbbbbb", pngPayload = bytesB)

        val repo = HdStitchGalleryRepository(piRoot = piRoot, zoneId = shanghai)
        val items = repo.scanAll()
        assertEquals(2, items.size)

        // 多选 / 反选 / 清空纯状态逻辑校验
        val allIds = items.map { it.canonicalPath }
        val selectedAll = GallerySelectionHelper.selectAll(allIds)
        assertEquals(2, selectedAll.size)
        val toggled = GallerySelectionHelper.toggleSelection(selectedAll, allIds[0])
        assertEquals(setOf(allIds[1]), toggled)
        val inverted = GallerySelectionHelper.invertSelection(toggled, allIds)
        assertEquals(setOf(allIds[0]), inverted)
        assertTrue(GallerySelectionHelper.clearSelection().isEmpty())

        // 脱敏账号分组目录名严禁暴露 9 位明文 UID
        val subfolder = GalleryBatchExporter.sanitizeAccountSubfolderName(
            accountKey = "acct_0123456789abcdef",
            accountAlias = "MyUID 123456789",
            slotNumber = 2,
        )
        assertFalse(subfolder.contains("123456789"))
        assertTrue(subfolder.contains("acct_01234567"))

        val entries = items.map { GalleryExportEntry.fromHdStitch(it, accountSubfolder = subfolder) }
        val dest = DirectoryExportDestination(exportDir)
        val options = GalleryBatchExportOptions(
            incrementalSkipExisting = true,
            groupByAccountSubfolder = true,
        )

        // 首次导出：两张 PNG 字节完全一致，且 manifest.json 绝不导出到目标目录
        val firstRes = GalleryBatchExporter.exportBatch(
            entries = entries,
            destination = dest,
            validator = repo::validateContainedImageFile,
            options = options,
        )
        assertEquals(2, firstRes.exported)
        assertEquals(0, firstRes.skipped)
        assertEquals(0, firstRes.failed)

        val outSubdir = File(exportDir, subfolder)
        assertTrue(outSubdir.isDirectory)
        assertFalse(File(outSubdir, "manifest.json").exists())
        assertTrue(File(outSubdir, "island_stitch_20260412-080000-aaaaaaaa.png").readBytes().contentEquals(bytesA))
        assertTrue(File(outSubdir, "island_stitch_20260412-090000-bbbbbbbb.png").readBytes().contentEquals(bytesB))

        // 第二次增量导出：全部 2 张命中同名跳过
        val secondRes = GalleryBatchExporter.exportBatch(
            entries = entries,
            destination = dest,
            validator = repo::validateContainedImageFile,
            options = options,
        )
        assertEquals(0, secondRes.exported)
        assertEquals(2, secondRes.skipped)
        assertEquals(0, secondRes.failed)

        // 越界文件在校验阶段即被拦截并计入 failed
        val outside = File(parent, "escape.png").apply { writeBytes(ByteArray(16)) }
        val badRes = GalleryBatchExporter.exportBatch(
            entries = listOf(GalleryExportEntry("bad", outside, "escape.png", "image/png")),
            destination = dest,
            validator = repo::validateContainedImageFile,
        )
        assertEquals(0, badRes.exported)
        assertEquals(1, badRes.failed)

        // 协程取消必须正确传播 CancellationException
        val cancelledJob = Job().apply { cancel() }
        try {
            runBlocking(cancelledJob) {
                GalleryBatchExporter.exportBatch(
                    entries = entries,
                    destination = dest,
                    validator = repo::validateContainedImageFile,
                )
            }
            fail("Expected CancellationException to propagate")
        } catch (_: CancellationException) {
            // expected
        }
    }

    @Test
    fun statsReportExporterBuildsSanitizedJsonAndClearsSingleAccountByHashedKey() {
        val root = tempDir("stats_export_clear")
        val statsRoot = File(root, "stats")
        val legacyFish = File(root, "fishing_stats")
        val legacyHarvest = File(root, "harvest_stats")
        val nowMs = 1_776_000_000_000L

        var currentFishStore = FishingStatsStore(legacyFish, clock = { nowMs }, zoneId = shanghai)
        var currentHarvestStore = HarvestStatsStore(legacyHarvest, clock = { nowMs }, zoneId = shanghai)

        val manager = AccountScopedStats(
            statsRootDir = statsRoot,
            legacyFishingDir = legacyFish,
            legacyHarvestDir = legacyHarvest,
            clock = { nowMs },
            zoneId = shanghai,
            onSwitchAccountDirs = { fDir, hDir, _ ->
                currentFishStore = FishingStatsStore(fDir, clock = { nowMs }, zoneId = shanghai)
                currentHarvestStore = HarvestStatsStore(hDir, clock = { nowMs }, zoneId = shanghai)
            },
        )

        // 模拟两位玩家 9 位 UID 注册分账（明文绝不出现在导出 JSON 或文件名）
        val rawUidA = "100234567"
        val rawUidB = "200876543"
        val keyA = manager.onRawUidDetected(rawUidA)
        assertTrue(AccountScopedStats.isValidAccountKey(keyA))
        manager.renameAccount(keyA, "Alt 100234567")

        val fishRec = FishingSessionRecord(
            sessionId = "s_fish_1",
            dayKey = "2026-04-12",
            mode = "coastal",
            startedAtMs = nowMs - 600_000L,
            updatedAtMs = nowMs,
            endedAtMs = nowMs,
            durationSecs = 600L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 20,
            catches = 16,
            goldRarityCatches = 2,
            purpleRarityCatches = 4,
            normalRarityCatches = 10,
            radiantCatches = 1,
            fishCounts = mapOf("草鱼" to 10, "蓝鳍金枪鱼" to 2, "小丑鱼" to 4),
            radiantFishCounts = mapOf("蓝鳍金枪鱼" to 1),
            runId = "secret_run_id_xyz",
        )
        val fishSnap = FishingStatsAggregator.aggregateSessions(listOf(fishRec))
        val harvestSnap = HarvestLedgerSnapshot(
            updatedAtMs = nowMs,
            sessions = listOf(
                HarvestSessionRecord(
                    sessionId = "s_shore_1",
                    dayKey = "2026-04-12",
                    kind = "shore",
                    startedAtMs = nowMs - 300_000L,
                    updatedAtMs = nowMs,
                    durationSecs = 300L,
                    totalCount = 5,
                    tongsCaught = 5,
                    shellsPicked = 8,
                    coralsPicked = 3,
                    speciesCounts = mapOf("海星" to 5),
                ),
            ),
            unrecognized = listOf(
                UnrecognizedHarvestEntry(rawText = "PRIVATE_CHAT_UID_100234567", count = 1, lastSeenAtMs = nowMs),
            ),
        )

        val report = StatsReportExporter.buildSanitizedReport(
            fishingSnapshot = fishSnap,
            harvestSnapshot = harvestSnap,
            accountKey = keyA,
            accountAlias = "Alt $rawUidA",
            slotNumber = 1,
            scope = StatsExportScope.UNIFIED,
            nowMs = nowMs,
            zoneId = shanghai,
        )
        val json = StatsReportExporter.encodeReportJson(report)
        val fileName = StatsReportExporter.buildExportFileName(StatsExportScope.UNIFIED, keyA, "2026-04-12")

        assertFalse(json.contains(rawUidA))
        assertFalse(json.contains("PRIVATE_CHAT_UID"))
        assertFalse(json.contains("secret_run_id_xyz"))
        assertFalse(fileName.contains(rawUidA))
        assertTrue(fileName.startsWith("petit_stats_unified_acct_"))
        assertEquals(16, report.fishing?.totalCatches)
        assertEquals(8, report.shore?.shellsPicked)
        assertEquals(0, report.insect?.totalCount)

        // 紧贴下划线或字母的 9 位 UID（如 MyUID_123456789 / uid123456789）同样必须彻底脱敏，防止 \b 绕过
        for (trickyAlias in listOf("MyUID_123456789", "uid123456789")) {
            val trickyReport = StatsReportExporter.buildSanitizedReport(
                fishingSnapshot = fishSnap,
                harvestSnapshot = harvestSnap,
                accountKey = keyA,
                accountAlias = trickyAlias,
                slotNumber = 1,
                scope = StatsExportScope.UNIFIED,
                nowMs = nowMs,
                zoneId = shanghai,
            )
            val trickyJson = StatsReportExporter.encodeReportJson(trickyReport)
            assertFalse("Alias '$trickyAlias' leaked raw UID in label", trickyReport.accountLabel.contains("123456789"))
            assertFalse("Alias '$trickyAlias' leaked raw UID in JSON", trickyJson.contains("123456789"))
            assertTrue("Alias '$trickyAlias' should substitute redacted marker", trickyReport.accountLabel.contains("[redacted]"))
        }

        // 注册账号 B，随后通过原始 UID 本地加盐哈希解析定位账号 A 并执行安全清理
        val keyB = manager.onRawUidDetected(rawUidB)
        assertEquals(keyA, StatsReportExporter.resolveRegisteredHashedKeyByRawUid(manager, rawUidA))
        assertNull(StatsReportExporter.resolveRegisteredHashedKeyByRawUid(manager, "12345")) // 非 9 位拒绝

        // 运行中严禁清理当前活跃账号 B
        val blocked = StatsReportExporter.clearAccountByHashedKey(
            manager = manager,
            accountKey = keyB,
            mode = AccountClearMode.CLEAR_STATS_ONLY,
            activeFishingStore = currentFishStore,
            activeHarvestStore = currentHarvestStore,
            isRunActive = { true },
        )
        assertFalse(blocked.ok)
        assertTrue(blocked.blockedByActiveRun)

        // 默认账号严禁被彻底移除
        val defaultRemove = StatsReportExporter.clearAccountByHashedKey(
            manager = manager,
            accountKey = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
            mode = AccountClearMode.REMOVE_ACCOUNT_COMPLETELY,
        )
        assertFalse(defaultRemove.ok)

        // 彻底移除非活跃哈希账号 A 成功，账号 B 保持完好
        val removedA = StatsReportExporter.clearAccountByHashedKey(
            manager = manager,
            accountKey = keyA,
            mode = AccountClearMode.REMOVE_ACCOUNT_COMPLETELY,
        )
        assertTrue(removedA.ok)
        assertNull(StatsReportExporter.resolveRegisteredHashedKeyByRawUid(manager, rawUidA))
        assertEquals(keyB, StatsReportExporter.resolveRegisteredHashedKeyByRawUid(manager, rawUidB))
    }

    @Test
    fun fishHabitatFilterAndHandbookJumpTargetMatchCatalog() {
        val catalog = HarvestCatalog(
            sets = emptyList(),
            species = listOf(
                HarvestSpeciesSpec(id = "fish_sea_1", kind = "fish", name = "蓝鳍金枪鱼", rarity = "gold", habitat = "sea", where = "starsea"),
                HarvestSpeciesSpec(id = "fish_river_1", kind = "fish", name = "草鱼", rarity = "normal", habitat = "river", where = "home"),
                HarvestSpeciesSpec(id = "fish_lake_1", kind = "fish", name = "虹鳟", rarity = "purple", habitat = "highlake", where = "home"),
                HarvestSpeciesSpec(id = "fish_wf_1", kind = "fish", name = "红月雷龙", rarity = "gold", habitat = "waterfall", where = "hexia"),
            ),
        )
        val rows = listOf(
            SpeciesStatItem("蓝鳍金枪鱼", FishRarity.GOLD, count = 3, radiantCount = 1),
            SpeciesStatItem("草鱼", FishRarity.NORMAL, count = 10, radiantCount = 0),
            SpeciesStatItem("虹鳟", FishRarity.PURPLE, count = 4, radiantCount = 1),
            SpeciesStatItem("未知测试鱼", FishRarity.UNKNOWN, count = 2, radiantCount = 0),
        )

        assertEquals(1, FishHabitatFilterEngine.countUnclassified(rows, catalog))

        val seaOnly = FishHabitatFilterEngine.filterSpecies(
            rows,
            FishLocationFilterState(habitat = FishWaterHabitatFilter.SEA),
            catalog,
        )
        assertEquals(listOf("蓝鳍金枪鱼"), seaOnly.map { it.name })

        val homeOnly = FishHabitatFilterEngine.filterSpecies(
            rows,
            FishLocationFilterState(region = FishRegionFilter.HOME),
            catalog,
        )
        assertEquals(listOf("草鱼", "虹鳟"), homeOnly.map { it.name })

        val unclassifiedOnly = FishHabitatFilterEngine.filterSpecies(
            rows,
            FishLocationFilterState(habitat = FishWaterHabitatFilter.UNCLASSIFIED),
            catalog,
        )
        assertEquals(listOf("未知测试鱼"), unclassifiedOnly.map { it.name })

        val summary = FishHabitatFilterEngine.summarizeFilteredRarity(homeOnly)
        assertEquals(14, summary.totalCatches)
        assertEquals(2, summary.speciesCount)
        assertEquals(4, summary.purpleCatches)
        assertEquals(1, summary.radiantCatches)

        val jump = FishHabitatFilterEngine.resolveHandbookTarget("蓝鳍金枪鱼", catalog)
        assertNotNull(jump)
        assertEquals("fish_sea_1", jump?.speciesId)
        assertEquals(HarvestKind.FISH, jump?.kind)
        assertEquals("sea", jump?.habitat)
        assertNull(FishHabitatFilterEngine.resolveHandbookTarget("未知测试鱼", catalog))
    }

    @Test
    fun floatingLiveStatsReducerComputesFishingAndShoreMetricsAndIsolation() {
        val startMs = 1_776_000_000_000L
        val nowMs = startMs + 1_800_000L // 30 minutes = 1800s

        val fishingMetrics = LiveRunMetricsSnapshot(
            runId = "run_fish_01",
            activeTaskName = "PetitCoastalFishing",
            phase = "wait_bite",
            startedAtMs = startMs,
            updatedAtMs = nowMs,
            counters = mapOf(
                "catches" to 45.0,
                "casts" to 50.0,
                "gold_rarity_catches" to 6.0,
                "radiant_catches" to 2.0,
            ),
        )
        val fishCard = reduceLiveStatsCardSnapshot(fishingMetrics, nowMs)
        assertEquals(LiveStatsCardMode.FISHING, fishCard.mode)
        assertTrue(fishCard.isRunning)
        assertEquals(45, fishCard.catches)
        assertEquals(6, fishCard.goldCount)
        assertEquals(2, fishCard.radiantCount)
        assertEquals(90.0, fishCard.catchesPerHour, 0.05)
        assertEquals(90.0, fishCard.castHitRatePct, 0.05)
        assertEquals(1800L, fishCard.elapsedSecs)
        assertEquals("30:00", formatLiveStatsElapsed(fishCard.elapsedSecs))
        assertEquals("1:05:09", formatLiveStatsElapsed(3909L))

        val shoreMetrics = LiveRunMetricsSnapshot(
            runId = "run_shore_01",
            activeTaskName = "PetitCoastalPickup",
            phase = "harvest_session_progress",
            startedAtMs = startMs,
            updatedAtMs = startMs + 600_000L,
            counters = mapOf(
                "tongs_caught" to 12.0,
                "shells_picked" to 18.0,
                "corals_picked" to 6.0,
                "duration_s" to 600.0,
            ),
        )
        val shoreCard = reduceLiveStatsCardSnapshot(shoreMetrics, startMs + 600_000L)
        assertEquals(LiveStatsCardMode.SHORE, shoreCard.mode)
        assertEquals(36, shoreCard.catches)
        assertEquals(18, shoreCard.shellsPicked)
        assertEquals(6, shoreCard.coralsPicked)
        assertEquals(216.0, shoreCard.catchesPerHour, 0.1)

        // 悬浮统计卡默认遵循虚拟屏隔离规则
        assertTrue(FloatingLiveStatsCardController.canShowLiveStatsCard("shizuku", 2))
        assertFalse(FloatingLiveStatsCardController.canShowLiveStatsCard("accessibility", 2))
        assertFalse(FloatingLiveStatsCardController.canShowLiveStatsCard("shizuku", 0))
        assertTrue(FloatingLiveStatsCardController.canShowLiveStatsCard("accessibility", 0, allowPrimaryDisplay = true))
    }
}
