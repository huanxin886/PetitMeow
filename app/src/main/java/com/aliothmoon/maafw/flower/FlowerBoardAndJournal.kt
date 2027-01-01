package com.aliothmoon.maafw.flower

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min

typealias FlowerInventory = Map<String, Int>
typealias FlowerLedger = Map<String, StockNote>

/**
 * 种花看板库存、账本、观察日志、排阵规划与自动摆阵载荷工具
 * （对应上游 `flowerBoard.ts` + `flowerJournal.ts` + `flowerPlan.ts` + `flowerPlacementProgress.ts`）。
 */
object FlowerBoardAndJournal {

    const val PLACEMENT_LOG_PREFIX = "【自动摆阵】"
    const val PLACEMENT_TASK_ENTRY = "MaaPetit_FlowerPlacement"

    /**
     * 格连商店花朵默认试算株数（对应上游 #1211 `SHOP_FLOWER_TRIAL`）：
     * 两种商店花各 40 株的阵型约 11×11，可完整放进自动摆阵的 15×15 上限。
     */
    const val SHOP_FLOWER_TRIAL = 40

    /** 无限库存哨兵值（仅用于动态派生视图，永不写入用户持久化库存）。 */
    const val UNLIMITED_FLOWER_STOCK = Int.MAX_VALUE

    fun isUnlimitedStock(qty: Int): Boolean = qty == UNLIMITED_FLOWER_STOCK

    /** 动态派生包含格连商店无限库存的视图，不覆写原始持久化库存。 */
    fun withShopFlowers(stock: FlowerInventory, shopKeys: Set<String>): FlowerInventory {
        if (shopKeys.isEmpty()) return stock
        val result = LinkedHashMap<String, Int>(stock.size + shopKeys.size)
        result.putAll(stock)
        for (key in shopKeys) {
            result[key] = UNLIMITED_FLOWER_STOCK
        }
        return result
    }

    data class SyncParentDraftResult(
        val affectsPlan: Boolean,
        val remaining: Map<FlowerColorId, Int>,
    )

    /** 扫描刷新库存后，同步试算草稿：仅移除底层有效库存确实发生变化的亲本草稿，商店花始终为无限因此保留手填试算数。 */
    fun syncParentDraft(
        family: FlowerFamilyId,
        colors: Collection<FlowerColorId>,
        draft: Map<FlowerColorId, Int>,
        previousStock: FlowerInventory,
        nextStock: FlowerInventory,
    ): SyncParentDraftResult {
        var affectsPlan = false
        val remaining = LinkedHashMap<FlowerColorId, Int>(draft)
        for (color in colors) {
            val key = FlowerCatalog.flowerKey(family, color)
            val prevVal = previousStock[key] ?: 0
            val nextVal = nextStock[key] ?: 0
            if (prevVal != nextVal) {
                affectsPlan = true
                remaining.remove(color)
            }
        }
        return SyncParentDraftResult(affectsPlan = affectsPlan, remaining = remaining)
    }

    private val QUALITY_ORDER = listOf("common", "blue", "purple", "gold")

    fun clampQty(value: Int): Int = value.coerceIn(0, MAX_FLOWER_STOCK)

    fun updateFlowerStock(
        inventory: FlowerInventory,
        family: FlowerFamilyId,
        color: FlowerColorId,
        value: Int,
    ): FlowerInventory {
        val key = FlowerCatalog.flowerKey(family, color)
        val qty = clampQty(value)
        if ((inventory[key] ?: 0) == qty) return inventory
        val next = LinkedHashMap(inventory)
        if (qty == 0) next.remove(key) else next[key] = qty
        return next
    }

    data class MergeScanResult(
        val next: FlowerInventory,
        val matched: Int,
        val capped: List<String>,
        val seen: List<String> = emptyList(),
    )

