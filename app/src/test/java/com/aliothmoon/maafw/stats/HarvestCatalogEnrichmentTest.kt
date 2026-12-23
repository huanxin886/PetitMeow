package com.aliothmoon.maafw.stats

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class HarvestCatalogEnrichmentTest {

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/harvest_catalog.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    @Test
    fun `app and resource harvest_catalog copies are byte identical without BOM`() {
        val root = locateRepoRoot()
        val appFile = File(root, "app/src/main/assets/data/harvest_catalog.json")
        val resFile = File(root, "resource/resource/data/harvest_catalog.json")
        assertTrue(appFile.isFile)
        assertTrue(resFile.isFile)

        val appBytes = appFile.readBytes()
        val resBytes = resFile.readBytes()
        assertTrue("app and resource harvest_catalog.json must match byte-for-byte", appBytes.contentEquals(resBytes))
        assertFalse(
            "harvest_catalog.json must be UTF-8 without BOM",
            appBytes.size >= 3 && appBytes[0] == 0xEF.toByte() && appBytes[1] == 0xBB.toByte() && appBytes[2] == 0xBF.toByte(),
        )
    }

    @Test
    fun `all 139 fish have valid size ranges, descriptions, and highlights are parsed`() {
        val root = locateRepoRoot()
        val catalog = HarvestCatalog.fromFile(File(root, "app/src/main/assets/data/harvest_catalog.json"))
        assertEquals(317, catalog.species.size)

        val fish = catalog.speciesByKind(HarvestKind.FISH)
        assertEquals(139, fish.size)

        for (sp in fish) {
            assertNotNull("Fish ${sp.name} missing sizeMinCm", sp.sizeMinCm)
            assertNotNull("Fish ${sp.name} missing sizeMaxCm", sp.sizeMaxCm)
            assertTrue("Fish ${sp.name} sizeMinCm must be > 0", sp.sizeMinCm!! > 0.0)
            assertTrue("Fish ${sp.name} sizeMaxCm must be >= sizeMinCm", sp.sizeMaxCm!! >= sp.sizeMinCm!!)
            assertTrue("Fish ${sp.name} missing zh-CN description", sp.description.isNotBlank())
            assertTrue("Fish ${sp.name} missing zh-TW description", sp.descriptionTw.isNotBlank())
            assertTrue("Fish ${sp.name} missing en description", sp.descriptionEn.isNotBlank())
        }

        // 验证小数体长鱼种（玫瑰鿕 1.5~2.5 cm）精确保留浮点值
        val roseDanio = catalog.findByNameOrAlias("玫瑰鿕")
        assertNotNull(roseDanio)
        assertEquals(1.5, roseDanio!!.sizeMinCm!!, 1e-6)
        assertEquals(2.5, roseDanio.sizeMaxCm!!, 1e-6)
        assertEquals(roseDanio.descriptionEn, roseDanio.localizedDescription("en-US"))
        assertEquals(roseDanio.descriptionTw, roseDanio.localizedDescription("zh-TW"))

        // 验证 highlights 特殊提示正确解析
        val highlighted = catalog.species.filter { it.highlights.isNotEmpty() }
        assertTrue("Expected highlighted species in catalog", highlighted.size >= 18)

        val obscurePuffer = catalog.findByNameOrAlias("暗纹东方鲀")
        assertNotNull(obscurePuffer)
        assertTrue(obscurePuffer!!.highlights.contains("有毒"))

        val targetPuffer = catalog.findByNameOrAlias("斑腰单孔鲀")
        assertNotNull(targetPuffer)
        assertTrue(targetPuffer!!.highlights.contains("可能有毒"))
    }

    @Test
    fun `lookup supports simplified, traditional, english, id, and aliases while preserving legacy schema defaults`() {
        val root = locateRepoRoot()
        val catalog = HarvestCatalog.fromFile(File(root, "app/src/main/assets/data/harvest_catalog.json"))

        // 简体 / 繁体 / 英文 / ID 均能准确命中同一鱼种
        val expected = catalog.byId["41001"]
        assertNotNull(expected)
        assertEquals(expected, catalog.findByNameOrAlias("41001"))
        assertEquals(expected, catalog.findByNameOrAlias("三色锦鲤"))
        assertEquals(expected, catalog.findByNameOrAlias("三色錦鯉"))
        assertEquals(expected, catalog.findByNameOrAlias("Calico Koi"))
        assertEquals(expected, catalog.findByNameOrAlias("calico koi"))
        assertEquals(expected, catalog.match("Calico Koi").species)
        assertEquals(expected, catalog.match("三色錦鯉").species)

        // 向后兼容：缺少 6 个新增可选字段的旧 JSON 仍可安全解析并使用默认值
        val legacyJson = """
            {
              "schema_version": 1,
              "total_species": 1,
              "total_sets": 0,
              "sets": [],
              "species": [
                {
                  "id": "99999",
                  "kind": "fish",
                  "name": "旧版测试鱼"
                }
              ]
            }
        """.trimIndent()
        val legacyCatalog = HarvestCatalog.fromJson(legacyJson)
        val legacyFish = legacyCatalog.byId["99999"]
        assertNotNull(legacyFish)
        assertNull(legacyFish!!.sizeMinCm)
        assertNull(legacyFish.sizeMaxCm)
        assertEquals("", legacyFish.description)
        assertEquals("", legacyFish.descriptionTw)
        assertEquals("", legacyFish.descriptionEn)
        assertTrue(legacyFish.highlights.isEmpty())
    }
}
