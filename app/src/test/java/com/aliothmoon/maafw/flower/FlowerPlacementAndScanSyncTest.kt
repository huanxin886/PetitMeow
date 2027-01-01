package com.aliothmoon.maafw.flower

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Wave 4C 花朵引擎单元测试：
 * - PR #1638：不限空间阵型排除外围空行列后判断自动摆放尺寸
 * - PR #1639：重开工作台时等待最新库存载入后再合并待处理扫描结果
 * - PR #1590：自动读取/导入花朵数量时同步标记已收集
 */
class FlowerPlacementAndScanSyncTest {

    private fun makeLayout(
        rows: Int,
        cols: Int,
        boundaryMode: BoundaryMode = BoundaryMode.OPEN_GRASS,
        obstacles: BooleanArray = BooleanArray(rows * cols),
        placed: Map<Pair<Int, Int>, FlowerColorId>,
    ): SolveMultiRecipeResult {
        val cells = MutableList<FlowerPlantCell?>(rows * cols) { null }
        for ((pos, color) in placed) {
            cells[pos.first * cols + pos.second] = FlowerPlantCell(FlowerFamilyId.DAISY, color)
        }
        return SolveMultiRecipeResult(
            rows = rows,
            cols = cols,
            cells = cells,
            obstacles = obstacles,
            boundaryMode = boundaryMode,
            parentColors = placed.values.distinct(),
            usedByColor = emptyMap(),
            unusedByColor = emptyMap(),
            totalUsed = placed.size,
            totalUnused = 0,
        )
    }

    @Test
    fun `PR 1638 trims outer empty rows and cols for unbounded open-grass layout within 15x15`() {
        // 17x17 画布中花株仅占第 3..12 行（10 行）× 第 4..14 列（11 列），裁边后落入 15x15 自动摆放上限
        val layout = makeLayout(
            rows = 17,
            cols = 17,
            placed = mapOf(
                (3 to 4) to FlowerColorId.WHITE,
                (12 to 14) to FlowerColorId.YELLOW,
            ),
        )
        val trimmed = FlowerBoardAndJournal.flowerPlacementLayout(SpaceMode.UNBOUNDED, layout)
        assertTrue(trimmed.wasTrimmed)
        assertTrue(trimmed.fitsPlacementLimit)
        assertEquals(17, trimmed.originalRows)
        assertEquals(17, trimmed.originalCols)
        assertEquals(10, trimmed.rows)
        assertEquals(11, trimmed.cols)
        assertEquals(FlowerColorId.WHITE, trimmed.cells[0]?.color)
        assertEquals(FlowerColorId.YELLOW, trimmed.cells[9 * 11 + 10]?.color)

        // 窄阵至少保留至 CUSTOM_GARDEN_MIN_SIZE (3x3)
        val tiny = makeLayout(
            rows = 17,
            cols = 17,
            placed = mapOf((8 to 8) to FlowerColorId.WHITE, (8 to 9) to FlowerColorId.YELLOW),
        )
        val tinyTrimmed = FlowerBoardAndJournal.flowerPlacementLayout(SpaceMode.UNBOUNDED, tiny)
        assertTrue(tinyTrimmed.wasTrimmed)
        assertEquals(CUSTOM_GARDEN_MIN_SIZE, tinyTrimmed.rows)
        assertEquals(CUSTOM_GARDEN_MIN_SIZE, tinyTrimmed.cols)
    }

