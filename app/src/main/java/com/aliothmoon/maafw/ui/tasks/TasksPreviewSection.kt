package com.aliothmoon.maafw.ui.tasks

// 与 material3.Surface 同名，用别名区分
import android.view.Surface as PlatformSurface
import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.graphics.Rect
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.MotionEvent
import android.view.WindowManager
import androidx.annotation.StringRes
import androidx.activity.compose.BackHandler
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.compose.foundation.background
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.OndemandVideo
import androidx.compose.material.icons.outlined.Smartphone
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.movableContentOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.ui.Alignment
import androidx.compose.ui.draw.clip
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.changedToDownIgnoreConsumed
import androidx.compose.ui.input.pointer.changedToUpIgnoreConsumed
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChangedIgnoreConsumed
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.layout.boundsInWindow
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.privileged.WatchdogState
import com.aliothmoon.maafw.runner.DisplayResolution
import com.aliothmoon.maafw.runner.GameFpsSourceKind
import com.aliothmoon.maafw.runner.MAX_PREVIEW_CONTACTS
import com.aliothmoon.maafw.runner.PreviewTouchMarker
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.session.PreviewTouchAction
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.settings.PreviewSmoothnessMode
import com.aliothmoon.maafw.settings.PreviewStatusSnapshot
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaCardSurface
import com.aliothmoon.maafw.ui.components.MaaPreviewSurface
import com.aliothmoon.maafw.ui.components.MaaTouchOverlay
import com.aliothmoon.maafw.ui.components.PREVIEW_HIGH_TARGET_FRAME_RATE_HZ
import com.aliothmoon.maafw.ui.components.PREVIEW_TARGET_FRAME_RATE_HZ
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.pip.LocalIsInPip
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import org.koin.core.context.GlobalContext
import kotlin.math.roundToInt

/**
 * 预览面做成 movableContent：在内嵌卡片与全屏宿主之间搬家时复用同一份组合状态
 *
 * 「已上报哪个 Surface」的判重状态放在 movableContent **外层**：
 * SurfaceView 搬家时必然走一轮 detach/attach，surfaceDestroyed 与 surfaceCreated 成对触发，
 * 判重状态若放在里面会跟着一起搬，拿不准新旧 Surface 的对应关系
 *
 * 闭包里读到的值必须走 rememberUpdatedState：movableContentOf 只创建一次，直接捕获会永远停在首帧
 */
@Composable
internal fun rememberMovablePreview(
    resolution: DisplayResolution,
    /** 传取值而不是值：一次滑动几十个触点，在 AppRoot 那层读会把整棵树按触摸频率重组 */
    markers: () -> List<PreviewTouchMarker>,
    fps: () -> Float?,
    surfaceEpoch: () -> Int,
    onSurfaceCreated: () -> Unit,
    onSurfaceAvailable: (PlatformSurface) -> Unit,
    onSurfaceDestroyed: () -> Unit,
    fpsSource: (() -> GameFpsSourceKind)? = null,
): @Composable () -> Unit {
    val currentResolution by rememberUpdatedState(resolution)
    val currentMarkers by rememberUpdatedState(markers)
    val currentFps by rememberUpdatedState(fps)
    val currentFpsSource by rememberUpdatedState(fpsSource)
    val currentSurfaceEpoch by rememberUpdatedState(surfaceEpoch)
    val currentCreated by rememberUpdatedState(onSurfaceCreated)
    val currentAvailable by rememberUpdatedState(onSurfaceAvailable)
    val currentDestroyed by rememberUpdatedState(onSurfaceDestroyed)
    var lastSentSurface by remember { mutableStateOf<PlatformSurface?>(null) }
    return remember {
        movableContentOf {
            val sessionVm = rememberOptionalSessionViewModel()
            val smoothnessMode = sessionVm?.previewSmoothnessMode?.collectAsStateWithLifecycle()?.value
                ?: PreviewSmoothnessMode.OFF
            val surfaceTargetHz = if (smoothnessMode == PreviewSmoothnessMode.OPTICAL_FLOW_120FPS) {
                PREVIEW_HIGH_TARGET_FRAME_RATE_HZ
            } else {
                PREVIEW_TARGET_FRAME_RATE_HZ
            }
            MaaPreviewSurface(
                resolution = currentResolution,
                surfaceEpoch = currentSurfaceEpoch(),
                onSurfaceCreated = { currentCreated() },
                onSurfaceAvailable = { surface ->
                    // surfaceChanged 会重复触发，同一个 Surface 不重复跨进程上报
                    if (lastSentSurface != surface) {
                        lastSentSurface = surface
                        currentAvailable(surface)
                    }
                },
                onSurfaceDestroyed = {
                    lastSentSurface = null
                    currentDestroyed()
                },
                modifier = Modifier.fillMaxSize(),
                targetFrameRateHz = surfaceTargetHz,
            ) {
                // 小窗内不画触摸轨迹：画面已缩到巴掌大，轨迹只会糊住画面（对齐 MaaMeow）
                // 独立成叶子 Composable 并节流高频 MOVE 刷新，避免触点变化牵连 FPS 角标与预览树重组
                if (!LocalIsInPip.current) {
                    PreviewTouchMarkersLayer(
                        markers = { currentMarkers() },
                        resolution = currentResolution,
                        modifier = Modifier.fillMaxSize(),
                    )
                }
                PreviewFpsBadgeLayer(
                    fps = { currentFps() },
                    fpsSource = currentFpsSource,
                )
            }
        }
    }
}

