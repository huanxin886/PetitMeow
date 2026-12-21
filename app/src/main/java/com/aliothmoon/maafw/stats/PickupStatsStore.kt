package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.ZoneId
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber

const val PICKUP_STATS_SCHEMA_VERSION = 1

val PickupStatsJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
    prettyPrint = true
}

enum class PickupSource(val wire: String) {
    PICKUP("pickup"),
    SHORE("shore"),
    INSECT("insect"),
    OTHER("other");

    companion object {
        fun fromWire(raw: String?): PickupSource = when (raw?.trim()?.lowercase()) {
            "pickup", "forage", "gather" -> PICKUP
            "shore", "beach", "beachcombing" -> SHORE
            "insect", "bug", "catch" -> INSECT
            else -> OTHER
        }
    }
}

enum class PickupSortMode {
    COUNT_DESC,
    RECENT_DESC,
}

@Serializable
data class PickupCorrectionTableFile(
    val schema_version: Int = 1,
    val corrections: Map<String, String> = emptyMap(),
)

/**
 * #421 拾取/获得物品 OCR 文本归一化器：
 * - 解析 `"获得 X xN"` / `"獲得 X xN"` / `"Obtained X xN"` / `"拾取 X ×N"` 等提示文本；
 * - 应用外部 `pickup_ocr_corrections.json` 纠错表；
 * - 拒绝纯符号、空串或过短噪声。
 */
class PickupOcrNormalizer(
    corrections: Map<String, String> = emptyMap(),
) {
    private val correctionMap: Map<String, String> = corrections
        .entries
        .associate { (k, v) -> k.trim() to v.trim() }
        .filter { (k, v) -> k.isNotEmpty() && v.isNotEmpty() }

    data class ParsedPickup(
        val itemName: String,
        val quantity: Int,
        val rawText: String,
    )

    fun parse(rawText: String, explicitQuantity: Int? = null): ParsedPickup? {
        val cleaned = rawText
            .replace('\u3000', ' ')
            .replace(Regex("[\\r\\n\\t]+"), " ")
            .trim()
        if (cleaned.isEmpty()) return null

        var body = cleaned
        val prefixMatch = PREFIX_REGEX.find(body)
        if (prefixMatch != null) {
            body = body.substring(prefixMatch.range.last + 1).trim()
        }

        var parsedQty = 1
        val qtyMatch = TRAILING_QTY_REGEX.find(body)
        if (qtyMatch != null) {
            val n = qtyMatch.groupValues[1].toIntOrNull()
            if (n != null && n > 0) {
                parsedQty = n.coerceAtMost(999)
            }
            body = body.substring(0, qtyMatch.range.first).trim()
        }

        body = body.trim(' ', '·', ':', '：', '!', '！', '。', ',', '，', '[', ']', '【', '】')
        if (body.length < 2 || body.all { it.isDigit() || !it.isLetterOrDigit() }) {
            return null
        }

        val corrected = correctionMap[body] ?: body
        val finalQty = (explicitQuantity?.takeIf { it > 0 } ?: parsedQty).coerceIn(1, 999)
        return ParsedPickup(
            itemName = corrected,
            quantity = finalQty,
            rawText = cleaned,
        )
    }

    companion object {
        private val PREFIX_REGEX = Regex("^(?:获得了?|獲得了?|拾取了?|采集了?|採集了?|obtained|acquired|got)\\s*[:：]?\\s*", RegexOption.IGNORE_CASE)
        private val TRAILING_QTY_REGEX = Regex("\\s*(?:[xX×*+]|个|個)\\s*(\\d{1,4})\\s*$")

        fun fromJson(jsonText: String?): PickupOcrNormalizer {
            if (jsonText.isNullOrBlank()) return PickupOcrNormalizer()
            val table = runCatching {
                PickupStatsJson.decodeFromString<PickupCorrectionTableFile>(jsonText)
            }.getOrNull() ?: return PickupOcrNormalizer()
            return PickupOcrNormalizer(table.corrections)
        }
    }
}

@Serializable
data class PickupItemRecord(
    val itemName: String,
    val source: String = PickupSource.PICKUP.wire,
    val count: Int = 0,
    val lastSeenAtMs: Long = 0L,
) {
    val pickupSource: PickupSource get() = PickupSource.fromWire(source)
}

