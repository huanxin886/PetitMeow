package com.aliothmoon.maafw.theme

import android.content.Context
import android.provider.Settings
import androidx.compose.animation.core.CubicBezierEasing
import androidx.compose.animation.core.Easing
import androidx.compose.animation.core.FiniteAnimationSpec
import androidx.compose.animation.core.SpringSpec
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.platform.LocalContext

/**
 * 全局减动效开关：由 [MaaFwTheme] 在根节点按系统 `ANIMATOR_DURATION_SCALE == 0` 下发，
 * 所有位移、缩放、视差与抽屉展开动效均读取此值实现无障碍退化
 */
val LocalReduceMotion = staticCompositionLocalOf { false }

/** 系统关闭动画（开发者选项动画时长缩放 <= 0）时返回 true */
fun isReduceMotionEnabled(context: Context): Boolean =
    runCatching {
        Settings.Global.getFloat(context.contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f) <= 0f
    }.getOrDefault(false)

/** 在组合树中缓存系统减动效状态，供 [MaaFwTheme] 下发 */
@Composable
fun rememberReduceMotion(): Boolean {
    val context = LocalContext.current
    return remember(context) { isReduceMotionEnabled(context) }
}

/**
 * 统一动效规范：UI 入场与状态切换一律使用减速或阻尼弹簧（禁止 ease-in 入场），
 * 退出采用短促收尾曲线，保持高响应、可打断的物理手感
 */
object MaaMotion {
    const val DURATION_PRESS = 110
    const val DURATION_SHORT = 150
    const val DURATION_DRAWER = 220
    const val DURATION_MEDIUM = 300
    const val REDUCE_MOTION_FADE_MS = 140

    val EmphasizedDecelerate: Easing = CubicBezierEasing(0.05f, 0.7f, 0.1f, 1f)
    val EmphasizedAccelerate: Easing = CubicBezierEasing(0.3f, 0f, 0.8f, 0.15f)
    val EaseOutStrong: Easing = CubicBezierEasing(0.23f, 1f, 0.32f, 1f)
    val EaseDrawer: Easing = CubicBezierEasing(0.32f, 0.72f, 0f, 1f)

    /** Arc 克制强减速曲线（对齐 Arc-DESIGN `--ease: cubic-bezier(0.22, 1, 0.36, 1)`） */
    val ArcEaseOut: Easing = CubicBezierEasing(0.22f, 1f, 0.36f, 1f)

    fun <T> enter(duration: Int = DURATION_MEDIUM): FiniteAnimationSpec<T> =
        tween(duration, easing = EmphasizedDecelerate)

    fun <T> exit(duration: Int = DURATION_SHORT): FiniteAnimationSpec<T> =
        tween(duration, easing = EmphasizedAccelerate)

    fun <T> press(duration: Int = DURATION_PRESS): FiniteAnimationSpec<T> =
        tween(duration, easing = EaseOutStrong)

    fun <T> drawerEnter(duration: Int = DURATION_DRAWER): FiniteAnimationSpec<T> =
        tween(duration, easing = EaseDrawer)

    fun <T> stylePress(tokens: MaaStyleTokens): FiniteAnimationSpec<T> =
        tween(
            durationMillis = tokens.motion.pressDurationMs,
            easing = if (tokens.isArcFlatLedger) ArcEaseOut else EaseOutStrong,
        )

    fun <T> styleEnter(
        tokens: MaaStyleTokens,
        reduceMotion: Boolean = false,
    ): FiniteAnimationSpec<T> =
        tween(
            durationMillis = if (reduceMotion) REDUCE_MOTION_FADE_MS else tokens.motion.enterDurationMs,
            easing = if (tokens.isArcFlatLedger) ArcEaseOut else EmphasizedDecelerate,
        )

    fun <T> styleExit(
        tokens: MaaStyleTokens,
        reduceMotion: Boolean = false,
    ): FiniteAnimationSpec<T> =
        tween(
            durationMillis = if (reduceMotion) REDUCE_MOTION_FADE_MS else tokens.motion.exitDurationMs,
            easing = if (tokens.isArcFlatLedger) ArcEaseOut else EmphasizedAccelerate,
        )

    fun <T> styleSheetEnter(tokens: MaaStyleTokens): FiniteAnimationSpec<T> =
        tween(
            durationMillis = tokens.motion.sheetDurationMs,
            easing = if (tokens.isArcFlatLedger) ArcEaseOut else EaseDrawer,
        )

    fun <T> reduceMotionFade(): FiniteAnimationSpec<T> =
        tween(durationMillis = REDUCE_MOTION_FADE_MS, easing = ArcEaseOut)

    fun <T> styleSpring(
        tokens: MaaStyleTokens,
        visibilityThreshold: T? = null,
    ): SpringSpec<T> = spring(
        dampingRatio = tokens.motion.springDamping,
        stiffness = tokens.motion.springStiffness,
        visibilityThreshold = visibilityThreshold,
    )

    fun <T> gestureSpring(
        tokens: MaaStyleTokens,
        visibilityThreshold: T? = null,
    ): SpringSpec<T> = spring(
        dampingRatio = tokens.motion.gestureSpringDamping,
        stiffness = tokens.motion.gestureSpringStiffness,
        visibilityThreshold = visibilityThreshold,
    )
}
