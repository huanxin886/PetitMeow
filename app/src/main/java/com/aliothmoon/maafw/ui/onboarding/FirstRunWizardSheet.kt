package com.aliothmoon.maafw.ui.onboarding

import android.content.Context
import android.content.Intent
import android.os.Build
import android.provider.Settings
import android.widget.Toast
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AdminPanelSettings
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.CropFree
import androidx.compose.material.icons.outlined.Devices
import androidx.compose.material.icons.outlined.Layers
import androidx.compose.material.icons.outlined.Security
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResolvedConfigurationTemplate
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.labelRes
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.i18n.uiTextPlural
import com.aliothmoon.maafw.privileged.ShizukuReadinessStage
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.schedule.OemPowerHint
import com.aliothmoon.maafw.schedule.OemPowerHints
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.calibration.CalibrationActivity
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSelectableCard
import com.aliothmoon.maafw.ui.components.MaaSelectionMarker
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.openAppDetails
import timber.log.Timber

private const val WIZARD_TOTAL_STEPS = 3
private const val STEP_BACKEND = 0
private const val STEP_OEM_CHECKS = 1
private const val STEP_PRESETS_HELP = 2
private const val MAX_WIZARD_PRESETS = 5

/**
 * L0 首次启动 90 秒三步分流向导（替代旧 10 步聚光灯遮罩）：
 * - Step 1：实时探测设备 Root / ShizukuReadinessStage / 无障碍，给出分支推荐并复用既有授权与切后端回调；
 * - Step 2：核对 1280x720 标准后台虚拟屏、游戏空间与悬浮窗、HarmonyOS 智能分辨率与小米 USB 安全设置；
 * - Step 3：展示高频一键预设并引导顶栏新增的全局「?」离线帮助中心入口。
 *
 * 右上角常驻「跳过」；无论跳过、点击遮罩关闭或点完「开始使用」，均由调用方持久化完成标记不再反复打扰。
 */
@Composable
fun FirstRunWizardSheet(
    state: SessionUiState,
    onSelectBackend: (RemoteBackend) -> Unit,
    onSessionIntent: (SessionIntent) -> Unit,
    onComplete: (openTasksAfterFinish: Boolean) -> Unit,
    onOpenHelpCenter: () -> Unit,
) {
    val context = LocalContext.current
    var stepIndex by rememberSaveable { mutableIntStateOf(STEP_BACKEND) }
    var appliedTemplateName by rememberSaveable { mutableStateOf<String?>(null) }

    val finishAndPersist: (Boolean) -> Unit = { openTasks ->
        onComplete(openTasks)
    }

    MaaModalSheet(onDismiss = { finishAndPersist(false) }) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            // 顶部标题栏 + 步骤计数 + 常驻右上角跳过按钮
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = stringResource(R.string.wizard_title),
                        style = MaterialTheme.typography.titleLarge,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(R.string.wizard_step_counter_fmt, stepIndex + 1, WIZARD_TOTAL_STEPS),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                TextButton(onClick = { finishAndPersist(false) }) {
                    Text(
                        text = stringResource(R.string.wizard_skip),
                        style = MaterialTheme.typography.labelLarge,
                    )
                }
            }

            // 3 段进度条
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                repeat(WIZARD_TOTAL_STEPS) { idx ->
                    val active = idx <= stepIndex
                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .height(4.dp)
                            .clip(CircleShape)
                            .background(
                                if (active) MaterialTheme.colorScheme.primary
                                else MaterialTheme.colorScheme.surfaceContainerHighest,
                            ),
                    )
                }
            }

            // 中间滚动内容区
            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState())
                    .padding(vertical = MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                when (stepIndex) {
                    STEP_BACKEND -> WizardStepBackend(
                        state = state,
                        onSelectBackend = onSelectBackend,
                        onSessionIntent = onSessionIntent,
                    )

                    STEP_OEM_CHECKS -> WizardStepOemChecks(
                        state = state,
                        onSessionIntent = onSessionIntent,
                        onOpenDevSettings = { openDeveloperSettingsForWizard(context) },
                        onOpenAppInfo = { openAppDetails(context) },
                        onOpenCalibration = {
                            finishAndPersist(false)
                            CalibrationActivity.launch(context)
                        },
                    )

                    else -> WizardStepPresetsAndHelp(
                        templates = state.templates,
                        locked = state.configurationLocked,
                        appliedTemplateName = appliedTemplateName,
                        onApplyPreset = { template ->
                            appliedTemplateName = template.template.name
                            onSessionIntent(
                                SessionIntent.CreateFromTemplate(
                                    templateName = template.template.name,
                                    configurationName = null,
                                    taskNames = null,
                                ),
                            )
                        },
                        onOpenHelpCenter = {
                            finishAndPersist(false)
                            onOpenHelpCenter()
                        },
                    )
                }
            }

            HorizontalDivider(
                thickness = MaaDesignTokens.Separator.thickness,
                color = MaterialTheme.colorScheme.outlineVariant,
            )

            // 底部上一步 / 下一步 / 开始使用操作栏
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = MaaDesignTokens.Spacing.xs, bottom = MaaDesignTokens.Spacing.md),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (stepIndex > STEP_BACKEND) {
                    MaaOutlinedButton(
                        onClick = { stepIndex = (stepIndex - 1).coerceAtLeast(STEP_BACKEND) },
                    ) {
                        Text(stringResource(R.string.wizard_prev))
                    }
                }
                Spacer(modifier = Modifier.weight(1f))
                MaaButton(
                    onClick = {
                        if (stepIndex < WIZARD_TOTAL_STEPS - 1) {
                            stepIndex++
                        } else {
                            finishAndPersist(appliedTemplateName != null)
                        }
                    },
                ) {
                    Text(
                        text = stringResource(
                            if (stepIndex < WIZARD_TOTAL_STEPS - 1) R.string.wizard_next else R.string.wizard_finish,
                        ),
                        fontWeight = FontWeight.SemiBold,
                    )
                }
            }
        }
    }
}

