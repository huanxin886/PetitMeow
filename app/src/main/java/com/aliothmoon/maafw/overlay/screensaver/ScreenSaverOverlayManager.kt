package com.aliothmoon.maafw.overlay.screensaver

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.PixelFormat
import android.graphics.Rect
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.view.Gravity
import android.view.View
import android.view.WindowManager
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.platform.ComposeView
import androidx.core.content.ContextCompat
import androidx.lifecycle.setViewTreeLifecycleOwner
import androidx.lifecycle.setViewTreeViewModelStoreOwner
import androidx.savedstate.setViewTreeSavedStateRegistryOwner
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.overlay.OverlayViewModelOwner
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.LatestVisibleLog
import com.aliothmoon.maafw.runner.ScreenSaverShow
import com.aliothmoon.maafw.runner.statusLogLines
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.theme.MaaFwTheme
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.onEach
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import kotlin.time.Duration.Companion.seconds

/**
 * 后台模式的运行期屏保与硬件熄屏保活管理
 *
 * Shizuku / Root 特权服务就绪时，优先通过 SurfaceControl 切断物理面板电源（POWER_MODE_OFF）
 * 并持有 PARTIAL_WAKE_LOCK 保持后台虚拟屏与任务全速运行；触屏、按电源键或任务结束时立即恢复亮屏，
 * 无特权连接或设备不支持时自动回落为纯黑低亮屏保遮罩。
 */
