package com.aliothmoon.maafw.ui.home

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import androidx.annotation.StringRes
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.calculateStartPadding
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.Notifications
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Surface
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.DiagnosticSeverity
import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResolvedEnvironment
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.schedule.AutoStartHelper
import com.aliothmoon.maafw.schedule.AutoStartTarget
import com.aliothmoon.maafw.schedule.OemPowerHints
import com.aliothmoon.maafw.session.ServiceStatus
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.StatusTone
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import kotlinx.coroutines.withContext
import com.aliothmoon.maafw.runner.screenSize
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.ui.i18n.diagnosticsSummaryUiText
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.cardContainerColorOf
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.ui.components.LocalActiveTourAnchor
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCardSurface
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.TourAnchor
import com.aliothmoon.maafw.ui.components.tourAnchor
import java.util.Locale
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.LocalCardRowBleed
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.cardCollapseTransition
import com.aliothmoon.maafw.ui.components.cardExpandTransition
import com.aliothmoon.maafw.ui.components.cardRowClickable
import com.aliothmoon.maafw.ui.components.MaaDiagnosticList
import com.aliothmoon.maafw.ui.components.MaaInfoRow
import com.aliothmoon.maafw.ui.components.MaaLabeledControlRow
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.MaaSwitch
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.UpdatePanelState
import com.aliothmoon.maafw.ui.components.maaClickable

