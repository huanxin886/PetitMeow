package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.Instant
import java.time.ZoneId
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import timber.log.Timber

const val HARVEST_STATS_SCHEMA_VERSION = 1

val HarvestStatsJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
}

/** 单条未识别拾取记录（保留 OCR 原文供后续补词）。 */
@Serializable
data class UnrecognizedHarvestEntry(
    val rawText: String,
    val count: Int = 1,
    val lastSeenAtMs: Long = 0L,
    val kindHint: String = "",
)

/** 单场常驻收获记录（按 06:00 游戏日切分，支持钓鱼 / 赶海 / 捕虫）。 */
@Serializable
data class HarvestSessionRecord(
    val sessionId: String,
    val dayKey: String,
    val kind: String, // "fish" | "shore" | "insect"
    val startedAtMs: Long,
    val updatedAtMs: Long,
    val endedAtMs: Long? = null,
    val totalCount: Int = 0,
    val goldCount: Int = 0,
    val purpleCount: Int = 0,
    val normalCount: Int = 0,
    val radiantCount: Int = 0,
    val newCount: Int = 0,
    val speciesCounts: Map<String, Int> = emptyMap(),
    val radiantSpeciesCounts: Map<String, Int> = emptyMap(),
    val hourlyCounts: List<Int> = List(24) { 0 },
) {
    val harvestKind: HarvestKind get() = HarvestKind.fromWire(kind) ?: HarvestKind.SHORE
}

@Serializable
data class HarvestLedgerFile(
    val schemaVersion: Int = HARVEST_STATS_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val sessions: List<HarvestSessionRecord> = emptyList(),
    val unrecognized: List<UnrecognizedHarvestEntry> = emptyList(),
)

/** 某一分类（鱼类 / 赶海 / 捕虫）的聚合报告快照。 */
data class HarvestKindSummary(
    val kind: HarvestKind,
    val totalCount: Int = 0,
    val goldCount: Int = 0,
    val purpleCount: Int = 0,
    val normalCount: Int = 0,
    val radiantCount: Int = 0,
    val newCount: Int = 0,
    val sessionCount: Int = 0,
    val speciesCounts: Map<String, Int> = emptyMap(),
    val radiantSpeciesCounts: Map<String, Int> = emptyMap(),
    val hourlyCounts: List<Int> = List(24) { 0 },
    val estimatedCoins: Long = 0L,
) {
    val bestHour: Int?
        get() {
            var bestIdx = -1
            var bestVal = 0
            for (h in 0 until minOf(24, hourlyCounts.size)) {
                if (hourlyCounts[h] > bestVal) {
                    bestVal = hourlyCounts[h]
                    bestIdx = h
                }
            }
            return if (bestIdx >= 0) bestIdx else null
        }
}

