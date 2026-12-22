package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** 317 种生物图鉴收集进度、#748 游戏图鉴顺序/筛选保序、手动/批量勾选与断点续传单测。 */
class AlbumProgressStoreTest {

    private fun loadRepoCatalog(): HarvestCatalog {
        val candidates = listOf(
            File("src/main/assets/data/harvest_catalog.json"),
            File("app/src/main/assets/data/harvest_catalog.json"),
            File("../app/src/main/assets/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found")
        return HarvestCatalog.fromFile(file)
    }

    private fun tempDir(): File =
        Files.createTempDirectory("album_progress_test_").toFile().apply { deleteOnExit() }

    @Test
    fun handbookOrder_matchesUpstream748TwentySevenSetsAnd317Slots() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val groups = store.buildHandbookGroups()

        assertEquals(27, groups.size)
        assertEquals(317, groups.sumOf { it.totalInSet })

        // 大类顺序严格为：水生(fish, 11套) -> 陆地(insect, 9套) -> 海岸(shore, 7套)
        val expectedFish = listOf("94026", "94027", "94007", "94004", "94009", "94003", "94001", "94005", "94006", "94010", "94011")
        val expectedInsect = listOf("94028", "94022", "94024", "94023", "94020", "94018", "94019", "94021", "94025")
        val expectedShore = listOf("94029", "94016", "94014", "94012", "94013", "94015", "94017")
        val expectedOrder = expectedFish + expectedInsect + expectedShore
        assertEquals(expectedOrder, groups.map { it.set.id })

        // 每套槽位均为连续 1..N 编号
        for (group in groups) {
            assertEquals((1..group.totalInSet).toList(), group.visibleSlots.map { it.slotNumber })
        }
    }

    @Test
    fun filterPreservesOriginalSlotNumberAndFullGroupProgress() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val firstGroup = store.buildHandbookGroups().first()
        assertTrue(firstGroup.totalInSet >= 3)

        // 仅勾选第 3 个槽位
        val thirdSlot = firstGroup.visibleSlots[2]
        assertTrue(store.toggleCollected(thirdSlot.species.id))

        // 筛选「已收集」后，槽位编号仍为 #3，分组进度仍为 1 / totalInSet（绝不变成 1/1）
        val filteredCollected = store.buildHandbookGroups(
            kindFilter = firstGroup.kind,
            collectionFilter = AlbumCollectionFilter.COLLECTED,
        )
        assertEquals(1, filteredCollected.size)
        val g = filteredCollected.first()
        assertEquals(firstGroup.totalInSet, g.totalInSet)
        assertEquals(1, g.collectedInSet)
        assertEquals(1, g.visibleSlots.size)
        assertEquals(3, g.visibleSlots.first().slotNumber)
        assertEquals(thirdSlot.species.id, g.visibleSlots.first().species.id)

