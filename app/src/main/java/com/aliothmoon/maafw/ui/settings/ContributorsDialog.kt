package com.aliothmoon.maafw.ui.settings

import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.widget.Toast
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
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
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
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
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.core.net.toUri
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaPressIndication
import com.aliothmoon.maafw.ui.components.maaClickable
import kotlinx.coroutines.launch
import timber.log.Timber
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

private val DialogCornerRadius = 24.dp
private val DialogMaxWidth = 520.dp
private val DialogMinHeight = 320.dp
private const val DialogWidthFraction = 0.92f
private const val DialogMaxHeightFraction = 0.86f
private const val DialogEnterDurationMs = 200
private const val DialogScrimAlpha = 0.45f
private val WallAvatarSize = 42.dp
private val ListAvatarSize = 38.dp
private val PillHeight = 34.dp
private val ConfirmButtonHeight = 46.dp
private val ConfirmButtonCorner = 12.dp
private val LocalTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm")

/**
 * 开发者与贡献者展示弹窗：
 * - 离线首屏秒开：先读本地缓存 / 内置快照展示全部头像墙与贡献者列表；
 * - 仅在弹窗打开且本地缓存超 24 小时，或用户点击刷新按钮时，才发起远端同步；
 * - 适配亮色 / 深色 / 纯黑四套主题。
 */
