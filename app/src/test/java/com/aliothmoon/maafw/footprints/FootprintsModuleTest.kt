package com.aliothmoon.maafw.footprints

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.ui.footprints.FootprintsHandbookViewModel
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import java.io.File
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
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * PR #1947 常驻足迹全链路单元测试：
 * 1. `FootprintsCatalog` 真实 `assets/data/footprints.json` 目录完整性（16 组 78 项 254 档、77,100 足迹、779 露卡、13 隐藏）；
 * 2. `FootprintsProgressStore` 扫描核验、低读数保留已过档、部分扫描保旧、模糊可领取、账号隔离脱敏路径、排序独立持久化与双损坏保护；
 * 3. `FootprintsRecommendationEngine` `ratio | gap | luca` 排序、下一档总奖励、旧读数隔离、隐藏折叠与路线/分组联动；
 * 4. `FootprintsHandbookViewModel` 手动记档、推荐切换、多账号隔离与筛选清空原位撤销。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class FootprintsModuleTest {

    private val testDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    private fun loadRealCatalog(): FootprintsCatalog =
        FootprintsCatalog.fromFile(TestSources.resolve("src/main/assets/data/footprints.json"))

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    @Test
    fun `real footprints json matches upstream 16 groups 78 items 254 tiers and totals`() {
        val catalog = loadRealCatalog()
        assertEquals(78, catalog.totalAchievements)
        assertEquals(16, catalog.groups.size)
        assertEquals(254, catalog.totalStages)
        assertEquals(77_100L, catalog.totalFootprints)
        assertEquals(779L, catalog.totalLuca)
        assertEquals(13, catalog.secretCount)
        assertEquals(6, catalog.roads.size)

        for (goal in catalog.achievements) {
            var prevTarget = 0L
            val seenLuca = HashSet<Long>()
            for (tier in goal.tiers) {
                assertTrue("${goal.key} tier target must strictly increase", tier.target > prevTarget)
                assertTrue("${goal.key} tier luca must be unique", seenLuca.add(tier.luca))
                prevTarget = tier.target
            }
        }
    }

    @Test
    fun `resolveObservation mirrors upstream ready ambiguity and threshold guards`() {
        val catalog = loadRealCatalog()
        val fp001 = catalog.byKey.getValue("FP001")

        // 明确奖励可唯一锁定第 2 档可领取
        val ready = FootprintsProgressStore.resolveObservation(
            obs = FootprintScanObservation(key = "FP001", ready = true, points = 300, luca = 2),
            goal = fp001,
            old = null,
            atIso = "2027-01-02T00:00:00Z",
        )
        assertNotNull(ready)
        assertEquals(FootprintCardState.READY, ready!!.state)
        assertEquals(2, ready.stage)
        assertEquals(1, ready.cleared)
        assertNull(ready.current)

        // 仅凭 points=300 匹配第 2、3 两档时不可猜测档位（stage=null）
        val uncertain = FootprintsProgressStore.resolveObservation(
            obs = FootprintScanObservation(key = "FP001", ready = true, points = 300),
            goal = fp001,
            old = null,
            atIso = "2027-01-02T00:00:00Z",
        )
        assertNotNull(uncertain)
        assertEquals(FootprintCardState.READY, uncertain!!.state)
        assertNull(uncertain.stage)

        // 明确 current/target/points/luca 解析为第 3 档进行中
        val progress = FootprintsProgressStore.resolveObservation(
            obs = FootprintScanObservation(key = "FP001", current = 52, target = 100, points = 300, luca = 3),
            goal = fp001,
            old = null,
            atIso = "2027-01-02T00:00:00Z",
        )
        assertNotNull(progress)
        assertEquals(FootprintCardState.PROGRESS, progress!!.state)
        assertEquals(3, progress.stage)
        assertEquals(2, progress.cleared)
        assertEquals(52L, progress.current)

        // 冲突奖励或 current >= target 必拒收
        assertNull(
            FootprintsProgressStore.resolveObservation(
                obs = FootprintScanObservation(key = "FP001", current = 52, target = 100, luca = 2),
                goal = fp001,
                old = null,
                atIso = "2027-01-02T00:00:00Z",
            ),
        )
        assertNull(
            FootprintsProgressStore.resolveObservation(
                obs = FootprintScanObservation(key = "FP001", current = 50, target = 50),
                goal = fp001,
                old = null,
                atIso = "2027-01-02T00:00:00Z",
            ),
        )

        // 合法盖章日期标记全档已过
        val stamped = FootprintsProgressStore.resolveObservation(
            obs = FootprintScanObservation(key = "FP001", stamp = "2027-01-01"),
            goal = fp001,
            old = progress,
            atIso = "2027-01-02T00:00:00Z",
        )
        assertNotNull(stamped)
        assertEquals(FootprintCardState.STAMPED, stamped!!.state)
        assertEquals(fp001.stageCount, stamped.cleared)
        assertEquals("2027-01-01", stamped.stamp)

        // 非法盖章日期拒收
        assertNull(
            FootprintsProgressStore.resolveObservation(
                obs = FootprintScanObservation(key = "FP001", stamp = "2027-13-45"),
                goal = fp001,
                old = null,
                atIso = "2027-01-02T00:00:00Z",
            ),
        )
    }

    @Test
    fun `store preserves cleared stage on lower counter isolates accounts and blocks dual corruption`() {
        val catalog = loadRealCatalog()
        val dir = tempDir("fp_store")
        try {
            var now = 1_735_776_000_000L
            val store = FootprintsProgressStore(rootDir = dir, catalogProvider = { catalog }, clock = { now })
            val accountRaw = "CN:500000001"

            // 文件路径绝不泄露明文 UID
            val file = store.fileForAccount(accountRaw)
            assertFalse("Filename must not expose raw UID", file.absolutePath.contains("500000001"))

            // 首次扫描记录 FP075(14/20, lit=1) 与 FP038(0/10)
            val r1 = store.mergeScanReport(
                accountId = accountRaw,
                report = FootprintScanReport(
                    cards = listOf(
                        FootprintScanObservation(key = "FP075", current = 14, target = 20, lit = 1),
                        FootprintScanObservation(key = "FP038", current = 0, target = 10),
                    ),
                    session = "first",
                ),
                catalog = catalog,
            )
            assertTrue(r1.accepted)
            assertEquals(1, r1.book.cards["FP075"]?.cleared)
            assertEquals(14L, r1.book.cards["FP075"]?.current)
            // 落盘 JSON 正文与内存快照账号键同样严格脱敏，绝不出现原始明文 UID
            assertTrue("Stored book accountId must be sanitized fp_ hash", r1.book.accountId.startsWith("fp_"))
            val writtenJson = file.readText(Charsets.UTF_8)
            assertFalse("JSON payload must not expose raw UID", writtenJson.contains("500000001"))
            assertFalse("JSON payload must not expose raw account string", writtenJson.contains(accountRaw))

            // 排序偏好独立保存，不受后续扫描覆盖
            assertTrue(store.setSortOrder(accountRaw, FootprintSortOrder.LUCA).applied)

            // 二次部分扫描：FP075 数值降至 3/20，保留 cleared=1；FP038 未覆盖保留旧卡但不入 seen
            now += 1_000L
            val r2 = store.mergeScanReport(
                accountId = accountRaw,
                report = FootprintScanReport(
                    cards = listOf(FootprintScanObservation(key = "FP075", current = 3, target = 20, lit = 1)),
                    session = "second",
                ),
                catalog = catalog,
            )
            assertTrue(r2.accepted)
            assertEquals(3L, r2.book.cards["FP075"]?.current)
            assertEquals(1, r2.book.cards["FP075"]?.cleared)
            assertEquals(0L, r2.book.cards["FP038"]?.current)
            assertEquals(setOf("FP075"), r2.book.scan?.seen)
            assertEquals(FootprintSortOrder.LUCA, r2.book.sort)

            // 重复 session 幂等不改写
            val dup = store.mergeScanReport(
                accountId = accountRaw,
                report = FootprintScanReport(
                    cards = listOf(FootprintScanObservation(key = "FP075", current = 7, target = 20)),
                    session = "second",
                ),
                catalog = catalog,
            )
            assertTrue(dup.accepted)
            assertEquals(3L, dup.book.cards["FP075"]?.current)

            // 试图倒退档位（target=10 < cleared=1）记入 unclear 且保留原卡片
            val bad = store.mergeScanReport(
                accountId = accountRaw,
                report = FootprintScanReport(
                    cards = listOf(FootprintScanObservation(key = "FP075", current = 3, target = 10)),
                    session = "bad",
                ),
                catalog = catalog,
            )
            assertTrue(bad.accepted)
            assertTrue("FP075" in bad.book.scan?.unclear.orEmpty())
            assertEquals(3L, bad.book.cards["FP075"]?.current)
            assertEquals(1, bad.book.cards["FP075"]?.cleared)

            // 账号不确定直接拒收
            val unsure = store.mergeScanReport(
                accountId = accountRaw,
                report = FootprintScanReport(cards = emptyList(), certain = false),
                catalog = catalog,
            )
            assertFalse(unsure.accepted)
            assertEquals(FootprintScanRejectReason.UNSURE_ACCOUNT, unsure.rejectReason)

            // 重载持久化验证 + 另一账号隔离（标准 acct_<16-hex> 与 default 保留规范键）
            val reloadedStore = FootprintsProgressStore(rootDir = dir, catalogProvider = { catalog }, clock = { now })
            assertEquals(FootprintSortOrder.LUCA, reloadedStore.load(accountRaw).sort)
            assertEquals(3L, reloadedStore.load(accountRaw).cards["FP075"]?.current)
            assertTrue(reloadedStore.load(accountRaw).accountId.startsWith("fp_"))
            assertEquals("acct_0000000000000002", reloadedStore.load("acct_0000000000000002").accountId)
            assertEquals("default", reloadedStore.load("default").accountId)
            assertTrue(reloadedStore.load("acct_0000000000000002").cards.isEmpty())

            // 主备双损坏 fail-closed 保护与显式重置解除（且显式重置落盘亦绝不回写明文 UID）
            val corruptAcct = "acct_0000000000000003"
            val primary = reloadedStore.fileForAccount(corruptAcct)
            primary.parentFile?.mkdirs()
            primary.writeText("{bad_primary", Charsets.UTF_8)
            File(primary.parentFile, "${primary.name}.bak").writeText("{bad_backup", Charsets.UTF_8)
            val corruptStore = FootprintsProgressStore(rootDir = dir, catalogProvider = { catalog }, clock = { now })
            corruptStore.load(corruptAcct)
            assertTrue(corruptStore.isPersistBlocked(corruptAcct))
            assertFalse(corruptStore.setSortOrder(corruptAcct, FootprintSortOrder.GAP).applied)
            assertTrue(corruptStore.clearAndUnblock(corruptAcct).ok)
            assertFalse(corruptStore.isPersistBlocked(corruptAcct))
            assertTrue(corruptStore.setSortOrder(corruptAcct, FootprintSortOrder.GAP).applied)
            assertTrue(reloadedStore.clearAndUnblock(accountRaw).ok)
            assertFalse(
                "Cleared JSON payload must not expose raw UID",
                file.readText(Charsets.UTF_8).contains("500000001"),
            )
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `recommendation engine ranks ratio gap luca excludes old readings and folds hidden entries`() {
        val catalog = loadRealCatalog()
        val store = FootprintsProgressStore(rootDir = null, catalogProvider = { catalog })

        // 未扫描态：默认折叠全部 13 项隐藏成就，交叉计数仍保留全目录统计
        val emptyJournal = FootprintsRecommendationEngine.buildJournal(catalog, null)
        val defaultBrowse = FootprintsRecommendationEngine.browse(emptyJournal, FootprintBrowseFilter.DEFAULT)
        assertEquals(13, defaultBrowse.foldedHiddenCount)
        assertTrue(defaultBrowse.canRevealHidden)
        assertEquals(78 - 13, defaultBrowse.items.size)
        assertEquals(78, defaultBrowse.statusCounts[FootprintRowStatus.UNKNOWN])

        // 展开隐藏或按可见性筛选隐藏成就时不再折叠
        val revealed = FootprintsRecommendationEngine.browse(
            emptyJournal,
            FootprintBrowseFilter(revealHidden = true),
        )
        assertEquals(78, revealed.items.size)
        assertEquals(0, revealed.foldedHiddenCount)
        val onlySecret = FootprintsRecommendationEngine.browse(
            emptyJournal,
            FootprintBrowseFilter(visibilities = HandbookMultiSelection(included = setOf(FootprintVisibility.SECRET))),
        )
        assertEquals(13, onlySecret.items.size)

        // 构造 3 项进行中 + 1 项旧读数 + 1 项已盖章：
        // FP001 tier1 (target 25, 200pts, 1 luca): current=20 -> ratio=0.80, gap=5, luca=1
        // FP002 tier3 (target 45, 400pts, 3 luca): current=27 -> ratio=0.60, gap=18, luca=3
        // FP004 tier1 (target 25, 200pts, 1 luca): current=23 -> ratio=0.92, gap=2, luca=1
        // FP005 (旧读数，不在本轮 seen 中) -> 绝不能进入推荐！
        // FP003 (已盖章) -> cardReward 为 null
        store.mergeScanReport(
            accountId = "default",
            report = FootprintScanReport(
                cards = listOf(FootprintScanObservation(key = "FP005", current = 10, target = 15)),
                session = "old_scan",
            ),
            catalog = catalog,
        )
        val merged = store.mergeScanReport(
            accountId = "default",
            report = FootprintScanReport(
                cards = listOf(
                    FootprintScanObservation(key = "FP001", current = 20, target = 25),
                    FootprintScanObservation(key = "FP002", current = 27, target = 45),
                    FootprintScanObservation(key = "FP004", current = 23, target = 25),
                    FootprintScanObservation(key = "FP003", stamp = "2027-01-01"),
                ),
                session = "fresh_scan",
            ),
            catalog = catalog,
        )
        val journal = FootprintsRecommendationEngine.buildJournal(catalog, merged.book)
        val fp005Row = journal.rows.first { it.item.key == "FP005" }
        val fp003Row = journal.rows.first { it.item.key == "FP003" }
        assertEquals(FootprintRowStatus.OLD, fp005Row.status)
        assertEquals(FootprintRowStatus.STAMPED, fp003Row.status)
        assertNull(fp003Row.cardReward)

        val byRatio = FootprintsRecommendationEngine.recommend(journal.rows, FootprintSortOrder.RATIO)
        assertEquals(listOf("FP004", "FP001", "FP002"), byRatio.items.map { it.item.key })
        assertEquals(FootprintRewardSummary(footprints = 800L, luca = 5L), byRatio.nextStageRewards)

        val byGap = FootprintsRecommendationEngine.recommend(journal.rows, FootprintSortOrder.GAP)
        assertEquals(listOf("FP004", "FP001", "FP002"), byGap.items.map { it.item.key })

        val byLuca = FootprintsRecommendationEngine.recommend(journal.rows, FootprintSortOrder.LUCA)
        assertEquals(listOf("FP002", "FP004", "FP001"), byLuca.items.map { it.item.key })

        // 路线与分组联动裁剪
        val firstRoad = catalog.roads.first()
        val otherGroup = catalog.groups.first { it.road != firstRoad }.groupNo
        val pruned = FootprintsRecommendationEngine.pruneGroupsForRoads(
            catalog = catalog,
            filter = FootprintBrowseFilter(
                roads = HandbookMultiSelection(included = setOf(firstRoad)),
                groups = HandbookMultiSelection(included = setOf(otherGroup)),
            ),
        )
        assertTrue(pruned.groups.isEmpty)
    }

    @Test
    fun `viewModel supports manual progress recommendation mode account switch and undo clear`() = runTest(testDispatcher) {
        val catalog = loadRealCatalog()
        val store = FootprintsProgressStore(rootDir = null, catalogProvider = { catalog })
        val accountsFlow = MutableStateFlow(
            AccountRegistrySnapshot(
                activeAccountKey = "acct_00000000000000a1",
                accounts = listOf(
                    AccountProfileEntry("acct_00000000000000a1", 1, "A1"),
                    AccountProfileEntry("acct_00000000000000b2", 2, "B2"),
                ),
            ),
        )
        val vm = FootprintsHandbookViewModel(
            catalogLoader = { catalog },
            progressStore = store,
            accountRegistryFlow = accountsFlow,
            ioDispatcher = testDispatcher,
            clock = { 1_735_776_000_000L },
        )
        advanceUntilIdle()
        assertFalse(vm.uiState.value.isLoading)
        assertEquals(78, vm.uiState.value.catalog.totalAchievements)

        // 手动记录 FP075 第 2 档 3/20，进入进行中推荐并校验下档奖励 (200 足迹, 2 露卡)
        vm.saveManualProgress(key = "FP075", stage = 2, current = 3L)
        advanceUntilIdle()
        assertEquals(1, vm.uiState.value.globalRecommendationCount)
        assertEquals(FootprintRewardSummary(200L, 2L), vm.uiState.value.globalNextStageRewards)

        // 切换进行中推荐并持久化排序方式为 LUCA
        vm.toggleRecommendationMode(true)
        vm.selectRecommendationOrder(FootprintSortOrder.LUCA)
        advanceUntilIdle()
        assertTrue(vm.uiState.value.browseResult.isRecommendationMode)
        assertEquals(listOf("FP075"), vm.uiState.value.browseResult.items.map { it.item.key })
        assertEquals(FootprintSortOrder.LUCA, store.load("acct_00000000000000a1").sort)

        // 清空筛选与原位撤销
        vm.updateSearchQuery("家具")
        assertTrue(vm.uiState.value.filter.hasActiveFilters)
        vm.clearAllFilters()
        assertFalse(vm.uiState.value.filter.hasActiveFilters)
        assertTrue(vm.uiState.value.canUndoClearFilters)
        vm.undoClearFilters()
        assertEquals("家具", vm.uiState.value.filter.query)

        // 切至账号 B2：进度与排序完全隔离
        vm.selectAccount("acct_00000000000000b2")
        advanceUntilIdle()
        assertEquals(0, vm.uiState.value.globalRecommendationCount)
        assertTrue(vm.uiState.value.book.cards.isEmpty())
    }
}
