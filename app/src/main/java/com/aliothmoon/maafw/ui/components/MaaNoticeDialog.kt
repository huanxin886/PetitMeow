package com.aliothmoon.maafw.ui.components

import android.content.Context
import android.content.Intent
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.core.net.toUri
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.OpaqueTheme
import timber.log.Timber

// 参照 MAA 居中公告弹窗规格独立定档，不复用 12.dp 的 MaaRadii.large 以保留大圆角浮层观感
internal val DialogCornerRadius = 24.dp
internal val DialogHorizontalPadding = 22.dp
internal val DialogVerticalPadding = 22.dp
internal val DialogMaxWidth = 420.dp
internal const val DialogWidthFraction = 0.88f
internal val SidebarDialogMaxWidth = 560.dp
internal const val SidebarDialogWidthFraction = 0.92f
internal val SidebarDialogHorizontalPadding = 18.dp
internal val SidebarDialogVerticalPadding = 18.dp
internal val SidebarContainerCorner = 14.dp
internal val SidebarItemCorner = 10.dp
internal val SidebarAccentBarWidth = 3.5.dp
internal val SidebarAccentBarCorner = 2.dp
internal val SidebarDividerGap = 13.dp
internal const val DialogMaxHeightFraction = 0.78f
internal val DialogMinHeight = 260.dp

internal val PillCornerRadius = 11.dp
internal val PillHeight = 34.dp
internal val PillMaxWidth = 220.dp
internal val ConfirmButtonHeight = 46.dp
internal val ConfirmButtonCorner = 13.dp
internal val CheckboxBoxSize = 20.dp
internal val CheckboxCorner = 4.dp

internal const val NoticeEnterDurationMs = 160
internal const val NoticeScrimAlpha = 0.68f
internal const val ScrollbarMinThumbDp = 24f

internal enum class NoticeNavStyle {
    TOP_PILLS,
    LEFT_SIDEBAR,
}

internal data class NoticeDialogTab(
    val id: String,
    val label: String,
    val showUnreadDot: Boolean = false,
)

/**
 * 按弹窗正文区可用宽度分档计算左侧导航栏宽度，兼顾 320dp 窄屏与平板/横屏正文可读宽度。
 */
internal fun noticeSidebarWidthForAvailableDp(availableWidthDp: Float): Float = when {
    availableWidthDp < 300f -> 88f
    availableWidthDp < 420f -> 104f
    else -> 132f
}

/**
 * 公告与开源许可复用的居中悬浮大圆角弹窗骨架。
 *
 * 动画进度仅在 `drawBehind` / `graphicsLayer` 延迟读取，入场全程不触发重组。
 */