data class HarvestLedgerSnapshot(
    val updatedAtMs: Long = 0L,
    val sessions: List<HarvestSessionRecord> = emptyList(),
    val unrecognized: List<UnrecognizedHarvestEntry> = emptyList(),
) {
    val days: Set<String> get() = sessions.mapTo(LinkedHashSet()) { it.dayKey }

    fun summarize(
        kind: HarvestKind,
        dayKey: String? = null,
        sessionId: String? = null,
        catalog: HarvestCatalog = HarvestCatalog.EMPTY,
    ): HarvestKindSummary {
        val filtered = sessions.filter { rec ->
            rec.harvestKind == kind &&
                (dayKey == null || rec.dayKey == dayKey) &&
                (sessionId == null || rec.sessionId == sessionId)
        }
        if (filtered.isEmpty()) return HarvestKindSummary(kind = kind)

        var total = 0
        var gold = 0
        var purple = 0
        var normal = 0
        var radiant = 0
        var newCnt = 0
        val speciesMap = LinkedHashMap<String, Int>()
        val radiantMap = LinkedHashMap<String, Int>()
        val hourly = IntArray(24)

        for (s in filtered) {
            total += s.totalCount
            gold += s.goldCount
            purple += s.purpleCount
            normal += s.normalCount
            radiant += s.radiantCount
            newCnt += s.newCount
            for ((k, v) in s.speciesCounts) {
                speciesMap[k] = (speciesMap[k] ?: 0) + v
            }
            for ((k, v) in s.radiantSpeciesCounts) {
                radiantMap[k] = (radiantMap[k] ?: 0) + v
            }
            for (h in 0 until minOf(24, s.hourlyCounts.size)) {
                hourly[h] += s.hourlyCounts[h]
            }
        }

        var coins = 0L
        for ((name, cnt) in speciesMap) {
            val price = catalog.byName[name]?.price ?: 0
            if (price > 0) coins += price.toLong() * cnt.toLong()
        }

        return HarvestKindSummary(
            kind = kind,
            totalCount = total,
            goldCount = gold,
            purpleCount = purple,
            normalCount = normal,
            radiantCount = radiant,
            newCount = newCnt,
            sessionCount = filtered.size,
            speciesCounts = speciesMap.entries
                .sortedByDescending { it.value }
                .associate { it.key to it.value },
            radiantSpeciesCounts = radiantMap,
            hourlyCounts = hourly.toList(),
            estimatedCoins = coins,
        )
    }

    companion object {
        val EMPTY = HarvestLedgerSnapshot()
    }
}

/**
 * 常驻收获统计持久化账本（支持钓鱼 / 赶海 / 捕虫分报告 + 未识别拾取原文留存）。
 * 原子写入 `<storageDir>/harvest_ledger.json`，损坏自动回退 `.bak`。
 */