/**
 * 首页版面对齐 MaaMeow：概览（含 App 版本 / 内置资源 / 更新通道 / 更新源）-> 收获统计 -> 控制器 -> 运行模式 -> 权限 -> 双排快捷操作 -> 诊断
 * 启动自检与自动下载策略留在设置页
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun HomeScreen(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    update: UpdatePanelState,
    onSettingsIntent: (SettingsIntent) -> Unit,
    announcementUnreadCount: Int = 0,
    onOpenAnnouncements: () -> Unit = {},
    onOpenFishingStats: () -> Unit = {},
    onOpenFlowerWorkbench: () -> Unit = {},
    modifier: Modifier = Modifier,
) {
    // 取 app 标签（profile 的 app.label）而非 PI 的 name：后者是 PI 自己的标识符，不是对外呈现的名字
    val context = LocalContext.current
    val appLabel = remember(context) {
        context.applicationInfo.loadLabel(context.packageManager).toString()
    }
    val style = MaaTheme.style
    val homeScrollState = rememberScrollState()
    val activeTourAnchor = LocalActiveTourAnchor.current
    val hasUnreadAnnouncement = announcementUnreadCount > 0
    LaunchedEffect(activeTourAnchor) {
        when (activeTourAnchor) {
            TourAnchor.HOME_OVERVIEW, TourAnchor.HOME_HARVEST_STATS -> {
                homeScrollState.animateScrollTo(0)
            }
            TourAnchor.HOME_RUN_MODE -> {
                homeScrollState.animateScrollTo((homeScrollState.maxValue * 0.45f).toInt())
            }
            TourAnchor.HOME_PERMISSIONS -> {
                homeScrollState.animateScrollTo((homeScrollState.maxValue * 0.72f).toInt())
            }
            else -> Unit
        }
    }
    // 标题钉在顶部不随内容滚动
    Column(modifier = modifier.fillMaxSize()) {
        TopAppBar(
            title = {
                Text(
                    text = appLabel,
                    style = MaterialTheme.typography.headlineMedium,
                    fontWeight = if (style.isArcFlatLedger) null else FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            },
            actions = {
                val scheme = MaterialTheme.colorScheme
                val buttonShape = RoundedCornerShape(style.radii.button)
                // 顶栏公告入口固定常显，与本地 welcome 解耦：红点仅反映在线公告未读数，点击直达公告中心
                Surface(
                    shape = buttonShape,
                    color = cardContainerColorOf(scheme, style),
                    border = BorderStroke(1.dp, scheme.outline.copy(alpha = 0.85f)),
                    modifier = Modifier
                        .padding(end = (style.layout.pageHorizontalPadding - 4.dp).coerceAtLeast(8.dp))
                        .heightIn(min = 36.dp)
                        .maaClickable(shape = buttonShape, onClick = onOpenAnnouncements),
                ) {
                    Row(
                        modifier = Modifier.padding(horizontal = 14.dp, vertical = 4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Notifications,
                            contentDescription = null,
                            tint = scheme.onSurfaceVariant,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            text = stringResource(R.string.home_announcement_button),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.Medium,
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                        if (hasUnreadAnnouncement) {
                            Box(
                                modifier = Modifier
                                    .size(7.dp)
                                    .clip(CircleShape)
                                    .background(scheme.error),
                            )
                        }
                    }
                }
            },
            // AppRoot 的 Scaffold 已吃掉状态栏顶部 inset，这里不能再加一次
            windowInsets = WindowInsets(0, 0, 0, 0),
            colors = TopAppBarDefaults.topAppBarColors(
                containerColor = MaterialTheme.colorScheme.background,
                titleContentColor = MaterialTheme.colorScheme.onBackground,
                actionIconContentColor = MaterialTheme.colorScheme.primary,
            ),
        )
        Column(
            modifier = Modifier
                .weight(1f)
                .fillMaxWidth()
                .verticalScroll(homeScrollState)
                .padding(
                    start = style.layout.pageHorizontalPadding,
                    end = style.layout.pageHorizontalPadding,
                    top = MaaDesignTokens.Spacing.sm,
                    bottom = MaaDesignTokens.Spacing.xxl + 72.dp,
                ),
            verticalArrangement = Arrangement.spacedBy(style.sectionSpacing),
        ) {
            Box(modifier = Modifier.tourAnchor(TourAnchor.HOME_OVERVIEW)) {
                OverviewCard(state, onIntent, update, onSettingsIntent)
            }
            Box(modifier = Modifier.tourAnchor(TourAnchor.HOME_HARVEST_STATS)) {
                FishingStatsHomeCard(onClick = onOpenFishingStats)
            }
            // 出不出卡得在锚点外判断：锚点的 Box 里空着也占一份 spacedBy 间距
            state.environment?.takeIf { it.controllerCandidates.size >= 2 }?.let { environment ->
                SettingSearchTarget(SettingAnchors.CONTROLLER) { ControllerCard(environment, state, onIntent) }
            }
            Box(modifier = Modifier.tourAnchor(TourAnchor.HOME_RUN_MODE)) {
                RunModeCard(state, onIntent)
            }
            SettingSearchTarget(SettingAnchors.PERMISSIONS) {
                Box(modifier = Modifier.tourAnchor(TourAnchor.HOME_PERMISSIONS)) {
                    PermissionCard(state, onIntent)
                }
            }
            ServiceActionButtons(state, onIntent, onOpenFlowerWorkbench)
            ProjectDiagnosticsCard(state)
        }
    }

    // 关后台开关检测到后台虚拟屏仍有存活游戏时弹出轻量二选一确认，绝不静默杀屏
    state.pendingForegroundSwitchDialog?.let {
        MaaPromptDialog(
            title = stringResource(R.string.foreground_switch_dialog_title),
            message = stringResource(R.string.foreground_switch_dialog_message),
            icon = Icons.Outlined.WarningAmber,
            confirmText = stringResource(R.string.foreground_switch_action_migrate),
            onConfirm = { onIntent(SessionIntent.ConfirmForegroundSwitchMigrate) },
            neutralText = stringResource(R.string.foreground_switch_action_keep_only),
            onNeutralClick = { onIntent(SessionIntent.ConfirmForegroundSwitchKeepOnly) },
            dismissText = stringResource(R.string.dialog_cancel),
            onDismissRequest = { onIntent(SessionIntent.DismissForegroundSwitchDialog) },
            dismissOnOutsideClick = true,
        )
    }
}

/**
 * 首页统一圆角卡片容器：在不改动全局 `ArcStyleTokens` / `cardBorderOf()` 的前提下，
 * 为首页卡片提供跨深色/浅色/纯黑/Arc 一致可见的 1dp 细描边圆角外框。
 */
