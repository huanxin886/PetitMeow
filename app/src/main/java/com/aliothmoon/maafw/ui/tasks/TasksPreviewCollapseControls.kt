package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.KeyboardArrowDown
import androidx.compose.material.icons.outlined.KeyboardArrowUp
import androidx.compose.material.icons.outlined.OndemandVideo
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.privileged.WatchdogState
import com.aliothmoon.maafw.theme.MaaDesignTokens

/**
 * 在不修改 [TaskWorkspace] 签名的前提下，将任务页的「打开在线兑换码全屏页」导航回调透传给 [TaskOptionSheet]。
 * 为 null 时由 [TaskOptionContent] 回退至内置弹窗，保持独立预览与旧调用方兼容。
 */
internal val LocalOpenRedeemCodes = staticCompositionLocalOf<(() -> Unit)?> { null }

/**
 * 嵌入在实时预览卡片右下角的收起胶囊，配色对齐右上角 [WatchdogStatusBadge]；
 * 自身消费点击事件，避免误触外层卡片的全屏入口。
 */
@Composable
internal fun PreviewCollapsePill(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(
        onClick = onClick,
        modifier = modifier,
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
        color = Color.Black.copy(alpha = 0.52f),
        contentColor = Color.White,
    ) {
        Row(
            modifier = Modifier.padding(
                horizontal = MaaDesignTokens.Spacing.sm,
                vertical = MaaDesignTokens.Spacing.xs,
            ),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.KeyboardArrowUp,
                contentDescription = null,
                tint = Color.White,
                modifier = Modifier.size(16.dp),
            )
            Text(
                text = stringResource(R.string.tasks_preview_collapse),
                style = MaterialTheme.typography.labelSmall,
                color = Color.White,
                maxLines = 1,
            )
        }
    }
}

/**
 * 预览区收起态单行展开条：样式对齐 [CompactMinimapShortcut]，
 * 卸载底层 `LivePreview` 以将全部剩余高度释放给任务队列，同时保留实时状态指示。
 */
@Composable
internal fun CollapsedPreviewBar(
    running: Boolean,
    watchdogState: WatchdogState,
    onExpand: () -> Unit,
    modifier: Modifier = Modifier,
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

    Surface(
        onClick = onExpand,
        modifier = modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
        color = MaterialTheme.colorScheme.surfaceContainer,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outline),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Icon(
                imageVector = Icons.Outlined.OndemandVideo,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.primary,
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            Text(
                text = stringResource(R.string.tasks_live_preview),
                style = MaterialTheme.typography.labelLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            Surface(
                shape = RoundedCornerShape(999.dp),
                color = MaterialTheme.colorScheme.surfaceContainerHigh,
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Box(
                        modifier = Modifier
                            .size(MaaDesignTokens.IconSize.dotMd)
                            .clip(CircleShape)
                            .background(dotColor),
                    )
                    Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                    Text(
                        text = statusLabel,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                    )
                }
            }
            Text(
                text = stringResource(R.string.tasks_preview_expand),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
            )
            Icon(
                imageVector = Icons.Outlined.KeyboardArrowDown,
                contentDescription = stringResource(R.string.tasks_preview_expand),
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(18.dp),
            )
        }
    }
}