@Composable
private fun WizardStepBackend(
    state: SessionUiState,
    onSelectBackend: (RemoteBackend) -> Unit,
    onSessionIntent: (SessionIntent) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val access = state.remoteAccess
    val selected = access.configuredBackend
    val sdkInt = Build.VERSION.SDK_INT
    val release = Build.VERSION.RELEASE.orEmpty().ifBlank { sdkInt.toString() }

    Text(
        text = stringResource(R.string.wizard_step1_title),
        style = MaterialTheme.typography.titleMedium,
        fontWeight = FontWeight.SemiBold,
    )

    // 实时环境探测与分支推荐卡
    val recommendationRes = when {
        access.rootAvailable -> R.string.wizard_step1_rec_root
        sdkInt >= Build.VERSION_CODES.R -> R.string.wizard_step1_rec_shizuku_a11
        sdkInt == Build.VERSION_CODES.Q -> R.string.wizard_step1_rec_shizuku_a10
        else -> R.string.wizard_step1_rec_legacy
    }
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = palette.info.container.copy(alpha = 0.72f),
        border = BorderStroke(MaaDesignTokens.Separator.thickness, palette.info.content.copy(alpha = 0.25f)),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Devices,
                    contentDescription = null,
                    tint = palette.info.content,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    text = stringResource(R.string.wizard_step1_device_fmt, release, sdkInt),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = palette.info.content,
                )
            }
            Text(
                text = stringResource(recommendationRes),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurface,
            )
        }
    }

    // 三后端实时状态选择卡
    val shizukuStatus: Pair<String, MaaTone> = when {
        access.shizukuGranted -> stringResource(R.string.wizard_backend_status_ready) to palette.success
        selected == RemoteBackend.SHIZUKU && state.shizukuReadiness.stage == ShizukuReadinessStage.NotInstalled ->
            stringResource(R.string.wizard_backend_status_not_installed) to palette.warning
        selected == RemoteBackend.SHIZUKU && state.shizukuReadiness.stage == ShizukuReadinessStage.NotRunning ->
            stringResource(R.string.wizard_backend_status_not_running) to palette.warning
        access.shizukuAvailable || state.shizukuReadiness.stage == ShizukuReadinessStage.NeedAuth ->
            stringResource(R.string.wizard_backend_status_need_auth) to palette.warning
        else -> stringResource(R.string.wizard_backend_status_not_running) to palette.neutral
    }
    val rootStatus: Pair<String, MaaTone> = when {
        access.rootGranted -> stringResource(R.string.wizard_backend_status_ready) to palette.success
        access.rootAvailable -> stringResource(R.string.wizard_backend_status_need_auth) to palette.warning
        else -> stringResource(R.string.wizard_backend_status_unavailable) to palette.neutral
    }
    val a11yReady = access.accessibilityGranted || state.systemPermissions.accessibility
    val a11yStatus: Pair<String, MaaTone> = if (a11yReady) {
        stringResource(R.string.wizard_backend_status_ready) to palette.success
    } else {
        stringResource(R.string.wizard_backend_status_need_auth) to palette.neutral
    }

    val backendItems = listOf(
        Triple(RemoteBackend.SHIZUKU, R.string.wizard_backend_shizuku_desc, shizukuStatus),
        Triple(RemoteBackend.ROOT, R.string.wizard_backend_root_desc, rootStatus),
        Triple(RemoteBackend.ACCESSIBILITY, R.string.wizard_backend_a11y_desc, a11yStatus),
    )

    backendItems.forEach { (backend, descRes, statusPair) ->
        val isSelected = selected == backend
        MaaSelectableCard(
            selected = isSelected,
            enabled = !state.configurationLocked,
            onClick = { onSelectBackend(backend) },
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(MaaDesignTokens.Spacing.md),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                MaaSelectionMarker(selected = isSelected)
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = stringResource(backend.labelRes),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        MaaToneBadge(text = statusPair.first, tone = statusPair.second)
                    }
                    Text(
                        text = stringResource(descRes),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
        }
    }

    // 针对当前所选后端的一步配权主按钮
    WizardBackendActionRow(
        state = state,
        selectedBackend = selected,
        onSessionIntent = onSessionIntent,
    )
}