@Composable
internal fun ContributorsDialog(
    repository: ContributorsRepository,
    onSnapshotUpdated: (Int) -> Unit = {},
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    var snapshot by remember { mutableStateOf<ContributorsSnapshot?>(null) }
    var selectedFilter by remember { mutableStateOf(ContributorFilter.ALL) }
    var refreshing by remember { mutableStateOf(false) }
    var statusNotice by remember { mutableStateOf<String?>(null) }

    suspend fun performRefresh(showToastOnResult: Boolean) {
        if (refreshing) return
        refreshing = true
        val result = repository.refreshFromRemote()
        when (result) {
            is ContributorsRefreshResult.Success -> {
                snapshot = result.snapshot
                statusNotice = null
                val total = result.snapshot.payload.stats.total
                onSnapshotUpdated(total)
                if (showToastOnResult) {
                    Toast.makeText(
                        context,
                        context.getString(R.string.contributors_refresh_success, total),
                        Toast.LENGTH_SHORT,
                    ).show()
                }
            }

            is ContributorsRefreshResult.Failure -> {
                if (snapshot == null && result.fallback != null) {
                    snapshot = result.fallback
                    onSnapshotUpdated(result.fallback.payload.stats.total)
                }
                val notice = context.getString(R.string.contributors_refresh_failed, result.errorMessage)
                statusNotice = notice
                if (showToastOnResult) {
                    Toast.makeText(context, notice, Toast.LENGTH_LONG).show()
                }
            }
        }
        refreshing = false
    }

    LaunchedEffect(repository) {
        val offline = repository.loadOfflineSnapshot()
        if (offline != null) {
            snapshot = offline
            onSnapshotUpdated(offline.payload.stats.total)
        }
        // 仅在弹窗被用户显式打开且缓存已超过 24 小时才自动静默更新一次，启动期零联网
        if (repository.isCacheExpired()) {
            performRefresh(showToastOnResult = false)
        }
    }

    val progress = remember { Animatable(0f) }
    LaunchedEffect(Unit) {
        progress.animateTo(1f, tween(DialogEnterDurationMs, easing = FastOutSlowInEasing))
    }

    OpaqueTheme {
        val colorScheme = MaterialTheme.colorScheme
        val isDark = colorScheme.surface.luminance() < 0.5f
        val cardColor = if (isDark) colorScheme.surfaceContainerHigh else colorScheme.surfaceContainerLowest
        val dividerColor = colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.16f else 0.12f)

        Dialog(
            onDismissRequest = onDismiss,
            properties = DialogProperties(
                usePlatformDefaultWidth = false,
                decorFitsSystemWindows = false,
            ),
        ) {
            Box(modifier = Modifier.fillMaxSize()) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .drawBehind { drawRect(Color.Black, alpha = DialogScrimAlpha * progress.value) }
                        .pointerInput(onDismiss) {
                            detectTapGestures(onTap = { onDismiss() })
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
                            .fillMaxWidth(DialogWidthFraction)
                            .widthIn(max = DialogMaxWidth)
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
                                .padding(horizontal = 20.dp, vertical = 18.dp),
                        ) {
                            ContributorsDialogHeader(
                                snapshot = snapshot,
                                refreshing = refreshing,
                                onRefresh = {
                                    scope.launch { performRefresh(showToastOnResult = true) }
                                },
                            )

                            val currentPayload = snapshot?.payload
                            val stats = currentPayload?.stats ?: ContributorStats()
                            val filteredContributors = remember(currentPayload, selectedFilter) {
                                currentPayload?.let {
                                    ContributorsRepository.sortContributors(it.contributors, selectedFilter)
                                }.orEmpty()
                            }

                            Spacer(Modifier.height(12.dp))
                            ContributorFilterBar(
                                stats = stats,
                                selected = selectedFilter,
                                isDark = isDark,
                                onSelect = { selectedFilter = it },
                            )

                            if (!statusNotice.isNullOrBlank()) {
                                Spacer(Modifier.height(8.dp))
                                Surface(
                                    color = colorScheme.surfaceContainerLow,
                                    shape = MaterialTheme.shapes.small,
                                    modifier = Modifier.fillMaxWidth(),
                                ) {
                                    Text(
                                        text = statusNotice.orEmpty(),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = colorScheme.onSurfaceVariant,
                                        modifier = Modifier.padding(
                                            horizontal = MaaDesignTokens.Spacing.sm,
                                            vertical = MaaDesignTokens.Spacing.xs,
                                        ),
                                        maxLines = 2,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }

                            Spacer(Modifier.height(12.dp))
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .weight(1f, fill = false),
                            ) {
                                if (filteredContributors.isEmpty() && !refreshing) {
                                    Text(
                                        text = stringResource(R.string.contributors_empty),
                                        style = MaterialTheme.typography.bodyMedium,
                                        color = colorScheme.onSurfaceVariant,
                                        modifier = Modifier
                                            .align(Alignment.Center)
                                            .padding(vertical = 32.dp),
                                    )
                                } else {
                                    LazyColumn(
                                        modifier = Modifier.fillMaxWidth(),
                                        contentPadding = PaddingValues(vertical = 4.dp),
                                        verticalArrangement = Arrangement.spacedBy(8.dp),
                                    ) {
                                        item(key = "avatar-wall") {
                                            AvatarWallCard(
                                                contributors = filteredContributors,
                                                repository = repository,
                                                onAvatarClick = { entry ->
                                                    context.openGitHubProfileSafe(entry.htmlUrl)
                                                },
                                            )
                                        }
                                        item(key = "list-header") {
                                            Text(
                                                text = stringResource(R.string.contributors_list_title),
                                                style = MaterialTheme.typography.labelLarge,
                                                fontWeight = FontWeight.SemiBold,
                                                color = colorScheme.onSurfaceVariant,
                                                modifier = Modifier.padding(top = 6.dp, bottom = 2.dp),
                                            )
                                        }
                                        items(
                                            items = filteredContributors,
                                            key = { it.login },
                                        ) { entry ->
                                            ContributorRowCard(
                                                entry = entry,
                                                repository = repository,
                                                onClick = { context.openGitHubProfileSafe(entry.htmlUrl) },
                                            )
                                        }
                                    }
                                }
                            }

                            Spacer(Modifier.height(12.dp))
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(1.dp)
                                    .background(dividerColor),
                            )
                            Spacer(Modifier.height(14.dp))

                            MaaButton(
                                onClick = onDismiss,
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
                                    text = stringResource(R.string.contributors_close),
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

@Composable
private fun ContributorsDialogHeader(
    snapshot: ContributorsSnapshot?,
    refreshing: Boolean,
    onRefresh: () -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    val originLabel = snapshot?.let { snap ->
        val originRes = when (snap.origin) {
            ContributorsDataOrigin.BUNDLED -> R.string.contributors_source_bundled
            ContributorsDataOrigin.CACHE -> R.string.contributors_source_cache
            ContributorsDataOrigin.REMOTE -> R.string.contributors_source_remote
        }
        val formattedTime = formatTimestampLabel(snap)
        val originText = stringResource(originRes)
        if (formattedTime != null) {
            "${stringResource(R.string.contributors_updated_at, formattedTime)} · $originText"
        } else {
            originText
        }
    }

    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Icon(
            imageVector = Icons.Outlined.Groups,
            contentDescription = null,
            tint = colorScheme.primary,
            modifier = Modifier.size(MaaDesignTokens.IconSize.rowLeading),
        )
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = stringResource(R.string.contributors_dialog_title),
                style = MaterialTheme.typography.titleLarge.copy(
                    fontSize = 19.sp,
                    lineHeight = 24.sp,
                    fontWeight = FontWeight.Bold,
                ),
                color = colorScheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            if (refreshing) {
                Text(
                    text = stringResource(R.string.contributors_refreshing),
                    style = MaterialTheme.typography.bodySmall,
                    color = colorScheme.primary,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            } else if (originLabel != null) {
                Text(
                    text = originLabel,
                    style = MaterialTheme.typography.bodySmall,
                    color = colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        IconButton(
            onClick = onRefresh,
            enabled = !refreshing,
            modifier = Modifier.size(40.dp),
        ) {
            if (refreshing) {
                CircularProgressIndicator(
                    modifier = Modifier.size(18.dp),
                    strokeWidth = MaaDesignTokens.Border.spinner,
                    color = colorScheme.primary,
                )
            } else {
                Icon(
                    imageVector = MaaIcons.Refresh,
                    contentDescription = stringResource(R.string.contributors_refresh),
                    tint = colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
            }
        }
    }
}

@Composable
private fun ContributorFilterBar(
    stats: ContributorStats,
    selected: ContributorFilter,
    isDark: Boolean,
    onSelect: (ContributorFilter) -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    val pillShape = RoundedCornerShape(PillHeight / 2)
    val unselectedBorder = colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.24f else 0.22f)

    val items = listOf(
        ContributorFilter.ALL to stringResource(R.string.contributors_filter_all, stats.total),
        ContributorFilter.PETITMEOW to stringResource(R.string.contributors_filter_petitmeow, stats.petitmeow),
        ContributorFilter.UPSTREAM to stringResource(R.string.contributors_filter_upstream, stats.upstream),
    )

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState())
            .selectableGroup(),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        items.forEach { (filter, label) ->
            val isSelected = filter == selected
            Surface(
                shape = pillShape,
                color = if (isSelected) colorScheme.primaryContainer else Color.Transparent,
                border = if (isSelected) null else BorderStroke(1.dp, unselectedBorder),
                modifier = Modifier
                    .height(PillHeight)
                    .selectable(
                        selected = isSelected,
                        role = Role.Tab,
                        interactionSource = null,
                        indication = MaaPressIndication(pillShape),
                        onClick = { onSelect(filter) },
                    ),
            ) {
                Box(
                    contentAlignment = Alignment.Center,
                    modifier = Modifier.padding(horizontal = 14.dp),
                ) {
                    Text(
                        text = label,
                        style = MaterialTheme.typography.labelLarge.copy(
                            fontSize = 13.sp,
                            fontWeight = if (isSelected) FontWeight.SemiBold else FontWeight.Normal,
                        ),
                        color = if (isSelected) colorScheme.onPrimaryContainer else colorScheme.onSurfaceVariant,
                        maxLines = 1,
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun AvatarWallCard(
    contributors: List<ContributorEntry>,
    repository: ContributorsRepository,
    onAvatarClick: (ContributorEntry) -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    Surface(
        color = colorScheme.surfaceContainerLow,
        shape = RoundedCornerShape(16.dp),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 12.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Text(
                text = stringResource(R.string.contributors_wall_title),
                style = MaterialTheme.typography.labelMedium,
                color = colorScheme.onSurfaceVariant,
            )
            FlowRow(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.CenterHorizontally),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                contributors.forEach { entry ->
                    Box(
                        modifier = Modifier
                            .clip(CircleShape)
                            .maaClickable { onAvatarClick(entry) },
                    ) {
                        ContributorAvatar(
                            entry = entry,
                            repository = repository,
                            size = WallAvatarSize,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun ContributorRowCard(
    entry: ContributorEntry,
    repository: ContributorsRepository,
    onClick: () -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    Surface(
        color = colorScheme.surfaceContainerLow,
        shape = RoundedCornerShape(14.dp),
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(14.dp))
            .maaClickable(onClick = onClick),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            ContributorAvatar(
                entry = entry,
                repository = repository,
                size = ListAvatarSize,
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(3.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = entry.login,
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.SemiBold,
                        color = colorScheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f, fill = false),
                    )
                    if (entry.hasPetitmeow) {
                        SourceBadge(
                            text = stringResource(R.string.contributors_badge_petitmeow),
                            containerColor = colorScheme.primaryContainer,
                            contentColor = colorScheme.onPrimaryContainer,
                        )
                    }
                    if (entry.hasUpstream) {
                        SourceBadge(
                            text = stringResource(R.string.contributors_badge_upstream),
                            containerColor = colorScheme.secondaryContainer,
                            contentColor = colorScheme.onSecondaryContainer,
                        )
                    }
                }
                val commitSummary = when {
                    entry.hasPetitmeow && entry.hasUpstream -> stringResource(
                        R.string.contributors_commits_both,
                        entry.totalCommits,
                        entry.petitmeowCommits,
                        entry.upstreamCommits,
                    )

                    entry.hasPetitmeow -> stringResource(
                        R.string.contributors_commits_petitmeow,
                        entry.petitmeowCommits,
                    )

                    else -> stringResource(
                        R.string.contributors_commits_upstream,
                        entry.upstreamCommits,
                    )
                }
                Text(
                    text = commitSummary,
                    style = MaterialTheme.typography.bodySmall,
                    color = colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Icon(
                imageVector = MaaIcons.ExternalLink,
                contentDescription = stringResource(R.string.contributors_open_profile_desc, entry.login),
                tint = colorScheme.onSurfaceVariant,
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
        }
    }
}

@Composable
private fun SourceBadge(
    text: String,
    containerColor: Color,
    contentColor: Color,
) {
    Surface(
        color = containerColor,
        shape = RoundedCornerShape(6.dp),
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = contentColor,
            maxLines = 1,
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
        )
    }
}

@Composable
private fun ContributorAvatar(
    entry: ContributorEntry,
    repository: ContributorsRepository,
    size: Dp,
) {
    val colorScheme = MaterialTheme.colorScheme
    var bitmap by remember(entry.login, entry.avatarUrl) {
        mutableStateOf<Bitmap?>(repository.getCachedAvatar(entry.login))
    }

    LaunchedEffect(entry.login, entry.avatarUrl) {
        if (bitmap == null) {
            bitmap = repository.loadAvatar(entry)
        }
    }

    val borderColor = colorScheme.outlineVariant.copy(alpha = 0.55f)
    val loaded = bitmap
    if (loaded != null) {
        Image(
            bitmap = loaded.asImageBitmap(),
            contentDescription = entry.login,
            contentScale = ContentScale.Crop,
            modifier = Modifier
                .size(size)
                .clip(CircleShape)
                .border(1.dp, borderColor, CircleShape),
        )
    } else {
        // 离线或图片加载失败时回落 Material 3 主题色圆形首字母头像
        val paletteIndex = (entry.login.lowercase(Locale.ROOT).hashCode() and 0x7FFFFFFF) % 3
        val (bgColor, fgColor) = when (paletteIndex) {
            0 -> colorScheme.primaryContainer to colorScheme.onPrimaryContainer
            1 -> colorScheme.secondaryContainer to colorScheme.onSecondaryContainer
            else -> colorScheme.tertiaryContainer to colorScheme.onTertiaryContainer
        }
        val initial = entry.login.firstOrNull { !it.isWhitespace() }?.uppercaseChar()?.toString() ?: "?"
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier
                .size(size)
                .clip(CircleShape)
                .background(bgColor)
                .border(1.dp, borderColor, CircleShape),
        ) {
            Text(
                text = initial,
                style = MaterialTheme.typography.labelLarge,
                fontWeight = FontWeight.SemiBold,
                color = fgColor,
            )
        }
    }
}

private fun formatTimestampLabel(snapshot: ContributorsSnapshot): String? {
    val millis = snapshot.lastUpdatedMillis
    if (millis != null && millis > 0L) {
        return runCatching {
            Instant.ofEpochMilli(millis)
                .atZone(ZoneId.systemDefault())
                .format(LocalTimeFormatter)
        }.getOrNull()
    }
    val rawIso = snapshot.payload.generatedAt
    if (rawIso.isBlank()) return null
    return runCatching {
        Instant.parse(rawIso)
            .atZone(ZoneId.systemDefault())
            .format(LocalTimeFormatter)
    }.getOrElse { rawIso.take(10) }
}

private fun Context.openGitHubProfileSafe(url: String) {
    val trimmed = url.trim()
    if (!trimmed.startsWith("https://", ignoreCase = true)) return
    val intent = Intent(Intent.ACTION_VIEW, trimmed.toUri()).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { startActivity(intent) }
        .onFailure { Timber.w(it, "No activity handles GitHub profile URL %s", trimmed) }
}
