package com.aliothmoon.maafw.ui.home

import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import androidx.annotation.StringRes
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import android.app.Activity
import android.content.Intent
import android.provider.Settings
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.CropFree
import androidx.compose.material.icons.outlined.Link
import androidx.compose.material.icons.outlined.LinkOff
import androidx.compose.material.icons.outlined.WarningAmber
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.ui.calibration.CalibrationActivity
import com.aliothmoon.maafw.privileged.RemoteAccessCoordinator
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.LocalContentColor
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.DiagnosticSeverity
import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResolvedEnvironment
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.session.ServiceStatus
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.StatusTone
import com.aliothmoon.maafw.runner.screenSize
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.ui.i18n.diagnosticsSummaryUiText
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.ui.components.LocalActiveTourAnchor
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCardSurface
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.MaaFlatLedgerSection
import com.aliothmoon.maafw.ui.components.TourAnchor
import com.aliothmoon.maafw.ui.components.tourAnchor
import java.util.Locale
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSemanticOutlinedButton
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
 * 首页版面对齐 MaaMeow：概览（含更新区块）-> 资源 -> 运行模式 -> 权限 -> 服务入口 -> 诊断
 * 资源选择、运行模式与更新源/渠道从设置页迁来，避免与任务页重复；
 * 启动自检与自动下载开关仍在设置页
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun HomeScreen(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    update: UpdatePanelState,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onOpenFishingStats: () -> Unit = {},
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
                )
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
                OverviewCard(state, update, onSettingsIntent)
            }
            Box(modifier = Modifier.tourAnchor(TourAnchor.HOME_HARVEST_STATS)) {
                FishingStatsHomeCard(onClick = onOpenFishingStats)
            }
            SettingSearchTarget(SettingAnchors.RESOURCE) { ResourceCard(state, onIntent) }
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
            ServiceActionButtons(state, onIntent)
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

@Composable
private fun OverviewCard(
    state: SessionUiState,
    update: UpdatePanelState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    // 分辨率展示用设备真实屏幕尺寸（Misc.getScreenSize），与前后台 / 虚拟屏偏好无关
    val context = LocalContext.current
    val screen = remember(context) { screenSize(context) }
    val abiMismatch = remember(context) { com.aliothmoon.maafw.util.AbiCompatibility.detectMissingX8664ForIoApp(context) }
    val isArc = MaaTheme.style.isArcFlatLedger
    val body: @Composable androidx.compose.foundation.layout.ColumnScope.() -> Unit = {
        MaaInfoRow(
            stringResource(R.string.home_display_resolution),
            "${screen.width} × ${screen.height}",
        )
        MaaInfoRow(stringResource(R.string.settings_version), BuildConfig.VERSION_NAME)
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
        UpdateSection(update, onSettingsIntent)
    }
    if (isArc) {
        MaaFlatLedgerSection(
            title = stringResource(R.string.home_overview),
            showTopDivider = true,
            showBottomDivider = true,
            content = body,
        )
    } else {
        MaaCard(title = stringResource(R.string.home_overview), content = body)
    }
}

