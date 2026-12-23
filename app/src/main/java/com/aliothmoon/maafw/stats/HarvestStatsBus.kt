package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.time.ZoneId
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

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
