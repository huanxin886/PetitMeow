package com.aliothmoon.maafw.map

import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 包 3（P1-12 / P1-13）岛屿地图仓库完整性与 Fail-Closed 回归测试：
 * - P1-12 (V27a): FILE_GENERATION 纳入 BASE_MAP_FILES，全量换图自动清理旧 generation.json 且禁止脱离 pano_meta.json 单独导入；
 * - P1-13 (V27c): saveOverrides 在主备双损或存在 .corrupt.* 隔离证物时立即抛 OverridesCorruptedWriteProtectedException 拒绝覆写。
 */
class IslandMapIntegrityAuditRegressionTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun buildGridBin(magic: String, version: Int, w: Int, h: Int): ByteArray {
        val payload = ByteArray(w * h) { (it % 4).toByte() }
        val buf = ByteBuffer.allocate(24 + payload.size).order(ByteOrder.LITTLE_ENDIAN)
        buf.put(magic.toByteArray(Charsets.US_ASCII))
        buf.putShort(version.toShort())
        buf.putShort(0)
        buf.putInt(w)
        buf.putInt(h)
        buf.putFloat(32f)
        buf.putInt(payload.size)
        buf.put(payload)
        return buf.array()
    }

    private fun buildZip(entries: Map<String, ByteArray>): ByteArray {
        val baos = ByteArrayOutputStream()
        ZipOutputStream(baos).use { zos ->
            for ((name, bytes) in entries) {
                zos.putNextEntry(ZipEntry(name))
                zos.write(bytes)
                zos.closeEntry()
            }
        }
        return baos.toByteArray()
    }

    @Test
    fun p1_12_fullMapReplaceRemovesStaleGenerationJson_andRejectsGenerationWithoutPanoMeta() {
        val piRoot = tempFolder.newFolder("pi_p12_gen")
        val repo = IslandMapRepository(piRoot)
        val id = "isle_replace_gen"
        val dir = File(IslandMapRepository.islandsRoot(piRoot), id).apply { mkdirs() }

        // 1. 既有旧代次岛屿包含 pano_meta.json + grid.bin + 指向旧代次摘要的 generation.json
        val oldMeta = File(dir, IslandMapRepository.FILE_PANO_META).apply {
            writeText("""{"island_id":"$id","tile_size_px":32,"grid_w":4,"grid_h":3,"pano_w":128,"pano_h":96}""", Charsets.UTF_8)
        }
        val oldGrid = File(dir, IslandMapRepository.FILE_GRID_BIN).apply {
            writeBytes(buildGridBin("PMGD", 1, 4, 3))
        }
        val (oldMetaSz, oldMetaHash) = IslandGenerationValidator.computeFileFnv1a64Hex(oldMeta)
        val (oldGridSz, oldGridHash) = IslandGenerationValidator.computeFileFnv1a64Hex(oldGrid)
        val genFile = File(dir, IslandMapRepository.FILE_GENERATION)
        AtomicFileStore.writeTextAtomicOrThrow(
            genFile,
            """
            {
              "schema_version": 1,
              "island_id": "$id",
              "generation_id": "gen_old",
              "terrain_only": true,
              "files": [
                {"name": "pano_meta.json", "size": $oldMetaSz, "fnv1a64": "$oldMetaHash", "required": true},
                {"name": "grid.bin", "size": $oldGridSz, "fnv1a64": "$oldGridHash", "required": true}
              ]
            }
            """.trimIndent(),
            maintainBackup = true,
        )
        assertTrue(repo.verifyIslandCache(id).valid)

        // 2. 全量导入不含 generation.json 的新地图包（尺寸改为 6x5）：旧 generation.json 及其 .bak 必须被清理
        val newZip = buildZip(
            mapOf(
                "$id/${IslandMapRepository.FILE_PANO_META}" to
                    """{"island_id":"$id","tile_size_px":32,"grid_w":6,"grid_h":5,"pano_w":192,"pano_h":160}""".toByteArray(Charsets.UTF_8),
                "$id/${IslandMapRepository.FILE_GRID_BIN}" to buildGridBin("PMGD", 1, 6, 5),
            ),
        )
        repo.importIslandZip(ByteArrayInputStream(newZip), targetIslandIdOverride = id)

        assertFalse("Stale generation.json must be removed on full map replace", genFile.exists())
        assertFalse("Stale generation.json.bak must also be removed", AtomicFileStore.backupFileFor(genFile).exists())
        assertTrue("Cache must remain valid after full map replace", repo.verifyIslandCache(id).valid)
        assertNotNull(repo.loadIslandBundle(id))

        // 3. 脱离 pano_meta.json 单独导入 generation.json 必须被拒绝
        val orphanGenZip = buildZip(
            mapOf(
                "$id/${IslandMapRepository.FILE_GENERATION}" to
                    """{"schema_version":1,"island_id":"$id","generation_id":"g2","files":[]}""".toByteArray(Charsets.UTF_8),
            ),
        )
        try {
            repo.importIslandZip(ByteArrayInputStream(orphanGenZip), targetIslandIdOverride = id)
            fail("Expected IOException when importing generation.json without pano_meta.json")
        } catch (e: IOException) {
            assertTrue(e.message.orEmpty().contains(IslandMapRepository.FILE_PANO_META))
        }
    }

    @Test
    fun p1_13_saveOverridesRejectsDualCorruptionAndExistingQuarantineArtifacts() {
        val piRoot = tempFolder.newFolder("pi_p13_overrides")
        val repo = IslandMapRepository(piRoot)
        val id = "isle_corrupt_ov"
        val dir = File(IslandMapRepository.islandsRoot(piRoot), id).apply { mkdirs() }
        val target = File(dir, IslandMapRepository.FILE_USER_OVERRIDES)
        val bak = AtomicFileStore.backupFileFor(target)

        // 1. 主备双损直接调用 saveOverrides：必须抛 OverridesCorruptedWriteProtectedException，绝不覆写空对象
        target.writeText("{broken-primary-overrides", Charsets.UTF_8)
        bak.writeText("{broken-bak-overrides", Charsets.UTF_8)
        try {
            repo.saveOverrides(id, UserMapOverrides(islandId = id, revision = 0L))
            fail("Expected OverridesCorruptedWriteProtectedException on dual-corrupted user_overrides.json")
        } catch (e: OverridesCorruptedWriteProtectedException) {
            assertEquals(id, e.islandId)
            assertTrue(e.quarantinePaths.isNotEmpty())
        }
        assertFalse("Primary user_overrides.json must NOT be silently recreated after corruption", target.exists())
        assertFalse("Corrupt .bak must be quarantined", bak.exists())

        // 2. 紧接着再次 saveOverrides / updateOverridesOptimistically：
        // 虽然主备已被移走为 .corrupt.*，仍必须检测到隔离证物并拒绝清空覆盖！
        try {
            repo.saveOverrides(id, UserMapOverrides(islandId = id, revision = 0L, excludedIds = listOf("tree_1")))
            fail("Expected OverridesCorruptedWriteProtectedException while .corrupt.* artifacts exist")
        } catch (e: OverridesCorruptedWriteProtectedException) {
            assertEquals(id, e.islandId)
            assertTrue(e.quarantinePaths.any { it.contains(".corrupt.") })
        }
        assertFalse(target.exists())

        try {
            repo.updateOverridesOptimistically(
                islandId = id,
                expectedRevision = 0L,
                optimisticSnapshot = UserMapOverrides(islandId = id, revision = 0L),
            ) { it }
            fail("Expected updateOverridesOptimistically to propagate OverridesCorruptedWriteProtectedException")
        } catch (_: OverridesCorruptedWriteProtectedException) {
            // expected
        }
        assertFalse(target.exists())

        // 3. 验证先调只读 loadOverrides() 隔离后再调 saveOverrides() 同样受写保护
        val id2 = "isle_load_then_save"
        val dir2 = File(IslandMapRepository.islandsRoot(piRoot), id2).apply { mkdirs() }
        val target2 = File(dir2, IslandMapRepository.FILE_USER_OVERRIDES)
        val bak2 = AtomicFileStore.backupFileFor(target2)
        target2.writeText("{bad-1", Charsets.UTF_8)
        bak2.writeText("{bad-2", Charsets.UTF_8)

        val fallback = repo.loadOverrides(id2)
        assertEquals(0L, fallback.revision)
        try {
            repo.saveOverrides(id2, fallback)
            fail("Expected saveOverrides after loadOverrides quarantine to fail closed")
        } catch (e: OverridesCorruptedWriteProtectedException) {
            assertEquals(id2, e.islandId)
        }
        assertFalse(target2.exists())

        // 4. 显式归档隔离证物至 corrupt_archive/ 后，证物被保留且写保护安全解除、可重新保存
        val archived = repo.archiveCorruptOverrides(id2)
        assertTrue(archived.isNotEmpty())
        assertTrue(archived.all { it.isFile && it.parentFile?.name == "corrupt_archive" })
        val rebuilt = repo.saveOverrides(id2, UserMapOverrides(islandId = id2, revision = 0L, excludedIds = listOf("tree_9")))
        assertEquals(1L, rebuilt.revision)
        assertTrue(target2.isFile)
    }

    private fun buildTerrainZonesBin(w: Int, h: Int, gxMin: Int = 320, gzMin: Int = 128): ByteArray {
        val payload = ByteArray(w * h * 3)
        val buf = ByteBuffer.allocate(24 + payload.size).order(ByteOrder.LITTLE_ENDIAN)
        buf.put("PMTZ".toByteArray(Charsets.US_ASCII))
        buf.putShort(1)
        buf.putShort(0) // uncompressed
        buf.putInt(w)
        buf.putInt(h)
        buf.putShort(gxMin.toShort())
        buf.putShort(gzMin.toShort())
        buf.putInt(payload.size)
        buf.put(payload)
        return buf.array()
    }

    @Test
    fun terrainZonesBinWhitelistCleanupAndOptionalGenerationManifestCompat() {
        val piRoot = tempFolder.newFolder("pi_terrain_zones")
        val repo = IslandMapRepository(piRoot)
        val id = "isle_tz_01"
        val dir = File(IslandMapRepository.islandsRoot(piRoot), id).apply { mkdirs() }

        assertTrue(IslandMapRepository.FILE_TERRAIN_ZONES_BIN in IslandMapRepository.ALLOWED_ISLAND_FILES)

        // 1. 导入带 terrain_zones.bin 与 generation.json(required=false) 的完整岛屿包
        val metaBytes =
            """{"island_id":"$id","tile_size_px":32,"grid_w":8,"grid_h":6,"pano_w":256,"pano_h":192}""".toByteArray(Charsets.UTF_8)
        val gridBytes = buildGridBin("PMGD", 1, 8, 6)
        val tzBytes = buildTerrainZonesBin(8, 6, gxMin = 304, gzMin = 112)
        val metaHash = IslandGenerationValidator.computeFnv1a64Hex(metaBytes)
        val gridHash = IslandGenerationValidator.computeFnv1a64Hex(gridBytes)
        val tzHash = IslandGenerationValidator.computeFnv1a64Hex(tzBytes)
        val genBytes =
            """
            {
              "schema_version": 1,
              "island_id": "$id",
              "generation_id": "gen_tz_1",
              "terrain_only": true,
              "files": [
                {"name": "pano_meta.json", "size": ${metaBytes.size}, "fnv1a64": "$metaHash", "required": true},
                {"name": "grid.bin", "size": ${gridBytes.size}, "fnv1a64": "$gridHash", "required": true},
                {"name": "terrain_zones.bin", "size": ${tzBytes.size}, "fnv1a64": "$tzHash", "required": false}
              ]
            }
            """.trimIndent().toByteArray(Charsets.UTF_8)

        val zipWithTz = buildZip(
            mapOf(
                "$id/${IslandMapRepository.FILE_PANO_META}" to metaBytes,
                "$id/${IslandMapRepository.FILE_GRID_BIN}" to gridBytes,
                "$id/${IslandMapRepository.FILE_TERRAIN_ZONES_BIN}" to tzBytes,
                "$id/${IslandMapRepository.FILE_GENERATION}" to genBytes,
            ),
        )
        val imported = repo.importIslandZip(ByteArrayInputStream(zipWithTz), targetIslandIdOverride = id)
        assertTrue(IslandMapRepository.FILE_TERRAIN_ZONES_BIN in imported.importedFiles)
        val tzFile = File(dir, IslandMapRepository.FILE_TERRAIN_ZONES_BIN)
        assertTrue(tzFile.isFile)
        assertTrue(repo.verifyIslandCache(id).valid)

        // 2. 删除 optional (required=false) terrain_zones.bin 后 generation.json 仍保持校验通过
        assertTrue(tzFile.delete())
        assertTrue(repo.verifyIslandCache(id).valid)

        // 3. 恢复 terrain_zones.bin 后再全量换图（不含 terrain_zones.bin），旧侧车必须自动清理
        tzFile.writeBytes(tzBytes)
        val replaceZip = buildZip(
            mapOf(
                "$id/${IslandMapRepository.FILE_PANO_META}" to
                    """{"island_id":"$id","tile_size_px":32,"grid_w":10,"grid_h":8,"pano_w":320,"pano_h":256}""".toByteArray(Charsets.UTF_8),
                "$id/${IslandMapRepository.FILE_GRID_BIN}" to buildGridBin("PMGD", 1, 10, 8),
            ),
        )
        repo.importIslandZip(ByteArrayInputStream(replaceZip), targetIslandIdOverride = id)
        assertFalse("Stale terrain_zones.bin must be removed on full map replace", tzFile.exists())

        // 4. 脱离 pano_meta.json 单独导入 terrain_zones.bin 必须被拒绝
        val orphanTzZip = buildZip(
            mapOf("$id/${IslandMapRepository.FILE_TERRAIN_ZONES_BIN}" to tzBytes),
        )
        try {
            repo.importIslandZip(ByteArrayInputStream(orphanTzZip), targetIslandIdOverride = id)
            fail("Expected IOException when importing terrain_zones.bin without pano_meta.json")
        } catch (e: IOException) {
            assertTrue(e.message.orEmpty().contains(IslandMapRepository.FILE_PANO_META))
        }
    }
}
