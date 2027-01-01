package com.aliothmoon.maafw.living

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.stats.HarvestCatalog
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import java.io.File
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class StarAnchorAndDreamcrownTest {

    private fun readAsset(name: String): String =
        TestSources.resolve("src/main/assets/data/$name").readText(StandardCharsets.UTF_8)

    private fun loadStarsea(): StarseaCatalog = StarseaCatalog.parse(readAsset("starsea.json"))

    private fun loadHarvest(): HarvestCatalog = HarvestCatalog.fromJson(readAsset("harvest_catalog.json"))

    private fun withTempDir(block: (File) -> Unit) {
        val dir = Files.createTempDirectory("starsea-progress-test").toFile()
        try {
            block(dir)
        } finally {
            dir.deleteRecursively()
        }
    }

    // ---- DreamcrownGuide ----

    @Test
    fun dreamcrownGuideProvidesAllFiveNotesAcrossLocalesAndQuickFacts() {
        for (locale in listOf("zh-CN", "zh-TW", "zh-HK", "en", "fr-FR")) {
            val notes = DreamcrownGuide.notes(locale)
            assertEquals(DreamcrownGuide.SHOWN_IDS, notes.map { it.id })
            assertTrue(notes.all { it.title.isNotBlank() && it.body.isNotBlank() })

            val fact = DreamcrownGuide.quickFact(locale)
            assertEquals(4, fact.baseKingRatePct)
            assertEquals(8, fact.fertilizedKingRatePct)
            assertEquals(6, fact.requiredPlantingLevel)
            assertEquals(3, fact.requiredTilledPlots)
            assertEquals(4, fact.occupiedGridTiles)
            assertEquals(4, fact.plantableRoadsToAvoid.size)
        }

        // zh-CN / zh-TW / en 差异化校验
        assertTrue(DreamcrownGuide.noteById(DreamcrownGuide.ID_COMMUNITY_DREAMCROWN, "zh-CN")!!.body.contains("庭院碎石路"))
        assertTrue(DreamcrownGuide.noteById(DreamcrownGuide.ID_COMMUNITY_DREAMCROWN, "zh-TW")!!.body.contains("公園石板路"))
        assertTrue(DreamcrownGuide.noteById(DreamcrownGuide.ID_COMMUNITY_DREAMCROWN, "en")!!.body.contains("Courtyard Gravel"))
        assertEquals(DreamcrownGuide.notes("en"), DreamcrownGuide.notes("de-DE"))

        // 关键词搜索与可注入自定义匹配器（为合并后接入 PinyinSearch 预留）
        val shovelHits = DreamcrownGuide.searchNotes("铲子", "zh-CN")
        assertEquals(listOf(DreamcrownGuide.ID_COMMUNITY_DIG), shovelHits.map { it.id })

        val customHits = DreamcrownGuide.searchNotes(
            query = "mhgw",
            languageTag = "zh-CN",
            textMatcher = { text, q -> q == "mhgw" && text.contains("梦幻果王") },
        )
        assertEquals(listOf(DreamcrownGuide.ID_COMMUNITY_DREAMCROWN), customHits.map { it.id })
    }

    // ---- StarAnchorPlanner (#1874) ----

    @Test
    fun starAnchorCatalogCoversAllSevenCategoriesAndMatchesVariantsAndCustomMatcher() {
        val starsea = loadStarsea()
        val harvest = loadHarvest()

        val targets = StarAnchorPlanner.buildTargetCatalog(
            starsea = starsea,
            harvestCatalog = harvest,
            languageTag = "zh-CN",
            collectedCreatureIds = emptySet(),
            openedChestIsletIds = emptySet(),
        )
        val byCat = targets.groupBy { it.category }

        assertEquals(7, byCat[StarAnchorTargetCategory.FLOWER_FAMILY]?.size)
        assertEquals(17, byCat[StarAnchorTargetCategory.SPECIALTY]?.size) // 10 植物 + 4 矿石 + 3 基础作物
        assertEquals(30, byCat[StarAnchorTargetCategory.INSECT]?.size)
        assertEquals(31, byCat[StarAnchorTargetCategory.SHORE]?.size) // 常驻/季节星屿共 31 种海鲜（邂逅岛 42015 不在默认星锚目标内）
        assertEquals(31, byCat[StarAnchorTargetCategory.RIVER_FISH]?.size)
        assertEquals(30, byCat[StarAnchorTargetCategory.SEA_FISH]?.size)
        assertEquals(32, byCat[StarAnchorTargetCategory.CHEST_CARD]?.size)

        // 输入花色变体名也能找到对应花卉家族
        val dahliaMatches = StarAnchorPlanner.filterTargets(targets, query = "黄小丽花", uncollectedOnly = true)
        assertTrue(dahliaMatches.any { it.key == StarAnchorPlanner.flowerTargetKey(FlowerFamilyId.DAHLIA) })

        // 输入作物变体名也能找到对应基础作物
        val garlicMatches = StarAnchorPlanner.filterTargets(targets, query = "奇异大蒜", uncollectedOnly = true)
        assertEquals(listOf(StarAnchorPlanner.cropSpecialtyTargetKey("garlic")), garlicMatches.map { it.key })

        // 输入创想卡名命中对应创想卡目标
        val swingMatches = StarAnchorPlanner.filterTargets(targets, query = "拾穗黄昏秋千", uncollectedOnly = true)
        assertEquals(listOf(StarAnchorPlanner.chestCardTargetKey("heartsea")), swingMatches.map { it.key })

        // 自定义匹配器（模拟拼音首字母 ssjl -> 三色锦鲤）
        val pinyinMatches = StarAnchorPlanner.filterTargets(
            targets = targets,
            query = "ssjl",
            uncollectedOnly = true,
            textMatcher = { text, q -> q == "ssjl" && text == "三色锦鲤" },
        )
        assertEquals(
            listOf(StarAnchorPlanner.creatureTargetKey(StarAnchorTargetCategory.RIVER_FISH, 41001)),
            pinyinMatches.map { it.key },
        )
    }

    @Test
    fun starAnchorUncollectedFilterHidesCollectedCreaturesAndCardsButKeepsFlowersAndSpecialties() {
        val starsea = loadStarsea()
        val harvest = loadHarvest()

        val targets = StarAnchorPlanner.buildTargetCatalog(
            starsea = starsea,
            harvestCatalog = harvest,
            collectedCreatureIds = setOf("41001"),
            openedChestIsletIds = setOf("heartsea"),
        )

        val uncollected = StarAnchorPlanner.filterTargets(targets, uncollectedOnly = true)
        val koiKey = StarAnchorPlanner.creatureTargetKey(StarAnchorTargetCategory.RIVER_FISH, 41001)
        val heartseaCardKey = StarAnchorPlanner.chestCardTargetKey("heartsea")
        val dahliaKey = StarAnchorPlanner.flowerTargetKey(FlowerFamilyId.DAHLIA)
        val garlicKey = StarAnchorPlanner.cropSpecialtyTargetKey("garlic")

        assertFalse("collected creature should be hidden when uncollectedOnly=true", uncollected.any { it.key == koiKey })
        assertFalse("opened chest card should be hidden when uncollectedOnly=true", uncollected.any { it.key == heartseaCardKey })
        assertTrue("flowers are repeatable and must stay visible", uncollected.any { it.key == dahliaKey })
        assertTrue("specialties are repeatable and must stay visible", uncollected.any { it.key == garlicKey })

        // 关闭仅看未收集时全部恢复可见
        val all = StarAnchorPlanner.filterTargets(targets, uncollectedOnly = false)
        assertTrue(all.any { it.key == koiKey })
        assertTrue(all.any { it.key == heartseaCardKey })
    }

    @Test
    fun starAnchorRanksMultiMatchFirstAndComputesMissingSplitAndNullRecordSafety() {
        val starsea = loadStarsea()
        val harvest = loadHarvest()
        val koiKey = StarAnchorPlanner.creatureTargetKey(StarAnchorTargetCategory.RIVER_FISH, 41001)
        val clownfishKey = StarAnchorPlanner.creatureTargetKey(StarAnchorTargetCategory.SEA_FISH, 41287)
        val selected = setOf(koiKey, clownfishKey)

        // 1. 空白账号：三色锦鲤 + 小丑鱼匹配 9 座星屿，水车屿双命中排第一且显示「缺 2+17 种」
        val blankPlan = StarAnchorPlanner.recommendIslets(
            starsea = starsea,
            selectedTargetKeys = selected,
            harvestCatalog = harvest,
            collectedCreatureIds = emptySet(),
            openedChestIsletIds = emptySet(),
        )
        assertEquals(9, blankPlan.recommendations.size)
        val top = blankPlan.recommendations.first()
        assertEquals("braided-streams", top.islet.id)
        assertEquals(2, top.matchedTargets.size)
        assertEquals(2, top.missingPinnedCreatureCount)
        assertEquals(17, top.missingExtraCreatureCount)
        assertEquals(19, top.totalMissingCreatureCount)
        assertEquals(2, top.pinnedCreatures.size)
        assertEquals(17, top.extraMissingCreatures.size)

        // 相同命中组合共用分组标题，双目标组排在单目标组之前
        assertTrue(blankPlan.comboGroups.size >= 2)
        assertEquals(2, blankPlan.comboGroups.first().matchedTargets.size)
        assertEquals(listOf("braided-streams"), blankPlan.comboGroups.first().recommendations.map { it.islet.id })

        // 2. 已收集三色锦鲤后，水车屿置顶缺 1 + 顺带缺 17 = 共缺 18 种
        val collectedKoiPlan = StarAnchorPlanner.recommendIslets(
            starsea = starsea,
            selectedTargetKeys = selected,
            harvestCatalog = harvest,
            collectedCreatureIds = setOf("41001"),
            openedChestIsletIds = emptySet(),
        )
        val topAfterKoi = collectedKoiPlan.recommendations.first { it.islet.id == "braided-streams" }
        assertEquals(1, topAfterKoi.missingPinnedCreatureCount)
        assertEquals(17, topAfterKoi.missingExtraCreatureCount)
        assertEquals(18, topAfterKoi.totalMissingCreatureCount)

        // 3. 图鉴记录不可用（null）时仍能搜到水车屿，但缺口计数为 null，不虚报缺口
        val unknownProgressPlan = StarAnchorPlanner.recommendIslets(
            starsea = starsea,
            selectedTargetKeys = selected,
            harvestCatalog = harvest,
            collectedCreatureIds = null,
            openedChestIsletIds = null,
        )
        val topUnknown = unknownProgressPlan.recommendations.first()
        assertEquals("braided-streams", topUnknown.islet.id)
        assertNull(topUnknown.missingPinnedCreatureCount)
        assertNull(topUnknown.missingExtraCreatureCount)
        assertNull(topUnknown.totalMissingCreatureCount)
        assertNull(topUnknown.chestOpened)
    }

    // ---- StarseaProgressStore ----

    @Test
    fun starseaProgressStoreIsolatesAccountsKeepsVisitedAndChestIndependentAndFailsClosed() {
        withTempDir { dir ->
            val store = StarseaProgressStore(dir)
            val acc1 = "CN:500000001"
            val acc2 = "acct_0123456789abcdef"

            // 文件路径严禁泄露明文 UID
            val acc1File = store.fileForAccount(acc1)
            assertFalse(acc1File.path.contains("500000001"))

            // 到访与开箱互相独立
            assertTrue(store.toggleVisited(acc1, "heartsea").writeResult.ok)
            assertTrue(store.isVisited(acc1, "heartsea"))
            assertFalse(store.isChestOpened(acc1, "heartsea"))

            assertTrue(store.toggleChestOpened(acc1, "heartsea").writeResult.ok)
            assertTrue(store.isChestOpened(acc1, "heartsea"))
            assertTrue(store.toggleVisited(acc1, "heartsea").writeResult.ok)
            assertFalse(store.isVisited(acc1, "heartsea"))
            assertTrue(store.isChestOpened(acc1, "heartsea"))

            // 批量标记到访与跨账号隔离
            assertTrue(store.batchSetVisited(acc2, listOf("lakeheart", "nightmoor"), true).writeResult.ok)
            assertEquals(setOf("lakeheart", "nightmoor"), store.load(acc2).visitedIsletIds)
            assertTrue(store.load(acc1).visitedIsletIds.isEmpty())

            // 重启重载后完整恢复
            val reloaded = StarseaProgressStore(dir)
            assertEquals(setOf("heartsea"), reloaded.load(acc1).openedChestIsletIds)
            assertEquals(setOf("lakeheart", "nightmoor"), reloaded.load(acc2).visitedIsletIds)

            // 主备双损坏 fail-closed 写保护 + clearAndUnblock 解除
            val corruptAcc = "CN:500000099"
            val primary = reloaded.fileForAccount(corruptAcc)
            primary.parentFile?.mkdirs()
            val backup = AtomicFileStore.backupFileFor(primary)
            primary.writeText("{corrupt", StandardCharsets.UTF_8)
            backup.writeText("{corrupt bak", StandardCharsets.UTF_8)

            assertTrue(reloaded.load(corruptAcc).visitedIsletIds.isEmpty())
            assertTrue(reloaded.isPersistBlocked(corruptAcc))
            val blocked = reloaded.setVisited(corruptAcc, "heartsea", true)
            assertFalse(blocked.writeResult.ok)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, blocked.writeResult.errorCode)

            assertTrue(reloaded.clearAndUnblock(corruptAcc).ok)
            assertFalse(reloaded.isPersistBlocked(corruptAcc))
            assertTrue(reloaded.setVisited(corruptAcc, "heartsea", true).writeResult.ok)
            assertTrue(reloaded.isVisited(corruptAcc, "heartsea"))
        }
    }
}
