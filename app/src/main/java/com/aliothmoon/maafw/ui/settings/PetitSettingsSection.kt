package com.aliothmoon.maafw.ui.settings

import android.app.Activity
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.provider.Settings
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.CropFree
import androidx.compose.material.icons.outlined.FolderZip
import androidx.compose.material.icons.outlined.LocalFlorist
import androidx.compose.material.icons.outlined.Memory
import androidx.compose.material.icons.outlined.PhonelinkSetup
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material.icons.outlined.Thermostat
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.privileged.RemoteAccessCoordinator
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ResourceFileManager
import com.aliothmoon.maafw.project.ResourcePackManager
import com.aliothmoon.maafw.redeem.RedeemCodeSyncBus
import com.aliothmoon.maafw.redeem.RedeemCodeSyncRepository
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.LiveThermalStatusBus
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.PreviewPort
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.InferenceSettingsUiState
import com.aliothmoon.maafw.settings.ModelPrecisionItemUiState
import com.aliothmoon.maafw.settings.PreviewSmoothnessMode
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.ui.calibration.CalibrationActivity
import com.aliothmoon.maafw.ui.components.CardCollapse
import com.aliothmoon.maafw.ui.components.CardExpand
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken
import io.github.huanxin886.petitmeow.core.ops.ThermalTier
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject

/** Accessibility mode quick authorization bar for AccessibilityService + MediaProjection. */
@Composable
internal fun AccessibilityBackendFooter() {
    val context = LocalContext.current
    val accessibilityConnected by AccessibilityHelperService.isConnected.collectAsStateWithLifecycle()
    val captureConsent by ScreenCaptureSession.hasConsent.collectAsStateWithLifecycle()

    val projectionLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.StartActivityForResult(),
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK && result.data != null) {
            ScreenCaptureSession.storeConsent(result.resultCode, result.data)
            RemoteAccessCoordinator.refresh()
            Toast.makeText(context, R.string.accessibility_capture_granted, Toast.LENGTH_SHORT).show()
        } else {
            Toast.makeText(context, R.string.msg_backend_accessibility_capture_denied, Toast.LENGTH_SHORT).show()
        }
    }

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = MaaDesignTokens.Spacing.xs),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Text(
            text = stringResource(R.string.backend_accessibility_notice),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaOutlinedButton(
                onClick = {
                    val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    runCatching { context.startActivity(intent) }
                },
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(
                        if (accessibilityConnected) R.string.accessibility_service_ready
                        else R.string.accessibility_open_settings,
                    ),
                    maxLines = 1,
                    style = MaterialTheme.typography.labelMedium,
                )
            }
            MaaOutlinedButton(
                onClick = {
                    runCatching {
                        projectionLauncher.launch(ScreenCaptureSession.createConsentIntent(context))
                    }
                },
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(
                        if (captureConsent) R.string.accessibility_capture_ready
                        else R.string.accessibility_grant_capture,
                    ),
                    maxLines = 1,
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }
    }
}

/**
 * 性能、预览与推理：
 * 温控守卫、设备配置检测、预览稳帧、推理线程上限抽屉、模型推理精度抽屉、抛竿倍率缓存抽屉与内置 AI 助手。
 */