class ScreenSaverOverlayManager(
    private val context: Context,
    private val focusDispatcher: FocusDispatcher,
    private val appSettings: AppSettingsGateway,
    private val servicePort: PrivilegedServicePort,
    private val onBeforeShow: suspend () -> Unit = {},
) {

    private val windowManager by lazy {
        context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
    }
    private val powerManager by lazy {
        context.getSystemService(Context.POWER_SERVICE) as? PowerManager
    }
    // 同步 Handler，确保 post 排在 ViewRootImpl 的 MSG_DIE 之后
    private val mainHandler by lazy { Handler(Looper.getMainLooper()) }
    private val scope = CoroutineScope(Dispatchers.Main + SupervisorJob())

    /**
     * 不复用 Koin 里那个 single：那份归控制层，生命周期跟着面板显隐推
     * 两处共用会互相把对方推回 CREATED，`collectAsStateWithLifecycle` 就此停摆
     */
    private val viewModelOwner = OverlayViewModelOwner()

    private var logJob: Job? = null
    private var panelPowerJob: Job? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private var screenWakeReceiver: BroadcastReceiver? = null

    private val coordinator = ScreenSaverOverlayCoordinator(AndroidWindowHost())

    val isShowing: StateFlow<Boolean> get() = coordinator.showing

    /** 当前是否具备 Shizuku/Root 硬件熄屏能力（供屏保界面显示保活提示并走硬件断电周期） */
    private val hardwarePowerAvailable = MutableStateFlow(false)

    /** 本次屏保期间是否曾下发过硬件断电，用于退出或电源键唤醒时精准恢复 */
    @Volatile
    private var hardwarePoweredOff = false

    /** 屏保上滚动那一行；只保最新一条，历史留在运行日志里 */
    private val latestLog = MutableStateFlow<String?>(null)

    /**
     * 运行期的自动盖与撤归 `ScreenSaverHook`，这里只管切到前台模式时撤掉。
     * 原先在这里跟着 phase 盖撤，与挂载物两头各管：关屏那轮照样盖上，收尾还没走到就先撤了
     */
    fun setup() {
        scope.launch {
            appSettings.runMode.collect { mode ->
                if (mode == RunMode.FOREGROUND) hide()
            }
        }
    }

    // ── 显隐 ──

    /** 没有悬浮窗权限时 addView 会抛，这里吞掉并如实回 [ScreenSaverShow.FAILED] */
    suspend fun show(): ScreenSaverShow = withContext(Dispatchers.Main.immediate) {
        if (coordinator.isShowing()) return@withContext ScreenSaverShow.ALREADY_SHOWN
        if (appSettings.runMode.value != RunMode.BACKGROUND) {
            Timber.w("Not in background mode; ignoring screen-saver show request")
            return@withContext ScreenSaverShow.FAILED
        }
        // 与内置漆黑屏保互斥，避免双层不透明 Overlay 与双份 WakeLock 叠加
        onBeforeShow()

        hardwarePowerAvailable.value = servicePort.serviceOrNull() != null
        if (coordinator.showInternal()) {
            Timber.d("Screen saver shown (hardwarePowerAvailable=%s)", hardwarePowerAvailable.value)
            ScreenSaverShow.SHOWN
        } else {
            ScreenSaverShow.FAILED
        }
    }

    suspend fun hide() {
        val hadActiveView = withContext(Dispatchers.Main.immediate) {
            coordinator.isShowing()
        }
        coordinator.hide()
        if (!hadActiveView) {
            withContext(Dispatchers.Main.immediate) {
                restoreHardwareDisplayPower(force = false)
                releaseKeepAliveWakeLock()
                unregisterScreenWakeReceiver()
            }
        }
    }

    private fun requestHardwarePanelPower(on: Boolean) {
        if (!on && (!coordinator.isShowing() || servicePort.serviceOrNull() == null)) return
        panelPowerJob?.cancel()
        panelPowerJob = scope.launch(Dispatchers.IO) {
            if (!on) {
                if (!coordinator.isShowing()) return@launch
                val ok = servicePort.callWithTimeout(POWER_CALL_TIMEOUT) {
                    it.setDisplayPowerSync(false)
                } == true
                if (ok) {
                    if (!coordinator.isShowing()) {
                        // 熄屏 IPC 在途时屏保已退出：在 NonCancellable 下立刻补发亮屏，杜绝黑屏残留
                        withContext(NonCancellable) {
                            hardwarePoweredOff = true
                            restoreHardwareDisplayPowerLocked(force = true)
                        }
                    } else {
                        hardwarePoweredOff = true
                        Timber.i("Runtime hardware screen-off engaged (POWER_MODE_OFF)")
                    }
                } else {
                    hardwarePowerAvailable.value = false
                    Timber.w("Runtime hardware screen-off unavailable, staying on dim overlay")
                }
            } else {
                restoreHardwareDisplayPowerLocked(force = true)
            }
        }
    }

    private fun restoreHardwareDisplayPower(force: Boolean) {
        if (!force && !hardwarePoweredOff) return
        scope.launch(Dispatchers.IO) {
            restoreHardwareDisplayPowerLocked(force = force)
        }
    }

    private suspend fun restoreHardwareDisplayPowerLocked(force: Boolean) {
        if (!force && !hardwarePoweredOff) return
        val restored = servicePort.callWithTimeout(POWER_CALL_TIMEOUT) {
            it.setDisplayPowerSync(true)
        } == true
        if (restored) {
            hardwarePoweredOff = false
            Timber.i("Runtime hardware screen-off restored (POWER_MODE_NORMAL)")
        } else {
            Timber.w("Failed to restore hardware display power (service may be disconnected)")
        }
    }

    private fun acquireKeepAliveWakeLock() {
        val pm = powerManager ?: return
        runCatching {
            val lock = wakeLock ?: pm.newWakeLock(
                PowerManager.PARTIAL_WAKE_LOCK,
                WAKE_LOCK_TAG,
            ).apply {
                setReferenceCounted(false)
                wakeLock = this
            }
            if (!lock.isHeld) {
                lock.acquire(WAKE_LOCK_MAX_MS)
            }
        }.onFailure { Timber.w(it, "Failed to acquire screen-off keep-alive WakeLock") }
    }

    private fun releaseKeepAliveWakeLock() {
        runCatching {
            wakeLock?.let { lock ->
                if (lock.isHeld) lock.release()
            }
        }.onFailure { Timber.w(it, "Failed to release screen-off keep-alive WakeLock") }
    }

    private fun registerScreenWakeReceiver() {
        if (screenWakeReceiver != null) return
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(ctx: Context?, intent: Intent?) {
                when (intent?.action) {
                    Intent.ACTION_SCREEN_ON,
                    Intent.ACTION_USER_PRESENT,
                    -> {
                        if (hardwarePoweredOff) {
                            Timber.i("System wake broadcast (%s) received, restoring hardware display power", intent.action)
                            restoreHardwareDisplayPower(force = true)
                        }
                    }
                }
            }
        }
        val filter = IntentFilter().apply {
            addAction(Intent.ACTION_SCREEN_ON)
            addAction(Intent.ACTION_USER_PRESENT)
        }
        runCatching {
            ContextCompat.registerReceiver(
                context,
                receiver,
                filter,
                ContextCompat.RECEIVER_NOT_EXPORTED,
            )
            screenWakeReceiver = receiver
        }.onFailure { Timber.w(it, "Failed to register screen wake receiver") }
    }

    private fun unregisterScreenWakeReceiver() {
        val receiver = screenWakeReceiver ?: return
        screenWakeReceiver = null
        runCatching { context.unregisterReceiver(receiver) }
            .onFailure { Timber.w(it, "Failed to unregister screen wake receiver") }
    }

    /**
     * 读 [FocusDispatcher.recording] 而不是 `runnerPort.events`：后者的 focus 还是没补完的模板，
     * `$key`、文件路径、`{name}` 都原样挂着
     */
    private fun startLogRelay() {
        logJob?.cancel()
        logJob = scope.launch {
            val recent = LatestVisibleLog()
            focusDispatcher.recording
                .onEach { envelope ->
                    envelope.event.statusLogLines(envelope.taskLabel).forEach { line ->
                        recent.record(line.kind, line.text)
                    }
                }
                .combine(appSettings.runLogVisibility) { _, policy -> recent.latest(policy) }
                .collect { latestLog.value = it }
        }
    }

    private inner class AndroidWindowHost : ScreenSaverWindowHost<ComposeView> {

        override fun createView(
            onUnlock: () -> Unit,
            onBrightnessChange: (Float) -> Unit,
        ): ComposeView = ComposeView(context).apply {
            setViewTreeLifecycleOwner(viewModelOwner)
            setViewTreeViewModelStoreOwner(viewModelOwner)
            setViewTreeSavedStateRegistryOwner(viewModelOwner)
            setContent {
                // 屏保恒为暗色：整块屏幕本来就该压到最黑；风格仍跟设置里的 ThemeStyle
                val themeStyle by appSettings.themeStyle.collectAsState()
                val hwAvailable by hardwarePowerAvailable.collectAsState()
                MaaFwTheme(themeStyle = themeStyle, darkTheme = true) {
                    ScreenSaverView(
                        latestLog = latestLog,
                        onUnlock = onUnlock,
                        onBrightnessChange = onBrightnessChange,
                        hardwarePowerOffAvailable = hwAvailable,
                        onRequestPanelPower = ::requestHardwarePanelPower,
                    )
                }
            }
            // 排掉底部手势区，不然系统的返回手势会把解锁条的横向拖拽抢走
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                addOnLayoutChangeListener { v, _, _, _, _, _, _, _, _ ->
                    val excluded = (v.resources.displayMetrics.density * GESTURE_EXCLUSION_DP).toInt()
                    v.systemGestureExclusionRects =
                        listOf(Rect(0, v.height - excluded, v.width, v.height))
                }
            }
        }

        override fun addView(view: ComposeView) {
            windowManager.addView(view, createLayoutParams())
        }

        override fun setBrightness(view: ComposeView, value: Float) {
            val params = view.layoutParams as? WindowManager.LayoutParams ?: return
            if (params.screenBrightness == value) return
            params.screenBrightness = value
            windowManager.updateViewLayout(view, params)
        }

        override fun resetWindowParams(view: ComposeView) {
            val params = view.layoutParams as? WindowManager.LayoutParams ?: return
            resetScreenSaverWindowParams(params)
            windowManager.updateViewLayout(view, params)
        }

        override fun removeView(view: ComposeView) {
            windowManager.removeView(view)
        }

        override fun isAttachedToWindow(view: ComposeView): Boolean = view.isAttachedToWindow

        override fun doOnWindowDetached(view: ComposeView, action: () -> Unit): () -> Unit {
            val listener = object : View.OnAttachStateChangeListener {
                override fun onViewAttachedToWindow(v: View) = Unit
                override fun onViewDetachedFromWindow(v: View) {
                    v.removeOnAttachStateChangeListener(this)
                    action()
                }
            }
            view.addOnAttachStateChangeListener(listener)
            return { view.removeOnAttachStateChangeListener(listener) }
        }

        override fun postOnMainQueue(action: () -> Unit): Boolean = mainHandler.post(action)

        override fun onShown() {
            viewModelOwner.start()
            acquireKeepAliveWakeLock()
            registerScreenWakeReceiver()
            startLogRelay()
        }

        override fun onHidden() {
            val hadPendingPanelJob = panelPowerJob?.isActive == true
            panelPowerJob?.cancel()
            panelPowerJob = null
            logJob?.cancel()
            logJob = null
            unregisterScreenWakeReceiver()
            restoreHardwareDisplayPower(force = hadPendingPanelJob)
            releaseKeepAliveWakeLock()
            // 清掉，否则下一轮盖上的瞬间显示的是上一轮的尾句
            latestLog.value = null
            viewModelOwner.stop()
        }

        override fun elapsedRealtime(): Long = SystemClock.elapsedRealtime()
    }

    /**
     * 不可聚焦：返回键与音量键要原样落给系统，屏保不该改变它们的行为
     * KEEP_SCREEN_ON 保持 PowerManager 逻辑唤醒（后台虚拟屏不降帧），物理面板由 Shizuku/Root 硬断电省电
     */
    private fun createLayoutParams(): WindowManager.LayoutParams {
        @Suppress("DEPRECATION")
        val flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
                WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS or
                WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON or
                WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED
        return WindowManager.LayoutParams(
            WindowManager.LayoutParams.MATCH_PARENT,
            WindowManager.LayoutParams.MATCH_PARENT,
            WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            flags,
            // 整屏纯黑，不透明省掉与下层的混合
            PixelFormat.OPAQUE,
        ).apply {
            gravity = Gravity.CENTER
            screenBrightness = DIM_BRIGHTNESS
            layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
    }

    private companion object {
        /** 覆盖三大厂的手势条高度还有余量；解锁条本身离底 56dp，不会被这块挡住 */
        const val GESTURE_EXCLUSION_DP = 120
        const val WAKE_LOCK_TAG = "PetitMeow:RuntimeScreenOffKeepAlive"
        const val WAKE_LOCK_MAX_MS = 12 * 60 * 60 * 1000L
        val POWER_CALL_TIMEOUT = 3.seconds
    }
}