/** 预览角标真实口径格式化：明确区分 SurfaceFlinger 实帧（SF）与 AImageReader 采集帧率（CAP），绝不伪造数值 */
internal fun formatFpsBadgeText(fps: Float, source: GameFpsSourceKind): String {
    val rounded = fps.roundToInt()
    return when (source) {
        GameFpsSourceKind.TASK_FPS -> "$rounded FPS · SF"
        GameFpsSourceKind.FRAME_COUNT -> "$rounded FPS · CAP"
        GameFpsSourceKind.UNKNOWN -> "$rounded FPS"
    }
}

/**
 * 双态预览 FPS 角标格式化：开启稳帧/补帧时如实展示源帧率与生效/降级状态，
 * 绝不把插帧冒充为游戏真实渲染帧率。
 */
internal fun formatDualStateFpsBadgeText(
    fps: Float,
    source: GameFpsSourceKind,
    mode: PreviewSmoothnessMode,
    status: PreviewStatusSnapshot?,
    interpTag: String,
    pacingTag: String,
    touchTag: String,
    thermalTag: String,
    degradedTag: String,
): String {
    if (mode == PreviewSmoothnessMode.OFF || status == null) {
        return formatFpsBadgeText(fps, source)
    }
    val rounded = fps.roundToInt()
    return when {
        status.touchActive -> "$rounded FPS · $touchTag"
        status.thermalCritical || (status.thermalThrottle && mode.isOpticalFlow) ->
            "$rounded FPS · $thermalTag"
        status.isDegraded -> "$rounded FPS · $degradedTag"
        status.isOpticalFlowActive -> {
            val cap = status.effectiveMaxFps.coerceAtLeast(60)
            val maxMult = if (cap >= 90) 4 else 2
            val targetOut = if (rounded > 0 && rounded < cap) {
                val mult = cap / rounded
                if (mult >= 2) (rounded * mult.coerceAtMost(maxMult)).coerceIn(rounded, cap)
                else rounded
            } else {
                rounded
            }
            if (rounded > 0 && targetOut > rounded) "$rounded → $targetOut FPS · $interpTag"
            else formatFpsBadgeText(fps, source)
        }
        status.isPacingActive -> "$rounded FPS · $pacingTag"
        else -> formatFpsBadgeText(fps, source)
    }
}

@Suppress("DEPRECATION")
private fun readCurrentDisplayRefreshRateHz(context: Context): Float {
    val display = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
        runCatching { context.display }.getOrNull()
    } else {
        null
    } ?: (context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager)?.defaultDisplay
    return display?.refreshRate ?: 0f
}

internal const val MARKER_OVERLAY_MOVE_MIN_INTERVAL_MS = 32L

/**
 * 判断触点叠加层是否应立即重组绘制：
 * - 清空、过期收缩、以及任意 DOWN / UP 均零延迟立即绘制；
 * - 连续纯 MOVE 触点按 [minMoveIntervalMs]（默认 32ms ≈ 30Hz）节流，防止 120–240Hz 手指滑动拖垮 UI 线程。
 */
internal fun shouldPublishMarkersToOverlay(
    previous: List<PreviewTouchMarker>,
    next: List<PreviewTouchMarker>,
    elapsedSinceLastPublishMs: Long,
    minMoveIntervalMs: Long = MARKER_OVERLAY_MOVE_MIN_INTERVAL_MS,
): Boolean {
    if (next.isEmpty()) return previous.isNotEmpty()
    if (previous.isEmpty()) return true
    if (next === previous) return false
    val prevLast = previous.last()
    val nextLast = next.last()
    if (next.size == previous.size && nextLast.id == prevLast.id) return false
    if (next.size < previous.size || nextLast.action != MotionEvent.ACTION_MOVE) return true
    return elapsedSinceLastPublishMs >= minMoveIntervalMs
}

@Composable
private fun PreviewTouchMarkersLayer(
    markers: () -> List<PreviewTouchMarker>,
    resolution: DisplayResolution,
    modifier: Modifier = Modifier,
) {
    val currentMarkers by rememberUpdatedState(markers)
    var displayed by remember { mutableStateOf(currentMarkers()) }
    LaunchedEffect(Unit) {
        var lastPublishMs = 0L
        var pendingTail: List<PreviewTouchMarker>? = null
        var tailJob: Job? = null
        snapshotFlow { currentMarkers() }.collect { latest ->
            val now = SystemClock.uptimeMillis()
            val elapsed = now - lastPublishMs
            if (shouldPublishMarkersToOverlay(displayed, latest, elapsed)) {
                tailJob?.cancel()
                tailJob = null
                pendingTail = null
                displayed = latest
                lastPublishMs = now
            } else {
                pendingTail = latest
                if (tailJob?.isActive != true) {
                    val waitMs = (MARKER_OVERLAY_MOVE_MIN_INTERVAL_MS - elapsed).coerceAtLeast(1L)
                    tailJob = launch {
                        delay(waitMs)
                        val tail = pendingTail ?: return@launch
                        pendingTail = null
                        displayed = tail
                        lastPublishMs = SystemClock.uptimeMillis()
                    }
                }
            }
        }
    }
    MaaTouchOverlay(
        markers = displayed,
        resolution = resolution,
        modifier = modifier,
    )
}