@Composable
internal fun MaaFloatingNoticeDialog(
    title: String,
    icon: ImageVector,
    tabs: List<NoticeDialogTab>,
    selectedTabIndex: Int,
    onSelectTab: (Int) -> Unit,
    confirmText: String,
    onConfirm: () -> Unit,
    onDismissRequest: () -> Unit,
    navStyle: NoticeNavStyle = NoticeNavStyle.TOP_PILLS,
    dismissText: String? = null,
    onDismissAction: () -> Unit = onDismissRequest,
    showDontShowAgain: Boolean = false,
    dontShowAgainChecked: Boolean = false,
    dontShowAgainEnabled: Boolean = true,
    onDontShowAgainChange: (Boolean) -> Unit = {},
    dontShowAgainHint: String? = null,
    body: @Composable ColumnScope.() -> Unit,
) {
    val progress = remember { Animatable(0f) }
    LaunchedEffect(Unit) {
        progress.animateTo(1f, tween(NoticeEnterDurationMs, easing = FastOutSlowInEasing))
    }

    val useLeftSidebar = navStyle == NoticeNavStyle.LEFT_SIDEBAR && tabs.isNotEmpty()
    val widthFraction = if (useLeftSidebar) SidebarDialogWidthFraction else DialogWidthFraction
    val dialogMaxWidth = if (useLeftSidebar) SidebarDialogMaxWidth else DialogMaxWidth
    val horizontalPadding = if (useLeftSidebar) SidebarDialogHorizontalPadding else DialogHorizontalPadding
    val verticalPadding = if (useLeftSidebar) SidebarDialogVerticalPadding else DialogVerticalPadding

    OpaqueTheme {
        val colorScheme = MaterialTheme.colorScheme
        val isDark = colorScheme.surface.luminance() < 0.5f
        val cardColor = if (isDark) colorScheme.surfaceContainerHigh else colorScheme.surfaceContainerLowest
        val dividerColor = noticeSubtleDividerColor()

        Dialog(
            onDismissRequest = onDismissRequest,
            properties = DialogProperties(
                usePlatformDefaultWidth = false,
                decorFitsSystemWindows = false,
            ),
        ) {
            Box(modifier = Modifier.fillMaxSize()) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .drawBehind { drawRect(Color.Black, alpha = NoticeScrimAlpha * progress.value) }
                        .pointerInput(onDismissRequest) {
                            detectTapGestures(onTap = { onDismissRequest() })
                        },
                )
                BoxWithConstraints(
                    modifier = Modifier
                        .fillMaxSize()
                        .systemBarsPadding(),
                    contentAlignment = Alignment.Center,
                ) {
                    val dialogMaxHeight = (maxHeight * DialogMaxHeightFraction).coerceAtLeast(DialogMinHeight)
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth(widthFraction)
                            .widthIn(max = dialogMaxWidth)
                            .heightIn(max = dialogMaxHeight)
                            .graphicsLayer {
                                val p = progress.value
                                alpha = p
                                val s = 0.95f + 0.05f * p
                                scaleX = s
                                scaleY = s
                            },
                        shape = RoundedCornerShape(DialogCornerRadius),
                        color = cardColor,
                        tonalElevation = 0.dp,
                        shadowElevation = if (isDark) 20.dp else 16.dp,
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clearFocusOnBlankTap()
                                .padding(
                                    horizontal = horizontalPadding,
                                    vertical = verticalPadding,
                                ),
                        ) {
                            // 顶部标题栏：无右上角冗余 X，左图标 + 粗体大标题
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                Icon(
                                    imageVector = icon,
                                    contentDescription = null,
                                    tint = colorScheme.onSurfaceVariant,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.rowLeading),
                                )
                                Text(
                                    text = title,
                                    style = MaterialTheme.typography.titleLarge.copy(
                                        fontSize = 20.sp,
                                        lineHeight = 26.sp,
                                        fontWeight = FontWeight.Bold,
                                    ),
                                    color = colorScheme.onSurface,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }

                            if (useLeftSidebar) {
                                Spacer(Modifier.height(12.dp))
                                Box(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .height(1.dp)
                                        .background(dividerColor),
                                )
                                Spacer(Modifier.height(12.dp))
                                BoxWithConstraints(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .weight(1f, fill = false),
                                ) {
                                    val sidebarWidth = noticeSidebarWidthForAvailableDp(maxWidth.value).dp
                                    // 用 drawBehind 沿左栏右侧画竖向分隔线，避免在含 LazyColumn 的 Row 上引入 IntrinsicSize 崩溃
                                    Row(
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .drawBehind {
                                                val lineWidth = 1.dp.toPx()
                                                val sidebarPx = sidebarWidth.toPx()
                                                val gapPx = SidebarDividerGap.toPx()
                                                val lineX = if (layoutDirection == LayoutDirection.Ltr) {
                                                    sidebarPx + (gapPx - lineWidth) / 2f
                                                } else {
                                                    size.width - sidebarPx - (gapPx + lineWidth) / 2f
                                                }
                                                drawRect(
                                                    color = dividerColor,
                                                    topLeft = Offset(lineX, 0f),
                                                    size = Size(lineWidth, size.height),
                                                )
                                            },
                                        verticalAlignment = Alignment.Top,
                                    ) {
                                        NoticeSidebarNav(
                                            tabs = tabs,
                                            selectedIndex = selectedTabIndex,
                                            isDark = isDark,
                                            onSelect = onSelectTab,
                                            modifier = Modifier.width(sidebarWidth),
                                        )
                                        Spacer(Modifier.width(SidebarDividerGap))
                                        Column(modifier = Modifier.weight(1f)) {
                                            body()
                                        }
                                    }
                                }
                            } else {
                                if (tabs.isNotEmpty()) {
                                    Spacer(Modifier.height(14.dp))
                                    NoticePillTabBar(
                                        tabs = tabs,
                                        selectedIndex = selectedTabIndex,
                                        isDark = isDark,
                                        onSelect = onSelectTab,
                                    )
                                }

                                Spacer(Modifier.height(16.dp))
                                body()
                            }

                            Spacer(Modifier.height(14.dp))
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(1.5.dp)
                                    .clip(RoundedCornerShape(1.dp))
                                    .background(dividerColor),
                            )

                            if (showDontShowAgain) {
                                Spacer(Modifier.height(12.dp))
                                DontShowAgainRow(
                                    checked = dontShowAgainChecked,
                                    enabled = dontShowAgainEnabled,
                                    hint = dontShowAgainHint,
                                    onCheckedChange = onDontShowAgainChange,
                                )
                                Spacer(Modifier.height(14.dp))
                            } else {
                                Spacer(Modifier.height(16.dp))
                            }

                            // 覆盖默认 button 圆角以匹配居中悬浮弹窗 12-14dp 视觉规格；
                            // 知情同意等需要明确拒绝入口的弹窗提供双按钮并排布局（一律走 MaaButton / MaaOutlinedButton）
                            if (dismissText != null) {
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                                ) {
                                    MaaOutlinedButton(
                                        onClick = onDismissAction,
                                        shape = RoundedCornerShape(ConfirmButtonCorner),
                                        border = BorderStroke(
                                            1.dp,
                                            colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.30f else 0.26f),
                                        ),
                                        modifier = Modifier
                                            .weight(1f)
                                            .height(ConfirmButtonHeight),
                                    ) {
                                        Text(
                                            text = dismissText,
                                            style = MaterialTheme.typography.labelLarge.copy(
                                                fontSize = 14.5.sp,
                                                fontWeight = FontWeight.Medium,
                                            ),
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                    MaaButton(
                                        onClick = onConfirm,
                                        shape = RoundedCornerShape(ConfirmButtonCorner),
                                        colors = ButtonDefaults.buttonColors(
                                            containerColor = colorScheme.primary,
                                            contentColor = colorScheme.onPrimary,
                                        ),
                                        modifier = Modifier
                                            .weight(1f)
                                            .height(ConfirmButtonHeight),
                                    ) {
                                        Text(
                                            text = confirmText,
                                            style = MaterialTheme.typography.labelLarge.copy(
                                                fontSize = 14.5.sp,
                                                fontWeight = FontWeight.Medium,
                                            ),
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                }
                            } else {
                                MaaButton(
                                    onClick = onConfirm,
                                    shape = RoundedCornerShape(ConfirmButtonCorner),
                                    colors = ButtonDefaults.buttonColors(
                                        containerColor = colorScheme.primary,
                                        contentColor = colorScheme.onPrimary,
                                    ),
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .height(ConfirmButtonHeight),
                                ) {
                                    Text(
                                        text = confirmText,
                                        style = MaterialTheme.typography.labelLarge.copy(
                                            fontSize = 15.sp,
                                            fontWeight = FontWeight.Medium,
                                        ),
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

internal fun Context.openExternalUrlSafe(url: String) {
    val intent = Intent(Intent.ACTION_VIEW, url.toUri()).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { startActivity(intent) }
        .onFailure { Timber.w(it, "No activity handles the link %s", url) }
}
