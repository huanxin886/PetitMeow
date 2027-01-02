package com.aliothmoon.maafw.ui

import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.net.Uri
import androidx.annotation.StringRes
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.LocalIndication
import androidx.compose.foundation.background
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.announcement.AnnouncementDisplayItem
import com.aliothmoon.maafw.announcement.AnnouncementUiState
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.TaskCatalogItem
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.session.SessionEffect
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.session.TaskSurface
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.SettingsViewModel
import com.aliothmoon.maafw.theme.LocalReduceMotion
import com.aliothmoon.maafw.theme.LocalWallpaperBackdrop
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaMotion
import com.aliothmoon.maafw.theme.MaaNavBarStyle
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.isPureBlackSurface
import com.aliothmoon.maafw.ui.announcement.AnnouncementPopupDialog
import com.aliothmoon.maafw.ui.navigation.Routes
import com.aliothmoon.maafw.ui.components.MaaAnnouncementDialog
import com.aliothmoon.maafw.ui.components.MaaDiagnosticList
import com.aliothmoon.maafw.ui.components.MaaPressIndication
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.PiInstallDialog
import com.aliothmoon.maafw.ui.components.ShizukuReadinessDialog
import com.aliothmoon.maafw.ui.components.UpdatePromptDialog
import com.aliothmoon.maafw.ui.components.maaPressScale
import com.aliothmoon.maafw.ui.settings.DeviceConfigWarningDialog
import com.aliothmoon.maafw.ui.settings.ForegroundModeWarningDialog
import com.aliothmoon.maafw.ui.tasks.ExperimentalTaskConfirmDialog
import com.aliothmoon.maafw.util.AbiCompatibility
import timber.log.Timber

/** Compose 的 LocalContext 在对话框等场景下会是 ContextWrapper，逐层剥到 Activity */
internal tailrec fun Context.findActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.findActivity()
    else -> null
}

internal fun openAppDetails(context: Context) {
    val intent = Intent(android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS)
        .setData(Uri.fromParts("package", context.packageName, null))
        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { context.startActivity(intent) }.onFailure { Timber.w(it, "open app details failed") }
}

internal enum class TopDestination(@param:StringRes val labelRes: Int) {
    Home(R.string.nav_home),
    Tasks(R.string.nav_tasks),
    Schedule(R.string.nav_schedule),
    Settings(R.string.nav_settings);

    @Composable
    fun icon(selected: Boolean): ImageVector = when (this) {
        Home -> if (selected) MaaIcons.HomeFilled else MaaIcons.Home
        Tasks -> if (selected) MaaIcons.ChecklistFilled else MaaIcons.Checklist
        Schedule -> if (selected) MaaIcons.ScheduleFilled else MaaIcons.Schedule
        Settings -> if (selected) MaaIcons.SettingsFilled else MaaIcons.Settings
    }
}

/** M3 NavigationBar 固定 80dp 且 padding 不可调，底栏自建成这个高度 */
private val BottomBarHeight = 56.dp
private val ArcRailIndicatorWidth = 20.dp
private val ArcRailIndicatorHeight = 2.dp

/**
 * 随 [MaaTheme.style.navBarStyle] 切换的底部导航栏：
 * 所有模式均自带 `navigationBarsPadding()`，确保全面屏手势条与横屏下不遮挡内容
 */
