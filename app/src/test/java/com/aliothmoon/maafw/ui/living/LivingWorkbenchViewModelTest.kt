package com.aliothmoon.maafw.ui.living

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.HeldCount
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeStore
import com.aliothmoon.maafw.living.CraftQueueStore
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.WishPreferredWay
import com.aliothmoon.maafw.living.WishlistStore
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumSubCategoryRecord
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.nio.charset.StandardCharsets
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import kotlinx.serialization.decodeFromString
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 生活与制造总工作台 ViewModel 定向单元测试（零 Robolectric，直读仓库内置真实资产 JSON）。
 * 覆盖 4 大页签状态联动：图鉴拼音/礼盒分组/收集态、账号隔离愿望单与批量导入、6 页签与 104 材料库存手调与缺料高亮、
 * 制造队列 1–99 数量/排序/预设/收益试算与标准 `PetitCraftQueue` 载荷导出。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class LivingWorkbenchViewModelTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private val testDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    private fun loadRealBundle(): LivingWorkbenchCatalogBundle {
        val furnFile = TestSources.resolve("src/main/assets/data/furniture.json")
        val clothFile = TestSources.resolve("src/main/assets/data/clothing.json")
        val cookFile = TestSources.resolve("src/main/assets/data/cooking_details.json")
        val harvestFile = TestSources.resolve("src/main/assets/data/harvest_catalog.json")
        return LivingWorkbenchCatalogBundle(
            furnitureCatalog = LivingCatalog.fromFile(LivingCatalogId.FURNITURE, furnFile),
            clothingCatalog = LivingCatalog.fromFile(LivingCatalogId.CLOTHING, clothFile),
            craftCatalog = CraftMaterialCatalog.fromFiles(
                furnitureFile = furnFile,
                cookingDetailsFile = cookFile,
                harvestCatalogFile = harvestFile,
            ),
            cookingCatalog = CookingDetailsCatalog.fromJson(cookFile.readText(StandardCharsets.UTF_8)),
        )
    }

    private data class TestHarness(
        val vm: LivingWorkbenchViewModel,
        val wishlistStore: WishlistStore,
        val backpackStore: BackpackInventoryStore,
        val cookingStore: CookingBackpackStore,
        val craftQueueStore: CraftQueueStore,
        val craftRuntimeStore: CraftQueueRuntimeStore,
        val accountFlow: MutableStateFlow<AccountRegistrySnapshot>,
        val albumFlow: MutableStateFlow<AlbumProgressSnapshot>,
        val bundle: LivingWorkbenchCatalogBundle,
    )

    private fun createHarness(
        initialAlbum: AlbumProgressSnapshot = AlbumProgressSnapshot.EMPTY,
        initialRegistry: AccountRegistrySnapshot = AccountRegistrySnapshot(
            activeAccountKey = "acct_alpha",
            accounts = listOf(
                AccountProfileEntry(accountKey = "acct_alpha", slotNumber = 1, alias = "Alpha"),
                AccountProfileEntry(accountKey = "acct_beta", slotNumber = 2, alias = "Beta"),
            ),
        ),
    ): TestHarness {
        val bundle = loadRealBundle()
        val wishlistDir = tempFolder.newFolder("wishlist_${System.nanoTime()}")
        val bagDir = tempFolder.newFolder("bag_${System.nanoTime()}")
        val craftPresetDir = tempFolder.newFolder("presets_${System.nanoTime()}")

        val wishlistStore = WishlistStore(wishlistDir)
        val backpackStore = BackpackInventoryStore(bagDir, clock = { 10_000L })
        val cookingStore = CookingBackpackStore(bagDir, clock = { 10_000L })
        val craftQueueStore = CraftQueueStore(craftPresetDir)
        val craftRuntimeStore = CraftQueueRuntimeStore(bagDir, clock = { 10_000L })
        val accountFlow = MutableStateFlow(initialRegistry)
        val albumFlow = MutableStateFlow(initialAlbum)

        val vm = LivingWorkbenchViewModel(
            catalogLoader = { bundle },
            wishlistStore = wishlistStore,
            backpackStore = backpackStore,
            cookingStore = cookingStore,
            craftQueueStore = craftQueueStore,
            craftRuntimeStore = craftRuntimeStore,
            accountRegistryFlow = accountFlow,
            albumStateFlow = albumFlow,
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { 1_700_000_000_000L },
        )
        return TestHarness(
            vm = vm,
            wishlistStore = wishlistStore,
            backpackStore = backpackStore,
            cookingStore = cookingStore,
            craftQueueStore = craftQueueStore,
            craftRuntimeStore = craftRuntimeStore,
            accountFlow = accountFlow,
            albumFlow = albumFlow,
            bundle = bundle,
        )
    }

    @Test
    fun tab1CatalogSupportsFurnitureClothingSwitchPinyinSearchGiftBoxWayGroupsAndCollectedFilter() = runTest(testDispatcher) {
        val album = AlbumProgressSnapshot(
            extendedCategories = mapOf(
                "furniture" to AlbumMajorCategoryRecord(
                    major = "furniture",
                    subCategories = mapOf(
                        "other" to AlbumSubCategoryRecord(
                            subName = "工具台",
                            collected = 1,
                            total = 10,
                            unlockedNames = listOf("手工图桌"),
                        ),
                    ),
                ),
            ),
        )
        val h = createHarness(initialAlbum = album)
        advanceUntilIdle()

        val initial = h.vm.uiState.value
        assertFalse(initial.loading)
        assertEquals(1055, initial.furnitureTotal)
        assertEquals(776, initial.clothingTotal)
        assertEquals(1, initial.furnitureCollectedCount)
        assertEquals(1055, initial.filteredCatalogRows.size)

        // 拼音首字母检索「手工图桌」
        h.vm.updateCatalogFilter { it.copy(query = "sgtz") }
        advanceUntilIdle()
        assertTrue(h.vm.uiState.value.filteredCatalogRows.any { it.item.name == "手工图桌" && it.collected })

        // 仅看已收集
        h.vm.updateCatalogFilter { it.copy(query = "", collection = LivingCollectionFilter.COLLECTED) }
        advanceUntilIdle()
        assertEquals(listOf("手工图桌"), h.vm.uiState.value.filteredCatalogRows.map { it.item.name })

        // 重置后筛选创想礼盒分组 -> 细分塔法创想礼盒·一（凉草套 12 件全部命中）
        h.vm.resetCatalogFilters()
        h.vm.updateCatalogFilter { it.copy(wayGroup = "boxes") }
        advanceUntilIdle()
        val boxesOpt = h.vm.uiState.value.wayOptions.first { it.group == "boxes" }
        assertTrue(boxesOpt.hasSubWays)
        h.vm.updateCatalogFilter { it.copy(subWay = "塔法创想礼盒·一") }
        advanceUntilIdle()
        val taffehItems = h.vm.uiState.value.filteredCatalogRows
        assertTrue(taffehItems.isNotEmpty())
        assertTrue(taffehItems.all { it.isGiftBoxItem && "塔法创想礼盒·一" in it.item.ways })

        // 切换至服饰图鉴并用拼音搜索「菱纹双纽毛衣」
        h.vm.selectCatalog(LivingCatalogId.CLOTHING)
        advanceUntilIdle()
        assertEquals(776, h.vm.uiState.value.filteredCatalogRows.size)
        h.vm.updateCatalogFilter { it.copy(query = "lwsnmy") }
        advanceUntilIdle()
        assertTrue(h.vm.uiState.value.filteredCatalogRows.any { it.item.name == "菱纹双纽毛衣" })
    }

    @Test
    fun tab2WishlistIsolatesByAccountAggregatesCurrenciesAndBatchImportsToCraftQueue() = runTest(testDispatcher) {
        val h = createHarness()
        advanceUntilIdle()

        val tableId = h.bundle.furnitureCatalog.items.first { it.name == "手工图桌" }.itemId
        val sweaterId = h.bundle.clothingCatalog.items.first { it.name == "菱纹双纽毛衣" }.itemId
        val glennPrice = h.bundle.clothingCatalog.byId[sweaterId]!!.glenn!!

        // 账号 Alpha 添加 2 个手工图桌（可制作）+ 3 件菱纹双纽毛衣（格连商店碎钱）
        h.vm.setWishlistItemCount(tableId, 2)
        h.vm.setWishlistItemCount(sweaterId, 3)
        advanceUntilIdle()

        val alphaState = h.vm.uiState.value
        assertEquals(2, alphaState.wishTotalDistinct)
        assertEquals(1, alphaState.craftableWishCount)
        val coinTotal = alphaState.wishCurrencyTotals.firstOrNull { it.currency == WishlistStore.COINS }
        assertNotNull(coinTotal)
        assertEquals(glennPrice * 3, coinTotal!!.amount)

        // 切换至账号 Beta 确认愿望单完全隔离
        h.vm.selectWishlistAccount("acct_beta")
        advanceUntilIdle()
        assertEquals(0, h.vm.uiState.value.wishTotalDistinct)

        // 切回账号 Alpha 并将可制作家具一键导入制造队列（先在背包放 1 个成品以验证 deductStock）
        h.vm.selectWishlistAccount("acct_alpha")
        h.backpackStore.applyScanResult(BagSectionId.FURNITURE, mapOf(tableId to 1), unknown = 0, whole = true)
        advanceUntilIdle()

        h.vm.openWishImportPreview()
        advanceUntilIdle()
        val draft = h.vm.uiState.value.wishImportDraft
        assertNotNull(draft)
        assertTrue(draft!!.canDeduct)
        h.vm.updateWishImportDraft { it.toggleDeduct() }
        h.vm.confirmWishImport(replace = false)
        advanceUntilIdle()

        // 原愿望 2 件，扣除背包已确认 1 件后，制造队列导入 1 件
        val queue = h.vm.uiState.value.craftQueueRows
        assertEquals(1, queue.size)
        assertEquals(tableId, queue[0].entry.id)
        assertEquals(1, queue[0].entry.count)
        assertEquals(1, h.craftRuntimeStore.state.value.entries.single().count)
        assertEquals(1, h.craftQueueStore.loadQueue().single().count)
    }

    @Test
    fun tab3BackpackAnd104MaterialsRouteEditsAndHighlightQueueDeficits() = runTest(testDispatcher) {
        val h = createHarness()
        advanceUntilIdle()

        // 104 种手工材料全部载入
        assertEquals(104, h.vm.uiState.value.totalCraftMaterials)

        // 把手工图桌（需要碎木 30104 ×5）加入队列做 3 件 -> 共需 15 碎木
        val tableId = h.bundle.furnitureCatalog.items.first { it.name == "手工图桌" }.itemId
        h.vm.enqueueCraftItem(tableId, 3)
        advanceUntilIdle()

        // 手动设置碎木(PLANTING)为 6 -> 确认缺 9 个并被标记 isShort=true
        h.vm.editMaterialCount("30104", 6)
        // 手动设置步甲虫(CREATURES)为 4、白百合(INGREDIENTS)为 8
        h.vm.editMaterialCount("44053", 4)
        h.vm.editMaterialCount("50195", 8)
        advanceUntilIdle()

        val woodRow = h.vm.uiState.value.materialStockRows.first { it.material.id == "30104" }
        assertEquals(HeldCount.exact(6), woodRow.held)
        assertEquals(15, woodRow.queueNeed)
        assertEquals(9, woodRow.shortBy)
        assertTrue(woodRow.isShort)
        assertEquals(1, h.vm.uiState.value.shortCraftMaterials)

        // 验证路由落盘到对应 Store
        assertEquals(6, h.backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(4, h.backpackStore.state.value[BagSectionId.CREATURES]?.items?.get("44053"))
        assertEquals(listOf(8), h.cookingStore.state.value.ingredients["50195"])

        // 开启「仅看缺料」只显示碎木
        h.vm.toggleStockMissingOnly()
        advanceUntilIdle()
        assertEquals(listOf("30104"), h.vm.uiState.value.materialStockRows.map { it.material.id })

        // 切换 6 页签背包视图查看 PLANTING 页签解析出的物品名与数量
        h.vm.selectStockSubMode(LivingStockSubMode.BACKPACK_TABS)
        h.vm.selectBagSection(BagSectionId.PLANTING)
        advanceUntilIdle()
        val bagRow = h.vm.uiState.value.bagSectionRows.first { it.itemId == "30104" }
        assertEquals("碎木", bagRow.displayName)
        assertEquals(6, bagRow.count)
        assertTrue(bagRow.edited)
    }

    @Test
    fun tab4CraftQueueClamps1To99ReordersPresetsProfitRanksAndBuildsStandardLaunchJson() = runTest(testDispatcher) {
        val h = createHarness()
        advanceUntilIdle()

        // 收益榜按单件利润降序排列
        val ranks = h.vm.uiState.value.profitRankingRows
        assertTrue(ranks.size > 100)
        for (i in 1..<minOf(ranks.size, 30)) {
            assertTrue(ranks[i - 1].profit.profit >= ranks[i].profit.profit)
        }

        val firstId = ranks[0].item.id
        val secondId = ranks[1].item.id
        assertNull(h.vm.buildCraftQueuePayloadJson())

        // 添加两项并校验数量钳制到 1..99
        h.vm.enqueueCraftItem(firstId, 5)
        h.vm.enqueueCraftItem(secondId, 200) // 超出 99 应钳制为 99
        advanceUntilIdle()

        var rows = h.vm.uiState.value.craftQueueRows
        assertEquals(listOf(firstId, secondId), rows.map { it.entry.id })
        assertEquals(5, rows[0].entry.count)
        assertEquals(99, rows[1].entry.count)
        assertNotNull(h.vm.uiState.value.craftEarnings.total)

        // 调整数量下界钳制为 1，再上移第二项到队首
        h.vm.setCraftItemCount(secondId, 0)
        h.vm.moveCraftItem(secondId, -1)
        advanceUntilIdle()

        rows = h.vm.uiState.value.craftQueueRows
        assertEquals(listOf(secondId, firstId), rows.map { it.entry.id })
        assertEquals(1, rows[0].entry.count)

        // 保存为预设、清空队列、再从预设恢复
        h.vm.saveCurrentQueueAsPreset("DailyProfit")
        h.vm.clearCraftQueue()
        advanceUntilIdle()
        assertTrue(h.vm.uiState.value.craftQueueRows.isEmpty())
        assertTrue("DailyProfit" in h.vm.uiState.value.presets)

        h.vm.loadPresetIntoQueue("DailyProfit", replace = true)
        advanceUntilIdle()
        assertEquals(listOf(secondId, firstId), h.vm.uiState.value.craftQueueRows.map { it.entry.id })

        // 校验输出的标准 PetitCraftQueue JSON 载荷（完全对齐 C++ CraftPlan::parse_value 契约）
        val rawJson = h.vm.buildCraftQueuePayloadJson()
        assertNotNull(rawJson)
        val decoded = AppJson.Lenient.decodeFromString<PetitCraftQueuePayload>(rawJson!!)
        assertTrue(decoded.session.matches(Regex("^[a-zA-Z0-9_-]{1,64}$")))
        assertEquals("acct_alpha", decoded.accountKey)
        assertEquals(2, decoded.queue.size)
        assertEquals(secondId, decoded.queue[0].id)
        assertEquals(ranks[1].item.name, decoded.queue[0].name)
        assertEquals(1, decoded.queue[0].count)
        assertEquals(firstId, decoded.queue[1].id)
        assertEquals(ranks[0].item.name, decoded.queue[1].name)
        assertEquals(5, decoded.queue[1].count)

        // 验证移除单项
        h.vm.removeCraftItem(secondId)
        advanceUntilIdle()
        assertEquals(listOf(firstId), h.vm.uiState.value.craftQueueRows.map { it.entry.id })
    }

    @Test
    fun rebuildStatePreservesConcurrentSyncUiStateAndDefaultAccountEmitsBlankWireKey() = runTest(testDispatcher) {
        val defaultRegistry = AccountRegistrySnapshot(
            activeAccountKey = com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_ACCOUNT_KEY,
            accounts = listOf(
                AccountProfileEntry(
                    accountKey = com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_ACCOUNT_KEY,
                    slotNumber = 0,
                    alias = "默认",
                ),
            ),
        )
        val h = createHarness(initialRegistry = defaultRegistry)
        advanceUntilIdle()

        val tableId = h.bundle.furnitureCatalog.items.first { it.name == "手工图桌" }.itemId

        // 触发一次异步 rebuildState 后立即连续更改同步 UI 状态（页签、详情弹窗、搜索词），确认旧快照不覆写新状态
        h.vm.updateCatalogFilter { it.copy(query = "sgtz") }
        h.vm.selectTab(LivingWorkbenchTab.CRAFT_QUEUE)
        h.vm.openItemDetail(tableId)
        h.vm.updateCatalogFilter { it.copy(query = "手工") }
        advanceUntilIdle()

        val state = h.vm.uiState.value
        assertEquals(LivingWorkbenchTab.CRAFT_QUEUE, state.activeTab)
        assertEquals(tableId, state.detailItemId)
        assertEquals("手工", state.catalogFilter.query)
        assertTrue(state.filteredCatalogRows.any { it.item.itemId == tableId })

        // 默认账号 "default" 下导出 PetitCraftQueue 载荷时 account_key 必须为空串
        h.vm.enqueueCraftItem(tableId, 2)
        advanceUntilIdle()
        val rawJson = h.vm.buildCraftQueuePayloadJson()
        assertNotNull(rawJson)
        val decoded = AppJson.Lenient.decodeFromString<PetitCraftQueuePayload>(rawJson!!)
        assertEquals("", decoded.accountKey)
    }

    @Test
    fun wishlistAccountSwitchGuardsStaleAsyncWritesAndReplaceEntriesIsAtomic() = runTest(testDispatcher) {
        val h = createHarness()
        advanceUntilIdle()

        val tableId = h.bundle.furnitureCatalog.items.first { it.name == "手工图桌" }.itemId
        val sweaterId = h.bundle.clothingCatalog.items.first { it.name == "菱纹双纽毛衣" }.itemId

        // 在账号 Alpha 发起异步写入的同时立即切换到账号 Beta，不得将 Alpha 的愿望单写回污染 Beta 的 UI 状态
        h.vm.setWishlistItemCount(tableId, 3)
        h.vm.selectWishlistAccount("acct_beta")
        advanceUntilIdle()

        assertEquals("acct_beta", h.vm.uiState.value.wishlistAccountId)
        assertEquals(0, h.vm.uiState.value.wishTotalDistinct)
        // 切回 Alpha 确认原写入已正常落盘在 Alpha 名下
        h.vm.selectWishlistAccount("acct_alpha")
        advanceUntilIdle()
        assertEquals(1, h.vm.uiState.value.wishTotalDistinct)

        // 验证 CraftQueueRuntimeStore.replaceEntries 单次原子替换且保留会话记账
        val firstId = h.bundle.craftCatalog.items.first { it.canCraft }.id
        val secondId = h.bundle.craftCatalog.items.first { it.canCraft && it.id != firstId }.id
        assertTrue(h.craftRuntimeStore.beginSession("sess_keep", "run_1").isSuccess)
        assertTrue(h.craftRuntimeStore.atLeastCrafts(firstId, 4).isSuccess)
        val replaced = h.craftRuntimeStore.replaceEntries(
            listOf(
                com.aliothmoon.maafw.crafting.CraftQueueEntry(secondId, 7),
                com.aliothmoon.maafw.crafting.CraftQueueEntry(firstId, 0),
                com.aliothmoon.maafw.crafting.CraftQueueEntry(sweaterId, 2),
            ),
        )
        assertTrue(replaced.isSuccess)
        val st = replaced.getOrThrow()
        assertEquals(listOf(secondId, sweaterId), st.entries.map { it.id })
        assertEquals(listOf(7, 2), st.entries.map { it.count })
        assertEquals("sess_keep", st.unsettled?.session)
    }
}