@Composable
private fun HomeSectionCard(
    modifier: Modifier = Modifier,
    title: String? = null,
    trailing: (@Composable () -> Unit)? = null,
    onClick: (() -> Unit)? = null,
    content: @Composable ColumnScope.() -> Unit,
) {
    val style = MaaTheme.style
    val scheme = MaterialTheme.colorScheme
    val isGlass = scheme.background == Color.Transparent
    val isDark = scheme.surface.luminance() < 0.5f
    val visibleBorder = when {
        isGlass -> BorderStroke(
            width = MaaDesignTokens.Separator.thickness,
            color = scheme.outline.copy(alpha = 0.45f),
        )
        style.isArcFlatLedger && isDark -> BorderStroke(
            width = 1.dp,
            color = Color.White.copy(alpha = 0.09f),
        )
        else -> BorderStroke(
            width = 1.dp,
            color = scheme.outline.copy(
                alpha = if (style.isArcFlatLedger || style.useTonalElevationOnly) 0.9f else 0.85f,
            ),
        )
    }
    val resolvedPadding = PaddingValues(
        horizontal = style.cardPaddingHorizontal,
        vertical = style.cardPaddingVertical,
    )
    val clickableModifier = if (onClick != null) {
        Modifier.maaClickable(shape = MaterialTheme.shapes.medium, onClick = onClick)
    } else {
        Modifier
    }
    MaaCardSurface(
        modifier = modifier
            .fillMaxWidth()
            .then(clickableModifier),
        color = cardContainerColorOf(scheme, style),
        border = visibleBorder,
    ) {
        CompositionLocalProvider(
            LocalCardRowBleed provides resolvedPadding.calculateStartPadding(LayoutDirection.Ltr),
        ) {
            Column(
                modifier = Modifier.padding(resolvedPadding),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                if (title != null || trailing != null) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        if (title != null) {
                            Text(
                                text = title,
                                style = MaterialTheme.typography.titleMedium,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f, fill = false),
                            )
                        }
                        trailing?.invoke()
                    }
                }
                content()
            }
        }
    }
}

