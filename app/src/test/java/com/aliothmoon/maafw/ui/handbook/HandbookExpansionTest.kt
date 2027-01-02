package com.aliothmoon.maafw.ui.handbook

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingCategory
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingGiftReaction
import com.aliothmoon.maafw.cooking.CookingGiftReactionRule
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.CookingRecipeDetail
import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeStore
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.creature.MultiNeighborGiftFilter
import com.aliothmoon.maafw.crop.CropCatalog
import com.aliothmoon.maafw.crop.CropProgressStore
import com.aliothmoon.maafw.living.CraftQueueStore
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.living.StarseaProgressStore
import com.aliothmoon.maafw.living.WishlistStore
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.neighbor.giftKey
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.ui.cooking.RECIPE_CHIP_APPLIANCE
import com.aliothmoon.maafw.ui.cooking.RECIPE_CHIP_NEIGHBOR
import com.aliothmoon.maafw.ui.cooking.RecipeWorkbenchFilter
import com.aliothmoon.maafw.ui.cooking.buildRecipeEntries
import com.aliothmoon.maafw.ui.cooking.filterAndSortRecipes
import com.aliothmoon.maafw.ui.cooking.removeRecipeFilterChip
import com.aliothmoon.maafw.ui.crop.CropWorkbenchViewModel
import com.aliothmoon.maafw.ui.living.LivingCollectionStore
import com.aliothmoon.maafw.ui.living.LivingWorkbenchCatalogBundle
import com.aliothmoon.maafw.ui.living.LivingWorkbenchViewModel
import com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryStore
import com.aliothmoon.maafw.ui.neighbor.NeighborPrefItemRef
import com.aliothmoon.maafw.ui.neighbor.NeighborProgressBatchUndoController
import com.aliothmoon.maafw.ui.neighbor.collectNeighborPreferenceProgress
import com.aliothmoon.maafw.ui.starsea.StarseaWorkbenchViewModel
import java.io.File
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * PR #1897（家具/服饰/料理多选反选与多友邻筛选扩页）与 PR #1903（全图鉴页头进度批操作/原位撤销/重叠失效保护）回归单测。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class HandbookExpansionTest {

    private val testDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    private fun loadRealNeighborCatalog(): NeighborGiftCatalog {
        val neighbors = TestSources.resolve("src/main/assets/data/neighbors.json").readText(StandardCharsets.UTF_8)
        val tags = TestSources.resolve("src/main/assets/data/neighborGiftTags.json").readText(StandardCharsets.UTF_8)
        val furn = TestSources.resolve("src/main/assets/data/furniture.json").readText(StandardCharsets.UTF_8)
        val cloth = TestSources.resolve("src/main/assets/data/clothing.json").readText(StandardCharsets.UTF_8)
        return NeighborGiftCatalog.fromJson(
            neighborsJson = neighbors,
            giftTagsJson = tags,
            furnitureJson = furn,
            clothingJson = cloth,
        )
    }

    private fun loadLivingBundle(): LivingWorkbenchCatalogBundle {
        val furnFile = TestSources.resolve("src/main/assets/data/furniture.json")
        val clothFile = TestSources.resolve("src/main/assets/data/clothing.json")
        val cookFile = TestSources.resolve("src/main/assets/data/cooking_details.json")
        val harvestFile = TestSources.resolve("src/main/assets/data/harvest_catalog.json")
        return LivingWorkbenchCatalogBundle(
            furnitureCatalog = LivingCatalog.fromFile(LivingCatalogId.FURNITURE, furnFile),
            clothingCatalog = LivingCatalog.fromFile(LivingCatalogId.CLOTHING, clothFile),
            craftCatalog = CraftMaterialCatalog.fromFiles(furnFile, cookFile, harvestFile),
            cookingCatalog = CookingDetailsCatalog.fromJson(cookFile.readText(StandardCharsets.UTF_8)),
            neighborCatalog = loadRealNeighborCatalog(),
        )
    }

    @Test
    fun `PR 1897 cooking multi-select exclude multi-neighbor and chip removal`() {
        val r1 = CookingRecipe("r1", "金汤", CookingCategory.BANQUET, CookingAppliance.POT, CookingQuality.GOLD, 80, emptyList(), tags = listOf("汤羹"))
        val r2 = CookingRecipe("r2", "紫烤", CookingCategory.SIGNATURE, CookingAppliance.OVEN, CookingQuality.PURPLE, 60, emptyList(), tags = listOf("烧烤"))
        val r3 = CookingRecipe("r3", "普汁", CookingCategory.SIMPLE, CookingAppliance.JUICER, CookingQuality.NORMAL, 40, emptyList(), tags = listOf("饮品"))
        val details = CookingDetailsCatalog(
            recipes = mapOf(
                "金汤" to CookingRecipeDetail(
                    giftReactions = listOf(
                        CookingGiftReaction("yunguo", listOf(CookingGiftReactionRule(response = "喜爱"))),
                        CookingGiftReaction("manna", listOf(CookingGiftReactionRule(response = "好感"))),
                    ),
                ),
                "紫烤" to CookingRecipeDetail(
                    giftReactions = listOf(
                        CookingGiftReaction("yunguo", listOf(CookingGiftReactionRule(response = "好感"))),
                        CookingGiftReaction("manna", listOf(CookingGiftReactionRule(response = "反感"))),
                    ),
                ),
                "普汁" to CookingRecipeDetail(
                    giftReactions = listOf(
                        CookingGiftReaction("manna", listOf(CookingGiftReactionRule(response = "喜爱"))),
                    ),
                ),
            ),
            itemsById = emptyMap(),
        )
        val entries = buildRecipeEntries(listOf(r1, r2, r3), details)

        // 多选品质 + 反选厨具
        val multi = RecipeWorkbenchFilter(
            qualitySelection = HandbookMultiSelection(included = setOf(CookingQuality.GOLD, CookingQuality.PURPLE)),
            applianceSelection = HandbookMultiSelection(excluded = setOf(CookingAppliance.OVEN)),
        )
        assertEquals(listOf("r1"), filterAndSortRecipes(entries, multi).map { it.recipe.id })

        // 多位友邻送礼：云果(喜爱/好感) AND 蛮蛮(好感/喜爱) -> 仅 r1；改为 ANY -> r1, r2, r3
        var nbFilter = MultiNeighborGiftFilter.EMPTY
            .toggleReaction("yunguo", GiftReaction.LOVE, exclude = false)
            .toggleReaction("yunguo", GiftReaction.LIKE, exclude = false)
            .toggleReaction("manna", GiftReaction.LOVE, exclude = false)
            .toggleReaction("manna", GiftReaction.LIKE, exclude = false)
        assertEquals(
            listOf("r1"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(neighborGiftFilter = nbFilter.copy(combinator = MultiNeighborCombinator.ALL))).map { it.recipe.id },
        )
        assertEquals(
            listOf("r1", "r2", "r3"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(neighborGiftFilter = nbFilter.copy(combinator = MultiNeighborCombinator.ANY))).map { it.recipe.id },
        )
        // 反选始终生效：排除蛮蛮反感会淘汰 r2
        nbFilter = nbFilter.toggleReaction("manna", GiftReaction.DISLIKE, exclude = true)
        assertEquals(
            listOf("r1", "r3"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(neighborGiftFilter = nbFilter.copy(combinator = MultiNeighborCombinator.ANY))).map { it.recipe.id },
        )

        // 单芯片移除与清空原位撤销
        val removedApp = removeRecipeFilterChip(
            multi,
            HandbookActiveFilterChip(RECIPE_CHIP_APPLIANCE, CookingAppliance.OVEN.name, "Oven", excluded = true),
        )
        assertEquals(listOf("r1", "r2"), filterAndSortRecipes(entries, removedApp).map { it.recipe.id })
        val removedNb = removeRecipeFilterChip(
            RecipeWorkbenchFilter(neighborGiftFilter = nbFilter),
            HandbookActiveFilterChip(RECIPE_CHIP_NEIGHBOR, "manna", "Manna"),
        )
        assertNull(removedNb.neighborGiftFilter.criterionOf("manna"))
    }

    @Test
    fun `PR 1897 and PR 1903 living workbench multi-filter multi-neighbor and progress batch overlap undo`() = runTest(testDispatcher) {
        val dir = tempDir("living_exp")
        try {
            val bundle = loadLivingBundle()
            val acctFlow = MutableStateFlow(
                AccountRegistrySnapshot(
                    activeAccountKey = "acct_a",
                    accounts = listOf(
                        AccountProfileEntry("acct_a", 1, "A"),
                        AccountProfileEntry("acct_b", 2, "B"),
                    ),
                ),
            )
            val albumFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY)
            val colStore = LivingCollectionStore(File(dir, "col"))
            val vm = LivingWorkbenchViewModel(
                catalogLoader = { bundle },
                wishlistStore = WishlistStore(File(dir, "wish")),
                backpackStore = BackpackInventoryStore(File(dir, "bag")),
                cookingStore = CookingBackpackStore(File(dir, "bag")),
                craftQueueStore = CraftQueueStore(File(dir, "preset")),
                craftRuntimeStore = CraftQueueRuntimeStore(File(dir, "bag")),
                accountRegistryFlow = acctFlow,
                albumStateFlow = albumFlow,
                ioDispatcher = testDispatcher,
                computeDispatcher = testDispatcher,
                livingCollectionStore = colStore,
            )
            advanceUntilIdle()

            // #1897 多位友邻送礼：家具按云果、蛮蛮喜欢筛选，ALL 必为 ANY 的严格子集
            vm.toggleNeighborGiftReaction("yunguo", GiftReaction.LIKE, exclude = false)
            vm.toggleNeighborGiftReaction("manna", GiftReaction.LIKE, exclude = false)
            vm.setNeighborGiftCombinator(MultiNeighborCombinator.ANY)
            advanceUntilIdle()
            val anyCount = vm.uiState.value.filteredCatalogRows.size
            vm.setNeighborGiftCombinator(MultiNeighborCombinator.ALL)
            advanceUntilIdle()
            val allCount = vm.uiState.value.filteredCatalogRows.size
            assertTrue("ANY($anyCount) should be > ALL($allCount) > 0", anyCount > allCount && allCount > 0)

            // 清空筛选与原位撤销
            vm.resetCatalogFilters()
            advanceUntilIdle()
            assertTrue(vm.uiState.value.canUndoClearCatalogFilters)
            assertEquals(bundle.furnitureCatalog.items.size, vm.uiState.value.filteredCatalogRows.size)
            vm.undoClearCatalogFilters()
            advanceUntilIdle()
            assertEquals(allCount, vm.uiState.value.filteredCatalogRows.size)
            vm.resetCatalogFilters()
            advanceUntilIdle()

            // #1903 家具页头进度明细：按分类与按套组重叠批操作与撤销
            val firstKind = vm.uiState.value.progressKindGroups.first()
            val overlappingSet = vm.uiState.value.progressSetGroups.first { grp ->
                grp.itemIds.any { it in firstKind.itemIds }
            }
            val kindKey = "kind:${firstKind.id}"
            val setKey = "set:${overlappingSet.id}"

            vm.applyProgressBatch(kindKey, firstKind.itemIds, ProgressBatchAction.SELECT_ALL)
            advanceUntilIdle()
            assertTrue(vm.uiState.value.activeProgressUndoState.canUndo(kindKey))
            assertTrue(firstKind.itemIds.all { it in vm.uiState.value.activeCollectedIds })

            // 对重叠套组清空 -> 较早的 kindKey 撤销自动失效，setKey 撤销可用
            vm.applyProgressBatch(setKey, overlappingSet.itemIds, ProgressBatchAction.CLEAR_ALL)
            advanceUntilIdle()
            assertFalse(vm.uiState.value.activeProgressUndoState.canUndo(kindKey))
            assertTrue(vm.uiState.value.activeProgressUndoState.canUndo(setKey))

            // 原位撤销套组清空 -> 恢复套组中原本被 kind 全选的条目
            vm.undoProgressBatch(setKey)
            advanceUntilIdle()
            assertTrue(firstKind.itemIds.all { it in vm.uiState.value.activeCollectedIds })

            // 切账号 acct_b 隔离进度与撤销态
            acctFlow.value = acctFlow.value.copy(activeAccountKey = "acct_b")
            advanceUntilIdle()
            assertEquals(0, vm.uiState.value.furnitureCollectedCount)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `PR 1903 living progress mutations serialize via mutex under rapid back-to-back calls`() = runTest(testDispatcher) {
        val dir = tempDir("living_mutex")
        try {
            val bundle = loadLivingBundle()
            val acctFlow = MutableStateFlow(
                AccountRegistrySnapshot(
                    activeAccountKey = "acct_a",
                    accounts = listOf(AccountProfileEntry("acct_a", 1, "A")),
                ),
            )
            val albumFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY)
            val colStore = LivingCollectionStore(File(dir, "col"))
            val vm = LivingWorkbenchViewModel(
                catalogLoader = { bundle },
                wishlistStore = WishlistStore(File(dir, "wish")),
                backpackStore = BackpackInventoryStore(File(dir, "bag")),
                cookingStore = CookingBackpackStore(File(dir, "bag")),
                craftQueueStore = CraftQueueStore(File(dir, "preset")),
                craftRuntimeStore = CraftQueueRuntimeStore(File(dir, "bag")),
                accountRegistryFlow = acctFlow,
                albumStateFlow = albumFlow,
                ioDispatcher = testDispatcher,
                computeDispatcher = testDispatcher,
                livingCollectionStore = colStore,
            )
            advanceUntilIdle()

            val firstKind = vm.uiState.value.progressKindGroups.first()
            val overlappingSet = vm.uiState.value.progressSetGroups.first { grp ->
                grp.itemIds.any { it in firstKind.itemIds }
            }
            val occupied = firstKind.itemIds.toSet() + overlappingSet.itemIds.toSet()
            val disjointIds = bundle.furnitureCatalog.items.map { it.itemId }.filter { it !in occupied }
            assertTrue(disjointIds.size >= 2)
            val toggleOnceId = disjointIds[0]
            val toggleTwiceId = disjointIds[1]
            val kindKey = "kind:${firstKind.id}"
            val setKey = "set:${overlappingSet.id}"

            // 连续背靠背发射多条变更（不插入 advanceUntilIdle），验证 progressIoMutex 严格串行化不乱序不丢失状态
            vm.applyProgressBatch(kindKey, firstKind.itemIds, ProgressBatchAction.SELECT_ALL)
            vm.applyProgressBatch(setKey, overlappingSet.itemIds, ProgressBatchAction.CLEAR_ALL)
            vm.undoProgressBatch(setKey)
            vm.toggleItemCollected(toggleOnceId)
            vm.toggleItemCollected(toggleTwiceId)
            vm.toggleItemCollected(toggleTwiceId)
            advanceUntilIdle()

            val finalCollected = vm.uiState.value.activeCollectedIds
            assertTrue("All items in firstKind must remain collected after overlapping clear+undo", firstKind.itemIds.all { it in finalCollected })
            assertTrue("Single rapid toggle must end up collected", toggleOnceId in finalCollected)
            assertFalse("Double rapid toggle must cancel out cleanly", toggleTwiceId in finalCollected)
            assertFalse(vm.uiState.value.activeProgressUndoState.canUndo(kindKey))
            assertFalse(vm.uiState.value.activeProgressUndoState.canUndo(setKey))
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `PR 1903 starsea mixed progress batch and undo commit atomically in single write`() {
        val dir = tempDir("starsea_atomic")
        try {
            val starseaCatalog = StarseaCatalog.parse(
                TestSources.resolve("src/main/assets/data/starsea.json").readText(StandardCharsets.UTF_8),
            )
            val store = StarseaProgressStore(rootDir = dir)
            val reg0 = starseaCatalog.regions[0]
            val reg0Ids = starseaCatalog.islets.filter { it.region == reg0.id }.map { it.id }
            assertTrue(reg0Ids.size >= 3)

            // 1. 直接验证 applyVisitedStates 对混合 true/false 目标仅执行一次原子写盘（revision +1）
            assertTrue(store.setVisited("acct_a", reg0Ids[0], true).writeResult.ok)
            val revBefore = store.revision.value
            val mixedRes = store.applyVisitedStates(
                accountId = "acct_a",
                targetStates = mapOf(
                    reg0Ids[0] to false,
                    reg0Ids[1] to true,
                    reg0Ids[2] to true,
                ),
            )
            assertTrue(mixedRes.writeResult.ok)
            assertEquals(revBefore + 1L, store.revision.value)
            assertEquals(setOf(reg0Ids[1], reg0Ids[2]), mixedRes.state.visitedIsletIds)
            val reloaded = StarseaProgressStore(rootDir = dir).load("acct_a")
            assertEquals(setOf(reg0Ids[1], reg0Ids[2]), reloaded.visitedIsletIds)

            // 2. ViewModel 批量全选与撤销均经单次原子写入提交，revision 各严格 +1
            val vm = StarseaWorkbenchViewModel(progressStore = store)
            vm.setCatalogs(starseaCatalog, null, "acct_a", "zh-CN", null)
            val revBeforeBatch = store.revision.value
            vm.applyVisitedProgressBatch("region:${reg0.id}", reg0Ids, ProgressBatchAction.SELECT_ALL)
            assertEquals(revBeforeBatch + 1L, store.revision.value)
            assertTrue(reg0Ids.all { it in vm.uiState.value.progress.visitedIsletIds })

            vm.undoVisitedProgressBatch("region:${reg0.id}")
            assertEquals(revBeforeBatch + 2L, store.revision.value)
            assertEquals(setOf(reg0Ids[1], reg0Ids[2]), vm.uiState.value.progress.visitedIsletIds)

            // 3. 主备双损坏阻断写入时，单次原子提交整批拒绝且不产生半写/撤销态漂移
            val corruptAcct = "acct_corrupt"
            val primary = store.fileForAccount(corruptAcct)
            primary.parentFile?.mkdirs()
            primary.writeText("{bad_primary", StandardCharsets.UTF_8)
            File(primary.parentFile, "${primary.name}.bak").writeText("{bad_backup", StandardCharsets.UTF_8)
            val blockedStore = StarseaProgressStore(rootDir = dir)
            val blockedVm = StarseaWorkbenchViewModel(progressStore = blockedStore)
            blockedVm.setCatalogs(starseaCatalog, null, corruptAcct, "zh-CN", null)
            val revBlockedBefore = blockedStore.revision.value
            blockedVm.applyVisitedProgressBatch("region:${reg0.id}", reg0Ids, ProgressBatchAction.SELECT_ALL)
            assertEquals(revBlockedBefore, blockedStore.revision.value)
            assertEquals(0, blockedVm.uiState.value.visitedCount)
            assertFalse(blockedVm.uiState.value.progressUndoState.canUndo("region:${reg0.id}"))
            assertTrue(blockedVm.uiState.value.storageErrorMessage != null)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `PR 1903 crop and starsea progress batch undo isolates accounts and invalidates overlap`() = runTest(testDispatcher) {
        // 1. CropWorkbenchViewModel
        val cropStore = CropProgressStore(rootDir = null)
        val acctFlow = MutableStateFlow(
            AccountRegistrySnapshot(
                activeAccountKey = "acct_a",
                accounts = listOf(
                    AccountProfileEntry("acct_a", 1, "A"),
                    AccountProfileEntry("acct_b", 2, "B"),
                ),
            ),
        )
        val cropVm = CropWorkbenchViewModel(
            progressStore = cropStore,
            accountRegistryFlow = acctFlow,
            ioDispatcher = testDispatcher,
            autoTick = false,
        )
        advanceUntilIdle()

        val crop0 = CropCatalog.ALL_CROPS[0]
        val crop1 = CropCatalog.ALL_CROPS[1]
        val crop0Ids = crop0.fruits.map { it.id.toString() }
        val crop1Ids = crop1.fruits.map { it.id.toString() }
        val radiantIds = CropCatalog.ALL_CROPS.flatMap { c -> c.fruits.filter { it.isRadiant }.map { it.id.toString() } }

        // 互不重叠的 crop0 与 crop1 各自保留独立原位撤销
        cropVm.applyProgressBatch("crop:${crop0.seedId}", crop0Ids, ProgressBatchAction.SELECT_ALL)
        cropVm.applyProgressBatch("crop:${crop1.seedId}", crop1Ids, ProgressBatchAction.SELECT_ALL)
        advanceUntilIdle()
        assertTrue(cropVm.uiState.value.progressUndoState.canUndo("crop:${crop0.seedId}"))
        assertTrue(cropVm.uiState.value.progressUndoState.canUndo("crop:${crop1.seedId}"))

        // 重叠分组「焕彩果王」清空 -> 两者旧撤销均失效，但焕彩撤销可用
        cropVm.applyProgressBatch("type:radiant", radiantIds, ProgressBatchAction.CLEAR_ALL)
        advanceUntilIdle()
        assertFalse(cropVm.uiState.value.progressUndoState.canUndo("crop:${crop0.seedId}"))
        assertFalse(cropVm.uiState.value.progressUndoState.canUndo("crop:${crop1.seedId}"))
        assertTrue(cropVm.uiState.value.progressUndoState.canUndo("type:radiant"))

        cropVm.undoProgressBatch("type:radiant")
        advanceUntilIdle()
        assertEquals(crop0.fruits.size + crop1.fruits.size, cropVm.uiState.value.progress.ownedCount)

        // 切至账号 B 后撤销与进度完全隔离
        cropVm.selectAccount("acct_b")
        advanceUntilIdle()
        assertEquals(0, cropVm.uiState.value.progress.ownedCount)
        assertFalse(cropVm.uiState.value.progressUndoState.canUndo("type:radiant"))

        // 2. StarseaWorkbenchViewModel
        val starseaCatalog = StarseaCatalog.parse(
            TestSources.resolve("src/main/assets/data/starsea.json").readText(StandardCharsets.UTF_8),
        )
        val starseaStore = StarseaProgressStore(rootDir = null)
        val starseaVm = StarseaWorkbenchViewModel(progressStore = starseaStore)
        starseaVm.setCatalogs(starseaCatalog, null, "acct_a", "zh-CN", null)

        val reg0 = starseaCatalog.regions[0]
        val reg1 = starseaCatalog.regions[1]
        val reg0Ids = starseaCatalog.islets.filter { it.region == reg0.id }.map { it.id }
        val reg1Ids = starseaCatalog.islets.filter { it.region == reg1.id }.map { it.id }
        val plusIds = starseaCatalog.islets.filter { it.plus }.map { it.id }

        starseaVm.applyVisitedProgressBatch("region:${reg0.id}", reg0Ids, ProgressBatchAction.SELECT_ALL)
        starseaVm.applyVisitedProgressBatch("region:${reg1.id}", reg1Ids, ProgressBatchAction.SELECT_ALL)
        assertTrue(starseaVm.uiState.value.progressUndoState.canUndo("region:${reg0.id}"))
        assertTrue(starseaVm.uiState.value.progressUndoState.canUndo("region:${reg1.id}"))

        // 单点取消其中一座岛 -> 仅受影响的星区撤销失效，另一星区保留
        starseaVm.toggleVisited(reg0Ids.first())
        assertFalse(starseaVm.uiState.value.progressUndoState.canUndo("region:${reg0.id}"))
        assertTrue(starseaVm.uiState.value.progressUndoState.canUndo("region:${reg1.id}"))

        // 整本清空 -> 撤销后恢复
        starseaVm.applyVisitedProgressBatch(
            HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY,
            starseaCatalog.islets.map { it.id },
            ProgressBatchAction.CLEAR_ALL,
        )
        assertEquals(0, starseaVm.uiState.value.visitedCount)
        assertFalse(starseaVm.uiState.value.progressUndoState.canUndo("region:${reg1.id}"))
        assertTrue(starseaVm.uiState.value.progressUndoState.canUndo(HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY))
        starseaVm.undoVisitedProgressBatch(HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY)
        assertEquals(reg0Ids.size - 1 + reg1Ids.size, starseaVm.uiState.value.visitedCount)
        assertTrue(plusIds.isNotEmpty())
    }

    @Test
    fun `PR 1903 neighbor progress batch preserves 3-state prefs met status and overlap invalidation`() {
        val catalog = loadRealNeighborCatalog()
        val prefStore = NeighborPreferenceStore(storageDir = null)
        val dirStore = NeighborDirectoryStore(rootDir = null)
        val controller = NeighborProgressBatchUndoController()
        val acct = "acct_nb"

        val nb0 = catalog.neighbors[0]
        val nb1 = catalog.neighbors[1]
        val nb0Ids = GiftReaction.entries.flatMap { r ->
            nb0.gifts.entriesFor(r).map { NeighborPrefItemRef(nb0.id, r, giftKey(it)).encodedId }
        }
        val nb1Ids = GiftReaction.entries.flatMap { r ->
            nb1.gifts.entriesFor(r).map { NeighborPrefItemRef(nb1.id, r, giftKey(it)).encodedId }
        }

        // 初始状态：nb0 未结识且全部喜好为 null（未记录）
        val (_, initialUnlocked) = collectNeighborPreferenceProgress(
            catalog.neighbors,
            dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
            prefStore.getAccountFound(acct),
        )
        assertTrue(initialUnlocked.isEmpty())

        // 1. 对未结识的 nb0 执行 CLEAR_ALL：全部喜好置为 false（未解锁），同时保持未结识！
        assertTrue(
            controller.applyBatch(
                accountId = acct,
                targetKey = "neighbor:${nb0.id}",
                itemIds = nb0Ids,
                action = ProgressBatchAction.CLEAR_ALL,
                currentUnlockedIds = initialUnlocked,
                effectiveMetIds = dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
                preferenceStore = prefStore,
                directoryStore = dirStore,
            ),
        )
        assertFalse(
            "CLEAR_ALL on unmet neighbor must NOT mark them met",
            nb0.id in dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
        )
        val firstRef0 = NeighborPrefItemRef.decode(nb0Ids.first())!!
        assertEquals(false, prefStore.getPreference(acct, firstRef0.neighborId, firstRef0.reaction, firstRef0.giftKey))

        // 撤销 nb0 CLEAR_ALL：还原回 null（未记录）！
        assertTrue(
            controller.undoBatch(
                accountId = acct,
                targetKey = "neighbor:${nb0.id}",
                currentUnlockedIds = emptySet(),
                preferenceStore = prefStore,
                directoryStore = dirStore,
            ),
        )
        assertNull(prefStore.getPreference(acct, firstRef0.neighborId, firstRef0.reaction, firstRef0.giftKey))

        // 2. 对未结识的 nb0 与 nb1 分别执行 SELECT_ALL：解锁全部喜好并自动标为已结识，且互不重叠均保留撤销
        assertTrue(
            controller.applyBatch(
                accountId = acct,
                targetKey = "neighbor:${nb0.id}",
                itemIds = nb0Ids,
                action = ProgressBatchAction.SELECT_ALL,
                currentUnlockedIds = emptySet(),
                effectiveMetIds = dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
                preferenceStore = prefStore,
                directoryStore = dirStore,
            ),
        )
        assertTrue(nb0.id in dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)))

        val (_, afterNb0Unlocked) = collectNeighborPreferenceProgress(
            catalog.neighbors,
            dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
            prefStore.getAccountFound(acct),
        )
        assertEquals(nb0Ids.size, afterNb0Unlocked.size)

        assertTrue(
            controller.applyBatch(
                accountId = acct,
                targetKey = "neighbor:${nb1.id}",
                itemIds = nb1Ids,
                action = ProgressBatchAction.SELECT_ALL,
                currentUnlockedIds = afterNb0Unlocked,
                effectiveMetIds = dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
                preferenceStore = prefStore,
                directoryStore = dirStore,
            ),
        )
        assertTrue(controller.undoStateFor(acct).canUndo("neighbor:${nb0.id}"))
        assertTrue(controller.undoStateFor(acct).canUndo("neighbor:${nb1.id}"))

        // 撤销 nb0 SELECT_ALL：还原回未记录(null)且未结识，nb1 毫发无损且保留撤销！
        val (_, afterBothUnlocked) = collectNeighborPreferenceProgress(
            catalog.neighbors,
            dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
            prefStore.getAccountFound(acct),
        )
        assertTrue(
            controller.undoBatch(
                accountId = acct,
                targetKey = "neighbor:${nb0.id}",
                currentUnlockedIds = afterBothUnlocked,
                preferenceStore = prefStore,
                directoryStore = dirStore,
            ),
        )
        assertFalse(nb0.id in dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)))
        assertNull(prefStore.getPreference(acct, firstRef0.neighborId, firstRef0.reaction, firstRef0.giftKey))
        assertTrue(nb1.id in dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)))
        assertTrue(controller.undoStateFor(acct).canUndo("neighbor:${nb1.id}"))

        // 重叠反应组（LOVE）清空 -> 较早的 nb1 撤销自动失效
        val allLoveIds = catalog.neighbors.flatMap { nb ->
            nb.gifts.entriesFor(GiftReaction.LOVE).map { NeighborPrefItemRef(nb.id, GiftReaction.LOVE, giftKey(it)).encodedId }
        }
        val (_, beforeLoveClear) = collectNeighborPreferenceProgress(
            catalog.neighbors,
            dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
            prefStore.getAccountFound(acct),
        )
        assertTrue(
            controller.applyBatch(
                accountId = acct,
                targetKey = "reaction:love",
                itemIds = allLoveIds,
                action = ProgressBatchAction.CLEAR_ALL,
                currentUnlockedIds = beforeLoveClear,
                effectiveMetIds = dirStore.load(acct).effectiveMetIds(prefStore.getAccountFound(acct)),
                preferenceStore = prefStore,
                directoryStore = dirStore,
            ),
        )
        assertFalse(controller.undoStateFor(acct).canUndo("neighbor:${nb1.id}"))
        assertTrue(controller.undoStateFor(acct).canUndo("reaction:love"))
    }
}
