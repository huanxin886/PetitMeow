package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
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

    init {
        reload()
    }

    fun snapshot(): PickupStatsSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            dailyByDay.clear()
            allTimeByKey.clear()
            recentDedupAtMs.clear()
            val bakFile = File(storageDir, "$LEDGER_FILE_NAME.bak")
            val parsed = readFileOrNull(ledgerFile) ?: readFileOrNull(bakFile)
            if (parsed != null && parsed.schemaVersion > 0) {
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
            val dedupKey = "${source.wire}|${parsed.itemName}|${parsed.quantity}"
            val prevAt = recentDedupAtMs[dedupKey]
            if (prevAt != null && timestampMs >= prevAt && (timestampMs - prevAt) < dedupWindowMs) {
                return false
            }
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
            persistLocked(timestampMs)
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
        dailyByDay.clear()
        allTimeByKey.clear()
        recentDedupAtMs.clear()
        val now = clock()
        val ok = persistLocked(now)
        publishLocked(now)
        ok
    }

    fun clearToday(): Boolean = synchronized(lock) {
        val now = clock()
        val today = serverGameDayKey(now, zoneId)
        val removed = dailyByDay.remove(today) != null
        if (removed) {
            persistLocked(now)
            publishLocked(now)
        }
        removed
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

    private fun readFileOrNull(file: File): PickupLedgerFile? {
        if (!file.isFile) return null
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            if (raw.isBlank()) null else PickupStatsJson.decodeFromString<PickupLedgerFile>(raw)
        }.onFailure { err ->
            Timber.w(err, "Failed to read pickup ledger %s", file.absolutePath)
        }.getOrNull()
    }

    private fun persistLocked(nowMs: Long): Boolean {
        return runCatching {
            if (!storageDir.exists()) storageDir.mkdirs()
            val content = PickupStatsJson.encodeToString(buildLedgerFileLocked(nowMs))
            val tmpFile = File(storageDir, "$LEDGER_FILE_NAME.tmp")
            val bakFile = File(storageDir, "$LEDGER_FILE_NAME.bak")
            if (ledgerFile.isFile) {
                runCatching { ledgerFile.copyTo(bakFile, overwrite = true) }
            }
            tmpFile.writeText(content, Charsets.UTF_8)
            try {
                Files.move(
                    tmpFile.toPath(),
                    ledgerFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(
                    tmpFile.toPath(),
                    ledgerFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                )
            }
            bakFile.delete()
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to persist pickup ledger")
        }.getOrDefault(false)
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