@Composable
private fun OverviewCard(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    update: UpdatePanelState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    // 分辨率展示用设备真实屏幕尺寸（Misc.getScreenSize），与前后台 / 虚拟屏偏好无关
    val context = LocalContext.current
    val screen = remember(context) { screenSize(context) }
    val abiMismatch = remember(context) { com.aliothmoon.maafw.util.AbiCompatibility.detectMissingX8664ForIoApp(context) }
    val isArc = MaaTheme.style.isArcFlatLedger
    HomeSectionCard(title = stringResource(R.string.home_overview)) {
        MaaLabeledControlRow(
            label = stringResource(R.string.home_service_status),
            labelStyle = MaterialTheme.typography.bodyMedium,
            labelColor = if (isArc) {
                MaterialTheme.colorScheme.onSurfaceVariant
            } else {
                MaterialTheme.colorScheme.onSurface
            },
            trailing = { ServiceStatusIndicator(status = state.serviceStatus) },
        )
        MaaInfoRow(
            stringResource(R.string.home_display_resolution),
            "${screen.width} × ${screen.height}",
        )
        if (abiMismatch != null) {
            Text(
                text = stringResource(
                    R.string.abi_mismatch_x86_64_banner,
                    abiMismatch.devicePrimaryAbi,
                    abiMismatch.packageAbi,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
                modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
            )
        }
        UpdateSection(state, onIntent, update, onSettingsIntent)
    }
}

/** 首页紧凑收获统计摘要卡：3 列浅底小卡 + 8dp 品质比例条 + 金/紫/普与炫光汇总，点击直达完整统计报表 */
@Composable
private fun FishingStatsHomeCard(onClick: () -> Unit) {
    val snapshot by FishingStatsBus.state.collectAsStateWithLifecycle()
    val todayKey = remember(snapshot.updatedAtMs) { serverGameDayKey(System.currentTimeMillis()) }
    val today = snapshot.days[todayKey]
    val todayCatches = today?.catches ?: 0
    val displayCpm = if (today != null && today.catchesPerMinute > 0.0) {
        today.catchesPerMinute
    } else {
        snapshot.catchesPerMinute
    }
    val displayCph = if (today != null && today.estimatedCatchesPerHour > 0.0) {
        today.estimatedCatchesPerHour
    } else {
        snapshot.estimatedCatchesPerHour
    }
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette

    HomeSectionCard(onClick = onClick) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_home_card_title),
                    style = MaterialTheme.typography.titleMedium,
                    color = scheme.onSurface,
                )
                if (snapshot.activeSessionId != null) {
                    Box(
                        modifier = Modifier
                            .size(MaaDesignTokens.IconSize.dotSm)
                            .clip(CircleShape)
                            .background(palette.success.content),
                    )
                }
            }
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_home_view_report),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.primary,
                )
                Icon(
                    imageVector = MaaIcons.KeyboardArrowRight,
                    contentDescription = null,
                    tint = scheme.primary,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
            }
        }

        if (snapshot.totalSessions == 0) {
            Text(
                text = stringResource(R.string.fishing_stats_home_empty_hint),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            val fishUnit = stringResource(R.string.fishing_stats_unit_fish)
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                HomeStatTile(
                    label = stringResource(R.string.fishing_stats_home_today),
                    value = "$todayCatches $fishUnit",
                    valueColor = scheme.onSurface,
                    modifier = Modifier.weight(1f),
                )
                HomeStatTile(
                    label = stringResource(R.string.fishing_stats_home_per_min),
                    value = String.format(Locale.US, "%.2f", displayCpm),
                    valueColor = scheme.onSurface,
                    modifier = Modifier.weight(1f),
                )
                HomeStatTile(
                    label = stringResource(R.string.fishing_stats_home_est_hour),
                    value = String.format(Locale.US, "%.1f", displayCph),
                    valueColor = scheme.primary,
                    modifier = Modifier.weight(1f),
                )
            }

            if (snapshot.totalCatches > 0) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(8.dp)
                        .clip(CircleShape)
                        .background(scheme.surfaceVariant),
                    horizontalArrangement = Arrangement.spacedBy(1.dp),
                ) {
                    if (snapshot.goldRarityCatches > 0) {
                        Box(
                            Modifier
                                .weight(snapshot.goldRarityCatches.toFloat())
                                .fillMaxHeight()
                                .background(palette.warning.content),
                        )
                    }
                    if (snapshot.purpleRarityCatches > 0) {
                        Box(
                            Modifier
                                .weight(snapshot.purpleRarityCatches.toFloat())
                                .fillMaxHeight()
                                .background(palette.violet.content),
                        )
                    }
                    if (snapshot.normalRarityCatches > 0) {
                        Box(
                            Modifier
                                .weight(snapshot.normalRarityCatches.toFloat())
                                .fillMaxHeight()
                                .background(scheme.primary),
                        )
                    }
                    if (snapshot.unknownRarityCatches > 0) {
                        Box(
                            Modifier
                                .weight(snapshot.unknownRarityCatches.toFloat())
                                .fillMaxHeight()
                                .background(palette.neutral.content),
                        )
                    }
                }
            }

            val raritySummary = listOf(
                "${stringResource(R.string.fishing_stats_rarity_gold_short)} ${snapshot.goldRarityCatches}",
                "${stringResource(R.string.fishing_stats_rarity_purple_short)} ${snapshot.purpleRarityCatches}",
                "${stringResource(R.string.fishing_stats_rarity_normal_short)} ${snapshot.normalRarityCatches}",
            ).joinToString(" · ")
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = raritySummary,
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f, fill = false),
                )
                Text(
                    text = "${stringResource(R.string.fishing_stats_radiant_label)} ${snapshot.radiantCatches}",
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Medium,
                    color = palette.warning.content,
                    maxLines = 1,
                )
            }
        }
    }
}

