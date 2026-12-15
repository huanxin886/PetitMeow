package com.aliothmoon.maafw.map

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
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
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FilterOutputStream
import java.util.zip.ZipInputStream

/**
 * Regression tests for U01:
 * - Switching to an island keeps selectedIslandId bound to the published island until load succeeds.
 * - Edits and undo are blocked while an island switch is in flight so old overrides cannot be written onto target island.
 * - Failed switch rolls back cleanly without locking out subsequent retries for the same islandId.
 */
@OptIn(ExperimentalCoroutinesApi::class)
class IslandMapViewModelSwitchTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val mainDispatcher = StandardTestDispatcher()
    private val ioDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(mainDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    private fun seedIsland(piRoot: File, islandId: String, displayName: String, treeId: String) {
        val dir = File(piRoot, "cache/islands/$islandId").apply { mkdirs() }
        File(dir, "pano_meta.json").writeText(
            """{"island_id":"$islandId","display_name":"$displayName","tile_size_px":32.0,"grid_w":64,"grid_h":64}""",
            Charsets.UTF_8,
        )
        File(dir, "objects.json").writeText(
            """[{"id":"$treeId","species":"fruit","x":10.0,"y":12.0}]""",
            Charsets.UTF_8,
        )
    }

    @Test
    fun `failed island switch keeps previous selectedIslandId and allows retry once available`() = runTest(mainDispatcher) {
        val piRoot = temp.newFolder("pi-u01-retry")
        seedIsland(piRoot, "island_a", "Island A", "tree_a1")
        val repo = IslandMapRepository(piRoot)
        val vm = IslandMapViewModel(repo, ioDispatcher = mainDispatcher)
        advanceUntilIdle()

        assertEquals("island_a", vm.uiState.value.selectedIslandId)
        assertEquals("Island A", vm.uiState.value.meta?.displayName)

        // Make an edit on island A so undo stack is non-empty.
        vm.cycleNodeStatus("tree_a1")
        advanceUntilIdle()
        assertEquals(1, vm.uiState.value.undoDepth)
        assertTrue("tree_a1" in vm.uiState.value.overrides.excludedIds)

        // Attempt to switch to missing island B -> must fail without mutating selectedIslandId or creating B dir.
        vm.selectIsland("island_b")
        advanceUntilIdle()

        assertEquals("island_a", vm.uiState.value.selectedIslandId)
        assertFalse(vm.uiState.value.isLoading)
        assertNull(vm.uiState.value.loadingIslandId)
        assertEquals("Island A", vm.uiState.value.meta?.displayName)
        assertEquals(1, vm.uiState.value.undoDepth)
        assertFalse("Missing island directory must not be created", File(piRoot, "cache/islands/island_b").exists())

        // Now island B appears on disk -> retrying selectIsland("island_b") without forceReload must succeed.
        seedIsland(piRoot, "island_b", "Island B", "tree_b1")
        vm.selectIsland("island_b")
        advanceUntilIdle()

        assertEquals("island_b", vm.uiState.value.selectedIslandId)
        assertEquals("Island B", vm.uiState.value.meta?.displayName)
        assertEquals(0, vm.uiState.value.undoDepth)
        assertTrue(vm.uiState.value.overrides.excludedIds.isEmpty())
    }

    @Test
    fun `edits and undo during in-flight island switch are blocked and never write island A overrides onto island B`() =
        runTest(mainDispatcher) {
            val piRoot = temp.newFolder("pi-u01-inflight")
            seedIsland(piRoot, "island_a", "Island A", "tree_a1")
            seedIsland(piRoot, "island_b", "Island B", "tree_b1")
            val repo = IslandMapRepository(piRoot)
            val vm = IslandMapViewModel(repo, ioDispatcher = ioDispatcher)

            fun drainBoth() {
                repeat(4) {
                    mainDispatcher.scheduler.runCurrent()
                    ioDispatcher.scheduler.runCurrent()
                }
                mainDispatcher.scheduler.runCurrent()
            }

            // Let initial refresh (listIslands + loadIslandInternal) complete across both dispatchers.
            drainBoth()
            assertEquals("island_a", vm.uiState.value.selectedIslandId)

            // Record one edit on island A so undo stack has an entry.
            vm.cycleNodeStatus("tree_a1")
            drainBoth()
            assertEquals(1, vm.uiState.value.undoDepth)

            // Start switching to island B, run only mainDispatcher so IO load is still suspended mid-flight.
            vm.selectIsland("island_b")
            mainDispatcher.scheduler.runCurrent()

            assertTrue(vm.uiState.value.isLoading)
            assertEquals("island_b", vm.uiState.value.loadingIslandId)
            assertEquals("island_a", vm.uiState.value.selectedIslandId)

            // Attempt edits, undo, and node dialog while loading is in flight -> all must be ignored.
            vm.cycleNodeStatus("tree_a1")
            vm.undo()
            vm.openNodeDialog(MapObject(id = "tree_a1", species = MapSpecies.FRUIT, x = 10f, y = 12f))
            assertNull(vm.uiState.value.selectedNodeForDialog)

            // Now complete IO load of island B.
            drainBoth()

            assertFalse(vm.uiState.value.isLoading)
            assertNull(vm.uiState.value.loadingIslandId)
            assertEquals("island_b", vm.uiState.value.selectedIslandId)
            assertEquals(0, vm.uiState.value.undoDepth)
            // Island B's overrides on disk must NOT contain island A's tree_a1 exclusion.
            val persistedB = repo.loadOverrides("island_b")
            assertNotNull(persistedB)
            assertFalse("tree_a1" in persistedB.excludedIds)
            assertEquals(0L, persistedB.revision)
        }

    @Test
    fun `refreshIslands with missing preferredIslandId preserves published selectedIslandId`() = runTest(mainDispatcher) {
        val piRoot = temp.newFolder("pi-u01-refresh")
        seedIsland(piRoot, "island_a", "Island A", "tree_a1")
        val repo = IslandMapRepository(piRoot)
        val vm = IslandMapViewModel(repo, ioDispatcher = mainDispatcher)
        advanceUntilIdle()
        assertEquals("island_a", vm.uiState.value.selectedIslandId)

        vm.refreshIslands(preferredIslandId = "island_missing")
        advanceUntilIdle()

        assertEquals("island_a", vm.uiState.value.selectedIslandId)
        assertFalse(vm.uiState.value.isLoading)
        assertNull(vm.uiState.value.loadingIslandId)
    }

    @Test
    fun `U05 concurrent editor and floating minimap edits merge via optimistic revision lock without clobbering`() =
        runTest(mainDispatcher) {
            val piRoot = temp.newFolder("pi-u05-merge")
            seedIsland(piRoot, "island_a", "Island A", "tree_a1")
            val repo = IslandMapRepository(piRoot)
            val vm = IslandMapViewModel(repo, ioDispatcher = mainDispatcher)
            advanceUntilIdle()
            assertEquals(0L, vm.uiState.value.lastSavedRevision)

            // 模拟浮窗小地图在编辑器 250ms 轮询窗口之前先基于 rev=0 排除了 tree_a1（磁盘推进至 rev=1）
            val floatingSaved = repo.saveOverrides(
                "island_a",
                UserMapOverrides(islandId = "island_a", revision = 0L, excludedIds = listOf("tree_a1")),
            )
            assertEquals(1L, floatingSaved.revision)

            // 此时编辑器尚未轮询到 rev=1，仍停留在基线 rev=0 并发添加一个白名单区域 -> 乐观锁触发重放合并至 rev=2
            vm.addIncludeZone(x = 2f, y = 3f, w = 8f, h = 6f, defaultLabel = "North")
            advanceUntilIdle()

            val persisted = repo.loadOverrides("island_a")
            assertEquals(2L, persisted.revision)
            assertEquals("Floating minimap edit must be preserved", listOf("tree_a1"), persisted.excludedIds)
            assertEquals("Editor zone must also be preserved", 1, persisted.includeZones.size)
            assertEquals("North", persisted.includeZones.single().label)
            assertEquals(2L, vm.uiState.value.lastSavedRevision)
            assertEquals(listOf("tree_a1"), vm.uiState.value.overrides.excludedIds)
            assertEquals(1, vm.uiState.value.overrides.includeZones.size)

            // 浮窗再次基于 rev=2 添加第二个区域推进至 rev=3；编辑器发起 undo（整快照回退）必须检测到冲突并回读权威态，绝不静默覆盖 rev=3
            val floatingZoneSaved = repo.updateOverridesOptimistically(
                islandId = "island_a",
                expectedRevision = 2L,
                optimisticSnapshot = persisted.copy(
                    includeZones = persisted.includeZones + MapZone("inc_002", "Floating", 20f, 20f, 5f, 5f),
                ),
            ) { cur ->
                cur.copy(includeZones = cur.includeZones + MapZone("inc_002", "Floating", 20f, 20f, 5f, 5f))
            }
            assertEquals(3L, floatingZoneSaved.revision)

            vm.undo()
            advanceUntilIdle()

            val afterConflictUndo = repo.loadOverrides("island_a")
            assertEquals(3L, afterConflictUndo.revision)
            assertEquals(2, afterConflictUndo.includeZones.size)
            assertEquals(3L, vm.uiState.value.lastSavedRevision)
            assertEquals(2, vm.uiState.value.overrides.includeZones.size)
            assertTrue(vm.uiState.value.statusMessage?.isError == true)
        }

    @Test
    fun `U06 exportIslandZip honors frozen islandId across island switch and always closes stream in IO`() =
        runTest(mainDispatcher) {
            val piRoot = temp.newFolder("pi-u06-export")
            seedIsland(piRoot, "island_a", "Island A", "tree_a1")
            seedIsland(piRoot, "island_b", "Island B", "tree_b1")
            val repo = IslandMapRepository(piRoot)
            val vm = IslandMapViewModel(repo, ioDispatcher = mainDispatcher)
            advanceUntilIdle()
            assertEquals("island_a", vm.uiState.value.selectedIslandId)

            // 模拟打开 SAF 选择器前快照了 island_a，期间编辑器切到了 island_b
            val frozenExportId = vm.uiState.value.selectedIslandId!!
            vm.selectIsland("island_b")
            advanceUntilIdle()
            assertEquals("island_b", vm.uiState.value.selectedIslandId)

            val rawBuf = ByteArrayOutputStream()
            var streamClosed = false
            val trackingOut = object : FilterOutputStream(rawBuf) {
                override fun close() {
                    streamClosed = true
                    super.close()
                }
            }
            vm.exportIslandZip(frozenExportId) { trackingOut }
            advanceUntilIdle()

            assertTrue("Export output stream must be closed via .use", streamClosed)
            val entryNames = mutableListOf<String>()
            ZipInputStream(rawBuf.toByteArray().inputStream()).use { zis ->
                while (true) {
                    val entry = zis.nextEntry ?: break
                    entryNames += entry.name
                    zis.closeEntry()
                }
            }
            assertTrue("Expected island_a entries, got $entryNames", entryNames.any { it.startsWith("island_a/") })
            assertTrue("Must not drift to island_b: $entryNames", entryNames.none { it.startsWith("island_b/") })

            // 缺失岛屿时提前拒绝，不触发 SAF 开流
            var openedForMissing = false
            vm.exportIslandZip("island_missing") {
                openedForMissing = true
                ByteArrayOutputStream()
            }
            advanceUntilIdle()
            assertFalse("Missing island should not open SAF stream", openedForMissing)
            assertTrue(vm.uiState.value.statusMessage?.isError == true)
        }
}
