package com.aliothmoon.maafw.ui.components

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.tween
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaMotion

@Composable
internal fun NoticeSidebarNav(
    tabs: List<NoticeDialogTab>,
    selectedIndex: Int,
    isDark: Boolean,
    onSelect: (Int) -> Unit,
    modifier: Modifier = Modifier,
) {
    val colorScheme = MaterialTheme.colorScheme
    val containerShape = RoundedCornerShape(SidebarContainerCorner)
    val containerBg = if (isDark) colorScheme.surfaceContainer else colorScheme.surfaceContainerLow

    // 先 clip 圆角再画底色，确保内部条目选中态与滚动边缘严禁溢出容器圆角
    Column(
        modifier = modifier
            .clip(containerShape)
            .background(containerBg)
            .verticalScroll(rememberScrollState())
            .selectableGroup()
            .padding(6.dp),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        tabs.forEachIndexed { index, tab ->
            NoticeSidebarItem(
                tab = tab,
                selected = index == selectedIndex,
                isDark = isDark,
                onClick = { onSelect(index) },
            )
        }
    }
}

@Composable
private fun NoticeSidebarItem(
    tab: NoticeDialogTab,
    selected: Boolean,
    isDark: Boolean,
    onClick: () -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    val itemShape = RoundedCornerShape(SidebarItemCorner)
    val accentColor by animateColorAsState(
        targetValue = if (selected) colorScheme.primary else Color.Transparent,
        animationSpec = tween(MaaMotion.DURATION_SHORT),
        label = "notice_sidebar_accent",
    )
    val selectedBg by animateColorAsState(
        targetValue = if (selected) {
            colorScheme.primaryContainer.copy(alpha = if (isDark) 0.45f else 0.60f)
        } else {
            Color.Transparent
        },
        animationSpec = tween(MaaMotion.DURATION_SHORT),
        label = "notice_sidebar_bg",
    )

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .height(IntrinsicSize.Min)
            .clip(itemShape)
            .background(selectedBg)
            .selectable(
                selected = selected,
                role = Role.Tab,
                interactionSource = null,
                indication = MaaPressIndication(itemShape),
                onClick = onClick,
            )
            .padding(vertical = 10.dp, horizontal = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Box(
            modifier = Modifier
                .padding(vertical = 2.dp)
                .width(SidebarAccentBarWidth)
                .fillMaxHeight()
                .heightIn(min = 18.dp)
                .clip(RoundedCornerShape(SidebarAccentBarCorner))
                .background(accentColor),
        )
        Spacer(Modifier.width(8.dp))
        Text(
            text = tab.label,
            style = MaterialTheme.typography.labelMedium.copy(
                fontSize = 13.sp,
                lineHeight = 17.sp,
                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
            ),
            color = if (selected) colorScheme.onPrimaryContainer else colorScheme.onSurfaceVariant,
            maxLines = 2,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.weight(1f),
        )
        if (tab.showUnreadDot) {
            Spacer(Modifier.width(4.dp))
            Box(
                modifier = Modifier
                    .size(MaaDesignTokens.IconSize.dotSm)
                    .clip(CircleShape)
                    .background(colorScheme.error),
            )
        }
    }
}

@Composable
internal fun NoticePillTabBar(
    tabs: List<NoticeDialogTab>,
    selectedIndex: Int,
    isDark: Boolean,
    onSelect: (Int) -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    val pillShape = RoundedCornerShape(PillCornerRadius)
    // BlueDark 的 outlineVariant 与 surfaceContainerHigh 同为 #2C2C2E，用低透明 onSurfaceVariant 保证描边在四套主题下都柔和可见
    val unselectedBorderColor = colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.24f else 0.22f)

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState())
            .selectableGroup(),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        tabs.forEachIndexed { index, tab ->
            val selected = index == selectedIndex
            Surface(
                shape = pillShape,
                color = if (selected) colorScheme.surfaceContainerHighest else Color.Transparent,
                border = if (selected) null else BorderStroke(1.dp, unselectedBorderColor),
                modifier = Modifier
                    .height(PillHeight)
                    .widthIn(max = PillMaxWidth)
                    .selectable(
                        selected = selected,
                        role = Role.Tab,
                        interactionSource = null,
                        indication = MaaPressIndication(pillShape),
                        onClick = { onSelect(index) },
                    ),
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 14.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = tab.label,
                        style = MaterialTheme.typography.labelLarge.copy(
                            fontSize = 13.5.sp,
                            fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                        ),
                        color = if (selected) colorScheme.onSurface else colorScheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    if (tab.showUnreadDot) {
                        Box(
                            modifier = Modifier
                                .size(MaaDesignTokens.IconSize.dotSm)
                                .clip(CircleShape)
                                .background(colorScheme.error),
                        )
                    }
                }
            }
        }
    }
}

