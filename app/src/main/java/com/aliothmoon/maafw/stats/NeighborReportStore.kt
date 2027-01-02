package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryStore
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.ZoneId
import java.util.Locale
import java.util.UUID
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import timber.log.Timber

const val NEIGHBOR_REPORT_SCHEMA_VERSION: Int = 1
const val PHASE_NEIGHBOR_DAILY_REPORT: String = "neighbor_daily_report"
const val PHASE_NEIGHBOR_PREF_SCAN_RESULT: String = "neighbor_pref_scan_result"
const val LUCKY_STONE_NEIGHBOR_ID: String = "rebella"
const val REBELLA_MAX_DAILY_STONES: Int = 3

/** 无特殊能力的友邻图鉴 ID 集合（对齐 PC NeighborReport.tsx：`yunguo`、`heyu`）。 */
val NEIGHBOR_IDS_WITHOUT_ABILITY: Set<String> = setOf("yunguo", "heyu")

val NEIGHBOR_REPORT_METRIC_PHASES: Set<String> = setOf(
    PHASE_NEIGHBOR_DAILY_REPORT,
    PHASE_NEIGHBOR_PREF_SCAN_RESULT,
)

private val NeighborReportJson: Json = AppJson.Pretty
private val NeighborMetricJson: Json = AppJson.Lenient

/** 友邻每日分项任务类型（严格对应五列：委托 / 闲聊 / 送礼 / 能力 / 同行）。 */
enum class NeighborTaskKind(val wire: String) {
    REQUEST("request"),
    CHAT("chat"),
    GIFT("gift"),
    SPECIAL("special"),
    COMPANION("companion"),
    ;

    companion object {
        fun fromWire(raw: String?): NeighborTaskKind? {
            val norm = raw?.trim()?.lowercase(Locale.ROOT) ?: return null
            return entries.firstOrNull { it.wire == norm }
        }
    }
}

/** 友邻单日分项执行状态（ASCII 线协议，UI 文案全部经 strings.xml 映射）。 */
enum class NeighborTaskStatus(val wire: String) {
    PENDING("pending"),
    DONE("done"),
    FAILED("failed"),
    NEEDS_VERIFY("verify"),
    LIMIT_REACHED("limit"),
    SKIPPED("skipped"),
    ACCEPTED("accepted"),
    NOT_REFRESHED("no_refresh"),
    UNAVAILABLE("unavailable"),
    ;

    val isIssue: Boolean
        get() = this == FAILED || this == NEEDS_VERIFY

    val isPositiveComplete: Boolean
        get() = this == DONE || this == ACCEPTED

    companion object {
        fun fromWire(raw: String?): NeighborTaskStatus {
            val norm = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.wire == norm } ?: PENDING
        }
    }
}

/** 友邻互动与送礼实测反馈类别（便于记录实测偏好、重叠标签命中及异常观察）。 */
enum class NeighborFeedbackKind(val wire: String) {
    GIFT_LOVED("gift_loved"),
    GIFT_LIKED("gift_liked"),
    GIFT_DISLIKED("gift_disliked"),
    GIFT_NEUTRAL("gift_neutral"),
    OVERLAP_HIT("overlap_hit"),
    OVERLAP_MISS("overlap_miss"),
    ABILITY_NOTE("ability_note"),
    REQUEST_NOTE("request_note"),
    OTHER("other"),
    ;

    companion object {
        fun fromWire(raw: String?): NeighborFeedbackKind {
            val norm = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.wire == norm } ?: OTHER
        }
    }
}

/** 手工修正单元格结果的并发与持久化回执。 */
enum class ManualCorrectionResult {
    OK,
    CONFLICT,
    INVALID_INPUT,
    PERSIST_FAILED,
}

fun neighborSupportsSpecialAbility(neighborId: String): Boolean {
    val norm = neighborId.trim().lowercase(Locale.ROOT)
    return norm.isNotEmpty() && norm !in NEIGHBOR_IDS_WITHOUT_ABILITY
}

fun isLuckyStoneNeighbor(neighborId: String): Boolean =
    neighborId.trim().lowercase(Locale.ROOT) == LUCKY_STONE_NEIGHBOR_ID

@Serializable
data class NeighborTaskCellRecord(
    val status: String = NeighborTaskStatus.PENDING.wire,
    val reasonCode: String = "",
    val detail: String = "",
    val itemName: String = "",
    val stoneCount: Int? = null,
    val manualOverride: Boolean = false,
    val updatedAtMs: Long = 0L,
) {
    val taskStatus: NeighborTaskStatus
        get() = NeighborTaskStatus.fromWire(status)
}

