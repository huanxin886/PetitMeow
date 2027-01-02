package com.aliothmoon.maafw.backpack

import com.aliothmoon.maafw.cooking.CookingBackpackState
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/** 单次页签扫描输入（供批量原子落盘 [BackpackInventoryStore.applyBatchScanResult] 使用）。 */
data class BagSectionScanInput(
    val items: Map<String, Int?>,
    val unknown: Int,
    val whole: Boolean = (unknown == 0),
)

/**
 * 账号维度六页签背包库存持久化仓库（上游 PR #1606 / #1617 / #1635）。
 *
 * 设计约束：
 * - 与 [com.aliothmoon.maafw.cooking.CookingBackpackStore] 同构：直接接收账号目录 [File]、支持 [switchDir] 分账隔离；
 * - 依托 [GuardedJsonStore] 实现原子落盘、`.bak` 自动恢复与主备双损坏 fail-closed 写保护；
 * - 严格保留「沿用旧数（`carried`）」「手动改数（`edited`）」「纯手动页签（`manual`）」语义，绝不把未扫到的项误当成 0。
 */
class BackpackInventoryStore(
    initialDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    deferInitialLoad: Boolean = false,
    private val microClock: () -> Long = InventoryMicrosecondClock::nowUs,
) {
    private val lock = Any()
    private val json = AppJson.DefaultEncoded

    @Volatile
    private var currentDir: File = initialDir

    @Volatile
    private var loadedFromDisk: Boolean = false
    val isLoaded: Boolean get() = loadedFromDisk

    private val _state = MutableStateFlow(BackpackInventoryState())
    val state: StateFlow<BackpackInventoryState> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "BackpackInventoryStore",
        fileProvider = { File(currentDir, BACKPACK_INVENTORY_FILE_NAME) },
        decoder = ::decodeValid,
        encoder = { data -> json.encodeToString(BackpackInventoryState.serializer(), data) },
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

    fun ensureLoaded(): BackpackInventoryState {
        if (loadedFromDisk) return _state.value
        return synchronized(lock) {
            if (loadedFromDisk) _state.value else reloadLocked()
        }
    }

    /** 切换至新账号目录并立即重载该账号的六页签库存状态。 */
    fun switchDir(newDir: File): BackpackInventoryState = synchronized(lock) {
        currentDir = newDir
        reloadLocked()
    }

    fun reload(): BackpackInventoryState = synchronized(lock) {
        reloadLocked()
    }

    /**
     * 写入单页签扫描结果：
     * - 当 `unknown > 0 || !whole` 时，将上次扫描/手录见过而本次未出现的物品转入 `carried`，并保留最早的 `carriedAtMs`；
     * - 当 `unknown == 0 && whole` 时，清空 `carried` 与 `edited`（未出现的同页签物品确认已用完），并推进 `wholeUs`；
     * - 若传入 [startedAtUs]，在扫描期间被手改或增量结算过的条目（`calibratedUs >= startedAtUs || adjustedUs >= startedAtUs`）
     *   将保持原样不被迟到扫描覆写。
     */
    fun applyScanResult(
        section: BagSectionId,
        items: Map<String, Int?>,
        unknown: Int,
        whole: Boolean = (unknown == 0),
        nowMs: Long = clock(),
        startedAtUs: Long? = null,
        observedAtUs: Long = microClock(),
    ): Result<BackpackInventoryState> = applyBatchScanResult(
        scans = mapOf(section to BagSectionScanInput(items = items, unknown = unknown, whole = whole)),
        nowMs = nowMs,
        startedAtUs = startedAtUs,
        observedAtUs = observedAtUs,
    )

    /** 一次原子写盘更新多个扫描页签与微秒级校准戳，其余未扫描页签保持原样。 */
    fun applyBatchScanResult(
        scans: Map<BagSectionId, BagSectionScanInput>,
        nowMs: Long = clock(),
        startedAtUs: Long? = null,
        observedAtUs: Long = microClock(),
    ): Result<BackpackInventoryState> {
        if (scans.isEmpty()) return Result.success(ensureLoaded())
        return updateState(nowMs) { cur ->
            val nextSections = LinkedHashMap<String, BagSectionState>(cur.sections)
            var nextBalances = cur.balances
            val calibratedTouched = LinkedHashMap<String, MutableSet<Int>>()

            for ((sectionId, input) in scans) {
                val rawCleanItems = sanitizeItems(input.items)
                val safeUnknown = input.unknown.coerceIn(0, MAX_COUNT)
                val effectiveWhole = safeUnknown == 0 && input.whole
                val previous = cur.sections[sectionId.key]

                // 保护扫描启动后已被用户手改或制作/赠礼变更的物品，避免迟到扫描回滚更新的余额
                val protectedIds = if (startedAtUs != null && startedAtUs > 0L) {
                    collectProtectedIds(previous, cur.balances, startedAtUs)
                } else {
                    emptySet()
                }

                val mergedItems = LinkedHashMap<String, Int?>(rawCleanItems.size + protectedIds.size)
                val nextEdited = LinkedHashMap<String, Long>()
                val nextMinimum = LinkedHashSet<String>()

                for ((id, count) in rawCleanItems) {
                    if (id in protectedIds) continue
                    mergedItems[id] = count
                    if (count != null || sectionId == BagSectionId.FURNITURE || sectionId == BagSectionId.CLOTHING) {
                        calibratedTouched.getOrPut(id) { LinkedHashSet() }.add(0)
                    }
                }
                if (previous != null && protectedIds.isNotEmpty()) {
                    for (id in protectedIds) {
                        if (id in previous.items) {
                            mergedItems[id] = previous.items[id]
                        }
                        previous.edited[id]?.let { nextEdited[id] = it }
                        if (id in previous.minimum && id in mergedItems) {
                            nextMinimum.add(id)
                        }
                    }
                }

                if (effectiveWhole) {
                    nextBalances = nextBalances.withWhole(sectionId, observedAtUs)
                    if (previous != null) {
                        for (oldId in previous.items.keys + previous.carried.keys) {
                            if (oldId !in protectedIds && oldId !in mergedItems) {
                                calibratedTouched.getOrPut(oldId) { LinkedHashSet() }.add(0)
                            }
                        }
                    }
                }

                val (carriedMap, carriedAt) = if (!effectiveWhole) {
                    computeCarried(previous, mergedItems, protectedIds) ?: (emptyMap<String, Int?>() to null)
                } else {
                    emptyMap<String, Int?>() to null
                }

                nextSections[sectionId.key] = BagSectionState(
                    items = mergedItems,
                    unknown = safeUnknown,
                    whole = effectiveWhole,
                    source = BagSectionState.SOURCE_SCAN,
                    updatedAtMs = nowMs,
                    carried = carriedMap,
                    carriedAtMs = carriedAt,
                    edited = nextEdited,
                    minimum = nextMinimum,
                )
            }

            if (calibratedTouched.isNotEmpty()) {
                nextBalances = nextBalances.withCalibratedBatch(calibratedTouched, observedAtUs)
            }
            cur.copy(
                sections = nextSections,
                updatedAtMs = nowMs,
                balances = nextBalances,
            )
        }
    }

    /**
     * 手动修改单页签单项物品件数（对齐上游 PR #1635 `edit_section` + PR #1937 `calibrated_us` 推进）：
     * - `count == null || count <= 0`：从 `items`、`carried`、`minimum` 移除，写入 `edited[itemId] = nowMs`
     *   并推进 `balances.calibratedUs[itemId][0]`（清零校准戳保留在账本中，防旧扫描/旧制作复活）；
     * - `count > 0`：写入 `items[itemId]`、移除 `carried`/`minimum`、写入 `edited` 并推进 `calibratedUs`；
     * - 若该页签从未扫描过，创建 `source = "manual"`、`whole = false` 的页签，未提及项保持未知；
     * - 若该页签曾扫描过，保留原扫描时间 `updatedAtMs`、`source` 与 `unknown`。
     */
    fun editSingleItem(
        section: BagSectionId,
        itemId: String,
        count: Int?,
        nowMs: Long = clock(),
        nowUs: Long = microClock(),
    ): Result<BackpackInventoryState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) {
            return Result.failure(IllegalArgumentException("itemId must not be blank"))
        }
        return updateState(nowMs) { cur ->
            val previous = cur.sections[section.key]
            val base = previous ?: BagSectionState(
                items = emptyMap(),
                unknown = 0,
                whole = false,
                source = BagSectionState.SOURCE_MANUAL,
                updatedAtMs = nowMs,
            )
            val nextItems = LinkedHashMap<String, Int?>(base.items)
            val nextCarried = LinkedHashMap<String, Int?>(base.carried)
            val nextEdited = LinkedHashMap<String, Long>(base.edited)
            val nextMinimum = LinkedHashSet<String>(base.minimum)

            if (count == null || count <= 0) {
                nextItems.remove(cleanId)
            } else {
                if (cleanId !in nextItems && nextItems.size >= MAX_ITEMS) {
                    throw IllegalStateException("Section ${section.key} exceeds max items ($MAX_ITEMS)")
                }
                nextItems[cleanId] = count.coerceIn(1, MAX_COUNT)
            }
            nextCarried.remove(cleanId)
            nextMinimum.remove(cleanId)
            if (cleanId !in nextEdited && nextEdited.size >= MAX_ITEMS) {
                throw IllegalStateException("Section ${section.key} exceeds max edited entries ($MAX_ITEMS)")
            }
            nextEdited[cleanId] = nowMs

            val nextCarriedAt = if (nextCarried.isEmpty()) null else base.carriedAtMs
            val nextSections = LinkedHashMap<String, BagSectionState>(cur.sections)
            nextSections[section.key] = base.copy(
                items = nextItems,
                carried = nextCarried,
                carriedAtMs = nextCarriedAt,
                edited = nextEdited,
                minimum = nextMinimum,
            )
            cur.copy(
                sections = nextSections,
                updatedAtMs = nowMs,
                balances = cur.balances.withCalibrated(cleanId, listOf(0), nowUs),
            )
        }
    }

    /**
     * 记录一次仅推进 `adjustedUs`（绝不移动 `calibratedUs`）的增量变动，供赠礼/撤销等非替换操作使用。
     */
    fun recordAdjustment(
        itemId: String,
        levels: Set<Int> = setOf(0),
        atUs: Long = microClock(),
        nowMs: Long = clock(),
    ): Result<BackpackInventoryState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty() || levels.isEmpty()) return Result.success(ensureLoaded())
        return updateState(nowMs) { cur ->
            cur.copy(
                updatedAtMs = nowMs,
                balances = cur.balances.withAdjusted(cleanId, levels, atUs),
            )
        }
    }

    /**
     * 对单页签已知库存应用增量偏移（如赠礼 `-1` 或撤回赠礼 `+1`）：
     * 仅更新余额与 `adjustedUs`，**绝不推进 `calibratedUs`**，确保既有校准点与独立制作扣料语义不受破坏。
     */
    fun applyItemDelta(
        section: BagSectionId,
        itemId: String,
        delta: Int,
        nowMs: Long = clock(),
        nowUs: Long = microClock(),
    ): Result<BackpackInventoryState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty() || delta == 0) return Result.success(ensureLoaded())
        return updateState(nowMs) { cur ->
            val existingSection = cur.sections[section.key] ?: return@updateState cur
            val current = existingSection.items[cleanId] ?: return@updateState cur
            val nextCount = (current + delta).coerceIn(0, MAX_COUNT)
            val nextItems = LinkedHashMap<String, Int?>(existingSection.items)
            val nextEdited = LinkedHashMap<String, Long>(existingSection.edited)
            if (nextCount > 0) {
                nextItems[cleanId] = nextCount
            } else {
                nextItems.remove(cleanId)
            }
            nextEdited[cleanId] = nowMs
            val nextSections = LinkedHashMap<String, BagSectionState>(cur.sections)
            nextSections[section.key] = existingSection.copy(
                items = nextItems,
                edited = nextEdited,
            )
            cur.copy(
                sections = nextSections,
                updatedAtMs = nowMs,
                balances = cur.balances.withAdjusted(cleanId, listOf(0), nowUs),
            )
        }
    }

    /**
     * 对当前账号账本执行单物品+星级区间的 [BalanceDecision] 裁决（`Apply` / `Covered` / `Review`）。
     */
    fun decide(
        itemId: String,
        levels: IntRange = 0..0,
        startUs: Long,
        endUs: Long,
        includeAdjusted: Boolean = false,
        cached: Boolean = false,
    ): BalanceDecision {
        val balances = ensureLoaded().balances
        return InventoryBalanceLedger.decide(
            calibratedUs = balances.calibratedUs,
            adjustedUs = if (includeAdjusted) balances.adjustedUs else null,
            itemId = itemId.trim(),
            levels = levels,
            startUs = startUs,
            endUs = endUs,
            cached = cached,
        )
    }

    /**
     * 在同一存储互斥锁内执行原子事务并一次性持久化 `sections` 与 `balances`（含结算游标）。
     * 若 [transform] 返回与当前状态相同的引用（无实质变更），跳过写盘直接返回成功。
     */
    fun mutateAtomic(
        nowMs: Long = clock(),
        transform: (BackpackInventoryState) -> BackpackInventoryState,
    ): Result<BackpackInventoryState> = synchronized(lock) {
        if (!loadedFromDisk) reloadLocked()
        val cur = _state.value
        val next = runCatching { transform(cur) }.getOrElse { return@synchronized Result.failure(it) }
        if (next === cur || next == cur) return@synchronized Result.success(cur)
        guard.saveResult(next, nowMs = nowMs).map {
            _state.value = next
            next
        }
    }

    /** 构造当前内存快照对应的统一货架视图（可同时并入料理食材库存状态）。 */
    fun bagShelves(cookingState: CookingBackpackState? = null): BagShelves =
        _state.value.toBagShelves(cookingState)

    /** 显式清空当前账号六页签背包数据并解除双损坏写保护。 */
    fun clearAll(nowMs: Long = clock()): Result<BackpackInventoryState> = synchronized(lock) {
        val empty = BackpackInventoryState(updatedAtMs = nowMs)
        guard.clearAndUnblockResult(empty, nowMs = nowMs).map {
            loadedFromDisk = true
            _state.value = empty
            empty
        }
    }

    private fun updateState(
        nowMs: Long,
        transform: (BackpackInventoryState) -> BackpackInventoryState,
    ): Result<BackpackInventoryState> = synchronized(lock) {
        if (!loadedFromDisk) reloadLocked()
        val next = runCatching { transform(_state.value) }.getOrElse { return@synchronized Result.failure(it) }
        guard.saveResult(next, nowMs = nowMs).map {
            _state.value = next
            next
        }
    }

    private fun reloadLocked(): BackpackInventoryState {
        val loaded = guard.load(nowMs = clock()) ?: BackpackInventoryState()
        loadedFromDisk = true
        _state.value = loaded
        return loaded
    }

    private fun decodeValid(raw: String): BackpackInventoryState {
        val parsed = json.decodeFromString(BackpackInventoryState.serializer(), raw)
        require(parsed.schemaVersion == BackpackInventoryState.SCHEMA_VERSION) {
            "Unsupported BackpackInventoryState schemaVersion=${parsed.schemaVersion}"
        }
        val cleanSections = LinkedHashMap<String, BagSectionState>(parsed.sections.size)
        for ((rawKey, section) in parsed.sections) {
            val sectionId = BagSectionId.parse(rawKey) ?: continue
            val cleanSource = if (section.source == BagSectionState.SOURCE_MANUAL) {
                BagSectionState.SOURCE_MANUAL
            } else {
                BagSectionState.SOURCE_SCAN
            }
            val cleanUnknown = section.unknown.coerceIn(0, MAX_COUNT)
            val cleanItems = sanitizeItems(section.items)
            val cleanCarried = sanitizeItems(section.carried)
            val cleanEdited = LinkedHashMap<String, Long>()
            for ((rawId, stamp) in section.edited) {
                val id = rawId.trim()
                if (id.isNotEmpty() && cleanEdited.size < MAX_ITEMS) {
                    cleanEdited[id] = stamp.coerceAtLeast(0L)
                }
            }
            val cleanMinimum = LinkedHashSet<String>()
            for (rawId in section.minimum) {
                val id = rawId.trim()
                val cnt = cleanItems[id]
                if (id.isNotEmpty() && cnt != null && cnt > 0 && cleanMinimum.size < MAX_ITEMS) {
                    cleanMinimum.add(id)
                }
            }
            val cleanWhole = if (cleanSource == BagSectionState.SOURCE_MANUAL) {
                false
            } else {
                section.whole && cleanUnknown == 0
            }
            cleanSections[sectionId.key] = BagSectionState(
                items = cleanItems,
                unknown = cleanUnknown,
                whole = cleanWhole,
                source = cleanSource,
                updatedAtMs = section.updatedAtMs.coerceAtLeast(0L),
                carried = cleanCarried,
                carriedAtMs = if (cleanCarried.isEmpty()) null else (section.carriedAtMs ?: section.updatedAtMs),
                edited = cleanEdited,
                minimum = cleanMinimum,
            )
        }
        return BackpackInventoryState(
            schemaVersion = BackpackInventoryState.SCHEMA_VERSION,
            sections = cleanSections,
            updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
            balances = sanitizeBalances(parsed.balances),
        )
    }

    private fun sanitizeBalances(raw: InventoryBalances): InventoryBalances {
        val cleanCalibrated = sanitizeMicroMap(raw.calibratedUs)
        val cleanAdjusted = sanitizeMicroMap(raw.adjustedUs)
        val cleanWhole = LinkedHashMap<String, Long>()
        for ((rawKey, ts) in raw.wholeUs) {
            val sectionId = BagSectionId.parse(rawKey) ?: continue
            if (ts > 0L) {
                cleanWhole[sectionId.key] = ts
            }
        }
        val cleanApplied = LinkedHashMap<String, SettlementCursor>()
        for ((rawSource, cursor) in raw.applied) {
            val source = rawSource.trim()
            val session = cursor.session.trim()
            if (source.isNotEmpty() && session.isNotEmpty() && cursor.batches > 0 && cursor.endUs > 0L) {
                cleanApplied[source] = cursor.copy(session = session)
            }
        }
        return InventoryBalances(
            calibratedUs = cleanCalibrated,
            adjustedUs = cleanAdjusted,
            wholeUs = cleanWhole,
            applied = cleanApplied,
        )
    }

    private fun sanitizeMicroMap(raw: Map<String, List<Long>>): Map<String, List<Long>> {
        if (raw.isEmpty()) return emptyMap()
        val out = LinkedHashMap<String, List<Long>>(minOf(raw.size, MAX_ITEMS))
        for ((rawId, levels) in raw) {
            if (out.size >= MAX_ITEMS) break
            val id = rawId.trim()
            if (id.isEmpty() || levels.size != INVENTORY_MAX_STARS || levels.any { it < 0L }) continue
            if (levels.any { it > 0L }) {
                out[id] = levels.toList()
            }
        }
        return out
    }

    private fun collectProtectedIds(
        previous: BagSectionState?,
        balances: InventoryBalances,
        startedAtUs: Long,
    ): Set<String> {
        val candidates = LinkedHashSet<String>()
        if (previous != null) {
            candidates.addAll(previous.items.keys)
            candidates.addAll(previous.carried.keys)
            candidates.addAll(previous.edited.keys)
        }
        candidates.addAll(balances.calibratedUs.keys)
        candidates.addAll(balances.adjustedUs.keys)
        val protected = LinkedHashSet<String>()
        for (id in candidates) {
            val cal = balances.calibratedFor(id)[0]
            val adj = balances.adjustedFor(id)[0]
            if (maxOf(cal, adj) >= startedAtUs) {
                protected.add(id)
            }
        }
        return protected
    }

    private fun sanitizeItems(raw: Map<String, Int?>): Map<String, Int?> {
        if (raw.isEmpty()) return emptyMap()
        val clean = LinkedHashMap<String, Int?>(minOf(raw.size, MAX_ITEMS))
        for ((rawId, count) in raw) {
            if (clean.size >= MAX_ITEMS) break
            val id = rawId.trim()
            if (id.isEmpty()) continue
            if (count == null) {
                clean[id] = null
            } else if (count > 0) {
                clean[id] = count.coerceAtMost(MAX_COUNT)
            }
        }
        return clean
    }

    /**
     * 计算沿用旧数（优先保留较新一次扫描的 `items`，再补充更早的 `carried`，总条目上限 [MAX_ITEMS]）。
     * `carriedAtMs` 始终取所有被沿用条目的最早扫描时间，与上游 `backpack_counts.rs` `carried()` 严格一致。
     */
    private fun computeCarried(
        previous: BagSectionState?,
        newItems: Map<String, Int?>,
        excludedIds: Set<String> = emptySet(),
    ): Pair<Map<String, Int?>, Long>? {
        if (previous == null) return null
        val kept = LinkedHashMap<String, Int?>()
        var oldest: Long? = null

        fun absorb(sourceMap: Map<String, Int?>, stampMs: Long) {
            for ((id, count) in sourceMap) {
                if (kept.size >= MAX_ITEMS) break
                if (id !in newItems && id !in excludedIds && id !in kept) {
                    kept[id] = count
                    oldest = if (oldest == null) stampMs else minOf(oldest!!, stampMs)
                }
            }
        }

        absorb(previous.items, previous.updatedAtMs)
        absorb(previous.carried, previous.carriedAtMs ?: previous.updatedAtMs)

        val resolvedOldest = oldest ?: return null
        return if (kept.isEmpty()) null else (kept to resolvedOldest)
    }

    companion object {
        const val BACKPACK_INVENTORY_FILE_NAME: String = "backpack_inventory.json"
        const val MAX_ITEMS: Int = 4096
        const val MAX_COUNT: Int = 999_999
    }
}