@Composable
internal fun DontShowAgainRow(
    checked: Boolean,
    enabled: Boolean,
    hint: String?,
    onCheckedChange: (Boolean) -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    val boxShape = RoundedCornerShape(CheckboxCorner)
    val rowShape = RoundedCornerShape(8.dp)

    Column(modifier = Modifier.fillMaxWidth()) {
        // 自绘 20dp 圆角方框以与底部分割线和主按钮左边严格齐平（M3 Checkbox 内置 48dp 留白会错位）
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .heightIn(min = 34.dp)
                .alpha(if (enabled) 1f else 0.48f)
                .clip(rowShape)
                .toggleable(
                    value = checked,
                    enabled = enabled,
                    role = Role.Checkbox,
                    interactionSource = null,
                    indication = MaaPressIndication(rowShape),
                    onValueChange = onCheckedChange,
                )
                .padding(vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Box(
                modifier = Modifier
                    .size(CheckboxBoxSize)
                    .clip(boxShape)
                    .background(if (checked) colorScheme.primary else Color.Transparent)
                    .border(
                        width = 1.6.dp,
                        color = if (checked) colorScheme.primary else colorScheme.onSurfaceVariant,
                        shape = boxShape,
                    ),
                contentAlignment = Alignment.Center,
            ) {
                if (checked) {
                    Icon(
                        imageVector = MaaIcons.Check,
                        contentDescription = null,
                        tint = colorScheme.onPrimary,
                        modifier = Modifier.size(14.dp),
                    )
                }
            }
            Text(
                text = stringResource(R.string.notice_dialog_dont_show_again),
                style = MaterialTheme.typography.bodyMedium.copy(fontSize = 14.sp),
                color = colorScheme.onSurface,
            )
        }
        AnimatedVisibility(
            visible = !enabled && !hint.isNullOrBlank(),
            enter = fadeIn() + expandVertically(expandFrom = Alignment.Top),
            exit = fadeOut() + shrinkVertically(shrinkTowards = Alignment.Top),
        ) {
            Text(
                text = hint.orEmpty(),
                style = MaterialTheme.typography.bodySmall.copy(fontSize = 12.sp),
                color = colorScheme.onSurfaceVariant.copy(alpha = 0.78f),
                modifier = Modifier.padding(top = 2.dp),
            )
        }
    }
}

/**
 * 本仓 `Theme.kt` 的 `BlueDark` 中 `outlineVariant` 与 `surfaceContainerHigh` 同值（#2C2C2E），
 * 直接用 `outlineVariant.copy(alpha = 0.35f)` 在暗色弹窗上会完全隐形，因此统一取低透明 `onSurfaceVariant`。
 */
@Composable
internal fun noticeSubtleDividerColor(): Color {
    val colorScheme = MaterialTheme.colorScheme
    val isDark = colorScheme.surface.luminance() < 0.5f
    return colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.22f else 0.16f)
}

/** 在绘制阶段读取 `LazyListState.layoutInfo` 绘制极细右侧滚动条，滚动全程零重组 */
@Composable
internal fun Modifier.noticeLazyScrollbar(
    state: LazyListState,
    color: Color = MaterialTheme.colorScheme.onSurfaceVariant,
): Modifier = drawWithContent {
    drawContent()
    val info = state.layoutInfo
    val total = info.totalItemsCount
    val visible = info.visibleItemsInfo
    if (total == 0 || visible.isEmpty()) return@drawWithContent
    if (!state.canScrollBackward && !state.canScrollForward) return@drawWithContent

    val avgItemPx = visible.sumOf { it.size }.toFloat() / visible.size.coerceAtLeast(1)
    val estimatedContentPx = (avgItemPx * total).coerceAtLeast(size.height + 1f)
    val viewportPx = size.height
    val thumbHeight = (viewportPx * (viewportPx / estimatedContentPx))
        .coerceIn(ScrollbarMinThumbDp * density, viewportPx * 0.7f)
    val first = visible.first()
    val scrollPx = (first.index * avgItemPx - first.offset).coerceAtLeast(0f)
    val maxScrollPx = (estimatedContentPx - viewportPx).coerceAtLeast(1f)
    val fraction = (scrollPx / maxScrollPx).coerceIn(0f, 1f)
    val thumbTop = fraction * (viewportPx - thumbHeight)
    val thicknessPx = 2.5f * density
    val left = if (layoutDirection == LayoutDirection.Ltr) size.width - thicknessPx else 0f
    val alpha = if (state.isScrollInProgress) 0.50f else 0.22f

    drawRoundRect(
        color = color.copy(alpha = alpha),
        topLeft = Offset(left, thumbTop),
        size = Size(thicknessPx, thumbHeight),
        cornerRadius = CornerRadius(thicknessPx / 2f, thicknessPx / 2f),
    )
}