@Serializable
data class NeighborDayRowRecord(
    val neighborId: String,
    val neighborName: String = "",
    val request: NeighborTaskCellRecord = NeighborTaskCellRecord(),
    val chat: NeighborTaskCellRecord = NeighborTaskCellRecord(),
    val gift: NeighborTaskCellRecord = NeighborTaskCellRecord(),
    val special: NeighborTaskCellRecord = NeighborTaskCellRecord(),
    val companion: NeighborTaskCellRecord = NeighborTaskCellRecord(),
) {
    fun cell(kind: NeighborTaskKind): NeighborTaskCellRecord = when (kind) {
        NeighborTaskKind.REQUEST -> request
        NeighborTaskKind.CHAT -> chat
        NeighborTaskKind.GIFT -> gift
        NeighborTaskKind.SPECIAL -> special
        NeighborTaskKind.COMPANION -> companion
    }

    fun withCell(kind: NeighborTaskKind, cell: NeighborTaskCellRecord): NeighborDayRowRecord = when (kind) {
        NeighborTaskKind.REQUEST -> copy(request = cell)
        NeighborTaskKind.CHAT -> copy(chat = cell)
        NeighborTaskKind.GIFT -> copy(gift = cell)
        NeighborTaskKind.SPECIAL -> copy(special = cell)
        NeighborTaskKind.COMPANION -> copy(companion = cell)
    }
}

@Serializable
data class NeighborObservedFeedbackRecord(
    val id: String,
    val dayKey: String,
    val neighborId: String,
    val neighborName: String = "",
    val kind: String = NeighborFeedbackKind.OTHER.wire,
    val itemName: String = "",
    val note: String = "",
    val timestampMs: Long = 0L,
) {
    val feedbackKind: NeighborFeedbackKind
        get() = NeighborFeedbackKind.fromWire(kind)
}

@Serializable
data class NeighborPrefScanSummaryRecord(
    val scannedAtMs: Long = 0L,
    val neighborsScanned: Int = 0,
    val neighborsUnclear: Int = 0,
    val entriesApplied: Int = 0,
    val settledApplied: Int = 0,
    val completeCoverage: Boolean = false,
)

@Serializable
data class NeighborReportFile(
    val schemaVersion: Int = NEIGHBOR_REPORT_SCHEMA_VERSION,
    val revision: Long = 0L,
    val updatedAtMs: Long = 0L,
    val days: Map<String, Map<String, NeighborDayRowRecord>> = emptyMap(),
    val feedback: List<NeighborObservedFeedbackRecord> = emptyList(),
    val lastPrefScan: NeighborPrefScanSummaryRecord? = null,
)

data class NeighborReportSnapshot(
    val revision: Long = 0L,
    val updatedAtMs: Long = 0L,
    val days: Map<String, Map<String, NeighborDayRowRecord>> = emptyMap(),
    val feedback: List<NeighborObservedFeedbackRecord> = emptyList(),
    val lastPrefScan: NeighborPrefScanSummaryRecord? = null,
) {
    fun rowsForDay(dayKey: String): List<NeighborDayRowRecord> =
        days[dayKey]?.values?.sortedBy { it.neighborId }.orEmpty()

    fun neighborCountForDay(dayKey: String): Int = days[dayKey]?.size ?: 0

    fun feedbackForDay(dayKey: String): List<NeighborObservedFeedbackRecord> =
        feedback.filter { it.dayKey == dayKey }.sortedByDescending { it.timestampMs }

    /** 统计单日有效分项状态分布（剔除无能力友邻的 special 单元格与 UNAVAILABLE 占位）。 */
    fun statusCountsForDay(dayKey: String): Map<NeighborTaskStatus, Int> {
        val counts = LinkedHashMap<NeighborTaskStatus, Int>()
        val rows = days[dayKey]?.values ?: return counts
        for (row in rows) {
            for (kind in NeighborTaskKind.entries) {
                if (kind == NeighborTaskKind.SPECIAL && !neighborSupportsSpecialAbility(row.neighborId)) {
                    continue
                }
                val cell = row.cell(kind)
                val effective = normalizeDisplayStatus(kind, cell.taskStatus)
                if (effective == NeighborTaskStatus.UNAVAILABLE || effective == NeighborTaskStatus.PENDING) {
                    continue
                }
                counts[effective] = (counts[effective] ?: 0) + 1
            }
        }
        return counts
    }

    companion object {
        val EMPTY = NeighborReportSnapshot()

        /** 将底层状态归一为面板展示语义（例如 request 的 DONE -> ACCEPTED、SKIPPED -> NOT_REFRESHED）。 */
        fun normalizeDisplayStatus(
            kind: NeighborTaskKind,
            status: NeighborTaskStatus,
        ): NeighborTaskStatus {
            if (kind != NeighborTaskKind.REQUEST) return status
            return when (status) {
                NeighborTaskStatus.DONE -> NeighborTaskStatus.ACCEPTED
                NeighborTaskStatus.SKIPPED -> NeighborTaskStatus.NOT_REFRESHED
                else -> status
            }
        }
    }
}

