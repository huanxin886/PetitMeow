package com.aliothmoon.maafw.ui.components

import android.graphics.PixelFormat
import android.os.Build
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.annotation.RequiresApi
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.view.isInvisible
import com.aliothmoon.maafw.runner.DisplayResolution
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/**
 * `setFixedSize` 必须延后一拍
 *
 * SurfaceView 在两个宿主之间搬家时会走一轮 detach/attach，
 * 在 `surfaceCreated` 里同步调 `setFixedSize` 会被这轮吞掉：
 * `surfaceChanged` 只报一次布局尺寸就不再报，尺寸门槛永远过不去，画面一直是黑的
 */
private const val FIXED_SIZE_DELAY_MS = 50L

/** 预览 Surface 默认期望帧率提示（Hz）：避免合成器在非活跃前台态主动压低预览刷新率 */
internal const val PREVIEW_TARGET_FRAME_RATE_HZ = 60f

/** 光流补帧 120 FPS 模式下的 Surface 期望帧率提示（Hz） */
internal const val PREVIEW_HIGH_TARGET_FRAME_RATE_HZ = 120f

@RequiresApi(Build.VERSION_CODES.R)
private fun setSurfaceFrameRateApi30(surface: Surface, frameRateHz: Float) {
    surface.setFrameRate(
        frameRateHz,
        Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
    )
}

/**
 * 在 API 30+ 为预览 Surface 安全申报刷新率提示；低版本或设备不支持时静默跳过，不阻断预览附着。
 */
internal fun applyPreviewFrameRateHint(
    surface: Surface?,
    targetFrameRateHz: Float = PREVIEW_TARGET_FRAME_RATE_HZ,
    sdkInt: Int = Build.VERSION.SDK_INT,
    applyHint: (Surface, Float) -> Unit = { target, hz ->
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            setSurfaceFrameRateApi30(target, hz)
        }
    },
): Boolean {
    if (sdkInt < Build.VERSION_CODES.R || surface == null) return false
    val safeHz = if (targetFrameRateHz.isFinite() && targetFrameRateHz > 0f) {
        targetFrameRateHz
    } else {
        PREVIEW_TARGET_FRAME_RATE_HZ
    }
    return runCatching {
        if (!surface.isValid) return false
        applyHint(surface, safeHz)
        true
    }.getOrDefault(false)
}

/**
 * 虚拟屏预览面
 *
 * 只在 Surface 尺寸等于虚拟屏尺寸时才上报：`setFixedSize` 是异步的，
 * 提前把还是布局尺寸的 Surface 交出去，画面会按错误比例贴上来
 *
 * [onSurfaceCreated] 与 [onSurfaceAvailable] 差着一整轮 `setFixedSize`，不能合并：
 * 前者是「画布有了」，画中画武装看它；后者是「尺寸对上了，能交给特权进程」
 *
 * 本组件不持有「已上报哪个 Surface」的状态，也不在离开组合时解绑——
 * 它整个活在 movableContent 里，搬家时这些状态会跟着一起动，
 * 判重与解绑都由外层（[com.aliothmoon.maafw.ui.tasks.rememberMovablePreview]）负责
 */
@Composable
fun MaaPreviewSurface(
    resolution: DisplayResolution,
    /** 变了就丢掉这个 SurfaceView 重建一个：旧 Surface 还连着上一个特权进程，新进程接不上 */
    surfaceEpoch: Int,
    /** 离页或软件屏保遮盖时为 true，隐藏 SurfaceView 触发 surfaceDestroyed 让远端停投屏 */
    hidePreview: () -> Boolean = { false },
    onSurfaceCreated: () -> Unit,
    onSurfaceAvailable: (Surface) -> Unit,
    onSurfaceDestroyed: () -> Unit,
    modifier: Modifier = Modifier,
    targetFrameRateHz: Float = PREVIEW_TARGET_FRAME_RATE_HZ,
    overlay: @Composable () -> Unit = {},
) {
    val currentResolution by rememberUpdatedState(resolution)
    val currentHidePreview by rememberUpdatedState(hidePreview)
    val currentCreated by rememberUpdatedState(onSurfaceCreated)
    val currentAvailable by rememberUpdatedState(onSurfaceAvailable)
    val currentDestroyed by rememberUpdatedState(onSurfaceDestroyed)
    val currentTargetFrameRateHz by rememberUpdatedState(targetFrameRateHz)
    val scope = rememberCoroutineScope()

    Box(modifier = modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
        Box(Modifier.aspectRatio(resolution.aspectRatio)) {
            key(surfaceEpoch) {
                // 组合体内读状态，避开 movableContent 进出画中画后 AndroidViewHolder 快照订阅被清空
                val hidden = currentHidePreview()
                // 缓存上次成功提交的 Surface 引用与帧率，避免每次重组触发重复主线程 Surface.setFrameRate Binder IPC
                val appliedHintState = remember { arrayOfNulls<Any>(2) }
                val applyFrameRateIfChanged: (Surface?, Float) -> Unit = { surface, hz ->
                    if (surface != null && (appliedHintState[0] !== surface || appliedHintState[1] != hz)) {
                        if (applyPreviewFrameRateHint(surface, hz)) {
                            appliedHintState[0] = surface
                            appliedHintState[1] = hz
                        }
                    }
                }
                AndroidView(
                    modifier = Modifier.fillMaxSize(),
                    factory = { context ->
                        SurfaceView(context).apply {
                            holder.setFormat(PixelFormat.RGBA_8888)
                            holder.addCallback(object : SurfaceHolder.Callback {
                                override fun surfaceCreated(holder: SurfaceHolder) {
                                    applyFrameRateIfChanged(holder.surface, currentTargetFrameRateHz)
                                    currentCreated()
                                    scope.launch {
                                        delay(FIXED_SIZE_DELAY_MS)
                                        val res = currentResolution
                                        holder.setFixedSize(res.width, res.height)
                                    }
                                }

                                override fun surfaceChanged(
                                    holder: SurfaceHolder,
                                    format: Int,
                                    width: Int,
                                    height: Int,
                                ) {
                                    val res = currentResolution
                                    if (width == res.width && height == res.height) {
                                        applyFrameRateIfChanged(holder.surface, currentTargetFrameRateHz)
                                        currentAvailable(holder.surface)
                                    }
                                }

                                override fun surfaceDestroyed(holder: SurfaceHolder) {
                                    appliedHintState[0] = null
                                    appliedHintState[1] = null
                                    currentDestroyed()
                                }
                            })
                        }
                    },
                    update = { surfaceView ->
                        if (surfaceView.isInvisible != hidden) {
                            surfaceView.isInvisible = hidden
                        }
                        if (!hidden) {
                            applyFrameRateIfChanged(surfaceView.holder.surface, currentTargetFrameRateHz)
                        }
                    },
                )
            }
            overlay()
        }
    }
}
