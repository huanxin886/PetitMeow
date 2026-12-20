package com.aliothmoon.maafw.stats

import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.time.DayOfWeek
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.time.temporal.TemporalAdjusters
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber

const val DAILY_TODO_SCHEMA_VERSION = 1

val DailyTodoJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
    prettyPrint = true
}

enum class TodoCadence(val wire: String) {
    DAILY("daily"),
    WEEKLY("weekly");

    companion object {
        fun fromWire(raw: String?): TodoCadence =
            if (raw?.trim()?.lowercase() == "weekly") WEEKLY else DAILY
    }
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
)

data class DailyTodoSnapshot(
    val updatedAtMs: Long = 0L,
    val dayKey: String = "",
    val weekKey: String = "",
    val nextDailyResetAtMs: Long = 0L,
    val nextWeeklyResetAtMs: Long = 0L,
    val neighborProgress: List<NeighborDailyProgress> = emptyList(),
    val items: List<CustomTodoItem> = emptyList(),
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

    companion object {
        val EMPTY = DailyTodoSnapshot()
    }
}

/** 计算游戏内周切键（每周一 06:00 刷新，返回该游戏周周一的 `YYYY-MM-DD`）。 */
fun serverGameWeekKey(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): String {
    val gameDate = Instant.ofEpochMilli(epochMs)
        .atZone(zoneId)
        .minusHours(GAME_DAY_RESET_HOUR)
        .toLocalDate()
    val monday = gameDate.with(TemporalAdjusters.previousOrSame(DayOfWeek.MONDAY))
    return monday.format(DateTimeFormatter.ISO_LOCAL_DATE)
}

fun nextDailyResetEpochMs(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): Long {
    val gameDate = Instant.ofEpochMilli(epochMs)
        .atZone(zoneId)
        .minusHours(GAME_DAY_RESET_HOUR)
        .toLocalDate()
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
    val gameDate = Instant.ofEpochMilli(epochMs)
        .atZone(zoneId)
        .minusHours(GAME_DAY_RESET_HOUR)
        .toLocalDate()
    val nextMonday = gameDate.with(TemporalAdjusters.next(DayOfWeek.MONDAY))
    return nextMonday
        .atTime(GAME_DAY_RESET_HOUR.toInt(), 0)
        .atZone(zoneId)
        .toInstant()
        .toEpochMilli()
}

