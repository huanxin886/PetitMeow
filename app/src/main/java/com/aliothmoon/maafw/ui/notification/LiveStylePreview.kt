package com.aliothmoon.maafw.ui.notification

import android.graphics.Bitmap
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.RunProgressSnapshots
import com.aliothmoon.maafw.notification.live.LiveBackend
import com.aliothmoon.maafw.notification.live.LiveStyle
import com.aliothmoon.maafw.notification.live.LiveTrackerIcon
import com.aliothmoon.maafw.notification.live.RunNotificationContent
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaAppIcon

private val ObsidianSurface = Color(0xFF1A1D24)
private val ObsidianBorder = Color(0x26FFFFFF)
private val ObsidianTextPrimary = Color(0xFFF5F3EE)
private val ObsidianTextSecondary = Color(0xFFA8AEB8)
private val ObsidianTrack = Color(0x33FFFFFF)

private const val PREVIEW_PROGRESS_FRACTION = 0.68f
private const val PREVIEW_PROGRESS_VALUE = 680

/**
 * 实时效果预览托盘：同步呈现状态栏胶囊、流体云/超级岛与系统任务通知三种形态，
 * 直接调用 [LiveStyle.chipText] 与 [LiveStyle.islandTexts]，确保所见即所得。
 */
@Composable
internal fun LiveStylePreviewTray(
    style: LiveStyle,
    icon: Bitmap?,
    activeBackend: LiveBackend,
    modifier: Modifier = Modifier,
) {
    val accent = remember(style.colorScheme, style.customColor) {
        Color(style.progressColor ?: RunProgressSnapshots.BAR_COLOR)
    }
    val appName = stringResource(R.string.app_name)
    val sampleTask = stringResource(R.string.live_style_preview_sample_task)
    val sampleProgress = stringResource(R.string.live_style_preview_sample_progress)
    val sampleLog = stringResource(R.string.live_style_preview_sample_log)
    val sampleContent = remember(sampleTask, sampleProgress, sampleLog) {
        RunNotificationContent(
            title = sampleTask,
            text = sampleLog,
            progressLabel = sampleProgress,
            taskLabel = sampleTask,
            statusLine = sampleLog,
            progress = PREVIEW_PROGRESS_VALUE,
            indeterminate = false,
            barColor = RunProgressSnapshots.BAR_COLOR,
        )
    }
    val hiddenLabel = stringResource(R.string.live_style_preview_chip_hidden)
    val chipText = remember(style, sampleContent) { style.chipText(sampleContent) }
    val islandPreview = remember(style, sampleContent, appName, hiddenLabel) {
        resolveIslandPreviewModel(
            style = style,
            content = sampleContent,
            appName = appName,
            hiddenLabel = hiddenLabel,
        )
    }
    val scheme = MaterialTheme.colorScheme
    val trayShape = RoundedCornerShape(MaaTheme.style.radii.card)

    Surface(
        shape = trayShape,
        color = scheme.surfaceContainerHigh,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness.coerceAtLeast(0.75.dp),
            scheme.outline.copy(alpha = 0.65f),
        ),
        modifier = modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = stringResource(R.string.live_style_preview_title),
                    style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.SemiBold),
                    color = scheme.onSurface,
                )
                PreviewStateTag(
                    text = stringResource(
                        when (activeBackend) {
                            LiveBackend.HYPER_ISLAND -> R.string.notification_live_style_island
                            LiveBackend.LIVE_UPDATE -> R.string.notification_live_style_live_update
                            LiveBackend.PLAIN -> R.string.notification_live_style_plain
                        },
                    ),
                    highlighted = true,
                )
            }

            PreviewSurfaceSection(
                label = stringResource(R.string.live_style_preview_capsule_label),
                isActive = activeBackend == LiveBackend.LIVE_UPDATE,
            ) {
                StatusCapsulePreview(
                    accent = accent,
                    chipText = chipText,
                    trackerIcon = style.trackerIcon,
                    customBitmap = icon,
                )
            }

            PreviewSurfaceSection(
                label = stringResource(R.string.live_style_preview_island_label),
                isActive = activeBackend == LiveBackend.HYPER_ISLAND,
            ) {
                FluidIslandPreview(
                    accent = accent,
                    title = islandPreview.title,
                    subtitle = islandPreview.subtitle,
                    mutedTitle = islandPreview.mutedTitle,
                    trackerIcon = islandPreview.trackerIcon,
                    customBitmap = icon,
                )
            }

            PreviewSurfaceSection(
                label = stringResource(R.string.live_style_preview_plain_label),
                isActive = activeBackend == LiveBackend.PLAIN,
            ) {
                PlainNotificationPreview(
                    accent = accent,
                    title = sampleTask,
                    subtitle = stringResource(R.string.live_style_preview_sample_eta),
                )
            }
        }
    }
}