    /** 合并 C++ Agent 背包扫描结果（键为语言无关的标准中文图标名，同步记录已读到的花朵键供 #1590 自动标为已收集）。 */
    fun mergeFlowerScan(inventory: FlowerInventory, counts: Map<String, Int>): MergeScanResult {
        val next = LinkedHashMap(inventory)
        val capped = ArrayList<String>()
        val seen = ArrayList<String>()
        for (family in FlowerCatalog.FAMILIES) {
            for ((color, _) in FlowerCatalog.getFamilyColorTiers(family)) {
                val name = FlowerCatalog.getFlowerIconName(family, color)
                val qty = counts[name] ?: continue
                if (qty <= 0) continue
                val key = FlowerCatalog.flowerKey(family, color)
                next[key] = clampQty(qty)
                seen.add(key)
                if (qty > MAX_FLOWER_STOCK) capped.add("$name ×$qty")
            }
        }
        return MergeScanResult(next = next, matched = seen.size, capped = capped, seen = seen)
    }

    /**
     * PR #1590：手头有的花一定收集过，把扫描读到的花加进已收集集合；没有新增时原样返回原集合实例，避免无意义写盘。
     */
    fun collectFlowers(owned: Set<String>, keys: Collection<String>): Set<String> {
        if (keys.isEmpty() || keys.all { it in owned }) return owned
        val merged = LinkedHashSet<String>(owned.size + keys.size)
        merged.addAll(owned)
        merged.addAll(keys)
        return merged
    }

    /**
     * 解析花朵背包扫描 JSON 载荷（支持 `{"白雏菊": 5, ...}` 或 `{"counts": {"白雏菊": 5}}` 两种格式），
     * 非法 JSON 或负值条目自动忽略（fail-closed 返回空映射）。
     */
    fun parseFlowerScanPayload(rawJson: String): Map<String, Int> {
        val trimmed = rawJson.trim()
        if (trimmed.isEmpty()) return emptyMap()
        val root = runCatching { AppJson.Lenient.parseToJsonElement(trimmed).jsonObject }.getOrNull()
            ?: return emptyMap()
        val countsObj = (root["counts"] as? JsonObject) ?: root
        val parsed = LinkedHashMap<String, Int>()
        for ((name, el) in countsObj) {
            val cleanName = name.trim()
            val qty = (el as? JsonPrimitive)?.intOrNull ?: continue
            if (cleanName.isNotEmpty() && qty > 0) {
                parsed[cleanName] = qty
            }
        }
        return parsed
    }

    private fun hasParents(recipe: FlowerRecipe, a: Int, b: Int): Boolean =
        if (recipe.parentA == recipe.parentB) a >= 2 else (a >= 1 && b >= 1)

    data class InventoryLayoutInputs(
        val displayCounts: Map<FlowerColorId, Int>,
        val editedCounts: Map<FlowerColorId, Int>,
        val cappedStock: Map<FlowerColorId, Int>,
        val colorCounts: Map<FlowerColorId, Int>,
        val recipes: List<FlowerRecipe>,
        val missing: List<FlowerRecipe>,
    )

    fun getInventoryLayoutInputs(
        recipes: List<FlowerRecipe>,
        inventory: FlowerInventory,
        draft: Map<FlowerColorId, Int> = emptyMap(),
        limit: Int = Int.MAX_VALUE,
    ): InventoryLayoutInputs {
        val displayCounts = LinkedHashMap<FlowerColorId, Int>()
        val editedCounts = LinkedHashMap<FlowerColorId, Int>()
        val cappedStock = LinkedHashMap<FlowerColorId, Int>()
        val colorCounts = LinkedHashMap<FlowerColorId, Int>()
        val available = ArrayList<FlowerRecipe>()
        val missing = ArrayList<FlowerRecipe>()

        fun count(family: FlowerFamilyId, color: FlowerColorId): Int {
            val stock = inventory[FlowerCatalog.flowerKey(family, color)] ?: 0
            val unlimited = isUnlimitedStock(stock)
            val draftVal = draft[color]
            val value = min(limit, draftVal ?: if (unlimited) SHOP_FLOWER_TRIAL else stock)
            if (draftVal == null && !unlimited && stock > limit) cappedStock[color] = stock
            if (draftVal != null && draftVal != stock) editedCounts[color] = value
            return value
        }

        for (recipe in recipes) {
            val a = count(recipe.family, recipe.parentA)
            val b = count(recipe.family, recipe.parentB)
            displayCounts[recipe.parentA] = a
            displayCounts[recipe.parentB] = b
            if (!hasParents(recipe, a, b)) {
                missing.add(recipe)
                continue
            }
            available.add(recipe)
            colorCounts[recipe.parentA] = a
            colorCounts[recipe.parentB] = b
        }
        return InventoryLayoutInputs(displayCounts, editedCounts, cappedStock, colorCounts, available, missing)
    }

