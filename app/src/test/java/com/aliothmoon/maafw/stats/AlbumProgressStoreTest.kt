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
    fun blindOverwriteMetricIsBlockedAndReplacedByGuardedStaleProposal() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)

        // 先同时勾选一条鱼、一只昆虫、一个海岸贝壳
        val fishSpecies = catalog.species.first { it.harvestKind == HarvestKind.FISH }
        val insectSpecies = catalog.species.first { it.harvestKind == HarvestKind.INSECT }
        val shoreSpecies = catalog.species.first { it.harvestKind == HarvestKind.SHORE }
        val fishKnownCount = catalog.countByKind(HarvestKind.FISH)
        store.toggleCollected(fishSpecies.id)
        store.toggleCollected(insectSpecies.id)
        store.toggleCollected(shoreSpecies.id)
        assertEquals(3, store.state.value.collectedCount)

        // 进度事件 page 走 counters["page"] 时也能正确记录断点，并自动捕获扫描前快照
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_PROGRESS,
                counters = mapOf("page" to 4.0),
                extras = mapOf("category" to "fish", "names" to ""),
            ),
        )
        assertEquals(4, store.state.value.checkpoint?.pageIndex)

        // 1. 旧式盲目覆盖（overwrite=true 但无 account_certain 与 total）：绝不静默清空已有鱼类标记
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "names" to "", "overwrite" to "true"),
            ),
        )
        assertNull(store.state.value.checkpoint)
        assertEquals(3, store.state.value.collectedCount)
        assertTrue(fishSpecies.id in store.state.value.collectedIds)
        assertNull(store.pendingProposal.value)

        // 2. 携带完整 PR #1683 遥测（account_certain=true, count=0, total>=known, guessed=false）：
        //    不静默删除，而是将 fish 提出至 pendingProposal.stale，且不触碰未扫描的 insect 与 shore
        val guardedDoneJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "names": "",
              "overwrite": false,
              "account_certain": true,
              "guessed": false,
              "total": $fishKnownCount,
              "tabs": {
                "fish": {
                  "count": 0,
                  "total": $fishKnownCount,
                  "guessed": false,
                  "names": []
                }
              }
            }
        """.trimIndent()
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "account_certain" to "true", "guessed" to "false"),
                counters = mapOf("total" to fishKnownCount.toDouble()),
                rawJson = guardedDoneJson,
            ),
        )
        assertEquals(3, store.state.value.collectedCount)
        val proposal = store.pendingProposal.value
        assertNotNull(proposal)
        assertEquals(setOf(fishSpecies.id), proposal!!.stale)
        assertEquals(setOf("fish"), proposal.settled)

        // 3. 仅在用户原子确认清理后才移除 fishSpecies，insect 与 shore 完整保留
        val cleanup = store.confirmStaleCleanup(toRemove = setOf(fishSpecies.id), toKeep = emptySet())
        assertTrue(cleanup.persisted)
        assertEquals(1, cleanup.removedCount)
        assertEquals(2, store.state.value.collectedCount)
        assertFalse(fishSpecies.id in store.state.value.collectedIds)
        assertTrue(insectSpecies.id in store.state.value.collectedIds)
        assertTrue(shoreSpecies.id in store.state.value.collectedIds)
        assertNull(store.pendingProposal.value)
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

    @Test
    fun safeSync_wholeCoveredAccountCertainProposesStaleAndAddsNewWithoutBlindDeletion() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishes[0]
        val fishB = fishes[1]
        val fishC = fishes[2]
        val insectA = catalog.speciesByKind(HarvestKind.INSECT).first()

        store.setCollectedBatch(listOf(fishA.id, fishB.id, insectA.id), true)
        val preScan = store.capturePreScanSnapshot()

        val proposal = store.applySafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 2,
                    reportedTotal = fishes.size,
                    matchedNames = listOf(fishA.name, fishC.name),
                    guessed = false,
                    picked = false,
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )

        // 新增 fishC 立即合入，已有 fishB 不被静默删除而是列入 stale，未扫大类 insectA 不受影响
        assertEquals(setOf(fishC.id), proposal.added)
        assertEquals(setOf(fishB.id), proposal.stale)
        assertEquals(setOf("fish"), proposal.settled)
        assertTrue(proposal.uncovered.isEmpty())
        assertTrue(fishC.id in store.state.value.collectedIds)
        assertTrue(fishB.id in store.state.value.collectedIds)
        assertTrue(insectA.id in store.state.value.collectedIds)
        assertEquals(proposal, store.pendingProposal.value)
    }

    @Test
    fun safeSync_uncertainAccountGuessedPickedOrCountMismatchIsAdditiveOnly() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fireEel = fishes.first { it.name == "红纹刺鳅" }
        val otherFish = fishes.first { it.id != fireEel.id }

        store.toggleCollected(otherFish.id)
        val preScan = store.capturePreScanSnapshot()

        // 门禁 2：accountCertain=false -> 仅增补，stale 必为空
        val uncertain = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = fishes.size,
                    matchedNames = listOf(fireEel.name),
                ),
            ),
            accountCertain = false,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fireEel.id), uncertain.added)
        assertTrue(uncertain.stale.isEmpty())

        // 门禁 3a：显式 guessed=true -> 仅增补，stale 必为空
        val explicitGuessed = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = fishes.size,
                    matchedNames = listOf(fireEel.name),
                    guessed = true,
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fireEel.id), explicitGuessed.added)
        assertTrue(explicitGuessed.stale.isEmpty())
        assertTrue(explicitGuessed.settled.isEmpty())

        // 门禁 3b：本地 1 字编辑距离匹配（红纹刺秋 -> 红纹刺鳅）自动触发 guessed -> 仅增补，stale 必为空
        val localFuzzy = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = fishes.size,
                    matchedNames = listOf("红纹刺秋"),
                    guessed = false,
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fireEel.id), localFuzzy.added)
        assertTrue(localFuzzy.stale.isEmpty())

        // 门禁 3c：reportedCount 与 matchedIds / matchedNames 不一致（含重复名或少匹配）-> 仅增补，stale 必为空
        val countMismatch = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 2,
                    reportedTotal = fishes.size,
                    matchedNames = listOf(fireEel.name),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fireEel.id), countMismatch.added)
        assertTrue(countMismatch.stale.isEmpty())

        val duplicateNames = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = fishes.size,
                    matchedNames = listOf(fireEel.name, fireEel.name),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertTrue(duplicateNames.stale.isEmpty())

        // 门禁 3d：picked=true -> 仅增补，stale 必为空
        val picked = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = fishes.size,
                    matchedNames = listOf(fireEel.name),
                    picked = true,
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fireEel.id), picked.added)
        assertTrue(picked.stale.isEmpty())
    }

    @Test
    fun safeSync_totalLessThanKnownIdsRecordsUncoveredAndForbidsStale() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishes[0]
        val fishB = fishes[1]

        store.setCollectedBatch(listOf(fishA.id, fishB.id), true)
        val preScan = store.capturePreScanSnapshot()

        // 门禁 4：游戏标题总数少于目录已知数（fishes.size - 1）-> 记入 uncovered 且禁止提出 stale
        val uncoveredProposal = store.applySafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = fishes.size - 1,
                    matchedNames = listOf(fishA.name),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertTrue(uncoveredProposal.stale.isEmpty())
        assertTrue(uncoveredProposal.settled.isEmpty())
        assertEquals(1, uncoveredProposal.uncovered.size)
        assertEquals("fish", uncoveredProposal.uncovered[0].categoryKey)
        assertEquals(fishes.size - 1, uncoveredProposal.uncovered[0].reportedTotal)
        assertEquals(fishes.size, uncoveredProposal.uncovered[0].knownCount)
        assertNotNull(store.pendingProposal.value)

        // reportedTotal == null 时同样视为未覆盖，禁止提出 stale
        val missingTotal = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 1,
                    reportedTotal = null,
                    matchedNames = listOf(fishA.name),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertTrue(missingTotal.stale.isEmpty())
        assertTrue(missingTotal.settled.isEmpty())
        assertTrue(missingTotal.uncovered.isEmpty())
    }

    @Test
    fun safeSync_keptMarksExcludedAndPersistedAtomicallyAndMidScanMarksNeverStale() {
        val catalog = loadRepoCatalog()
        val dirAccountA = tempDir()
        val dirAccountB = tempDir()
        val storeA = AlbumProgressStore(dirAccountA, catalog)
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fishKeep = fishes[0]
        val fishRemove = fishes[1]
        val fishMidScan = fishes[2]

        // 1. 扫描前标记 fishKeep 与 fishRemove，并拍下扫描前快照
        storeA.setCollectedBatch(listOf(fishKeep.id, fishRemove.id), true)
        val preScan = storeA.capturePreScanSnapshot()

        // 2. 扫描中途用户新勾选 fishMidScan：门禁 1 必须排除 mid-scan 新增项
        storeA.toggleCollected(fishMidScan.id)
        val firstProposal = storeA.applySafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishes.size,
                    matchedNames = emptyList(),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fishKeep.id, fishRemove.id), firstProposal.stale)
        assertFalse(fishMidScan.id in firstProposal.stale)

        // 3. 原子确认：移除 fishRemove，保留 fishKeep 并写入持久化 keptMarks
        val result = storeA.confirmStaleCleanup(
            toRemove = setOf(fishRemove.id),
            toKeep = setOf(fishKeep.id),
        )
        assertTrue(result.persisted)
        assertEquals(1, result.removedCount)
        assertEquals(1, result.keptAddedCount)
        assertFalse(fishRemove.id in storeA.state.value.collectedIds)
        assertTrue(fishKeep.id in storeA.state.value.collectedIds)
        assertTrue(fishMidScan.id in storeA.state.value.collectedIds)
        assertTrue(fishKeep.id in storeA.keptMarks.value)
        assertNull(storeA.pendingProposal.value)

        // 4. 重载后 keptMarks 完整恢复，再次扫描不再将 fishKeep 提出为 stale
        val reloadedA = AlbumProgressStore(dirAccountA, catalog)
        assertTrue(fishKeep.id in reloadedA.keptMarks.value)
        val secondProposal = reloadedA.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishes.size,
                    matchedNames = emptyList(),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = reloadedA.capturePreScanSnapshot(),
        )
        assertFalse(fishKeep.id in secondProposal.stale)
        assertEquals(setOf(fishMidScan.id), secondProposal.stale)

        // 5. 账号 B 独立存储目录不共享账号 A 的 keptMarks
        val storeB = AlbumProgressStore(dirAccountB, catalog)
        storeB.toggleCollected(fishKeep.id)
        val proposalB = storeB.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishes.size,
                    matchedNames = emptyList(),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = storeB.capturePreScanSnapshot(),
        )
        assertEquals(setOf(fishKeep.id), proposalB.stale)
    }

    @Test
    fun safeSync_multiTabFurnitureClothingRequiresAllTabsAndExcludesSkinTone() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)

        // 1. 家具仅扫描部分页签（缺少 furniture-other）-> 门禁 5 禁止结算与提出 stale
        val knownFurniture = setOf("furn_1", "furn_2", "furn_3")
        val partialFurniture = AlbumProgressStore.FURNITURE_TABS
            .filterNot { it == "furniture-other" }
            .map { tab ->
                AlbumTabSyncReport(
                    tabKey = tab,
                    reportedCount = if (tab == "furniture-living") 1 else 0,
                    reportedTotal = 10,
                    matchedNames = if (tab == "furniture-living") listOf("向日葵茶几") else emptyList(),
                    matchedIds = if (tab == "furniture-living") setOf("furn_1") else emptySet(),
                    categoryKnownIds = knownFurniture,
                )
            }
        val partialProposal = store.evaluateSafeSync(
            reports = partialFurniture,
            accountCertain = true,
            preScanMarkedIds = setOf("furn_1", "furn_2"),
        )
        assertTrue(partialProposal.stale.isEmpty())
        assertTrue(partialProposal.settled.isEmpty())

        // 2. 家具 5 个页签全部完整扫描 -> 允许提出 furn_2 为 stale
        val fullFurniture = AlbumProgressStore.FURNITURE_TABS.map { tab ->
            AlbumTabSyncReport(
                tabKey = tab,
                reportedCount = if (tab == "furniture-living") 1 else 0,
                reportedTotal = 10,
                matchedNames = if (tab == "furniture-living") listOf("向日葵茶几") else emptyList(),
                matchedIds = if (tab == "furniture-living") setOf("furn_1") else emptySet(),
                categoryKnownIds = knownFurniture,
            )
        }
        val fullFurnitureProposal = store.evaluateSafeSync(
            reports = fullFurniture,
            accountCertain = true,
            preScanMarkedIds = setOf("furn_1", "furn_2"),
        )
        assertEquals(setOf("furniture"), fullFurnitureProposal.settled)
        assertEquals(setOf("furn_2"), fullFurnitureProposal.stale)

        // 3. 服饰 10 个页签全部完整扫描：无独立页签的 skin-tone 条目必须从 stale 排除
        val clothingKnown = setOf("cloth_tool_1", "cloth_tool_2", "skin_01", "skin-tone:02")
        val fullClothing = AlbumProgressStore.CLOTHING_TABS.map { tab ->
            AlbumTabSyncReport(
                tabKey = tab,
                reportedCount = if (tab == "clothing-tools") 1 else 0,
                reportedTotal = 10,
                matchedNames = if (tab == "clothing-tools") listOf("缀绿铲子") else emptyList(),
                matchedIds = if (tab == "clothing-tools") setOf("cloth_tool_1") else emptySet(),
                categoryKnownIds = clothingKnown,
                itemKindsById = mapOf("skin_01" to AlbumProgressStore.TABLESS_SKIN_TONE_KIND),
            )
        }
        val clothingProposal = store.evaluateSafeSync(
            reports = fullClothing,
            accountCertain = true,
            preScanMarkedIds = setOf("cloth_tool_1", "cloth_tool_2", "skin_01", "skin-tone:02"),
        )
        assertEquals(setOf("clothing"), clothingProposal.settled)
        assertEquals(setOf("cloth_tool_2"), clothingProposal.stale)
        assertFalse("skin_01" in clothingProposal.stale)
        assertFalse("skin-tone:02" in clothingProposal.stale)

        // 4. 服饰缺少任一页签（如缺少 clothing-eyes）-> 禁止结算与提出 stale
        val partialClothing = fullClothing.filterNot { it.tabKey == "clothing-eyes" }
        val partialClothingProposal = store.evaluateSafeSync(
            reports = partialClothing,
            accountCertain = true,
            preScanMarkedIds = setOf("cloth_tool_1", "cloth_tool_2"),
        )
        assertTrue(partialClothingProposal.stale.isEmpty())
        assertTrue(partialClothingProposal.settled.isEmpty())
    }

    @Test
    fun reloadBackwardCompatibleWithLegacyJsonWithoutKeptMarksAndApplySyncNamesRemainsAdditive() {
        val catalog = loadRepoCatalog()
        val dir = tempDir()
        val fishA = catalog.speciesByKind(HarvestKind.FISH)[0]
        val fishB = catalog.speciesByKind(HarvestKind.FISH)[1]

        // 写入不含 keptMarks 字段的旧版 album_progress.json，验证向后兼容解码
        val legacyJson = """
            {
              "schemaVersion": 1,
              "updatedAtMs": 1000,
              "lastSyncAtMs": 1000,
              "lastSyncSource": "manual",
              "collectedIds": ["${fishA.id}"],
              "checkpoint": null,
              "extendedCategories": {}
            }
        """.trimIndent()
        File(dir, AlbumProgressStore.PROGRESS_FILE_NAME).writeText(legacyJson, Charsets.UTF_8)

        val store = AlbumProgressStore(dir, catalog)
        assertEquals(setOf(fishA.id), store.state.value.collectedIds)
        assertTrue(store.keptMarks.value.isEmpty())

        // 既有 applySyncNames 即使传入 overwrite=true 也不得盲目删除已有标记
        val res = store.applySyncNames(rawNames = listOf(fishB.name), overwrite = true)
        assertEquals(1, res.addedCount)
        assertEquals(0, res.removedCount)
        assertEquals(setOf(fishA.id, fishB.id), store.state.value.collectedIds)
    }

    @Test
    fun onMetric_rejectsMismatchedAccountHashAndForcesUncertainWhenMissingUnderRealAccount() {
        val catalog = loadRepoCatalog()
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishes[0]
        val fishB = fishes[1]
        val activeAcct = "acct_1111222233334444"
        val otherAcct = "acct_9999888877776666"

        val store = AlbumProgressStore(
            storageDir = tempDir(),
            catalog = catalog,
            activeAccountKeyProvider = { activeAcct },
        )
        store.toggleCollected(fishA.id)
        assertEquals(setOf(fishA.id), store.state.value.collectedIds)

        // 1. account_hash 不匹配：progress / category_done / done 全部立即拒收，零跨号污染且零过期提案
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_PROGRESS,
                extras = mapOf(
                    "category" to "fish",
                    "page" to "1",
                    "names" to fishB.name,
                    "account_hash" to otherAcct,
                ),
            ),
        )
        assertFalse(fishB.id in store.state.value.collectedIds)
        assertNull(store.state.value.checkpoint)

        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE,
                counters = mapOf("collected" to 1.0, "total" to 50.0),
                extras = mapOf(
                    "major" to "furniture",
                    "sub" to "起居",
                    "names" to "田园木制书桌",
                    "account_hash" to otherAcct,
                ),
            ),
        )
        assertNull(store.state.value.extendedCategories["furniture"])

        val mismatchedDoneJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "names": "${fishB.name}",
              "overwrite": false,
              "account_certain": true,
              "account_hash": "$otherAcct",
              "guessed": false,
              "total": ${fishes.size},
              "tabs": {
                "fish": {
                  "count": 1,
                  "total": ${fishes.size},
                  "guessed": false,
                  "names": ["${fishB.name}"]
                }
              }
            }
        """.trimIndent()
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf(
                    "categories" to "fish",
                    "account_certain" to "true",
                    "account_hash" to otherAcct,
                ),
                rawJson = mismatchedDoneJson,
            ),
        )
        assertEquals(setOf(fishA.id), store.state.value.collectedIds)
        assertNull(store.pendingProposal.value)

        // 2. 活跃账号为真实 acct_* 但载荷缺少 account_hash：强制 accountCertain=false（仅安全增补，门禁 2 阻断过期清理）
        val missingHashDoneJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "names": "${fishB.name}",
              "overwrite": false,
              "account_certain": true,
              "guessed": false,
              "total": ${fishes.size},
              "tabs": {
                "fish": {
                  "count": 1,
                  "total": ${fishes.size},
                  "guessed": false,
                  "names": ["${fishB.name}"]
                }
              }
            }
        """.trimIndent()
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "account_certain" to "true"),
                rawJson = missingHashDoneJson,
            ),
        )
        assertEquals(setOf(fishA.id, fishB.id), store.state.value.collectedIds)
        assertNull(store.pendingProposal.value)

        // 3. account_hash 与当前活跃账号完全匹配：正常允许门禁 2 放行并提出 fishA 为过期项
        val matchedDoneJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "names": "${fishB.name}",
              "overwrite": false,
              "account_certain": true,
              "account_hash": "$activeAcct",
              "guessed": false,
              "total": ${fishes.size},
              "tabs": {
                "fish": {
                  "count": 1,
                  "total": ${fishes.size},
                  "guessed": false,
                  "names": ["${fishB.name}"]
                }
              }
            }
        """.trimIndent()
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf(
                    "categories" to "fish",
                    "account_certain" to "true",
                    "account_hash" to activeAcct,
                ),
                rawJson = matchedDoneJson,
            ),
        )
        val proposal = store.pendingProposal.value
        assertNotNull(proposal)
        assertTrue(proposal!!.accountCertain)
        assertEquals(setOf(fishA.id), proposal.stale)

        // 4. AlbumProgressBus.initialize 注入的 activeAccountKeyProvider 在 switchStorageDir 后继续生效
        try {
            AlbumProgressBus.initialize(
                storageDir = tempDir(),
                catalogProvider = { catalog },
                activeAccountKeyProvider = { activeAcct },
            )
            AlbumProgressBus.switchStorageDir(tempDir())
            AlbumProgressBus.toggleCollected(fishA.id)
            AlbumProgressBus.onMetric(
                ParsedMetricPayload(
                    phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                    rawJson = mismatchedDoneJson,
                ),
            )
            assertEquals(setOf(fishA.id), AlbumProgressBus.state.value.collectedIds)
            assertNull(AlbumProgressBus.pendingProposal.value)
        } finally {
            AlbumProgressBus.initialize(tempDir(), { HarvestCatalog.EMPTY })
        }
    }

    @Test
    fun clearPreScanSnapshot_preventsAbortedProgressOnlyRunFromLeakingStaleSnapshot() {
        val catalog = loadRepoCatalog()
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishes[0]
        val fishB = fishes[1]

        val store = AlbumProgressStore(tempDir(), catalog)
        store.toggleCollected(fishA.id)

        // 模拟第 1 轮扫描仅发出 progress（懒捕获 pre-scan 快照={fishA}）后异常中止，未发 done
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_PROGRESS,
                extras = mapOf("category" to "fish", "page" to "0", "names" to ""),
            ),
        )
        // RunLauncher 收尾无条件清理预扫描快照
        store.clearPreScanSnapshot()

        // 两轮之间用户手动勾选 fishB，随后第 2 轮完成扫描（游戏计数 0）
        store.toggleCollected(fishB.id)
        val doneJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "names": "",
              "overwrite": false,
              "account_certain": true,
              "guessed": false,
              "total": ${fishes.size},
              "tabs": {
                "fish": {
                  "count": 0,
                  "total": ${fishes.size},
                  "guessed": false,
                  "names": []
                }
              }
            }
        """.trimIndent()
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "account_certain" to "true"),
                rawJson = doneJson,
            ),
        )

        // 若第 1 轮快照未清理，fishB 会被误当成「扫描中途新增」而漏检；清理后两项均正确检出
        val proposal = store.pendingProposal.value
        assertNotNull(proposal)
        assertEquals(setOf(fishA.id, fishB.id), proposal!!.stale)

        // 同步验证 AlbumProgressBus.clearPreScanSnapshot() 转发路径
        try {
            AlbumProgressBus.initialize(tempDir(), { catalog })
            AlbumProgressBus.toggleCollected(fishA.id)
            AlbumProgressBus.capturePreScanSnapshot()
            AlbumProgressBus.clearPreScanSnapshot()
            AlbumProgressBus.toggleCollected(fishB.id)
            AlbumProgressBus.onMetric(
                ParsedMetricPayload(
                    phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                    extras = mapOf("categories" to "fish", "account_certain" to "true"),
                    rawJson = doneJson,
                ),
            )
            assertEquals(setOf(fishA.id, fishB.id), AlbumProgressBus.pendingProposal.value?.stale)
        } finally {
            AlbumProgressBus.initialize(tempDir(), { HarvestCatalog.EMPTY })
        }
    }

    @Test
    fun reload_clearsPendingProposalOnStoreAndBus() {
        val catalog = loadRepoCatalog()
        val fishes = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishes[0]

        val store = AlbumProgressStore(tempDir(), catalog)
        store.toggleCollected(fishA.id)
        store.applySafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishes.size,
                    matchedNames = emptyList(),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = setOf(fishA.id),
        )
        assertNotNull(store.pendingProposal.value)
        assertEquals(setOf(fishA.id), store.pendingProposal.value!!.stale)

        store.reload()
        assertNull(store.pendingProposal.value)

        // 验证总线侧 reload 同步清空 pendingProposal StateFlow
        try {
            AlbumProgressBus.initialize(tempDir(), { catalog })
            AlbumProgressBus.toggleCollected(fishA.id)
            AlbumProgressBus.applySafeSync(
                reports = listOf(
                    AlbumTabSyncReport(
                        tabKey = "fish",
                        reportedCount = 0,
                        reportedTotal = fishes.size,
                        matchedNames = emptyList(),
                    ),
                ),
                accountCertain = true,
                preScanMarkedIds = setOf(fishA.id),
            )
            assertNotNull(AlbumProgressBus.pendingProposal.value)
            AlbumProgressBus.reload()
            assertNull(AlbumProgressBus.pendingProposal.value)
        } finally {
            AlbumProgressBus.initialize(tempDir(), { HarvestCatalog.EMPTY })
        }
    }
}
