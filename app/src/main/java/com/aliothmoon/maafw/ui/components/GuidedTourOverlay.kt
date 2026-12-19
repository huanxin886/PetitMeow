package com.aliothmoon.maafw.ui.components

import androidx.annotation.StringRes
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.animateRectAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ViewList
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.BarChart
import androidx.compose.material.icons.outlined.Dashboard
import androidx.compose.material.icons.outlined.PlayCircleOutline
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Security
import androidx.compose.material.icons.outlined.SettingsRemote
import androidx.compose.material.icons.outlined.Tv
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.composed
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import kotlin.math.roundToInt

/** 新手聚光灯引导可标定的页面区域锚点。 */
enum class TourAnchor {
    HOME_OVERVIEW,
    HOME_HARVEST_STATS,
    HOME_RUN_MODE,
    HOME_PERMISSIONS,
    TASKS_PREVIEW,
    TASKS_WORKSPACE,
    TASKS_RUNNER_BAR,
    SCHEDULE_QUICK_BAR,
    SETTINGS_SEARCH,
}

/** 单步引导定义：目标主 Tab 索引 + 可选高亮锚点 + 图标与说明。 */
data class GuidedTourStep(
    val pageIndex: Int,
    val anchor: TourAnchor?,
    val icon: ImageVector,
    @param:StringRes val titleRes: Int,
    @param:StringRes val bodyRes: Int,
)

@Stable
class TourAnchorRegistry {
    private val anchors = mutableStateMapOf<TourAnchor, Rect>()

    fun update(anchor: TourAnchor, rect: Rect) {
        if (!rect.isEmpty && rect.width > 0f && rect.height > 0f) {
            anchors[anchor] = rect
        }
    }

    fun remove(anchor: TourAnchor) {
        anchors.remove(anchor)
    }

    fun rectOf(anchor: TourAnchor?): Rect? = anchor?.let { anchors[it] }
}

val LocalTourAnchorRegistry = compositionLocalOf<TourAnchorRegistry?> { null }
val LocalActiveTourAnchor = compositionLocalOf<TourAnchor?> { null }

/** 为任意 Composable 注册聚光灯引导坐标锚点。 */
fun Modifier.tourAnchor(anchor: TourAnchor): Modifier = composed {
    val registry = LocalTourAnchorRegistry.current
    if (registry == null) return@composed this
    DisposableEffect(registry, anchor) {
        onDispose { registry.remove(anchor) }
    }
    this.onGloballyPositioned { coords ->
        if (coords.isAttached) {
            registry.update(anchor, coords.boundsInRoot())
        }
    }
}

/** 星布喵 10 步跨页面聚光灯引导步骤定义（对齐 MaaMeow 引导体验）。 */
val DefaultGuidedTourSteps: List<GuidedTourStep> = listOf(
    GuidedTourStep(
        pageIndex = 0,
        anchor = null,
        icon = Icons.Outlined.AutoAwesome,
        titleRes = R.string.guided_tour_s1_title,
        bodyRes = R.string.guided_tour_s1_body,
    ),
    GuidedTourStep(
        pageIndex = 0,
        anchor = TourAnchor.HOME_OVERVIEW,
        icon = Icons.Outlined.Dashboard,
        titleRes = R.string.guided_tour_s2_title,
        bodyRes = R.string.guided_tour_s2_body,
    ),
    GuidedTourStep(
        pageIndex = 0,
        anchor = TourAnchor.HOME_HARVEST_STATS,
        icon = Icons.Outlined.BarChart,
        titleRes = R.string.guided_tour_s3_title,
        bodyRes = R.string.guided_tour_s3_body,
    ),
    GuidedTourStep(
        pageIndex = 0,
        anchor = TourAnchor.HOME_RUN_MODE,
        icon = Icons.Outlined.SettingsRemote,
        titleRes = R.string.guided_tour_s4_title,
        bodyRes = R.string.guided_tour_s4_body,
    ),
    GuidedTourStep(
        pageIndex = 0,
        anchor = TourAnchor.HOME_PERMISSIONS,
        icon = Icons.Outlined.Security,
        titleRes = R.string.guided_tour_s5_title,
        bodyRes = R.string.guided_tour_s5_body,
    ),
    GuidedTourStep(
        pageIndex = 1,
        anchor = TourAnchor.TASKS_PREVIEW,
        icon = Icons.Outlined.Tv,
        titleRes = R.string.guided_tour_s6_title,
        bodyRes = R.string.guided_tour_s6_body,
    ),
    GuidedTourStep(
        pageIndex = 1,
        anchor = TourAnchor.TASKS_WORKSPACE,
        icon = Icons.AutoMirrored.Outlined.ViewList,
        titleRes = R.string.guided_tour_s7_title,
        bodyRes = R.string.guided_tour_s7_body,
    ),
    GuidedTourStep(
        pageIndex = 1,
        anchor = TourAnchor.TASKS_RUNNER_BAR,
        icon = Icons.Outlined.PlayCircleOutline,
        titleRes = R.string.guided_tour_s8_title,
        bodyRes = R.string.guided_tour_s8_body,
    ),
    GuidedTourStep(
        pageIndex = 2,
        anchor = TourAnchor.SCHEDULE_QUICK_BAR,
        icon = Icons.Outlined.Schedule,
        titleRes = R.string.guided_tour_s9_title,
        bodyRes = R.string.guided_tour_s9_body,
    ),
    GuidedTourStep(
        pageIndex = 3,
        anchor = TourAnchor.SETTINGS_SEARCH,
        icon = Icons.Outlined.Search,
        titleRes = R.string.guided_tour_s10_title,
        bodyRes = R.string.guided_tour_s10_body,
    ),
)