class HarvestStatsStore(
    private val storageDir: File,
    private val catalogProvider: () -> HarvestCatalog = { HarvestCatalog.EMPTY },
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {
    private val lock = Any()
    private val ledgerFile = File(storageDir, LEDGER_FILE_NAME)
    private val sessionsById = LinkedHashMap<String, HarvestSessionRecord>()
    private val unrecognizedByRaw = LinkedHashMap<String, UnrecognizedHarvestEntry>()

    private val _state = MutableStateFlow(HarvestLedgerSnapshot.EMPTY)
    val state: StateFlow<HarvestLedgerSnapshot> = _state.asStateFlow()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    @Volatile
    private var persistBlocked: Boolean = false
    val isPersistBlocked: Boolean get() = persistBlocked

    internal val storageDirectory: File
        get() = storageDir

    init {
        reload()
    }

    fun snapshot(): HarvestLedgerSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            sessionsById.clear()
            unrecognizedByRaw.clear()
            val nowMs = clock()
            val parsed = when (
                val read = AtomicFileStore.readText(
                    primaryFile = ledgerFile,
                    nowEpochMs = nowMs,
                    decoder = ::decodeValidLedger,
                )
            ) {
                AtomicReadResult.NotFound -> {
                    persistBlocked = false
                    _lastStorageError.value = null
                    null
                }
                is AtomicReadResult.Loaded -> {
                    persistBlocked = false
                    _lastStorageError.value = null
                    read.value
                }
                is AtomicReadResult.RecoveredFromBackup -> {
                    persistBlocked = false
                    Timber.w(read.primaryError, "HarvestStatsStore recovered from .bak: %s", read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    read.value
                }
                is AtomicReadResult.Corrupted -> {
                    persistBlocked = read.isDualCorruption
                    Timber.e(read.primaryError, "HarvestStatsStore corruption [%s] dual=%s: %s", read.errorCode, read.isDualCorruption, read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    null
                }
            }
            if (parsed != null) {
                for (s in parsed.sessions) {
                    if (s.sessionId.isBlank() || s.dayKey.isBlank()) continue
                    sessionsById[s.sessionId] = s
                }
                for (u in parsed.unrecognized) {
                    if (u.rawText.isBlank()) continue
                    unrecognizedByRaw[u.rawText] = u
                }
            }
            publishLocked()
        }
    }

    /** 记录一条收获事件；若传入 rawText 未在目录命中则入账「未识别」并保留原文。 */
    fun recordHarvestItem(
        rawText: String,
        kindHint: HarvestKind? = null,
        rarityOverride: String? = null,
        isRadiant: Boolean = false,
        isNew: Boolean = false,
        sessionId: String? = null,
        timestampMs: Long = clock(),
    ): Boolean {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty()) return false
        val catalog = catalogProvider()
        val match = catalog.match(trimmed, kindHint)
        synchronized(lock) {
            if (!match.matched || match.species == null) {
                val existing = unrecognizedByRaw[trimmed]
                unrecognizedByRaw[trimmed] = UnrecognizedHarvestEntry(
                    rawText = trimmed,
                    count = (existing?.count ?: 0) + 1,
                    lastSeenAtMs = timestampMs,
                    kindHint = kindHint?.wire.orEmpty(),
                )
                pruneUnrecognizedLocked()
                persistLocked(timestampMs)
                publishLocked(timestampMs)
                return false
            }

            val sp = match.species
            val dayKey = serverGameDayKey(timestampMs, zoneId)
            val hour = Instant.ofEpochMilli(timestampMs).atZone(zoneId).hour.coerceIn(0, 23)
            val sid = sessionId?.takeIf { it.isNotBlank() } ?: "harvest_${sp.kind}_$dayKey"
            val prev = sessionsById[sid]
            val rarity = (rarityOverride?.takeIf { it.isNotBlank() } ?: sp.rarity).lowercase()

            val nextSpecies = LinkedHashMap(prev?.speciesCounts.orEmpty())
            nextSpecies[sp.name] = (nextSpecies[sp.name] ?: 0) + 1

            val nextRadiant = LinkedHashMap(prev?.radiantSpeciesCounts.orEmpty())
            if (isRadiant) {
                nextRadiant[sp.name] = (nextRadiant[sp.name] ?: 0) + 1
            }

            val hourly = IntArray(24) { idx -> prev?.hourlyCounts?.getOrNull(idx) ?: 0 }
            hourly[hour] += 1

            sessionsById[sid] = HarvestSessionRecord(
                sessionId = sid,
                dayKey = dayKey,
                kind = sp.kind,
                startedAtMs = prev?.startedAtMs ?: timestampMs,
                updatedAtMs = timestampMs,
                endedAtMs = prev?.endedAtMs,
                totalCount = (prev?.totalCount ?: 0) + 1,
                goldCount = (prev?.goldCount ?: 0) + if (rarity == "gold") 1 else 0,
                purpleCount = (prev?.purpleCount ?: 0) + if (rarity == "purple") 1 else 0,
                normalCount = (prev?.normalCount ?: 0) + if (rarity != "gold" && rarity != "purple") 1 else 0,
                radiantCount = (prev?.radiantCount ?: 0) + if (isRadiant) 1 else 0,
                newCount = (prev?.newCount ?: 0) + if (isNew) 1 else 0,
                speciesCounts = nextSpecies,
                radiantSpeciesCounts = nextRadiant,
                hourlyCounts = hourly.toList(),
            )
            persistLocked(timestampMs)
            publishLocked(timestampMs)
            return true
        }
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase !in HARVEST_METRIC_PHASES) return
        val nowMs = clock()
        when (payload.phase) {
            PHASE_HARVEST_ITEM -> {
                val raw = payload.extras["species"]
                    ?: payload.extras["raw_text"]
                    ?: return
                val kindHint = HarvestKind.fromWire(payload.extras["kind"])
                val rarity = payload.extras["rarity"]
                val isRadiant = payload.extras["is_radiant"] == "true" || payload.extras["radiant"] == "1"
                val isNew = payload.extras["is_new"] == "true" || payload.extras["new"] == "1"
                val sid = payload.extras["session_id"]
                recordHarvestItem(
                    rawText = raw,
                    kindHint = kindHint,
                    rarityOverride = rarity,
                    isRadiant = isRadiant,
                    isNew = isNew,
                    sessionId = sid,
                    timestampMs = nowMs,
                )
            }
            PHASE_HARVEST_SESSION_END -> {
                val sid = payload.extras["session_id"]?.takeIf { it.isNotBlank() } ?: return
                synchronized(lock) {
                    val prev = sessionsById[sid] ?: return
                    sessionsById[sid] = prev.copy(updatedAtMs = nowMs, endedAtMs = nowMs)
                    persistLocked(nowMs)
                    publishLocked(nowMs)
                }
            }
        }
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val prevBlocked = persistBlocked
        sessionsById.clear()
        unrecognizedByRaw.clear()
        persistBlocked = false
        val ok = persistLocked(clock())
        if (!ok) {
            persistBlocked = prevBlocked
        } else {
            _lastStorageError.value = null
        }
        publishLocked()
        ok
    }

    fun clearKind(kind: HarvestKind): Boolean = synchronized(lock) {
        val removed = sessionsById.entries.removeIf { it.value.harvestKind == kind }
        if (removed) {
            persistLocked(clock())
            publishLocked()
        }
        removed
    }

    fun clearUnrecognized(): Boolean = synchronized(lock) {
        if (unrecognizedByRaw.isEmpty()) return false
        unrecognizedByRaw.clear()
        val ok = persistLocked(clock())
        publishLocked()
        ok
    }

    fun deleteDay(dayKey: String): Boolean = synchronized(lock) {
        val removed = sessionsById.entries.removeIf { it.value.dayKey == dayKey }
        if (removed) {
            persistLocked(clock())
            publishLocked()
        }
        removed
    }

    fun deleteSession(sessionId: String): Boolean = synchronized(lock) {
        if (sessionsById.remove(sessionId) == null) return false
        persistLocked(clock())
        publishLocked()
        true
    }

    private fun pruneUnrecognizedLocked() {
        if (unrecognizedByRaw.size <= MAX_UNRECOGNIZED_ENTRIES) return
        val sorted = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs }
        unrecognizedByRaw.clear()
        for (entry in sorted.take(MAX_UNRECOGNIZED_ENTRIES)) {
            unrecognizedByRaw[entry.rawText] = entry
        }
    }

    private fun decodeValidLedger(raw: String): HarvestLedgerFile {
        val parsed = HarvestStatsJson.decodeFromString<HarvestLedgerFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid harvest ledger schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun isValidLedgerJson(raw: String): Boolean =
        runCatching { decodeValidLedger(raw) }.isSuccess

    private fun persistLocked(nowMs: Long): Boolean {
        if (persistBlocked) {
            Timber.e("Blocked harvest ledger persist due to unresolved dual corruption: %s", ledgerFile.absolutePath)
            return false
        }
        val payload = HarvestLedgerFile(
            schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
            updatedAtMs = nowMs,
            sessions = sessionsById.values.sortedByDescending { it.updatedAtMs },
            unrecognized = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs },
        )
        val encoded = runCatching {
            HarvestStatsJson.encodeToString(HarvestLedgerFile.serializer(), payload)
        }.onFailure { err ->
            Timber.w(err, "Failed to encode harvest stats ledger")
        }.getOrNull() ?: return false

        val result = AtomicFileStore.writeTextAtomic(
            target = ledgerFile,
            content = encoded,
            maintainBackup = true,
            existingValidator = ::isValidLedgerJson,
        )
        if (!result.ok) {
            Timber.w(result.cause, "Failed to persist harvest stats ledger [%s]: %s", result.errorCode, result.errorMessage)
            _lastStorageError.value = result.toErrorInfo(nowMs)
            return false
        }
        return true
    }

    private fun publishLocked(nowMs: Long = clock()) {
        _state.value = HarvestLedgerSnapshot(
            updatedAtMs = nowMs,
            sessions = sessionsById.values.sortedByDescending { it.updatedAtMs },
            unrecognized = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs },
        )
    }

    companion object {
        const val LEDGER_FILE_NAME = "harvest_ledger.json"
        const val MAX_UNRECOGNIZED_ENTRIES = 200
        const val PHASE_HARVEST_SESSION_START = "harvest_session_start"
        const val PHASE_HARVEST_ITEM = "harvest_item"
        const val PHASE_HARVEST_SESSION_END = "harvest_session_end"

        val HARVEST_METRIC_PHASES: Set<String> = setOf(
            PHASE_HARVEST_SESSION_START,
            PHASE_HARVEST_ITEM,
            PHASE_HARVEST_SESSION_END,
        )
    }
}

