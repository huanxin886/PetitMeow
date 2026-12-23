package com.aliothmoon.maafw.overlay.screensaver

import android.content.Context
import android.graphics.PixelFormat
import android.graphics.Rect
import android.os.Build
import android.os.PowerManager
import android.provider.Settings
import android.view.Gravity
import android.view.WindowManager
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.platform.ComposeView
import androidx.lifecycle.setViewTreeLifecycleOwner
import androidx.lifecycle.setViewTreeViewModelStoreOwner
import androidx.savedstate.setViewTreeSavedStateRegistryOwner
import com.aliothmoon.maafw.overlay.OverlayViewModelOwner
import com.aliothmoon.maafw.runner.ScreenSaverShow
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.theme.MaaFwTheme
import com.aliothmoon.maafw.theme.ThemeStyle
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

/**
 * 内置纯黑 OLED 屏保管理器（支持后台与前台/无障碍双模式）。
 *
 * 与 [ScreenSaverOverlayManager] 的核心差异：
 * - 绝不调用 `setDisplayPowerSync(false)` 切断硬件面板电源，而是通过 `FLAG_KEEP_SCREEN_ON` + 最低亮度
 *   （`0.01f`）+ 纯黑 `#000000` 全屏遮罩防止 OEM ROM 在熄屏后拦截触控注入或降频挂起虚拟屏；
 * - 具备悬浮窗权限时挂载为 `TYPE_APPLICATION_OVERLAY` 全屏覆盖层；未授予悬浮窗权限（或 OEM 拒挂）时
 *   自动激活 [inAppFallbackActive]，由宿主 `AppRoot` 在 Activity 窗口内全屏绘制同一 [PureBlackScreensaverContent]。
 */
class PureBlackScreensaverManager(
    private val context: Context,
    private val appSettings: AppSettingsGateway? = null,
    private val onBeforeShow: suspend () -> Unit = {},
) {

    private val windowManager = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
    private val powerManager = context.getSystemService(Context.POWER_SERVICE) as? PowerManager
    private val scope = CoroutineScope(Dispatchers.Main + SupervisorJob())

    /** 独立生命周期宿主，避免与控制层浮窗或硬件熄屏屏保共用导致 Lifecycle 互相覆盖。 */
    private val viewModelOwner = OverlayViewModelOwner()

    private var composeView: ComposeView? = null
    private var wakeLock: PowerManager.WakeLock? = null

    private val _isShowing = MutableStateFlow(false)
    val isShowing: StateFlow<Boolean> = _isShowing.asStateFlow()

    /** 无悬浮窗权限或挂载失败时的应用内全屏兜底开关，由 `AppRoot` 观察并渲染全屏纯黑遮罩。 */
    private val _inAppFallbackActive = MutableStateFlow(false)
    val inAppFallbackActive: StateFlow<Boolean> = _inAppFallbackActive.asStateFlow()

    suspend fun show(): ScreenSaverShow = withContext(Dispatchers.Main.immediate) {
        if (_isShowing.value) return@withContext ScreenSaverShow.ALREADY_SHOWN
        // 先互斥关闭硬件熄屏屏保，避免双层全屏 Overlay 叠窗或残留硬件关屏状态
        onBeforeShow()

        if (Settings.canDrawOverlays(context)) {
            val view = createView()
            val added = runCatching { windowManager.addView(view, createLayoutParams()) }
                .onFailure { Timber.w(it, "Pure-black overlay addView failed; falling back to in-app cover") }
                .isSuccess
            if (added) {
                composeView = view
                viewModelOwner.start()
                acquireKeepAliveWakeLock()
                _inAppFallbackActive.value = false
                _isShowing.value = true
                Timber.d("Pure-black screensaver overlay shown")
                return@withContext ScreenSaverShow.SHOWN
            }
        }

        // 未授予悬浮窗权限或系统拒绝挂载时退回应用内全屏纯黑遮罩，确保始终可用
        activateInAppFallback()
        ScreenSaverShow.SHOWN
    }

    suspend fun hide() = withContext(Dispatchers.Main.immediate) {
        val view = composeView
        composeView = null
        val wasActive = _isShowing.value || _inAppFallbackActive.value || view != null
        _isShowing.value = false
        _inAppFallbackActive.value = false
        releaseKeepAliveWakeLock()
        if (view != null) {
            viewModelOwner.stop()
            runCatching { windowManager.removeView(view) }
                .onFailure { Timber.e(it, "Failed to remove pure-black screensaver overlay") }
        }
        if (wasActive) {
            Timber.d("Pure-black screensaver dismissed")
        }
    }

    private fun activateInAppFallback() {
        acquireKeepAliveWakeLock()
        _inAppFallbackActive.value = true
        _isShowing.value = true
        Timber.d("Pure-black screensaver in-app fallback activated")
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
        }.onFailure { Timber.w(it, "Failed to acquire pure-black screensaver WakeLock") }
    }

    private fun releaseKeepAliveWakeLock() {
        runCatching {
            wakeLock?.let { lock ->
                if (lock.isHeld) lock.release()
            }
        }.onFailure { Timber.w(it, "Failed to release pure-black screensaver WakeLock") }
    }

    private fun createView(): ComposeView = ComposeView(context).apply {
        setViewTreeLifecycleOwner(viewModelOwner)
        setViewTreeViewModelStoreOwner(viewModelOwner)
        setViewTreeSavedStateRegistryOwner(viewModelOwner)
        setContent {
            val themeStyle = appSettings?.themeStyle?.collectAsState()?.value ?: ThemeStyle.DEFAULT
            MaaFwTheme(themeStyle = themeStyle, darkTheme = true) {
                PureBlackScreensaverContent(
                    onExit = { scope.launch { hide() } },
                )
            }
        }
        // 排除底部系统手势区，避免上滑/边缘返回手势与双击检测互相干扰
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            addOnLayoutChangeListener { v, _, _, _, _, _, _, _, _ ->
                val excluded = (v.resources.displayMetrics.density * GESTURE_EXCLUSION_DP).toInt()
                v.systemGestureExclusionRects =
                    listOf(Rect(0, (v.height - excluded).coerceAtLeast(0), v.width, v.height))
            }
        }
    }

    /**
     * 不可聚焦以原样放行音量键与返回键；保持 `FLAG_KEEP_SCREEN_ON` 避免系统熄屏挂起任务，
     * 仅压低窗口亮度至 0.01f 并配合纯黑 OLED 画面实现低功耗保活。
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
            PixelFormat.OPAQUE,
        ).apply {
            gravity = Gravity.CENTER
            screenBrightness = DIM_BRIGHTNESS
            layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
    }

    companion object {
        /** 0f 在部分 OEM ROM 上表示「跟随系统亮度」，使用最小正值确保压暗生效。 */
        const val DIM_BRIGHTNESS = 0.01f
        private const val GESTURE_EXCLUSION_DP = 120
        private const val WAKE_LOCK_TAG = "PetitMeow:PureBlackScreensaverKeepAlive"
        private const val WAKE_LOCK_MAX_MS = 12 * 60 * 60 * 1000L
    }
}