/**
 * MAA 风格全屏聚光灯引导遮罩：
 * - 半透明深色遮罩 + 目标区域挖空与高亮圆角描边；
 * - 根据高亮区域上下可用空间自动避让摆放说明卡片；
 * - 切步时回调 [onNavigateToPage] 自动切换底层主页面。
 */
@Composable
fun GuidedTourOverlay(
    steps: List<GuidedTourStep>,
    currentStepIndex: Int,
    registry: TourAnchorRegistry,
    onNavigateToPage: (Int) -> Unit,
    onStepChange: (Int) -> Unit,
    onDismiss: () -> Unit,
) {
    if (steps.isEmpty()) return
    val clampedIndex = currentStepIndex.coerceIn(0, steps.lastIndex)
    val step = steps[clampedIndex]

    LaunchedEffect(step.pageIndex) {
        onNavigateToPage(step.pageIndex)
    }

    val density = LocalDensity.current
    val padPx = with(density) { 6.dp.toPx() }
    val cornerPx = with(density) { 16.dp.toPx() }
    val strokePx = with(density) { 2.dp.toPx() }
    val glowPx = with(density) { 5.dp.toPx() }
    val primaryColor = MaterialTheme.colorScheme.primary

    val rawRect = registry.rectOf(step.anchor)
    val paddedTarget = rawRect?.let {
        Rect(
            left = (it.left - padPx).coerceAtLeast(0f),
            top = (it.top - padPx).coerceAtLeast(0f),
            right = it.right + padPx,
            bottom = it.bottom + padPx,
        )
    }

    val animatedRect by animateRectAsState(
        targetValue = paddedTarget ?: Rect.Zero,
        animationSpec = tween(durationMillis = 260, easing = FastOutSlowInEasing),
        label = "tour_spotlight_rect",
    )
    val showSpotlight = paddedTarget != null && animatedRect.width > 4f && animatedRect.height > 4f

    BoxWithConstraints(
        modifier = Modifier
            .fillMaxSize()
            // 拦截全部底层触摸，防止误触页面控件
            .pointerInput(Unit) { detectTapGestures { } },
    ) {
        val screenHeightPx = with(density) { maxHeight.toPx() }
        val cardGapPx = with(density) { 14.dp.toPx() }
        val estimatedCardHeightPx = with(density) { 235.dp.toPx() }
        val topSafePx = with(density) { 48.dp.toPx() }
        val bottomSafePx = with(density) { 36.dp.toPx() }

        // 1. 全屏半透明遮罩 + 聚光灯挖空与高亮描边
        Canvas(
            modifier = Modifier
                .fillMaxSize()
                .graphicsLayer(compositingStrategy = CompositingStrategy.Offscreen),
        ) {
            drawRect(color = Color.Black.copy(alpha = 0.72f))
            if (showSpotlight) {
                val topLeft = Offset(animatedRect.left, animatedRect.top)
                val size = Size(animatedRect.width, animatedRect.height)
                val radius = CornerRadius(cornerPx, cornerPx)
                drawRoundRect(
                    color = Color.Transparent,
                    topLeft = topLeft,
                    size = size,
                    cornerRadius = radius,
                    blendMode = BlendMode.Clear,
                )
                drawRoundRect(
                    color = primaryColor.copy(alpha = 0.28f),
                    topLeft = topLeft,
                    size = size,
                    cornerRadius = radius,
                    style = Stroke(width = glowPx),
                )
                drawRoundRect(
                    color = primaryColor.copy(alpha = 0.92f),
                    topLeft = topLeft,
                    size = size,
                    cornerRadius = radius,
                    style = Stroke(width = strokePx),
                )
            }
        }

        // 2. 浮层说明卡片（无锚点居中，有锚点优先放高亮框下方，空间不足则放上方）
        val cardOffsetY: Int? = if (!showSpotlight) {
            null
        } else {
            val spaceBelow = screenHeightPx - animatedRect.bottom - bottomSafePx
            val spaceAbove = animatedRect.top - topSafePx
            when {
                spaceBelow >= estimatedCardHeightPx -> (animatedRect.bottom + cardGapPx).roundToInt()
                spaceAbove >= estimatedCardHeightPx ->
                    (animatedRect.top - estimatedCardHeightPx - cardGapPx).coerceAtLeast(topSafePx).roundToInt()
                else -> null
            }
        }

        val cardModifier = if (cardOffsetY != null) {
            Modifier
                .align(Alignment.TopCenter)
                .offset { IntOffset(0, cardOffsetY) }
        } else {
            Modifier.align(Alignment.Center)
        }

        Surface(
            modifier = cardModifier
                .fillMaxWidth()
                .padding(horizontal = 20.dp)
                .widthIn(max = 460.dp),
            shape = RoundedCornerShape(20.dp),
            color = MaterialTheme.colorScheme.surfaceContainerHigh,
            border = BorderStroke(
                width = 1.dp,
                color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f),
            ),
            tonalElevation = 8.dp,
            shadowElevation = 12.dp,
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 18.dp, vertical = 16.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    Box(
                        modifier = Modifier
                            .size(38.dp)
                            .clip(CircleShape)
                            .background(MaterialTheme.colorScheme.primaryContainer),
                        contentAlignment = Alignment.Center,
                    ) {
                        Icon(
                            imageVector = step.icon,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onPrimaryContainer,
                            modifier = Modifier.size(20.dp),
                        )
                    }
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = stringResource(step.titleRes),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                        Text(
                            text = "${clampedIndex + 1} / ${steps.size}",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }

                Text(
                    text = stringResource(step.bodyRes),
                    style = MaterialTheme.typography.bodyMedium.copy(lineHeight = 22.sp),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    Text(
                        text = stringResource(R.string.guided_tour_skip),
                        style = MaterialTheme.typography.labelLarge,
                        color = MaterialTheme.colorScheme.primary,
                        modifier = Modifier
                            .clip(RoundedCornerShape(8.dp))
                            .clickable(onClick = onDismiss)
                            .padding(horizontal = 8.dp, vertical = 8.dp),
                    )
                    Spacer(modifier = Modifier.weight(1f))
                    if (clampedIndex > 0) {
                        Text(
                            text = stringResource(R.string.setup_guide_prev),
                            style = MaterialTheme.typography.labelLarge,
                            color = MaterialTheme.colorScheme.primary,
                            modifier = Modifier
                                .clip(RoundedCornerShape(8.dp))
                                .clickable { onStepChange(clampedIndex - 1) }
                                .padding(horizontal = 10.dp, vertical = 8.dp),
                        )
                    }
                    MaaButton(
                        onClick = {
                            if (clampedIndex < steps.lastIndex) {
                                onStepChange(clampedIndex + 1)
                            } else {
                                onDismiss()
                            }
                        },
                        shape = RoundedCornerShape(14.dp),
                    ) {
                        Text(
                            text = if (clampedIndex < steps.lastIndex) {
                                stringResource(R.string.setup_guide_next)
                            } else {
                                stringResource(R.string.setup_guide_finish)
                            },
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                }
            }
        }
    }
}
