package com.aliothmoon.maafw.runner

import android.os.RemoteException
import android.os.SystemClock
import android.view.MotionEvent
import android.view.Surface
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.privileged.DISPLAY_CALL_TIMEOUT_MS
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.WatchdogState
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import timber.log.Timber
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/** 与特权侧 `TouchPointerSequence.MAX_CONTACTS` 同值；校验在那边做，这里只是不把依赖伸进 bridge */
const val MAX_PREVIEW_CONTACTS = 16

/**
 * 后台虚拟屏预览坐标源原子快照：将实测虚拟屏尺寸、displayGeneration 与 displayId 绑定在一起，
 * 避免特权进程重连或虚拟屏重建瞬间出现「旧尺寸 + 新代次」或「新尺寸 + 旧代次」的撕裂。
 */
data class PreviewCoordinateSource(
    val resolution: DisplayResolution? = null,
    val displayGeneration: Long = -1L,
    val displayId: Int = -1,
    val flagTier: Int = -1,
    val displayGroupId: Int = -1,
    val effTrusted: Boolean? = null,
) {
    /** 后台虚拟屏处于非受信任或落入主屏组 0 降档兼容态时为 true；高版本可信独立显示组严格为 false。 */
    val isUntrustedOrSharedGroup: Boolean
        get() = VirtualDisplayStatus.isUntrustedOrSharedGroup(
            displayId = displayId,
            effTrusted = effTrusted,
            displayGroupId = displayGroupId,
        )
}

/**
 * 预览上的一次触点，坐标在虚拟屏坐标系
 *
 * [action] 只取 DOWN / MOVE / UP：POINTER_DOWN / POINTER_UP 折进前两者，第几根手指看 [contact]
 */
data class PreviewTouchMarker(
    val id: Long,
    val x: Int,
    val y: Int,
    val action: Int,
    val contact: Int,
    val createdAtMs: Long,
) {
    companion object {
        /** 双指时每根手指的轨迹长度与单指持平 */
        const val MAX_ACTIVE_MARKERS = 16
        const val TTL_MS = 600L
        const val CLEANUP_INTERVAL_MS = 100L
    }
}

/**
 * 虚拟屏预览的接线口：UI 交出 SurfaceView 的 Surface，由实现方递给特权进程
 * UI 不直接持有 RemoteService（docs/android-ui-contract.md）
 */
interface PreviewPort {
    /** 注入到虚拟屏的触点，供预览叠加显示；纯视觉信号，不进 SessionUiState */
    val markers: StateFlow<List<PreviewTouchMarker>>

    /** 变了就得换一块 Surface 再 [attachSurface]：手上这块交给过别的特权进程，不能再用 */
    val surfaceEpoch: StateFlow<Int>

    /** 后台虚拟屏预览坐标源（实测尺寸 + displayGeneration 原子快照） */
    val coordinateSource: StateFlow<PreviewCoordinateSource>
        get() = DEFAULT_COORDINATE_SOURCE

    /** 从特权服务原子重同步虚拟屏尺寸与 displayGeneration */
    suspend fun resyncCoordinateSource(): PreviewCoordinateSource = coordinateSource.value

    fun attachSurface(surface: Surface)
    fun detachSurface()
    fun setMinIntervalMs(intervalMs: Int) {}

    /** 界面在前台时置 true：停投期间空闲的虚拟屏照样续命 */
    fun setHeld(held: Boolean) {}

    /**
     * 用户在预览上的手动操作，坐标已换算到虚拟屏坐标系
     * 与 MaaFramework 注入的是同一条 InputControlUtils 通路，会走同一份触点回调
     *
     * [contact] 是 0..15 的手指槽位，由 UI 侧按 Compose PointerId 分配；
     * [displayGeneration] 为触发该触摸时的虚拟屏代次（默认 -1L 兼容旧调用方），
     * 若 `displayGeneration >= 0L` 且与当前活跃代次不一致，将在发往 Binder 前直接丢弃。
     */
    fun touchDown(x: Int, y: Int, contact: Int, displayGeneration: Long = -1L)
    fun touchMove(x: Int, y: Int, contact: Int, displayGeneration: Long = -1L)
    fun touchUp(x: Int, y: Int, contact: Int, displayGeneration: Long = -1L)

