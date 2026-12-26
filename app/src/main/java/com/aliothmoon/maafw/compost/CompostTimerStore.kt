package com.aliothmoon.maafw.compost

import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber
import java.io.File

/**
 * 配肥箱多槽位倒计时原子持久化仓库。
 *
 * - 基于 [GuardedJsonStore]（底层走 [io.github.huanxin886.petitmeow.core.storage.AtomicFileStore]）写入
 *   `<storageDir>/compost_timers.json`，严格执行 `tmp -> fsync -> .bak -> atomic move`；
 * - 主文件损坏自动从 `.bak` 恢复；主备双损坏改名 `.corrupt.<ts>` 隔离留证并置位 [isPersistBlocked] 实行 Fail-Closed；
 * - 任何写盘失败严格回滚内存并递增 [persistFailureCount]，绝不静默丢弃或发布未落盘状态；
 * - 支持多槽位并发计时、tombstone 墓碑防延迟重放以及到期一次性认领（[claimDueSlots]）。
 */
class CompostTimerStore(
    private val storageDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    deferInitialLoad: Boolean = false,
) {
    private val lock = Any()
    private val storageFile = File(storageDir, FILE_NAME)
    private val recordsById = LinkedHashMap<String, CompostSlotRecord>()
    private var reminderMuted: Boolean = false

    @Volatile
    private var loadedFromDisk: Boolean = false
    val isLoaded: Boolean get() = loadedFromDisk

    @Volatile
    private var _persistFailureCount: Int = 0
    val persistFailureCount: Int get() = _persistFailureCount

    private val _state = MutableStateFlow(CompostTimerSnapshot.EMPTY)
    val state: StateFlow<CompostTimerSnapshot> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "CompostTimerStore",
        fileProvider = { storageFile },
        decoder = ::decodeValidFile,
        encoder = { payload -> CompostTimerJson.encodeToString(CompostTimersFile.serializer(), payload) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    init {
        if (!deferInitialLoad) {
            reload()
        }
    }

    fun snapshot(): CompostTimerSnapshot = synchronized(lock) { _state.value }

    /** 仅在尚未从磁盘加载过时执行一次重载（供 Compose 页面在 `Dispatchers.IO` 异步首载）。 */
    fun ensureLoaded() {
        if (loadedFromDisk) return
        synchronized(lock) {
            if (!loadedFromDisk) {
                reloadLocked()
            }
        }
    }

    fun reload() {
        synchronized(lock) {
            reloadLocked()
        }
    }

    private fun reloadLocked() {
        recordsById.clear()
        reminderMuted = false
        val parsed = guard.load(nowMs = clock())
        if (parsed != null) {
            reminderMuted = parsed.reminderMuted
            for (rec in parsed.slots) {
                if (!rec.isStructurallyValid()) continue
                recordsById[rec.id] = rec
            }
            enforceSingleActivePerSlotLocked()
        }
        loadedFromDisk = true
        publishLocked()
    }

    /** 延迟首载场景下，若异步首载尚未完成即触发写操作，先补读磁盘避免以空态覆写已有记录。 */
    private fun ensureLoadedLocked() {
        if (!loadedFromDisk) {
            reloadLocked()
        }
    }

    /**
     * 在指定槽位开始新一轮配肥倒计时。
     *
     * @param slotIndex 槽位序号（1..6）
     * @param bags 配肥份数（默认走官方档位耗时，若提供 [durationMinutesOverride] 则按自定义分钟计算）
     * @param label 可选自定义备注
     * @param durationMinutesOverride 可选自定义时长（分钟）；为空时按官方公式 `max(10, bags) * 16` 推算
     * @param reminderEnabled 该槽位是否参与到期提醒
     * @return 成功落盘返回新记录；参数不合法或持久化失败返回 null
     */
    fun startSlotBatch(
        slotIndex: Int,
        bags: Int,
        label: String = "",
        durationMinutesOverride: Int? = null,
        reminderEnabled: Boolean = true,
        nowMs: Long = clock(),
    ): CompostSlotRecord? = synchronized(lock) {
        if (!CompostTimerSpec.isValidSlotIndex(slotIndex)) return@synchronized null
        if (bags <= 0 || bags > 999) return@synchronized null
        val durationMinutes = durationMinutesOverride ?: run {
            if (!CompostTimerSpec.isOfficialBagTier(bags)) return@synchronized null
            CompostTimerSpec.expectedDurationMinutes(bags)
        }
        if (durationMinutes !in CompostTimerSpec.MIN_CUSTOM_MINUTES..CompostTimerSpec.MAX_CUSTOM_MINUTES) {
            return@synchronized null
        }
        if (nowMs <= 0L) return@synchronized null

        val dueAtMs = nowMs + durationMinutes.toLong() * 60_000L
        val record = CompostSlotRecord(
            id = CompostTimerSpec.newTimerId(),
            slotIndex = slotIndex,
            label = CompostTimerSpec.sanitizeLabel(label),
            bags = bags,
            durationMinutes = durationMinutes,
            startedAtMs = nowMs,
            dueAtMs = dueAtMs,
            reminderEnabled = reminderEnabled,
            notified = false,
            cleared = false,
        )
        if (!record.isStructurallyValid()) return@synchronized null

        ensureLoadedLocked()
        val prevSnapshot = LinkedHashMap(recordsById)
        markActiveSlotsClearedLocked(slotIndex)
        recordsById[record.id] = record
        pruneTombstonesLocked()

        if (!persistLocked(nowMs)) {
            restoreLocked(prevSnapshot, reminderMuted)
            _persistFailureCount += 1
            return@synchronized null
        }
        publishLocked(nowMs)
        record
    }

    /**
     * 消费上游自动识别发出的配肥开工事件（语义对齐 #1545 `fertilizer.rs::start`）：
     * - 严格校验 32 位 hex ID、官方档位与公式耗时、30 秒时钟窗；
     * - 已有同 ID 墓碑或更新批次正在运行时拒绝回退覆盖。
     */
    fun startOfficialBatchFromEvent(
        event: CompostBatchStartEvent,
        nowMs: Long = clock(),
    ): Boolean = synchronized(lock) {
        if (!CompostTimerSpec.isValidTimerId(event.id)) return@synchronized false
        if (!CompostTimerSpec.isValidSlotIndex(event.slotIndex)) return@synchronized false
        if (!CompostTimerSpec.isValidOfficialBatch(event.bags, event.minutes)) return@synchronized false
        val minAllowed = nowMs - CompostTimerSpec.EVENT_CLOCK_PAST_WINDOW_MS
        val maxAllowed = nowMs + CompostTimerSpec.EVENT_CLOCK_FUTURE_WINDOW_MS
        if (event.startedAtMs !in minAllowed..maxAllowed) return@synchronized false

        // 幂等与墓碑防护：统一小写化 ID，同 ID 已存在（无论活跃还是已取消）直接忽略
        ensureLoadedLocked()
        val normalizedId = event.id.lowercase()
        if (recordsById.containsKey(normalizedId)) return@synchronized false
        // 同槽位已存在更晚开始或同时开始的记录（含已取消的更新记录）时，不接受乱序旧事件
        val latestInSlot = recordsById.values
            .filter { it.slotIndex == event.slotIndex }
            .maxByOrNull { it.startedAtMs }
        if (latestInSlot != null && event.startedAtMs <= latestInSlot.startedAtMs) {
            return@synchronized false
        }

        val record = CompostSlotRecord(
            id = normalizedId,
            slotIndex = event.slotIndex,
            label = "",
            bags = event.bags,
            durationMinutes = event.minutes,
            startedAtMs = event.startedAtMs,
            dueAtMs = event.startedAtMs + event.minutes.toLong() * 60_000L,
            reminderEnabled = true,
            notified = false,
            cleared = false,
        )
        if (!record.isStructurallyValid()) return@synchronized false

        val prevSnapshot = LinkedHashMap(recordsById)
        markActiveSlotsClearedLocked(event.slotIndex)
        recordsById[record.id] = record
        pruneTombstonesLocked()

        if (!persistLocked(nowMs)) {
            restoreLocked(prevSnapshot, reminderMuted)
            _persistFailureCount += 1
            return@synchronized false
        }
        publishLocked(nowMs)
        true
    }

    /** 取消或清空指定 ID 的活跃槽位（保留墓碑以防延迟重放）。 */
    fun clearSlot(id: String, nowMs: Long = clock()): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val current = recordsById[id] ?: return@synchronized false
        if (current.cleared) return@synchronized false
        val prevSnapshot = LinkedHashMap(recordsById)
        recordsById[id] = current.copy(cleared = true)
        pruneTombstonesLocked()
        if (!persistLocked(nowMs)) {
            restoreLocked(prevSnapshot, reminderMuted)
            _persistFailureCount += 1
            return@synchronized false
        }
        publishLocked(nowMs)
        true
    }

    /** 一键清空全部已到期（[CompostSlotStatus.READY]）槽位。 */
    fun clearAllReady(nowMs: Long = clock()): Int = synchronized(lock) {
        ensureLoadedLocked()
        val readyIds = recordsById.values
            .filter { !it.cleared && it.statusAt(nowMs) == CompostSlotStatus.READY }
            .map { it.id }
        if (readyIds.isEmpty()) return@synchronized 0

        val prevSnapshot = LinkedHashMap(recordsById)
        for (id in readyIds) {
            val rec = recordsById[id] ?: continue
            recordsById[id] = rec.copy(cleared = true)
        }
        pruneTombstonesLocked()
        if (!persistLocked(nowMs)) {
            restoreLocked(prevSnapshot, reminderMuted)
            _persistFailureCount += 1
            return@synchronized 0
        }
        publishLocked(nowMs)
        readyIds.size
    }

    /**
     * 原子认领所有已到期但尚未处理的槽位（对齐 #1545 `claim` 语义）：
     * - 无论全局静音与否，均先原子标记 `notified = true` 落盘，避免取消静音或重启后重复轰炸；
     * - 仅返回允许通知（`!reminderMuted && slot.reminderEnabled`）的槽位列表供外层派发系统提醒。
     */
    fun claimDueSlots(nowMs: Long = clock()): List<CompostSlotRecord> = synchronized(lock) {
        if (!loadedFromDisk) return@synchronized emptyList()
        val due = recordsById.values
            .filter { !it.cleared && !it.notified && it.dueAtMs <= nowMs }
            .sortedBy { it.dueAtMs }
        if (due.isEmpty()) return@synchronized emptyList()

        val prevSnapshot = LinkedHashMap(recordsById)
        val claimed = ArrayList<CompostSlotRecord>(due.size)
        for (rec in due) {
            val updated = rec.copy(notified = true)
            recordsById[rec.id] = updated
            claimed.add(updated)
        }
        if (!persistLocked(nowMs)) {
            restoreLocked(prevSnapshot, reminderMuted)
            _persistFailureCount += 1
            return@synchronized emptyList()
        }
        publishLocked(nowMs)
        if (reminderMuted) {
            emptyList()
        } else {
            claimed.filter { it.reminderEnabled }
        }
    }

    fun setReminderMuted(muted: Boolean, nowMs: Long = clock()): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        if (reminderMuted == muted) return@synchronized true
        val prevMuted = reminderMuted
        reminderMuted = muted
        if (!persistLocked(nowMs)) {
            reminderMuted = prevMuted
            _persistFailureCount += 1
            return@synchronized false
        }
        publishLocked(nowMs)
        true
    }

    fun setSlotReminderEnabled(id: String, enabled: Boolean, nowMs: Long = clock()): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val current = recordsById[id] ?: return@synchronized false
        if (current.cleared || current.reminderEnabled == enabled) return@synchronized true
        val prevSnapshot = LinkedHashMap(recordsById)
        recordsById[id] = current.copy(reminderEnabled = enabled)
        if (!persistLocked(nowMs)) {
            restoreLocked(prevSnapshot, reminderMuted)
            _persistFailureCount += 1
            return@synchronized false
        }
        publishLocked(nowMs)
        true
    }

    /** 显式清空全部记录并解除双损坏写保护（仅在用户确认重置后调用）。 */
    fun clearAndUnblock(nowMs: Long = clock()): Boolean = synchronized(lock) {
        val prevSnapshot = LinkedHashMap(recordsById)
        val prevMuted = reminderMuted
        recordsById.clear()
        val ok = guard.clearAndUnblock(buildFilePayloadLocked(nowMs), nowMs = nowMs)
        if (!ok) {
            restoreLocked(prevSnapshot, prevMuted)
            _persistFailureCount += 1
            return@synchronized false
        }
        loadedFromDisk = true
        publishLocked(nowMs)
        true
    }

    private fun markActiveSlotsClearedLocked(slotIndex: Int) {
        val ids = recordsById.values
            .filter { !it.cleared && it.slotIndex == slotIndex }
            .map { it.id }
        for (id in ids) {
            val rec = recordsById[id] ?: continue
            recordsById[id] = rec.copy(cleared = true)
        }
    }

    private fun enforceSingleActivePerSlotLocked() {
        val latestActiveBySlot = LinkedHashMap<Int, CompostSlotRecord>()
        for (rec in recordsById.values) {
            if (rec.cleared) continue
            val existing = latestActiveBySlot[rec.slotIndex]
            if (existing == null || rec.startedAtMs >= existing.startedAtMs) {
                if (existing != null) {
                    recordsById[existing.id] = existing.copy(cleared = true)
                }
                latestActiveBySlot[rec.slotIndex] = rec
            } else {
                recordsById[rec.id] = rec.copy(cleared = true)
            }
        }
    }

    private fun pruneTombstonesLocked() {
        val tombstones = recordsById.values.filter { it.cleared }
        if (tombstones.size <= MAX_TOMBSTONES) return
        val toDrop = tombstones
            .sortedBy { it.startedAtMs }
            .take(tombstones.size - MAX_TOMBSTONES)
        for (rec in toDrop) {
            recordsById.remove(rec.id)
        }
    }

    private fun restoreLocked(prevRecords: Map<String, CompostSlotRecord>, prevMuted: Boolean) {
        recordsById.clear()
        recordsById.putAll(prevRecords)
        reminderMuted = prevMuted
    }

    private fun decodeValidFile(raw: String): CompostTimersFile {
        val parsed = CompostTimerJson.decodeFromString<CompostTimersFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid compost timers schemaVersion=${parsed.schemaVersion}" }
        // 严格 Fail-Closed：磁盘记录字段被篡改或截断时拒绝静默加载为合法空态
        for (slot in parsed.slots) {
            require(slot.isStructurallyValid()) { "Invalid compost slot record id=${slot.id}" }
        }
        return parsed
    }

    private fun buildFilePayloadLocked(nowMs: Long): CompostTimersFile = CompostTimersFile(
        schemaVersion = COMPOST_TIMER_SCHEMA_VERSION,
        updatedAtMs = nowMs,
        reminderMuted = reminderMuted,
        slots = recordsById.values.sortedWith(
            compareBy<CompostSlotRecord> { it.cleared }
                .thenBy { it.slotIndex }
                .thenByDescending { it.startedAtMs },
        ),
    )

    private fun persistLocked(nowMs: Long): Boolean =
        guard.save(buildFilePayloadLocked(nowMs), nowMs = nowMs)

    private fun publishLocked(nowMs: Long = clock()) {
        val active = recordsById.values
            .filter { !it.cleared }
            .sortedWith(compareBy<CompostSlotRecord> { it.slotIndex }.thenBy { it.dueAtMs })
        _state.value = CompostTimerSnapshot(
            updatedAtMs = nowMs,
            reminderMuted = reminderMuted,
            activeSlots = active,
        )
    }

    companion object {
        const val DIR_NAME = "compost_timers"
        const val FILE_NAME = "compost_timers.json"
        private const val MAX_TOMBSTONES = 64
    }
}