@Serializable
data class PickupLedgerFile(
    val schemaVersion: Int = PICKUP_STATS_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val dailyByDay: Map<String, List<PickupItemRecord>> = emptyMap(),
    val allTime: List<PickupItemRecord> = emptyList(),
)

data class PickupStatsSnapshot(
    val updatedAtMs: Long = 0L,
    val todayKey: String = "",
    val dailyItems: List<PickupItemRecord> = emptyList(),
    val allTimeItems: List<PickupItemRecord> = emptyList(),
    val availableDays: List<String> = emptyList(),
) {
    fun query(
        dailyOnly: Boolean,
        sourceFilter: PickupSource? = null,
        sortMode: PickupSortMode = PickupSortMode.COUNT_DESC,
    ): List<PickupItemRecord> {
        val base = if (dailyOnly) dailyItems else allTimeItems
        val filtered = if (sourceFilter == null) {
            base
        } else {
            base.filter { it.pickupSource == sourceFilter }
        }
        return when (sortMode) {
            PickupSortMode.COUNT_DESC -> filtered.sortedWith(
                compareByDescending<PickupItemRecord> { it.count }
                    .thenByDescending { it.lastSeenAtMs }
                    .thenBy { it.itemName },
            )

            PickupSortMode.RECENT_DESC -> filtered.sortedWith(
                compareByDescending<PickupItemRecord> { it.lastSeenAtMs }
                    .thenByDescending { it.count }
                    .thenBy { it.itemName },
            )
        }
    }

    companion object {
        val EMPTY = PickupStatsSnapshot()
    }
}

/**
 * #421 拾取/获得物品统计持久化账本（06:00 游戏日切 + 时间窗去重 + 账号隔离 + JSON 导出/清空）。
 */
