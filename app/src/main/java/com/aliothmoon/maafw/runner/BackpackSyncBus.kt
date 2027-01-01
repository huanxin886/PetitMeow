package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.BagSectionScanInput
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeStore
import com.aliothmoon.maafw.crafting.CraftReportLine
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import timber.log.Timber

/**
 * 进程级六页签背包扫描与家具自动制作队列实时同步总线（镜像 [CookingBackpackSyncBus] 模式）。
 *
 * 消费 C++ 侧发出的两类结构化指标：
 * - `phase = "backpack_scan_sync"`：将单页签或多页签扫描结果原子写回当前活跃账号的 [BackpackInventoryStore]；
 * - `phase = "craft_queue_sync"`：将制作进度/终态报告幂等增量扣减到当前活跃账号的 [CraftQueueRuntimeStore]。
 *
 * 所有解析入口均遵循「单条畸形跳过不抛错」与「`account_key` 不匹配即拒收」护栏，防止串账或中断指标流。
 */
object BackpackSyncBus {
    const val PHASE_BACKPACK_SCAN_SYNC: String = "backpack_scan_sync"
    const val PHASE_CRAFT_QUEUE_SYNC: String = "craft_queue_sync"

    private val BUS_JSON = AppJson.Lenient
    private val TERMINAL_CRAFT_STATUSES: Set<String> = setOf(
        "succeeded",
        "stopped",
        "failed",
        "done",
        "completed",
        "aborted",
    )

    private val lock = Any()

    @Volatile
    private var backpackStoreProvider: (() -> BackpackInventoryStore?)? = null

    @Volatile
    private var craftQueueStoreProvider: (() -> CraftQueueRuntimeStore?)? = null

    @Volatile
    private var activeAccountKeyProvider: (() -> String?)? = null

    fun initialize(
        backpackStoreProvider: () -> BackpackInventoryStore?,
        craftQueueStoreProvider: () -> CraftQueueRuntimeStore? = { null },
        activeAccountKeyProvider: () -> String? = { null },
    ) {
        synchronized(lock) {
            this.backpackStoreProvider = backpackStoreProvider
            this.craftQueueStoreProvider = craftQueueStoreProvider
            this.activeAccountKeyProvider = activeAccountKeyProvider
        }
    }

    /** 仅供单元测试隔离复位，严禁生产代码调用。 */
    internal fun resetForTest() {
        synchronized(lock) {
            backpackStoreProvider = null
            craftQueueStoreProvider = null
            activeAccountKeyProvider = null
        }
    }

    /** 供 `LiveRunMetricsBus.recordMetric` 一行转发调用。 */
    fun onMetric(payload: ParsedMetricPayload) {
        val phase = payload.phase?.trim()?.lowercase(Locale.ROOT) ?: return
        if (phase != PHASE_BACKPACK_SCAN_SYNC && phase != PHASE_CRAFT_QUEUE_SYNC) return
        val raw = payload.rawJson?.takeIf(String::isNotBlank) ?: return
        onMetricJson(
            phase = phase,
            payloadJson = raw,
            activeAccountKey = activeAccountKeyProvider?.invoke(),
        )
    }

    /**
     * 解析并应用原始 JSON 指标载荷；返回是否成功落盘处理。
     * 若载荷携带非空 `account_key`（或 `account`）且与当前非空 [activeAccountKey] 不一致，直接丢弃返回 `false`。
     */
    fun onMetricJson(
        phase: String,
        payloadJson: String,
        activeAccountKey: String? = activeAccountKeyProvider?.invoke(),
    ): Boolean {
        val normalizedPhase = phase.trim().lowercase(Locale.ROOT)
        if (normalizedPhase != PHASE_BACKPACK_SCAN_SYNC && normalizedPhase != PHASE_CRAFT_QUEUE_SYNC) {
            return false
        }
        val trimmedJson = payloadJson.trim()
        if (trimmedJson.isEmpty()) return false
        val obj = try {
            BUS_JSON.parseToJsonElement(trimmedJson) as? JsonObject
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "BackpackSyncBus: invalid JSON for phase=%s", normalizedPhase)
            return false
        } ?: return false

        val payloadAccount = obj.nonBlankString("account_key") ?: obj.nonBlankString("account")
        val normalizedActive = activeAccountKey?.trim()?.takeIf(String::isNotEmpty)
        if (payloadAccount != null && normalizedActive != null && payloadAccount != normalizedActive) {
            Timber.w(
                "BackpackSyncBus: skipped phase=%s due to account mismatch (payload=%s, active=%s)",
                normalizedPhase,
                payloadAccount,
                normalizedActive,
            )
            return false
        }