/**
 * 通知设置页「展示方式」下的紧凑形态示意图：切换超级岛 / 实时更新 / 标准通知栏时直观展示差别。
 */
@Composable
internal fun LiveBackendMiniPreview(
    selected: LiveBackend,
    modifier: Modifier = Modifier,
) {
    val accent = Color(RunProgressSnapshots.BAR_COLOR)
    val sampleTask = stringResource(R.string.live_style_preview_sample_task)
    val sampleProgress = stringResource(R.string.live_style_preview_sample_progress)
    val scheme = MaterialTheme.colorScheme
    val shape = RoundedCornerShape(MaaTheme.style.radii.inner)

    Surface(
        shape = shape,
        color = scheme.surfaceContainerHigh,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.6f)),
        modifier = modifier.fillMaxWidth(),
    ) {
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
        ) {
            when (selected) {
                LiveBackend.LIVE_UPDATE -> StatusCapsulePreview(
                    accent = accent,
                    chipText = "$sampleTask $sampleProgress",
                    trackerIcon = LiveTrackerIcon.DEFAULT,
                    customBitmap = null,
                )
                LiveBackend.HYPER_ISLAND -> FluidIslandPreview(
                    accent = accent,
                    title = sampleTask,
                    subtitle = sampleProgress,
                    trackerIcon = LiveTrackerIcon.APP,
                    customBitmap = null,
                )
                LiveBackend.PLAIN -> PlainNotificationPreview(
                    accent = accent,
                    title = sampleTask,
                    subtitle = stringResource(R.string.live_style_preview_sample_eta),
                )
            }
        }
    }
}

@Composable
private fun PreviewSurfaceSection(
    label: String,
    isActive: Boolean,
    content: @Composable () -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            if (isActive) {
                PreviewStateTag(
                    text = stringResource(R.string.live_style_preview_active_tag),
                    highlighted = false,
                )
            }
        }
        content()
    }
}

@Composable
private fun PreviewStateTag(
    text: String,
    highlighted: Boolean,
) {
    val scheme = MaterialTheme.colorScheme
    val bg = if (highlighted) scheme.primaryContainer else scheme.surface
    val fg = if (highlighted) scheme.onPrimaryContainer else scheme.onSurfaceVariant
    Box(
        modifier = Modifier
            .clip(CircleShape)
            .background(bg)
            .border(0.5.dp, scheme.outline.copy(alpha = 0.5f), CircleShape)
            .padding(horizontal = 8.dp, vertical = 2.dp),
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = fg,
            maxLines = 1,
        )
    }
}