class PickupStatsStore(
    private val storageDir: File,
    private val normalizerProvider: () -> PickupOcrNormalizer = { PickupOcrNormalizer() },
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val dedupWindowMs: Long = DEFAULT_DEDUP_WINDOW_MS,
) {
    private val lock = Any()
    private val ledgerFile = File(storageDir, LEDGER_FILE_NAME)
    private val dailyByDay = LinkedHashMap<String, LinkedHashMap<String, PickupItemRecord>>()
    private val allTimeByKey = LinkedHashMap<String, PickupItemRecord>()
    private val recentDedupAtMs = LinkedHashMap<String, Long>()

    private val _state = MutableStateFlow(PickupStatsSnapshot.EMPTY)
    val state: StateFlow<PickupStatsSnapshot> = _state.asStateFlow()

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

    fun snapshot(): PickupStatsSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            dailyByDay.clear()
            allTimeByKey.clear()
            recentDedupAtMs.clear()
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
                    Timber.w(read.primaryError, "PickupStatsStore recovered from .bak: %s", read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    read.value
                }
                is AtomicReadResult.Corrupted -> {
                    persistBlocked = read.isDualCorruption
                    Timber.e(read.primaryError, "PickupStatsStore corruption [%s] dual=%s: %s", read.errorCode, read.isDualCorruption, read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    null
                }
            }
            if (parsed != null) {
                for ((day, list) in parsed.dailyByDay) {
                    if (day.isBlank()) continue
                    val map = LinkedHashMap<String, PickupItemRecord>()
                    for (item in list) {
                        if (item.itemName.isBlank() || item.count <= 0) continue
                        map[itemKey(item.itemName, item.pickupSource)] = item
                    }
                    if (map.isNotEmpty()) dailyByDay[day] = map
                }
                for (item in parsed.allTime) {
                    if (item.itemName.isBlank() || item.count <= 0) continue
                    allTimeByKey[itemKey(item.itemName, item.pickupSource)] = item
                }
            }
            publishLocked(clock())
        }
    }

    fun recordPickup(
        rawText: String,
        source: PickupSource = PickupSource.PICKUP,
        explicitQuantity: Int? = null,
        timestampMs: Long = clock(),
    ): Boolean {
        val parsed = normalizerProvider().parse(rawText, explicitQuantity) ?: return false
        synchronized(lock) {
            if (persistBlocked) return false
            val dedupKey = "${source.wire}|${parsed.itemName}|${parsed.quantity}"
            val prevAt = recentDedupAtMs[dedupKey]
            if (prevAt != null && timestampMs >= prevAt && (timestampMs - prevAt) < dedupWindowMs) {
                return false
            }
            val backup = snapshotStateLocked()
            recentDedupAtMs[dedupKey] = timestampMs
            if (recentDedupAtMs.size > MAX_DEDUP_ENTRIES) {
                val oldest = recentDedupAtMs.entries.iterator().next().key
                recentDedupAtMs.remove(oldest)
            }

            val dayKey = serverGameDayKey(timestampMs, zoneId)
            val key = itemKey(parsed.itemName, source)

            val dayMap = dailyByDay.getOrPut(dayKey) { LinkedHashMap() }
            val prevDay = dayMap[key]
            dayMap[key] = PickupItemRecord(
                itemName = parsed.itemName,
                source = source.wire,
                count = (prevDay?.count ?: 0) + parsed.quantity,
                lastSeenAtMs = maxOf(prevDay?.lastSeenAtMs ?: 0L, timestampMs),
            )

            val prevAll = allTimeByKey[key]
            allTimeByKey[key] = PickupItemRecord(
                itemName = parsed.itemName,
                source = source.wire,
                count = (prevAll?.count ?: 0) + parsed.quantity,
                lastSeenAtMs = maxOf(prevAll?.lastSeenAtMs ?: 0L, timestampMs),
            )

            pruneDaysLocked()
            if (!persistLocked(timestampMs)) {
                restoreStateLocked(backup)
                return false
            }
            publishLocked(timestampMs)
            return true
        }
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase != PHASE_PICKUP_ITEM) return
        val raw = payload.extras["raw_text"]
            ?: payload.extras["item_name"]
            ?: return
        val source = PickupSource.fromWire(payload.extras["source"])
        val qty = payload.counters["quantity"]?.toInt()
            ?: payload.extras["quantity"]?.toIntOrNull()
        recordPickup(rawText = raw, source = source, explicitQuantity = qty, timestampMs = clock())
    }

    fun exportJson(): String = synchronized(lock) {
        val file = buildLedgerFileLocked(clock())
        PickupStatsJson.encodeToString(file)
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val prevBlocked = persistBlocked
        val backup = snapshotStateLocked()
        dailyByDay.clear()
        allTimeByKey.clear()
        recentDedupAtMs.clear()
        persistBlocked = false
        val now = clock()
        val ok = persistLocked(now)
        if (!ok) {
            restoreStateLocked(backup)
            persistBlocked = prevBlocked
        } else {
            _lastStorageError.value = null
        }
        publishLocked(now)
        ok
    }

    fun clearToday(): Boolean = synchronized(lock) {
        if (persistBlocked) return false
        val now = clock()
        val today = serverGameDayKey(now, zoneId)
        val removedDay = dailyByDay.remove(today) ?: return false
        if (!persistLocked(now)) {
            dailyByDay[today] = removedDay
            return false
        }
        publishLocked(now)
        true
    }

    private data class StoreBackup(
        val dailyByDay: LinkedHashMap<String, LinkedHashMap<String, PickupItemRecord>>,
        val allTimeByKey: LinkedHashMap<String, PickupItemRecord>,
        val recentDedupAtMs: LinkedHashMap<String, Long>,
    )

    private fun snapshotStateLocked(): StoreBackup = StoreBackup(
        dailyByDay = LinkedHashMap<String, LinkedHashMap<String, PickupItemRecord>>(dailyByDay.size).apply {
            for ((day, entries) in dailyByDay) put(day, LinkedHashMap(entries))
        },
        allTimeByKey = LinkedHashMap(allTimeByKey),
        recentDedupAtMs = LinkedHashMap(recentDedupAtMs),
    )

    private fun restoreStateLocked(backup: StoreBackup) {
        dailyByDay.clear()
        dailyByDay.putAll(backup.dailyByDay)
        allTimeByKey.clear()
        allTimeByKey.putAll(backup.allTimeByKey)
        recentDedupAtMs.clear()
        recentDedupAtMs.putAll(backup.recentDedupAtMs)
    }

    private fun itemKey(name: String, source: PickupSource): String = "${source.wire}|$name"

    private fun pruneDaysLocked() {
        if (dailyByDay.size <= MAX_DAILY_BUCKETS) return
        val sortedDays = dailyByDay.keys.sorted()
        val toRemove = sortedDays.size - MAX_DAILY_BUCKETS
        for (i in 0 until toRemove) {
            dailyByDay.remove(sortedDays[i])
        }
    }

    private fun buildLedgerFileLocked(nowMs: Long): PickupLedgerFile = PickupLedgerFile(
        schemaVersion = PICKUP_STATS_SCHEMA_VERSION,
        updatedAtMs = nowMs,
        dailyByDay = dailyByDay.mapValues { (_, map) -> map.values.toList() },
        allTime = allTimeByKey.values.toList(),
    )

    private fun publishLocked(nowMs: Long) {
        val todayKey = serverGameDayKey(nowMs, zoneId)
        val todayList = dailyByDay[todayKey]?.values?.toList().orEmpty()
        _state.value = PickupStatsSnapshot(
            updatedAtMs = nowMs,
            todayKey = todayKey,
            dailyItems = todayList,
            allTimeItems = allTimeByKey.values.toList(),
            availableDays = dailyByDay.keys.sortedDescending(),
        )
    }

    private fun decodeValidLedger(raw: String): PickupLedgerFile {
        val parsed = PickupStatsJson.decodeFromString<PickupLedgerFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid pickup ledger schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun isValidLedgerJson(raw: String): Boolean =
        runCatching { decodeValidLedger(raw) }.isSuccess

    private fun persistLocked(nowMs: Long): Boolean {
        if (persistBlocked) {
            Timber.e("Blocked pickup ledger persist due to unresolved dual corruption: %s", ledgerFile.absolutePath)
            return false
        }
        val content = runCatching { PickupStatsJson.encodeToString(buildLedgerFileLocked(nowMs)) }
            .onFailure { err -> Timber.w(err, "Failed to encode pickup ledger") }
            .getOrNull() ?: return false
        val result = AtomicFileStore.writeTextAtomic(
            target = ledgerFile,
            content = content,
            maintainBackup = true,
            existingValidator = ::isValidLedgerJson,
        )
        if (!result.ok) {
            Timber.w(result.cause, "Failed to persist pickup ledger [%s]: %s", result.errorCode, result.errorMessage)
            _lastStorageError.value = result.toErrorInfo(nowMs)
            return false
        }
        return true
    }

    companion object {
        const val PHASE_PICKUP_ITEM = "pickup_item"
        const val LEDGER_FILE_NAME = "pickup_ledger.json"
        const val DEFAULT_DEDUP_WINDOW_MS = 2_500L
        const val MAX_DAILY_BUCKETS = 90
        const val MAX_DEDUP_ENTRIES = 256
    }
}