    @Test
    fun `PR 1638 does not trim custom walled obstructed or genuinely oversized layouts`() {
        val base = makeLayout(
            rows = 17,
            cols = 17,
            placed = mapOf((3 to 4) to FlowerColorId.WHITE, (10 to 10) to FlowerColorId.YELLOW),
        )
        // CUSTOM 模式不可裁边
        val customRes = FlowerBoardAndJournal.flowerPlacementLayout(SpaceMode.CUSTOM, base)
        assertFalse(customRes.wasTrimmed)
        assertFalse(customRes.fitsPlacementLimit)

        // WALLED 围墙边界不可裁边
        val walledRes = FlowerBoardAndJournal.flowerPlacementLayout(
            SpaceMode.UNBOUNDED,
            base.copy(boundaryMode = BoundaryMode.WALLED),
        )
        assertFalse(walledRes.wasTrimmed)

        // 含障碍格不可裁边
        val obs = BooleanArray(17 * 17).apply { this[0] = true }
        val obsRes = FlowerBoardAndJournal.flowerPlacementLayout(
            SpaceMode.UNBOUNDED,
            base.copy(obstacles = obs),
        )
        assertFalse(obsRes.wasTrimmed)

        // 花株外接框本身为 16x16 超出 15x15 上限，不可裁边
        val tooWide = makeLayout(
            rows = 18,
            cols = 18,
            placed = mapOf((1 to 1) to FlowerColorId.WHITE, (16 to 16) to FlowerColorId.YELLOW),
        )
        val tooWideRes = FlowerBoardAndJournal.flowerPlacementLayout(SpaceMode.UNBOUNDED, tooWide)
        assertFalse(tooWideRes.wasTrimmed)
        assertFalse(tooWideRes.fitsPlacementLimit)
    }

    @Test
    fun `PR 1639 and 1880 wait for latest reloaded state before merging scan and preserve collection marks`() {
        val whiteKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.WHITE)
        val tealKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.TEAL)
        val pinkKey = FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK)

        // collectFlowers 在无新增时原样返回同一 Set 引用
        val existingCollected = linkedSetOf(whiteKey)
        assertSame(existingCollected, FlowerBoardAndJournal.collectFlowers(existingCollected, listOf(whiteKey)))
        val expanded = FlowerBoardAndJournal.collectFlowers(existingCollected, listOf(whiteKey, tealKey))
        assertEquals(setOf(whiteKey, tealKey), expanded)

        // parseFlowerScanPayload 兼容平铺与 counts 包装，非法 JSON fail-closed
        val flatCounts = FlowerBoardAndJournal.parseFlowerScanPayload("""{"白雏菊": 7, "青雏菊": 4, "无效负值": -2}""")
        assertEquals(mapOf("白雏菊" to 7, "青雏菊" to 4), flatCounts)
        val wrappedCounts = FlowerBoardAndJournal.parseFlowerScanPayload("""{"counts": {"粉月季": 9}}""")
        assertEquals(mapOf("粉月季" to 9), wrappedCounts)
        assertTrue(FlowerBoardAndJournal.parseFlowerScanPayload("{broken").isEmpty())

        // PR #1639 重开时序：在最新库存载入前绝不消费待合并扫描
        val coordinator = FlowerScanSyncCoordinator()
        coordinator.submitScanResult(mapOf("青雏菊" to 6))
        coordinator.onWorkbenchOpened()

        val staleState = FlowerWorkbenchStore.PersistedState(
            inventory = mapOf(whiteKey to 1),
            collected = setOf(whiteKey),
        )
        assertNull(coordinator.consumeIfReady(staleState))
        assertTrue(coordinator.hasPendingScan())

        // 最新持久化库存加载完成后再消费，完整保留新库存且不自动修改收集标记（PR #1880）
        val freshReloadedState = FlowerWorkbenchStore.PersistedState(
            inventory = mapOf(whiteKey to 12, pinkKey to 5),
            collected = setOf(whiteKey, pinkKey),
        )
        coordinator.onLatestStateLoaded()
        val consumed = coordinator.consumeIfReady(freshReloadedState)
        assertNotNull(consumed)
        val (mergedState, mergeReport) = consumed!!
        assertEquals(listOf(tealKey), mergeReport.seen)
        assertEquals(12, mergedState.inventory[whiteKey])
        assertEquals(5, mergedState.inventory[pinkKey])
        assertEquals(6, mergedState.inventory[tealKey])
        assertEquals(setOf(whiteKey, pinkKey), mergedState.collected)

        // 二次消费为空，不重复应用
        assertFalse(coordinator.hasPendingScan())
        assertNull(coordinator.consumeIfReady(mergedState))
    }
}