@Composable
internal fun PerformanceAndInferenceSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onOpenAiSettings: () -> Unit,
) {
    val locked = state.configurationLocked
    val thermalSnap by LiveThermalStatusBus.state.collectAsStateWithLifecycle()
    var showDeviceConfigDialog by remember { mutableStateOf(false) }

    LaunchedEffect(Unit) {
        onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
        onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
    }

    val thermalInfo = stringResource(R.string.settings_thermal_guard_desc_base)
    val temp = thermalSnap.temperatureCelsius
    val thermalLiveStatus = if (settingsState.thermalGuardEnabled && temp != null) {
        val tierLabel = stringResource(
            when (thermalSnap.tier) {
                ThermalTier.NORMAL -> R.string.settings_thermal_tier_normal
                ThermalTier.THROTTLE -> R.string.settings_thermal_tier_throttle
                ThermalTier.CRITICAL_PAUSE -> R.string.settings_thermal_tier_critical
            },
        )
        val formattedTemp = String.format(Locale.US, "%.1f", temp)
        stringResource(R.string.settings_thermal_guard_value_live, formattedTemp, tierLabel)
    } else {
        null
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_performance_inference),
        revealToken = sectionRevealToken(SettingsSections.AI),
    ) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.settings_thermal_guard_title),
            icon = Icons.Outlined.Thermostat,
            description = thermalLiveStatus,
            info = thermalInfo,
            checked = settingsState.thermalGuardEnabled,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetThermalGuardEnabled(it)) },
        )
        val deviceReport = settingsState.deviceConfigReport
        val deviceSummary = if (deviceReport != null) {
            val snap = deviceReport.snapshot
            val primaryAbi = snap.primaryAbi.ifBlank { stringResource(R.string.device_check_metric_unknown) }
            val totalRam = formatDeviceMiB(snap.totalRamMb)
            if (snap.hasReadableCpuFreq) {
                stringResource(
                    R.string.settings_device_config_summary_with_freq_fmt,
                    snap.apiLevel,
                    primaryAbi,
                    snap.realCpuCores,
                    formatDeviceCpuFreq(snap.maxCoreFreqMhz),
                    snap.maxAllowedThreads,
                    totalRam,
                )
            } else {
                stringResource(
                    R.string.settings_device_config_summary_fmt,
                    snap.apiLevel,
                    primaryAbi,
                    snap.realCpuCores,
                    snap.maxAllowedThreads,
                    totalRam,
                )
            }
        } else {
            null
        }
        SettingSearchTarget(SettingAnchors.DEVICE_CONFIG_CHECK) {
            MaaSettingRow(
                title = stringResource(R.string.settings_device_config_check_title),
                icon = Icons.Outlined.PhonelinkSetup,
                description = deviceSummary,
                info = stringResource(R.string.settings_device_config_check_desc),
                onClick = {
                    onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
                    showDeviceConfigDialog = true
                },
                trailing = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        if (deviceReport != null) {
                            MaaToneBadge(
                                text = deviceTierLabel(deviceReport.tier),
                                tone = deviceTierTone(deviceReport.tier),
                            )
                        }
                        Icon(
                            imageVector = MaaIcons.KeyboardArrowRight,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                    }
                },
            )
        }
        LocalVisionInferenceRows(
            inference = settingsState.inferenceSettings,
            locked = locked,
            onSettingsIntent = onSettingsIntent,
        )
        SettingSearchTarget(SettingAnchors.AI_SETTINGS) {
            MaaSettingNavRow(
                title = stringResource(R.string.ai_settings_entry_title),
                icon = MaaIcons.Contact,
                info = stringResource(R.string.ai_settings_entry_desc),
                onClick = onOpenAiSettings,
            )
        }
    }

    if (showDeviceConfigDialog) {
        DeviceConfigCheckDialog(
            report = settingsState.deviceConfigReport,
            suppressDeviceConfigWarning = settingsState.suppressDeviceConfigWarning,
            onRecheck = { onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport) },
            onResetSuppressWarning = {
                onSettingsIntent(SettingsIntent.SetSuppressDeviceConfigWarning(false))
            },
            onDismiss = { showDeviceConfigDialog = false },
        )
    }
}

/**
 * 数据、资源与备份：
 * 钓鱼统计、多账号分桶、兑换码同步、资源文件管理与配置导出/导入/分享码。
 */