    /** 按库存算出可执行的杂交组合（异色各 ≥1，自交 ≥2） */
    fun buildBreedRecommendations(inventory: FlowerInventory): List<BreedRecommendation> {
        val seen = HashSet<String>()
        val list = ArrayList<BreedRecommendation>()
        for (recipe in FlowerCatalog.RECIPES) {
            val a = inventory[FlowerCatalog.flowerKey(recipe.family, recipe.parentA)] ?: 0
            val b = inventory[FlowerCatalog.flowerKey(recipe.family, recipe.parentB)] ?: 0
            if (!hasParents(recipe, a, b)) continue
            val selfCross = recipe.parentA == recipe.parentB
            val id = "${recipe.family.id}:${recipe.parentA.id}+${recipe.parentB.id}->${recipe.result.id}"
            if (!seen.add(id)) continue
            list.add(
                BreedRecommendation(
                    id = id,
                    family = recipe.family,
                    parentA = recipe.parentA,
                    parentB = recipe.parentB,
                    result = recipe.result,
                    selfCross = selfCross,
                    recipe = recipe,
                ),
            )
        }
        return list
    }

    fun reconcileStockNotes(
        notes: FlowerLedger,
        previous: FlowerInventory,
        next: FlowerInventory,
        clearAll: Boolean,
    ): FlowerLedger {
        var result: MutableMap<String, StockNote>? = null
        for ((key, note) in notes) {
            if (!note.zero || (!clearAll && previous[key] == next[key])) continue
            if (result == null) result = LinkedHashMap(notes)
            result[key] = note.copy(zero = false)
        }
        return result ?: notes
    }

    fun availableStock(stock: FlowerInventory, notes: FlowerLedger): FlowerInventory {
        val result = LinkedHashMap(stock)
        for ((key, note) in notes) {
            if (key in stock || note.zero) {
                result[key] = max(0, (stock[key] ?: 0) - note.reserve)
            }
        }
        return result
    }

    fun requirements(cells: List<FlowerPlantCell?>, obstacles: BooleanArray? = null): FlowerInventory {
        val result = LinkedHashMap<String, Int>()
        for (i in cells.indices) {
            val cell = cells[i] ?: continue
            if (obstacles != null && i < obstacles.size && obstacles[i]) continue
            val key = FlowerCatalog.flowerKey(cell.family, cell.color)
            result[key] = (result[key] ?: 0) + 1
        }
        return result
    }

    data class ParentNeed(val color: FlowerColorId, val need: Int, val missing: Int?)

    fun parentNeeds(recipe: FlowerRecipe, stock: FlowerInventory): List<ParentNeed> {
        val needs = requirements(
            listOf(FlowerPlantCell(recipe.family, recipe.parentA), FlowerPlantCell(recipe.family, recipe.parentB)),
        )
        return listOf(recipe.parentA, recipe.parentB).distinct().map { color ->
            val key = FlowerCatalog.flowerKey(recipe.family, color)
            val need = needs[key] ?: 1
            val have = stock[key]
            val missing = when {
                have == null -> null
                isUnlimitedStock(have) -> 0
                else -> max(0, need - have)
            }
            ParentNeed(color, need, missing)
        }
    }

    /** PR #1796：社区暂定每日共享品质上限 `[普通/白, 蓝, 紫, 金]`。 */
    val COMMUNITY_DAILY_CAPS: IntArray = intArrayOf(10, 10, 8, 6)

    data class CappedYieldResult(val remaining: Int, val expected: Double, val hit: Double)

    fun cappedYield(pmf: DoubleArray, limit: Int, used: Int): CappedYieldResult {
        val remaining = max(0, limit - used)
        var expected = 0.0
        var hit = 0.0
        for (k in pmf.indices) {
            val prob = pmf[k]
            expected += prob * min(k, remaining)
            if (k >= remaining) hit += prob
        }
        return CappedYieldResult(remaining, expected, hit)
    }