/**
 * #422 每日/每周待办清单持久化仓库：
 * - 每日 06:00 自动重置每日事项与已入住居民对话/送礼进度；
 * - 每周一 06:00 自动重置每周事项；
 * - 同步已入住居民集合时，严格保留剩余已入住居民当天的对话/送礼勾选态；
 * - 支持一键全部完成、重置今日、默认模板与自定义待办增删改。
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

    private val _state = MutableStateFlow(DailyTodoSnapshot.EMPTY)
    val state: StateFlow<DailyTodoSnapshot> = _state.asStateFlow()

    init {
        reload()
    }

    fun snapshot(): DailyTodoSnapshot = synchronized(lock) {
        val now = clock()
        if (applyResetIfNeededLocked(now)) {
            persistLocked(now)
            publishLocked(now)
        }
        _state.value
    }

    fun reload() {
        synchronized(lock) {
            neighborProgressById.clear()
            items.clear()
            val now = clock()
            val bakFile = File(storageDir, "$FILE_NAME.bak")
            val parsed = readFileOrNull(storeFile) ?: readFileOrNull(bakFile)
            if (parsed != null && parsed.schemaVersion > 0) {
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
            }
            if (items.isEmpty()) {
                items.addAll(defaultTemplates())
            }
            if (currentDayKey.isBlank()) currentDayKey = serverGameDayKey(now, zoneId)
            if (currentWeekKey.isBlank()) currentWeekKey = serverGameWeekKey(now, zoneId)
            val resetChanged = applyResetIfNeededLocked(now)
            if (resetChanged) {
                persistLocked(now)
            }
            publishLocked(now)
        }
    }

    /** 同步已入住居民集合：新增未追踪居民、移除已迁出居民，并完整保留剩余居民的今日对话/送礼勾选态。 */
    fun syncSettledNeighbors(settledIds: Set<String>) {
        synchronized(lock) {
            val now = clock()
            applyResetIfNeededLocked(now)
            val next = LinkedHashMap<String, NeighborDailyProgress>()
            for (id in settledIds) {
                if (id.isBlank()) continue
                next[id] = neighborProgressById[id] ?: NeighborDailyProgress(neighborId = id)
            }
            if (next == neighborProgressById) return
            neighborProgressById.clear()
            neighborProgressById.putAll(next)
            persistLocked(now)
            publishLocked(now)
        }
    }

    fun toggleNeighborTalked(neighborId: String, talked: Boolean? = null): Boolean = synchronized(lock) {
        val now = clock()
        applyResetIfNeededLocked(now)
        val prev = neighborProgressById[neighborId] ?: return false
        val nextVal = talked ?: !prev.talked
        if (prev.talked == nextVal) return false
        neighborProgressById[neighborId] = prev.copy(talked = nextVal)
        persistLocked(now)
        publishLocked(now)
        true
    }

    fun toggleNeighborGifted(neighborId: String, gifted: Boolean? = null): Boolean = synchronized(lock) {
        val now = clock()
        applyResetIfNeededLocked(now)
        val prev = neighborProgressById[neighborId] ?: return false
        val nextVal = gifted ?: !prev.gifted
        if (prev.gifted == nextVal) return false
        neighborProgressById[neighborId] = prev.copy(gifted = nextVal)
        persistLocked(now)
        publishLocked(now)
        true
    }

    fun toggleTodoItem(itemId: String, completed: Boolean? = null): Boolean = synchronized(lock) {
        val now = clock()
        applyResetIfNeededLocked(now)
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0) return false
        val prev = items[idx]
        val nextVal = completed ?: !prev.completed
        if (prev.completed == nextVal) return false
        items[idx] = prev.copy(completed = nextVal)
        persistLocked(now)
        publishLocked(now)
        true
    }

    fun addCustomItem(title: String, cadence: TodoCadence = TodoCadence.DAILY): CustomTodoItem? {
        val trimmed = title.trim()
        if (trimmed.isEmpty()) return null
        synchronized(lock) {
            val now = clock()
            applyResetIfNeededLocked(now)
            val created = CustomTodoItem(
                id = "custom_${java.util.UUID.randomUUID()}",
                title = trimmed.take(48),
                cadence = cadence.wire,
                completed = false,
                isDefaultTemplate = false,
            )
            items.add(created)
            persistLocked(now)
            publishLocked(now)
            return created
        }
    }

    fun updateCustomItem(itemId: String, newTitle: String, newCadence: TodoCadence? = null): Boolean {
        val trimmed = newTitle.trim()
        if (trimmed.isEmpty()) return false
        synchronized(lock) {
            val now = clock()
            applyResetIfNeededLocked(now)
            val idx = items.indexOfFirst { it.id == itemId }
            if (idx < 0) return false
            val prev = items[idx]
            items[idx] = prev.copy(
                title = trimmed.take(48),
                cadence = (newCadence ?: prev.todoCadence).wire,
            )
            persistLocked(now)
            publishLocked(now)
            return true
        }
    }

    fun deleteItem(itemId: String): Boolean = synchronized(lock) {
        val now = clock()
        applyResetIfNeededLocked(now)
        val removed = items.removeIf { it.id == itemId }
        if (removed) {
            persistLocked(now)
            publishLocked(now)
        }
        removed
    }

    fun completeAllToday(): Boolean = synchronized(lock) {
        val now = clock()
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
        if (changed) {
            persistLocked(now)
            publishLocked(now)
        }
        changed
    }

    fun resetToday(): Boolean = synchronized(lock) {
        val now = clock()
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
        if (changed) {
            persistLocked(now)
            publishLocked(now)
        }
        changed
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

    private fun publishLocked(nowMs: Long) {
        _state.value = DailyTodoSnapshot(
            updatedAtMs = nowMs,
            dayKey = currentDayKey,
            weekKey = currentWeekKey,
            nextDailyResetAtMs = nextDailyResetEpochMs(nowMs, zoneId),
            nextWeeklyResetAtMs = nextWeeklyResetEpochMs(nowMs, zoneId),
            neighborProgress = neighborProgressById.values.toList(),
            items = items.toList(),
        )
    }

    private fun readFileOrNull(file: File): DailyTodoFile? {
        if (!file.isFile) return null
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            if (raw.isBlank()) null else DailyTodoJson.decodeFromString<DailyTodoFile>(raw)
        }.onFailure { err ->
            Timber.w(err, "Failed to read daily todo file %s", file.absolutePath)
        }.getOrNull()
    }

    private fun persistLocked(nowMs: Long): Boolean {
        return runCatching {
            if (!storageDir.exists()) storageDir.mkdirs()
            val payload = DailyTodoFile(
                schemaVersion = DAILY_TODO_SCHEMA_VERSION,
                updatedAtMs = nowMs,
                dayKey = currentDayKey,
                weekKey = currentWeekKey,
                neighborProgress = neighborProgressById.values.toList(),
                items = items.toList(),
            )
            val content = DailyTodoJson.encodeToString(payload)
            val tmpFile = File(storageDir, "$FILE_NAME.tmp")
            val bakFile = File(storageDir, "$FILE_NAME.bak")
            if (storeFile.isFile) {
                runCatching { storeFile.copyTo(bakFile, overwrite = true) }
            }
            tmpFile.writeText(content, Charsets.UTF_8)
            try {
                Files.move(
                    tmpFile.toPath(),
                    storeFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(
                    tmpFile.toPath(),
                    storeFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                )
            }
            bakFile.delete()
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to persist daily todo file")
        }.getOrDefault(false)
    }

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

    fun refreshClock() {
        synchronized(lock) {
            val active = store ?: return
            _state.value = active.snapshot()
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