/**
 * 按游戏账号隔离的每日友邻日报与实测反馈持久化仓库：
 * - 落盘路径固定为 `<accountScopedDir>/neighbor_daily_report.json`（不含明文 UID）；
 * - 依托 [GuardedJsonStore] 原子写盘、主坏回退 `.bak`、双损坏留证隔离；
 * - 支持乐观锁 `revision` 校验手工修正，避免后台扫描与界面编辑互相覆盖。
 */
class NeighborReportStore(
    private val storageDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {
    private val lock = Any()
    private val storeFile = File(storageDir, FILE_NAME)
    private val daysMap = LinkedHashMap<String, LinkedHashMap<String, NeighborDayRowRecord>>()
    private val feedbackList = ArrayList<NeighborObservedFeedbackRecord>()
    private var revision: Long = 0L
    private var updatedAtMs: Long = 0L
    private var lastPrefScan: NeighborPrefScanSummaryRecord? = null

    private val _state = MutableStateFlow(NeighborReportSnapshot.EMPTY)
    val state: StateFlow<NeighborReportSnapshot> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = STORE_NAME,
        fileProvider = { storeFile },
        decoder = ::decodeValidFile,
        encoder = { payload -> NeighborReportJson.encodeToString(payload) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    internal val storageDirectory: File
        get() = storageDir

    init {
        reload()
    }

    fun snapshot(): NeighborReportSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            daysMap.clear()
            feedbackList.clear()
            revision = 0L
            updatedAtMs = 0L
            lastPrefScan = null
            val parsed = guard.load(nowMs = clock())
            if (parsed != null) {
                revision = parsed.revision.coerceAtLeast(0L)
                updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L)
                lastPrefScan = parsed.lastPrefScan
                for ((dayKey, rawRows) in parsed.days) {
                    val cleanDay = sanitizeDayKey(dayKey) ?: continue
                    val rowMap = LinkedHashMap<String, NeighborDayRowRecord>()
                    for ((rawId, row) in rawRows) {
                        val cid = normalizeNeighborId(row.neighborId.ifBlank { rawId })
                        if (cid.isEmpty()) continue
                        rowMap[cid] = row.copy(neighborId = cid)
                    }
                    if (rowMap.isNotEmpty()) {
                        daysMap[cleanDay] = rowMap
                    }
                }
                for (fb in parsed.feedback) {
                    if (fb.id.isBlank() || fb.neighborId.isBlank()) continue
                    val cleanDay = sanitizeDayKey(fb.dayKey) ?: continue
                    feedbackList.add(fb.copy(dayKey = cleanDay, neighborId = normalizeNeighborId(fb.neighborId)))
                }
                pruneLocked()
            }
            publishLocked()
        }
    }

    /** 归并一次 C++ 日报批次至对应游戏日；保留已有非 PENDING 单元格不被默认 PENDING 抹空。 */
    fun recordDailyReport(
        dayKey: String,
        rows: List<NeighborDayRowRecord>,
        timestampMs: Long = clock(),
    ): Boolean {
        val cleanDay = sanitizeDayKey(dayKey) ?: return false
        if (rows.isEmpty()) return false
        synchronized(lock) {
            if (isPersistBlocked) return false
            val prevDays = deepCopyDaysLocked()
            val prevRev = revision
            val prevUpdated = updatedAtMs

            val dayBucket = daysMap.getOrPut(cleanDay) { LinkedHashMap() }
            var changed = false
            for (incoming in rows) {
                val cid = normalizeNeighborId(incoming.neighborId)
                if (cid.isEmpty()) continue
                val existing = dayBucket[cid]
                val merged = mergeRow(existing, incoming.copy(neighborId = cid), timestampMs)
                if (merged != existing) {
                    dayBucket[cid] = merged
                    changed = true
                }
            }
            if (!changed) return true
            pruneLocked()
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                restoreDaysLocked(prevDays)
                revision = prevRev
                updatedAtMs = prevUpdated
                return false
            }
            publishLocked()
            return true
        }
    }

    /** 手工修正单个友邻某项状态（支持热贝尔开石次数 0..3 与 revision 乐观锁冲突检测）。 */
    fun applyManualCorrection(
        dayKey: String,
        neighborId: String,
        kind: NeighborTaskKind,
        newStatus: NeighborTaskStatus,
        stoneCount: Int? = null,
        expectedRevision: Long? = null,
        detail: String = "",
        neighborName: String = "",
        timestampMs: Long = clock(),
    ): ManualCorrectionResult {
        val cleanDay = sanitizeDayKey(dayKey) ?: return ManualCorrectionResult.INVALID_INPUT
        val cid = normalizeNeighborId(neighborId)
        if (cid.isEmpty()) return ManualCorrectionResult.INVALID_INPUT
        if (kind == NeighborTaskKind.SPECIAL && !neighborSupportsSpecialAbility(cid)) {
            return ManualCorrectionResult.INVALID_INPUT
        }
        synchronized(lock) {
            if (isPersistBlocked) return ManualCorrectionResult.PERSIST_FAILED
            if (expectedRevision != null && expectedRevision != revision) {
                return ManualCorrectionResult.CONFLICT
            }
            val prevDays = deepCopyDaysLocked()
            val prevRev = revision
            val prevUpdated = updatedAtMs

            val dayBucket = daysMap.getOrPut(cleanDay) { LinkedHashMap() }
            val existing = dayBucket[cid] ?: NeighborDayRowRecord(
                neighborId = cid,
                neighborName = neighborName.trim(),
            )
            val prevCell = existing.cell(kind)
            val clampedStones = if (kind == NeighborTaskKind.SPECIAL && isLuckyStoneNeighbor(cid)) {
                stoneCount?.coerceIn(0, REBELLA_MAX_DAILY_STONES)
            } else {
                null
            }
            val effectiveStatus = when {
                clampedStones != null && clampedStones == 0 -> NeighborTaskStatus.PENDING
                clampedStones != null && clampedStones >= REBELLA_MAX_DAILY_STONES -> NeighborTaskStatus.LIMIT_REACHED
                clampedStones != null -> NeighborTaskStatus.DONE
                else -> NeighborReportSnapshot.normalizeDisplayStatus(kind, newStatus)
            }
            val nextCell = prevCell.copy(
                status = effectiveStatus.wire,
                reasonCode = "manual",
                detail = detail.trim(),
                stoneCount = clampedStones,
                manualOverride = true,
                updatedAtMs = timestampMs,
            )
            val nextRow = existing
                .copy(neighborName = existing.neighborName.ifBlank { neighborName.trim() })
                .withCell(kind, nextCell)
            dayBucket[cid] = nextRow
            pruneLocked()
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                restoreDaysLocked(prevDays)
                revision = prevRev
                updatedAtMs = prevUpdated
                return ManualCorrectionResult.PERSIST_FAILED
            }
            publishLocked()
            return ManualCorrectionResult.OK
        }
    }

    /** 新增一条友邻实测反馈记录（例如实测喜爱/忌口、重叠标签归因、能力异常备注）。 */
    fun addObservedFeedback(
        dayKey: String,
        neighborId: String,
        kind: NeighborFeedbackKind,
        itemName: String = "",
        note: String = "",
        neighborName: String = "",
        timestampMs: Long = clock(),
    ): Boolean {
        val cleanDay = sanitizeDayKey(dayKey) ?: return false
        val cid = normalizeNeighborId(neighborId)
        val cleanItem = itemName.trim().take(MAX_TEXT_LEN)
        val cleanNote = note.trim().take(MAX_NOTE_LEN)
        if (cid.isEmpty() || (cleanItem.isEmpty() && cleanNote.isEmpty())) return false
        synchronized(lock) {
            if (isPersistBlocked) return false
            val prevFeedback = ArrayList(feedbackList)
            val prevRev = revision
            val prevUpdated = updatedAtMs

            feedbackList.add(
                NeighborObservedFeedbackRecord(
                    id = "fb_${timestampMs}_${UUID.randomUUID().toString().take(8)}",
                    dayKey = cleanDay,
                    neighborId = cid,
                    neighborName = neighborName.trim().take(MAX_TEXT_LEN),
                    kind = kind.wire,
                    itemName = cleanItem,
                    note = cleanNote,
                    timestampMs = timestampMs,
                ),
            )
            pruneLocked()
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                feedbackList.clear()
                feedbackList.addAll(prevFeedback)
                revision = prevRev
                updatedAtMs = prevUpdated
                return false
            }
            publishLocked()
            return true
        }
    }

    fun removeObservedFeedback(
        feedbackId: String,
        timestampMs: Long = clock(),
    ): Boolean {
        val cleanId = feedbackId.trim()
        if (cleanId.isEmpty()) return false
        synchronized(lock) {
            if (isPersistBlocked) return false
            val prevFeedback = ArrayList(feedbackList)
            val prevRev = revision
            val prevUpdated = updatedAtMs
            val removed = feedbackList.removeAll { it.id == cleanId }
            if (!removed) return false
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                feedbackList.clear()
                feedbackList.addAll(prevFeedback)
                revision = prevRev
                updatedAtMs = prevUpdated
                return false
            }
            publishLocked()
            return true
        }
    }

    fun recordPrefScanSummary(
        summary: NeighborPrefScanSummaryRecord,
        timestampMs: Long = clock(),
    ): Boolean {
        synchronized(lock) {
            if (isPersistBlocked) return false
            val prevSummary = lastPrefScan
            val prevRev = revision
            val prevUpdated = updatedAtMs
            lastPrefScan = summary
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                lastPrefScan = prevSummary
                revision = prevRev
                updatedAtMs = prevUpdated
                return false
            }
            publishLocked()
            return true
        }
    }

    fun deleteDay(dayKey: String, timestampMs: Long = clock()): Boolean {
        val cleanDay = sanitizeDayKey(dayKey) ?: return false
        synchronized(lock) {
            if (isPersistBlocked) return false
            val prevDays = deepCopyDaysLocked()
            val prevFeedback = ArrayList(feedbackList)
            val prevRev = revision
            val prevUpdated = updatedAtMs
            val removedDay = daysMap.remove(cleanDay) != null
            val removedFb = feedbackList.removeAll { it.dayKey == cleanDay }
            if (!removedDay && !removedFb) return false
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                restoreDaysLocked(prevDays)
                feedbackList.clear()
                feedbackList.addAll(prevFeedback)
                revision = prevRev
                updatedAtMs = prevUpdated
                return false
            }
            publishLocked()
            return true
        }
    }

    fun clearAll(timestampMs: Long = clock()): Boolean {
        synchronized(lock) {
            if (isPersistBlocked) return false
            val prevDays = deepCopyDaysLocked()
            val prevFeedback = ArrayList(feedbackList)
            val prevSummary = lastPrefScan
            val prevRev = revision
            val prevUpdated = updatedAtMs
            daysMap.clear()
            feedbackList.clear()
            lastPrefScan = null
            revision += 1L
            updatedAtMs = maxOf(updatedAtMs, timestampMs)
            if (!persistLocked(timestampMs)) {
                restoreDaysLocked(prevDays)
                feedbackList.clear()
                feedbackList.addAll(prevFeedback)
                lastPrefScan = prevSummary
                revision = prevRev
                updatedAtMs = prevUpdated
                return false
            }
            publishLocked()
            return true
        }
    }

    /**
     * 消费 C++ Agent 发出的结构化指标事件：
     * - `phase = "neighbor_daily_report"`：合并落盘当日友邻互动日报；
     * - `phase = "neighbor_pref_scan_result"`：同步已确认偏好至 [NeighborPreferenceStore]
     *   （及可选入住态至 [NeighborDirectoryStore]），并记录最近扫描摘要。
     */
    fun onMetric(
        payload: ParsedMetricPayload,
        preferenceStore: NeighborPreferenceStore? = null,
        accountKey: String = DEFAULT_ACCOUNT_KEY,
        directoryStore: NeighborDirectoryStore? = null,
    ): Boolean {
        val rawJson = payload.rawJson?.trim().orEmpty()
        if (rawJson.isEmpty()) return false
        return when (payload.phase) {
            PHASE_NEIGHBOR_DAILY_REPORT -> handleDailyReportJson(rawJson)
            PHASE_NEIGHBOR_PREF_SCAN_RESULT -> handlePrefScanJson(
                rawJson = rawJson,
                preferenceStore = preferenceStore,
                accountKey = accountKey,
                directoryStore = directoryStore,
            )
            else -> false
        }
    }

    private fun handleDailyReportJson(rawJson: String): Boolean {
        val obj = runCatching { NeighborMetricJson.parseToJsonElement(rawJson) }.getOrNull() as? JsonObject
            ?: return false
        val nowMs = clock()
        val dayKey = sanitizeDayKey((obj["day_key"] as? JsonPrimitive)?.contentOrNull)
            ?: serverGameDayKey(nowMs, zoneId)
        val rowsArr = obj["rows"] as? JsonArray ?: return false
        val parsedRows = ArrayList<NeighborDayRowRecord>(rowsArr.size)
        for (el in rowsArr) {
            val rowObj = el as? JsonObject ?: continue
            val nid = normalizeNeighborId((rowObj["neighbor_id"] as? JsonPrimitive)?.contentOrNull.orEmpty())
            if (nid.isEmpty()) continue
            val nname = (rowObj["neighbor_name"] as? JsonPrimitive)?.contentOrNull.orEmpty().trim()
            parsedRows.add(
                NeighborDayRowRecord(
                    neighborId = nid,
                    neighborName = nname,
                    request = parseCellObj(rowObj["request"] as? JsonObject, NeighborTaskKind.REQUEST, nid, nowMs),
                    chat = parseCellObj(rowObj["chat"] as? JsonObject, NeighborTaskKind.CHAT, nid, nowMs),
                    gift = parseCellObj(rowObj["gift"] as? JsonObject, NeighborTaskKind.GIFT, nid, nowMs),
                    special = parseCellObj(rowObj["special"] as? JsonObject, NeighborTaskKind.SPECIAL, nid, nowMs),
                    companion = parseCellObj(rowObj["companion"] as? JsonObject, NeighborTaskKind.COMPANION, nid, nowMs),
                ),
            )
        }
        if (parsedRows.isEmpty()) return false
        return recordDailyReport(dayKey = dayKey, rows = parsedRows, timestampMs = nowMs)
    }

    private fun handlePrefScanJson(
        rawJson: String,
        preferenceStore: NeighborPreferenceStore?,
        accountKey: String,
        directoryStore: NeighborDirectoryStore?,
    ): Boolean {
        val obj = runCatching { NeighborMetricJson.parseToJsonElement(rawJson) }.getOrNull() as? JsonObject
            ?: return false
        val nowMs = clock()
        val cleanAccount = accountKey.trim().ifEmpty { DEFAULT_ACCOUNT_KEY }
        var entriesApplied = 0
        var settledApplied = 0

        val resultsObj = obj["results"] as? JsonObject
        if (resultsObj != null && preferenceStore != null) {
            for ((rawNeighborId, reactionsEl) in resultsObj) {
                val neighborId = normalizeNeighborId(rawNeighborId)
                val reactionsObj = reactionsEl as? JsonObject ?: continue
                if (neighborId.isEmpty()) continue
                for ((rawReaction, entriesEl) in reactionsObj) {
                    val reaction = GiftReaction.fromKey(rawReaction) ?: continue
                    val entriesObj = entriesEl as? JsonObject ?: continue
                    for ((giftKey, unlockedEl) in entriesObj) {
                        val cleanKey = giftKey.trim()
                        val unlocked = (unlockedEl as? JsonPrimitive)?.booleanOrNull ?: continue
                        if (cleanKey.isEmpty()) continue
                        if (preferenceStore.setPreference(cleanAccount, neighborId, reaction, cleanKey, unlocked)) {
                            entriesApplied += 1
                        }
                    }
                }
            }
        }

        val settledObj = obj["settled"] as? JsonObject
        if (settledObj != null && directoryStore != null) {
            for ((rawNeighborId, settledEl) in settledObj) {
                val neighborId = normalizeNeighborId(rawNeighborId)
                val settled = (settledEl as? JsonPrimitive)?.booleanOrNull ?: continue
                if (neighborId.isEmpty()) continue
                val wr = directoryStore.setSettled(cleanAccount, neighborId, settled)
                if (wr.ok) {
                    settledApplied += 1
                }
            }
        }

        val summary = NeighborPrefScanSummaryRecord(
            scannedAtMs = nowMs,
            neighborsScanned = (obj["neighbors_scanned"] as? JsonPrimitive)?.intOrNull?.coerceAtLeast(0) ?: 0,
            neighborsUnclear = (obj["neighbors_unclear"] as? JsonPrimitive)?.intOrNull?.coerceAtLeast(0) ?: 0,
            entriesApplied = entriesApplied,
            settledApplied = settledApplied,
            completeCoverage = (obj["complete_coverage"] as? JsonPrimitive)?.booleanOrNull ?: false,
        )
        return recordPrefScanSummary(summary, timestampMs = nowMs)
    }

    private fun parseCellObj(
        obj: JsonObject?,
        kind: NeighborTaskKind,
        neighborId: String,
        nowMs: Long,
    ): NeighborTaskCellRecord {
        if (obj == null) {
            return if (kind == NeighborTaskKind.SPECIAL && !neighborSupportsSpecialAbility(neighborId)) {
                NeighborTaskCellRecord(status = NeighborTaskStatus.UNAVAILABLE.wire)
            } else {
                NeighborTaskCellRecord()
            }
        }
        val rawStatus = NeighborTaskStatus.fromWire((obj["status"] as? JsonPrimitive)?.contentOrNull)
        val normStatus = NeighborReportSnapshot.normalizeDisplayStatus(kind, rawStatus)
        val stone = (obj["stone_count"] as? JsonPrimitive)?.intOrNull?.coerceIn(0, REBELLA_MAX_DAILY_STONES)
        return NeighborTaskCellRecord(
            status = normStatus.wire,
            reasonCode = (obj["reason_code"] as? JsonPrimitive)?.contentOrNull.orEmpty().trim().take(64),
            detail = (obj["detail"] as? JsonPrimitive)?.contentOrNull.orEmpty().trim().take(MAX_NOTE_LEN),
            itemName = (obj["item_name"] as? JsonPrimitive)?.contentOrNull.orEmpty().trim().take(MAX_TEXT_LEN),
            stoneCount = if (kind == NeighborTaskKind.SPECIAL && isLuckyStoneNeighbor(neighborId)) stone else null,
            manualOverride = false,
            updatedAtMs = if (normStatus != NeighborTaskStatus.PENDING) nowMs else 0L,
        )
    }

    private fun mergeRow(
        existing: NeighborDayRowRecord?,
        incoming: NeighborDayRowRecord,
        timestampMs: Long,
    ): NeighborDayRowRecord {
        if (existing == null) return incoming
        fun mergeCell(oldCell: NeighborTaskCellRecord, newCell: NeighborTaskCellRecord): NeighborTaskCellRecord {
            // 用户手工修正后的单元格锁定优先，禁止后续自动日报覆盖
            if (oldCell.manualOverride) return oldCell
            if (newCell.taskStatus == NeighborTaskStatus.PENDING &&
                oldCell.taskStatus != NeighborTaskStatus.PENDING
            ) {
                return oldCell
            }
            val mergedStones = when {
                newCell.stoneCount != null && oldCell.stoneCount != null ->
                    maxOf(oldCell.stoneCount, newCell.stoneCount)
                else -> newCell.stoneCount ?: oldCell.stoneCount
            }
            return newCell.copy(
                itemName = newCell.itemName.ifBlank { oldCell.itemName },
                stoneCount = mergedStones,
                updatedAtMs = maxOf(newCell.updatedAtMs, timestampMs),
            )
        }
        return NeighborDayRowRecord(
            neighborId = incoming.neighborId,
            neighborName = incoming.neighborName.ifBlank { existing.neighborName },
            request = mergeCell(existing.request, incoming.request),
            chat = mergeCell(existing.chat, incoming.chat),
            gift = mergeCell(existing.gift, incoming.gift),
            special = mergeCell(existing.special, incoming.special),
            companion = mergeCell(existing.companion, incoming.companion),
        )
    }

    private fun pruneLocked() {
        if (daysMap.size > MAX_RETAINED_DAYS) {
            val kept = daysMap.keys.sortedDescending().take(MAX_RETAINED_DAYS).toHashSet()
            daysMap.keys.retainAll(kept)
        }
        if (feedbackList.size > MAX_FEEDBACK_ENTRIES) {
            feedbackList.sortByDescending { it.timestampMs }
            while (feedbackList.size > MAX_FEEDBACK_ENTRIES) {
                feedbackList.removeAt(feedbackList.lastIndex)
            }
        }
    }

    private fun deepCopyDaysLocked(): LinkedHashMap<String, LinkedHashMap<String, NeighborDayRowRecord>> {
        val copy = LinkedHashMap<String, LinkedHashMap<String, NeighborDayRowRecord>>(daysMap.size)
        for ((day, rows) in daysMap) {
            copy[day] = LinkedHashMap(rows)
        }
        return copy
    }

    private fun restoreDaysLocked(backup: LinkedHashMap<String, LinkedHashMap<String, NeighborDayRowRecord>>) {
        daysMap.clear()
        daysMap.putAll(backup)
    }

    private fun publishLocked() {
        val frozenDays = LinkedHashMap<String, Map<String, NeighborDayRowRecord>>(daysMap.size)
        for ((day, rows) in daysMap) {
            frozenDays[day] = LinkedHashMap(rows)
        }
        _state.value = NeighborReportSnapshot(
            revision = revision,
            updatedAtMs = updatedAtMs,
            days = frozenDays,
            feedback = feedbackList.toList(),
            lastPrefScan = lastPrefScan,
        )
    }

    private fun decodeValidFile(raw: String): NeighborReportFile {
        val parsed = NeighborReportJson.decodeFromString<NeighborReportFile>(raw)
        require(parsed.schemaVersion > 0) {
            "Invalid neighbor report schemaVersion=${parsed.schemaVersion}"
        }
        return parsed
    }

    private fun persistLocked(nowMs: Long): Boolean {
        val encodedDays = LinkedHashMap<String, Map<String, NeighborDayRowRecord>>(daysMap.size)
        for ((day, rows) in daysMap) {
            encodedDays[day] = LinkedHashMap(rows)
        }
        return guard.save(
            value = NeighborReportFile(
                schemaVersion = NEIGHBOR_REPORT_SCHEMA_VERSION,
                revision = revision,
                updatedAtMs = updatedAtMs,
                days = encodedDays,
                feedback = feedbackList.toList(),
                lastPrefScan = lastPrefScan,
            ),
            nowMs = nowMs,
        )
    }

    companion object {
        const val FILE_NAME = "neighbor_daily_report.json"
        private const val STORE_NAME = "NeighborReportStore"
        private const val DEFAULT_ACCOUNT_KEY = "default"
        private const val MAX_RETAINED_DAYS = 90
        private const val MAX_FEEDBACK_ENTRIES = 200
        private const val MAX_TEXT_LEN = 64
        private const val MAX_NOTE_LEN = 240
        private val DAY_KEY_REGEX = Regex("^\\d{4}-\\d{2}-\\d{2}$")
        private val SAFE_ID_REGEX = Regex("^[a-z0-9_\\-]{1,32}$")

        internal fun sanitizeDayKey(raw: String?): String? {
            val trimmed = raw?.trim().orEmpty()
            return trimmed.takeIf { DAY_KEY_REGEX.matches(it) }
        }

        internal fun normalizeNeighborId(raw: String): String {
            val low = raw.trim().lowercase(Locale.ROOT)
            val canonical = when (low) {
                "mianduoli" -> "medowlyn"
                "rebeier" -> "rebella"
                "izuoqi", "yizuoqi" -> "isaki"
                "manman" -> "manna"
                "duojielang" -> "dorjelang"
                "safeili" -> "msafiri"
                "hapeinuo" -> "harpeno"
                else -> low
            }
            return if (SAFE_ID_REGEX.matches(canonical)) canonical else ""
        }
    }
}

