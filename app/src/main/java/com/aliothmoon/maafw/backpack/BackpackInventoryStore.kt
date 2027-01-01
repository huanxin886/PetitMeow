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
     * - 当 `unknown == 0 && whole` 时，清空 `carried` 与 `edited`（未出现的同页签物品确认已用完）。
     */
    fun applyScanResult(
        section: BagSectionId,
        items: Map<String, Int?>,
        unknown: Int,
        whole: Boolean = (unknown == 0),
        nowMs: Long = clock(),
    ): Result<BackpackInventoryState> = applyBatchScanResult(
        scans = mapOf(section to BagSectionScanInput(items = items, unknown = unknown, whole = whole)),
        nowMs = nowMs,
    )

    /** 一次原子写盘更新多个扫描页签，其余未扫描页签保持原样。 */
    fun applyBatchScanResult(
        scans: Map<BagSectionId, BagSectionScanInput>,
        nowMs: Long = clock(),
    ): Result<BackpackInventoryState> {
        if (scans.isEmpty()) return Result.success(ensureLoaded())
        return updateState(nowMs) { cur ->
            val nextSections = LinkedHashMap<String, BagSectionState>(cur.sections)
            for ((sectionId, input) in scans) {
                val cleanItems = sanitizeItems(input.items)
                val safeUnknown = input.unknown.coerceIn(0, MAX_COUNT)
                val effectiveWhole = safeUnknown == 0 && input.whole
                val previous = cur.sections[sectionId.key]

                val (carriedMap, carriedAt) = if (!effectiveWhole) {
                    computeCarried(previous, cleanItems) ?: (emptyMap<String, Int?>() to null)
                } else {
                    emptyMap<String, Int?>() to null
                }

                nextSections[sectionId.key] = BagSectionState(
                    items = cleanItems,
                    unknown = safeUnknown,
                    whole = effectiveWhole,
                    source = BagSectionState.SOURCE_SCAN,
                    updatedAtMs = nowMs,
                    carried = carriedMap,
                    carriedAtMs = carriedAt,
                    edited = emptyMap(),
                )
            }
            cur.copy(
                sections = nextSections,
                updatedAtMs = nowMs,
            )
        }
    }

    /**
     * 手动修改单页签单项物品件数（对齐上游 PR #1635 `edit_section`）：
     * - `count == null || count <= 0`：从 `items` 与 `carried` 移除，并写入 `edited[itemId] = nowMs`，
     *   使后续 `heldCount` 返回确认零 `HeldCount(0, 0)` 而非未知上界；
     * - `count > 0`：写入 `items[itemId]`、移除 `carried[itemId]`、写入 `edited[itemId] = nowMs`；
     * - 若该页签从未扫描过，创建 `source = "manual"`、`whole = false` 的页签，未提及项保持未知；
     * - 若该页签曾扫描过，保留原扫描时间 `updatedAtMs`、`source` 与 `unknown`。
     */
    fun editSingleItem(
        section: BagSectionId,
        itemId: String,
        count: Int?,
        nowMs: Long = clock(),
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

            if (count == null || count <= 0) {
                nextItems.remove(cleanId)
            } else {
                if (cleanId !in nextItems && nextItems.size >= MAX_ITEMS) {
                    throw IllegalStateException("Section ${section.key} exceeds max items ($MAX_ITEMS)")
                }
                nextItems[cleanId] = count.coerceIn(1, MAX_COUNT)
            }
            nextCarried.remove(cleanId)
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
            )
            cur.copy(
                sections = nextSections,
                updatedAtMs = nowMs,
            )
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
            )
        }
        return BackpackInventoryState(
            schemaVersion = BackpackInventoryState.SCHEMA_VERSION,
            sections = cleanSections,
            updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
        )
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
    ): Pair<Map<String, Int?>, Long>? {
        if (previous == null) return null
        val kept = LinkedHashMap<String, Int?>()
        var oldest: Long? = null

        fun absorb(sourceMap: Map<String, Int?>, stampMs: Long) {
            for ((id, count) in sourceMap) {
                if (kept.size >= MAX_ITEMS) break
                if (id !in newItems && id !in kept) {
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