@Composable
private fun PreviewFpsBadgeLayer(
    fps: () -> Float?,
    fpsSource: (() -> GameFpsSourceKind)?,
) {
    val context = LocalContext.current
    val isInPip = LocalIsInPip.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val sessionVm = rememberOptionalSessionViewModel()
    val observedSource = sessionVm?.gameFpsSource?.collectAsStateWithLifecycle()?.value
    val smoothnessMode = sessionVm?.previewSmoothnessMode?.collectAsStateWithLifecycle()?.value
        ?: PreviewSmoothnessMode.OFF
    val previewStatus = sessionVm?.previewStatus?.collectAsStateWithLifecycle()?.value
    val source = fpsSource?.invoke() ?: observedSource ?: GameFpsSourceKind.UNKNOWN

    // 同步宿主屏幕真实刷新率（含 LTPO 动态变化）与 PiP/隐藏生命周期到特权端原生守卫
    LaunchedEffect(sessionVm, context, isInPip) {
        if (sessionVm != null) {
            val hz = readCurrentDisplayRefreshRateHz(context)
            if (hz > 0f) sessionVm.updatePreviewDisplayRefreshRateHz(hz)
            sessionVm.updatePreviewPipOrHidden(isInPip)
        }
    }
    DisposableEffect(sessionVm, context, lifecycleOwner, isInPip) {
        if (sessionVm == null) {
            onDispose { }
        } else {
            val displayManager = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
            val displayListener = object : DisplayManager.DisplayListener {
                override fun onDisplayAdded(displayId: Int) = Unit
                override fun onDisplayRemoved(displayId: Int) = Unit
                override fun onDisplayChanged(displayId: Int) {
                    val hz = readCurrentDisplayRefreshRateHz(context)
                    if (hz > 0f) sessionVm.updatePreviewDisplayRefreshRateHz(hz)
                }
            }
            displayManager?.registerDisplayListener(displayListener, Handler(Looper.getMainLooper()))
            val observer = LifecycleEventObserver { _, event ->
                when (event) {
                    Lifecycle.Event.ON_RESUME -> {
                        val hz = readCurrentDisplayRefreshRateHz(context)
                        if (hz > 0f) sessionVm.updatePreviewDisplayRefreshRateHz(hz)
                        sessionVm.updatePreviewPipOrHidden(isInPip)
                    }
                    Lifecycle.Event.ON_PAUSE, Lifecycle.Event.ON_STOP -> {
                        sessionVm.updatePreviewPipOrHidden(true)
                    }
                    else -> Unit
                }
            }
            lifecycleOwner.lifecycle.addObserver(observer)
            onDispose {
                displayManager?.unregisterDisplayListener(displayListener)
                lifecycleOwner.lifecycle.removeObserver(observer)
            }
        }
    }

    val interpTag = stringResource(R.string.preview_fps_tag_interp)
    val pacingTag = stringResource(R.string.preview_fps_tag_pacing)
    val touchTag = stringResource(R.string.preview_fps_tag_touch)
    val thermalTag = stringResource(R.string.preview_fps_tag_thermal)
    val degradedTag = stringResource(R.string.preview_fps_tag_degraded)

    fps()?.let { value ->
        Box(
            modifier = Modifier.fillMaxSize(),
            contentAlignment = Alignment.TopStart,
        ) {
            Text(
                text = formatDualStateFpsBadgeText(
                    fps = value,
                    source = source,
                    mode = smoothnessMode,
                    status = previewStatus,
                    interpTag = interpTag,
                    pacingTag = pacingTag,
                    touchTag = touchTag,
                    thermalTag = thermalTag,
                    degradedTag = degradedTag,
                ),
                color = Color.White.copy(alpha = 0.85f),
                style = MaterialTheme.typography.labelSmall,
                modifier = Modifier
                    .padding(6.dp)
                    .background(Color.Black.copy(alpha = 0.35f), RoundedCornerShape(4.dp))
                    .padding(horizontal = 5.dp, vertical = 2.dp),
            )
        }
    }
}

/**
 * 虚拟屏实时预览的内嵌宿主；画面本身不进 RunnerState/RunnerEvent（docs/android-ui-contract.md §10）
 * [content] 为 null 表示项目未就绪或画面已搬去全屏，两种情况都显示占位
 */
@Composable
internal fun LivePreview(
    resolution: DisplayResolution?,
    running: Boolean,
    watchdogState: WatchdogState,
    content: (@Composable () -> Unit)?,
    onEnterFullscreen: () -> Unit,
    // 高度受限的宿主区域，由调用方用 weight 给出；卡片在其内按预览分辨率等比缩到最大并居中，
    // 横屏时不再整幅吃满宽度挤掉任务列表（对齐 MaaMeow VirtualDisplayPreview 的缩放）
    modifier: Modifier = Modifier,
    /** 卡片在 window 中的位置，给画中画的进入动画用 */
    onBoundsChanged: ((Rect?) -> Unit)? = null,
    canMigrateToPrimary: Boolean? = null,
    onMigrateToPrimary: (() -> Unit)? = null,
) {
    val sessionVm = rememberOptionalSessionViewModel()
    val sessionState = sessionVm?.uiState?.collectAsStateWithLifecycle()?.value
    val showMigrateAction = !LocalIsInPip.current && (
        canMigrateToPrimary ?: sessionState?.let {
            canShowMigrateToPrimaryButton(
                backend = it.remoteAccess.configuredBackend,
                privilegedConnected = it.privilegedServiceConnected,
                running = running,
                watchdogState = watchdogState,
            )
        } ?: false
    )
    val triggerMigrate: () -> Unit = onMigrateToPrimary ?: {
        sessionVm?.onIntent(SessionIntent.MigrateToPrimaryForManualPlay)
    }
    // 尺寸靠 aspectRatio 算而不是 BoxWithConstraints：后者是 SubcomposeLayout，
    // 测量期的首次组合撞上 movableContent 搬家会拿到已停用的节点（Apply is called on
    // deactivated node），翻页动画强制 remeasure 时必崩。matchHeightConstraintsFirst
    // 先按高度定、放不下再回退按宽度，与原先那个分支等价
    Box(modifier = modifier, contentAlignment = Alignment.Center) {
        val aspect = resolution?.aspectRatio ?: (16f / 9f)
        val cardModifier = Modifier.aspectRatio(aspect, matchHeightConstraintsFirst = true)
        val boundsReporting = Modifier.onGloballyPositioned {
            onBoundsChanged?.invoke(it.boundsInWindow().let { rect ->
                Rect(rect.left.toInt(), rect.top.toInt(), rect.right.toInt(), rect.bottom.toInt())
            })
        }
        if (content == null) {
            MaaCardSurface(modifier = cardModifier.then(boundsReporting)) {
                Box(Modifier.fillMaxSize()) {
                    LivePreviewIdleArt()
                    if (showMigrateAction) {
                        MigrateToPrimaryPillButton(
                            onClick = triggerMigrate,
                            modifier = Modifier
                                .align(Alignment.BottomEnd)
                                .padding(MaaDesignTokens.Spacing.sm),
                        )
                    }
                }
            }
            return@Box
        }
        // 点击挂在 Surface 外层，高亮不归它的圆角裁，得带上同一形状
        MaaCardSurface(
            modifier = cardModifier.then(boundsReporting)
                .maaClickable(shape = MaterialTheme.shapes.medium, onClick = onEnterFullscreen),
        ) {
            Box(Modifier.fillMaxSize()) {
                content()
                WatchdogStatusBadge(
                    status = resolvePreviewBadgeStatus(watchdogState, running),
                    modifier = Modifier
                        .align(Alignment.TopEnd)
                        .padding(MaaDesignTokens.Spacing.sm),
                )
                if (showMigrateAction) {
                    MigrateToPrimaryPillButton(
                        onClick = triggerMigrate,
                        modifier = Modifier
                            .align(Alignment.BottomEnd)
                            .padding(MaaDesignTokens.Spacing.sm),
                    )
                }
            }
        }
    }
}

