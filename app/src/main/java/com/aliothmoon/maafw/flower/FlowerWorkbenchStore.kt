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
            PersistedState(
                inventory = sanitizedInv,
                ledger = raw.ledger.filterKeys { it in FlowerCatalog.KNOWN_FLOWER_KEYS },
                journal = sanitizedJournal,
            )
        }.getOrDefault(PersistedState())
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
