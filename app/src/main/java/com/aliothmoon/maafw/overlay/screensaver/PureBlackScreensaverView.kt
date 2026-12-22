package com.aliothmoon.maafw.overlay.screensaver

import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import kotlinx.coroutines.delay
import java.time.LocalTime
import java.time.format.DateTimeFormatter

/**
 * 内置纯黑 OLED 屏保内容面（可同时挂载于悬浮窗 Overlay 或 Activity 兜底全屏层）。
 *
 * 设计约束：
 * - 默认完全纯黑 `#000000`，不绘制任何常驻像素，OLED 零烧屏且物理屏幕保持逻辑唤醒（不切断硬件电源）；
 * - 单击任意处以低透明度（~0.42）短暂浮现时钟与退出提示，3.5 秒后自动淡回纯黑；
 * - 提示胶囊每 30 秒在安全区域内随机漂移，防止长时间频繁点击导致局部像素老化；
 * - 双击任意处立即触发 [onExit] 退出屏保。
 */
@Composable
fun PureBlackScreensaverContent(
    onExit: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val currentOnExit by rememberUpdatedState(onExit)
    val timeFormatter = remember { DateTimeFormatter.ofPattern("HH:mm") }

    var currentTime by remember { mutableStateOf(LocalTime.now()) }
    var revealTick by remember { mutableIntStateOf(0) }
    var hintVisible by remember { mutableStateOf(false) }

    val containerSize = LocalWindowInfo.current.containerSize
    val maxOffsetXPx = containerSize.width / 8
    val maxOffsetYPx = containerSize.height / 4
    var driftOffsetX by remember { mutableIntStateOf(0) }
    var driftOffsetY by remember { mutableIntStateOf(0) }

    // 首次进入保持纯黑零绘制；仅单击后浮现提示并在 3.5 秒后自动淡出
    LaunchedEffect(revealTick) {
        if (revealTick == 0) {
            hintVisible = false
            return@LaunchedEffect
        }
        hintVisible = true
        delay(HINT_AUTO_HIDE_MS)
        hintVisible = false
    }

    // 每 30 秒同步时钟并随机微移提示胶囊，避免固定位置反复点亮同一批 OLED 像素
    LaunchedEffect(maxOffsetXPx, maxOffsetYPx) {
        while (true) {
            currentTime = LocalTime.now()
            delay(DRIFT_INTERVAL_MS)
            driftOffsetX = if (maxOffsetXPx > 0) (-maxOffsetXPx..maxOffsetXPx).random() else 0
            driftOffsetY = if (maxOffsetYPx > 0) (-maxOffsetYPx..maxOffsetYPx).random() else 0
        }
    }

    val hintAlpha by animateFloatAsState(
        targetValue = if (hintVisible) 1f else 0f,
        animationSpec = tween(durationMillis = if (hintVisible) FADE_IN_MS else FADE_OUT_MS),
        label = "pure_black_hint_alpha",
    )

    Box(
        modifier = modifier
            .fillMaxSize()
            .background(Color.Black)
            .pointerInput(Unit) {
                detectTapGestures(
                    onTap = {
                        currentTime = LocalTime.now()
                        revealTick++
                    },
                    onDoubleTap = {
                        currentOnExit()
                    },
                )
            },
        contentAlignment = Alignment.Center,
    ) {
        if (hintAlpha > ALPHA_RENDER_THRESHOLD) {
            Column(
                modifier = Modifier
                    .offset { IntOffset(driftOffsetX, driftOffsetY) }
                    .padding(horizontal = 32.dp)
                    .clip(RoundedCornerShape(24.dp))
                    .background(Color.White.copy(alpha = PILL_BG_ALPHA * hintAlpha))
                    .padding(horizontal = 24.dp, vertical = 14.dp),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Text(
                    text = currentTime.format(timeFormatter),
                    style = MaterialTheme.typography.headlineMedium.copy(
                        fontSize = 36.sp,
                        fontWeight = FontWeight.Light,
                    ),
                    color = Color.White.copy(alpha = HINT_TEXT_ALPHA * hintAlpha),
                    maxLines = 1,
                )
                Text(
                    text = stringResource(R.string.tasks_black_screensaver_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = Color.White.copy(alpha = HINT_TEXT_ALPHA * hintAlpha),
                    textAlign = TextAlign.Center,
                )
            }
        }
    }
}

private const val HINT_AUTO_HIDE_MS = 3_500L
private const val DRIFT_INTERVAL_MS = 30_000L
private const val FADE_IN_MS = 180
private const val FADE_OUT_MS = 450
private const val HINT_TEXT_ALPHA = 0.42f
private const val PILL_BG_ALPHA = 0.06f
private const val ALPHA_RENDER_THRESHOLD = 0.005f