/**
 * 预览页「切回主屏手操」按钮的门控条件：
 * 仅在 Root/Shizuku 特权后端已连接、未跑自动任务且后台虚拟屏存在活跃应用（READY）时开放，
 * 严守后台自动运行期绝不触碰 Display #0 的隔离铁律。
 */
internal fun canShowMigrateToPrimaryButton(
    backend: RemoteBackend,
    privilegedConnected: Boolean,
    running: Boolean,
    watchdogState: WatchdogState,
): Boolean = backend.isPrivileged &&
    privilegedConnected &&
    !running &&
    watchdogState == WatchdogState.READY

internal fun canShowMigrateToPrimaryButton(state: SessionUiState): Boolean =
    canShowMigrateToPrimaryButton(
        backend = state.remoteAccess.configuredBackend,
        privilegedConnected = state.privilegedServiceConnected,
        running = state.runner.phase.isBusy,
        watchdogState = state.watchdogState,
    )

@Composable
private fun rememberOptionalSessionViewModel(): SessionViewModel? = remember {
    runCatching { GlobalContext.getOrNull()?.getOrNull<SessionViewModel>() }.getOrNull()
}

@Composable
private fun MigrateToPrimaryPillButton(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(
        onClick = onClick,
        modifier = modifier,
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
        color = Color.Black.copy(alpha = 0.62f),
        contentColor = Color.White,
    ) {
        Row(
            modifier = Modifier.padding(
                horizontal = MaaDesignTokens.Spacing.sm,
                vertical = MaaDesignTokens.Spacing.xs,
            ),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Icon(
                imageVector = Icons.Outlined.Smartphone,
                contentDescription = null,
                tint = Color.White,
                modifier = Modifier.size(MaaDesignTokens.IconSize.xs),
            )
            Text(
                text = stringResource(R.string.preview_action_migrate_primary),
                style = MaterialTheme.typography.labelSmall,
                color = Color.White,
                maxLines = 1,
            )
        }
    }
}

internal enum class PreviewBadgeStatus {
    RUNNING,
    APP_STOPPED,
    DISPLAY_DRIFT,
    READY,
    IDLE,
}

// 结合 running 消掉 2s 看门狗轮询滞后：刚开跑不等首拍即显示绿点，刚停下也不残留绿点或旧坏态
internal fun resolvePreviewBadgeStatus(state: WatchdogState, running: Boolean): PreviewBadgeStatus = when {
    !running -> if (state == WatchdogState.READY) PreviewBadgeStatus.READY else PreviewBadgeStatus.IDLE
    state == WatchdogState.APP_DIED -> PreviewBadgeStatus.APP_STOPPED
    state == WatchdogState.DISPLAY_DRIFT -> PreviewBadgeStatus.DISPLAY_DRIFT
    else -> PreviewBadgeStatus.RUNNING
}

@Composable
private fun WatchdogStatusBadge(status: PreviewBadgeStatus, modifier: Modifier = Modifier) {
    // 配色、尺寸与文案对齐 MaaMeow VirtualDisplayPreview 右上角状态胶囊；两种坏结局同为红，文字区分指向
    val (dotColor, label) = when (status) {
        PreviewBadgeStatus.RUNNING ->
            Color(0xFF4CAF50) to stringResource(R.string.virtual_display_task_running)
        PreviewBadgeStatus.APP_STOPPED ->
            Color(0xFFF44336) to stringResource(R.string.virtual_display_game_stopped)
        PreviewBadgeStatus.DISPLAY_DRIFT ->
            Color(0xFFF44336) to stringResource(R.string.virtual_display_app_drifted)
        PreviewBadgeStatus.READY ->
            Color(0xFF2196F3) to stringResource(R.string.virtual_display_ready)
        PreviewBadgeStatus.IDLE ->
            Color(0xFF9E9E9E) to stringResource(R.string.virtual_display_idle)
    }
    Row(
        modifier = modifier
            .background(Color.Black.copy(alpha = 0.5f), RoundedCornerShape(MaaDesignTokens.CornerRadius.card))
            .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Box(Modifier.size(MaaDesignTokens.IconSize.dotMd).clip(CircleShape).background(dotColor))
        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
        Text(text = label, style = MaterialTheme.typography.labelSmall, color = Color.White)
    }
}

