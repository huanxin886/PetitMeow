package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.net.URI
import java.time.DayOfWeek
import java.time.Instant
import java.time.ZoneId
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.time.temporal.TemporalAdjusters
import java.util.UUID
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber

const val DAILY_TODO_SCHEMA_VERSION = 1

/** 米游社 / HoYoLAB 每日签到固定按 UTC+8 零点日切，与游戏内 06:00 日切解耦。 */
const val HOYOLAB_UTC_HOURS = 8

/** 历史日切桶保留上限，超出后优先裁剪最旧日期桶以控制本地文件体积。 */
const val MAX_KEPT_BUCKETS = 35

const val DEFAULT_CHECKLIST_SERVER = "cn"
const val CHECKLIST_MAX_STEPS = 5
const val CHECKLIST_URL_CN = "https://www.miyoushe.com/"
const val CHECKLIST_URL_GLOBAL = "https://www.hoyolab.com/"

private val HOYOLAB_ZONE_OFFSET: ZoneOffset = ZoneOffset.ofHours(HOYOLAB_UTC_HOURS)
private val CN_ASIA_ZONE_OFFSET: ZoneOffset = ZoneOffset.ofHours(8)
private val EUROPE_ZONE_OFFSET: ZoneOffset = ZoneOffset.ofHours(1)
private val AMERICA_ZONE_OFFSET: ZoneOffset = ZoneOffset.ofHours(-5)

val DailyTodoJson: Json = AppJson.Pretty

enum class TodoCadence(val wire: String) {
    DAILY("daily"),
    WEEKLY("weekly");

    companion object {
        fun fromWire(raw: String?): TodoCadence =
            if (raw?.trim()?.lowercase() == "weekly") WEEKLY else DAILY
    }
}

/** #1862 每日清单四大分类，与上游 MaaPetit 保持一致。 */
@Serializable
enum class ChecklistCategory(val wire: String) {
    @SerialName("quick")
    QUICK("quick"),

    @SerialName("planet")
    PLANET("planet"),

    @SerialName("neighbors")
    NEIGHBORS("neighbors"),

    @SerialName("extra")
    EXTRA("extra");

    companion object {
        fun fromWire(raw: String?): ChecklistCategory? = when (raw?.trim()?.lowercase()) {
            "quick" -> QUICK
            "planet" -> PLANET
            "neighbors" -> NEIGHBORS
            "extra" -> EXTRA
            else -> null
        }
    }
}

/** #1862 清单日切口径：游戏服务器 06:00 日切 vs HoYoLAB/米游社 UTC+8 00:00 日切。 */
@Serializable
enum class ChecklistResetKind(val wire: String) {
    @SerialName("server_daily")
    SERVER_DAILY("server_daily"),

    @SerialName("hoyolab_daily")
    HOYOLAB_DAILY("hoyolab_daily");

    companion object {
        fun fromWire(raw: String?): ChecklistResetKind =
            if (raw?.trim()?.lowercase() == "hoyolab_daily") HOYOLAB_DAILY else SERVER_DAILY
    }
}

/** 内置每日清单项目定义（共 23 项：8 项快捷日常 + 9 项星球打理 + 6 项延伸玩法）。 */
data class BuiltinChecklistItem(
    val id: String,
    val category: ChecklistCategory,
    val maxSteps: Int = 1,
    val resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
    val isHoyolabCheckin: Boolean = false,
    /** 任务成功后自动同步勾选的入口名列表（同时兼容本地 PetitClaim* 与上游 MaaPetit_Claim* / Claim*）。 */
    val autoSyncTaskEntries: List<String> = emptyList(),
)

/** 用户在自定义对话框中添加的每日清单条目。 */
@Serializable
data class CustomChecklistItem(
    val id: String,
    val category: ChecklistCategory = ChecklistCategory.QUICK,
    val title: String,
    val desc: String = "",
    val maxSteps: Int = 1,
    val externalUrl: String? = null,
)

/** 上游 PR #1862 对齐的 23 项内置每日清单目录。 */
val BUILTIN_CHECKLIST_ITEMS: List<BuiltinChecklistItem> = listOf(
    // ── Quick Utilities (8) ──
    BuiltinChecklistItem(
        id = "buy_star_anchors",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "daily_footprints",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
        autoSyncTaskEntries = listOf("PetitClaimFootprints", "MaaPetit_ClaimFootprints", "ClaimFootprints"),
    ),
    BuiltinChecklistItem(
        id = "event_rewards",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
        autoSyncTaskEntries = listOf("PetitClaimEvents", "MaaPetit_ClaimEvents", "ClaimEvents"),
    ),
    BuiltinChecklistItem(
        id = "star_orders",
        category = ChecklistCategory.QUICK,
        maxSteps = 3,
    ),
    BuiltinChecklistItem(
        id = "hoyolab_checkin",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
        resetKind = ChecklistResetKind.HOYOLAB_DAILY,
        isHoyolabCheckin = true,
    ),
    BuiltinChecklistItem(
        id = "check_mailbox",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
        autoSyncTaskEntries = listOf("PetitClaimMail", "MaaPetit_ClaimMail", "ClaimMail"),
    ),
    BuiltinChecklistItem(
        id = "monthly_card",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "claim_omnidex",
        category = ChecklistCategory.QUICK,
        maxSteps = 1,
        autoSyncTaskEntries = listOf("PetitClaimEncyclopedia", "MaaPetit_ClaimEncyclopedia", "ClaimEncyclopedia"),
    ),

    // ── On Planet (9) ──
    BuiltinChecklistItem(
        id = "water_crops_flowers",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "gather_wood_ore_mound",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "check_crop_prices",
        category = ChecklistCategory.PLANET,
        maxSteps = 2,
    ),
    BuiltinChecklistItem(
        id = "glenn_shop",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "fertilizer_compost",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "flower_breeding",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "beachcombing_patrol",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "daily_cooking_proficiency",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "craft_furniture_gifts",
        category = ChecklistCategory.PLANET,
        maxSteps = 1,
    ),

    // ── Extra Activities (6) ──
    BuiltinChecklistItem(
        id = "starsea_voyage",
        category = ChecklistCategory.EXTRA,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "fishing_session",
        category = ChecklistCategory.EXTRA,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "bug_catching",
        category = ChecklistCategory.EXTRA,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "galactic_bazaar",
        category = ChecklistCategory.EXTRA,
        maxSteps = 1,
        autoSyncTaskEntries = listOf("PetitClaimBazaarDaily", "MaaPetit_ClaimBazaarDaily", "ClaimBazaarDaily"),
    ),
    BuiltinChecklistItem(
        id = "visit_friends",
        category = ChecklistCategory.EXTRA,
        maxSteps = 1,
    ),
    BuiltinChecklistItem(
        id = "friend_market_buy",
        category = ChecklistCategory.EXTRA,
        maxSteps = 5,
    ),
)