        return try {
            when (normalizedPhase) {
                PHASE_BACKPACK_SCAN_SYNC -> handleBackpackScanSync(obj)
                PHASE_CRAFT_QUEUE_SYNC -> handleCraftQueueSync(obj)
                else -> false
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "BackpackSyncBus: failed to apply phase=%s", normalizedPhase)
            false
        }
    }

    fun onBackpackScanSync(
        payloadJson: String,
        activeAccountKey: String? = activeAccountKeyProvider?.invoke(),
    ): Boolean = onMetricJson(PHASE_BACKPACK_SCAN_SYNC, payloadJson, activeAccountKey)

    fun onCraftQueueSync(
        payloadJson: String,
        activeAccountKey: String? = activeAccountKeyProvider?.invoke(),
    ): Boolean = onMetricJson(PHASE_CRAFT_QUEUE_SYNC, payloadJson, activeAccountKey)

    private fun handleBackpackScanSync(obj: JsonObject): Boolean {
        val store = backpackStoreProvider?.invoke() ?: return false
        val scans = LinkedHashMap<BagSectionId, BagSectionScanInput>()

        val sectionsObj = obj["sections"] as? JsonObject
        if (sectionsObj != null) {
            for ((rawSectionKey, sectionEl) in sectionsObj) {
                val sectionId = BagSectionId.parse(rawSectionKey)
                if (sectionId == null) {
                    Timber.w("BackpackSyncBus: skipping unknown section key=%s", rawSectionKey)
                    continue
                }
                val sectionObj = sectionEl as? JsonObject
                if (sectionObj == null) {
                    Timber.w("BackpackSyncBus: skipping non-object section=%s", rawSectionKey)
                    continue
                }
                val parsed = parseSectionScanInput(sectionObj)
                if (parsed == null) {
                    Timber.w("BackpackSyncBus: skipping malformed section=%s", rawSectionKey)
                    continue
                }
                scans[sectionId] = parsed
            }
        } else {
            val rawSection = obj.nonBlankString("section") ?: obj.nonBlankString("tab")
            val sectionId = rawSection?.let(BagSectionId::parse)
            if (sectionId == null) {
                Timber.w("BackpackSyncBus: backpack_scan_sync missing valid sections/section")
                return false
            }
            val parsed = parseSectionScanInput(obj)
            if (parsed == null) {
                Timber.w("BackpackSyncBus: skipping malformed single section=%s", rawSection)
                return false
            }
            scans[sectionId] = parsed
        }

        if (scans.isEmpty()) return false
        return store.applyBatchScanResult(scans)
            .onFailure { err -> Timber.w(err, "BackpackSyncBus: applyBatchScanResult failed") }
            .isSuccess
    }

    private fun parseSectionScanInput(sectionObj: JsonObject): BagSectionScanInput? {
        val unknownEl = sectionObj["unknown"]
        val unknown = when {
            unknownEl == null -> 0
            unknownEl is JsonPrimitive && !unknownEl.isString -> {
                val parsed = unknownEl.intOrNull
                if (parsed == null || parsed < 0) return null else parsed
            }
            else -> return null
        }

        val whole = sectionObj.strictBoolean("whole")
            ?: sectionObj.strictBoolean("complete")
            ?: (unknown == 0)

        val itemsEl = sectionObj["items"] ?: return null
        val parsedItems = when (itemsEl) {
            is JsonObject -> parseItemsObject(itemsEl)
            is JsonArray -> parseItemsArray(itemsEl)
            else -> return null
        }
        val effectiveUnknown = (unknown.toLong() + parsedItems.droppedCount.toLong())
            .coerceAtMost(Int.MAX_VALUE.toLong())
            .toInt()
        val effectiveWhole = whole && parsedItems.droppedCount == 0
        return BagSectionScanInput(
            items = parsedItems.items,
            unknown = effectiveUnknown,
            whole = effectiveWhole,
        )
    }

    private data class ParsedItemsResult(
        val items: Map<String, Int?>,
        val droppedCount: Int,
    )

    private fun parseItemsObject(itemsObj: JsonObject): ParsedItemsResult {
        val out = LinkedHashMap<String, Int?>(itemsObj.size)
        var dropped = 0
        for ((rawId, value) in itemsObj) {
            val id = rawId.trim()
            val numericId = id.toIntOrNull()
            if (id.isEmpty() || (numericId != null && numericId <= 0)) {
                Timber.w("BackpackSyncBus: skipping empty/non-positive item id=%s", rawId)
                dropped++
                continue
            }
            when {
                value is JsonNull -> out[id] = null
                value is JsonPrimitive && !value.isString -> {
                    val count = value.intOrNull
                    if (count != null && count > 0) {
                        out[id] = count
                    } else {
                        Timber.w("BackpackSyncBus: skipping non-positive/invalid count=%s for item=%s", value, id)
                        dropped++
                    }
                }
                else -> {
                    Timber.w("BackpackSyncBus: skipping malformed count entry for item=%s", id)
                    dropped++
                }
            }
        }
        return ParsedItemsResult(items = out, droppedCount = dropped)
    }

    /** 兼容上游 `BagTabResult` 数组形态：`[{"id": 30104, "count": 12}]`，同 ID 多格自动累加，任一格为 `null` 则总数置 `null`。 */
    private fun parseItemsArray(itemsArr: JsonArray): ParsedItemsResult {
        val out = LinkedHashMap<String, Int?>()
        var dropped = 0
        for (el in itemsArr) {
            val row = el as? JsonObject
            if (row == null) {
                Timber.w("BackpackSyncBus: skipping non-object item entry in array")
                dropped++
                continue
            }
            val rawStringId = row.nonBlankString("id")
            val id = when {
                rawStringId != null -> {
                    val num = rawStringId.toIntOrNull()
                    if (num != null && num <= 0) null else rawStringId
                }
                else -> (row["id"] as? JsonPrimitive)
                    ?.takeIf { !it.isString }
                    ?.intOrNull
                    ?.takeIf { it > 0 }
                    ?.toString()
            }
            if (id == null) {
                Timber.w("BackpackSyncBus: skipping item with missing/non-positive id=%s", row["id"])
                dropped++
                continue
            }
            val countEl = row["count"]
            val parsedCount: Int? = when {
                countEl == null || countEl is JsonNull -> null
                countEl is JsonPrimitive && !countEl.isString -> {
                    val n = countEl.intOrNull
                    if (n == null || n <= 0) {
                        Timber.w("BackpackSyncBus: skipping invalid array count=%s for item=%s", countEl, id)
                        dropped++
                        continue
                    }
                    n
                }
                else -> {
                    Timber.w("BackpackSyncBus: skipping malformed array count for item=%s", id)
                    dropped++
                    continue
                }
            }
            if (id !in out) {
                out[id] = parsedCount
            } else {
                val prev = out[id]
                out[id] = if (prev == null || parsedCount == null) null else prev + parsedCount
            }
        }
        return ParsedItemsResult(items = out, droppedCount = dropped)
    }

    private fun handleCraftQueueSync(obj: JsonObject): Boolean {
        val store = craftQueueStoreProvider?.invoke() ?: return false
        val session = obj.nonBlankString("session") ?: obj.nonBlankString("session_id")
        if (session == null) {
            Timber.w("BackpackSyncBus: craft_queue_sync missing session")
            return false
        }
        val run = obj.nonBlankString("run") ?: obj.nonBlankString("run_id").orEmpty()
        val statusLower = obj.nonBlankString("status")?.lowercase(Locale.ROOT)
        val finished = obj.strictBoolean("finished")
            ?: (statusLower != null && statusLower in TERMINAL_CRAFT_STATUSES)

        val rawLines = (obj["lines"] as? JsonArray) ?: (obj["queue"] as? JsonArray)
        if (rawLines == null && !finished) {
            Timber.w("BackpackSyncBus: craft_queue_sync missing lines/queue array")
            return false
        }

        val validLines = ArrayList<CraftReportLine>()
        if (rawLines != null) {
            for (el in rawLines) {
                val lineObj = el as? JsonObject ?: continue
                val parsed = parseCraftReportLine(lineObj)
                if (parsed == null) {
                    Timber.w("BackpackSyncBus: skipping malformed craft report line")
                    continue
                }
                validLines.add(parsed)
            }
        }
        if (validLines.isEmpty() && !finished) return false

        return store.applyCraftReport(
            session = session,
            run = run,
            lines = validLines,
            finished = finished,
        )
            .onFailure { err -> Timber.w(err, "BackpackSyncBus: applyCraftReport failed") }
            .isSuccess
    }

    private fun parseCraftReportLine(lineObj: JsonObject): CraftReportLine? {
        val id = lineObj.nonBlankString("id")
            ?: (lineObj["id"] as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull?.takeIf { it > 0 }?.toString()
            ?: return null
        val made = (lineObj["made"] as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull
            ?: return null
        if (made < 0) return null

        val countEl = lineObj["count"]
        val count = when {
            countEl == null -> 0
            countEl is JsonPrimitive && !countEl.isString -> {
                val n = countEl.intOrNull
                if (n == null || n < 0) return null else n
            }
            else -> return null
        }

        val stateEl = lineObj["state"]
        val state = when {
            stateEl == null -> CraftReportLine.STATE_WORKING
            stateEl is JsonPrimitive && stateEl.isString -> {
                val s = stateEl.content.trim().lowercase(Locale.ROOT)
                if (s !in CraftReportLine.VALID_STATES) return null
                s
            }
            else -> return null
        }

        val lacking = LinkedHashMap<String, Int>()
        (lineObj["lacking"] as? JsonObject)?.forEach { (mat, valEl) ->
            val key = mat.trim()
            val n = (valEl as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull
            if (key.isNotEmpty() && n != null && n >= 0) {
                lacking[key] = n
            }
        }

        return CraftReportLine(
            id = id,
            name = lineObj.nonBlankString("name").orEmpty(),
            count = count,
            made = made,
            state = state,
            lacking = lacking,
        )
    }

    private fun JsonObject.nonBlankString(key: String): String? =
        (this[key] as? JsonPrimitive)?.takeIf { it.isString }?.contentOrNull?.trim()?.takeIf(String::isNotEmpty)

    private fun JsonObject.strictBoolean(key: String): Boolean? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.booleanOrNull
}
