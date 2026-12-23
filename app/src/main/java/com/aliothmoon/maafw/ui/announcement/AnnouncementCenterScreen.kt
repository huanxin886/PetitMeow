package com.aliothmoon.maafw.ui.announcement

import androidx.compose.foundation.BorderStroke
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
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CloudOff
import androidx.compose.material.icons.outlined.DoneAll
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.OpenInBrowser
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.announcement.AnnouncementDisplayItem
import com.aliothmoon.maafw.announcement.AnnouncementRepository
import com.aliothmoon.maafw.announcement.AnnouncementSyncError
import com.aliothmoon.maafw.announcement.AnnouncementSyncStatus
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.theme.cardContainerColorOf
import com.aliothmoon.maafw.ui.components.AnnouncementMarkdownContent
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.components.noticeLazyScrollbar
import kotlinx.coroutines.launch
import org.koin.compose.koinInject
import java.util.Locale

private val DetailDialogCorner = 24.dp
private val DetailDialogMaxWidth = 540.dp
private val DetailScrimColor = Color.Black.copy(alpha = 0.62f)

/**
 * 在线公告中心二级页面：
 * - 顶栏提供返回、手动刷新（带加载指示）与一键全部已读；
 * - 离线/异常态保留本地缓存并展示可重试状态条；
 * - 点击任意公告立即标记已读，在独立不透明模态窗中渲染 Markdown 正文与安全外链。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun AnnouncementCenterScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    repository: AnnouncementRepository = koinInject(),
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val uiState by repository.uiState.collectAsStateWithLifecycle()
    val activeLocale = LocalConfiguration.current.locales[0] ?: Locale.getDefault()
    val listState = rememberLazyListState()

    var selectedItemId by remember { mutableStateOf<String?>(null) }
    var pendingExternalUrl by remember { mutableStateOf<PendingExternalUrl?>(null) }

    LaunchedEffect(repository) {
        repository.ensureOfflineLoaded()
        repository.syncOnStartupIfEnabled()
    }

    val isSyncing = uiState.syncStatus == AnnouncementSyncStatus.SYNCING
    val selectedItem = remember(selectedItemId, uiState.items) {
        selectedItemId?.let { id -> uiState.items.firstOrNull { it.id == id } }
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Text(
                        text = stringResource(R.string.announcement_center_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    if (uiState.unreadCount > 0) {
                        TextButton(
                            onClick = { scope.launch { repository.markAllRead() } },
                            contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.DoneAll,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                            Spacer(Modifier.width(4.dp))
                            Text(
                                text = stringResource(R.string.announcement_action_mark_all_read),
                                style = MaterialTheme.typography.labelLarge,
                                maxLines = 1,
                            )
                        }
                    }
                    IconButton(
                        onClick = {
                            if (!isSyncing) {
                                scope.launch { repository.refreshNow() }
                            }
                        },
                        enabled = !isSyncing,
                    ) {
                        if (isSyncing) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(18.dp),
                                strokeWidth = 2.dp,
                                color = MaterialTheme.colorScheme.primary,
                            )
                        } else {
                            Icon(
                                imageVector = Icons.Outlined.Refresh,
                                contentDescription = stringResource(R.string.announcement_action_refresh),
                            )
                        }
                    }
                },
            )
        },
    ) { padding ->
        LazyColumn(
            state = listState,
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .noticeLazyScrollbar(listState),
            contentPadding = PaddingValues(
                horizontal = MaaTheme.style.layout.pageHorizontalPadding,
                vertical = MaaDesignTokens.Spacing.md,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            if (uiState.syncStatus == AnnouncementSyncStatus.OFFLINE_FALLBACK ||
                uiState.syncStatus == AnnouncementSyncStatus.ERROR
            ) {
                item(key = "status_banner") {
                    AnnouncementStatusBanner(
                        isOfflineFallback = uiState.syncStatus == AnnouncementSyncStatus.OFFLINE_FALLBACK,
                        error = uiState.lastError,
                        onRetry = { scope.launch { repository.refreshNow() } },
                    )
                }
            }

            uiState.lastSyncEpochMs?.let { syncedAt ->
                item(key = "sync_meta") {
                    val formatted = remember(syncedAt) { formatAnnouncementTimestamp(syncedAt) }
                    Text(
                        text = stringResource(R.string.announcement_last_sync_fmt, formatted),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }

            if (uiState.items.isEmpty()) {
                item(key = "empty_state") {
                    AnnouncementEmptyState(
                        syncing = isSyncing,
                        onRefresh = { scope.launch { repository.refreshNow() } },
                    )
                }
            } else {
                items(items = uiState.items, key = { it.id }) { item ->
                    AnnouncementListCard(
                        item = item,
                        locale = activeLocale,
                        onClick = {
                            selectedItemId = item.id
                            if (!item.isRead) {
                                scope.launch { repository.markRead(item.id, item.revision) }
                            }
                        },
                    )
                }
            }
        }
    }

    if (selectedItem != null) {
        AnnouncementDetailDialog(
            item = selectedItem,
            locale = activeLocale,
            onRequestOpenUrl = { url ->
                dispatchAnnouncementUrl(
                    context = context,
                    rawUrl = url,
                    onRequireConfirmation = { pendingExternalUrl = it },
                )
            },
            onDismiss = { selectedItemId = null },
        )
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

@Composable
private fun AnnouncementStatusBanner(
    isOfflineFallback: Boolean,
    error: AnnouncementSyncError?,
    onRetry: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val containerColor = if (isOfflineFallback) palette.warning.container else scheme.errorContainer
    val contentColor = if (isOfflineFallback) palette.warning.content else scheme.error

    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = containerColor,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, contentColor.copy(alpha = 0.28f)),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Icon(
                imageVector = if (isOfflineFallback) Icons.Outlined.CloudOff else Icons.Outlined.ErrorOutline,
                contentDescription = null,
                tint = contentColor,
                modifier = Modifier.size(18.dp),
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                if (isOfflineFallback) {
                    Text(
                        text = stringResource(R.string.announcement_status_offline_cache),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                        color = contentColor,
                    )
                }
                Text(
                    text = announcementSyncErrorText(error),
                    style = MaterialTheme.typography.bodySmall,
                    color = contentColor,
                )
            }
            TextButton(
                onClick = onRetry,
                contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
            ) {
                Text(
                    text = stringResource(R.string.announcement_status_retry),
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = contentColor,
                )
            }
        }
    }
}

@Composable
private fun AnnouncementEmptyState(
    syncing: Boolean,
    onRefresh: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = cardContainerColorOf(scheme, MaaTheme.style),
        border = cardBorderOf(scheme, MaaTheme.style),
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = MaaDesignTokens.Spacing.lg),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 20.dp, vertical = 32.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Icon(
                imageVector = MaaIcons.Announcement,
                contentDescription = null,
                tint = scheme.onSurfaceVariant,
                modifier = Modifier.size(36.dp),
            )
            Text(
                text = stringResource(
                    if (syncing) R.string.announcement_status_syncing else R.string.announcement_empty_title,
                ),
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
                color = scheme.onSurface,
            )
            if (!syncing) {
                Text(
                    text = stringResource(R.string.announcement_empty_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                )
                MaaOutlinedButton(onClick = onRefresh) {
                    Icon(
                        imageVector = Icons.Outlined.Refresh,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.announcement_action_refresh))
                }
            }
        }
    }
}

@Composable
private fun AnnouncementListCard(
    item: AnnouncementDisplayItem,
    locale: Locale,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val localized = remember(item, locale) { item.localizedFor(locale) }
    val previewSummary = remember(localized) {
        localized.summary.ifBlank { excerptFromMarkdown(localized.bodyMarkdown) }
    }
    val publishedLabel = remember(item.publishedAtEpochMs, item.publishedAt) {
        formatAnnouncementTimestamp(item.publishedAtEpochMs, item.publishedAt)
    }
    val cardShape = RoundedCornerShape(style.radii.card)

    Surface(
        shape = cardShape,
        color = cardContainerColorOf(scheme, style),
        border = cardBorderOf(scheme, style),
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = cardShape, onClick = onClick),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = style.cardPaddingHorizontal, vertical = style.cardPaddingVertical),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                if (!item.isRead) {
                    Box(
                        modifier = Modifier
                            .size(MaaDesignTokens.IconSize.dotMd)
                            .clip(CircleShape)
                            .background(scheme.error),
                    )
                }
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
                style = MaterialTheme.typography.titleMedium,
                fontWeight = if (item.isRead) FontWeight.Medium else FontWeight.SemiBold,
                color = scheme.onSurface,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )

            if (previewSummary.isNotBlank()) {
                Text(
                    text = previewSummary,
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 3,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

@Composable
private fun AnnouncementDetailDialog(
    item: AnnouncementDisplayItem,
    locale: Locale,
    onRequestOpenUrl: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    val localized = remember(item, locale) { item.localizedFor(locale) }
    val publishedLabel = remember(item.publishedAtEpochMs, item.publishedAt) {
        formatAnnouncementTimestamp(item.publishedAtEpochMs, item.publishedAt)
    }

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(
            usePlatformDefaultWidth = false,
            decorFitsSystemWindows = false,
        ),
    ) {
        OpaqueTheme {
            val scheme = MaterialTheme.colorScheme
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(DetailScrimColor)
                    .clickable(
                        interactionSource = remember { MutableInteractionSource() },
                        indication = null,
                        onClick = onDismiss,
                    )
                    .systemBarsPadding()
                    .padding(horizontal = 16.dp, vertical = 20.dp),
                contentAlignment = Alignment.Center,
            ) {
                Surface(
                    shape = RoundedCornerShape(DetailDialogCorner),
                    color = scheme.surfaceContainerHigh,
                    border = cardBorderOf(scheme, MaaTheme.style),
                    modifier = Modifier
                        .fillMaxWidth()
                        .widthIn(max = DetailDialogMaxWidth)
                        .heightIn(min = 240.dp, max = 660.dp)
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
                                    text = stringResource(R.string.announcement_published_at_fmt, publishedLabel),
                                    style = MaterialTheme.typography.labelSmall,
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
                                onExternalUrl = onRequestOpenUrl,
                            )
                            Spacer(Modifier.height(4.dp))
                        }

                        Column(
                            modifier = Modifier.fillMaxWidth(),
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            item.actionUrl?.let { url ->
                                MaaOutlinedButton(
                                    onClick = { onRequestOpenUrl(url) },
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
                                onClick = onDismiss,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Text(stringResource(R.string.announcement_action_close))
                            }
                        }
                    }
                }
            }
        }
    }
}