val BUILTIN_CHECKLIST_BY_ID: Map<String, BuiltinChecklistItem> =
    BUILTIN_CHECKLIST_ITEMS.associateBy { it.id }

fun neighborChecklistItemId(neighborId: String): String = "neighbor:$neighborId"

fun normalizeChecklistServer(server: String?): String =
    server?.trim()?.lowercase()?.ifBlank { DEFAULT_CHECKLIST_SERVER } ?: DEFAULT_CHECKLIST_SERVER

/**
 * 依据服务器区域返回固定时区偏移，避免跨时区设备或 UTC 测试环境导致游戏日切键错位；
 * 未知区服标识则回落到调用方传入的 [fallbackZoneId]。
 */
fun checklistServerZoneId(
    server: String = DEFAULT_CHECKLIST_SERVER,
    fallbackZoneId: ZoneId = ZoneId.systemDefault(),
): ZoneId = when (normalizeChecklistServer(server)) {
    "cn", "asia", "tw_hk_mo" -> CN_ASIA_ZONE_OFFSET
    "europe", "eu" -> EUROPE_ZONE_OFFSET
    "america", "na" -> AMERICA_ZONE_OFFSET
    else -> fallbackZoneId
}

/** 计算米游社 / HoYoLAB 每日签到日切键（固定 UTC+8 00:00 刷新，返回 `YYYY-MM-DD`）。 */
fun hoyolabDayKey(epochMs: Long): String =
    Instant.ofEpochMilli(epochMs)
        .atOffset(HOYOLAB_ZONE_OFFSET)
        .toLocalDate()
        .format(DateTimeFormatter.ISO_LOCAL_DATE)

fun checklistDayKeyForKind(
    resetKind: ChecklistResetKind,
    epochMs: Long,
    server: String = DEFAULT_CHECKLIST_SERVER,
    fallbackZoneId: ZoneId = ZoneId.systemDefault(),
): String = when (resetKind) {
    ChecklistResetKind.HOYOLAB_DAILY -> hoyolabDayKey(epochMs)
    ChecklistResetKind.SERVER_DAILY -> serverGameDayKey(epochMs, checklistServerZoneId(server, fallbackZoneId))
}

/**
 * 生成清单进度分桶键：
 * - `SERVER_DAILY` -> `"${server}:${serverDayKey}"`
 * - `HOYOLAB_DAILY` -> `"hoyolab:${server}:${hoyolabDayKey}"`（按区服隔离，重置国服不影响亚服）
 */
fun checklistBucketKey(
    resetKind: ChecklistResetKind,
    server: String = DEFAULT_CHECKLIST_SERVER,
    epochMs: Long,
    fallbackZoneId: ZoneId = ZoneId.systemDefault(),
): String {
    val srv = normalizeChecklistServer(server)
    val day = checklistDayKeyForKind(resetKind, epochMs, srv, fallbackZoneId)
    return if (resetKind == ChecklistResetKind.HOYOLAB_DAILY) {
        "hoyolab:$srv:$day"
    } else {
        "$srv:$day"
    }
}

fun resolveChecklistCheckinUrl(server: String = DEFAULT_CHECKLIST_SERVER): String =
    if (normalizeChecklistServer(server) == "cn") CHECKLIST_URL_CN else CHECKLIST_URL_GLOBAL

/** 严格校验自定义外部链接：仅放行包含有效主机名的 `http://` 与 `https://`，拒绝 `javascript:` / `file:` 等协议。 */
fun isValidChecklistExternalUrl(raw: String?): Boolean {
    val trimmed = raw?.trim().orEmpty()
    if (trimmed.isEmpty()) return false
    return runCatching {
        val uri = URI(trimmed)
        val scheme = uri.scheme?.lowercase()
        (scheme == "http" || scheme == "https") && !uri.host.isNullOrBlank()
    }.getOrDefault(false)
}

fun clampChecklistStepCount(count: Int, maxSteps: Int): Int {
    val limit = maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS)
    return if (count <= 0) 0 else count.coerceAtMost(limit)
}

fun isChecklistItemComplete(count: Int, maxSteps: Int): Boolean {
    val limit = maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS)
    return clampChecklistStepCount(count, limit) >= limit
}

fun findAutoSyncChecklistItemIds(taskEntry: String): List<String> {
    val normalized = taskEntry.trim()
    if (normalized.isEmpty()) return emptyList()
    return BUILTIN_CHECKLIST_ITEMS
        .filter { normalized in it.autoSyncTaskEntries }
        .map { it.id }
}

/** 按桶键末尾日期降序保留最新 [maxKept] 个分桶，裁剪最旧分桶。 */
internal fun <T> pruneOldChecklistBuckets(
    map: Map<String, T>,
    maxKept: Int = MAX_KEPT_BUCKETS,
): LinkedHashMap<String, T> {
    if (map.size <= maxKept) return LinkedHashMap(map)
    val keep = map.keys
        .sortedWith(compareByDescending<String> { it.substringAfterLast(':') }.thenByDescending { it })
        .take(maxKept)
        .toHashSet()
    val result = LinkedHashMap<String, T>(keep.size)
    for ((key, value) in map) {
        if (key in keep) result[key] = value
    }
    return result
}