@Composable
private fun StatusCapsulePreview(
    accent: Color,
    chipText: String?,
    trackerIcon: LiveTrackerIcon,
    customBitmap: Bitmap?,
) {
    val hidden = chipText != null && chipText.isEmpty()
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(CircleShape)
            .background(ObsidianSurface)
            .border(0.75.dp, ObsidianBorder, CircleShape)
            .padding(horizontal = 12.dp, vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.SpaceBetween,
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Box(
                contentAlignment = Alignment.Center,
                modifier = Modifier.size(22.dp),
            ) {
                Canvas(modifier = Modifier.size(22.dp)) {
                    val stroke = Stroke(width = 2.2.dp.toPx(), cap = StrokeCap.Round)
                    drawArc(
                        color = ObsidianTrack,
                        startAngle = 0f,
                        sweepAngle = 360f,
                        useCenter = false,
                        style = stroke,
                    )
                    drawArc(
                        color = accent,
                        startAngle = -90f,
                        sweepAngle = 360f * PREVIEW_PROGRESS_FRACTION,
                        useCenter = false,
                        style = stroke,
                    )
                }
                LiveTrackerBadge(
                    trackerIcon = trackerIcon,
                    customBitmap = customBitmap,
                    accent = accent,
                    size = 11.dp,
                )
            }
            Text(
                text = if (hidden) {
                    stringResource(R.string.live_style_preview_chip_hidden)
                } else {
                    chipText ?: stringResource(R.string.live_style_preview_sample_progress)
                },
                style = MaterialTheme.typography.labelMedium,
                color = if (hidden) ObsidianTextSecondary else ObsidianTextPrimary,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Text(
            text = stringResource(R.string.live_style_preview_sample_percent),
            style = MaterialTheme.typography.labelMedium.copy(fontWeight = FontWeight.SemiBold),
            color = accent,
            maxLines = 1,
        )
    }
}

@Composable
private fun FluidIslandPreview(
    accent: Color,
    title: String,
    subtitle: String,
    trackerIcon: LiveTrackerIcon,
    customBitmap: Bitmap?,
    mutedTitle: Boolean = false,
) {
    val islandShape = RoundedCornerShape(18.dp)
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .clip(islandShape)
            .background(ObsidianSurface)
            .border(0.75.dp, ObsidianBorder, islandShape)
            .padding(horizontal = 14.dp, vertical = 12.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Box(
                contentAlignment = Alignment.Center,
                modifier = Modifier
                    .size(28.dp)
                    .clip(CircleShape)
                    .background(accent.copy(alpha = 0.18f))
                    .border(0.75.dp, accent.copy(alpha = 0.5f), CircleShape),
            ) {
                LiveTrackerBadge(
                    trackerIcon = trackerIcon,
                    customBitmap = customBitmap,
                    accent = accent,
                    size = 16.dp,
                )
            }
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(1.dp),
            ) {
                Text(
                    text = title,
                    style = MaterialTheme.typography.labelLarge,
                    color = if (mutedTitle) ObsidianTextSecondary else ObsidianTextPrimary,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                if (subtitle.isNotBlank()) {
                    Text(
                        text = subtitle,
                        style = MaterialTheme.typography.bodySmall,
                        color = ObsidianTextSecondary,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
            Box(
                modifier = Modifier
                    .clip(CircleShape)
                    .background(Color.White.copy(alpha = 0.12f))
                    .border(0.5.dp, Color.White.copy(alpha = 0.2f), CircleShape)
                    .padding(horizontal = 10.dp, vertical = 4.dp),
            ) {
                Text(
                    text = stringResource(R.string.live_style_preview_stop),
                    style = MaterialTheme.typography.labelSmall,
                    color = ObsidianTextPrimary,
                    maxLines = 1,
                )
            }
        }
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Box(
                modifier = Modifier
                    .weight(1f)
                    .height(5.dp)
                    .clip(CircleShape)
                    .background(ObsidianTrack),
            ) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth(PREVIEW_PROGRESS_FRACTION)
                        .height(5.dp)
                        .clip(CircleShape)
                        .background(accent),
                )
            }
            Text(
                text = stringResource(R.string.live_style_preview_sample_percent),
                style = MaterialTheme.typography.labelSmall,
                color = ObsidianTextSecondary,
                maxLines = 1,
            )
        }
    }
}

