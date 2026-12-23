package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.KeyboardArrowDown
import androidx.compose.material.icons.outlined.KeyboardArrowUp
import androidx.compose.material3.Icon
import androidx.compose.material3.LocalMinimumInteractiveComponentSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.privileged.WatchdogState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.theme.cardContainerColorOf
import com.aliothmoon.maafw.ui.components.maaClickable

/**
 * 在不修改 [TaskWorkspace] 签名的前提下，将任务页的「打开在线兑换码全屏页」导航回调透传给 [TaskOptionSheet]。
 * 为 null 时由 [TaskOptionContent] 回退至内置弹窗，保持独立预览与旧调用方兼容。
 */
internal val LocalOpenRedeemCodes = staticCompositionLocalOf<(() -> Unit)?> { null }

/**
 * 嵌入在实时预览卡片底部居中的收起胶囊，配色对齐右上角 [WatchdogStatusBadge]；
 * 自身消费点击事件，避免误触外层卡片的全屏入口。
 */
@Composable
internal fun PreviewCollapsePill(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    // 取消 M3 默认 48dp 最小触控占位，避免底部居中收起胶囊被额外顶高
    CompositionLocalProvider(LocalMinimumInteractiveComponentSize provides Dp.Unspecified) {
        Surface(
            onClick = onClick,
            modifier = modifier,
            shape = RoundedCornerShape(999.dp),
            color = Color(0xDB121216),
            contentColor = Color(0xFFE5E7EB),
            border = BorderStroke(MaaDesignTokens.Separator.thickness, Color.White.copy(alpha = 0.15f)),
        ) {
            Row(
                modifier = Modifier.padding(
                    horizontal = MaaDesignTokens.Spacing.md,
                    vertical = 3.dp,
                ),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.KeyboardArrowUp,
                    contentDescription = null,
                    tint = Color(0xFFE5E7EB),
                    modifier = Modifier.size(14.dp),
                )
                Text(
                    text = stringResource(R.string.tasks_preview_collapse),
                    style = MaterialTheme.typography.labelSmall,
                    color = Color(0xFFE5E7EB),
                    maxLines = 1,
                )
            }
        }
    }
}

/**
 * 预览区收起态单行状态条：
 * - 左侧点按进入全屏（当传入 [onEnterFullscreen] 时），展示实时状态圆点 + `预览已收起 · <状态>`；
 * - 右侧主色「展开」按钮点按展开 16:9 预览卡。
 */
@Composable
internal fun CollapsedPreviewBar(
    running: Boolean,
    watchdogState: WatchdogState,
    onExpand: () -> Unit,
    modifier: Modifier = Modifier,
    onEnterFullscreen: (() -> Unit)? = null,
) {
    val status = resolvePreviewBadgeStatus(watchdogState, running)
    val (dotColor, statusLabel) = when (status) {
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
    val style = MaaTheme.style
    val scheme = MaterialTheme.colorScheme
    val barShape = RoundedCornerShape(style.radii.card)
    val collapsedSummary = "${stringResource(R.string.tasks_preview_collapsed_prefix)} · $statusLabel"
    val fullscreenLabel = stringResource(R.string.tasks_preview_enter_fullscreen)

    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = barShape,
        color = cardContainerColorOf(scheme, style),
        border = cardBorderOf(scheme, style),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier
                    .weight(1f)
                    .then(
                        if (onEnterFullscreen != null) {
                            Modifier
                                .semantics { contentDescription = "$collapsedSummary, $fullscreenLabel" }
                                .maaClickable(shape = RoundedCornerShape(style.radii.inner), onClick = onEnterFullscreen)
                        } else {
                            Modifier.maaClickable(shape = RoundedCornerShape(style.radii.inner), onClick = onExpand)
                        },
                    )
                    .padding(vertical = MaaDesignTokens.Spacing.xs),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Box(
                    modifier = Modifier
                        .size(MaaDesignTokens.IconSize.dotMd)
                        .clip(CircleShape)
                        .background(dotColor),
                )
                Text(
                    text = collapsedSummary,
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Row(
                modifier = Modifier
                    .maaClickable(shape = RoundedCornerShape(style.radii.inner), onClick = onExpand)
                    .padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.xs),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                Text(
                    text = stringResource(R.string.tasks_preview_expand),
                    style = MaterialTheme.typography.labelMedium.copy(fontWeight = FontWeight.Medium),
                    color = scheme.primary,
                    maxLines = 1,
                )
                Icon(
                    imageVector = Icons.Outlined.KeyboardArrowDown,
                    contentDescription = null,
                    tint = scheme.primary,
                    modifier = Modifier.size(16.dp),
                )
            }
        }
    }
}