        // 筛选「未收集」后，第 3 个槽位被隐藏，原第 4 个槽位仍保留 #4（若存在）
        val filteredUncollected = store.buildHandbookGroups(
            kindFilter = firstGroup.kind,
            collectionFilter = AlbumCollectionFilter.UNCOLLECTED,
        ).first { it.set.id == firstGroup.set.id }
        assertEquals(firstGroup.totalInSet, filteredUncollected.totalInSet)
        assertEquals(1, filteredUncollected.collectedInSet)
        assertFalse(filteredUncollected.visibleSlots.any { it.slotNumber == 3 })
    }

    @Test
    fun manualBatchAndSyncNamesWithFuzzyMatchAndCheckpointResume() {
        val catalog = loadRepoCatalog()
        val dir = tempDir()
        val store = AlbumProgressStore(dir, catalog)

        // 1. 按套批量标记与取消
        val targetSetId = "94026"
        val setSize = catalog.species.count { it.set == targetSetId }
        assertEquals(setSize, store.markSetCollected(targetSetId, true))
        assertEquals(setSize, store.state.value.collectedCount)
        assertEquals(setSize, store.markSetCollected(targetSetId, false))
        assertEquals(0, store.state.value.collectedCount)

        // 2. 通过 Metric 上报同步进度断点（含精准名 + 繁体名 + 1 字编辑距离 OCR 错字）
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_PROGRESS,
                extras = mapOf(
                    "category" to "fish",
                    "page" to "2",
                    "names" to "红纹刺鳅|蘭花螳螂|未知神秘生物XYZ",
                ),
            ),
        )
        assertNotNull(store.state.value.checkpoint)
        assertEquals("fish", store.state.value.checkpoint?.category)
        assertEquals(2, store.state.value.checkpoint?.pageIndex)
        assertEquals(2, store.state.value.collectedCount)

        // 3. 重启重载后断点与收集态完整保留
        val reloaded = AlbumProgressStore(dir, catalog)
        assertEquals(2, reloaded.state.value.collectedCount)
        assertEquals(2, reloaded.state.value.checkpoint?.pageIndex)

        // 4. 同步完成事件清空断点并合并新物种
        reloaded.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf(
                    "names" to "盘鲍",
                    "overwrite" to "false",
                ),
            ),
        )
        assertNull(reloaded.state.value.checkpoint)
        assertEquals(3, reloaded.state.value.collectedCount)
    }

    @Test
    fun scopedOverwriteOnlyClearsScannedCategoriesAndHandlesCountersPage() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)

        // 先同时勾选一条鱼、一只昆虫、一个海岸贝壳
        val fishSpecies = catalog.species.first { it.harvestKind == HarvestKind.FISH }
        val insectSpecies = catalog.species.first { it.harvestKind == HarvestKind.INSECT }
        val shoreSpecies = catalog.species.first { it.harvestKind == HarvestKind.SHORE }
        store.toggleCollected(fishSpecies.id)
        store.toggleCollected(insectSpecies.id)
        store.toggleCollected(shoreSpecies.id)
        assertEquals(3, store.state.value.collectedCount)

        // 进度事件 page 走 counters["page"] 时也能正确记录断点
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_PROGRESS,
                counters = mapOf("page" to 4.0),
                extras = mapOf("category" to "fish", "names" to ""),
            ),
        )
        assertEquals(4, store.state.value.checkpoint?.pageIndex)

        // 仅覆盖同步 fish 分类为空列表：应仅清空 fish，保留 insect 和 shore
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "names" to "", "overwrite" to "true"),
            ),
        )
        assertNull(store.state.value.checkpoint)
        assertEquals(2, store.state.value.collectedCount)
        assertFalse(fishSpecies.id in store.state.value.collectedIds)
        assertTrue(insectSpecies.id in store.state.value.collectedIds)
        assertTrue(shoreSpecies.id in store.state.value.collectedIds)
    }

    @Test
    fun reloadFallsBackToBakWhenPrimaryJsonCorrupted() {
        val catalog = loadRepoCatalog()
        val dir = tempDir()
        val store = AlbumProgressStore(dir, catalog)
        val first = catalog.species[0]
        val second = catalog.species[1]

        store.toggleCollected(first.id)
        store.toggleCollected(second.id)

        val primary = File(dir, AlbumProgressStore.PROGRESS_FILE_NAME)
        val bak = File(dir, "${AlbumProgressStore.PROGRESS_FILE_NAME}.bak")
        assertTrue(primary.isFile)
        assertTrue(bak.isFile)

        primary.writeText("{corrupted-json", Charsets.UTF_8)
        val recovered = AlbumProgressStore(dir, catalog)
        assertTrue(first.id in recovered.state.value.collectedIds)
        assertEquals(1, recovered.state.value.collectedCount)
    }

    @Test
    fun buildResumePatchInjectsCheckpointUnlessOverwriteTrue() {
        assertEquals("PetitAlbumSync", AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY)
        assertEquals("PetitAlbumSync_ScanLoop", AlbumProgressStore.ALBUM_SYNC_SCAN_NODE)
        val cp = AlbumSyncCheckpoint(category = "insect", pageIndex = 3)
        val mergedPatch = AlbumProgressStore.buildResumePatch(emptyList(), cp)
        assertNotNull(mergedPatch)
        val cap = (mergedPatch!![AlbumProgressStore.ALBUM_SYNC_SCAN_NODE] as kotlinx.serialization.json.JsonObject)["custom_action_param"]
            as kotlinx.serialization.json.JsonObject
        assertEquals("insect", (cap["resume_category"] as kotlinx.serialization.json.JsonPrimitive).content)
        assertEquals("3", (cap["resume_page"] as kotlinx.serialization.json.JsonPrimitive).content)

        val overwritePatch = kotlinx.serialization.json.JsonObject(
            mapOf(
                AlbumProgressStore.ALBUM_SYNC_SCAN_NODE to kotlinx.serialization.json.JsonObject(
                    mapOf(
                        "custom_action_param" to kotlinx.serialization.json.JsonObject(
                            mapOf("overwrite" to kotlinx.serialization.json.JsonPrimitive(true)),
                        ),
                    ),
                ),
            ),
        )
        assertNull(AlbumProgressStore.buildResumePatch(listOf(overwritePatch), cp))
    }

    @Test
    fun extendedMajorCategorySyncPersistsSubCategoriesAndAvoidsSetDoubleCount() {
        val catalog = loadRepoCatalog()
        val dir = tempDir()
        val store = AlbumProgressStore(dir, catalog)

        // 1. 套组总览 + 两个单品子分类（家具）
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 222.0, "total" to 965.0),
                extras = mapOf("major" to "furniture", "sub" to "套组", "names" to "", "overwrite" to "false"),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 66.0, "total" to 229.0),
                extras = mapOf(
                    "major" to "furniture",
                    "sub" to "起居",
                    "names" to "田园木制书桌|藤编单人椅",
                    "overwrite" to "false",
                ),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 4.0, "total" to 7.0),
                extras = mapOf(
                    "major" to "furniture",
                    "sub" to "其他",
                    "names" to "露营灯笼",
                    "overwrite" to "false",
                ),
            ),
        )

        val furn = store.state.value.extendedCategories["furniture"]
        assertNotNull(furn)
        assertEquals(3, furn!!.subCategories.size)
        // 套组总览(222/965)不应与单品子分类重复相加
        assertEquals(222 to 965, furn.summaryProgress())
        assertEquals(listOf("田园木制书桌", "藤编单人椅", "露营灯笼"), furn.allUnlockedNames())

        // 2. 重载持久化文件后完整保留
        val reloaded = AlbumProgressStore(dir, catalog)
        val reloadedFurn = reloaded.state.value.extendedCategories["furniture"]
        assertNotNull(reloadedFurn)
        assertEquals(222 to 965, reloadedFurn!!.summaryProgress())
        assertEquals(3, reloadedFurn.allUnlockedNames().size)

        // 3. 覆盖模式替换单个子分类已解锁列表
        reloaded.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 1.0, "total" to 7.0),
                extras = mapOf("major" to "furniture", "sub" to "其他", "names" to "新露营灯", "overwrite" to "true"),
            ),
        )
        val updatedOther = reloaded.state.value.extendedCategories["furniture"]?.subCategories?.get("其他")
        assertNotNull(updatedOther)
        assertEquals(listOf("新露营灯"), updatedOther!!.unlockedNames)
    }

    @Test
    fun authoritativeHeaderCountIsNotInflatedByOcrNoiseAndExcludesOutfitSetOverview() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)

        // 1. 菜肴标题明确上报 2/157，即使 OCR 误识别出 4 条名称也不得抬高 collected
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 2.0, "total" to 157.0),
                extras = mapOf(
                    "major" to "dish",
                    "sub" to "dish",
                    "names" to "奶油蘑菇汤|草莓派|简单|招牌",
                    "overwrite" to "true",
                ),
            ),
        )
        val dish = store.state.value.extendedCategories["dish"]
        assertNotNull(dish)
        assertEquals(2, dish!!.subCategories["dish"]?.collected)
        assertEquals(157, dish.subCategories["dish"]?.total)
        assertEquals(2 to 157, dish.summaryProgress())

        // 2. 服饰含「套装」总览 (3/37) + 单品子分类，summaryProgress 不应把套装 3/37 重复累加
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 3.0, "total" to 37.0),
                extras = mapOf("major" to "clothing", "sub" to "套装", "names" to "", "overwrite" to "true"),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 5.0, "total" to 52.0),
                extras = mapOf(
                    "major" to "clothing",
                    "sub" to "连体装",
                    "names" to "A|B|C|D|E|F|G|H",
                    "overwrite" to "true",
                ),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 6.0, "total" to 132.0),
                extras = mapOf("major" to "clothing", "sub" to "上装", "names" to "X|Y", "overwrite" to "true"),
            ),
        )
        val clothing = store.state.value.extendedCategories["clothing"]
        assertNotNull(clothing)
        assertEquals(11 to 184, clothing!!.summaryProgress())
    }
}