/** 首页紧凑鱼获统计摘要卡：展示今日/累计、金/紫/普统计与实时速率，点击直达完整统计报表 */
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
    val style = MaaTheme.style

    if (style.isArcFlatLedger) {
        val linkBlue = scheme.onPrimaryContainer
        val raritySummary = buildList {
            add("${stringResource(R.string.fishing_stats_rarity_gold_short)} ${snapshot.goldRarityCatches}")
            add("${stringResource(R.string.fishing_stats_rarity_purple_short)} ${snapshot.purpleRarityCatches}")
            add("${stringResource(R.string.fishing_stats_rarity_normal_short)} ${snapshot.normalRarityCatches}")
            if (snapshot.radiantCatches > 0) {
                add("${stringResource(R.string.fishing_stats_radiant_label)} ${snapshot.radiantCatches}")
            }
        }.joinToString(" · ")
        MaaFlatLedgerSection(
            modifier = Modifier.maaClickable(shape = MaterialTheme.shapes.medium, onClick = onClick),
            showTopDivider = false,
            showBottomDivider = true,
        ) {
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
                        color = scheme.onBackground,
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
                        color = linkBlue,
                    )
                    Icon(
                        imageVector = MaaIcons.KeyboardArrowRight,
                        contentDescription = null,
                        tint = linkBlue,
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
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                ) {
                    HomeStatColumn(
                        label = stringResource(R.string.fishing_stats_home_today),
                        value = todayCatches.toString(),
                        sub = stringResource(R.string.fishing_stats_home_total_meta, snapshot.totalCatches),
                        valueColor = scheme.onBackground,
                        arcLedger = true,
                        modifier = Modifier.weight(1f),
                    )
                    HomeStatColumn(
                        label = stringResource(R.string.fishing_stats_home_per_min),
                        value = String.format(Locale.US, "%.2f", displayCpm),
                        sub = stringResource(R.string.fishing_stats_rate_per_min_unit),
                        valueColor = linkBlue,
                        arcLedger = true,
                        modifier = Modifier.weight(1f),
                    )
                    HomeStatColumn(
                        label = stringResource(R.string.fishing_stats_home_est_hour),
                        value = String.format(Locale.US, "%.1f", displayCph),
                        sub = "${stringResource(R.string.fishing_stats_unit_fish)}/h",
                        valueColor = scheme.onBackground,
                        arcLedger = true,
                        modifier = Modifier.weight(1f),
                    )
                }

                if (snapshot.totalCatches > 0) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(3.dp)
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
                                    .background(palette.info.content),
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

                Text(
                    text = raritySummary,
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        return
    }

    MaaCardSurface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = MaterialTheme.shapes.medium, onClick = onClick),
    ) {
        Column(
            modifier = Modifier.padding(
                horizontal = style.cardPaddingHorizontal,
                vertical = style.cardPaddingVertical,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Icon(
                        imageVector = MaaIcons.Telemetry,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                    Text(
                        text = stringResource(R.string.fishing_stats_home_card_title),
                        style = MaterialTheme.typography.titleMedium,
                        color = scheme.onSurface,
                    )
                    if (snapshot.activeSessionId != null) {
                        Box(
                            modifier = Modifier
                                .size(MaaDesignTokens.IconSize.dotMd)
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
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    HomeStatColumn(
                        label = stringResource(R.string.fishing_stats_home_today),
                        value = todayCatches.toString(),
                        sub = stringResource(R.string.fishing_stats_home_total_meta, snapshot.totalCatches),
                        valueColor = scheme.onSurface,
                        modifier = Modifier.weight(1f),
                    )
                    HomeStatColumn(
                        label = stringResource(R.string.fishing_stats_home_per_min),
                        value = String.format(Locale.US, "%.2f", displayCpm),
                        sub = stringResource(R.string.fishing_stats_rate_per_min_unit),
                        valueColor = scheme.primary,
                        modifier = Modifier.weight(1f),
                    )
                    HomeStatColumn(
                        label = stringResource(R.string.fishing_stats_home_est_hour),
                        value = String.format(Locale.US, "%.1f", displayCph),
                        sub = "${stringResource(R.string.fishing_stats_unit_fish)}/h",
                        valueColor = scheme.primary,
                        modifier = Modifier.weight(1f),
                    )
                }

                if (snapshot.totalCatches > 0) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(5.dp)
                            .clip(CircleShape)
                            .background(scheme.surfaceVariant),
                        horizontalArrangement = Arrangement.spacedBy(1.5.dp),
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
                                    .background(palette.info.content),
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

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    HomeRarityBadge(
                        label = stringResource(R.string.fishing_stats_rarity_gold_short),
                        count = snapshot.goldRarityCatches,
                        tone = palette.warning,
                    )
                    HomeRarityBadge(
                        label = stringResource(R.string.fishing_stats_rarity_purple_short),
                        count = snapshot.purpleRarityCatches,
                        tone = palette.violet,
                    )
                    HomeRarityBadge(
                        label = stringResource(R.string.fishing_stats_rarity_normal_short),
                        count = snapshot.normalRarityCatches,
                        tone = palette.info,
                    )
                    if (snapshot.radiantCatches > 0) {
                        HomeRarityBadge(
                            label = stringResource(R.string.fishing_stats_radiant_label),
                            count = snapshot.radiantCatches,
                            tone = palette.success,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun HomeStatColumn(
    label: String,
    value: String,
    sub: String,
    valueColor: androidx.compose.ui.graphics.Color,
    modifier: Modifier = Modifier,
    arcLedger: Boolean = false,
) {
    Column(
        modifier = modifier,
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
        Text(
            text = value,
            style = if (arcLedger) {
                MaterialTheme.typography.headlineMedium.copy(
                    fontWeight = FontWeight.Light,
                    fontFeatureSettings = "tnum",
                )
            } else {
                MaterialTheme.typography.titleLarge.copy(fontFeatureSettings = "tnum")
            },
            fontWeight = if (arcLedger) FontWeight.Light else FontWeight.Bold,
            color = valueColor,
            maxLines = 1,
        )
        Text(
            text = sub,
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
    }
}

@Composable
private fun HomeRarityBadge(
    label: String,
    count: Int,
    tone: MaaTone,
) {
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(6.dp))
            .background(tone.container)
            .padding(horizontal = 6.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(3.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            fontWeight = FontWeight.Bold,
            color = tone.content,
        )
        Text(
            text = count.toString(),
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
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
    MaaCard(title = stringResource(R.string.permission_section)) {
        PermissionRow(
            label = access.configuredBackend.display,
            granted = state.remoteAccessGranted,
            loading = state.remoteAccessGranting,
            onRequest = { onIntent(SessionIntent.RequestRemoteAccess) },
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
}

@Composable
private fun PermissionRow(
    label: String,
    granted: Boolean,
    onRequest: () -> Unit,
    loading: Boolean = false,
    grantedText: String = stringResource(R.string.permission_granted),
    requestText: String = stringResource(R.string.permission_request),
) {
    MaaLabeledControlRow(
        modifier = Modifier.height(MaaDesignTokens.RowHeight.compact),
        label = label,
        labelStyle = MaterialTheme.typography.bodyMedium,
        trailing = {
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

/** 服务与校准入口；无障碍模式下改为展示无障碍服务与 MediaProjection 授权按钮 */
@Composable
private fun ServiceActionButtons(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val context = LocalContext.current
    val backend = state.remoteAccess.configuredBackend
    val isArc = MaaTheme.style.isArcFlatLedger

    if (isArc) {
        ArcServiceActionSection(state = state, onIntent = onIntent)
        return
    }

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md)) {
        if (backend == RemoteBackend.ACCESSIBILITY) {
            // 仅在无障碍模式下注册录屏授权回调，避免 Shizuku/Root 首屏多余挂载
            val projectionLauncher = rememberLauncherForActivityResult(
                contract = ActivityResultContracts.StartActivityForResult(),
            ) { result ->
                if (result.resultCode == Activity.RESULT_OK && result.data != null) {
                    ScreenCaptureSession.storeConsent(result.resultCode, result.data)
                    RemoteAccessCoordinator.refresh()
                    onIntent(SessionIntent.RefreshPermissions)
                    Toast.makeText(context, R.string.accessibility_capture_granted, Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(context, R.string.msg_backend_accessibility_capture_denied, Toast.LENGTH_SHORT).show()
                }
            }
            Text(
                text = stringResource(R.string.backend_accessibility_notice),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            MaaSemanticOutlinedButton(
                onClick = {
                    val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    runCatching { context.startActivity(intent) }
                },
                semantic = MaterialTheme.colorScheme.primary,
                contentAlpha = 1f,
                borderAlpha = 0.55f,
                modifier = Modifier
                    .fillMaxWidth()
                    .height(MaaDesignTokens.ButtonHeight.prominent),
            ) {
                Text(
                    stringResource(
                        if (state.remoteAccess.accessibilityAvailable) R.string.accessibility_service_ready
                        else R.string.accessibility_open_settings,
                    ),
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
            }
            MaaSemanticOutlinedButton(
                onClick = {
                    runCatching {
                        projectionLauncher.launch(ScreenCaptureSession.createConsentIntent(context))
                    }
                },
                semantic = MaterialTheme.colorScheme.secondary,
                contentAlpha = 1f,
                borderAlpha = 0.55f,
                modifier = Modifier
                    .fillMaxWidth()
                    .height(MaaDesignTokens.ButtonHeight.prominent),
            ) {
                Icon(
                    imageVector = Icons.AutoMirrored.Outlined.ScreenShare,
                    contentDescription = null,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
                Box(Modifier.size(MaaDesignTokens.Spacing.sm))
                Text(
                    stringResource(
                        if (state.remoteAccess.accessibilityGranted) R.string.accessibility_capture_ready
                        else R.string.accessibility_grant_capture,
                    ),
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
            }
        } else {
            val connected = state.privilegedServiceConnected
            val connecting = state.privilegedService == PrivilegedServiceState.Connecting
            val semantic = if (connected) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary
            MaaSemanticOutlinedButton(
                onClick = { onIntent(SessionIntent.TogglePrivilegedService) },
                enabled = !connecting,
                semantic = semantic,
                contentAlpha = if (connected) 0.82f else 1f,
                borderAlpha = if (connected) 0.45f else 0.55f,
                modifier = Modifier
                    .fillMaxWidth()
                    .height(MaaDesignTokens.ButtonHeight.prominent),
            ) {
                if (connecting) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        strokeWidth = MaaDesignTokens.Border.marker,
                        color = LocalContentColor.current,
                    )
                } else {
                    Icon(
                        imageVector = if (connected) Icons.Outlined.LinkOff else Icons.Outlined.Link,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                }
                Box(Modifier.size(MaaDesignTokens.Spacing.sm))
                Text(
                    stringResource(
                        if (connected) R.string.home_service_disconnect else R.string.home_service_connect,
                    ),
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
            }
            if (backend == RemoteBackend.SHIZUKU) {
                MaaSemanticOutlinedButton(
                    onClick = { onIntent(SessionIntent.OpenShizuku) },
                    semantic = MaterialTheme.colorScheme.secondary,
                    contentAlpha = 1f,
                    borderAlpha = 0.55f,
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(MaaDesignTokens.ButtonHeight.prominent),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Build,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                    Box(Modifier.size(MaaDesignTokens.Spacing.sm))
                    Text(
                        stringResource(R.string.permission_open_shizuku),
                        style = MaterialTheme.typography.bodyLarge,
                        fontWeight = FontWeight.Medium,
                    )
                }
            }
        }
        MaaSemanticOutlinedButton(
            onClick = { CalibrationActivity.launch(context) },
            semantic = MaterialTheme.colorScheme.tertiary,
            contentAlpha = 1f,
            borderAlpha = 0.55f,
            modifier = Modifier
                .fillMaxWidth()
                .height(MaaDesignTokens.ButtonHeight.prominent),
        ) {
            Icon(
                imageVector = Icons.Outlined.CropFree,
                contentDescription = null,
                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
            )
            Box(Modifier.size(MaaDesignTokens.Spacing.sm))
            Text(
                stringResource(R.string.settings_calibration_mode),
                style = MaterialTheme.typography.bodyLarge,
                fontWeight = FontWeight.Medium,
            )
        }
    }
}

/** Arc 模式服务操作区：单区块至多 1 个实心蓝主 CTA，辅助入口收束为中性细线次操作行，消除三连全框按钮墙 */
@Composable
private fun ArcServiceActionSection(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val context = LocalContext.current
    val backend = state.remoteAccess.configuredBackend
    val scheme = MaterialTheme.colorScheme
    val secondaryHeight = 44.dp

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        if (backend == RemoteBackend.ACCESSIBILITY) {
            val projectionLauncher = rememberLauncherForActivityResult(
                contract = ActivityResultContracts.StartActivityForResult(),
            ) { result ->
                if (result.resultCode == Activity.RESULT_OK && result.data != null) {
                    ScreenCaptureSession.storeConsent(result.resultCode, result.data)
                    RemoteAccessCoordinator.refresh()
                    onIntent(SessionIntent.RefreshPermissions)
                    Toast.makeText(context, R.string.accessibility_capture_granted, Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(context, R.string.msg_backend_accessibility_capture_denied, Toast.LENGTH_SHORT).show()
                }
            }
            Text(
                text = stringResource(R.string.backend_accessibility_notice),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            MaaButton(
                onClick = {
                    val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    runCatching { context.startActivity(intent) }
                },
                modifier = Modifier
                    .fillMaxWidth()
                    .height(48.dp),
            ) {
                Text(
                    stringResource(
                        if (state.remoteAccess.accessibilityAvailable) R.string.accessibility_service_ready
                        else R.string.accessibility_open_settings,
                    ),
                    style = MaterialTheme.typography.labelLarge,
                )
            }
            ArcSecondaryActionGroup(
                actions = listOf(
                    ArcSecondaryAction(
                        icon = Icons.AutoMirrored.Outlined.ScreenShare,
                        label = stringResource(
                            if (state.remoteAccess.accessibilityGranted) R.string.accessibility_capture_ready
                            else R.string.accessibility_grant_capture,
                        ),
                        onClick = {
                            runCatching {
                                projectionLauncher.launch(ScreenCaptureSession.createConsentIntent(context))
                            }
                        },
                    ),
                    ArcSecondaryAction(
                        icon = Icons.Outlined.CropFree,
                        label = stringResource(R.string.settings_calibration_mode),
                        onClick = { CalibrationActivity.launch(context) },
                    ),
                ),
                buttonHeight = secondaryHeight,
            )
        } else {
            val connected = state.privilegedServiceConnected
            val connecting = state.privilegedService == PrivilegedServiceState.Connecting
            if (connected) {
                MaaSemanticOutlinedButton(
                    onClick = { onIntent(SessionIntent.TogglePrivilegedService) },
                    enabled = !connecting,
                    semantic = scheme.error,
                    contentAlpha = 0.9f,
                    borderAlpha = 0.5f,
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(48.dp),
                ) {
                    if (connecting) {
                        CircularProgressIndicator(
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                            strokeWidth = MaaDesignTokens.Border.marker,
                            color = LocalContentColor.current,
                        )
                    } else {
                        Icon(
                            imageVector = Icons.Outlined.LinkOff,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    Box(Modifier.size(MaaDesignTokens.Spacing.sm))
                    Text(
                        stringResource(R.string.home_service_disconnect),
                        style = MaterialTheme.typography.labelLarge,
                    )
                }
            } else {
                MaaButton(
                    onClick = { onIntent(SessionIntent.TogglePrivilegedService) },
                    enabled = !connecting,
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(48.dp),
                ) {
                    if (connecting) {
                        CircularProgressIndicator(
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                            strokeWidth = MaaDesignTokens.Border.marker,
                            color = LocalContentColor.current,
                        )
                    } else {
                        Icon(
                            imageVector = Icons.Outlined.Link,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    Box(Modifier.size(MaaDesignTokens.Spacing.sm))
                    Text(
                        stringResource(R.string.home_service_connect),
                        style = MaterialTheme.typography.labelLarge,
                    )
                }
            }
            val secondaryActions = buildList {
                if (backend == RemoteBackend.SHIZUKU) {
                    add(
                        ArcSecondaryAction(
                            icon = Icons.Outlined.Build,
                            label = stringResource(R.string.permission_open_shizuku),
                            onClick = { onIntent(SessionIntent.OpenShizuku) },
                        ),
                    )
                }
                add(
                    ArcSecondaryAction(
                        icon = Icons.Outlined.CropFree,
                        label = stringResource(R.string.settings_calibration_mode),
                        onClick = { CalibrationActivity.launch(context) },
                    ),
                )
            }
            ArcSecondaryActionGroup(
                actions = secondaryActions,
                buttonHeight = secondaryHeight,
            )
        }
    }
}

private val ArcSecondarySideBySideCutoff = 440.dp

private data class ArcSecondaryAction(
    val icon: androidx.compose.ui.graphics.vector.ImageVector,
    val label: String,
    val onClick: () -> Unit,
)

/**
 * 窄屏手机（< 440dp）竖排全宽细线次按钮，避免「实机框选 / 采图校准模式」与英文长标签被硬裁切；
 * 宽屏/横屏（>= 440dp）自动并排以节省纵向空间
 */
@Composable
private fun ArcSecondaryActionGroup(
    actions: List<ArcSecondaryAction>,
    buttonHeight: androidx.compose.ui.unit.Dp,
) {
    if (actions.isEmpty()) return
    val scheme = MaterialTheme.colorScheme
    val compactHeight = 42.dp
    BoxWithConstraints(modifier = Modifier.fillMaxWidth()) {
        val sideBySide = actions.size >= 2 && maxWidth >= ArcSecondarySideBySideCutoff
        if (sideBySide) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                actions.forEach { action ->
                    ArcSecondaryActionButton(
                        action = action,
                        contentColor = scheme.onSurface,
                        modifier = Modifier
                            .weight(1f)
                            .height(buttonHeight),
                    )
                }
            }
        } else {
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                actions.forEach { action ->
                    ArcSecondaryActionButton(
                        action = action,
                        contentColor = scheme.onSurface,
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(compactHeight),
                    )
                }
            }
        }
    }
}

@Composable
private fun ArcSecondaryActionButton(
    action: ArcSecondaryAction,
    contentColor: androidx.compose.ui.graphics.Color,
    modifier: Modifier = Modifier,
) {
    MaaOutlinedButton(
        onClick = action.onClick,
        colors = ButtonDefaults.outlinedButtonColors(contentColor = contentColor),
        contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.md),
        modifier = modifier,
    ) {
        Icon(
            imageVector = action.icon,
            contentDescription = null,
            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
        )
        Box(Modifier.size(MaaDesignTokens.Spacing.xs))
        Text(
            text = action.label,
            style = MaterialTheme.typography.labelLarge,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

/** 项目加载失败或有诊断时才出现；正常态不占版面 */
@Composable
private fun ProjectDiagnosticsCard(state: SessionUiState) {
    val project = state.projectState
    val diagnostics = state.visibleDiagnostics
    if (project is ProjectState.Ready && diagnostics.isEmpty()) return
    MaaCard(title = stringResource(R.string.home_project)) {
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
    // 单行：左 "运行模式"，右 当前模式名 + 开关（对齐 MaaMeow）
    if (BuildConfig.MAFW_FOREGROUND_ALLOWED) {
        SettingSearchTarget(SettingAnchors.RUN_MODE) { RunModeSwitchCard(state, onIntent) }
    }
    // 控制层用于前台运行；强改 16:9 仅作为特权后端可选兼容工具保留
    if (state.runMode == RunMode.FOREGROUND) {
        if (state.remoteAccess.configuredBackend.isPrivileged) {
            SettingSearchTarget(SettingAnchors.FOREGROUND_RESOLUTION) { ForegroundResolutionCard(onIntent) }
        }
        SettingSearchTarget(SettingAnchors.OVERLAY_MODE) { OverlayModeCard(state, onIntent) }
    }
}

@Composable
private fun RunModeSwitchCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val accessibilityOnly = state.remoteAccess.configuredBackend == RemoteBackend.ACCESSIBILITY
    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.settings_run_mode),
                style = MaterialTheme.typography.titleMedium,
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Text(
                    text = stringResource(
                        if (state.runMode == RunMode.BACKGROUND) R.string.settings_run_mode_background
                        else R.string.settings_run_mode_foreground
                    ),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                MaaSwitch(
                    checked = state.runMode == RunMode.BACKGROUND,
                    enabled = !state.configurationLocked && !accessibilityOnly,
                    onCheckedChange = { background ->
                        onIntent(
                            SessionIntent.SetRunMode(
                                if (background) RunMode.BACKGROUND else RunMode.FOREGROUND
                            )
                        )
                    },
                )
            }
        }
        if (accessibilityOnly) {
            Text(
                text = stringResource(R.string.run_mode_accessibility_foreground_only_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun ForegroundResolutionCard(onIntent: (SessionIntent) -> Unit) {
    MaaCard(title = stringResource(R.string.foreground_resolution_title)) {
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

@Composable
private fun OverlayModeCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    MaaCard(title = stringResource(R.string.settings_overlay_mode)) {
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

/**
 * controller 选择：PI 声明了不止一个 Adb controller 才出（如本地客户端与云游戏各一个），调用方判断；
 * 形态与 [ResourceCard] 一致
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

/**
 * 资源选择：MaaSingleChoiceFlow（描边胶囊，与悬浮窗/主题等单选项一致）
 */
@Composable
private fun ResourceCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    MaaCard(
        title = stringResource(R.string.settings_resource),
        collapsible = true,
        initiallyExpanded = false,
        summary = state.environment?.resource?.label,
        revealToken = anchorRevealToken(SettingAnchors.RESOURCE),
    ) {
        val environment = state.environment
        val candidates = environment?.resourceCandidates.orEmpty()
        if (candidates.isEmpty()) {
            Text(
                text = stringResource(R.string.settings_no_resources),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            MaaSingleChoiceFlow(
                options = candidates.map { it.name to it.label },
                selected = environment?.resource?.name ?: "",
                enabled = !state.configurationLocked,
                onSelect = { onIntent(SessionIntent.SelectResource(it)) },
            )
        }
    }
}