@Composable
private fun WizardBackendActionRow(
    state: SessionUiState,
    selectedBackend: RemoteBackend,
    onSessionIntent: (SessionIntent) -> Unit,
) {
    val palette = MaaTheme.palette
    val granted = state.remoteAccess.isGranted(selectedBackend) ||
        (selectedBackend == RemoteBackend.ACCESSIBILITY && state.systemPermissions.accessibility)

    if (granted) {
        Surface(
            modifier = Modifier.fillMaxWidth(),
            shape = RoundedCornerShape(MaaTheme.style.radii.inner),
            color = palette.success.container.copy(alpha = 0.65f),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.CheckCircle,
                    contentDescription = null,
                    tint = palette.success.content,
                    modifier = Modifier.size(18.dp),
                )
                Text(
                    text = "${stringResource(selectedBackend.labelRes)} · ${stringResource(R.string.wizard_backend_status_ready)}",
                    style = MaterialTheme.typography.labelLarge,
                    color = palette.success.content,
                    fontWeight = FontWeight.SemiBold,
                )
            }
        }
        return
    }

    when (selectedBackend) {
        RemoteBackend.SHIZUKU -> {
            val stage = state.shizukuReadiness.stage
            val (btnTextRes, action) = when (stage) {
                ShizukuReadinessStage.NotInstalled ->
                    R.string.wizard_action_install_shizuku to { onSessionIntent(SessionIntent.InstallShizuku) }
                ShizukuReadinessStage.NotRunning ->
                    R.string.wizard_action_open_shizuku to { onSessionIntent(SessionIntent.OpenShizuku) }
                ShizukuReadinessStage.NeedAuth, ShizukuReadinessStage.Ready ->
                    R.string.wizard_action_grant_shizuku to { onSessionIntent(SessionIntent.RequestRemoteAccess) }
            }
            MaaButton(
                onClick = action,
                enabled = !state.remoteAccessGranting,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(
                    imageVector = Icons.Outlined.AdminPanelSettings,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(
                    text = stringResource(
                        if (state.remoteAccessGranting) R.string.permission_requesting else btnTextRes,
                    ),
                )
            }
        }

        RemoteBackend.ROOT -> {
            MaaButton(
                onClick = { onSessionIntent(SessionIntent.RequestRemoteAccess) },
                enabled = !state.remoteAccessGranting,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(
                    imageVector = Icons.Outlined.AdminPanelSettings,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(
                    text = stringResource(
                        if (state.remoteAccessGranting) R.string.permission_requesting
                        else R.string.wizard_action_grant_root,
                    ),
                )
            }
        }

        RemoteBackend.ACCESSIBILITY -> {
            MaaButton(
                onClick = {
                    onSessionIntent(SessionIntent.RequestSystemPermission(SystemPermission.Accessibility))
                },
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Security,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(stringResource(R.string.wizard_action_open_a11y))
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun WizardStepOemChecks(
    state: SessionUiState,
    onSessionIntent: (SessionIntent) -> Unit,
    onOpenDevSettings: () -> Unit,
    onOpenAppInfo: () -> Unit,
    onOpenCalibration: () -> Unit,
) {
    val palette = MaaTheme.palette
    val oemHint = remember { OemPowerHints.current() }
    val isHuaweiOrHonor = oemHint == OemPowerHint.HUAWEI || oemHint == OemPowerHint.HONOR
    val isXiaomi = oemHint == OemPowerHint.MIUI

    val standardResolution = ResolutionPresets.default
    val isStandardDisplay = state.runMode == RunMode.BACKGROUND &&
        state.resolutionPreset.resolution.width == standardResolution.resolution.width &&
        state.resolutionPreset.resolution.height == standardResolution.resolution.height
    val isAccessibilityBackend = state.remoteAccess.configuredBackend == RemoteBackend.ACCESSIBILITY

    Text(
        text = stringResource(R.string.wizard_step2_title),
        style = MaterialTheme.typography.titleMedium,
        fontWeight = FontWeight.SemiBold,
    )
    Text(
        text = stringResource(R.string.wizard_step2_subtitle),
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
    )

    // 检查项 1：1280x720 标准后台虚拟屏
    val runModeLabel = stringResource(
        if (state.runMode == RunMode.BACKGROUND) R.string.settings_run_mode_background
        else R.string.settings_run_mode_foreground,
    )
    WizardCheckCard(
        title = stringResource(R.string.wizard_check_vd_title),
        description = stringResource(R.string.wizard_check_vd_desc),
        extraNote = stringResource(R.string.wizard_check_vd_current_fmt, runModeLabel, state.resolutionPreset.label),
        badgeText = stringResource(
            if (isStandardDisplay) R.string.wizard_step2_badge_ok else R.string.wizard_step2_badge_attention,
        ),
        badgeTone = if (isStandardDisplay) palette.success else palette.warning,
        actions = if (!isStandardDisplay && !isAccessibilityBackend && !state.configurationLocked) {
            {
                MaaOutlinedButton(
                    onClick = {
                        if (state.runMode != RunMode.BACKGROUND) {
                            onSessionIntent(SessionIntent.SetRunMode(RunMode.BACKGROUND))
                        }
                        if (state.resolutionPreset.id != standardResolution.id) {
                            onSessionIntent(SessionIntent.SetResolutionPreset(standardResolution))
                        }
                    },
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                ) {
                    Text(
                        text = stringResource(R.string.wizard_check_vd_restore),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        } else {
            null
        },
    )

    // 检查项 2：移出游戏空间 + 电池优化白名单
    val batteryOk = state.systemPermissions.batteryWhitelist
    WizardCheckCard(
        title = stringResource(R.string.wizard_check_gamespace_title),
        description = stringResource(R.string.wizard_check_gamespace_desc),
        badgeText = stringResource(
            if (batteryOk) R.string.wizard_step2_badge_ok else R.string.wizard_step2_badge_attention,
        ),
        badgeTone = if (batteryOk) palette.success else palette.warning,
        actions = {
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                if (!batteryOk) {
                    MaaOutlinedButton(
                        onClick = {
                            onSessionIntent(SessionIntent.RequestSystemPermission(SystemPermission.BatteryWhitelist))
                        },
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.wizard_check_battery_action),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                }
                MaaOutlinedButton(
                    onClick = onOpenAppInfo,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                ) {
                    Text(
                        text = stringResource(R.string.wizard_check_app_details_action),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        },
    )

    // 检查项 3：HarmonyOS / 华为智能分辨率
    WizardCheckCard(
        title = stringResource(R.string.wizard_check_huawei_title),
        description = stringResource(R.string.wizard_check_huawei_desc),
        badgeText = if (isHuaweiOrHonor) stringResource(R.string.wizard_step2_badge_this_device) else null,
        badgeTone = palette.warning,
    )

    // 检查项 4：小米 / HyperOS USB 调试（安全设置）
    WizardCheckCard(
        title = stringResource(R.string.wizard_check_xiaomi_title),
        description = stringResource(R.string.wizard_check_xiaomi_desc),
        badgeText = if (isXiaomi) stringResource(R.string.wizard_step2_badge_this_device) else null,
        badgeTone = palette.warning,
    )

    // 底部快捷直达：系统开发者选项 / 实机校准页
    FlowRow(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        MaaOutlinedButton(
            onClick = onOpenDevSettings,
            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 8.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.Build,
                contentDescription = null,
                modifier = Modifier.size(16.dp),
            )
            Spacer(Modifier.width(6.dp))
            Text(
                text = stringResource(R.string.wizard_action_dev_options),
                style = MaterialTheme.typography.labelMedium,
            )
        }
        MaaOutlinedButton(
            onClick = onOpenCalibration,
            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 8.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.CropFree,
                contentDescription = null,
                modifier = Modifier.size(16.dp),
            )
            Spacer(Modifier.width(6.dp))
            Text(
                text = stringResource(R.string.wizard_action_calibration),
                style = MaterialTheme.typography.labelMedium,
            )
        }
    }
}

@Composable
private fun WizardCheckCard(
    title: String,
    description: String,
    extraNote: String? = null,
    badgeText: String? = null,
    badgeTone: MaaTone = MaaTheme.palette.neutral,
    actions: (@Composable () -> Unit)? = null,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = scheme.surface,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    modifier = Modifier.weight(1f),
                )
                if (badgeText != null) {
                    MaaToneBadge(text = badgeText, tone = badgeTone)
                }
            }
            Text(
                text = description,
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            if (!extraNote.isNullOrBlank()) {
                Text(
                    text = extraNote,
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.primary,
                )
            }
            actions?.invoke()
        }
    }
}

@Composable
private fun WizardStepPresetsAndHelp(
    templates: List<ResolvedConfigurationTemplate>,
    locked: Boolean,
    appliedTemplateName: String?,
    onApplyPreset: (ResolvedConfigurationTemplate) -> Unit,
    onOpenHelpCenter: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val applicableTemplates = remember(templates) {
        templates.filter { it.applicable }.take(MAX_WIZARD_PRESETS)
    }

    Text(
        text = stringResource(R.string.wizard_step3_title),
        style = MaterialTheme.typography.titleMedium,
        fontWeight = FontWeight.SemiBold,
    )

    // 认识全局 ? 按钮说明卡
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = scheme.primaryContainer.copy(alpha = 0.55f),
        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.primary.copy(alpha = 0.35f)),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                Box(
                    modifier = Modifier
                        .size(36.dp)
                        .clip(CircleShape)
                        .background(scheme.primary),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(
                        imageVector = MaaIcons.Help,
                        contentDescription = null,
                        tint = scheme.onPrimary,
                        modifier = Modifier.size(20.dp),
                    )
                }
                Text(
                    text = stringResource(R.string.wizard_step3_help_card_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    modifier = Modifier.weight(1f),
                )
            }
            Text(
                text = stringResource(R.string.wizard_step3_help_card_desc),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            MaaOutlinedButton(
                onClick = onOpenHelpCenter,
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
            ) {
                Icon(
                    imageVector = MaaIcons.Help,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(
                    text = stringResource(R.string.wizard_step3_open_help_center),
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }
    }

    Text(
        text = stringResource(R.string.wizard_step3_presets_label),
        style = MaterialTheme.typography.labelLarge,
        fontWeight = FontWeight.SemiBold,
        color = scheme.onSurfaceVariant,
        modifier = Modifier.padding(top = 4.dp),
    )

    if (applicableTemplates.isEmpty()) {
        Surface(
            modifier = Modifier.fillMaxWidth(),
            shape = RoundedCornerShape(MaaTheme.style.radii.card),
            color = scheme.surface,
            border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
        ) {
            Text(
                text = stringResource(R.string.wizard_step3_presets_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            )
        }
    } else {
        applicableTemplates.forEach { entry ->
            val tpl = entry.template
            val isApplied = appliedTemplateName == tpl.name
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(MaaTheme.style.radii.card),
                color = if (isApplied) palette.success.container.copy(alpha = 0.4f) else scheme.surface,
                border = BorderStroke(
                    width = if (isApplied) 1.5.dp else MaaDesignTokens.Separator.thickness,
                    color = if (isApplied) palette.success.content else scheme.outlineVariant,
                ),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.md),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Layers,
                        contentDescription = null,
                        tint = if (isApplied) palette.success.content else scheme.primary,
                        modifier = Modifier.size(20.dp),
                    )
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Text(
                            text = tpl.label,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        val countText = uiTextPlural(
                            R.plurals.template_task_count,
                            tpl.tasks.size,
                            tpl.tasks.count { it.enabled },
                            tpl.tasks.size,
                        ).asString()
                        val subtitle = tpl.description?.trim()?.takeIf(String::isNotBlank)
                            ?.lineSequence()?.firstOrNull()?.take(60)
                            ?: countText
                        Text(
                            text = subtitle,
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    MaaOutlinedButton(
                        enabled = !locked && !isApplied,
                        onClick = { onApplyPreset(entry) },
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(
                            text = stringResource(
                                if (isApplied) R.string.wizard_step3_applied_preset
                                else R.string.wizard_step3_apply_preset,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                }
            }
        }
    }
}

private fun openDeveloperSettingsForWizard(context: Context) {
    val actions = listOf(
        Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS,
        Settings.ACTION_SETTINGS,
    )
    for (action in actions) {
        val ok = runCatching {
            context.startActivity(Intent(action).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to open settings action=%s", action)
        }.getOrDefault(false)
        if (ok) return
    }
    Toast.makeText(context, R.string.diag_action_open_settings_failed, Toast.LENGTH_SHORT).show()
}