@Serializable
data class CustomTodoItem(
    val id: String,
    val title: String,
    val cadence: String = TodoCadence.DAILY.wire,
    val completed: Boolean = false,
    val isDefaultTemplate: Boolean = false,
) {
    val todoCadence: TodoCadence get() = TodoCadence.fromWire(cadence)
}

@Serializable
data class NeighborDailyProgress(
    val neighborId: String,
    val talked: Boolean = false,
    val gifted: Boolean = false,
)

@Serializable
data class DailyTodoFile(
    val schemaVersion: Int = DAILY_TODO_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val dayKey: String = "",
    val weekKey: String = "",
    val neighborProgress: List<NeighborDailyProgress> = emptyList(),
    val items: List<CustomTodoItem> = emptyList(),
    val progressByBucket: Map<String, Map<String, Int>> = emptyMap(),
    val autoSyncedByBucket: Map<String, List<String>> = emptyMap(),
    val hiddenChecklistIds: Set<String> = emptySet(),
    val customChecklistItems: List<CustomChecklistItem> = emptyList(),
    val autoSyncTasks: Boolean = true,
)

data class DailyTodoSnapshot(
    val updatedAtMs: Long = 0L,
    val dayKey: String = "",
    val weekKey: String = "",
    val nextDailyResetAtMs: Long = 0L,
    val nextWeeklyResetAtMs: Long = 0L,
    val neighborProgress: List<NeighborDailyProgress> = emptyList(),
    val items: List<CustomTodoItem> = emptyList(),
    val progressByBucket: Map<String, Map<String, Int>> = emptyMap(),
    val autoSyncedByBucket: Map<String, List<String>> = emptyMap(),
    val hiddenChecklistIds: Set<String> = emptySet(),
    val customChecklistItems: List<CustomChecklistItem> = emptyList(),
    val autoSyncTasks: Boolean = true,
) {
    val dailyItems: List<CustomTodoItem> get() = items.filter { it.todoCadence == TodoCadence.DAILY }
    val weeklyItems: List<CustomTodoItem> get() = items.filter { it.todoCadence == TodoCadence.WEEKLY }

    val totalCheckboxes: Int
        get() = neighborProgress.size * 2 + items.size

    val completedCheckboxes: Int
        get() = neighborProgress.sumOf { (if (it.talked) 1 else 0) + (if (it.gifted) 1 else 0) } +
            items.count { it.completed }

    fun dailyCountdownMillis(nowMs: Long): Long = (nextDailyResetAtMs - nowMs).coerceAtLeast(0L)
    fun weeklyCountdownMillis(nowMs: Long): Long = (nextWeeklyResetAtMs - nowMs).coerceAtLeast(0L)

    fun checklistDailyCountdownMillis(
        nowMs: Long,
        server: String = DEFAULT_CHECKLIST_SERVER,
        fallbackZoneId: ZoneId = ZoneId.systemDefault(),
    ): Long = (nextDailyResetEpochMs(nowMs, checklistServerZoneId(server, fallbackZoneId)) - nowMs).coerceAtLeast(0L)

    fun checklistCount(
        itemId: String,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = updatedAtMs,
        fallbackZoneId: ZoneId = ZoneId.systemDefault(),
    ): Int {
        val key = checklistBucketKey(resetKind, server, nowMs, fallbackZoneId)
        return progressByBucket[key]?.get(itemId) ?: 0
    }

    fun isChecklistAutoSynced(
        itemId: String,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = updatedAtMs,
        fallbackZoneId: ZoneId = ZoneId.systemDefault(),
    ): Boolean {
        val key = checklistBucketKey(resetKind, server, nowMs, fallbackZoneId)
        return autoSyncedByBucket[key]?.contains(itemId) == true
    }

    companion object {
        val EMPTY = DailyTodoSnapshot()
    }
}

/** 计算游戏内周切键（每周一 06:00 刷新，返回该游戏周周一的 `YYYY-MM-DD`）。 */
fun serverGameWeekKey(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): String {
    val gameDate = serverGameDate(epochMs, zoneId)
    val monday = gameDate.with(TemporalAdjusters.previousOrSame(DayOfWeek.MONDAY))
    return monday.format(DateTimeFormatter.ISO_LOCAL_DATE)
}

fun nextDailyResetEpochMs(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): Long {
    val gameDate = serverGameDate(epochMs, zoneId)
    return gameDate.plusDays(1)
        .atTime(GAME_DAY_RESET_HOUR.toInt(), 0)
        .atZone(zoneId)
        .toInstant()
        .toEpochMilli()
}

fun nextWeeklyResetEpochMs(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): Long {
    val gameDate = serverGameDate(epochMs, zoneId)
    val nextMonday = gameDate.with(TemporalAdjusters.next(DayOfWeek.MONDAY))
    return nextMonday
        .atTime(GAME_DAY_RESET_HOUR.toInt(), 0)
        .atZone(zoneId)
        .toInstant()
        .toEpochMilli()
}

/**
 * #422 / #1862 每日清单与待办持久化仓库：
 * - 每日 06:00 自动重置每日事项与已入住居民对话/送礼进度；
 * - 每周一 06:00 自动重置每周事项；
 * - 同步已入住居民集合时，严格保留剩余已入住居民当天的对话/送礼勾选态；
 * - 支持 #1862 4 分类每日清单（23 项内置 + 动态已结识友邻 + 自定义项）、多步计次、
 *   HoYoLAB UTC+8 独立分桶、历史桶裁剪（最多 35 桶）及自动任务完成联动勾选。
 */
