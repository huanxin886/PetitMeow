package com.aliothmoon.maafw.ui.compost

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.compost.CompostReminderGateway
import com.aliothmoon.maafw.compost.CompostSlotRecord
import com.aliothmoon.maafw.compost.CompostTimerSnapshot
import com.aliothmoon.maafw.compost.CompostTimerSpec
import com.aliothmoon.maafw.compost.CompostTimerStore
import com.aliothmoon.maafw.compost.NoOpCompostReminderGateway
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

data class CompostTimerUiState(
    val snapshot: CompostTimerSnapshot = CompostTimerSnapshot.EMPTY,
    val nowMs: Long = 0L,
    val storageError: StorageErrorInfo? = null,
    val isPersistBlocked: Boolean = false,
) {
    val activeSlots: List<CompostSlotRecord> get() = snapshot.activeSlots
    val runningCount: Int get() = snapshot.runningCount(nowMs)
    val readyCount: Int get() = snapshot.readyCount(nowMs)
    val nextDueAtMs: Long? get() = snapshot.nextDueAtMs(nowMs)
    val reminderMuted: Boolean get() = snapshot.reminderMuted

    /** 优先推荐第一个空闲槽位，全满时默认 1 号槽位。 */
    fun recommendedSlotIndex(): Int {
        val occupied = activeSlots.mapTo(HashSet()) { it.slotIndex }
        for (idx in CompostTimerSpec.MIN_SLOT_INDEX..CompostTimerSpec.MAX_SLOT_INDEX) {
            if (idx !in occupied) return idx
        }
        return CompostTimerSpec.MIN_SLOT_INDEX
    }
}

/**
 * 配肥箱多槽位倒计时 ViewModel：
 * - 主动写操作同步刷新 [_uiState]，保证状态即时一致且无 Main Dispatcher 异步竞态；
 * - 启用 [autoTick] 时同时监听外部对 [CompostTimerStore.state] 的更新并每秒推进本地倒计时与到期认领。
 */
class CompostTimerViewModel(
    private val store: CompostTimerStore,
    private val notifier: CompostReminderGateway = NoOpCompostReminderGateway,
    private val clock: () -> Long = System::currentTimeMillis,
    private val tickIntervalMs: Long = 1_000L,
    autoTick: Boolean = true,
) : ViewModel() {

    private val _uiState = MutableStateFlow(buildUiState(clock()))
    val uiState: StateFlow<CompostTimerUiState> = _uiState.asStateFlow()

    init {
        checkDueSlots(clock())
        if (autoTick) {
            viewModelScope.launch {
                combine(store.state, store.lastStorageError) { snap, err -> snap to err }
                    .collect { (snap, err) ->
                        _uiState.value = CompostTimerUiState(
                            snapshot = snap,
                            nowMs = clock(),
                            storageError = err,
                            isPersistBlocked = store.isPersistBlocked,
                        )
                    }
            }
            if (tickIntervalMs > 0L) {
                viewModelScope.launch {
                    while (isActive) {
                        delay(tickIntervalMs)
                        val now = clock()
                        checkDueSlots(now)
                    }
                }
            }
        }
    }

    fun refreshNow() {
        store.reload()
        val now = clock()
        checkDueSlots(now)
    }

    fun startBatch(
        slotIndex: Int,
        bags: Int,
        label: String = "",
        customDurationMinutes: Int? = null,
        reminderEnabled: Boolean = true,
    ): Boolean {
        val now = clock()
        val created = store.startSlotBatch(
            slotIndex = slotIndex,
            bags = bags,
            label = label,
            durationMinutesOverride = customDurationMinutes,
            reminderEnabled = reminderEnabled,
            nowMs = now,
        )
        syncUiState(now)
        return created != null
    }

    fun clearSlot(id: String): Boolean {
        val now = clock()
        val ok = store.clearSlot(id = id, nowMs = now)
        syncUiState(now)
        return ok
    }

    fun clearAllReady(): Int {
        val now = clock()
        val count = store.clearAllReady(nowMs = now)
        syncUiState(now)
        return count
    }

    fun setReminderMuted(muted: Boolean): Boolean {
        val now = clock()
        val ok = store.setReminderMuted(muted = muted, nowMs = now)
        syncUiState(now)
        return ok
    }

    fun setSlotReminderEnabled(id: String, enabled: Boolean): Boolean {
        val now = clock()
        val ok = store.setSlotReminderEnabled(id = id, enabled = enabled, nowMs = now)
        syncUiState(now)
        return ok
    }

    fun clearAndUnblockStorage(): Boolean {
        val now = clock()
        val ok = store.clearAndUnblock(nowMs = now)
        syncUiState(now)
        return ok
    }

    fun checkDueSlots(nowMs: Long = clock()): Int {
        val toNotify = store.claimDueSlots(nowMs)
        var sent = 0
        for (slot in toNotify) {
            if (notifier.notifyBatchReady(slot)) {
                sent += 1
            }
        }
        syncUiState(nowMs)
        return sent
    }

    private fun syncUiState(nowMs: Long) {
        _uiState.value = buildUiState(nowMs)
    }

    private fun buildUiState(nowMs: Long): CompostTimerUiState = CompostTimerUiState(
        snapshot = store.snapshot(),
        nowMs = nowMs,
        storageError = store.lastStorageError.value,
        isPersistBlocked = store.isPersistBlocked,
    )
}