/**
 * 轻量低帧主屏引导胶囊门控：仅在允许切回主屏（特权已连 + 非运行期 + READY）、
 * 持续检测到手操低帧、非画中画且用户未手动关闭时展示，绝不擅自自动切回主屏。
 */
internal fun shouldShowLowFpsMigrateHint(
    showMigrateAction: Boolean,
    lowFpsHint: Boolean,
    dismissed: Boolean,
    isInPip: Boolean,
): Boolean = !isInPip && showMigrateAction && lowFpsHint && !dismissed

@Composable
private fun LowFpsPrimaryMigrateBanner(
    currentFps: Float?,
    onMigrate: () -> Unit,
    onDismiss: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val fpsInt = currentFps?.takeIf { it > 0f }?.roundToInt()
    val hintText = if (fpsInt != null) {
        stringResource(R.string.preview_low_fps_migrate_hint_fmt, fpsInt)
    } else {
        stringResource(R.string.preview_low_fps_migrate_hint_generic)
    }
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
        color = Color.Black.copy(alpha = 0.74f),
        contentColor = Color.White,
    ) {
        Row(
            modifier = Modifier.padding(
                horizontal = MaaDesignTokens.Spacing.sm,
                vertical = MaaDesignTokens.Spacing.xs,
            ),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Text(
                text = hintText,
                style = MaterialTheme.typography.labelSmall,
                color = Color.White.copy(alpha = 0.92f),
                maxLines = 1,
            )
            Surface(
                onClick = onMigrate,
                shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
                color = MaterialTheme.colorScheme.primary.copy(alpha = 0.9f),
                contentColor = MaterialTheme.colorScheme.onPrimary,
            ) {
                Text(
                    text = stringResource(R.string.preview_low_fps_migrate_action),
                    style = MaterialTheme.typography.labelSmall,
                    modifier = Modifier.padding(
                        horizontal = MaaDesignTokens.Spacing.sm,
                        vertical = MaaDesignTokens.Spacing.xs,
                    ),
                    maxLines = 1,
                )
            }
            IconButton(
                onClick = onDismiss,
                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Close,
                    contentDescription = stringResource(R.string.preview_low_fps_hint_dismiss),
                    tint = Color.White.copy(alpha = 0.8f),
                    modifier = Modifier.size(MaaDesignTokens.IconSize.xs),
                )
            }
        }
    }
}

internal enum class PreviewInteractiveState {
    INTERACTIVE,
    MIGRATED_TO_PRIMARY,
    VIRTUAL_DISPLAY_INACTIVE,
}

/**
 * 判断全屏预览当前是否具备可交互的活跃后台虚拟屏：
 * 利用现有 `SessionUiState` 与 `activeVirtualDisplayId` 识别「未建屏」和「已切主屏/热迁主屏」，
 * 避免用户在无活跃虚拟屏时进入全屏盲点却因 AIDL `oneway` 静默无反馈。
 */
internal fun resolvePreviewInteractiveState(
    runMode: RunMode,
    privilegedConnected: Boolean,
    activeVirtualDisplayId: Int,
    watchdogState: WatchdogState,
    running: Boolean,
    hadActiveVirtualDisplay: Boolean = false,
): PreviewInteractiveState = when {
    runMode != RunMode.BACKGROUND -> PreviewInteractiveState.MIGRATED_TO_PRIMARY
    !privilegedConnected -> PreviewInteractiveState.VIRTUAL_DISPLAY_INACTIVE
    activeVirtualDisplayId > 0 -> PreviewInteractiveState.INTERACTIVE
    running || watchdogState == WatchdogState.READY -> PreviewInteractiveState.INTERACTIVE
    hadActiveVirtualDisplay -> PreviewInteractiveState.MIGRATED_TO_PRIMARY
    else -> PreviewInteractiveState.VIRTUAL_DISPLAY_INACTIVE
}

@StringRes
internal fun resolveInactivePreviewHintRes(state: PreviewInteractiveState): Int = when (state) {
    PreviewInteractiveState.MIGRATED_TO_PRIMARY -> R.string.preview_inactive_migrated_primary
    PreviewInteractiveState.VIRTUAL_DISPLAY_INACTIVE,
    PreviewInteractiveState.INTERACTIVE,
    -> R.string.preview_inactive_no_virtual_display
}

@Composable
private fun PreviewInactiveOverlay(
    state: PreviewInteractiveState,
    onExit: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(
        modifier = modifier.padding(horizontal = MaaDesignTokens.Spacing.lg),
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
        color = Color.Black.copy(alpha = 0.78f),
        contentColor = Color.White,
    ) {
        Column(
            modifier = Modifier.padding(
                horizontal = MaaDesignTokens.Spacing.lg,
                vertical = MaaDesignTokens.Spacing.md,
            ),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Icon(
                imageVector = if (state == PreviewInteractiveState.MIGRATED_TO_PRIMARY) {
                    Icons.Outlined.Smartphone
                } else {
                    Icons.Outlined.OndemandVideo
                },
                contentDescription = null,
                tint = Color.White.copy(alpha = 0.85f),
                modifier = Modifier.size(MaaDesignTokens.IconSize.lg),
            )
            Text(
                text = stringResource(resolveInactivePreviewHintRes(state)),
                style = MaterialTheme.typography.bodyMedium,
                color = Color.White,
                textAlign = TextAlign.Center,
            )
            Surface(
                onClick = onExit,
                shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
                color = MaterialTheme.colorScheme.primary.copy(alpha = 0.9f),
                contentColor = MaterialTheme.colorScheme.onPrimary,
            ) {
                Text(
                    text = stringResource(R.string.tasks_preview_exit_fullscreen),
                    style = MaterialTheme.typography.labelMedium,
                    modifier = Modifier.padding(
                        horizontal = MaaDesignTokens.Spacing.md,
                        vertical = MaaDesignTokens.Spacing.xs,
                    ),
                )
            }
        }
    }
}