    /**
     * 探测后台虚拟屏上是否有存活的目标应用（或任意活跃应用），用于关后台开关零误杀与前台起跑前热迁决策。
     * 特权进程未连接、无活跃虚拟屏或旧远端不支持时安全返回 false。
     */
    suspend fun isTargetAliveOnVirtualDisplay(packageName: String? = null): Boolean = false

    /**
     * 通知特权侧将显示模式切回主屏（[DisplayMode.PRIMARY]）并释放空虚拟屏。
     * 仅在已确认虚拟屏无存活游戏时调用；异常或旧远端安全降级返回 false。
     */
    suspend fun setVirtualDisplayModePrimary(): Boolean = false

    /**
     * 调用特权 AIDL 112 将后台虚拟屏中存活的目标应用无损迁回主屏 Display #0 并拆除空虚拟屏。
     * 对旧远端缺失方法或权限/IPC 异常优雅降级返回 false。
     */
    suspend fun migrateAppToPrimaryDisplay(packageName: String? = null): Boolean = false

    /** 设置内置预览平滑模式（0=OFF, 1=REAL_FRAME_PACING, 2=TRANSPARENT_COPY, 3=OPTICAL_FLOW_60FPS） */
    fun setPreviewSmoothnessMode(mode: Int) {}

    /** 同步当前显示器真实刷新率（Hz） */
    fun setPreviewDisplayRefreshRateHz(refreshHz: Float) {}

    /** 非阻塞通知手动触控抢占态（DOWN 立即 0ms 回落原画直通） */
    fun notifyPreviewTouchActive(active: Boolean) {}

    /** 同步温控/PiP/卡帧守卫安全联防状态 */
    fun setPreviewGuardState(
        thermalThrottle: Boolean,
        thermalCritical: Boolean,
        pipOrHidden: Boolean,
        staleGuardBlocked: Boolean,
    ) {}

    /** 开发者模式：启停 P0 预览帧时序遥测 */
    fun setPreviewTelemetryDebugEnabled(enabled: Boolean) {}

    /** 开发者模式：导出 P0 预览帧时序遥测汇总 JSON */
    suspend fun exportPreviewTelemetrySummaryJson(): String = ""

    /** 开发者模式：重置 P0 预览帧时序遥测 */
    fun resetPreviewTelemetry() {}

    /** 查询特权进程当前生效的预览模式与降级原因 JSON */
    suspend fun getPreviewStatusJson(): String = ""

    /** 向活跃虚拟屏当前焦点输入框注入文本（走特权端 TextInputDispatcher）；自动化运行中或失败返回 false */
    suspend fun inputText(text: String): Boolean = false

    companion object {
        const val DEFAULT_MIN_INTERVAL_MS = 16
        const val PIP_MIN_INTERVAL_MS = 50
        private val DEFAULT_COORDINATE_SOURCE = MutableStateFlow(PreviewCoordinateSource())
    }
}

/**
 * Surface 通常在 Start 之前就绪，那时特权进程还没绑定，因此这里缓存最后一个 Surface，连上时补发；
 * 不补发的话预览会一直是黑的
 *
 * 补发只发给第一个拿到它的特权进程。换了一个进程（重载服务、binder 死后重连）就不能再发同一块：
 * SurfaceView 的缓冲队列认不出 producer 进程死了，上一个进程的 EGL 连接会一直占着它，
 * 新进程 `eglCreateWindowSurface` 报 already connected，预览从此不动。这时改为推进 [surfaceEpoch] 让 UI 换一块
 *
 * 触点回调与 Surface 同生共死：没有预览面时特权进程不必跨进程发这些事件。
 * [touchPreviewEnabled] 关着时同样不注册——一次滑动能连发几十条 oneway 调用，
 * 用户不看触点就不该让它们跨进程
 */