    data class CappedSharedYieldResult(
        val remaining: Int,
        val cappedTotal: Double,
        val cappedTarget: Double,
        val hit: Double,
    )

    /**
     * PR #1796：同一品质下目标新色、副产物与亲本克隆共享每日上限，按当日该品质总产出 `n` 等比截断。
     */
    fun cappedSharedYield(
        pmfTotal: DoubleArray,
        targetMassByTotal: DoubleArray,
        limit: Int,
        used: Int,
    ): CappedSharedYieldResult {
        val remaining = max(0, limit - used)
        var cappedTotal = 0.0
        var cappedTarget = 0.0
        var hit = 0.0
        for (n in pmfTotal.indices) {
            val prob = pmfTotal[n]
            cappedTotal += prob * min(n, remaining)
            if (n >= remaining) hit += prob
            val tMass = targetMassByTotal.getOrElse(n) { 0.0 }
            if (n > 0 && tMass > 0.0 && remaining > 0) {
                cappedTarget += tMass * min(1.0, remaining.toDouble() / n.toDouble())
            }
        }
        return CappedSharedYieldResult(
            remaining = remaining,
            cappedTotal = cappedTotal,
            cappedTarget = cappedTarget,
            hit = hit,
        )
    }

    fun validSnapshot(value: GardenSnapshot): Boolean {
        val family = FlowerFamilyId.fromId(value.family) ?: return false
        if (value.rows !in 1..128 || value.cols !in 1..128) return false
        val total = value.rows * value.cols
        if (value.cells.size != total || value.obstacles.size != total) return false
        if (value.boundaryMode != BoundaryMode.OPEN_GRASS.id && value.boundaryMode != BoundaryMode.WALLED.id) return false
        if (value.targets.isEmpty() || value.targets.size > 32) return false
        fun validColor(cid: String): Boolean {
            val color = FlowerColorId.fromId(cid) ?: return false
            return FlowerCatalog.flowerKey(family, color) in FlowerCatalog.KNOWN_FLOWER_KEYS
        }
        return value.cells.all { it == null || validColor(it) } && value.targets.all(::validColor)
    }

    fun padSnapshotForManualLayout(g: GardenSnapshot): GardenSnapshot {
        val rows = max(3, g.rows)
        val cols = max(3, g.cols)
        if (rows == g.rows && cols == g.cols) return g
        val top = (rows - g.rows) / 2
        val left = (cols - g.cols) / 2
        val cells = MutableList<String?>(rows * cols) { null }
        val obstacles = MutableList(rows * cols) { false }
        for (r in 0 until g.rows) {
            for (c in 0 until g.cols) {
                val from = r * g.cols + c
                val to = (r + top) * cols + c + left
                cells[to] = g.cells[from]
                obstacles[to] = g.obstacles[from]
            }
        }
        return g.copy(rows = rows, cols = cols, cells = cells, obstacles = obstacles)
    }

    fun compactGarden(g: GardenSnapshot): GardenSnapshot {
        val occupied = g.cells.indices.filter { g.cells[it] != null || g.obstacles.getOrElse(it) { false } }
        if (occupied.isEmpty() || min(g.rows, g.cols) < 3) return g
        fun bounds(coords: List<Int>, size: Int): Pair<Int, Int> {
            val start = max(0, coords.min() - 1)
            val end = min(size, max(3, coords.max() + 2))
            return min(start, end - 3) to end
        }
        val (top, bottom) = bounds(occupied.map { it / g.cols }, g.rows)
        val (left, right) = bounds(occupied.map { it % g.cols }, g.cols)
        val rows = bottom - top
        val cols = right - left
        val cells = ArrayList<String?>(rows * cols)
        val obstacles = ArrayList<Boolean>(rows * cols)
        for (r in 0 until rows) {
            for (c in 0 until cols) {
                val idx = (top + r) * g.cols + left + c
                cells.add(g.cells[idx])
                obstacles.add(g.obstacles[idx])
            }
        }
        return g.copy(rows = rows, cols = cols, cells = cells, obstacles = obstacles)
    }