/**
 * 全屏宿主；与内嵌卡片共用同一份 movableContent
 *
 * 必须挂在 AppRoot 顶层而不是 pager 里，否则盖不住底部 tab 栏
 * 进出时接管系统栏与屏幕方向，退出时一律还原成进来前的值
 */
@Composable
internal fun FullscreenPreview(
    resolution: DisplayResolution,
    onExit: () -> Unit,
    onTouch: (x: Int, y: Int, action: PreviewTouchAction, contact: Int) -> Unit,
    content: @Composable () -> Unit,
    canMigrateToPrimary: Boolean? = null,
    onMigrateToPrimary: (() -> Unit)? = null,
    lowFpsHintOverride: Boolean? = null,
    activeVirtualDisplayId: Int? = null,
    hadActiveVirtualDisplay: Boolean = false,
    runMode: RunMode? = null,
    privilegedConnected: Boolean? = null,
    watchdogState: WatchdogState? = null,
    running: Boolean? = null,
) {
    val activity = LocalContext.current.findActivity()
    val sessionVm = rememberOptionalSessionViewModel()
    val sessionState = sessionVm?.uiState?.collectAsStateWithLifecycle()?.value
    val observedLowFpsHint = sessionVm?.manualLowFpsHint?.collectAsStateWithLifecycle()?.value ?: false
    val observedFps = sessionVm?.gameFps?.collectAsStateWithLifecycle()?.value
    val lowFpsHint = lowFpsHintOverride ?: observedLowFpsHint
    var lowFpsBannerDismissed by remember { mutableStateOf(false) }
    LaunchedEffect(lowFpsHint) {
        if (!lowFpsHint) lowFpsBannerDismissed = false
    }
    val effectiveRunMode = runMode ?: sessionState?.runMode
    val effectivePrivilegedConnected = privilegedConnected ?: sessionState?.privilegedServiceConnected
    val effectiveWatchdogState = watchdogState ?: sessionState?.watchdogState
    val effectiveRunning = running ?: sessionState?.runner?.phase?.isBusy
    val interactiveState = if (
        activeVirtualDisplayId != null &&
        effectiveRunMode != null &&
        effectivePrivilegedConnected != null &&
        effectiveWatchdogState != null &&
        effectiveRunning != null
    ) {
        resolvePreviewInteractiveState(
            runMode = effectiveRunMode,
            privilegedConnected = effectivePrivilegedConnected,
            activeVirtualDisplayId = activeVirtualDisplayId,
            watchdogState = effectiveWatchdogState,
            running = effectiveRunning,
            hadActiveVirtualDisplay = hadActiveVirtualDisplay,
        )
    } else {
        PreviewInteractiveState.INTERACTIVE
    }
    val showMigrateAction = canMigrateToPrimary ?: sessionState?.let(::canShowMigrateToPrimaryButton) ?: false
    val showLowFpsBanner = interactiveState == PreviewInteractiveState.INTERACTIVE &&
        shouldShowLowFpsMigrateHint(
            showMigrateAction = showMigrateAction,
            lowFpsHint = lowFpsHint,
            dismissed = lowFpsBannerDismissed,
            isInPip = LocalIsInPip.current,
        )
    val triggerMigrate: () -> Unit = onMigrateToPrimary ?: {
        sessionVm?.onIntent(SessionIntent.MigrateToPrimaryForManualPlay)
    }

    DisposableEffect(activity) {
        val controller = activity?.window?.let {
            WindowCompat.getInsetsController(it, it.decorView)
        }
        controller?.hide(WindowInsetsCompat.Type.systemBars())
        controller?.systemBarsBehavior =
            WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        onDispose { controller?.show(WindowInsetsCompat.Type.systemBars()) }
    }

    // 虚拟屏是横的，竖着看只有中间一条；退出时还原用户原本的方向设置
    DisposableEffect(activity) {
        val original = activity?.requestedOrientation
        if (activity?.resources?.configuration?.orientation != Configuration.ORIENTATION_LANDSCAPE) {
            activity?.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        }
        onDispose { if (original != null) activity.requestedOrientation = original }
    }

    BackHandler(onBack = onExit)

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(Color.Black),
        contentAlignment = Alignment.Center,
    ) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .then(
                    if (interactiveState == PreviewInteractiveState.INTERACTIVE) {
                        Modifier.previewTouchInput(resolution, onTouch)
                    } else {
                        Modifier
                    },
                ),
            contentAlignment = Alignment.Center,
        ) {
            content()
        }
        if (interactiveState != PreviewInteractiveState.INTERACTIVE) {
            PreviewInactiveOverlay(
                state = interactiveState,
                onExit = onExit,
                modifier = Modifier.align(Alignment.Center),
            )
        }
        if (showLowFpsBanner) {
            // 置于顶部居中避开双手拇指操作区与左右角标/按钮，非模态不阻挡全屏手操
            LowFpsPrimaryMigrateBanner(
                currentFps = observedFps,
                onMigrate = {
                    onExit()
                    triggerMigrate()
                },
                onDismiss = { lowFpsBannerDismissed = true },
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .padding(top = MaaDesignTokens.Spacing.sm),
            )
        }
        Row(
            modifier = Modifier
                .align(Alignment.TopEnd)
                .padding(MaaDesignTokens.Spacing.sm),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            if (showMigrateAction) {
                MigrateToPrimaryPillButton(
                    onClick = {
                        // 先退出全屏预览恢复方向与系统栏，同时将游戏无损热迁回主屏 Display #0
                        onExit()
                        triggerMigrate()
                    },
                )
            }
            IconButton(onClick = onExit) {
                Icon(
                    imageVector = Icons.Outlined.Close,
                    contentDescription = stringResource(R.string.tasks_preview_exit_fullscreen),
                    tint = Color.White,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
            }
        }
    }
}