/**
 * 进程级常驻友邻日报与喜好扫描同步总线：
 * - 跟随多账号分账目录自动切换（`switchStorageDir(dirs.neighborsDir)`）；
 * - 接收 `neighbor_daily_report` 与 `neighbor_pref_scan_result` 指标并同步更新 [NeighborPreferenceStore]。
 */
object NeighborReportBus {
    private const val MAX_PENDING_BEFORE_INIT = 64

    private val lock = Any()
    private var store: NeighborReportStore? = null
    private var preferenceStoreProvider: () -> NeighborPreferenceStore? = { null }
    private var directoryStoreProvider: () -> NeighborDirectoryStore? = { null }
    private var accountKeyProvider: () -> String = { AccountScopedStatsBus.registryState.value.activeAccountKey }
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var zoneProvider: ZoneId = ZoneId.systemDefault()
    private val pendingBeforeInit = ArrayList<ParsedMetricPayload>()

    private val _state = MutableStateFlow(NeighborReportSnapshot.EMPTY)
    val state: StateFlow<NeighborReportSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        preferenceStoreProvider: () -> NeighborPreferenceStore? = { null },
        directoryStoreProvider: () -> NeighborDirectoryStore? = { null },
        accountKeyProvider: () -> String = { AccountScopedStatsBus.registryState.value.activeAccountKey },
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): NeighborReportStore {
        val created = NeighborReportStore(
            storageDir = storageDir,
            clock = clock,
            zoneId = zoneId,
        )
        synchronized(lock) {
            this.preferenceStoreProvider = preferenceStoreProvider
            this.directoryStoreProvider = directoryStoreProvider
            this.accountKeyProvider = accountKeyProvider
            this.clockProvider = clock
            this.zoneProvider = zoneId
            store = created
            if (pendingBeforeInit.isNotEmpty()) {
                val prefStore = preferenceStoreProvider()
                val dirStore = directoryStoreProvider()
                val acct = accountKeyProvider()
                for (p in pendingBeforeInit) {
                    created.onMetric(p, preferenceStore = prefStore, accountKey = acct, directoryStore = dirStore)
                }
                pendingBeforeInit.clear()
            }
            _state.value = created.state.value
        }
        return created
    }

    fun switchStorageDir(storageDir: File): NeighborReportStore = synchronized(lock) {
        val current = store
        if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
            return@synchronized current
        }
        val created = NeighborReportStore(
            storageDir = storageDir,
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
        if (payload.phase !in NEIGHBOR_REPORT_METRIC_PHASES) return
        synchronized(lock) {
            val active = store
            if (active == null) {
                if (pendingBeforeInit.size < MAX_PENDING_BEFORE_INIT) {
                    pendingBeforeInit.add(payload)
                }
                return
            }
            try {
                active.onMetric(
                    payload = payload,
                    preferenceStore = preferenceStoreProvider(),
                    accountKey = accountKeyProvider(),
                    directoryStore = directoryStoreProvider(),
                )
                _state.value = active.state.value
            } catch (e: CancellationException) {
                throw e
            } catch (err: Exception) {
                Timber.w(err, "NeighborReportBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun applyManualCorrection(
        dayKey: String,
        neighborId: String,
        kind: NeighborTaskKind,
        newStatus: NeighborTaskStatus,
        stoneCount: Int? = null,
        expectedRevision: Long? = null,
        detail: String = "",
        neighborName: String = "",
    ): ManualCorrectionResult = synchronized(lock) {
        val active = store ?: return@synchronized ManualCorrectionResult.PERSIST_FAILED
        val res = active.applyManualCorrection(
            dayKey = dayKey,
            neighborId = neighborId,
            kind = kind,
            newStatus = newStatus,
            stoneCount = stoneCount,
            expectedRevision = expectedRevision,
            detail = detail,
            neighborName = neighborName,
        )
        _state.value = active.state.value
        res
    }

    fun addObservedFeedback(
        dayKey: String,
        neighborId: String,
        kind: NeighborFeedbackKind,
        itemName: String = "",
        note: String = "",
        neighborName: String = "",
    ): Boolean = synchronized(lock) {
        val active = store ?: return@synchronized false
        val ok = active.addObservedFeedback(
            dayKey = dayKey,
            neighborId = neighborId,
            kind = kind,
            itemName = itemName,
            note = note,
            neighborName = neighborName,
        )
        _state.value = active.state.value
        ok
    }

    fun removeObservedFeedback(feedbackId: String): Boolean = synchronized(lock) {
        val active = store ?: return@synchronized false
        val ok = active.removeObservedFeedback(feedbackId)
        _state.value = active.state.value
        ok
    }

    fun deleteDay(dayKey: String): Boolean = synchronized(lock) {
        val active = store ?: return@synchronized false
        val ok = active.deleteDay(dayKey)
        _state.value = active.state.value
        ok
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return@synchronized false
        val ok = active.clearAll()
        _state.value = active.state.value
        ok
    }

    fun currentStore(): NeighborReportStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            preferenceStoreProvider = { null }
            directoryStoreProvider = { null }
            accountKeyProvider = { AccountScopedStatsBus.registryState.value.activeAccountKey }
            pendingBeforeInit.clear()
            _state.value = NeighborReportSnapshot.EMPTY
        }
    }
}