    data class JournalSummaryGroup(
        val model: String,
        val garden: GardenSnapshot,
        val n: Int,
        val delta: Double,
    )
    data class JournalSummary(
        val totals: IntArray,
        val days: List<Pair<String, Int>>,
        val groups: List<JournalSummaryGroup>,
    )

    fun summarizeJournal(rows: List<FlowerObservation>): JournalSummary {
        val totals = IntArray(4)
        val days = HashMap<String, Int>()
        val groups = LinkedHashMap<Pair<String, GardenSnapshot>, Pair<Int, Double>>()
        for (row in rows) {
            val actual = row.actual ?: continue
            if (row.interference || actual.size != 4) continue
            val count = actual.sum()
            for (i in 0 until 4) totals[i] += actual[i]
            days[row.day] = (days[row.day] ?: 0) + count
            // PR #1796：未标注 model 的旧版历史记录继续计入总量与按日统计，但不混入 M3/M1 校准分组。
            val modelId = row.model?.takeIf { it.isNotBlank() } ?: continue
            val key = modelId to row.garden
            val prev = groups[key] ?: (0 to 0.0)
            groups[key] = (prev.first + 1) to (prev.second + (count - row.predicted))
        }
        return JournalSummary(
            totals = totals,
            days = days.entries.sortedBy { it.key }.map { it.key to it.value },
            groups = groups.entries.map { (key, v) -> JournalSummaryGroup(key.first, key.second, v.first, v.second) },
        )
    }

    fun unlockStages(recipes: List<FlowerRecipe>, stock: FlowerInventory): List<List<FlowerRecipe>> {
        val known = LinkedHashMap(stock)
        val stages = ArrayList<List<FlowerRecipe>>()
        while (true) {
            fun needsSecondForSelfCross(r: FlowerRecipe): Boolean =
                (known[FlowerCatalog.flowerKey(r.family, r.result)] ?: 0) < 2 &&
                    recipes.any { c -> c.family == r.family && c.parentA == r.result && c.parentB == r.result }

            val next = recipes.filter { r ->
                val cur = known[FlowerCatalog.flowerKey(r.family, r.result)] ?: 0
                (cur == 0 || needsSecondForSelfCross(r)) && parentNeeds(r, known).all { it.missing == 0 }
            }
            if (next.isEmpty()) return stages
            stages.add(next)
            for (r in next) {
                val key = FlowerCatalog.flowerKey(r.family, r.result)
                known[key] = (known[key] ?: 0) + 2
            }
        }
    }

    fun exceedsPlacementLimit(rows: Int, cols: Int): Boolean =
        rows > MAX_PLACEMENT_SIDE || cols > MAX_PLACEMENT_SIDE

    /**
     * PR #1638：排除不限空间阵型的外围空行列后判断自动摆放与展示尺寸。
     * 仅在不限空间 + 开放草地 + 无障碍且实际花株外接框 <= 15×15 时裁剪，
     * 窄阵至少保留到 [CUSTOM_GARDEN_MIN_SIZE] 且绝不扩大原阵。
     */
    fun flowerPlacementLayout(
        spaceMode: SpaceMode,
        layout: SolveMultiRecipeResult,
    ): FlowerPlacementLayout {
        val rows = layout.rows
        val cols = layout.cols
        val cells = layout.cells
        val obstacles = layout.obstacles
        val boundaryMode = layout.boundaryMode
        val passthrough = FlowerPlacementLayout(
            rows = rows,
            cols = cols,
            cells = cells,
            obstacles = obstacles,
            boundaryMode = boundaryMode,
            originalRows = rows,
            originalCols = cols,
        )
        if (!exceedsPlacementLimit(rows, cols) ||
            spaceMode != SpaceMode.UNBOUNDED ||
            cells.size != rows * cols ||
            obstacles.size != cells.size
        ) {
            return passthrough
        }

        var top = rows
        var left = cols
        var bottom = -1
        var right = -1
        var obstacleCount = 0
        for (i in cells.indices) {
            if (obstacles[i]) obstacleCount++
            if (cells[i] == null) continue
            val r = i / cols
            val c = i % cols
            top = min(top, r)
            bottom = max(bottom, r)
            left = min(left, c)
            right = max(right, c)
        }
        val boundingBoxRows = bottom - top + 1
        val boundingBoxCols = right - left + 1
        if (!FlowerHybrid.canTrimForPlacement(spaceMode, boundaryMode, obstacleCount, boundingBoxRows, boundingBoxCols)) {
            return passthrough
        }

        val height = min(rows, max(CUSTOM_GARDEN_MIN_SIZE, boundingBoxRows))
        val width = min(cols, max(CUSTOM_GARDEN_MIN_SIZE, boundingBoxCols))
        top = min(top, rows - height)
        left = min(left, cols - width)
        val trimmedCells = List(height * width) { idx ->
            val r = top + (idx / width)
            val c = left + (idx % width)
            cells[r * cols + c]
        }
        return FlowerPlacementLayout(
            rows = height,
            cols = width,
            cells = trimmedCells,
            obstacles = BooleanArray(trimmedCells.size),
            boundaryMode = boundaryMode,
            originalRows = rows,
            originalCols = cols,
        )
    }

