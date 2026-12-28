package com.aliothmoon.maafw.cooking

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import timber.log.Timber

/** PR #1601：库存扫描单格识别失败留痕（记录失败格子而不中断整次扫描）。 */
@Serializable
data class UnresolvedIngredientStack(
    val materialId: String = "",
    val stars: Int = 0,
    val row: Int = 0,
    val col: Int = 0,
    val reason: String = "",
)

/** 账号维度背包食材库存、逐星保留规则、食材组与螃蟹防误烧护栏状态（PR #1507/#1492/#1494/#1446/#1601）。 */
@Serializable
data class CookingBackpackState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val ingredients: Map<String, List<Int>> = emptyMap(),
    val unreadLevels: Map<String, List<Int>> = emptyMap(),
    val unresolved: List<UnresolvedIngredientStack> = emptyList(),
    val coverage: String = COVERAGE_PARTIAL,
    val reserves: Map<String, IngredientReserveRule> = emptyMap(),
    val ingredientGroups: List<IngredientGroup> = emptyList(),
    val crabGuardEnabled: Boolean = true,
    /** 账号级「不使用的物品」清单（规范烹饪食材 item_id，自动去重保序，缺省兼容老版本 JSON）。 */
    val excludedItems: List<String> = emptyList(),
    val updatedAtMs: Long = 0L,
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
        const val COVERAGE_FULL: String = "full"
        const val COVERAGE_PARTIAL: String = "partial"
    }
}

/**
 * 账号维度背包食材库存与做菜策略持久化存储（PR #1507 / #1492 / #1516）。
 *
 * 设计约束：
 * - 直接接受账号私有目录 [File]（无 Android `Context` 耦合），提供 [switchDir] 供账号分账切换；
 * - 依托 [GuardedJsonStore] 实现原子写盘、`.bak` 镜像与主备双损坏 fail-closed 写保护；
 * - 区分未盘点星级（`unreadLevels`）与确认零库存，烹后写回仅扣减已核实星级且永不产生负库存。
 */