@Composable
internal fun DataAndBackupSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onOpenFishingStats: () -> Unit,
    onOpenFlowerWorkbench: () -> Unit = {},
    onConfigBackup: (ConfigBackupAction) -> Unit,
) {
    val locked = state.configurationLocked
    val fishingStats by FishingStatsBus.state.collectAsStateWithLifecycle()
    val redeemSnap by RedeemCodeSyncBus.state.collectAsStateWithLifecycle()
    val resourceManager: ResourceFileManager = koinInject()
    var showResourceManager by remember { mutableStateOf(false) }
    var showRedeemCodesDialog by remember { mutableStateOf(false) }
    var hasBundledUpdateForCustom by remember { mutableStateOf(false) }
    val todayCatches = remember(fishingStats) {
        fishingStats.days[serverGameDayKey(System.currentTimeMillis())]?.catches ?: 0
    }

    LaunchedEffect(Unit) {
        hasBundledUpdateForCustom = withContext(Dispatchers.IO) {
            runCatching { resourceManager.inspect(verifyHashes = false).hasBundledUpdateForCustom }
                .getOrDefault(false)
        }
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_data_backup),
        revealToken = sectionRevealToken(SettingsSections.BACKUP),
    ) {
        MaaSettingNavRow(
            title = stringResource(R.string.fishing_stats_entry_title),
            icon = MaaIcons.Telemetry,
            description = if (fishingStats.totalCatches > 0) {
                stringResource(
                    R.string.fishing_stats_settings_summary,
                    todayCatches,
                    fishingStats.totalCatches,
                    String.format(Locale.US, "%.1f", fishingStats.estimatedCatchesPerHour),
                )
            } else {
                null
            },
            info = stringResource(R.string.fishing_stats_entry_desc),
            onClick = onOpenFishingStats,
        )
        MaaSettingNavRow(
            title = stringResource(R.string.flower_workbench_title),
            icon = Icons.Outlined.LocalFlorist,
            info = stringResource(R.string.flower_workbench_summary),
            onClick = onOpenFlowerWorkbench,
        )
        MaaSettingSwitchRow(
            title = stringResource(R.string.account_multi_toggle_title),
            icon = MaaIcons.Layers,
            info = stringResource(R.string.account_multi_toggle_desc),
            checked = settingsState.multiAccountStatsEnabled,
            onCheckedChange = { enabled ->
                onSettingsIntent(SettingsIntent.SetMultiAccountStatsEnabled(enabled))
            },
        )
        val redeemActiveCount = remember(redeemSnap) { redeemSnap.activeCatalogEntries().size }
        val redeemEffectiveAccount = remember(redeemSnap, settingsState.redeemSelectedAccountHash) {
            RedeemCodeSyncRepository.resolveEffectiveAccountHash(
                settingsState.redeemSelectedAccountHash,
                redeemSnap,
            )
        }
        val redeemDoneCount = remember(redeemSnap, redeemEffectiveAccount) {
            redeemSnap.recordsFor(redeemEffectiveAccount).size
        }
        val redeemSourceText = redeemSourceLabel(redeemSnap.catalog.source)
        MaaSettingNavRow(
            title = stringResource(R.string.redeem_sync_entry_title),
            icon = Icons.Outlined.CardGiftcard,
            description = if (redeemSnap.catalog.codes.isNotEmpty()) {
                stringResource(
                    R.string.redeem_sync_entry_summary_fmt,
                    redeemActiveCount,
                    redeemDoneCount,
                    redeemSourceText,
                )
            } else {
                null
            },
            info = stringResource(R.string.redeem_sync_entry_desc),
            onClick = { showRedeemCodesDialog = true },
        )
        MaaSettingNavRow(
            title = stringResource(R.string.resmgr_entry_title),
            icon = Icons.Outlined.FolderZip,
            description = if (hasBundledUpdateForCustom) {
                stringResource(R.string.resmgr_entry_desc_custom_update)
            } else {
                null
            },
            info = stringResource(R.string.resmgr_entry_desc),
            onClick = { showResourceManager = true },
        )
        var backupExpanded by rememberSaveable { mutableStateOf(false) }
        val backupRevealToken = anchorRevealToken(SettingAnchors.EXPORT_CONFIG)
            ?: anchorRevealToken(SettingAnchors.IMPORT_CONFIG)
            ?: anchorRevealToken(SettingAnchors.IMPORT_SHARE_CODE)
        LaunchedEffect(backupRevealToken) {
            if (backupRevealToken != null) backupExpanded = true
        }
        MaaExpandableSettingRow(
            title = stringResource(R.string.config_backup_drawer_title),
            expanded = backupExpanded,
            onExpandedChange = { backupExpanded = it },
            icon = MaaIcons.Export,
            value = stringResource(R.string.config_backup_drawer_summary),
        ) {
            Column(modifier = Modifier.fillMaxWidth()) {
                SettingSearchTarget(SettingAnchors.EXPORT_CONFIG) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.config_export_title),
                        icon = MaaIcons.Export,
                        info = stringResource(R.string.config_export_desc),
                        onClick = { onConfigBackup(ConfigBackupAction.Export) },
                    )
                }
                SettingSearchTarget(SettingAnchors.IMPORT_CONFIG) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.config_import_title),
                        icon = MaaIcons.Import,
                        info = stringResource(R.string.config_import_desc),
                        onClick = { onConfigBackup(ConfigBackupAction.Import) },
                    )
                }
                SettingSearchTarget(SettingAnchors.IMPORT_SHARE_CODE) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.config_import_share_code_title),
                        icon = MaaIcons.ShareCode,
                        info = stringResource(R.string.config_import_share_code_desc),
                        onClick = { onConfigBackup(ConfigBackupAction.PasteShareCode) },
                    )
                }
            }
        }
    }

    if (showResourceManager) {
        ResourceManagerDialog(
            locked = locked,
            onRestoreFullBundled = { onIntent(SessionIntent.ReinstallPi) },
            onReportChanged = { report ->
                hasBundledUpdateForCustom = report.hasBundledUpdateForCustom
                onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
            },
            onDismiss = {
                showResourceManager = false
                onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
            },
        )
    }

    if (showRedeemCodesDialog) {
        RedeemCodesDialog(
            onDismiss = { showRedeemCodesDialog = false },
        )
    }
}