object PickupStatsBus {
    private const val MAX_PENDING_BEFORE_INIT = 256

    private val lock = Any()
    private var store: PickupStatsStore? = null
    private var normalizerProvider: () -> PickupOcrNormalizer = { PickupOcrNormalizer() }
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var zoneProvider: ZoneId = ZoneId.systemDefault()
    private val pendingBeforeInit = ArrayList<ParsedMetricPayload>()

    private val _state = MutableStateFlow(PickupStatsSnapshot.EMPTY)
    val state: StateFlow<PickupStatsSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        normalizerProvider: () -> PickupOcrNormalizer = { PickupOcrNormalizer() },
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): PickupStatsStore {
        val created = PickupStatsStore(
            storageDir = storageDir,
            normalizerProvider = normalizerProvider,
            clock = clock,
            zoneId = zoneId,
        )
        synchronized(lock) {
            this.normalizerProvider = normalizerProvider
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

    fun switchStorageDir(storageDir: File): PickupStatsStore = synchronized(lock) {
        val current = store
        if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
            return@synchronized current
        }
        val created = PickupStatsStore(
            storageDir = storageDir,
            normalizerProvider = normalizerProvider,
            clock = clockProvider,
            zoneId = zoneProvider,
        )
        store = created
        _state.value = created.state.value
        created
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase != PickupStatsStore.PHASE_PICKUP_ITEM) return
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
                Timber.w(err, "PickupStatsBus.onMetric failed")
            }
        }
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearAll()
        _state.value = active.state.value
        ok
    }

    fun clearToday(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearToday()
        _state.value = active.state.value
        ok
    }

    fun exportJson(): String = synchronized(lock) {
        store?.exportJson().orEmpty()
    }

    fun currentStore(): PickupStatsStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            pendingBeforeInit.clear()
            _state.value = PickupStatsSnapshot.EMPTY
        }
    }
}