/**
 * 手操 `ACTION_MOVE` 输入侧帧间合并器（按 `contact` 隔离）：
 * - `DOWN` / `UP` 零延迟立即透出，并在发射前按序 flush 挂起位移以严守多指因果顺序；
 * - 同指连续 `MOVE` 滤除换算后 0 像素微颤，并在 [minIntervalMs]（默认 16ms ≈ 60Hz）窗口内合并为最新坐标；
 * - 停手时由调用方在 [nextFlushDelayMs] 到期后调 [flushDue] 补发尾帧，不吞终点。
 */
internal class PreviewTouchMoveCoalescer(
    private val minIntervalMs: Long = DEFAULT_MOVE_COALESCE_INTERVAL_MS,
    private val emit: (x: Int, y: Int, action: PreviewTouchAction, contact: Int) -> Unit,
) {
    private val lastSentX = IntArray(MAX_PREVIEW_CONTACTS) { UNSET_COORD }
    private val lastSentY = IntArray(MAX_PREVIEW_CONTACTS) { UNSET_COORD }
    private val lastMoveSentAtMs = LongArray(MAX_PREVIEW_CONTACTS) { UNSET_TIME }
    private val pendingMoves = LinkedHashMap<Int, IntOffset>()

    fun onDown(contact: Int, x: Int, y: Int, nowMs: Long) {
        flushAllPending(nowMs)
        pendingMoves.remove(contact)
        recordSent(contact, x, y, nowMs)
        emit(x, y, PreviewTouchAction.Down, contact)
    }

    fun onMove(contact: Int, x: Int, y: Int, nowMs: Long) {
        if (contact !in 0 until MAX_PREVIEW_CONTACTS) {
            emit(x, y, PreviewTouchAction.Move, contact)
            return
        }
        val existingPending = pendingMoves[contact]
        if (existingPending != null && existingPending.x == x && existingPending.y == y) {
            return
        }
        if (existingPending == null && lastSentX[contact] == x && lastSentY[contact] == y) {
            return
        }
        val lastAt = lastMoveSentAtMs[contact]
        val due = lastAt == UNSET_TIME || (nowMs - lastAt) >= minIntervalMs
        if (due) {
            pendingMoves.remove(contact)
            if (lastSentX[contact] != x || lastSentY[contact] != y) {
                recordSent(contact, x, y, nowMs)
                emit(x, y, PreviewTouchAction.Move, contact)
            }
        } else {
            pendingMoves[contact] = IntOffset(x, y)
        }
    }

    fun onUp(contact: Int, x: Int, y: Int, nowMs: Long) {
        // 先按到达顺序刷出挂起位移（同指若挂起坐标与 UP 相同则省去冗余 MOVE）
        if (pendingMoves.isNotEmpty()) {
            val iterator = pendingMoves.entries.iterator()
            while (iterator.hasNext()) {
                val (pendingContact, pos) = iterator.next()
                iterator.remove()
                val redundantBeforeUp = pendingContact == contact && pos.x == x && pos.y == y
                if (!redundantBeforeUp && (lastSentX[pendingContact] != pos.x || lastSentY[pendingContact] != pos.y)) {
                    recordSent(pendingContact, pos.x, pos.y, nowMs)
                    emit(pos.x, pos.y, PreviewTouchAction.Move, pendingContact)
                }
            }
        }
        resetContact(contact)
        emit(x, y, PreviewTouchAction.Up, contact)
    }

    fun nextFlushDelayMs(nowMs: Long): Long? {
        if (pendingMoves.isEmpty()) return null
        var minRemaining = Long.MAX_VALUE
        for (contact in pendingMoves.keys) {
            val lastAt = lastMoveSentAtMs[contact]
            val remaining = if (lastAt == UNSET_TIME) 0L else (lastAt + minIntervalMs - nowMs).coerceAtLeast(0L)
            if (remaining < minRemaining) minRemaining = remaining
        }
        return minRemaining
    }

    fun flushDue(nowMs: Long) {
        if (pendingMoves.isEmpty()) return
        val iterator = pendingMoves.entries.iterator()
        while (iterator.hasNext()) {
            val (contact, pos) = iterator.next()
            val lastAt = lastMoveSentAtMs[contact]
            if (lastAt == UNSET_TIME || (nowMs - lastAt) >= minIntervalMs) {
                iterator.remove()
                if (lastSentX[contact] != pos.x || lastSentY[contact] != pos.y) {
                    recordSent(contact, pos.x, pos.y, nowMs)
                    emit(pos.x, pos.y, PreviewTouchAction.Move, contact)
                }
            }
        }
    }

    fun clearPending() {
        pendingMoves.clear()
        lastSentX.fill(UNSET_COORD)
        lastSentY.fill(UNSET_COORD)
        lastMoveSentAtMs.fill(UNSET_TIME)
    }

    private fun flushAllPending(nowMs: Long) {
        if (pendingMoves.isEmpty()) return
        val iterator = pendingMoves.entries.iterator()
        while (iterator.hasNext()) {
            val (contact, pos) = iterator.next()
            iterator.remove()
            if (lastSentX[contact] != pos.x || lastSentY[contact] != pos.y) {
                recordSent(contact, pos.x, pos.y, nowMs)
                emit(pos.x, pos.y, PreviewTouchAction.Move, contact)
            }
        }
    }

    private fun recordSent(contact: Int, x: Int, y: Int, nowMs: Long) {
        if (contact !in 0 until MAX_PREVIEW_CONTACTS) return
        lastSentX[contact] = x
        lastSentY[contact] = y
        lastMoveSentAtMs[contact] = nowMs
    }

    private fun resetContact(contact: Int) {
        if (contact !in 0 until MAX_PREVIEW_CONTACTS) return
        lastSentX[contact] = UNSET_COORD
        lastSentY[contact] = UNSET_COORD
        lastMoveSentAtMs[contact] = UNSET_TIME
    }

    companion object {
        const val DEFAULT_MOVE_COALESCE_INTERVAL_MS = 16L
        private const val UNSET_COORD = Int.MIN_VALUE
        private const val UNSET_TIME = Long.MIN_VALUE
    }
}