@Composable
internal fun MaaBottomNavBar(
    currentPage: Int,
    onSelectPage: (Int) -> Unit,
) {
    val style = MaaTheme.style
    val scheme = MaterialTheme.colorScheme
    val reduceMotion = LocalReduceMotion.current
    val isPureBlack = scheme.isPureBlackSurface()
    val isGlass = LocalWallpaperBackdrop.current != null

    when (style.navBarStyle) {
        MaaNavBarStyle.CLASSIC_FLAT -> {
            Column {
                HorizontalDivider(
                    thickness = MaaDesignTokens.Separator.thickness,
                    color = scheme.outline,
                )
                Surface(color = scheme.surface) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .navigationBarsPadding()
                            .height(BottomBarHeight)
                            .selectableGroup(),
                    ) {
                        TopDestination.entries.forEachIndexed { index, destination ->
                            val selected = currentPage == index
                            val tint by animateColorAsState(
                                targetValue = if (selected) scheme.primary else scheme.onSurfaceVariant,
                                animationSpec = MaaMotion.press(MaaMotion.DURATION_SHORT),
                                label = "classicTabTint",
                            )
                            val label = stringResource(destination.labelRes)
                            Column(
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxHeight()
                                    .selectable(
                                        selected = selected,
                                        interactionSource = remember { MutableInteractionSource() },
                                        indication = LocalIndication.current,
                                        role = Role.Tab,
                                        onClick = { onSelectPage(index) },
                                    ),
                                horizontalAlignment = Alignment.CenterHorizontally,
                                verticalArrangement = Arrangement.Center,
                            ) {
                                Icon(
                                    imageVector = destination.icon(selected),
                                    contentDescription = label,
                                    tint = tint,
                                )
                                Spacer(Modifier.height(MaaDesignTokens.Spacing.xxs))
                                Text(
                                    text = label,
                                    style = MaterialTheme.typography.labelSmall,
                                    color = tint,
                                    maxLines = 1,
                                    softWrap = false,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                    }
                }
            }
        }

        MaaNavBarStyle.ARC_RAIL -> {
            // Arc 精密平铺底栏：0.5dp 极细顶线 + 激活项顶部 2dp×20dp 蓝条（纯 graphicsLayer 缩放零 relayout）
            val barColor = when {
                isGlass -> scheme.surface
                isPureBlack -> Color.Black
                else -> scheme.background
            }
            val dividerColor = if (isPureBlack) scheme.outline else scheme.outline.copy(alpha = 0.85f)
            Column {
                HorizontalDivider(
                    thickness = style.layout.hairlineThickness,
                    color = dividerColor,
                )
                Surface(color = barColor) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .navigationBarsPadding()
                            .height(BottomBarHeight)
                            .selectableGroup(),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        TopDestination.entries.forEachIndexed { index, destination ->
                            val selected = currentPage == index
                            val interactionSource = remember { MutableInteractionSource() }
                            val indicatorProgress by animateFloatAsState(
                                targetValue = if (selected) 1f else 0f,
                                animationSpec = if (reduceMotion) {
                                    MaaMotion.reduceMotionFade()
                                } else {
                                    tween(durationMillis = 180, easing = MaaMotion.ArcEaseOut)
                                },
                                label = "arcRailIndicator",
                            )
                            // onPrimaryContainer 在 ArcLight 为 #304CF0、ArcDark 为 #A6C9F5，均达 AA/AAA 对比度
                            val tint by animateColorAsState(
                                targetValue = if (selected) scheme.onPrimaryContainer else scheme.onSurfaceVariant,
                                animationSpec = if (reduceMotion) {
                                    MaaMotion.reduceMotionFade()
                                } else {
                                    tween(durationMillis = 150, easing = MaaMotion.ArcEaseOut)
                                },
                                label = "arcRailTabTint",
                            )
                            val label = stringResource(destination.labelRes)
                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxHeight()
                                    .maaPressScale(interactionSource)
                                    .selectable(
                                        selected = selected,
                                        interactionSource = interactionSource,
                                        indication = MaaPressIndication(RoundedCornerShape(style.radii.navPill)),
                                        role = Role.Tab,
                                        onClick = { onSelectPage(index) },
                                    ),
                                contentAlignment = Alignment.Center,
                            ) {
                                Box(
                                    modifier = Modifier
                                        .align(Alignment.TopCenter)
                                        .width(ArcRailIndicatorWidth)
                                        .height(ArcRailIndicatorHeight)
                                        .graphicsLayer {
                                            scaleX = if (reduceMotion) 1f else indicatorProgress
                                            alpha = indicatorProgress
                                        }
                                        .background(scheme.primary),
                                )
                                Column(
                                    horizontalAlignment = Alignment.CenterHorizontally,
                                    verticalArrangement = Arrangement.Center,
                                ) {
                                    Icon(
                                        imageVector = destination.icon(selected),
                                        contentDescription = label,
                                        tint = tint,
                                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                                    )
                                    Spacer(Modifier.height(MaaDesignTokens.Spacing.xxs))
                                    Text(
                                        text = label,
                                        style = MaterialTheme.typography.labelSmall.copy(
                                            fontWeight = if (selected) FontWeight.Medium else FontWeight.Normal,
                                        ),
                                        color = tint,
                                        maxLines = 1,
                                        softWrap = false,
                                        overflow = TextOverflow.Ellipsis,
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

/**
 * 根部全局弹窗宿主（独立于 WallpaperHost，保证对话框窗体配色不透明并严格保持原有叠加顺序）：
 * Shizuku 引导 -> PI 安装 -> 首启未读公告 -> 更新弹窗/更新失败 -> 启动前确认 -> 设备配置警告 ->
 * ABI 架构告警 -> 实验任务确认 -> 关闭目标应用确认 -> 无法启动诊断列表。
 */
@Composable
internal fun AppRootDialogs(
    state: SessionUiState,
    settingsState: SettingsUiState,
    viewModel: SessionViewModel,
    settingsViewModel: SettingsViewModel,
    pendingExperimentalMapTask: TaskCatalogItem?,
    onDismissExperimentalMapTask: () -> Unit,
    onLaunchMapTask: (String) -> Unit,
    confirmCloseTargetApp: Boolean,
    onDismissConfirmCloseTargetApp: () -> Unit,
    diagnosticsDialog: List<Diagnostic>?,
    onDismissDiagnosticsDialog: () -> Unit,
    announcementState: AnnouncementUiState = AnnouncementUiState(),
    currentRoute: String? = null,
    suppressOnboardingConflicts: Boolean = false,
    onAcknowledgeAnnouncementPopup: (AnnouncementDisplayItem) -> Unit = {},
    onOpenAnnouncements: () -> Unit = {},
) {
    val context = LocalContext.current
    val abiMismatch = remember(context) { AbiCompatibility.detectMissingX8664ForIoApp(context) }
    var abiWarningDismissed by rememberSaveable { mutableStateOf(false) }

    // 未装/未启动/未授权时的引导；L0 首启向导活跃时暂让位避免双窗叠压
    if (!suppressOnboardingConflicts) {
        ShizukuReadinessDialog(
            readiness = state.shizukuReadiness,
            onInstall = { viewModel.onIntent(SessionIntent.InstallShizuku) },
            onOpenApp = { viewModel.onIntent(SessionIntent.OpenShizuku) },
            onRequestAuth = { viewModel.onIntent(SessionIntent.RequestRemoteAccess) },
            onDismiss = { viewModel.onIntent(SessionIntent.SkipShizukuCheck) },
            onSwitchToRoot = { settingsViewModel.onIntent(SettingsIntent.SetBackend(RemoteBackend.ROOT)) },
            isRequesting = state.remoteAccessGranting,
        )
    }

    // 排在 Shizuku 引导之后才盖得住它：PI 没铺好之前，授不授权都无事可做
    PiInstallDialog(
        state = state.piInstallState,
        onRetry = { viewModel.onIntent(SessionIntent.ReinstallPi) },
    )

    // 首启未读欢迎公告：勾选「下次公告更新前不再显示」后才持久化 welcomeFingerprint，否则仅本次会话收起
    var dismissedWelcomeForSession by remember { mutableStateOf<List<String>?>(null) }
    LaunchedEffect(state.welcomePrompt) {
        if (state.welcomePrompt.isEmpty()) dismissedWelcomeForSession = null
    }
    val welcomeShowing = !suppressOnboardingConflicts &&
        state.welcomePrompt.isNotEmpty() &&
        dismissedWelcomeForSession != state.welcomePrompt
    if (welcomeShowing) {
        MaaAnnouncementDialog(
            title = stringResource(R.string.notice_dialog_announcement_title),
            bodies = state.welcomePrompt,
            showDontShowAgain = true,
            onDismiss = { dismissedWelcomeForSession = state.welcomePrompt },
            onDontShowAgain = {
                dismissedWelcomeForSession = state.welcomePrompt
                viewModel.onIntent(SessionIntent.DismissWelcome)
            },
        )
    }

    // 在线公告首屏单弹窗：严格排在本地欢迎公告关闭后才弹出，在公告中心页内抑制，并用 key 重置单条状态
    val onAnnouncementsScreen = currentRoute == Routes.ANNOUNCEMENTS
    val activeOnlinePopup = announcementState.activePopup
    if (!suppressOnboardingConflicts && !welcomeShowing && !onAnnouncementsScreen && activeOnlinePopup != null) {
        key(activeOnlinePopup.id) {
            AnnouncementPopupDialog(
                item = activeOnlinePopup,
                otherUnreadCount = announcementState.otherUnreadCount,
                onAcknowledge = { onAcknowledgeAnnouncementPopup(activeOnlinePopup) },
                onViewAll = {
                    onAcknowledgeAnnouncementPopup(activeOnlinePopup)
                    onOpenAnnouncements()
                },
            )
        }
    }

    UpdatePromptDialog(
        update = settingsState.update,
        onDownload = { settingsViewModel.onIntent(SettingsIntent.DownloadUpdate) },
        onDismiss = { settingsViewModel.onIntent(SettingsIntent.DismissUpdatePrompt) },
    )

    // 检查/更新失败与「发现新版本」同级同形态，都走弹窗
    settingsState.update.errorPrompt?.let { error ->
        MaaPromptDialog(
            title = error.title.asString(),
            message = error.message.asString(),
            icon = Icons.Outlined.ErrorOutline,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.dialog_confirm),
            onConfirm = { settingsViewModel.onIntent(SettingsIntent.DismissUpdateError) },
            onDismissRequest = { settingsViewModel.onIntent(SettingsIntent.DismissUpdateError) },
        )
    }

    // 确认请求是状态：转屏/重组空窗期也不会丢，重新订阅后仍能弹出
    var confirmStartDialog by remember { mutableStateOf<SessionEffect.ConfirmStart?>(null) }
    val pendingConfirm by viewModel.pendingConfirm.collectAsState()
    LaunchedEffect(pendingConfirm) {
        if (pendingConfirm != null) confirmStartDialog = pendingConfirm
    }

    // 与其它提示弹窗同形态：带标题与图标，正文 bodyLarge
    confirmStartDialog?.let { confirm ->
        val startAnyway = {
            confirmStartDialog = null
            viewModel.consumeConfirm()
            viewModel.onIntent(
                SessionIntent.Start(
                    acknowledged = confirm.acknowledged,
                    range = confirm.range,
                    bypassDeviceConfigWarning = true,
                ),
            )
        }
        MaaPromptDialog(
            title = stringResource(R.string.precheck_confirm_title),
            message = confirm.prompt.asString(),
            icon = Icons.Outlined.WarningAmber,
            confirmText = stringResource(
                if (confirm.canEnableAdbInput) R.string.precheck_enable_adb_input_with_root
                else R.string.precheck_start_anyway,
            ),
            onConfirm = {
                if (confirm.canEnableAdbInput) {
                    confirmStartDialog = null
                    viewModel.consumeConfirm()
                    viewModel.onIntent(
                        SessionIntent.EnableAdbInputAndStart(
                            acknowledged = confirm.acknowledged,
                            range = confirm.range,
                        ),
                    )
                } else {
                    startAnyway()
                }
            },
            neutralText = if (confirm.canEnableAdbInput) stringResource(R.string.precheck_start_anyway) else null,
            onNeutralClick = startAnyway,
            dismissText = stringResource(R.string.dialog_cancel),
            onDismissRequest = {
                confirmStartDialog = null
                viewModel.consumeConfirm()
            },
            dismissOnOutsideClick = true,
        )
    }

    if (state.pendingForegroundModeWarning) {
        ForegroundModeWarningDialog(
            onConfirm = { suppress ->
                viewModel.onIntent(SessionIntent.ConfirmForegroundModeWarning(suppress))
            },
            onDismiss = {
                viewModel.onIntent(SessionIntent.DismissForegroundModeWarning)
            },
        )
    }

    // 统一在根层渲染，确保首页开关与任务页降档兼容屏横幅两种入口在确认后都能弹出二选一迁移框
    state.pendingForegroundSwitchDialog?.let {
        MaaPromptDialog(
            title = stringResource(R.string.foreground_switch_dialog_title),
            message = stringResource(R.string.foreground_switch_dialog_message),
            icon = Icons.Outlined.WarningAmber,
            confirmText = stringResource(R.string.foreground_switch_action_migrate),
            onConfirm = { viewModel.onIntent(SessionIntent.ConfirmForegroundSwitchMigrate) },
            neutralText = stringResource(R.string.foreground_switch_action_keep_only),
            onNeutralClick = { viewModel.onIntent(SessionIntent.ConfirmForegroundSwitchKeepOnly) },
            dismissText = stringResource(R.string.dialog_cancel),
            onDismissRequest = { viewModel.onIntent(SessionIntent.DismissForegroundSwitchDialog) },
            dismissOnOutsideClick = true,
        )
    }

    state.pendingDeviceConfigWarning
        ?.takeIf { it.surface == TaskSurface.InApp }
        ?.let { warning ->
            DeviceConfigWarningDialog(
                warning = warning,
                onConfirm = { suppress ->
                    viewModel.onIntent(SessionIntent.ConfirmDeviceConfigWarning(suppress))
                },
                onDismiss = {
                    viewModel.onIntent(SessionIntent.DismissDeviceConfigWarning)
                },
            )
        }

    if (abiMismatch != null && !abiWarningDismissed) {
        MaaPromptDialog(
            title = stringResource(R.string.abi_mismatch_x86_64_title),
            message = stringResource(
                R.string.abi_mismatch_x86_64_message,
                abiMismatch.packageName,
                abiMismatch.devicePrimaryAbi,
                abiMismatch.packageAbi,
            ),
            icon = Icons.Outlined.WarningAmber,
            confirmText = stringResource(R.string.dialog_ok),
            onConfirm = { abiWarningDismissed = true },
            onDismissRequest = { abiWarningDismissed = true },
            dismissOnOutsideClick = false,
        )
    }

    pendingExperimentalMapTask?.let { taskItem ->
        ExperimentalTaskConfirmDialog(
            taskLabel = taskItem.label,
            onAllowOnce = {
                viewModel.onIntent(SessionIntent.AcknowledgeExperimentalTask(taskItem.taskName))
                onDismissExperimentalMapTask()
                onLaunchMapTask(taskItem.taskName)
            },
            onEnableGlobalAndAllow = {
                viewModel.onIntent(SessionIntent.SetExperimentalTasksEnabled(true))
                viewModel.onIntent(SessionIntent.AcknowledgeExperimentalTask(taskItem.taskName))
                onDismissExperimentalMapTask()
                onLaunchMapTask(taskItem.taskName)
            },
            onDismiss = onDismissExperimentalMapTask,
        )
    }

    if (confirmCloseTargetApp) {
        MaaPromptDialog(
            title = stringResource(R.string.close_target_confirm_title),
            message = stringResource(R.string.close_target_confirm_message),
            icon = Icons.Outlined.WarningAmber,
            confirmText = stringResource(R.string.quick_action_close_app),
            onConfirm = {
                onDismissConfirmCloseTargetApp()
                viewModel.onIntent(SessionIntent.CloseTargetAppConfirmed)
            },
            dismissText = stringResource(R.string.dialog_cancel),
            onDismissRequest = onDismissConfirmCloseTargetApp,
            dismissOnOutsideClick = true,
            iconTint = MaterialTheme.colorScheme.error,
        )
    }

    diagnosticsDialog?.let { diagnostics ->
        AlertDialog(
            onDismissRequest = onDismissDiagnosticsDialog,
            title = { Text(stringResource(R.string.dialog_cannot_start)) },
            // 诊断条数不设上限，靠滚动兜住：AlertDialog 的 text 槽自己不滚，超高会被直接裁掉
            text = {
                Column(modifier = Modifier.verticalScroll(rememberScrollState())) {
                    MaaDiagnosticList(diagnostics)
                }
            },
            confirmButton = {
                TextButton(onClick = onDismissDiagnosticsDialog) { Text(stringResource(R.string.dialog_ok)) }
            },
        )
    }
}
