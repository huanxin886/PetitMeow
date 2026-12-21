package com.aliothmoon.maafw.flower

import android.content.Context
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.io.IOException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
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

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    /** 主备双损坏后置位，阻断自动写盘静默覆写原路径；仅显式 [clearAll] 或外部修复后 [loadState] 解除。 */
    @Volatile
    private var persistBlocked: Boolean = false
    val isPersistBlocked: Boolean get() = persistBlocked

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

    private fun decodeState(raw: String): PersistedState =
        json.decodeFromString<PersistedState>(raw)

    private fun isValidStateJson(raw: String): Boolean =
        runCatching { decodeState(raw) }.isSuccess

    fun loadState(): PersistedState = synchronized(ioLock) {
        val file = stateFile
        val nowMs = System.currentTimeMillis()
        val raw = when (
            val read = AtomicFileStore.readText(
                primaryFile = file,
                nowEpochMs = nowMs,
                decoder = ::decodeState,
            )
        ) {
            AtomicReadResult.NotFound -> {
                persistBlocked = false
                _lastStorageError.value = null
                return@synchronized PersistedState()
            }
            is AtomicReadResult.Loaded -> {
                persistBlocked = false
                _lastStorageError.value = null
                read.value
            }
            is AtomicReadResult.RecoveredFromBackup -> {
                persistBlocked = false
                Timber.w(read.primaryError, "FlowerWorkbenchStore recovered from .bak: %s", read.message)
                _lastStorageError.value = read.toErrorInfo(nowMs)
                read.value
            }
            is AtomicReadResult.Corrupted -> {
                persistBlocked = read.isDualCorruption
                Timber.e(
                    read.primaryError,
                    "FlowerWorkbenchStore corruption [%s] dual=%s: %s",
                    read.errorCode,
                    read.isDualCorruption,
                    read.message,
                )
                _lastStorageError.value = read.toErrorInfo(nowMs)
                return@synchronized PersistedState()
            }
        }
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
        if (persistBlocked) {
            val msg = "Blocked flower workbench persist due to unresolved dual corruption: ${stateFile.absolutePath}"
            Timber.e(msg)
            return@synchronized Result.failure(IOException(msg))
        }
        val payload = runCatching { json.encodeToString(state) }.getOrElse { return@synchronized Result.failure(it) }
        val result = AtomicFileStore.writeTextAtomic(
            target = stateFile,
            content = payload,
            maintainBackup = true,
            existingValidator = ::isValidStateJson,
        )
        if (result.ok) {
            Result.success(Unit)
        } else {
            Timber.w(result.cause, "FlowerWorkbenchStore persist failed [%s]: %s", result.errorCode, result.errorMessage)
            _lastStorageError.value = result.toErrorInfo(System.currentTimeMillis())
            Result.failure(result.cause ?: IOException(result.errorMessage ?: "Failed to persist flower workbench state"))
        }
    }

    /** 显式清空工作台持久化状态并解除双损坏写保护。 */
    fun clearAll(): Result<Unit> = synchronized(ioLock) {
        val prevBlocked = persistBlocked
        persistBlocked = false
        val res = saveState(PersistedState())
        if (res.isFailure) {
            persistBlocked = prevBlocked
        } else {
            _lastStorageError.value = null
        }
        res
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