@Composable
private fun HomeStatTile(
    label: String,
    value: String,
    valueColor: androidx.compose.ui.graphics.Color,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier
            .clip(RoundedCornerShape(8.dp))
            .background(MaterialTheme.colorScheme.surfaceContainerHigh)
            .padding(horizontal = 6.dp, vertical = 7.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        Text(
            text = value,
            style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.Bold,
            color = valueColor,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

/**
 * 状态点 + 文案 + 忙时转圈
 *
 * 语气到颜色的映射只此一处；`StatusTone.Warning` 在 M3 里没有对应槽位，
 * 用 tertiary 而不是自造颜色——深色主题下自造色多半会撞背景
 */
@Composable
private fun ServiceStatusIndicator(status: ServiceStatus) {
    val isArc = MaaTheme.style.isArcFlatLedger
    val color = when (status.tone) {
        StatusTone.Primary -> if (isArc) MaterialTheme.colorScheme.onPrimaryContainer else MaterialTheme.colorScheme.primary
        StatusTone.Warning -> if (isArc) MaaTheme.palette.warning.content else MaterialTheme.colorScheme.tertiary
        StatusTone.Error -> MaterialTheme.colorScheme.error
        StatusTone.Neutral -> MaterialTheme.colorScheme.onSurfaceVariant
    }
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Box(
            modifier = Modifier
                .size(if (isArc) MaaDesignTokens.IconSize.dotSm else MaaDesignTokens.IconSize.dotMd)
                .clip(CircleShape)
                .background(if (isArc && status.tone == StatusTone.Primary) MaterialTheme.colorScheme.primary else color),
        )
        Text(
            text = status.text.asString(),
            style = MaterialTheme.typography.bodyMedium,
            color = color,
        )
        if (status.busy) {
            CircularProgressIndicator(
                modifier = Modifier.size(MaaDesignTokens.IconSize.xs),
                strokeWidth = MaaDesignTokens.Border.marker,
                color = color,
            )
        }
    }
}


@Composable
private fun PermissionCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    var expanded by remember { mutableStateOf(false) }
    val access = state.remoteAccess
    // 特权进程在线时这几项都能就地代授，按钮文案跟着换：点下去不跳系统页
    val requestText = stringResource(
        if (state.privilegedServiceConnected) {
            R.string.permission_quick_grant
        } else {
            R.string.permission_request
        },
    )
    // 与下方实际渲染的 6 行 PermissionRow 严格一一对应，避免头标满额却在展开后出现未授权项
    val permissionStates = listOf(
        state.remoteAccessGranted,
        state.systemPermissions.overlay,
        state.systemPermissions.storage,
        state.systemPermissions.batteryWhitelist,
        state.systemPermissions.accessibility,
        state.systemPermissions.notification,
    )
    val totalCount = permissionStates.size
    val grantedCount = permissionStates.count { it }
    val allGranted = grantedCount == totalCount
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val context = LocalContext.current
    val oemPowerHint = remember { OemPowerHints.current() }
    var showOemPowerDialog by remember { mutableStateOf(false) }
    var oemAutoStart by remember { mutableStateOf<AutoStartTarget.Oem?>(null) }
    LaunchedEffect(showOemPowerDialog) {
        if (showOemPowerDialog && oemAutoStart == null) {
            oemAutoStart = withContext(MaaDispatchers.IO) {
                AutoStartHelper.resolveTarget(context) as? AutoStartTarget.Oem
            }
        }
    }

    HomeSectionCard(
        title = stringResource(R.string.permission_section),
        trailing = {
            Text(
                text = stringResource(
                    if (allGranted) R.string.home_perm_summary_granted
                    else R.string.home_perm_summary_missing,
                    grantedCount,
                    totalCount,
                ),
                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                color = if (allGranted) scheme.onSurfaceVariant else palette.warning.content,
            )
        },
    ) {
        PermissionRow(
            label = access.configuredBackend.display,
            granted = state.remoteAccessGranted,
            loading = state.remoteAccessGranting,
            onRequest = { onIntent(SessionIntent.RequestRemoteAccess) },
        )

        if (!state.systemPermissions.batteryWhitelist && !expanded) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .clip(RoundedCornerShape(8.dp))
                    .background(palette.warning.container)
                    .padding(horizontal = 10.dp, vertical = 7.dp),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.home_perm_battery_inline_warn),
                    style = MaterialTheme.typography.bodySmall,
                    color = palette.warning.content,
                    modifier = Modifier.weight(1f),
                )
                Text(
                    text = stringResource(R.string.home_perm_battery_inline_action),
                    style = MaterialTheme.typography.labelMedium.copy(
                        fontWeight = FontWeight.SemiBold,
                        textDecoration = TextDecoration.Underline,
                    ),
                    color = palette.warning.content,
                    modifier = Modifier
                        .padding(start = MaaDesignTokens.Spacing.sm)
                        .clip(RoundedCornerShape(6.dp))
                        .clickable(role = Role.Button) {
                            onIntent(
                                SessionIntent.RequestSystemPermission(
                                    SystemPermission.BatteryWhitelist,
                                ),
                            )
                        }
                        .padding(horizontal = 4.dp, vertical = 2.dp),
                )
            }
        }

        HorizontalDivider(
            thickness = MaaDesignTokens.Separator.thickness,
            color = scheme.outlineVariant.copy(alpha = 0.55f),
        )
        ExpandToggle(expanded = expanded, onToggle = { expanded = !expanded })

        AnimatedVisibility(
            visible = expanded,
            enter = cardExpandTransition(),
            exit = cardCollapseTransition(),
        ) {
            // 行间不再另加间距：每行已经定高 32dp，再叠 8dp 会把五行拉得比卡片其余部分都松
            Column {
                PermissionRow(
                    label = stringResource(R.string.permission_overlay),
                    granted = state.systemPermissions.overlay,
                    requestText = requestText,
                    onRequest = {
                        onIntent(SessionIntent.RequestSystemPermission(SystemPermission.Overlay))
                    },
                )
                PermissionRow(
                    label = stringResource(R.string.permission_storage),
                    granted = state.systemPermissions.storage,
                    requestText = requestText,
                    onRequest = {
                        onIntent(SessionIntent.RequestSystemPermission(SystemPermission.Storage))
                    },
                )
                PermissionRow(
                    label = stringResource(R.string.permission_battery),
                    granted = state.systemPermissions.batteryWhitelist,
                    grantedText = stringResource(R.string.permission_battery_added),
                    requestText = requestText,
                    extraActionText = oemPowerHint?.let { stringResource(R.string.home_permission_oem_settings) },
                    onExtraAction = oemPowerHint?.let { { showOemPowerDialog = true } },
                    onRequest = {
                        onIntent(
                            SessionIntent.RequestSystemPermission(SystemPermission.BatteryWhitelist),
                        )
                    },
                )
                PermissionRow(
                    label = stringResource(R.string.permission_accessibility),
                    granted = state.systemPermissions.accessibility,
                    requestText = requestText,
                    onRequest = {
                        onIntent(SessionIntent.RequestSystemPermission(SystemPermission.Accessibility))
                    },
                )
                PermissionRow(
                    label = stringResource(R.string.permission_notification),
                    granted = state.systemPermissions.notification,
                    requestText = requestText,
                    onRequest = {
                        onIntent(SessionIntent.RequestSystemPermission(SystemPermission.Notification))
                    },
                )
                Text(
                    text = stringResource(R.string.permission_keepalive_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(top = MaaDesignTokens.Spacing.sm),
                )
            }
        }
    }

    if (showOemPowerDialog && oemPowerHint != null) {
        MaaPromptDialog(
            title = stringResource(R.string.home_permission_oem_dialog_title),
            message = stringResource(oemPowerHint.stringRes),
            icon = Icons.Outlined.Build,
            confirmText = stringResource(R.string.home_permission_oem_app_details),
            onConfirm = {
                AutoStartHelper.open(context, AutoStartTarget.AppDetails)
                showOemPowerDialog = false
            },
            neutralText = oemAutoStart?.let { stringResource(R.string.home_permission_oem_autostart) },
            onNeutralClick = {
                oemAutoStart?.let { AutoStartHelper.open(context, it) }
                showOemPowerDialog = false
            },
            dismissText = stringResource(R.string.common_close),
            onDismissRequest = { showOemPowerDialog = false },
            dismissOnOutsideClick = true,
        )
    }
}

