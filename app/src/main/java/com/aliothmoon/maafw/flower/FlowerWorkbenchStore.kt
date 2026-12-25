package com.aliothmoon.maafw.flower

import io.github.huanxin886.petitmeow.core.json.AppJson
import android.content.Context
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.StateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import timber.log.Timber

/**
 * 杂交种花工作台本地持久化存储（纯离线 JSON，零 PII，依托 M0 [AtomicFileStore] 原子写盘、`.bak` 镜像与双损坏隔离保护）。
 */
class FlowerWorkbenchStore(private val context: Context) {

    @Serializable
    data class PersistedState(
        val inventory: Map<String, Int> = emptyMap(),
        val ledger: Map<String, StockNote> = emptyMap(),
        val journal: List<FlowerObservation> = emptyList(),
        val collected: Set<String> = emptySet(),
    )

    private val json = AppJson.DefaultEncoded

    private val ioLock = Any()

    private val stateFile: File
        get() = File(context.filesDir, "flower_workbench_state.json")

    private val guard = GuardedJsonStore(
        storeName = "FlowerWorkbenchStore",
        fileProvider = { stateFile },
        decoder = { raw -> json.decodeFromString<PersistedState>(raw) },
        encoder = { state -> json.encodeToString(state) },
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError

    /** 主备双损坏后置位，阻断自动写盘静默覆写原路径；仅显式 [clearAll] 或外部修复后 [loadState] 解除。 */
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    @Volatile
    private var cachedDetails: Map<String, FlowerDetailEntry>? = null

    fun loadDetails(): Map<String, FlowerDetailEntry> {
        cachedDetails?.let { return it }
        val loaded = runCatching {
            context.assets.open("data/flower_details.json").bufferedReader(Charsets.UTF_8).use {
                FlowerCatalog.parseFlowerDetails(it.readText())
            }
        }.getOrDefault(emptyMap())
        cachedDetails = loaded
        return loaded
    }

    fun loadState(): PersistedState = synchronized(ioLock) {
        val raw = guard.load() ?: return@synchronized PersistedState()
        val sanitizedInv = raw.inventory
            .filterKeys { it in FlowerCatalog.KNOWN_FLOWER_KEYS }
            .mapValues { (_, v) -> FlowerBoardAndJournal.clampQty(v) }
            .filterValues { it > 0 }
        val sanitizedJournal = raw.journal.filter { FlowerBoardAndJournal.validSnapshot(it.garden) }
        val sanitizedCollected = raw.collected.filterTo(LinkedHashSet()) { it in FlowerCatalog.KNOWN_FLOWER_KEYS }
        PersistedState(
            inventory = sanitizedInv,
            ledger = raw.ledger.filterKeys { it in FlowerCatalog.KNOWN_FLOWER_KEYS },
            journal = sanitizedJournal,
            collected = sanitizedCollected,
        )
    }

    fun saveState(state: PersistedState): Result<Unit> = synchronized(ioLock) {
        guard.saveResult(state)
    }

    /** 显式清空工作台持久化状态并解除双损坏写保护。 */
    fun clearAll(): Result<Unit> = synchronized(ioLock) {
        guard.clearAndUnblockResult(PersistedState())
    }

    companion object {
        /** 填写手头数量时若 > 0 自动点亮图鉴收集状态（对应上游 #1211 花朵图鉴卡片交互）。 */
        fun updateStockWithAutoCollect(
            state: PersistedState,
            family: FlowerFamilyId,
            color: FlowerColorId,
            qty: Int,
        ): PersistedState {
            val nextInv = FlowerBoardAndJournal.updateFlowerStock(state.inventory, family, color, qty)
            val key = FlowerCatalog.flowerKey(family, color)
            val nextCollected = if (FlowerBoardAndJournal.clampQty(qty) > 0 && key !in state.collected) {
                state.collected + key
            } else {
                state.collected
            }
            return state.copy(inventory = nextInv, collected = nextCollected)
        }

        /** 点击花朵图标切换已收集/未收集状态。 */
        fun toggleCollected(
            state: PersistedState,
            family: FlowerFamilyId,
            color: FlowerColorId,
        ): PersistedState {
            val key = FlowerCatalog.flowerKey(family, color)
            val nextCollected = if (key in state.collected) state.collected - key else state.collected + key
            return state.copy(collected = nextCollected)
        }

        /**
         * PR #1590：合并花朵背包扫描结果时，同步将读到的花朵标为已收集，原有收集勾选不取消。
         */
        fun applyFlowerScanResult(
            state: PersistedState,
            counts: Map<String, Int>,
        ): Pair<PersistedState, FlowerBoardAndJournal.MergeScanResult> {
            val merged = FlowerBoardAndJournal.mergeFlowerScan(state.inventory, counts)
            if (merged.seen.isEmpty()) {
                return state to merged
            }
            val nextCollected = FlowerBoardAndJournal.collectFlowers(state.collected, merged.seen)
            val nextState = state.copy(inventory = merged.next, collected = nextCollected)
            return nextState to merged
        }
    }
}

/**
 * PR #1639：重开工作台时待处理花朵扫描结果的安全合并协调器。
 * 严格等待工作台打开且最新持久化库存加载完成后再消费待合并扫描，防止重开瞬间用旧内存快照覆盖最新库存。
 */
class FlowerScanSyncCoordinator {
    private val lock = Any()
    private var pendingScan: Map<String, Int>? = null
    private var workbenchOpen: Boolean = false
    private var latestStateLoaded: Boolean = false

    fun submitScanResult(counts: Map<String, Int>) = synchronized(lock) {
        if (counts.isNotEmpty()) {
            pendingScan = LinkedHashMap(counts)
        }
    }

    fun hasPendingScan(): Boolean = synchronized(lock) { pendingScan != null }

    /** 工作台打开或重新打开时调用：重置加载就绪标记，强制等待本轮最新库存载入完成。 */
    fun onWorkbenchOpened() = synchronized(lock) {
        workbenchOpen = true
        latestStateLoaded = false
    }

    fun onWorkbenchClosed() = synchronized(lock) {
        workbenchOpen = false
        latestStateLoaded = false
    }

    fun onLatestStateLoaded() = synchronized(lock) {
        if (workbenchOpen) {
            latestStateLoaded = true
        }
    }

    /**
     * 仅在工作台打开且已载入最新持久化库存后消费并合并待处理扫描；否则返回 null 不动原队列。
     */
    fun consumeIfReady(
        latestState: FlowerWorkbenchStore.PersistedState,
    ): Pair<FlowerWorkbenchStore.PersistedState, FlowerBoardAndJournal.MergeScanResult>? = synchronized(lock) {
        if (!workbenchOpen || !latestStateLoaded) return@synchronized null
        val scan = pendingScan ?: return@synchronized null
        pendingScan = null
        FlowerWorkbenchStore.applyFlowerScanResult(latestState, scan)
    }
}