    fun placementCells(cells: List<FlowerPlantCell?>, obstacles: BooleanArray): List<String?> =
        cells.mapIndexed { idx, cell ->
            if (cell != null && !obstacles.getOrElse(idx) { false }) {
                FlowerCatalog.getFlowerIconName(cell.family, cell.color)
            } else {
                null
            }
        }

    fun getTargetPriority(
        family: FlowerFamilyId,
        targets: List<FlowerColorId>,
        mode: TargetPriority,
        customOrder: List<FlowerColorId>,
        details: Map<String, FlowerDetailEntry> = emptyMap(),
    ): Pair<List<FlowerColorId>, Map<FlowerColorId, Int>> {
        val ranks = LinkedHashMap<FlowerColorId, Int>()
        val ordered = ArrayList(targets)
        if (mode != TargetPriority.BALANCED) {
            for (color in targets) {
                val quality = FlowerCatalog.lookupDetail(details, family, color)?.quality ?: "common"
                ranks[color] = max(0, QUALITY_ORDER.indexOf(quality))
            }
            ordered.sortByDescending { ranks[it] ?: 0 }
            if (mode == TargetPriority.CUSTOM) {
                ordered.sortBy { c ->
                    val i = customOrder.indexOf(c)
                    if (i < 0) customOrder.size else i
                }
                ordered.forEachIndexed { i, c -> ranks[c] = ordered.size - i }
            }
        }
        return ordered to ranks
    }

    /** 构造发送给 C++ Agent `maapetit.flower_placement` 的 JSON 参数载荷 */
    fun buildPlacementActionJson(
        action: String,
        rows: Int = 0,
        cols: Int = 0,
        cells: List<String?> = emptyList(),
        reserve: Int = 0,
        restart: Boolean = false,
        resume: Boolean = false,
    ): String {
        val map = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
        map["action"] = JsonPrimitive(action)
        if (action == "place") {
            require(rows > 0 && cols > 0 && cells.size == rows * cols) {
                "Invalid placement grid: rows=$rows, cols=$cols, cells=${cells.size}"
            }
            require(!(restart && resume)) { "restart and resume are mutually exclusive" }
            map["rows"] = JsonPrimitive(rows)
            map["cols"] = JsonPrimitive(cols)
            map["cells"] = JsonArray(cells.map { if (it == null) JsonNull else JsonPrimitive(it) })
            if (reserve > 0) map["reserve"] = JsonPrimitive(reserve.coerceIn(0, MAX_FLOWER_STOCK))
            if (restart) map["restart"] = JsonPrimitive(true)
            if (resume) map["resume"] = JsonPrimitive(true)
        }
        return JsonObject(map).toString()
    }

    data class PlacementProgressUpdate(
        val message: String,
        val isStopped: Boolean,
    )

    /** 解析运行日志中的 `【自动摆阵】` 进度消息（对应 `flowerPlacementProgress.ts`） */
    fun parsePlacementLogLine(line: String): PlacementProgressUpdate? {
        if (!line.startsWith(PLACEMENT_LOG_PREFIX)) return null
        val message = line.removePrefix(PLACEMENT_LOG_PREFIX)
        return PlacementProgressUpdate(
            message = message,
            isStopped = message.startsWith("已停止"),
        )
    }
}
