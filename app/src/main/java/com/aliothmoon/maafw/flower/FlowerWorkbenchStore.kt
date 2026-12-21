package com.aliothmoon.maafw.flower

import android.content.Context
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import java.io.File

/**
 * 杂交种花工作台本地持久化存储（纯离线 JSON，零 PII）。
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

    private val stateFile: File
        get() = File(context.filesDir, "flower_workbench_state.json")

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

    fun loadState(): PersistedState {
        val file = stateFile
        if (!file.isFile) return PersistedState()
        return runCatching {
            val raw = json.decodeFromString<PersistedState>(file.readText(Charsets.UTF_8))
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
        }.getOrDefault(PersistedState())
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

    private val ioLock = Any()

    fun saveState(state: PersistedState): Result<Unit> = synchronized(ioLock) {
        runCatching {
            val target = stateFile
            val parent = target.parentFile
            if (parent != null && !parent.exists()) {
                parent.mkdirs()
            }
            val payload = json.encodeToString(state)
            val tmp = File.createTempFile("${target.name}.", ".tmp", parent)
            try {
                tmp.writeText(payload, Charsets.UTF_8)
                if (!tmp.renameTo(target)) {
                    target.writeText(payload, Charsets.UTF_8)
                    tmp.delete()
                }
            } catch (t: Throwable) {
                tmp.delete()
                throw t
            }
        }
    }
}