class CookingBackpackStore(
    initialDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    deferInitialLoad: Boolean = false,
) {
    private val lock = Any()
    private val json = AppJson.DefaultEncoded

    @Volatile
    private var currentDir: File = initialDir

    @Volatile
    private var loadedFromDisk: Boolean = false
    val isLoaded: Boolean get() = loadedFromDisk

    private val _state = MutableStateFlow(CookingBackpackState())
    val state: StateFlow<CookingBackpackState> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "CookingBackpackStore",
        fileProvider = { File(currentDir, BACKPACK_FILE_NAME) },
        decoder = ::decodeValid,
        encoder = { data -> json.encodeToString(CookingBackpackState.serializer(), data) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError

    /** 主备双损坏时置位，阻断自动写盘覆写损坏文件，仅显式 [clearAll] 或外部修复后重载解除。 */
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    init {
        if (!deferInitialLoad) {
            reload()
        }
    }

    fun activeDir(): File = synchronized(lock) { currentDir }

    /** 仅在尚未从磁盘加载过时执行一次重载（供 Compose 页面在 `Dispatchers.IO` 异步首载）。 */
    fun ensureLoaded(): CookingBackpackState {
        if (loadedFromDisk) return _state.value
        return synchronized(lock) {
            if (loadedFromDisk) _state.value else reloadLocked()
        }
    }

    /** 切换至新账号的背包目录并立即重载状态（供协调者在 `AccountScopedStats` 分账回调中一行接线）。 */
    fun switchDir(newDir: File): CookingBackpackState = synchronized(lock) {
        currentDir = newDir
        reloadLocked()
    }

    fun reload(): CookingBackpackState = synchronized(lock) {
        reloadLocked()
    }

    /** PR #1507：全量或局部库存扫描写回（保留既有保留规则、食材组与螃蟹护栏设置）。 */
    fun replaceInventory(
        items: Map<String, List<Int>>,
        unresolved: List<UnresolvedIngredientStack> = emptyList(),
        complete: Boolean = true,
    ): Result<CookingBackpackState> = updateState { cur ->
        val sanitized = LinkedHashMap<String, List<Int>>()
        for ((rawId, counts) in items) {
            val id = rawId.trim()
            if (id.isEmpty() || counts.isEmpty()) continue
            val normalized = normalizeStarCounts(counts)
            if (normalized.any { it > 0 } || !complete) {
                sanitized[id] = normalized
            }
        }
        cur.copy(
            ingredients = sanitized,
            unreadLevels = emptyMap(),
            unresolved = unresolved.take(MAX_UNRESOLVED_ENTRIES),
            coverage = if (complete) CookingBackpackState.COVERAGE_FULL else CookingBackpackState.COVERAGE_PARTIAL,
            updatedAtMs = clock(),
        )
    }

    /**
     * PR #1492 / #1516：选料盘点增量合并写回，仅刷新本次读到的星级，不覆盖未盘点星级。
     * `readings` 格式：`materialId -> (starLevel -> count)`（0=无星级，1..3=对应星级）。
     */
    fun mergeInventoryLevels(
        readings: Map<String, Map<Int, Int>>,
    ): Result<CookingBackpackState> {
        if (readings.isEmpty()) return Result.success(_state.value)
        return updateState { cur ->
            val nextItems = cur.ingredients.toMutableMap()
            val nextUnread = cur.unreadLevels.mapValues { it.value.toMutableSet() }.toMutableMap()
            var nextUnresolved = cur.unresolved

            for ((rawId, levels) in readings) {
                val id = rawId.trim()
                if (id.isEmpty() || levels.isEmpty()) continue
                val unstarred = NO_STAR_LEVEL in levels
                val expectedLevels = if (unstarred) setOf(NO_STAR_LEVEL) else setOf(1, 2, 3)
                require(levels.keys.all { it in expectedLevels } && levels.values.all { it >= 0 }) {
                    "Invalid inventory level reading for material=$id"
                }
                val expectedSize = expectedLevels.size
                val existing = nextItems[id]
                require(existing == null || existing.size == expectedSize) {
                    "Star schema mismatch for material=$id"
                }
                val counts = existing?.toMutableList() ?: MutableList(expectedSize) { 0 }
                val missing = nextUnread[id] ?: if (existing == null && cur.coverage == CookingBackpackState.COVERAGE_PARTIAL) {
                    expectedLevels.toMutableSet()
                } else {
                    mutableSetOf()
                }
                for ((lvl, count) in levels) {
                    val idx = if (unstarred) 0 else (lvl - 1)
                    counts[idx] = count.coerceIn(0, MAX_STACK_COUNT)
                    missing.remove(lvl)
                }
                nextItems[id] = counts
                if (missing.isEmpty()) nextUnread.remove(id) else nextUnread[id] = missing
                nextUnresolved = nextUnresolved.filterNot { entry ->
                    entry.materialId == id && (entry.stars in levels || levels.keys == expectedLevels)
                }
            }

            cur.copy(
                ingredients = nextItems,
                unreadLevels = nextUnread.mapValues { it.value.sorted() },
                unresolved = nextUnresolved,
                updatedAtMs = clock(),
            )
        }
    }

    /**
     * PR #1492 / #1516：烹后库存自动写回扣减（仅扣减已核实星级，永不产生负库存，0 消耗不写盘）。
     * 返回各食材实际扣减总数。
     */
    fun consumeIngredients(
        usedByMaterialAndStar: Map<String, Map<Int, Int>>,
    ): Result<Map<String, Int>> = synchronized(lock) {
        if (usedByMaterialAndStar.isEmpty()) return@synchronized Result.success(emptyMap())
        if (!loadedFromDisk) reloadLocked()
        val cur = _state.value
        val nextItems = cur.ingredients.mapValues { it.value.toMutableList() }.toMutableMap()
        val deducted = LinkedHashMap<String, Int>()
        var changed = false

        for ((rawId, levels) in usedByMaterialAndStar) {
            val id = rawId.trim()
            val counts = nextItems[id] ?: continue
            val unread = cur.unreadLevels[id]?.toSet().orEmpty()
            val unstarred = counts.size == 1
            for ((lvl, rawUnits) in levels) {
                val units = rawUnits.coerceAtLeast(0)
                if (units <= 0 || lvl in unread) continue
                if (unstarred && lvl != NO_STAR_LEVEL) continue
                if (!unstarred && lvl !in 1..3) continue
                val idx = if (unstarred) 0 else (lvl - 1)
                val before = counts[idx]
                val take = minOf(before, units)
                if (take > 0) {
                    counts[idx] = before - take
                    deducted[id] = (deducted[id] ?: 0) + take
                    changed = true
                }
            }
        }
        if (!changed) return@synchronized Result.success(emptyMap())
        val next = cur.copy(
            ingredients = nextItems.mapValues { it.value.toList() },
            updatedAtMs = clock(),
        )
        guard.saveResult(next).map {
            _state.value = next
            deducted
        }
    }

    /** 手动修改单项食材的某星级数量（同步将该星级标记为已核实）。 */
    fun setIngredientCount(
        materialId: String,
        starLevel: Int,
        count: Int,
        starred: Boolean = starLevel in 1..3,
    ): Result<CookingBackpackState> {
        val safeStar = if (starred) starLevel.coerceIn(1, 3) else NO_STAR_LEVEL
        val safeCount = count.coerceIn(0, MAX_STACK_COUNT)
        return mergeInventoryLevels(mapOf(materialId.trim() to mapOf(safeStar to safeCount)))
    }

    /** 更新单项或 `all_fish` 保留规则；规则为空时自动移除键保持文件整洁。 */
    fun updateReserve(materialId: String, rule: IngredientReserveRule): Result<CookingBackpackState> =
        updateState { cur ->
            val key = materialId.trim()
            if (key.isEmpty()) return@updateState cur
            val nextReserves = cur.reserves.toMutableMap()
            if (rule.isEmpty) nextReserves.remove(key) else nextReserves[key] = sanitizeReserve(rule)
            cur.copy(reserves = nextReserves, updatedAtMs = clock())
        }

    /** 新增或更新自定义食材组（PR #1446）。 */
    fun upsertIngredientGroup(group: IngredientGroup): Result<CookingBackpackState> =
        updateState { cur ->
            val next = cur.ingredientGroups.filterNot { it.id == group.id } + group
            cur.copy(
                ingredientGroups = CookingIngredientPolicy.sanitizeCustomGroups(next),
                updatedAtMs = clock(),
            )
        }

    fun deleteIngredientGroup(groupId: String): Result<CookingBackpackState> =
        updateState { cur ->
            cur.copy(
                ingredientGroups = cur.ingredientGroups.filterNot { it.id == groupId.trim() },
                updatedAtMs = clock(),
            )
        }

    /** 切换螃蟹防误烧护栏开关（PR #1601）。 */
    fun setCrabGuardEnabled(enabled: Boolean): Result<CookingBackpackState> =
        updateState { cur ->
            if (cur.crabGuardEnabled == enabled) cur else cur.copy(crabGuardEnabled = enabled, updatedAtMs = clock())
        }

    /** 设置账号维度「不使用的物品」清单（规范烹饪食材 item_id，自动去重保序）。 */
    fun setExcludedItems(itemIds: List<String>): Result<CookingBackpackState> =
        updateState { cur ->
            val clean = sanitizeExcludedItems(itemIds)
            if (cur.excludedItems == clean) cur else cur.copy(excludedItems = clean, updatedAtMs = clock())
        }

    /** 显式清空当前账号背包状态并解除双损坏写保护。 */
    fun clearAll(): Result<CookingBackpackState> = synchronized(lock) {
        val empty = CookingBackpackState(updatedAtMs = clock())
        guard.clearAndUnblockResult(empty).map {
            loadedFromDisk = true
            _state.value = empty
            empty
        }
    }

    /**
     * 按当前库存、保留策略（含 `all_fish`）与螃蟹护栏生成扁平可用库存映射（供菜谱可做份数与计划反推使用）。
     * 同时按物品 ID 与中文名写入映射键，便于与 `CookingPlanner` 槽位标签直接匹配。
     */
    fun usableStockMap(
        detailsCatalog: CookingDetailsCatalog,
        maxStars: Int = 3,
    ): Map<String, Int> {
        val snapshot = _state.value
        if (snapshot.ingredients.isEmpty()) return emptyMap()
        val out = LinkedHashMap<String, Int>()
        for ((matId, rawCounts) in snapshot.ingredients) {
            val spec = detailsCatalog.findItem(matId)
            val isFish = spec?.isFish ?: (matId.length == 5 && matId.startsWith("41"))
            val unread = snapshot.unreadLevels[matId]?.toSet().orEmpty()
            val budget = CookingIngredientPolicy.evaluateStarredUsableStock(
                materialId = matId,
                rawCounts = rawCounts,
                unreadLevels = unread,
                isFish = isFish,
                reserves = snapshot.reserves,
                maxStars = maxStars,
            )
            if (budget.totalUsable > 0) {
                out[matId] = budget.totalUsable
                if (spec != null && spec.name.isNotBlank()) {
                    out[spec.name] = budget.totalUsable
                }
            }
        }
        return out
    }

    private fun updateState(transform: (CookingBackpackState) -> CookingBackpackState): Result<CookingBackpackState> =
        synchronized(lock) {
            if (!loadedFromDisk) reloadLocked()
            val next = runCatching { transform(_state.value) }.getOrElse { return@synchronized Result.failure(it) }
            guard.saveResult(next).map {
                _state.value = next
                next
            }
        }

    private fun reloadLocked(): CookingBackpackState {
        val loaded = guard.load(nowMs = clock()) ?: CookingBackpackState()
        loadedFromDisk = true
        _state.value = loaded
        return loaded
    }

    private fun decodeValid(raw: String): CookingBackpackState {
        val parsed = json.decodeFromString(CookingBackpackState.serializer(), raw)
        require(parsed.schemaVersion == CookingBackpackState.SCHEMA_VERSION) {
            "Unsupported CookingBackpackState schemaVersion=${parsed.schemaVersion}"
        }
        val cleanIngredients = parsed.ingredients
            .filterKeys { it.isNotBlank() }
            .mapValues { (_, counts) -> normalizeStarCounts(counts) }
        val cleanUnread = parsed.unreadLevels
            .filterKeys { it in cleanIngredients }
            .mapValues { (_, lvls) -> lvls.filter { it in 0..3 }.distinct().sorted() }
            .filterValues { it.isNotEmpty() }
        val cleanReserves = parsed.reserves
            .filterKeys { it.isNotBlank() }
            .mapValues { (_, rule) -> sanitizeReserve(rule) }
            .filterValues { !it.isEmpty }
        return parsed.copy(
            ingredients = cleanIngredients,
            unreadLevels = cleanUnread,
            unresolved = parsed.unresolved.take(MAX_UNRESOLVED_ENTRIES),
            reserves = cleanReserves,
            ingredientGroups = CookingIngredientPolicy.sanitizeCustomGroups(parsed.ingredientGroups),
            excludedItems = sanitizeExcludedItems(parsed.excludedItems),
        )
    }

    private fun sanitizeExcludedItems(raw: List<String>): List<String> {
        if (raw.isEmpty()) return emptyList()
        val seen = LinkedHashSet<String>(raw.size)
        for (entry in raw) {
            val cleaned = entry.trim()
            if (cleaned.isNotEmpty() && seen.size < MAX_EXCLUDED_ITEMS) {
                seen.add(cleaned)
            }
        }
        return seen.toList()
    }

    private fun normalizeStarCounts(counts: List<Int>): List<Int> {
        val clamped = counts.map { it.coerceIn(0, MAX_STACK_COUNT) }
        return when {
            clamped.isEmpty() -> listOf(0)
            clamped.size == 1 -> clamped
            clamped.size >= 3 -> clamped.take(3)
            else -> listOf(clamped[0], clamped[1], 0)
        }
    }

    private fun sanitizeReserve(rule: IngredientReserveRule): IngredientReserveRule {
        val cleanKeep = LinkedHashMap<Int, Int>()
        for ((lvl, raw) in rule.keep) {
            if (lvl !in 0..3) continue
            val v = if (raw == COOKING_KEEP_ALL) COOKING_KEEP_ALL else raw.coerceIn(0, MAX_STACK_COUNT)
            if (v != 0) cleanKeep[lvl] = v
        }
        val cleanStars = rule.stars?.filter { it in 1..3 }?.distinct()?.sorted()?.takeIf { it.isNotEmpty() }
        return IngredientReserveRule(
            keep = cleanKeep,
            stars = cleanStars,
            legacyTotal = rule.legacyTotal.coerceIn(0, MAX_STACK_COUNT),
        )
    }

    companion object {
        const val BACKPACK_FILE_NAME: String = "cooking_backpack.json"
        private const val MAX_STACK_COUNT: Int = 9999
        private const val MAX_UNRESOLVED_ENTRIES: Int = 128
        private const val MAX_EXCLUDED_ITEMS: Int = 512
    }
}
