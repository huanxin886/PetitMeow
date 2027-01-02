package com.aliothmoon.maafw.cooking

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import timber.log.Timber

/** 单格未识别或待核实的烹饪食材槽位（对齐 C++ `cooking_inventory_scan_result.unresolved`）。 */
@Serializable
data class CookingScanUnresolvedSlot(
    val materialId: String = "",
    val name: String = "",
    val rank: Int? = null,
    val stars: Int = 0,
    val row: Int = 0,
    val col: Int = 0,
    val count: Int? = null,
    val reason: String = "",
)

/** 最近一次 `PetitCookingInventoryScan` 只读扫描摘要。 */
@Serializable
data class CookingInventoryScanSummary(
    val schemaVersion: Int = 1,
    val session: String = "",
    val accountKey: String? = null,
    val complete: Boolean = false,
    val truncated: Boolean = false,
    val pagesScanned: Int = 0,
    val itemCount: Int = 0,
    val namedStacks: Int = 0,
    val unresolved: List<CookingScanUnresolvedSlot> = emptyList(),
    val warnings: List<String> = emptyList(),
    val receivedAtMs: Long = 0L,
)

/** 最近一次 `PetitCookingRecipeScan` 只读菜谱扫描摘要。 */
@Serializable
data class CookingRecipeScanSummary(
    val schemaVersion: Int = 1,
    val session: String = "",
    val accountKey: String? = null,
    val cookingLevel: Int? = null,
    val tabsScanned: List<String> = emptyList(),
    val complete: Boolean = false,
    val truncated: Boolean = false,
    val unlockedCount: Int = 0,
    val masteredCount: Int = 0,
    val pendingCount: Int = 0,
    val lockedCount: Int = 0,
    val notes: List<String> = emptyList(),
    val receivedAtMs: Long = 0L,
)

/** 单条 `PetitRecipeExplore`（hint 模式零消耗）菜谱探索配方提示。 */
@Serializable
data class RecipeExploreHintItem(
    val recipeId: String,
    val recipeName: String,
    val appliance: String = "",
    val category: String = "",
    val quality: String = "normal",
    val status: String = "pending",
    val recommendedSlots: List<String> = emptyList(),
    val missingOrBlocked: List<String> = emptyList(),
    val explorable: Boolean = false,
    val note: String = "",
)

/** 最近一次 `recipe_explore_hint` 配方提示事件聚合摘要。 */
@Serializable
data class RecipeExploreHintSummary(
    val schemaVersion: Int = 1,
    val mode: String = "hint",
    val maxQuality: String = "blue",
    val reserve: Int = 1,
    val confirmRare: Boolean = false,
    val zeroConsumption: Boolean = true,
    val hints: List<RecipeExploreHintItem> = emptyList(),
    val receivedAtMs: Long = 0L,
)

/** 面向 `CookingExplorePanel` 的统一只读 UI 快照。 */
data class CookingScanUiSnapshot(
    val latestInventoryScan: CookingInventoryScanSummary? = null,
    val latestRecipeScan: CookingRecipeScanSummary? = null,
    val latestExploreHints: RecipeExploreHintSummary? = null,
    val unresolvedSlots: List<CookingScanUnresolvedSlot> = emptyList(),
)

/**
 * Wave 4 料理扫描与探索事件桥接总线：
 *
 * 消费 C++ 侧通过 `@@PETIT:METRIC@@` 上报的 3 类结构化事件：
 * 1. `cooking_inventory_scan_result` -> 同步写入 [CookingBackpackStore]（全量覆盖 / 局部合并，空结果 fail-closed 不清空库存）；
 * 2. `cooking_recipe_scan_result`    -> 同步写入 [RecipeCollectionStore]（烹饪等级、解锁、熟练度与未解锁态，严格保留图鉴收集态）；
 * 3. `recipe_explore_hint`           -> 仅更新只读配方提示 StateFlow，零存储副作用。
 *
 * 全部同步写盘受锁串行保护，异常显式记录日志且绝不吞掉 [CancellationException]。
 */