class DailyTodoStore(
    private val storageDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {
    private val lock = Any()
    private val storeFile = File(storageDir, FILE_NAME)
    private var currentDayKey: String = ""
    private var currentWeekKey: String = ""
    private val neighborProgressById = LinkedHashMap<String, NeighborDailyProgress>()
    private val items = ArrayList<CustomTodoItem>()
    private val progressByBucket = LinkedHashMap<String, LinkedHashMap<String, Int>>()
    private val autoSyncedByBucket = LinkedHashMap<String, MutableList<String>>()
    private val hiddenChecklistIds = LinkedHashSet<String>()
    private val customChecklistItems = ArrayList<CustomChecklistItem>()
    private var autoSyncTasks: Boolean = true

    private val _state = MutableStateFlow(DailyTodoSnapshot.EMPTY)
    val state: StateFlow<DailyTodoSnapshot> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "DailyTodoStore",
        fileProvider = { storeFile },
        decoder = ::decodeValidFile,
        encoder = { payload -> DailyTodoJson.encodeToString(payload) },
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

    private data class StoreBackup(
        val dayKey: String,
        val weekKey: String,
        val neighborProgress: LinkedHashMap<String, NeighborDailyProgress>,
        val items: ArrayList<CustomTodoItem>,
        val progressByBucket: LinkedHashMap<String, LinkedHashMap<String, Int>>,
        val autoSyncedByBucket: LinkedHashMap<String, MutableList<String>>,
        val hiddenChecklistIds: LinkedHashSet<String>,
        val customChecklistItems: ArrayList<CustomChecklistItem>,
        val autoSyncTasks: Boolean,
    )

    private fun backupLocked(): StoreBackup = StoreBackup(
        dayKey = currentDayKey,
        weekKey = currentWeekKey,
        neighborProgress = LinkedHashMap(neighborProgressById),
        items = ArrayList(items),
        progressByBucket = LinkedHashMap<String, LinkedHashMap<String, Int>>().apply {
            for ((bucket, entries) in progressByBucket) {
                put(bucket, LinkedHashMap(entries))
            }
        },
        autoSyncedByBucket = LinkedHashMap<String, MutableList<String>>().apply {
            for ((bucket, ids) in autoSyncedByBucket) {
                put(bucket, ArrayList(ids))
            }
        },
        hiddenChecklistIds = LinkedHashSet(hiddenChecklistIds),
        customChecklistItems = ArrayList(customChecklistItems),
        autoSyncTasks = autoSyncTasks,
    )

    private fun restoreLocked(backup: StoreBackup) {
        currentDayKey = backup.dayKey
        currentWeekKey = backup.weekKey
        neighborProgressById.clear()
        neighborProgressById.putAll(backup.neighborProgress)
        items.clear()
        items.addAll(backup.items)
        progressByBucket.clear()
        for ((bucket, entries) in backup.progressByBucket) {
            progressByBucket[bucket] = LinkedHashMap(entries)
        }
        autoSyncedByBucket.clear()
        for ((bucket, ids) in backup.autoSyncedByBucket) {
            autoSyncedByBucket[bucket] = ArrayList(ids)
        }
        hiddenChecklistIds.clear()
        hiddenChecklistIds.addAll(backup.hiddenChecklistIds)
        customChecklistItems.clear()
        customChecklistItems.addAll(backup.customChecklistItems)
        autoSyncTasks = backup.autoSyncTasks
    }

    fun snapshot(): DailyTodoSnapshot = synchronized(lock) {
        val now = clock()
        if (!isPersistBlocked) {
            val backup = backupLocked()
            if (applyResetIfNeededLocked(now)) {
                if (!persistLocked(now)) {
                    restoreLocked(backup)
                } else {
                    publishLocked(now)
                }
            }
        }
        _state.value
    }

    fun reload() {
        synchronized(lock) {
            neighborProgressById.clear()
            items.clear()
            progressByBucket.clear()
            autoSyncedByBucket.clear()
            hiddenChecklistIds.clear()
            customChecklistItems.clear()
            autoSyncTasks = true

            val now = clock()
            val parsed = guard.load(nowMs = now)
            if (parsed != null) {
                currentDayKey = parsed.dayKey
                currentWeekKey = parsed.weekKey
                for (np in parsed.neighborProgress) {
                    if (np.neighborId.isNotBlank()) {
                        neighborProgressById[np.neighborId] = np
                    }
                }
                for (item in parsed.items) {
                    if (item.id.isNotBlank() && item.title.isNotBlank()) {
                        items.add(item)
                    }
                }

                // 清理并裁剪 #1862 每日清单字段（兼容旧版 v1 JSON 缺省值）
                val cleanedProgress = LinkedHashMap<String, LinkedHashMap<String, Int>>()
                for ((bucket, entries) in parsed.progressByBucket) {
                    val cleanBucket = bucket.trim()
                    if (cleanBucket.isEmpty()) continue
                    val cleanEntries = LinkedHashMap<String, Int>()
                    for ((itemId, count) in entries) {
                        val cleanId = itemId.trim()
                        if (cleanId.isNotEmpty() && count > 0) {
                            cleanEntries[cleanId] = count.coerceIn(1, CHECKLIST_MAX_STEPS)
                        }
                    }
                    if (cleanEntries.isNotEmpty()) {
                        cleanedProgress[cleanBucket] = cleanEntries
                    }
                }
                progressByBucket.putAll(pruneOldChecklistBuckets(cleanedProgress))

                val cleanedAutoSynced = LinkedHashMap<String, MutableList<String>>()
                for ((bucket, ids) in parsed.autoSyncedByBucket) {
                    val cleanBucket = bucket.trim()
                    if (cleanBucket.isEmpty()) continue
                    val dedup = LinkedHashSet<String>()
                    for (id in ids) {
                        val cleanId = id.trim()
                        if (cleanId.isNotEmpty()) dedup.add(cleanId)
                    }
                    if (dedup.isNotEmpty()) {
                        cleanedAutoSynced[cleanBucket] = ArrayList(dedup)
                    }
                }
                autoSyncedByBucket.putAll(pruneOldChecklistBuckets(cleanedAutoSynced))

                for (id in parsed.hiddenChecklistIds) {
                    val cleanId = id.trim()
                    if (cleanId.isNotEmpty()) hiddenChecklistIds.add(cleanId)
                }

                val seenCustomIds = HashSet<String>()
                for (custom in parsed.customChecklistItems) {
                    val cleanId = custom.id.trim()
                    val cleanTitle = custom.title.trim().take(60)
                    if (cleanId.isEmpty() || cleanTitle.isEmpty() || !seenCustomIds.add(cleanId)) continue
                    customChecklistItems.add(
                        CustomChecklistItem(
                            id = cleanId,
                            category = custom.category,
                            title = cleanTitle,
                            desc = custom.desc.trim().take(100),
                            maxSteps = custom.maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS),
                            externalUrl = custom.externalUrl?.trim()?.takeIf { isValidChecklistExternalUrl(it) },
                        ),
                    )
                }

                autoSyncTasks = parsed.autoSyncTasks
            }
            if (items.isEmpty()) {
                items.addAll(defaultTemplates())
            }
            if (currentDayKey.isBlank()) currentDayKey = serverGameDayKey(now, zoneId)
            if (currentWeekKey.isBlank()) currentWeekKey = serverGameWeekKey(now, zoneId)
            val resetChanged = applyResetIfNeededLocked(now)
            if (resetChanged && !isPersistBlocked) {
                persistLocked(now)
            }
            publishLocked(now)
        }
    }

    /** 同步已入住居民集合：新增未追踪居民、移除已迁出居民，并完整保留剩余居民的今日对话/送礼勾选态。 */
    fun syncSettledNeighbors(settledIds: Set<String>) {
        synchronized(lock) {
            if (isPersistBlocked) return
            val now = clock()
            val backup = backupLocked()
            val resetChanged = applyResetIfNeededLocked(now)
            val next = LinkedHashMap<String, NeighborDailyProgress>()
            for (id in settledIds) {
                if (id.isBlank()) continue
                next[id] = neighborProgressById[id] ?: NeighborDailyProgress(neighborId = id)
            }
            if (next == neighborProgressById && !resetChanged) return
            neighborProgressById.clear()
            neighborProgressById.putAll(next)
            if (!persistLocked(now)) {
                restoreLocked(backup)
                return
            }
            publishLocked(now)
        }
    }

    fun toggleNeighborTalked(neighborId: String, talked: Boolean? = null): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        val prev = neighborProgressById[neighborId] ?: run {
            restoreLocked(backup)
            return false
        }
        val nextVal = talked ?: !prev.talked
        if (prev.talked == nextVal) {
            restoreLocked(backup)
            return false
        }
        neighborProgressById[neighborId] = prev.copy(talked = nextVal)
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun toggleNeighborGifted(neighborId: String, gifted: Boolean? = null): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        val prev = neighborProgressById[neighborId] ?: run {
            restoreLocked(backup)
            return false
        }
        val nextVal = gifted ?: !prev.gifted
        if (prev.gifted == nextVal) {
            restoreLocked(backup)
            return false
        }
        neighborProgressById[neighborId] = prev.copy(gifted = nextVal)
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun toggleTodoItem(itemId: String, completed: Boolean? = null): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0) {
            restoreLocked(backup)
            return false
        }
        val prev = items[idx]
        val nextVal = completed ?: !prev.completed
        if (prev.completed == nextVal) {
            restoreLocked(backup)
            return false
        }
        items[idx] = prev.copy(completed = nextVal)
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun addCustomItem(title: String, cadence: TodoCadence = TodoCadence.DAILY): CustomTodoItem? {
        val trimmed = title.trim()
        if (trimmed.isEmpty()) return null
        synchronized(lock) {
            if (isPersistBlocked) return null
            val now = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(now)
            val created = CustomTodoItem(
                id = "custom_${UUID.randomUUID()}",
                title = trimmed.take(48),
                cadence = cadence.wire,
                completed = false,
                isDefaultTemplate = false,
            )
            items.add(created)
            if (!persistLocked(now)) {
                restoreLocked(backup)
                return null
            }
            publishLocked(now)
            return created
        }
    }

    fun updateCustomItem(itemId: String, newTitle: String, newCadence: TodoCadence? = null): Boolean {
        val trimmed = newTitle.trim()
        if (trimmed.isEmpty()) return false
        synchronized(lock) {
            if (isPersistBlocked) return false
            val now = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(now)
            val idx = items.indexOfFirst { it.id == itemId }
            if (idx < 0) {
                restoreLocked(backup)
                return false
            }
            val prev = items[idx]
            items[idx] = prev.copy(
                title = trimmed.take(48),
                cadence = (newCadence ?: prev.todoCadence).wire,
            )
            if (!persistLocked(now)) {
                restoreLocked(backup)
                return false
            }
            publishLocked(now)
            return true
        }
    }

    fun deleteItem(itemId: String): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        val removed = items.removeIf { it.id == itemId }
        if (!removed) {
            restoreLocked(backup)
            return false
        }
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun completeAllToday(): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        var changed = false
        for ((id, np) in neighborProgressById.entries.toList()) {
            if (!np.talked || !np.gifted) {
                neighborProgressById[id] = np.copy(talked = true, gifted = true)
                changed = true
            }
        }
        for (i in items.indices) {
            if (items[i].todoCadence == TodoCadence.DAILY && !items[i].completed) {
                items[i] = items[i].copy(completed = true)
                changed = true
            }
        }
        if (!changed) {
            restoreLocked(backup)
            return false
        }
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun resetToday(): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        var changed = false
        for ((id, np) in neighborProgressById.entries.toList()) {
            if (np.talked || np.gifted) {
                neighborProgressById[id] = np.copy(talked = false, gifted = false)
                changed = true
            }
        }
        for (i in items.indices) {
            if (items[i].todoCadence == TodoCadence.DAILY && items[i].completed) {
                items[i] = items[i].copy(completed = false)
                changed = true
            }
        }
        if (!changed) {
            restoreLocked(backup)
            return false
        }
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    // ---- #1862 每日清单（4 分类 + 多步计次 + HoYoLAB 独立桶 + 自动同步 + 自定义） ----

    fun getChecklistCount(
        itemId: String,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = clock(),
    ): Int = synchronized(lock) {
        val key = checklistBucketKey(resetKind, server, nowMs, zoneId)
        progressByBucket[key]?.get(itemId) ?: 0
    }

    fun isChecklistAutoSynced(
        itemId: String,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = clock(),
    ): Boolean = synchronized(lock) {
        val key = checklistBucketKey(resetKind, server, nowMs, zoneId)
        autoSyncedByBucket[key]?.contains(itemId) == true
    }

    fun toggleChecklistItem(
        itemId: String,
        maxSteps: Int = 1,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = clock(),
    ): Boolean {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) return false
        return synchronized(lock) {
            if (isPersistBlocked) return false
            val clampedMax = maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS)
            val key = checklistBucketKey(resetKind, server, nowMs, zoneId)
            val current = progressByBucket[key]?.get(cleanId) ?: 0
            val nextRaw = if (clampedMax <= 1) {
                if (current >= 1) 0 else 1
            } else {
                if (current >= clampedMax) 0 else current + 1
            }
            val nextValue = clampChecklistStepCount(nextRaw, clampedMax)
            val persistNow = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(persistNow)
            updateChecklistCountLocked(key, cleanId, nextValue)
            if (!persistLocked(persistNow)) {
                restoreLocked(backup)
                return false
            }
            publishLocked(persistNow)
            true
        }
    }

    fun clickChecklistStep(
        itemId: String,
        stepNumber: Int,
        maxSteps: Int,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = clock(),
    ): Boolean {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) return false
        return synchronized(lock) {
            if (isPersistBlocked) return false
            val clampedMax = maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS)
            val clampedStep = stepNumber.coerceIn(1, clampedMax)
            val key = checklistBucketKey(resetKind, server, nowMs, zoneId)
            val current = progressByBucket[key]?.get(cleanId) ?: 0
            val nextValue = clampChecklistStepCount(
                if (current == clampedStep) clampedStep - 1 else clampedStep,
                clampedMax,
            )
            val persistNow = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(persistNow)
            updateChecklistCountLocked(key, cleanId, nextValue)
            if (!persistLocked(persistNow)) {
                restoreLocked(backup)
                return false
            }
            publishLocked(persistNow)
            true
        }
    }

    fun resetChecklistToday(
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = clock(),
    ): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        val serverKey = checklistBucketKey(ChecklistResetKind.SERVER_DAILY, server, nowMs, zoneId)
        val hoyolabKey = checklistBucketKey(ChecklistResetKind.HOYOLAB_DAILY, server, nowMs, zoneId)
        val persistNow = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(persistNow)
        val removedServerProg = progressByBucket.remove(serverKey) != null
        val removedHoyoProg = progressByBucket.remove(hoyolabKey) != null
        val removedServerAuto = autoSyncedByBucket.remove(serverKey) != null
        val removedHoyoAuto = autoSyncedByBucket.remove(hoyolabKey) != null
        if (!removedServerProg && !removedHoyoProg && !removedServerAuto && !removedHoyoAuto) {
            restoreLocked(backup)
            return false
        }
        if (!persistLocked(persistNow)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(persistNow)
        true
    }

    fun toggleChecklistHidden(itemId: String): Boolean {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) return false
        return synchronized(lock) {
            if (isPersistBlocked) return false
            val now = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(now)
            if (!hiddenChecklistIds.remove(cleanId)) {
                hiddenChecklistIds.add(cleanId)
            }
            if (!persistLocked(now)) {
                restoreLocked(backup)
                return false
            }
            publishLocked(now)
            true
        }
    }

    fun showAllChecklistItems(): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        if (hiddenChecklistIds.isEmpty()) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        hiddenChecklistIds.clear()
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun addCustomChecklistItem(
        title: String,
        desc: String = "",
        category: ChecklistCategory = ChecklistCategory.QUICK,
        maxSteps: Int = 1,
        externalUrl: String? = null,
    ): CustomChecklistItem? {
        val cleanTitle = title.trim().take(60)
        if (cleanTitle.isEmpty()) return null
        val cleanDesc = desc.trim().take(100)
        val cleanMaxSteps = maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS)
        val cleanUrl = externalUrl?.trim()?.takeIf { isValidChecklistExternalUrl(it) }
        return synchronized(lock) {
            if (isPersistBlocked) return null
            val now = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(now)
            val created = CustomChecklistItem(
                id = "custom:${UUID.randomUUID()}",
                category = category,
                title = cleanTitle,
                desc = cleanDesc,
                maxSteps = cleanMaxSteps,
                externalUrl = cleanUrl,
            )
            customChecklistItems.add(created)
            if (!persistLocked(now)) {
                restoreLocked(backup)
                return null
            }
            publishLocked(now)
            created
        }
    }

    fun removeCustomChecklistItem(itemId: String): Boolean {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) return false
        return synchronized(lock) {
            if (isPersistBlocked) return false
            val now = clock()
            val backup = backupLocked()
            applyResetIfNeededLocked(now)

            var changed = customChecklistItems.removeIf { it.id == cleanId }
            if (hiddenChecklistIds.remove(cleanId)) {
                changed = true
            }

            val emptyProgressBuckets = ArrayList<String>()
            for ((bucket, entries) in progressByBucket) {
                if (entries.remove(cleanId) != null) {
                    changed = true
                    if (entries.isEmpty()) emptyProgressBuckets.add(bucket)
                }
            }
            for (bucket in emptyProgressBuckets) {
                progressByBucket.remove(bucket)
            }

            val emptyAutoBuckets = ArrayList<String>()
            for ((bucket, ids) in autoSyncedByBucket) {
                if (ids.remove(cleanId)) {
                    changed = true
                    if (ids.isEmpty()) emptyAutoBuckets.add(bucket)
                }
            }
            for (bucket in emptyAutoBuckets) {
                autoSyncedByBucket.remove(bucket)
            }

            if (!changed) {
                restoreLocked(backup)
                return false
            }
            if (!persistLocked(now)) {
                restoreLocked(backup)
                return false
            }
            publishLocked(now)
            true
        }
    }

    fun setAutoSyncTasks(enabled: Boolean): Boolean = synchronized(lock) {
        if (isPersistBlocked) return false
        if (autoSyncTasks == enabled) return false
        val now = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(now)
        autoSyncTasks = enabled
        if (!persistLocked(now)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(now)
        true
    }

    fun syncTaskCompletion(
        taskEntry: String,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long = clock(),
    ): Boolean = synchronized(lock) {
        if (isPersistBlocked || !autoSyncTasks) return false
        val matchedIds = findAutoSyncChecklistItemIds(taskEntry)
        if (matchedIds.isEmpty()) return false

        val persistNow = clock()
        val backup = backupLocked()
        applyResetIfNeededLocked(persistNow)

        var changed = false
        for (id in matchedIds) {
            val def = BUILTIN_CHECKLIST_BY_ID[id] ?: continue
            val key = checklistBucketKey(def.resetKind, server, nowMs, zoneId)
            val bucket = progressByBucket.getOrPut(key) { LinkedHashMap() }
            if (bucket[id] != def.maxSteps) {
                bucket[id] = def.maxSteps
                changed = true
            }
            val synced = autoSyncedByBucket.getOrPut(key) { ArrayList() }
            if (id !in synced) {
                synced.add(id)
                changed = true
            }
        }
        if (!changed) {
            restoreLocked(backup)
            return false
        }

        pruneBucketsInPlaceLocked()
        if (!persistLocked(persistNow)) {
            restoreLocked(backup)
            return false
        }
        publishLocked(persistNow)
        true
    }

    private fun updateChecklistCountLocked(bucketKey: String, itemId: String, nextValue: Int) {
        if (nextValue <= 0) {
            progressByBucket[bucketKey]?.let { entries ->
                entries.remove(itemId)
                if (entries.isEmpty()) progressByBucket.remove(bucketKey)
            }
            // 手动归零后清除同桶自动同步徽标，避免 UI 误显示「任务同步」
            autoSyncedByBucket[bucketKey]?.let { synced ->
                synced.remove(itemId)
                if (synced.isEmpty()) autoSyncedByBucket.remove(bucketKey)
            }
        } else {
            val bucket = progressByBucket.getOrPut(bucketKey) { LinkedHashMap() }
            bucket[itemId] = nextValue.coerceIn(1, CHECKLIST_MAX_STEPS)
        }
        pruneBucketsInPlaceLocked()
    }

    private fun pruneBucketsInPlaceLocked() {
        if (progressByBucket.size > MAX_KEPT_BUCKETS) {
            val kept = pruneOldChecklistBuckets(progressByBucket)
            progressByBucket.clear()
            progressByBucket.putAll(kept)
        }
        if (autoSyncedByBucket.size > MAX_KEPT_BUCKETS) {
            val kept = pruneOldChecklistBuckets(autoSyncedByBucket)
            autoSyncedByBucket.clear()
            autoSyncedByBucket.putAll(kept)
        }
    }

    private fun applyResetIfNeededLocked(nowMs: Long): Boolean {
        val targetDay = serverGameDayKey(nowMs, zoneId)
        val targetWeek = serverGameWeekKey(nowMs, zoneId)
        var changed = false

        if (currentDayKey.isNotBlank() && targetDay > currentDayKey) {
            for ((id, np) in neighborProgressById.entries.toList()) {
                neighborProgressById[id] = np.copy(talked = false, gifted = false)
            }
            for (i in items.indices) {
                if (items[i].todoCadence == TodoCadence.DAILY) {
                    items[i] = items[i].copy(completed = false)
                }
            }
            currentDayKey = targetDay
            changed = true
        } else if (currentDayKey.isBlank()) {
            currentDayKey = targetDay
            changed = true
        }

        if (currentWeekKey.isNotBlank() && targetWeek > currentWeekKey) {
            for (i in items.indices) {
                if (items[i].todoCadence == TodoCadence.WEEKLY) {
                    items[i] = items[i].copy(completed = false)
                }
            }
            currentWeekKey = targetWeek
            changed = true
        } else if (currentWeekKey.isBlank()) {
            currentWeekKey = targetWeek
            changed = true
        }

        return changed
    }

    private fun immutableProgressSnapshotLocked(): Map<String, Map<String, Int>> =
        progressByBucket.entries.associate { (bucket, entries) -> bucket to LinkedHashMap(entries) }

    private fun immutableAutoSyncedSnapshotLocked(): Map<String, List<String>> =
        autoSyncedByBucket.entries.associate { (bucket, ids) -> bucket to ids.toList() }

    private fun publishLocked(nowMs: Long) {
        _state.value = DailyTodoSnapshot(
            updatedAtMs = nowMs,
            dayKey = currentDayKey,
            weekKey = currentWeekKey,
            nextDailyResetAtMs = nextDailyResetEpochMs(nowMs, zoneId),
            nextWeeklyResetAtMs = nextWeeklyResetEpochMs(nowMs, zoneId),
            neighborProgress = neighborProgressById.values.toList(),
            items = items.toList(),
            progressByBucket = immutableProgressSnapshotLocked(),
            autoSyncedByBucket = immutableAutoSyncedSnapshotLocked(),
            hiddenChecklistIds = LinkedHashSet(hiddenChecklistIds),
            customChecklistItems = customChecklistItems.toList(),
            autoSyncTasks = autoSyncTasks,
        )
    }

    private fun decodeValidFile(raw: String): DailyTodoFile {
        val parsed = DailyTodoJson.decodeFromString<DailyTodoFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid daily todo schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun persistLocked(nowMs: Long): Boolean = guard.save(
        value = DailyTodoFile(
            schemaVersion = DAILY_TODO_SCHEMA_VERSION,
            updatedAtMs = nowMs,
            dayKey = currentDayKey,
            weekKey = currentWeekKey,
            neighborProgress = neighborProgressById.values.toList(),
            items = items.toList(),
            progressByBucket = immutableProgressSnapshotLocked(),
            autoSyncedByBucket = immutableAutoSyncedSnapshotLocked(),
            hiddenChecklistIds = LinkedHashSet(hiddenChecklistIds),
            customChecklistItems = customChecklistItems.toList(),
            autoSyncTasks = autoSyncTasks,
        ),
        nowMs = nowMs,
    )

    companion object {
        const val FILE_NAME = "daily_todo.json"

        fun defaultTemplates(): List<CustomTodoItem> = listOf(
            CustomTodoItem("tpl_daily_mail", "领取每日邮件与活动奖励", TodoCadence.DAILY.wire, false, true),
            CustomTodoItem("tpl_daily_footprints", "领取每日足迹与委托", TodoCadence.DAILY.wire, false, true),
            CustomTodoItem("tpl_daily_glenn_sell", "格连杂货铺出售今日鱼获", TodoCadence.DAILY.wire, false, true),
            CustomTodoItem("tpl_weekly_bazaar", "完成本周集市与图鉴汇总", TodoCadence.WEEKLY.wire, false, true),
        )
    }
}

object DailyTodoBus {
    private val lock = Any()
    private var store: DailyTodoStore? = null
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var zoneProvider: ZoneId = ZoneId.systemDefault()

    private val _state = MutableStateFlow(DailyTodoSnapshot.EMPTY)
    val state: StateFlow<DailyTodoSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): DailyTodoStore {
        val created = DailyTodoStore(
            storageDir = storageDir,
            clock = clock,
            zoneId = zoneId,
        )
        synchronized(lock) {
            clockProvider = clock
            zoneProvider = zoneId
            store = created
            _state.value = created.state.value
        }
        return created
    }

    fun switchStorageDir(storageDir: File): DailyTodoStore = synchronized(lock) {
        val current = store
        if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
            return@synchronized current
        }
        val created = DailyTodoStore(
            storageDir = storageDir,
            clock = clockProvider,
            zoneId = zoneProvider,
        )
        store = created
        _state.value = created.state.value
        created
    }

    fun syncSettledNeighbors(settledIds: Set<String>) {
        synchronized(lock) {
            val active = store ?: return
            active.syncSettledNeighbors(settledIds)
            _state.value = active.state.value
        }
    }

    fun toggleNeighborTalked(neighborId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.toggleNeighborTalked(neighborId)
        if (ok) _state.value = active.state.value
        ok
    }

    fun toggleNeighborGifted(neighborId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.toggleNeighborGifted(neighborId)
        if (ok) _state.value = active.state.value
        ok
    }

    fun toggleTodoItem(itemId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.toggleTodoItem(itemId)
        if (ok) _state.value = active.state.value
        ok
    }

    fun addCustomItem(title: String, cadence: TodoCadence): Boolean = synchronized(lock) {
        val active = store ?: return false
        val created = active.addCustomItem(title, cadence) != null
        if (created) _state.value = active.state.value
        created
    }

    fun deleteItem(itemId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.deleteItem(itemId)
        if (ok) _state.value = active.state.value
        ok
    }

    fun completeAllToday(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.completeAllToday()
        if (ok) _state.value = active.state.value
        ok
    }

    fun resetToday(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.resetToday()
        if (ok) _state.value = active.state.value
        ok
    }

    fun toggleChecklistItem(
        itemId: String,
        maxSteps: Int = 1,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long? = null,
    ): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = if (nowMs != null) {
            active.toggleChecklistItem(itemId, maxSteps, resetKind, server, nowMs)
        } else {
            active.toggleChecklistItem(itemId, maxSteps, resetKind, server)
        }
        if (ok) _state.value = active.state.value
        ok
    }

    fun clickChecklistStep(
        itemId: String,
        stepNumber: Int,
        maxSteps: Int,
        resetKind: ChecklistResetKind = ChecklistResetKind.SERVER_DAILY,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long? = null,
    ): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = if (nowMs != null) {
            active.clickChecklistStep(itemId, stepNumber, maxSteps, resetKind, server, nowMs)
        } else {
            active.clickChecklistStep(itemId, stepNumber, maxSteps, resetKind, server)
        }
        if (ok) _state.value = active.state.value
        ok
    }

    fun resetChecklistToday(
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long? = null,
    ): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = if (nowMs != null) {
            active.resetChecklistToday(server, nowMs)
        } else {
            active.resetChecklistToday(server)
        }
        if (ok) _state.value = active.state.value
        ok
    }

    fun toggleChecklistHidden(itemId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.toggleChecklistHidden(itemId)
        if (ok) _state.value = active.state.value
        ok
    }

    fun showAllChecklistItems(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.showAllChecklistItems()
        if (ok) _state.value = active.state.value
        ok
    }

    fun addCustomChecklistItem(
        title: String,
        desc: String = "",
        category: ChecklistCategory = ChecklistCategory.QUICK,
        maxSteps: Int = 1,
        externalUrl: String? = null,
    ): CustomChecklistItem? = synchronized(lock) {
        val active = store ?: return null
        val created = active.addCustomChecklistItem(title, desc, category, maxSteps, externalUrl)
        if (created != null) _state.value = active.state.value
        created
    }

    fun removeCustomChecklistItem(itemId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.removeCustomChecklistItem(itemId)
        if (ok) _state.value = active.state.value
        ok
    }

    fun setAutoSyncTasks(enabled: Boolean): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.setAutoSyncTasks(enabled)
        if (ok) _state.value = active.state.value
        ok
    }

    fun syncTaskCompletion(
        taskEntry: String,
        server: String = DEFAULT_CHECKLIST_SERVER,
        nowMs: Long? = null,
    ): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = if (nowMs != null) {
            active.syncTaskCompletion(taskEntry, server, nowMs)
        } else {
            active.syncTaskCompletion(taskEntry, server)
        }
        if (ok) _state.value = active.state.value
        ok
    }

    fun refreshClock() {
        synchronized(lock) {
            val active = store ?: return
            _state.value = active.snapshot()
        }
    }

    fun reload() {
        synchronized(lock) {
            val active = store ?: return
            active.reload()
            _state.value = active.state.value
        }
    }

    fun currentStore(): DailyTodoStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            _state.value = DailyTodoSnapshot.EMPTY
        }
    }
}
