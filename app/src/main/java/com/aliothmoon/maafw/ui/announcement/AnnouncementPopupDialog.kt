package com.aliothmoon.maafw.ui.announcement

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.OpenInBrowser
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.announcement.AnnouncementDisplayItem
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.ui.components.AnnouncementMarkdownContent
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.util.Locale

private val PopupCorner = 24.dp
private val PopupMaxWidth = 520.dp
private val PopupScrimColor = Color.Black.copy(alpha = 0.62f)

/**
 * 居中悬浮在线公告首屏单弹窗：
 * - 严格排在本地欢迎公告之后出现，同一时间最多展示 1 条最高优先级 `popupMode == ONCE` 公告；
 * - 复用 [AnnouncementMarkdownContent] 渲染正文，对外部非受信 HTTPS 链接强制弹出主机名二次确认；
 * - 存在其余未读公告时在底部展示「另有 N 条未读公告 · 查看全部」，点击直达公告中心。
 */
@Composable
fun AnnouncementPopupDialog(
    item: AnnouncementDisplayItem,
    otherUnreadCount: Int,
    onAcknowledge: () -> Unit,
    onViewAll: () -> Unit,
) {
    val context = LocalContext.current
    val activeLocale = LocalConfiguration.current.locales[0] ?: Locale.getDefault()
    val localized = remember(item, activeLocale) { item.localizedFor(activeLocale) }
    val publishedLabel = remember(item.publishedAtEpochMs, item.publishedAt) {
        formatAnnouncementTimestamp(item.publishedAtEpochMs, item.publishedAt)
    }
    var pendingExternalUrl by remember { mutableStateOf<PendingExternalUrl?>(null) }

    val handleUrl: (String) -> Unit = { url ->
        dispatchAnnouncementUrl(
            context = context,
            rawUrl = url,
            onRequireConfirmation = { pendingExternalUrl = it },
        )
    }

    Dialog(
        onDismissRequest = onAcknowledge,
        properties = DialogProperties(
            usePlatformDefaultWidth = false,
            decorFitsSystemWindows = false,
            dismissOnBackPress = true,
            dismissOnClickOutside = false,
        ),
    ) {
        OpaqueTheme {
            val scheme = MaterialTheme.colorScheme
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(PopupScrimColor)
                    .systemBarsPadding()
                    .padding(horizontal = 16.dp, vertical = 20.dp),
                contentAlignment = Alignment.Center,
            ) {
                Surface(
                    shape = RoundedCornerShape(PopupCorner),
                    color = scheme.surfaceContainerHigh,
                    border = cardBorderOf(scheme, MaaTheme.style),
                    modifier = Modifier
                        .fillMaxWidth()
                        .widthIn(max = PopupMaxWidth)
                        .heightIn(min = 240.dp, max = 640.dp)
                        .clickable(
                            interactionSource = remember { MutableInteractionSource() },
                            indication = null,
                            onClick = {},
                        ),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(20.dp),
                        verticalArrangement = Arrangement.spacedBy(12.dp),
                    ) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Icon(
                                imageVector = MaaIcons.Announcement,
                                contentDescription = null,
                                tint = scheme.primary,
                                modifier = Modifier.size(20.dp),
                            )
                            if (item.pinned) {
                                MaaToneBadge(
                                    text = stringResource(R.string.announcement_badge_pinned),
                                    tone = MaaTheme.palette.info,
                                )
                            }
                            MaaToneBadge(
                                text = announcementSeverityLabel(item.severity),
                                tone = announcementSeverityTone(item.severity),
                            )
                            Spacer(Modifier.weight(1f))
                            if (publishedLabel.isNotBlank()) {
                                Text(
                                    text = publishedLabel,
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    color = scheme.onSurfaceVariant,
                                    maxLines = 1,
                                )
                            }
                        }

                        Text(
                            text = localized.title,
                            style = MaterialTheme.typography.titleLarge,
                            fontWeight = FontWeight.Bold,
                            color = scheme.onSurface,
                        )

                        HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))

                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .weight(1f, fill = false)
                                .verticalScroll(rememberScrollState()),
                        ) {
                            AnnouncementMarkdownContent(
                                markdown = localized.bodyMarkdown,
                                onExternalUrl = handleUrl,
                            )
                            Spacer(Modifier.height(4.dp))
                        }

                        Column(
                            modifier = Modifier.fillMaxWidth(),
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            item.actionUrl?.let { url ->
                                MaaOutlinedButton(
                                    onClick = { handleUrl(url) },
                                    modifier = Modifier.fillMaxWidth(),
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.OpenInBrowser,
                                        contentDescription = null,
                                        modifier = Modifier.size(16.dp),
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Text(
                                        text = localized.actionLabel
                                            ?: stringResource(R.string.announcement_action_open_link),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }

                            MaaButton(
                                onClick = onAcknowledge,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Text(stringResource(R.string.announcement_popup_acknowledge))
                            }

                            if (otherUnreadCount > 0) {
                                Box(
                                    modifier = Modifier.fillMaxWidth(),
                                    contentAlignment = Alignment.Center,
                                ) {
                                    TextButton(
                                        onClick = onViewAll,
                                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                                    ) {
                                        Text(
                                            text = stringResource(
                                                R.string.announcement_popup_other_unread_fmt,
                                                otherUnreadCount,
                                            ),
                                            style = MaterialTheme.typography.labelMedium,
                                            color = scheme.primary,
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

    pendingExternalUrl?.let { pending ->
        AnnouncementExternalUrlConfirmDialog(
            pending = pending,
            onConfirm = {
                val target = pending.url
                pendingExternalUrl = null
                openAnnouncementBrowserUrl(context, target)
            },
            onDismiss = { pendingExternalUrl = null },
        )
    }
}