object CookingScanBridge {
    const val PHASE_INVENTORY_SCAN_RESULT: String = "cooking_inventory_scan_result"
    const val PHASE_RECIPE_SCAN_RESULT: String = "cooking_recipe_scan_result"
    const val PHASE_RECIPE_EXPLORE_HINT: String = "recipe_explore_hint"

    /** 供 `LiveRunMetrics.NON_STAGE_METRIC_PHASES` 引用，避免侧信道事件覆盖界面主阶段。 */
    val HANDLED_PHASES: Set<String> = setOf(
        PHASE_INVENTORY_SCAN_RESULT,
        PHASE_RECIPE_SCAN_RESULT,
        PHASE_RECIPE_EXPLORE_HINT,
    )

    private const val MAX_STACK_COUNT = 9999
    private const val MAX_UNRESOLVED_ENTRIES = 128
    private const val MAX_HINTS_ENTRIES = 64

    private val lock = Any()
    private val json = AppJson.Lenient

    @Volatile
    private var backpackStoreProvider: (() -> CookingBackpackStore?)? = null

    @Volatile
    private var collectionStoreProvider: (() -> RecipeCollectionStore?)? = null

    @Volatile
    private var activeAccountKeyProvider: (() -> String?)? = null

    private val _latestInventoryScan = MutableStateFlow<CookingInventoryScanSummary?>(null)
    val latestInventoryScan: StateFlow<CookingInventoryScanSummary?> = _latestInventoryScan.asStateFlow()

    private val _latestRecipeScan = MutableStateFlow<CookingRecipeScanSummary?>(null)
    val latestRecipeScan: StateFlow<CookingRecipeScanSummary?> = _latestRecipeScan.asStateFlow()

    private val _latestExploreHints = MutableStateFlow<RecipeExploreHintSummary?>(null)
    val latestExploreHints: StateFlow<RecipeExploreHintSummary?> = _latestExploreHints.asStateFlow()

    private val _unresolvedSlots = MutableStateFlow<List<CookingScanUnresolvedSlot>>(emptyList())
    val unresolvedSlots: StateFlow<List<CookingScanUnresolvedSlot>> = _unresolvedSlots.asStateFlow()

    private val _snapshot = MutableStateFlow(CookingScanUiSnapshot())
    val snapshot: StateFlow<CookingScanUiSnapshot> = _snapshot.asStateFlow()

    /** 注册当前活跃账号的背包、菜谱收集存储与活跃账号键提供器（跟随账号分账自动切换并拒绝跨号串写）。 */
    fun initialize(
        backpackStoreProvider: () -> CookingBackpackStore?,
        collectionStoreProvider: () -> RecipeCollectionStore?,
        activeAccountKeyProvider: (() -> String?)? = { null },
    ) {
        synchronized(lock) {
            this.backpackStoreProvider = backpackStoreProvider
            this.collectionStoreProvider = collectionStoreProvider
            this.activeAccountKeyProvider = activeAccountKeyProvider
        }
    }

    /** 供 `LiveRunMetricsBus.recordMetric` 转发调用；返回 true 表示事件已被本桥消费。 */
    fun onMetric(payload: ParsedMetricPayload, nowMs: Long = System.currentTimeMillis()): Boolean {
        val phase = payload.phase?.trim()?.lowercase(Locale.ROOT) ?: return false
        if (phase !in HANDLED_PHASES) return false
        val raw = payload.rawJson?.takeIf(String::isNotBlank) ?: return false
        return onEventJson(phase = phase, rawJson = raw, nowMs = nowMs)
    }