@Composable
private fun PermissionRow(
    label: String,
    granted: Boolean,
    onRequest: () -> Unit,
    loading: Boolean = false,
    grantedText: String = stringResource(R.string.permission_granted),
    requestText: String = stringResource(R.string.permission_request),
    extraActionText: String? = null,
    onExtraAction: (() -> Unit)? = null,
) {
    MaaLabeledControlRow(
        modifier = Modifier.height(MaaDesignTokens.RowHeight.compact),
        label = label,
        labelStyle = MaterialTheme.typography.bodyMedium,
        trailing = {
            Row(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (extraActionText != null && onExtraAction != null) {
                    TextButton(
                        onClick = onExtraAction,
                        modifier = Modifier.height(MaaDesignTokens.RowHeight.compact),
                        contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm),
                    ) {
                        Text(extraActionText)
                    }
                }
                TextButton(
                    onClick = onRequest,
                    enabled = !granted && !loading,
                    modifier = Modifier.height(MaaDesignTokens.RowHeight.compact),
                    contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm),
                    // 已授权是状态而不是「不可用」，禁用态仍按主色显示
                    colors = ButtonDefaults.textButtonColors(
                        disabledContentColor = MaterialTheme.colorScheme.primary,
                    ),
                ) {
                    if (loading) {
                        CircularProgressIndicator(
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                            strokeWidth = MaaDesignTokens.Border.marker,
                        )
                    } else {
                        Text(if (granted) grantedText else requestText)
                    }
                }
            }
        },
    )
}