/**
 * 逐个 pointer 上报，多指同时按下各走各的 contact
 *
 * 不走手势识别器：它们只跟一根手指，且要等 touch slop 才认，这里要的是每次位移原样透出去；
 * 高刷屏连续 MOVE 由 [PreviewTouchMoveCoalescer] 按帧合并，严守 DOWN/UP 零丢弃与多指隔离。
 */
private fun Modifier.previewTouchInput(
    resolution: DisplayResolution,
    onTouch: (x: Int, y: Int, action: PreviewTouchAction, contact: Int) -> Unit,
): Modifier = pointerInput(resolution) {
    val slots = PreviewPointerSlots()
    val coalescer = PreviewTouchMoveCoalescer(emit = onTouch)
    try {
        awaitPointerEventScope {
            while (true) {
                val nowBeforeWait = SystemClock.uptimeMillis()
                val flushDelay = coalescer.nextFlushDelayMs(nowBeforeWait)
                val event = when {
                    flushDelay == null -> awaitPointerEvent()
                    flushDelay <= 0L -> {
                        coalescer.flushDue(nowBeforeWait)
                        continue
                    }
                    else -> withTimeoutOrNull(flushDelay) { awaitPointerEvent() }
                }
                val nowMs = SystemClock.uptimeMillis()
                if (event == null) {
                    coalescer.flushDue(nowMs)
                    continue
                }
                for (change in event.changes) {
                    val pointerId = change.id.value
                    val down = change.changedToDownIgnoreConsumed()
                    val up = change.changedToUpIgnoreConsumed()
                    if (!down && !up && !change.positionChangedIgnoreConsumed()) continue

                    val point = viewToVirtualDisplay(change.position, size, resolution)
                    val contact = when {
                        // 黑边上的按下没有对应像素，丢掉；已按下的手指拖出画面仍要跟
                        down -> if (point.inside) slots.acquire(pointerId) else -1
                        up -> slots.release(pointerId)
                        else -> slots.indexOf(pointerId)
                    }
                    if (contact < 0) continue
                    slots.remember(contact, point.offset.x, point.offset.y)
                    when {
                        down -> coalescer.onDown(contact, point.offset.x, point.offset.y, nowMs)
                        up -> coalescer.onUp(contact, point.offset.x, point.offset.y, nowMs)
                        else -> coalescer.onMove(contact, point.offset.x, point.offset.y, nowMs)
                    }
                    change.consume()
                }
            }
        }
    } finally {
        coalescer.clearPending()
        // 退出预览时仍按着的手指逐个抬起，不发整体 CANCEL：远端那张槽位表与 MaaFramework
        // 的注入共用，整体取消会把它正在做的手势一并丢掉
        slots.releaseHeld { contact, x, y -> onTouch(x, y, PreviewTouchAction.Up, contact) }
    }
}

/** [offset] 已钳进虚拟屏范围；[inside] 是钳之前落没落在画面上 */
internal data class DisplayPoint(val offset: IntOffset, val inside: Boolean)

/**
 * 把手指位置换算到虚拟屏坐标
 *
 * 越界钳回边缘而不是丢掉：手指拖出画面后抬起，那条 up 也得送达，否则远端以为它还按着
 */
internal fun viewToVirtualDisplay(
    view: Offset,
    viewSize: IntSize,
    resolution: DisplayResolution,
): DisplayPoint {
    val scale = minOf(
        viewSize.width / resolution.width.toFloat(),
        viewSize.height / resolution.height.toFloat(),
    )
    val offsetX = (viewSize.width - resolution.width * scale) / 2f
    val offsetY = (viewSize.height - resolution.height * scale) / 2f
    val vx = (view.x - offsetX) / scale
    val vy = (view.y - offsetY) / scale
    return DisplayPoint(
        offset = IntOffset(
            vx.toInt().coerceIn(0, resolution.width - 1),
            vy.toInt().coerceIn(0, resolution.height - 1),
        ),
        inside = vx >= 0f && vx < resolution.width && vy >= 0f && vy < resolution.height,
    )
}

/** Compose 的 LocalContext 可能是 ContextWrapper，逐层剥到 Activity */
private tailrec fun Context.findActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.findActivity()
    else -> null
}

@Composable
private fun LivePreviewIdleArt() {
    Box(contentAlignment = Alignment.Center) {
        Column(
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Icon(
                imageVector = Icons.Outlined.OndemandVideo,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant
                    .copy(alpha = MaaDesignTokens.Alpha.disabledContent),
                modifier = Modifier.size(MaaDesignTokens.IconSize.lg),
            )
            Text(
                text = stringResource(R.string.tasks_live_preview),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
                    .copy(alpha = MaaDesignTokens.Alpha.disabledContent),
            )
        }
    }
}