    /** 直接解析并分发单条事件 JSON（供宿主与单元测试直接调用）。 */
    fun onEventJson(
        phase: String,
        rawJson: String,
        nowMs: Long = System.currentTimeMillis(),
    ): Boolean {
        val normalizedPhase = phase.trim().lowercase(Locale.ROOT)
        if (normalizedPhase !in HANDLED_PHASES) return false
        val trimmed = rawJson.trim()
        if (trimmed.isEmpty()) return false

        val obj = try {
            json.parseToJsonElement(trimmed) as? JsonObject
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "CookingScanBridge: invalid JSON payload for phase=%s", normalizedPhase)
            return false
        } ?: return false

        val declaredPhase = obj.nonBlankString("phase")?.lowercase(Locale.ROOT)
        if (declaredPhase != null && declaredPhase != normalizedPhase) {
            Timber.w(
                "CookingScanBridge: phase mismatch declared=%s expected=%s",
                declaredPhase,
                normalizedPhase,
            )
            return false
        }

        return synchronized(lock) {
            // 跨账号隔离护栏：事件携带 account_key（或 account）且与当前活跃账号不一致时直接丢弃，
            // 严禁改写 StateFlow 快照或落盘到错误账号的 Store（对齐 BackpackSyncBus）。
            val payloadAccount = obj.nonBlankString("account_key") ?: obj.nonBlankString("account")
            val normalizedActive = activeAccountKeyProvider?.invoke()?.trim()?.takeIf(String::isNotEmpty)
            if (payloadAccount != null && normalizedActive != null && payloadAccount != normalizedActive) {
                Timber.w(
                    "CookingScanBridge: skipped phase=%s due to account mismatch (payload=%s, active=%s)",
                    normalizedPhase,
                    payloadAccount,
                    normalizedActive,
                )
                return@synchronized false
            }
            try {
                when (normalizedPhase) {
                    PHASE_INVENTORY_SCAN_RESULT -> handleInventoryScanResultLocked(obj, nowMs)
                    PHASE_RECIPE_SCAN_RESULT -> handleRecipeScanResultLocked(obj, nowMs)
                    PHASE_RECIPE_EXPLORE_HINT -> handleRecipeExploreHintLocked(obj, nowMs)
                    else -> false
                }
            } catch (ce: CancellationException) {
                throw ce
            } catch (e: Exception) {
                Timber.w(e, "CookingScanBridge: failed to handle phase=%s", normalizedPhase)
                false
            }
        }
    }

    /** 切号或会话收尾时清空内存中的瞬态扫描快照与配方提示，防止跨账号残留。 */
    fun clear() {
        clearTransientState()
    }

    /** 清空内存中的瞬态摘要与配方提示（不影响已落盘的账号背包与菜谱记录）。 */
    fun clearTransientState() {
        synchronized(lock) {
            _latestInventoryScan.value = null
            _latestRecipeScan.value = null
            _latestExploreHints.value = null
            _unresolvedSlots.value = emptyList()
            _snapshot.value = CookingScanUiSnapshot()
        }
    }

    /** 仅供单元测试隔离复位，严禁生产代码调用。 */
    internal fun resetForTest() {
        synchronized(lock) {
            backpackStoreProvider = null
            collectionStoreProvider = null
            activeAccountKeyProvider = null
            _latestInventoryScan.value = null
            _latestRecipeScan.value = null
            _latestExploreHints.value = null
            _unresolvedSlots.value = emptyList()
            _snapshot.value = CookingScanUiSnapshot()
        }
    }

    private fun handleInventoryScanResultLocked(obj: JsonObject, nowMs: Long): Boolean {
        val itemsObj = obj["items"] as? JsonObject
        val parsedItems = LinkedHashMap<String, List<Int>>()
        if (itemsObj != null) {
            for ((rawId, value) in itemsObj) {
                val id = rawId.trim()
                if (id.isEmpty()) continue
                val arr = value as? JsonArray ?: continue
                if (arr.size != 1 && arr.size != 3) {
                    Timber.w("CookingScanBridge: skipping invalid star array size=%d for material=%s", arr.size, id)
                    continue
                }
                val counts = ArrayList<Int>(arr.size)
                var valid = true
                for (el in arr) {
                    val count = (el as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull
                    if (count == null || count < 0) {
                        valid = false
                        break
                    }
                    counts.add(count.coerceAtMost(MAX_STACK_COUNT))
                }
                if (valid) {
                    parsedItems[id] = counts
                }
            }
        }

        val unresolved = parseUnresolvedList(obj["unresolved"] as? JsonArray)
        val warnings = parseStringList(obj["warnings"] as? JsonArray)
        val complete = obj.boolValue("complete") ?: false
        val truncated = obj.boolValue("truncated") ?: false
        val pagesScanned = (obj.intValue("pages_scanned") ?: 0).coerceAtLeast(0)
        val namedStacks = (obj.intValue("named_stacks") ?: parsedItems.size).coerceAtLeast(0)

        val summary = CookingInventoryScanSummary(
            schemaVersion = obj.intValue("schema_version") ?: 1,
            session = obj.nonBlankString("session").orEmpty(),
            accountKey = obj.nonBlankString("account_key"),
            complete = complete,
            truncated = truncated,
            pagesScanned = pagesScanned,
            itemCount = parsedItems.size,
            namedStacks = namedStacks,
            unresolved = unresolved,
            warnings = warnings,
            receivedAtMs = nowMs,
        )
        _latestInventoryScan.value = summary
        _unresolvedSlots.value = unresolved
        publishSnapshotLocked()

        // Fail-closed：空 items 绝不覆写既有背包库存。
        val store = backpackStoreProvider?.invoke()
        if (store != null && parsedItems.isNotEmpty()) {
            store.ensureLoaded()
            if (complete) {
                val storeUnresolved = unresolved.map { u ->
                    UnresolvedIngredientStack(
                        materialId = u.materialId.ifBlank { u.name },
                        stars = u.stars.coerceIn(0, 3),
                        row = u.row.coerceAtLeast(0),
                        col = u.col.coerceAtLeast(0),
                        reason = u.reason,
                    )
                }
                store.replaceInventory(
                    items = parsedItems,
                    unresolved = storeUnresolved,
                    complete = true,
                ).onFailure { err ->
                    Timber.w(err, "CookingScanBridge: replaceInventory failed")
                }
            } else {
                // 局部/截断扫描使用增量合并，保留未扫描到的既有食材，且按星级模型校验防冲突。
                val existing = store.state.value.ingredients
                val readings = LinkedHashMap<String, Map<Int, Int>>()
                for ((id, counts) in parsedItems) {
                    val prev = existing[id]
                    if (prev != null && prev.size != counts.size) {
                        Timber.w(
                            "CookingScanBridge: skipping partial merge star mismatch for material=%s (existing=%d, incoming=%d)",
                            id,
                            prev.size,
                            counts.size,
                        )
                        continue
                    }
                    readings[id] = if (counts.size == 1) {
                        mapOf(NO_STAR_LEVEL to counts[0])
                    } else {
                        mapOf(1 to counts[0], 2 to counts[1], 3 to counts[2])
                    }
                }
                if (readings.isNotEmpty()) {
                    store.mergeInventoryLevels(readings).onFailure { err ->
                        Timber.w(err, "CookingScanBridge: mergeInventoryLevels failed")
                    }
                }
            }
        }
        return true
    }

    private fun handleRecipeScanResultLocked(obj: JsonObject, nowMs: Long): Boolean {
        val cookingLevel = obj.intValue("cooking_level")?.takeIf {
            it in RecipeCollectionState.MIN_COOKING_LEVEL..RecipeCollectionState.MAX_COOKING_LEVEL
        }
        val tabsScanned = parseStringList(obj["tabs_scanned"] as? JsonArray)
        val notes = parseStringList(obj["notes"] as? JsonArray)
        val complete = obj.boolValue("complete") ?: false
        val truncated = obj.boolValue("truncated") ?: false

        val unlockedObj = obj["unlocked"] as? JsonObject
        val unlockedMap = LinkedHashMap<String, Int?>()
        if (unlockedObj != null) {
            for ((rawId, value) in unlockedObj) {
                val id = rawId.trim()
                if (id.isEmpty()) continue
                when (value) {
                    is JsonNull -> unlockedMap[id] = null
                    is JsonPrimitive -> {
                        val tier = value.takeIf { !it.isString }?.intOrNull
                        if (tier != null &&
                            tier in RecipeCollectionState.MIN_PROFICIENCY..RecipeCollectionState.MAX_PROFICIENCY
                        ) {
                            unlockedMap[id] = tier
                        } else if (tier == null) {
                            unlockedMap[id] = null
                        } else {
                            Timber.w("CookingScanBridge: ignoring out-of-range proficiency=%d for recipe=%s", tier, id)
                        }
                    }
                    else -> continue
                }
            }
        }

        val masteredList = parseStringList(obj["mastered"] as? JsonArray)
        val pendingList = parseStringList(obj["pending"] as? JsonArray)
        val lockedList = parseStringList(obj["locked"] as? JsonArray)
            .filterNot { it in unlockedMap }

        val masteredCount = if (masteredList.isNotEmpty()) {
            masteredList.size
        } else {
            unlockedMap.values.count { it != null && it >= 1 }
        }
        val pendingCount = if (pendingList.isNotEmpty()) {
            pendingList.size
        } else {
            unlockedMap.values.count { it == 0 }
        }

        val summary = CookingRecipeScanSummary(
            schemaVersion = obj.intValue("schema_version") ?: 1,
            session = obj.nonBlankString("session").orEmpty(),
            accountKey = obj.nonBlankString("account_key"),
            cookingLevel = cookingLevel,
            tabsScanned = tabsScanned,
            complete = complete,
            truncated = truncated,
            unlockedCount = unlockedMap.size,
            masteredCount = masteredCount,
            pendingCount = pendingCount,
            lockedCount = lockedList.size,
            notes = notes,
            receivedAtMs = nowMs,
        )
        _latestRecipeScan.value = summary
        publishSnapshotLocked()

        val store = collectionStoreProvider?.invoke()
        if (store != null) {
            store.ensureLoaded()
            if (cookingLevel != null) {
                store.setCookingLevel(cookingLevel).onFailure { err ->
                    Timber.w(err, "CookingScanBridge: setCookingLevel failed")
                }
            }
            for ((recipeId, tier) in unlockedMap) {
                val r = if (tier != null) {
                    store.setProficiency(recipeId, tier)
                } else {
                    store.setUnlocked(recipeId, true)
                }
                r.onFailure { err ->
                    Timber.w(err, "CookingScanBridge: failed to sync unlocked recipe=%s", recipeId)
                }
            }
            for (recipeId in masteredList) {
                if (recipeId !in unlockedMap) {
                    store.setUnlocked(recipeId, true).onFailure { err ->
                        Timber.w(err, "CookingScanBridge: failed to sync mastered recipe=%s", recipeId)
                    }
                }
            }
            for (recipeId in pendingList) {
                if (recipeId !in unlockedMap) {
                    store.setProficiency(recipeId, 0).onFailure { err ->
                        Timber.w(err, "CookingScanBridge: failed to sync pending recipe=%s", recipeId)
                    }
                }
            }
            for (recipeId in lockedList) {
                // 仅清除解锁与熟练度，严格保留用户的图鉴收集标记 collectedIds。
                store.setUnlocked(recipeId, false).onFailure { err ->
                    Timber.w(err, "CookingScanBridge: failed to sync locked recipe=%s", recipeId)
                }
            }
        }
        return true
    }

    private fun handleRecipeExploreHintLocked(obj: JsonObject, nowMs: Long): Boolean {
        val rawHints = obj["hints"] as? JsonArray
        val hints = ArrayList<RecipeExploreHintItem>(rawHints?.size ?: 0)
        if (rawHints != null) {
            for (el in rawHints) {
                if (hints.size >= MAX_HINTS_ENTRIES) break
                val ho = el as? JsonObject ?: continue
                val name = ho.nonBlankString("recipe_name")
                    ?: ho.nonBlankString("recipe_id")
                    ?: continue
                val id = ho.nonBlankString("recipe_id") ?: name
                hints.add(
                    RecipeExploreHintItem(
                        recipeId = id,
                        recipeName = name,
                        appliance = ho.nonBlankString("appliance").orEmpty(),
                        category = ho.nonBlankString("category").orEmpty(),
                        quality = ho.nonBlankString("quality") ?: "normal",
                        status = ho.nonBlankString("status") ?: "pending",
                        recommendedSlots = parseStringList(ho["recommended_slots"] as? JsonArray),
                        missingOrBlocked = parseStringList(ho["missing_or_blocked"] as? JsonArray),
                        explorable = ho.boolValue("explorable") ?: false,
                        note = ho.nonBlankString("note").orEmpty(),
                    ),
                )
            }
        }

        val summary = RecipeExploreHintSummary(
            schemaVersion = obj.intValue("schema_version") ?: 1,
            mode = obj.nonBlankString("mode") ?: "hint",
            maxQuality = obj.nonBlankString("max_quality") ?: "blue",
            reserve = (obj.intValue("reserve") ?: 1).coerceIn(0, 999),
            confirmRare = obj.boolValue("confirm_rare") ?: false,
            zeroConsumption = obj.boolValue("zero_consumption") ?: true,
            hints = hints,
            receivedAtMs = nowMs,
        )
        _latestExploreHints.value = summary
        publishSnapshotLocked()
        return true
    }

    private fun publishSnapshotLocked() {
        _snapshot.value = CookingScanUiSnapshot(
            latestInventoryScan = _latestInventoryScan.value,
            latestRecipeScan = _latestRecipeScan.value,
            latestExploreHints = _latestExploreHints.value,
            unresolvedSlots = _unresolvedSlots.value,
        )
    }

    private fun parseUnresolvedList(arr: JsonArray?): List<CookingScanUnresolvedSlot> {
        if (arr == null || arr.isEmpty()) return emptyList()
        val out = ArrayList<CookingScanUnresolvedSlot>(minOf(arr.size, MAX_UNRESOLVED_ENTRIES))
        for (el in arr) {
            if (out.size >= MAX_UNRESOLVED_ENTRIES) break
            val uo = el as? JsonObject ?: continue
            out.add(
                CookingScanUnresolvedSlot(
                    materialId = uo.nonBlankString("material_id").orEmpty(),
                    name = uo.nonBlankString("name").orEmpty(),
                    rank = uo.intValue("rank")?.takeIf { it in 0..3 },
                    stars = (uo.intValue("stars") ?: 0).coerceIn(0, 3),
                    row = (uo.intValue("row") ?: 0).coerceAtLeast(0),
                    col = (uo.intValue("col") ?: 0).coerceAtLeast(0),
                    count = uo.intValue("count")?.takeIf { it >= 0 },
                    reason = uo.nonBlankString("reason").orEmpty(),
                ),
            )
        }
        return out
    }

    private fun parseStringList(arr: JsonArray?): List<String> {
        if (arr == null || arr.isEmpty()) return emptyList()
        return arr.mapNotNull { el ->
            (el as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty)
        }
    }

    private fun JsonObject.nonBlankString(key: String): String? =
        (this[key] as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty)

    private fun JsonObject.intValue(key: String): Int? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull

    private fun JsonObject.boolValue(key: String): Boolean? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.booleanOrNull
}