@Composable
private fun ExpandToggle(
    expanded: Boolean,
    onToggle: () -> Unit,
    @StringRes expandLabel: Int = R.string.permission_expand,
    @StringRes collapseLabel: Int = R.string.permission_collapse,
) {
    val tint = MaterialTheme.colorScheme.onSurfaceVariant
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .cardRowClickable(LocalCardRowBleed.current, onClick = onToggle)
            .padding(vertical = MaaDesignTokens.Spacing.xs),
        horizontalArrangement = Arrangement.Center,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = stringResource(if (expanded) collapseLabel else expandLabel),
            style = MaterialTheme.typography.bodySmall,
            color = tint,
        )
        MaaExpandChevron(expanded = expanded)
    }
}

/** 项目加载失败或有诊断时才出现；正常态不占版面 */
@Composable
private fun ProjectDiagnosticsCard(state: SessionUiState) {
    val project = state.projectState
    val diagnostics = state.visibleDiagnostics
    if (project is ProjectState.Ready && diagnostics.isEmpty()) return
    HomeSectionCard(title = stringResource(R.string.home_project)) {
        when (project) {
            is ProjectState.Loading -> Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            ) {
                CircularProgressIndicator(modifier = Modifier.padding(MaaDesignTokens.Spacing.xs))
                Text(
                    stringResource(R.string.home_project_loading),
                    style = MaterialTheme.typography.bodyMedium
                )
            }

            is ProjectState.Error -> {
                Text(
                    text = stringResource(R.string.home_project_load_failed),
                    style = MaterialTheme.typography.bodyLarge,
                    color = MaterialTheme.colorScheme.error,
                )
                MaaDiagnosticList(project.diagnostics.take(5))
            }

            is ProjectState.Ready -> {
                var expanded by remember { mutableStateOf(false) }
                val errors = diagnostics.count { it.severity == DiagnosticSeverity.Error }
                Text(
                    text = diagnosticsSummaryUiText(diagnostics.size, errors).asString(),
                    style = MaterialTheme.typography.bodySmall,
                    color = if (errors > 0) {
                        MaterialTheme.colorScheme.error
                    } else {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    },
                )
                // 摘要只有条数，哪条出了问题得点开看；默认收起，免得几十条把首页撑长
                ExpandToggle(
                    expanded = expanded,
                    onToggle = { expanded = !expanded },
                    expandLabel = R.string.home_diagnostics_expand,
                    collapseLabel = R.string.home_diagnostics_collapse,
                )
                AnimatedVisibility(
                    visible = expanded,
                    enter = cardExpandTransition(),
                    exit = cardCollapseTransition(),
                ) {
                    MaaDiagnosticList(diagnostics, showSeverity = true)
                }
            }
        }
    }
}

@Composable
private fun RunModeCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val showSwitch = BuildConfig.MAFW_FOREGROUND_ALLOWED
    val showForegroundOptions = state.runMode == RunMode.FOREGROUND
    if (!showSwitch && !showForegroundOptions) return

    val scheme = MaterialTheme.colorScheme
    HomeSectionCard(title = stringResource(R.string.settings_run_mode)) {
        if (showSwitch) {
            SettingSearchTarget(SettingAnchors.RUN_MODE) {
                RunModeSwitchRow(state = state, onIntent = onIntent)
            }
        }
        // 前台运行选项直接整合在同一张「运行模式」卡片内，依次展开「悬浮控制方式 + 显示悬浮窗」与「前台屏幕比例调节」
        if (showForegroundOptions) {
            if (showSwitch) {
                HorizontalDivider(
                    thickness = MaaDesignTokens.Separator.thickness,
                    color = scheme.outlineVariant.copy(alpha = 0.55f),
                )
            }
            SettingSearchTarget(SettingAnchors.OVERLAY_MODE) {
                OverlayModeSection(state = state, onIntent = onIntent)
            }
            if (state.remoteAccess.configuredBackend.isPrivileged) {
                HorizontalDivider(
                    thickness = MaaDesignTokens.Separator.thickness,
                    color = scheme.outlineVariant.copy(alpha = 0.55f),
                )
                SettingSearchTarget(SettingAnchors.FOREGROUND_RESOLUTION) {
                    ForegroundResolutionSection(onIntent = onIntent)
                }
            }
        }
    }
}