/** 进程级常驻收获统计总线，与 [FishingStatsBus] 对称。 */
object HarvestStatsBus {
    private const val MAX_PENDING_BEFORE_INIT = 256

    private val lock = Any()
    private var store: HarvestStatsStore? = null
    private var catalogProvider: () -> HarvestCatalog = { HarvestCatalog.EMPTY }
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var zoneProvider: ZoneId = ZoneId.systemDefault()
    private val pendingBeforeInit = ArrayList<ParsedMetricPayload>()

    private val _state = MutableStateFlow(HarvestLedgerSnapshot.EMPTY)
    val state: StateFlow<HarvestLedgerSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        catalogProvider: () -> HarvestCatalog = { HarvestCatalog.EMPTY },
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): HarvestStatsStore {
        val created = HarvestStatsStore(
            storageDir = storageDir,
            catalogProvider = catalogProvider,
            clock = clock,
            zoneId = zoneId,
        )
        synchronized(lock) {
            this.catalogProvider = catalogProvider
            this.clockProvider = clock
            this.zoneProvider = zoneId
            store = created
            if (pendingBeforeInit.isNotEmpty()) {
                for (p in pendingBeforeInit) created.onMetric(p)
                pendingBeforeInit.clear()
            }
            _state.value = created.state.value
        }
        return created
    }

    /** 切换多账号账本目录时原地重建底层 store 并刷新流；目录未变时直接复用避免丢失运行态。 */
    fun switchStorageDir(storageDir: File): HarvestStatsStore = synchronized(lock) {
        val current = store
        if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
            return@synchronized current
        }
        val created = HarvestStatsStore(
            storageDir = storageDir,
            catalogProvider = catalogProvider,
            clock = clockProvider,
            zoneId = zoneProvider,
        )
        store = created
        _state.value = created.state.value
        created
    }

    fun reload() {
        synchronized(lock) {
            val active = store ?: return
            active.reload()
            _state.value = active.state.value
        }
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase !in HarvestStatsStore.HARVEST_METRIC_PHASES) return
        synchronized(lock) {
            val active = store
            if (active == null) {
                if (pendingBeforeInit.size < MAX_PENDING_BEFORE_INIT) {
                    pendingBeforeInit.add(payload)
                }
                return
            }
            runCatching {
                active.onMetric(payload)
                _state.value = active.state.value
            }.onFailure { err ->
                Timber.w(err, "HarvestStatsBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearAll()
        _state.value = active.state.value
        ok
    }

    fun clearKind(kind: HarvestKind): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearKind(kind)
        _state.value = active.state.value
        ok
    }

    fun clearUnrecognized(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearUnrecognized()
        _state.value = active.state.value
        ok
    }

    fun deleteDay(dayKey: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.deleteDay(dayKey)
        _state.value = active.state.value
        ok
    }

    fun deleteSession(sessionId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.deleteSession(sessionId)
        _state.value = active.state.value
        ok
    }

    fun currentStore(): HarvestStatsStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            pendingBeforeInit.clear()
            _state.value = HarvestLedgerSnapshot.EMPTY
        }
    }
}