class RemotePreviewPort(
    private val scope: CoroutineScope,
    private val servicePort: PrivilegedServicePort,
    private val touchPreviewEnabled: StateFlow<Boolean>,
    private val onPreviewActiveChanged: (Boolean) -> Unit = {},
    private val ioDispatcher: CoroutineDispatcher? = null,
    private val livePreviewDisabled: StateFlow<Boolean> = MutableStateFlow(false),
) : PreviewPort {

    private val current = AtomicReference<Surface?>(null)

    /** [current] 交给过的特权进程；按代理对象认，每次连上都是新的 */
    private var handedTo: RemoteService? = null
    @Volatile private var held: Boolean = false
    private var minIntervalMs: Int = PreviewPort.DEFAULT_MIN_INTERVAL_MS
    private var intervalSyncedTo: RemoteService? = null
    private var intervalSyncedValue: Int = -1
    private val previewActive = AtomicBoolean(false)

    @Volatile private var cachedSmoothnessMode: Int = 0
    @Volatile private var cachedRefreshRateHz: Float = 0f
    @Volatile private var cachedTelemetryEnabled: Boolean = false
    @Volatile private var cachedThermalThrottle: Boolean = false
    @Volatile private var cachedThermalCritical: Boolean = false
    @Volatile private var cachedPipOrHidden: Boolean = false
    @Volatile private var cachedStaleGuardBlocked: Boolean = false

    private val _surfaceEpoch = MutableStateFlow(0)
    override val surfaceEpoch: StateFlow<Int> = _surfaceEpoch.asStateFlow()

    private val _coordinateSource = MutableStateFlow(PreviewCoordinateSource())
    override val coordinateSource: StateFlow<PreviewCoordinateSource> = _coordinateSource.asStateFlow()

    private val markerId = AtomicLong(0L)
    private var cleanupJob: Job? = null
    private var resyncJob: Job? = null

    private val _markers = MutableStateFlow<List<PreviewTouchMarker>>(emptyList())
    override val markers: StateFlow<List<PreviewTouchMarker>> = _markers.asStateFlow()

    private val touchCallback = object : ITouchEventCallback.Stub() {
        override fun onCallback(x: Int, y: Int, type: Int, contact: Int) {
            val action = when (type) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE, MotionEvent.ACTION_UP -> type
                MotionEvent.ACTION_POINTER_DOWN -> MotionEvent.ACTION_DOWN
                MotionEvent.ACTION_POINTER_UP -> MotionEvent.ACTION_UP
                else -> return
            }
            appendMarker(
                PreviewTouchMarker(
                    id = markerId.incrementAndGet(),
                    x = x,
                    y = y,
                    action = action,
                    contact = contact,
                    createdAtMs = SystemClock.elapsedRealtime(),
                ),
            )
        }
    }

    init {
        scope.launch {
            servicePort.serviceState.collect { state ->
                if (state == PrivilegedServiceState.Connected) {
                    pushMinInterval()
                    pushHeld()
                    push(if (livePreviewDisabled.value) null else current.get())
                    syncPreviewControlState()
                    // 08-D: 异步原子重同步后台虚拟屏坐标源，避免阻塞 serviceState 断连事件响应
                    resyncJob?.cancel()
                    resyncJob = scope.launch { resyncCoordinateSource() }
                } else {
                    // 特权服务断开后预览画面不再更新，及时取消挂起同步并通知释放纯预览 FPS 轮询协程
                    resyncJob?.cancel()
                    resyncJob = null
                    updatePreviewActive(false)
                    _coordinateSource.value = PreviewCoordinateSource()
                }
            }
        }
        // 开关是运行期改的，改完当场生效；关掉时顺手清空已画上去的触点，
        // 否则最后几个会在预览上停到 TTL 到期
        scope.launch {
            touchPreviewEnabled.collect { enabled ->
                pushTouchCallback()
                if (!enabled) clearMarkers()
            }
        }
        // 实验性「关闭实时预览」开启时立即脱钩预览面并停止触点回调；重新开启后由 UI 重挂 Surface 恢复
        scope.launch {
            livePreviewDisabled.collect { disabled ->
                if (disabled) {
                    detachSurface()
                } else {
                    pushTouchCallback()
                }
            }
        }
    }

    override suspend fun resyncCoordinateSource(): PreviewCoordinateSource {
        val service = servicePort.serviceOrNull()
        if (service == null) {
            val empty = PreviewCoordinateSource()
            _coordinateSource.value = empty
            return empty
        }
        val infoJson = withTimeoutOrNull(VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                callLegacySafe("getVirtualDisplayInfo") { service.virtualDisplayInfo }
            }
        }
        val parsed = parseCoordinateSource(infoJson) ?: return _coordinateSource.value
        val previous = _coordinateSource.getAndSetIfChanged(parsed)
        if (previous.displayGeneration > 0L &&
            parsed.displayGeneration > 0L &&
            previous.displayGeneration != parsed.displayGeneration
        ) {
            Timber.i(
                "preview coordinate source generation changed: %d -> %d (%s)",
                previous.displayGeneration,
                parsed.displayGeneration,
                parsed.resolution,
            )
        }
        return parsed
    }

    override fun attachSurface(surface: Surface) {
        if (livePreviewDisabled.value) return
        synchronized(this) {
            if (current.getAndSet(surface) !== surface) handedTo = null
        }
        push(surface)
        scope.launch { resyncCoordinateSource() }
    }

    override fun detachSurface() {
        synchronized(this) {
            current.set(null)
            handedTo = null
        }
        push(null)
        clearMarkers()
    }

    override fun setMinIntervalMs(intervalMs: Int) {
        val clamped = intervalMs.coerceAtLeast(PreviewPort.DEFAULT_MIN_INTERVAL_MS)
        synchronized(this) {
            minIntervalMs = clamped
        }
        pushMinInterval()
    }

    override fun setHeld(held: Boolean) {
        this.held = held
        pushHeld()
    }

    private fun pushHeld() {
        val service = servicePort.serviceOrNull() ?: return
        runCatching { service.setPreviewHeld(held) }
            .onFailure { Timber.w(it, "setPreviewHeld failed") }
    }

    private fun pushMinInterval() {
        val service = servicePort.serviceOrNull() ?: return
        val interval = synchronized(this) {
            if (intervalSyncedTo === service && intervalSyncedValue == minIntervalMs) return
            intervalSyncedTo = service
            intervalSyncedValue = minIntervalMs
            minIntervalMs
        }
        runCatching { service.setPreviewMinIntervalMs(interval) }
            .onFailure {
                synchronized(this) {
                    if (intervalSyncedTo === service) intervalSyncedValue = -1
                }
                Timber.w(it, "setPreviewMinIntervalMs failed")
            }
    }

    override fun touchDown(x: Int, y: Int, contact: Int, displayGeneration: Long) {
        if (isStaleDisplayGeneration(displayGeneration)) return
        withService { it.touchDown(x, y, contact) }
    }

    override fun touchMove(x: Int, y: Int, contact: Int, displayGeneration: Long) {
        if (isStaleDisplayGeneration(displayGeneration)) return
        withService { it.touchMove(x, y, contact) }
    }

    override fun touchUp(x: Int, y: Int, contact: Int, displayGeneration: Long) {
        if (isStaleDisplayGeneration(displayGeneration)) return
        withService { it.touchUp(x, y, contact) }
    }

    /** 08-G: 在发往 Binder 前拦截旧代次预览触摸（displayGeneration < 0 保持旧调用方兼容） */
    private fun isStaleDisplayGeneration(displayGeneration: Long): Boolean {
        if (displayGeneration < 0L) return false
        val activeGeneration = _coordinateSource.value.displayGeneration
        if (displayGeneration != activeGeneration) {
            Timber.d(
                "dropping stale preview touch before Binder: eventGen=%d activeGen=%d",
                displayGeneration,
                activeGeneration,
            )
            return true
        }
        return false
    }

    override suspend fun isTargetAliveOnVirtualDisplay(packageName: String?): Boolean {
        val service = servicePort.serviceOrNull() ?: return false
        val normalizedPkg = packageName?.trim()?.takeIf(String::isNotEmpty)
        return withTimeoutOrNull(VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                val vdId = callLegacySafe("getVirtualDisplayId") { service.virtualDisplayId }
                if (vdId != null && vdId <= 0) return@withContext false

                val watchdog = callLegacySafe("watchdogState") { service.watchdogState() }
                if (watchdog == WatchdogState.WATCHING.aidlValue || watchdog == WatchdogState.READY.aidlValue) {
                    return@withContext true
                }
                // 旧远端不支持 getVirtualDisplayId 时仅采信看门狗态，避免无屏时 isAppOnVirtualDisplay 误返 true
                if (vdId == null) return@withContext false

                if (normalizedPkg != null) {
                    val onVd = callLegacySafe("isAppOnVirtualDisplay") {
                        service.isAppOnVirtualDisplay(normalizedPkg)
                    }
                    if (onVd == true) return@withContext true
                }
                // 宁可多问一次二选一也绝不误杀：虚拟屏上仍有可见窗口（如跨服游戏）即视为存活
                val visible = callLegacySafe("getVisiblePackages") { service.getVisiblePackages(vdId) }
                visible?.any { it.isNotBlank() } == true
            }
        } ?: false
    }

    override suspend fun setVirtualDisplayModePrimary(): Boolean {
        val service = servicePort.serviceOrNull() ?: return false
        return withTimeoutOrNull(VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                callLegacySafe("setVirtualDisplayMode(PRIMARY)") {
                    service.setVirtualDisplayMode(DisplayMode.PRIMARY)
                } == true
            }
        } ?: false
    }

    override suspend fun migrateAppToPrimaryDisplay(packageName: String?): Boolean {
        val service = servicePort.serviceOrNull() ?: return false
        val normalizedPkg = packageName?.trim()?.takeIf(String::isNotEmpty)
        return withTimeoutOrNull(DISPLAY_CALL_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                callLegacySafe("migrateAppToPrimaryDisplay") {
                    service.migrateAppToPrimaryDisplay(normalizedPkg)
                } == true
            }
        } ?: false
    }

    override fun setPreviewSmoothnessMode(mode: Int) {
        cachedSmoothnessMode = mode
        val service = servicePort.serviceOrNull() ?: return
        callLegacySafe("setPreviewSmoothnessMode") { service.setPreviewSmoothnessMode(mode) }
    }

    override fun setPreviewDisplayRefreshRateHz(refreshHz: Float) {
        cachedRefreshRateHz = refreshHz
        val service = servicePort.serviceOrNull() ?: return
        callLegacySafe("setPreviewDisplayRefreshRateHz") { service.setPreviewDisplayRefreshRateHz(refreshHz) }
    }

    override fun notifyPreviewTouchActive(active: Boolean) {
        val service = servicePort.serviceOrNull() ?: return
        callLegacySafe("notifyPreviewTouchActive") { service.notifyPreviewTouchActive(active) }
    }

    override fun setPreviewGuardState(
        thermalThrottle: Boolean,
        thermalCritical: Boolean,
        pipOrHidden: Boolean,
        staleGuardBlocked: Boolean,
    ) {
        cachedThermalThrottle = thermalThrottle
        cachedThermalCritical = thermalCritical
        cachedPipOrHidden = pipOrHidden
        cachedStaleGuardBlocked = staleGuardBlocked
        val service = servicePort.serviceOrNull() ?: return
        callLegacySafe("setPreviewGuardState") {
            service.setPreviewGuardState(thermalThrottle, thermalCritical, pipOrHidden, staleGuardBlocked)
        }
    }

    override fun setPreviewTelemetryDebugEnabled(enabled: Boolean) {
        cachedTelemetryEnabled = enabled
        val service = servicePort.serviceOrNull() ?: return
        callLegacySafe("setPreviewTelemetryDebugEnabled") { service.setPreviewTelemetryDebugEnabled(enabled) }
    }

    override suspend fun exportPreviewTelemetrySummaryJson(): String {
        val service = servicePort.serviceOrNull() ?: return ""
        return withTimeoutOrNull(VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                callLegacySafe("exportPreviewTelemetrySummaryJson") {
                    service.exportPreviewTelemetrySummaryJson()
                }.orEmpty()
            }
        }.orEmpty()
    }

    override fun resetPreviewTelemetry() {
        val service = servicePort.serviceOrNull() ?: return
        callLegacySafe("resetPreviewTelemetry") { service.resetPreviewTelemetry() }
    }

    override suspend fun getPreviewStatusJson(): String {
        val service = servicePort.serviceOrNull() ?: return ""
        return withTimeoutOrNull(VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                callLegacySafe("getPreviewStatusJson") {
                    service.getPreviewStatusJson()
                }.orEmpty()
            }
        }.orEmpty()
    }

    override suspend fun inputText(text: String): Boolean {
        if (text.isEmpty()) return true
        val service = servicePort.serviceOrNull() ?: return false
        return withTimeoutOrNull(VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS) {
            withContext(ioDispatcher ?: MaaDispatchers.IO) {
                callLegacySafe("inputTextOnVirtualDisplay") {
                    service.inputTextOnVirtualDisplay(text)
                } ?: false
            }
        } ?: false
    }

    private fun syncPreviewControlState() {
        val service = servicePort.serviceOrNull() ?: return
        val refreshHz = cachedRefreshRateHz
        if (refreshHz > 0f) {
            callLegacySafe("syncPreviewDisplayRefreshRateHz") {
                service.setPreviewDisplayRefreshRateHz(refreshHz)
            }
        }
        callLegacySafe("syncPreviewGuardState") {
            service.setPreviewGuardState(
                cachedThermalThrottle,
                cachedThermalCritical,
                cachedPipOrHidden,
                cachedStaleGuardBlocked,
            )
        }
        val mode = cachedSmoothnessMode
        if (mode != 0) {
            callLegacySafe("syncPreviewSmoothnessMode") {
                service.setPreviewSmoothnessMode(mode)
            }
        }
        if (cachedTelemetryEnabled) {
            callLegacySafe("syncPreviewTelemetryDebugEnabled") {
                service.setPreviewTelemetryDebugEnabled(true)
            }
        }
    }

    /** 统一兜底旧特权进程未升级新 AIDL 或权限/IPC 失败场景，保留协程取消传播 */
    private inline fun <T> callLegacySafe(name: String, block: () -> T): T? = try {
        block()
    } catch (cancellation: CancellationException) {
        throw cancellation
    } catch (e: AbstractMethodError) {
        Timber.w(e, "%s unavailable on legacy remote service", name)
        null
    } catch (e: NoSuchMethodError) {
        Timber.w(e, "%s unavailable on legacy remote service", name)
        null
    } catch (e: SecurityException) {
        Timber.w(e, "%s rejected by security policy", name)
        null
    } catch (e: RemoteException) {
        Timber.w(e, "%s binder call failed", name)
        null
    } catch (t: Throwable) {
        Timber.w(t, "%s failed unexpectedly", name)
        null
    }

    /** 手动触摸是 oneway，发不出去就算了；预览本来就是尽力而为 */
    private inline fun withService(action: (RemoteService) -> Unit) {
        val service = servicePort.serviceOrNull() ?: return
        runCatching { action(service) }.onFailure { Timber.w(it, "Preview touch failed") }
    }

    /** 未绑定时静默跳过：连上时 init 里的 collect 会补发 */
    private fun push(surface: Surface?) {
        val service = servicePort.serviceOrNull()
        if (service == null) {
            updatePreviewActive(false)
            return
        }
        synchronized(this) {
            if (surface != null) {
                val previous = handedTo
                if (previous != null && previous !== service) {
                    _surfaceEpoch.update { it + 1 }
                    updatePreviewActive(false)
                    return
                }
                // 调用失败也记：对面可能已经连上了这块 Surface，宁可多换一块
                handedTo = service
            }
        }
        val pushed = runCatching {
            service.setMonitorSurface(surface)
            service.setTouchCallback(callbackFor(surface))
            true
        }.onFailure { Timber.w(it, "setMonitorSurface failed") }.getOrDefault(false)
        updatePreviewActive(pushed && surface != null)
    }

    private fun updatePreviewActive(active: Boolean) {
        if (previewActive.getAndSet(active) != active) {
            onPreviewActiveChanged(active)
        }
    }

    /** 只动触点回调，不碰 Surface：开关切换时画面不该跟着重置 */
    private fun pushTouchCallback() {
        val service = servicePort.serviceOrNull() ?: return
        runCatching { service.setTouchCallback(callbackFor(current.get())) }
            .onFailure { Timber.w(it, "setTouchCallback failed") }
    }

    private fun callbackFor(surface: Surface?): ITouchEventCallback? =
        if (!livePreviewDisabled.value && surface != null && touchPreviewEnabled.value) touchCallback else null

    private fun clearMarkers() {
        cleanupJob?.cancel()
        cleanupJob = null
        _markers.value = emptyList()
    }

    /** 只留最近 [PreviewTouchMarker.MAX_ACTIVE_MARKERS] 个：滑动会连发几十个触点 */
    private fun appendMarker(marker: PreviewTouchMarker) {
        _markers.update { current ->
            val start = (current.size - PreviewTouchMarker.MAX_ACTIVE_MARKERS + 1).coerceAtLeast(0)
            current.subList(start, current.size) + marker
        }
        ensureCleanupJob()
    }

    /** 过期标记靠这个循环清；清空即退出，不常驻 */
    private fun ensureCleanupJob() {
        if (cleanupJob?.isActive == true) return
        cleanupJob = scope.launch {
            while (true) {
                delay(PreviewTouchMarker.CLEANUP_INTERVAL_MS)
                val cutoff = SystemClock.elapsedRealtime() - PreviewTouchMarker.TTL_MS
                _markers.update { list -> list.filter { it.createdAtMs > cutoff } }
                if (_markers.value.isEmpty()) break
            }
        }
    }

    private fun MutableStateFlow<PreviewCoordinateSource>.getAndSetIfChanged(
        next: PreviewCoordinateSource,
    ): PreviewCoordinateSource {
        val prev = value
        if (prev != next) {
            value = next
        }
        return prev
    }

    internal companion object {
        const val VIRTUAL_DISPLAY_QUERY_TIMEOUT_MS = 5_000L

        /**
         * 从特权侧 `getVirtualDisplayInfo()` JSON 原子解析虚拟屏尺寸与 displayGeneration：
         * 优先采信实测 `actualWidth/actualHeight`，未就绪时回退配置 `width/height`。
         */
        internal fun parseCoordinateSource(infoJson: String?): PreviewCoordinateSource? {
            if (infoJson.isNullOrBlank()) return null
            val obj = runCatching { Json.parseToJsonElement(infoJson).jsonObject }.getOrNull() ?: return null
            val displayId = obj["displayId"]?.jsonPrimitive?.intOrNull ?: -1
            val generation = obj["displayGeneration"]?.jsonPrimitive?.longOrNull?.takeIf { it > 0L } ?: -1L
            val actualW = obj["actualWidth"]?.jsonPrimitive?.intOrNull?.takeIf { it > 0 }
            val actualH = obj["actualHeight"]?.jsonPrimitive?.intOrNull?.takeIf { it > 0 }
            val cfgW = obj["width"]?.jsonPrimitive?.intOrNull?.takeIf { it > 0 }
            val cfgH = obj["height"]?.jsonPrimitive?.intOrNull?.takeIf { it > 0 }
            val width = actualW ?: cfgW
            val height = actualH ?: cfgH
            val resolution = if (width != null && height != null) DisplayResolution(width, height) else null
            val flagTier = obj["flagTier"]?.jsonPrimitive?.intOrNull ?: -1
            val displayGroupId = obj["displayGroupId"]?.jsonPrimitive?.intOrNull ?: -1
            val explicitTrusted = obj["effTrusted"]?.jsonPrimitive?.booleanOrNull
            val effectiveFlags = obj["effectiveFlags"]?.jsonPrimitive?.takeIf { it.isString }?.content
            val effTrusted = explicitTrusted ?: effectiveFlags
                ?.takeIf { displayId > 0 && it.isNotBlank() }
                ?.let { containsEffectiveDisplayFlag(it, "TRUSTED") }
            return PreviewCoordinateSource(
                resolution = resolution,
                displayGeneration = generation,
                displayId = displayId,
                flagTier = flagTier,
                displayGroupId = displayGroupId,
                effTrusted = effTrusted,
            )
        }
    }
}
