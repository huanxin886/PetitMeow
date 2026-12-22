package com.aliothmoon.maafw.flower

import android.content.Context
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.StateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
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

    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
    }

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
    }
}