@Composable
private fun PlainNotificationPreview(
    accent: Color,
    title: String,
    subtitle: String,
) {
    val scheme = MaterialTheme.colorScheme
    val cardShape = RoundedCornerShape(14.dp)
    Surface(
        shape = cardShape,
        color = scheme.surface,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.7f)),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaAppIcon(
                        packageName = LocalContext.current.packageName,
                        size = 16.dp,
                    )
                    Text(
                        text = stringResource(R.string.app_name),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                    )
                }
                Text(
                    text = stringResource(R.string.live_style_preview_now),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = title,
                        style = MaterialTheme.typography.labelLarge,
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = subtitle,
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                Spacer(Modifier.width(8.dp))
                Box(
                    modifier = Modifier
                        .clip(CircleShape)
                        .border(0.75.dp, scheme.outline, CircleShape)
                        .padding(horizontal = 10.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.live_style_preview_stop),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurface,
                        maxLines = 1,
                    )
                }
            }
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(4.dp)
                    .clip(CircleShape)
                    .background(scheme.surfaceVariant),
            ) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth(PREVIEW_PROGRESS_FRACTION)
                        .height(4.dp)
                        .clip(CircleShape)
                        .background(accent),
                )
            }
        }
    }
}

@Composable
private fun LiveTrackerBadge(
    trackerIcon: LiveTrackerIcon,
    customBitmap: Bitmap?,
    accent: Color,
    size: Dp,
) {
    when (trackerIcon) {
        LiveTrackerIcon.DEFAULT -> Image(
            painter = painterResource(R.drawable.ic_progress_tracker),
            contentDescription = null,
            modifier = Modifier
                .size(size)
                .clip(CircleShape),
        )
        LiveTrackerIcon.APP -> MaaAppIcon(
            packageName = LocalContext.current.packageName,
            size = size,
        )
        LiveTrackerIcon.CUSTOM -> {
            if (customBitmap != null) {
                val image = remember(customBitmap) { customBitmap.asImageBitmap() }
                Image(
                    bitmap = image,
                    contentDescription = null,
                    modifier = Modifier
                        .size(size)
                        .clip(CircleShape),
                )
            } else {
                Box(
                    modifier = Modifier
                        .size(size)
                        .clip(CircleShape)
                        .background(accent),
                )
            }
        }
    }
}

/**
 * 超级岛预览行展示模型，使文案与图标映射规则可独立单测。
 */
internal data class IslandPreviewModel(
    val title: String,
    val subtitle: String,
    val mutedTitle: Boolean,
    val trackerIcon: LiveTrackerIcon,
)

/**
 * 将 [LiveStyle] 与示例帧映射为超级岛预览数据：
 * - 不将 AOD 文本回填到副标题，也不把 NONE 档位回填为任务名，与 `RunNotificationFactory.islandExtras` 保持一致；
 * - 超级岛没有 Android 16 进度圆点，[LiveTrackerIcon.DEFAULT] 沿用应用图标。
 */
internal fun resolveIslandPreviewModel(
    style: LiveStyle,
    content: RunNotificationContent,
    appName: String,
    hiddenLabel: String,
): IslandPreviewModel {
    val texts = style.islandTexts(content, appName)
    val effectiveIcon = when (style.trackerIcon) {
        LiveTrackerIcon.DEFAULT -> LiveTrackerIcon.APP
        LiveTrackerIcon.APP, LiveTrackerIcon.CUSTOM -> style.trackerIcon
    }
    return if (texts.leftTitle.isEmpty() && texts.leftContent.isEmpty()) {
        IslandPreviewModel(
            title = hiddenLabel,
            subtitle = "",
            mutedTitle = true,
            trackerIcon = effectiveIcon,
        )
    } else {
        IslandPreviewModel(
            title = texts.leftTitle,
            subtitle = texts.leftContent,
            mutedTitle = false,
            trackerIcon = effectiveIcon,
        )
    }
}