internal fun resetScreenSaverWindowParams(params: WindowManager.LayoutParams) {
    params.screenBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE
    params.flags = params.flags and WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON.inv()
}

internal interface ScreenSaverWindowHost<V : Any> {
    fun createView(onUnlock: () -> Unit, onBrightnessChange: (Float) -> Unit): V
    fun addView(view: V)
    fun setBrightness(view: V, value: Float)
    fun resetWindowParams(view: V)
    fun removeView(view: V)
    fun isAttachedToWindow(view: V): Boolean
    fun doOnWindowDetached(view: V, action: () -> Unit): () -> Unit
    fun postOnMainQueue(action: () -> Unit): Boolean
    fun onShown()
    fun onHidden()
    fun elapsedRealtime(): Long
}

internal class ScreenSaverOverlayCoordinator<V : Any>(
    private val host: ScreenSaverWindowHost<V>,
    private val mainDispatcher: CoroutineDispatcher = Dispatchers.Main.immediate,
    private val detachTimeoutMs: Long = DETACH_TIMEOUT_MS,
) {
    private var activeView: V? = null
    private var pendingDetach: CompletableDeferred<Unit>? = null

    private val _showing = MutableStateFlow(false)
    val showing: StateFlow<Boolean> = _showing.asStateFlow()

    fun isShowing(): Boolean = _showing.value

    suspend fun show(): Boolean = withContext(mainDispatcher) { showInternal() }

    suspend fun hide() {
        val detach = withContext(mainDispatcher) {
            hideInternal() ?: pendingDetach
        } ?: return

        val completed = withTimeoutOrNull(detachTimeoutMs) {
            detach.await()
            true
        } ?: false
        if (!completed) {
            Timber.w("ScreenSaver: timed out waiting for window detach after %dms", detachTimeoutMs)
            withContext(mainDispatcher) {
                if (pendingDetach === detach) pendingDetach = null
            }
        }
    }

    internal fun showInternal(): Boolean {
        if (_showing.value) return true

        var view: V? = null
        var added = false
        try {
            val created = host.createView(
                onUnlock = { hideInternal() },
                onBrightnessChange = ::setBrightness,
            )
            view = created
            host.addView(created)
            added = true
            activeView = created
            host.onShown()
            _showing.value = true
            Timber.i("ScreenSaver: shown")
        } catch (e: Exception) {
            Timber.e(e, "Failed to show screen saver overlay")
            if (added) {
                activeView = view
                hideInternal()
            } else {
                activeView = null
                _showing.value = false
            }
        }
        return _showing.value
    }

    internal fun setBrightness(value: Float) {
        val view = activeView ?: return
        runCatching { host.setBrightness(view, value) }
            .onFailure { Timber.w(it, "ScreenSaver: update brightness failed") }
    }

    internal fun hideInternal(): CompletableDeferred<Unit>? {
        val view = activeView ?: return null
        activeView = null

        val startedAt = host.elapsedRealtime()
        val attached = host.isAttachedToWindow(view)
        Timber.i("ScreenSaver: hide requested (attached=%s)", attached)

        val detach = CompletableDeferred<Unit>()
        pendingDetach = detach

        fun completeDetach(reason: String) {
            if (detach.complete(Unit)) {
                if (pendingDetach === detach) pendingDetach = null
                val elapsed = (host.elapsedRealtime() - startedAt).coerceAtLeast(0L)
                Timber.i("ScreenSaver: detached (%s, %dms)", reason, elapsed)
            }
        }

        var unregisterDetach: (() -> Unit)? = null
        if (attached) {
            unregisterDetach = host.doOnWindowDetached(view) {
                // 早于 mWindowSession.remove()，再 post 一次等 remove RPC 返回
                if (!host.postOnMainQueue { completeDetach("window_detached") }) {
                    completeDetach("window_detached_no_post")
                }
            }
        }

        try {
            runCatching { host.onHidden() }
                .onFailure { Timber.w(it, "ScreenSaver: lifecycle teardown failed") }
            runCatching { host.resetWindowParams(view) }
                .onFailure { Timber.w(it, "ScreenSaver: reset layout params before remove failed") }
            host.removeView(view)
            if (!attached) {
                // 首帧前未 attach 不会触发 detach 回调，同步 post 排在 MSG_DIE 后
                if (!host.postOnMainQueue { completeDetach("not_attached_post") }) {
                    completeDetach("not_attached_immediate")
                }
            }
        } catch (e: Exception) {
            unregisterDetach?.invoke()
            Timber.e(e, "Failed to hide screen saver overlay")
            completeDetach("remove_failed")
        } finally {
            _showing.value = false
        }

        return detach
    }

    companion object {
        internal const val DETACH_TIMEOUT_MS = 500L
    }
}