@Composable
internal fun PreviewSmoothnessSettingRow(
    selectedMode: PreviewSmoothnessMode,
    isPrivilegedBackend: Boolean,
    onSelectMode: (PreviewSmoothnessMode) -> Unit,
) {
    var pendingConfirmMode by rememberSaveable { mutableStateOf<PreviewSmoothnessMode?>(null) }
    var expanded by rememberSaveable { mutableStateOf(false) }
    val revealToken = anchorRevealToken(SettingAnchors.PREVIEW_SMOOTHNESS)
    LaunchedEffect(revealToken) {
        if (revealToken != null) expanded = true
    }
    val dangerTone = MaaTone(
        content = MaterialTheme.colorScheme.error,
        container = MaterialTheme.colorScheme.errorContainer,
    )
    val options = listOf(
        PreviewSmoothnessMode.OFF to stringResource(R.string.settings_preview_smoothness_off),
        PreviewSmoothnessMode.REAL_FRAME_PACING to stringResource(R.string.settings_preview_smoothness_pacing),
        PreviewSmoothnessMode.OPTICAL_FLOW_60FPS to stringResource(R.string.settings_preview_smoothness_optical_flow),
        PreviewSmoothnessMode.OPTICAL_FLOW_120FPS to stringResource(R.string.settings_preview_smoothness_optical_flow_120),
    )
    val effectiveSelected = if (isPrivilegedBackend) selectedMode else PreviewSmoothnessMode.OFF
    val currentLabel = options.firstOrNull { it.first == effectiveSelected }?.second
        ?: stringResource(R.string.settings_preview_smoothness_off)
    val infoText = if (isPrivilegedBackend) {
        stringResource(R.string.settings_preview_smoothness_risk_desc)
    } else {
        stringResource(R.string.settings_preview_smoothness_accessibility_disabled)
    }

    SettingSearchTarget(SettingAnchors.PREVIEW_SMOOTHNESS) {
        MaaExpandableSettingRow(
            title = stringResource(R.string.settings_preview_smoothness_title),
            expanded = expanded,
            onExpandedChange = { expanded = it },
            icon = Icons.Outlined.Tune,
            info = infoText,
            value = currentLabel,
            badge = {
                MaaToneBadge(
                    text = stringResource(R.string.settings_dangerous_badge),
                    tone = dangerTone,
                )
            },
        ) {
            MaaSingleChoiceFlow(
                options = options,
                selected = effectiveSelected,
                enabled = isPrivilegedBackend,
                onSelect = { target ->
                    if (target == selectedMode) return@MaaSingleChoiceFlow
                    val needsConfirm =
                        (selectedMode == PreviewSmoothnessMode.OFF && target.requiresRiskConfirmation) ||
                            target == PreviewSmoothnessMode.OPTICAL_FLOW_120FPS
                    if (needsConfirm) {
                        pendingConfirmMode = target
                    } else {
                        onSelectMode(target)
                    }
                },
            )
        }
    }

    pendingConfirmMode?.let { target ->
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { pendingConfirmMode = null },
                title = { Text(stringResource(R.string.settings_preview_smoothness_confirm_title)) },
                text = {
                    Text(
                        stringResource(
                            when (target) {
                                PreviewSmoothnessMode.OPTICAL_FLOW_120FPS ->
                                    R.string.settings_preview_smoothness_confirm_optical_flow_120_msg
                                PreviewSmoothnessMode.OPTICAL_FLOW_60FPS ->
                                    R.string.settings_preview_smoothness_confirm_optical_flow_msg
                                else ->
                                    R.string.settings_preview_smoothness_confirm_pacing_msg
                            },
                        ),
                    )
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            pendingConfirmMode = null
                            onSelectMode(target)
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.settings_preview_smoothness_confirm_action),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { pendingConfirmMode = null }) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

/**
 * 本地视觉推理设置区块：
 * 1) 推理线程数严格限制在真实 CPU 核数 <=50% 硬上限内，上限为 1 核时仅展示只读低占串行保护说明；
 * 2) 分模型精度严格按当前已安装资源包 + `overrides/` 实存变体动态渲染，仅存 1 种精度时绝不展示假切换控件。
 */
@Composable
private fun LocalVisionInferenceRows(
    inference: InferenceSettingsUiState,
    locked: Boolean,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val epValue = when (inference.inferenceEp) {
        InferenceEp.AUTO -> stringResource(R.string.settings_ai_ep_auto)
        InferenceEp.NNAPI -> stringResource(R.string.settings_ai_ep_nnapi)
        InferenceEp.XNNPACK -> stringResource(R.string.settings_ai_ep_xnnpack)
        InferenceEp.CPU -> stringResource(R.string.settings_ai_ep_cpu)
        InferenceEp.NCNN -> stringResource(R.string.settings_ai_ep_ncnn_legacy)
    }
    var epExpanded by rememberSaveable { mutableStateOf(false) }
    val epRevealToken = anchorRevealToken(SettingAnchors.AI_INFERENCE_EP)
    LaunchedEffect(epRevealToken) {
        if (epRevealToken != null) {
            epExpanded = true
        }
    }

    SettingSearchTarget(SettingAnchors.AI_INFERENCE_EP) {
        MaaExpandableSettingRow(
            title = stringResource(R.string.settings_ai_ep_title),
            expanded = epExpanded,
            onExpandedChange = { epExpanded = it },
            icon = Icons.Outlined.Memory,
            info = stringResource(R.string.settings_ai_ep_desc),
            value = epValue,
            enabled = true,
        ) {
            val epOptions = listOf(
                InferenceEp.AUTO to stringResource(R.string.settings_ai_ep_auto),
                InferenceEp.NNAPI to stringResource(R.string.settings_ai_ep_nnapi),
                InferenceEp.XNNPACK to stringResource(R.string.settings_ai_ep_xnnpack),
                InferenceEp.CPU to stringResource(R.string.settings_ai_ep_cpu),
            )
            if (inference.inferenceEp == InferenceEp.NCNN) {
                Text(
                    text = stringResource(R.string.settings_ai_ep_ncnn_migrate_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(bottom = MaaDesignTokens.Spacing.xs),
                )
            }
            MaaSingleChoiceFlow(
                options = epOptions,
                selected = inference.inferenceEp,
                enabled = !locked,
                onSelect = { selected ->
                    onSettingsIntent(
                        SettingsIntent.SetInferenceEp(
                            ep = selected,
                            configurationLocked = locked,
                        ),
                    )
                },
            )
        }
    }

    val threadsValue = if (inference.configuredThreads <= 0) {
        stringResource(R.string.settings_ai_threads_auto, inference.maxAllowedThreads)
    } else {
        stringResource(R.string.settings_ai_threads_count, inference.effectiveThreads)
    }
    val threadsSummary = stringResource(
        R.string.settings_ai_threads_summary,
        inference.realCpuCores,
        inference.maxAllowedThreads,
    )
    var threadsExpanded by rememberSaveable { mutableStateOf(false) }
    val threadsRevealToken = anchorRevealToken(SettingAnchors.AI_INFERENCE_THREADS)
    LaunchedEffect(threadsRevealToken) {
        if (threadsRevealToken != null) {
            threadsExpanded = true
        }
    }

    SettingSearchTarget(SettingAnchors.AI_INFERENCE_THREADS) {
        MaaExpandableSettingRow(
            title = stringResource(R.string.settings_ai_threads_title),
            expanded = threadsExpanded,
            onExpandedChange = { threadsExpanded = it },
            icon = Icons.Outlined.Memory,
            info = threadsSummary,
            value = threadsValue,
            enabled = true,
        ) {
            if (inference.maxAllowedThreads <= 1) {
                Text(
                    text = stringResource(R.string.settings_ai_threads_single_core_locked_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            } else {
                val threadOptions = buildList {
                    add(0 to stringResource(R.string.settings_ai_threads_auto, inference.maxAllowedThreads))
                    for (count in 1..inference.maxAllowedThreads) {
                        add(count to stringResource(R.string.settings_ai_threads_count, count))
                    }
                }
                MaaSingleChoiceFlow(
                    options = threadOptions,
                    selected = inference.configuredThreads,
                    enabled = !locked,
                    onSelect = { selected ->
                        onSettingsIntent(
                            SettingsIntent.SetInferenceThreads(
                                threads = selected,
                                configurationLocked = locked,
                            ),
                        )
                    },
                )
            }
        }
    }

    val displayModels = remember(inference.models) {
        inference.models.filter { it.shouldDisplay }
    }
    val installedCount = remember(displayModels) { displayModels.count { it.isInstalled } }
    val switchableCount = remember(displayModels) { displayModels.count { it.isSwitchable } }
    var precisionExpanded by rememberSaveable { mutableStateOf(false) }
    val precisionRevealToken = anchorRevealToken(SettingAnchors.AI_INFERENCE_PRECISION)
    LaunchedEffect(precisionRevealToken) {
        if (precisionRevealToken != null) {
            precisionExpanded = true
        }
    }

    SettingSearchTarget(SettingAnchors.AI_INFERENCE_PRECISION) {
        MaaExpandableSettingRow(
            title = stringResource(R.string.settings_ai_precision_section),
            expanded = precisionExpanded,
            onExpandedChange = { precisionExpanded = it },
            icon = Icons.Outlined.Tune,
            description = stringResource(
                R.string.settings_ai_precision_collapsed_summary,
                installedCount,
                displayModels.size,
                switchableCount,
            ),
            info = stringResource(R.string.settings_ai_inference_desc),
            footerInset = false,
        ) {
            BoxWithConstraints(modifier = Modifier.fillMaxWidth()) {
                val wideColumns = maxWidth >= 460.dp
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(top = MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    if (wideColumns && displayModels.isNotEmpty()) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp),
                            horizontalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.settings_ai_precision_column_model),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.weight(0.52f),
                            )
                            Text(
                                text = stringResource(R.string.settings_ai_precision_column_precision),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                textAlign = TextAlign.End,
                                modifier = Modifier.weight(0.48f),
                            )
                        }
                    }
                    val isArc = MaaTheme.style.isArcFlatLedger
                    displayModels.forEachIndexed { index, item ->
                        ModelPrecisionEntryCard(
                            item = item,
                            wideColumns = wideColumns,
                            locked = locked,
                            showBottomDivider = isArc && index < displayModels.lastIndex,
                            onSelectPrecision = { precision ->
                                onSettingsIntent(
                                    SettingsIntent.SetModelPrecision(
                                        modelId = item.modelId,
                                        precision = precision,
                                        configurationLocked = locked,
                                    ),
                                )
                            },
                        )
                    }
                    Text(
                        text = stringResource(R.string.settings_ai_model_ocr_managed),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

@Composable
private fun ModelPrecisionEntryCard(
    item: ModelPrecisionItemUiState,
    wideColumns: Boolean,
    locked: Boolean,
    onSelectPrecision: (ModelPrecision) -> Unit,
    showBottomDivider: Boolean = false,
) {
    val colorScheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val isDark = colorScheme.surface.luminance() < 0.5f
    val dividerColor = colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.22f else 0.16f)
    val labelRes = when (item.modelId) {
        AiModelIds.COASTAL_SEG -> R.string.settings_ai_model_coastal_seg
        AiModelIds.FISH_DET -> R.string.settings_ai_model_fish_det
        AiModelIds.RETICLE_CLS -> R.string.settings_ai_model_reticle_cls
        AiModelIds.INLAND_SEG -> R.string.settings_ai_model_inland_seg
        AiModelIds.BEACH_SEG -> R.string.settings_ai_model_beach_seg
        AiModelIds.BEACHCOMBING_DET -> R.string.settings_ai_model_beachcombing_det
        AiModelIds.BEACHCOMBING_DET_CROP -> R.string.settings_ai_model_beachcombing_det_crop
        else -> null
    }
    val rawTitle = labelRes?.let { stringResource(it) } ?: item.modelId
    val cleanTitle = remember(rawTitle, item.modelId) {
        stripTrailingModelIdSuffix(rawTitle, item.modelId)
    }
    val textAlpha = if (locked) MaaDesignTokens.Alpha.disabledContent else 1f
    val cardShape = RoundedCornerShape(MaaTheme.style.radii.inner)

    val soleOrEffective = item.effectivePrecision ?: item.availablePrecisions.firstOrNull()
    val statusBadgeText = when {
        !item.isInstalled -> stringResource(R.string.settings_ai_precision_absent_badge)
        item.isSwitchable && soleOrEffective != null ->
            stringResource(R.string.settings_ai_precision_effective_badge, precisionLabel(soleOrEffective))
        soleOrEffective != null ->
            stringResource(R.string.settings_ai_precision_fixed_badge, precisionLabel(soleOrEffective))
        else -> stringResource(R.string.settings_ai_precision_absent_badge)
    }
    val statusBadgeTone = when {
        !item.isInstalled -> MaaTheme.palette.neutral
        item.isSwitchable -> MaaTheme.palette.info
        else -> MaaTheme.palette.success
    }

    val bodyContent: @Composable () -> Unit = {
        if (wideColumns) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(
                        horizontal = if (style.isArcFlatLedger) 0.dp else 12.dp,
                        vertical = 10.dp,
                    ),
                horizontalArrangement = Arrangement.spacedBy(12.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(
                    modifier = Modifier.weight(0.52f),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Text(
                        text = cleanTitle,
                        style = MaterialTheme.typography.titleSmall,
                        color = colorScheme.onSurface.copy(alpha = textAlpha),
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        ModelIdMonospaceTag(modelId = item.modelId)
                        if (item.isInstalled && item.activeVersionTag != null) {
                            MaaToneBadge(
                                text = if (item.versionFellBack) {
                                    stringResource(
                                        R.string.pond_edge_model_version_fallback_badge,
                                        item.activeVersionTag,
                                    )
                                } else {
                                    item.activeVersionTag
                                },
                                tone = if (item.versionFellBack) MaaTheme.palette.warning else MaaTheme.palette.info,
                            )
                        }
                        MaaToneBadge(text = statusBadgeText, tone = statusBadgeTone)
                    }
                    if (item.versionFellBack && item.activeVersionTag != null) {
                        Text(
                            text = stringResource(
                                R.string.pond_edge_model_version_fallback_notice,
                                item.activeVersionTag,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = colorScheme.tertiary.copy(alpha = textAlpha),
                        )
                    }
                    if (item.fallbackNotice) {
                        Text(
                            text = stringResource(R.string.settings_ai_precision_fallback_notice),
                            style = MaterialTheme.typography.bodySmall,
                            color = colorScheme.tertiary.copy(alpha = textAlpha),
                        )
                    }
                }
                Box(
                    modifier = Modifier.weight(0.48f),
                    contentAlignment = Alignment.CenterEnd,
                ) {
                    when {
                        !item.isInstalled -> Text(
                            text = stringResource(R.string.settings_ai_precision_absent_short),
                            style = MaterialTheme.typography.bodySmall,
                            color = colorScheme.onSurfaceVariant.copy(alpha = textAlpha),
                            textAlign = TextAlign.End,
                        )
                        item.isSwitchable -> {
                            val options = item.availablePrecisions.map { p -> p to precisionLabel(p) }
                            val selected = item.effectivePrecision ?: item.availablePrecisions.first()
                            MaaSingleChoiceFlow(
                                options = options,
                                selected = selected,
                                enabled = !locked,
                                onSelect = onSelectPrecision,
                            )
                        }
                        soleOrEffective != null -> Text(
                            text = stringResource(
                                R.string.settings_ai_precision_fixed_short,
                                precisionLabel(soleOrEffective),
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = colorScheme.onSurfaceVariant.copy(alpha = textAlpha),
                            textAlign = TextAlign.End,
                        )
                    }
                }
            }
        } else {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(
                        horizontal = if (style.isArcFlatLedger) 0.dp else 12.dp,
                        vertical = 10.dp,
                    ),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.Top,
                ) {
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(
                            text = cleanTitle,
                            style = MaterialTheme.typography.labelLarge.copy(fontWeight = FontWeight.Medium),
                            color = colorScheme.onSurface.copy(alpha = textAlpha),
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            ModelIdMonospaceTag(modelId = item.modelId)
                            if (item.isInstalled && item.activeVersionTag != null) {
                                MaaToneBadge(
                                    text = if (item.versionFellBack) {
                                        stringResource(
                                            R.string.pond_edge_model_version_fallback_badge,
                                            item.activeVersionTag,
                                        )
                                    } else {
                                        item.activeVersionTag
                                    },
                                    tone = if (item.versionFellBack) MaaTheme.palette.warning else MaaTheme.palette.info,
                                )
                            }
                        }
                    }
                    MaaToneBadge(text = statusBadgeText, tone = statusBadgeTone)
                }
                if (item.versionFellBack && item.activeVersionTag != null) {
                    Text(
                        text = stringResource(
                            R.string.pond_edge_model_version_fallback_notice,
                            item.activeVersionTag,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = colorScheme.tertiary.copy(alpha = textAlpha),
                    )
                }

                when {
                    !item.isInstalled -> Text(
                        text = stringResource(R.string.settings_ai_precision_absent),
                        style = MaterialTheme.typography.bodySmall,
                        color = colorScheme.onSurfaceVariant.copy(alpha = textAlpha),
                    )
                    item.isSwitchable -> {
                        if (!style.isArcFlatLedger) {
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(0.5.dp)
                                    .background(dividerColor),
                            )
                        }
                        val options = item.availablePrecisions.map { p -> p to precisionLabel(p) }
                        val selected = item.effectivePrecision ?: item.availablePrecisions.first()
                        MaaSingleChoiceFlow(
                            options = options,
                            selected = selected,
                            enabled = !locked,
                            onSelect = onSelectPrecision,
                        )
                    }
                    soleOrEffective != null -> Text(
                        text = stringResource(
                            R.string.settings_ai_precision_single_variant,
                            precisionLabel(soleOrEffective),
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = colorScheme.onSurfaceVariant.copy(alpha = textAlpha),
                    )
                }

                if (item.fallbackNotice) {
                    Text(
                        text = stringResource(R.string.settings_ai_precision_fallback_notice),
                        style = MaterialTheme.typography.bodySmall,
                        color = colorScheme.tertiary.copy(alpha = textAlpha),
                    )
                }
            }
        }
    }

    if (style.isArcFlatLedger) {
        // Arc 模式下消除「SettingsSection 卡片 -> 描边子卡片 -> Chip」三层套盒，改用 0.5dp 横线平铺行
        Column(modifier = Modifier.fillMaxWidth()) {
            bodyContent()
            if (showBottomDivider) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(style.layout.hairlineThickness)
                        .background(colorScheme.outlineVariant),
                )
            }
        }
    } else {
        Surface(
            shape = cardShape,
            color = colorScheme.surfaceContainerLow,
            border = cardBorderOf(colorScheme, style),
            modifier = Modifier
                .fillMaxWidth()
                .clip(cardShape),
        ) {
            bodyContent()
        }
    }
}

@Composable
private fun ModelIdMonospaceTag(modelId: String) {
    val shape = RoundedCornerShape(6.dp)
    Box(
        modifier = Modifier
            .clip(shape)
            .background(MaterialTheme.colorScheme.surfaceContainerHighest.copy(alpha = 0.72f))
            .padding(horizontal = 6.dp, vertical = 2.dp),
    ) {
        Text(
            text = modelId,
            style = MaterialTheme.typography.labelSmall.copy(
                fontFamily = FontFamily.Monospace,
                fontSize = 11.sp,
            ),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

private fun stripTrailingModelIdSuffix(rawTitle: String, modelId: String): String {
    val pattern = Regex("\\s*[(\\uFF08]" + Regex.escape(modelId) + "[)\\uFF09]\\s*$")
    return rawTitle.replace(pattern, "").trim().ifBlank { rawTitle }
}

@Composable
private fun precisionLabel(precision: ModelPrecision): String = stringResource(
    when (precision) {
        ModelPrecision.FP32, ModelPrecision.AUTO -> R.string.settings_ai_precision_fp32
        ModelPrecision.FP16 -> R.string.settings_ai_precision_fp16
        ModelPrecision.INT8 -> R.string.settings_ai_precision_int8
    },
)

/**
 * Collapsed Developer Mode drawer: hides the 51-slot manual anchor calibration override,
 * custom `resource.zip` hot-import, PI reinstall, dataset capture, verbose debug mode, and local MCP bridge
 * from regular users so zero manual calibration or tutorial is ever needed out of the box.
 */
@Composable
internal fun DeveloperModeSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onOpenMcpSettings: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val locked = state.configurationLocked
    val piCoordinator: PiInstallCoordinator = koinInject()
    val projectRepository: ProjectRepository = koinInject()
    val resourceManager: ResourceFileManager = koinInject()
    val runLauncher: RunLauncher = koinInject()

    var isCustomPack by remember { mutableStateOf(false) }
    var importing by remember { mutableStateOf(false) }
    var showReinstallConfirm by remember { mutableStateOf(false) }
    var showDebugConfirm by remember { mutableStateOf(false) }

    // Auto-expand developer drawer if user explicitly searches for a developer anchor.
    val devSearchReveal = anchorRevealToken(SettingAnchors.REINSTALL_PI)
        ?: anchorRevealToken(SettingAnchors.MCP_SETTINGS)
        ?: anchorRevealToken(SettingAnchors.DEBUG_MODE)
    LaunchedEffect(devSearchReveal) {
        if (devSearchReveal != null && !settingsState.developerModeEnabled) {
            onSettingsIntent(SettingsIntent.SetDeveloperModeEnabled(true))
        }
    }

    LaunchedEffect(settingsState.developerModeEnabled) {
        if (settingsState.developerModeEnabled) {
            isCustomPack = withContext(Dispatchers.IO) {
                ResourcePackManager.isCustomPackInstalled()
            }
        }
    }

    val importPackLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri == null || importing || locked) return@rememberLauncherForActivityResult
        importing = true
        scope.launch {
            try {
                // 持 RunLauncher.whenIdle 投递闸门完成资源替换与重载，杜绝与定时/浮窗起跑并发读写半替换 PI 根
                val result = runLauncher.whenIdle {
                    withContext(Dispatchers.IO) {
                        runCatching {
                            ResourcePackManager.importFromUri(
                                context = context,
                                uri = uri,
                                versionCode = BuildConfig.VERSION_CODE,
                                bundledManifestSha256 = resourceManager.bundledManifestSha256OrNull(),
                            )
                        }
                    }.also { outcome ->
                        if (outcome.isSuccess) {
                            piCoordinator.notifyCustomImported()
                            projectRepository.reload()
                        }
                    }
                }
                result.fold(
                    onSuccess = { info ->
                        onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                        isCustomPack = true
                        Toast.makeText(
                            context,
                            context.getString(R.string.settings_respack_import_success, info.fileCount),
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                    onFailure = { err ->
                        Toast.makeText(
                            context,
                            context.getString(R.string.settings_respack_import_failed, err.message.orEmpty()),
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                )
            } finally {
                importing = false
            }
        }
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_developer_mode),
        revealToken = sectionRevealToken(SettingsSections.MCP) ?: sectionRevealToken(SettingsSections.PI),
    ) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.settings_developer_mode_toggle_title),
            icon = MaaIcons.Debug,
            info = stringResource(R.string.settings_developer_mode_toggle_desc),
            checked = settingsState.developerModeEnabled,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetDeveloperModeEnabled(it)) },
        )

        AnimatedVisibility(visible = settingsState.developerModeEnabled) {
            Column {
                SettingSearchTarget(SettingAnchors.MCP_SETTINGS) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.mcp_settings_entry_title),
                        icon = MaaIcons.FrameworkVersion,
                        info = stringResource(R.string.mcp_settings_entry_desc),
                        onClick = onOpenMcpSettings,
                    )
                }
                SettingSearchTarget(SettingAnchors.DEBUG_MODE) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_debug_mode),
                        icon = MaaIcons.Debug,
                        info = stringResource(R.string.settings_debug_mode_desc),
                        checked = state.debugMode,
                        onCheckedChange = { enabled ->
                            if (enabled) showDebugConfirm = true
                            else onIntent(SessionIntent.SetDebugMode(false))
                        },
                    )
                }
                MaaSettingNavRow(
                    title = stringResource(R.string.settings_calibration_mode),
                    icon = Icons.Outlined.CropFree,
                    info = stringResource(R.string.settings_calibration_mode_override_desc),
                    onClick = { CalibrationActivity.launch(context) },
                )
                MaaSettingNavRow(
                    title = stringResource(R.string.settings_respack_import),
                    icon = Icons.Outlined.FolderZip,
                    info = stringResource(
                        if (isCustomPack) R.string.settings_respack_source_custom
                        else R.string.settings_respack_source_bundled,
                    ),
                    enabled = !locked && !importing,
                    onClick = { importPackLauncher.launch(arrayOf("application/zip", "application/octet-stream")) },
                )
                MaaSettingNavRow(
                    title = stringResource(R.string.settings_respack_restore),
                    icon = Icons.Outlined.Restore,
                    info = stringResource(R.string.settings_respack_restore_desc),
                    enabled = !locked && !importing,
                    onClick = {
                        isCustomPack = false
                        onIntent(SessionIntent.ReinstallPi)
                    },
                )
                SettingSearchTarget(SettingAnchors.REINSTALL_PI) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.pi_reinstall_title),
                        icon = MaaIcons.Reinstall,
                        info = stringResource(R.string.pi_reinstall_desc),
                        onClick = { showReinstallConfirm = true },
                    )
                }
            }
        }
    }

    if (showReinstallConfirm) {
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { showReinstallConfirm = false },
                title = { Text(stringResource(R.string.dialog_reinstall_pi_title)) },
                text = { Text(stringResource(R.string.dialog_reinstall_pi_message)) },
                confirmButton = {
                    TextButton(onClick = {
                        showReinstallConfirm = false
                        onIntent(SessionIntent.ReinstallPi)
                    }) { Text(stringResource(R.string.dialog_confirm)) }
                },
                dismissButton = {
                    TextButton(onClick = { showReinstallConfirm = false }) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }

    if (showDebugConfirm) {
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { showDebugConfirm = false },
                title = { Text(stringResource(R.string.dialog_enable_debug_title)) },
                text = { Text(stringResource(R.string.dialog_enable_debug_message)) },
                confirmButton = {
                    TextButton(onClick = {
                        showDebugConfirm = false
                        onIntent(SessionIntent.SetDebugMode(true))
                    }) { Text(stringResource(R.string.common_restart)) }
                },
                dismissButton = {
                    TextButton(onClick = { showDebugConfirm = false }) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}