@Composable
private fun RunModeSwitchRow(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val accessibilityOnly = state.remoteAccess.configuredBackend == RemoteBackend.ACCESSIBILITY
    val isBackground = state.runMode == RunMode.BACKGROUND
    val descriptionRes = when {
        accessibilityOnly -> R.string.run_mode_accessibility_foreground_only_hint
        isBackground -> R.string.home_run_mode_bg_desc
        else -> R.string.home_run_mode_fg_desc
    }
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(
            modifier = Modifier.weight(1f),
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Text(
                text = stringResource(
                    if (isBackground) R.string.settings_run_mode_background
                    else R.string.settings_run_mode_foreground,
                ),
                style = MaterialTheme.typography.bodyLarge,
                fontWeight = FontWeight.Medium,
                color = MaterialTheme.colorScheme.onSurface,
            )
            Text(
                text = stringResource(descriptionRes),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        MaaSwitch(
            checked = isBackground,
            enabled = !state.configurationLocked && !accessibilityOnly,
            onCheckedChange = { background ->
                onIntent(
                    SessionIntent.SetRunMode(
                        if (background) RunMode.BACKGROUND else RunMode.FOREGROUND,
                    ),
                )
            },
        )
    }
}

@Composable
private fun OverlayModeSection(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val currentLabel = stringResource(
        when (state.overlayControlMode) {
            OverlayControlMode.FLOAT_BALL -> R.string.settings_overlay_mode_ball
            OverlayControlMode.ACCESSIBILITY -> R.string.settings_overlay_mode_accessibility
        },
    )
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.settings_overlay_mode),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Text(
                text = currentLabel,
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
                color = MaterialTheme.colorScheme.primary,
            )
        }
        MaaSingleChoiceFlow(
            options = listOf(
                OverlayControlMode.FLOAT_BALL to stringResource(R.string.settings_overlay_mode_ball),
                OverlayControlMode.ACCESSIBILITY to stringResource(R.string.settings_overlay_mode_accessibility),
            ),
            selected = state.overlayControlMode,
            enabled = !state.configurationLocked,
            onSelect = { onIntent(SessionIntent.SetOverlayControlMode(it)) },
        )
        Text(
            text = when (state.overlayControlMode) {
                OverlayControlMode.FLOAT_BALL -> stringResource(R.string.settings_overlay_mode_hint_ball)
                OverlayControlMode.ACCESSIBILITY ->
                    stringResource(R.string.settings_overlay_mode_hint_accessibility)
            },
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        // 打开悬浮控制层（按当前后端校验权限并直接放行非 16:9 屏幕）
        MaaOutlinedButton(
            onClick = { onIntent(SessionIntent.ShowOverlay) },
            modifier = Modifier.fillMaxWidth(),
        ) {
            Text(stringResource(R.string.settings_overlay_show))
        }
    }
}

@Composable
private fun ForegroundResolutionSection(onIntent: (SessionIntent) -> Unit) {
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        Text(
            text = stringResource(R.string.foreground_resolution_title),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            text = stringResource(R.string.foreground_resolution_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaButton(
                onClick = { onIntent(SessionIntent.ApplyForegroundResolution) },
                modifier = Modifier.weight(1f),
            ) {
                Text(stringResource(R.string.foreground_resolution_apply), maxLines = 1)
            }
            MaaOutlinedButton(
                onClick = { onIntent(SessionIntent.ResetForegroundResolution) },
                modifier = Modifier.weight(1f),
            ) {
                Text(stringResource(R.string.foreground_resolution_reset), maxLines = 1)
            }
        }
    }
}

/**
 * controller 选择：PI 声明了不止一个 Adb controller 才出（如本地客户端与云游戏各一个），调用方判断
 */
@Composable
private fun ControllerCard(
    environment: ResolvedEnvironment,
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
) {
    MaaCard(
        title = stringResource(R.string.settings_controller),
        collapsible = true,
        initiallyExpanded = false,
        summary = environment.controller.label,
        // 默认收起：搜索落到这张卡时得先展开，否则只闪一下标题
        revealToken = anchorRevealToken(SettingAnchors.CONTROLLER),
    ) {
        MaaSingleChoiceFlow(
            options = environment.controllerCandidates.map { it.name to it.label },
            selected = environment.controller.name,
            enabled = !state.configurationLocked,
            onSelect = { onIntent(SessionIntent.SelectController(it)) },
        )
    }
}
