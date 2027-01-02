package com.aliothmoon.maafw.privileged

import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.time.Duration
import kotlin.time.Duration.Companion.seconds

/**
 * 进程级 `virtualDisplayId` 单一权威数据源与轮询协调器。
 *
 * 合并 `MaaFwApp`（透明小地图浮窗隔离守护）与 `AppRoot`（任务页/编辑器/全屏预览）的
 * 并发双重 AIDL 轮询：
 * - 无障碍模式或特权服务断开时立即归零为 [DefaultDisplayConfig.DISPLAY_NONE]，零 AIDL 调用；
 * - 无活跃轮询需求方时仅在连接/任务阶段变化时单次同步最新状态，绝不空转；
 * - 有任意一个或多个需求方（如悬浮小地图 + 前台地图页/全屏预览）同时活跃时，
 *   全进程共享唯一一条轮询协程与同一份 [activeDisplayId] 状态流。
 */
class VirtualDisplayIdTracker(
    private val servicePort: PrivilegedServicePort,
    private val startupBackend: StateFlow<RemoteBackend>,
    private val runnerPort: RunnerPort,
    private val scope: CoroutineScope,
    private val pollIntervalMs: Long = DEFAULT_POLL_INTERVAL_MS,
    private val callTimeout: Duration = 2.seconds,
    private val isShuttingDown: () -> Boolean = { AppShutdownCoordinator.isShuttingDown },
    private val queryDisplayId: suspend () -> Int = {
        servicePort.callWithTimeout(callTimeout) { it.virtualDisplayId }
            ?: DefaultDisplayConfig.DISPLAY_NONE
    },
) {
    private val started = AtomicBoolean(false)
    private val pollingOwners = MutableStateFlow<Set<String>>(emptySet())
    private val _activeDisplayId = MutableStateFlow(DefaultDisplayConfig.DISPLAY_NONE)

    /** 全进程统一的当前活跃虚拟屏 displayId（不可用或无障碍模式时为 [DefaultDisplayConfig.DISPLAY_NONE]）。 */
    val activeDisplayId: StateFlow<Int> = _activeDisplayId.asStateFlow()

    @Volatile
    private var job: Job? = null

    private data class TrackerKey(
        val continuousPolling: Boolean,
        val backend: RemoteBackend,
        val svcState: PrivilegedServiceState,
        val phase: RunnerPhase?,
    )

    /** 幂等启动单一轮询协调协程。 */
    fun start() {
        if (!started.compareAndSet(false, true)) return
        job = scope.launch {
            combine(
                pollingOwners.map { it.isNotEmpty() }.distinctUntilChanged(),
                startupBackend,
                servicePort.serviceState,
                runnerPort.state.map { it.phase }.distinctUntilChanged(),
            ) { continuousPolling, backend, svcState, phase ->
                // 持续轮询期忽略 phase 抖动防止打断周期采样；无持续轮询方时保留 phase 以在任务启停时单次同步
                TrackerKey(
                    continuousPolling = continuousPolling,
                    backend = backend,
                    svcState = svcState,
                    phase = if (continuousPolling) null else phase,
                )
            }.distinctUntilChanged().collectLatest { (continuousPolling, backend, svcState, _) ->
                if (backend == RemoteBackend.ACCESSIBILITY || svcState != PrivilegedServiceState.Connected) {
                    _activeDisplayId.value = DefaultDisplayConfig.DISPLAY_NONE
                    return@collectLatest
                }
                if (!continuousPolling) {
                    // 无持续轮询观察方：单次刷新最新虚拟屏 ID 即停，避免空转与陈旧缓存
                    if (!isShuttingDown()) {
                        _activeDisplayId.value = queryOnce()
                    }
                    return@collectLatest
                }
                while (currentCoroutineContext().isActive && !isShuttingDown()) {
                    _activeDisplayId.value = queryOnce()
                    delay(pollIntervalMs)
                }
            }
        }
    }

    /** 登记或注销某观察方对持续轮询的需求；所有观察方注销后自动停止周期 AIDL 轮询。 */
    fun setPollingRequired(owner: String, required: Boolean) {
        pollingOwners.update { current ->
            if (required) {
                if (owner in current) current else current + owner
            } else {
                if (owner !in current) current else current - owner
            }
        }
    }

    /** 供即时回读路径（如进入全屏预览）同步回写最新观测到的虚拟屏 ID，保持全进程视图一致。 */
    fun publishObservedDisplayId(displayId: Int) {
        _activeDisplayId.value = displayId
    }

    internal fun stopForTest() {
        job?.cancel()
        job = null
        started.set(false)
    }

    private suspend fun queryOnce(): Int = queryDisplayId()

    companion object {
        const val DEFAULT_POLL_INTERVAL_MS: Long = 1_500L
        const val OWNER_FLOATING_MINIMAP: String = "floating_minimap"
        const val OWNER_FLOATING_LIVE_STATS: String = "floating_live_stats"
        const val OWNER_APP_ROOT: String = "app_root"
    }
}
