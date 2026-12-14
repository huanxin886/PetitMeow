package com.aliothmoon.maafw.ui.settings

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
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
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material.icons.outlined.NotificationsOff
import androidx.compose.material.icons.outlined.PhonelinkSetup
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.runner.DeviceConfigIssue
import com.aliothmoon.maafw.runner.DeviceConfigIssueCode
import com.aliothmoon.maafw.runner.DeviceConfigIssueSeverity
import com.aliothmoon.maafw.runner.DeviceConfigReport
import com.aliothmoon.maafw.runner.DeviceConfigSnapshot
import com.aliothmoon.maafw.runner.DeviceConfigTier
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.noticeLazyScrollbar
import java.util.Locale

private val CheckDialogCorner = 24.dp
private val CheckDialogMaxWidth = 520.dp
private const val CheckDialogWidthFraction = 0.92f
private const val CheckDialogMaxHeightFraction = 0.84f
private val CheckDialogMinHeight = 320.dp
private val DialogButtonHeight = 44.dp
private val DialogButtonCorner = 12.dp
private val AccentBarWidth = 4.dp
private val TierAccentBarWidth = 3.5.dp
private val MetricRowGap = 8.dp
private val ScrimColor = Color.Black.copy(alpha = 0.62f)

@Composable
internal fun deviceTierTone(tier: DeviceConfigTier): MaaTone = when (tier) {
    DeviceConfigTier.OPTIMAL -> MaaTheme.palette.success
    DeviceConfigTier.RECOMMENDED -> MaaTheme.palette.info
    DeviceConfigTier.MAY_HAVE_ISSUES -> MaaTheme.palette.warning
    DeviceConfigTier.UNUSABLE -> MaaTone(
        content = MaterialTheme.colorScheme.error,
        container = MaterialTheme.colorScheme.errorContainer,
    )
}

@Composable
internal fun deviceTierLabel(tier: DeviceConfigTier): String = stringResource(
    when (tier) {
        DeviceConfigTier.OPTIMAL -> R.string.device_tier_optimal
        DeviceConfigTier.RECOMMENDED -> R.string.device_tier_recommended
        DeviceConfigTier.MAY_HAVE_ISSUES -> R.string.device_tier_may_have_issues
        DeviceConfigTier.UNUSABLE -> R.string.device_tier_unusable
    },
)

@Composable
internal fun deviceTierSummary(tier: DeviceConfigTier): String = stringResource(
    when (tier) {
        DeviceConfigTier.OPTIMAL -> R.string.device_tier_optimal_summary
        DeviceConfigTier.RECOMMENDED -> R.string.device_tier_recommended_summary
        DeviceConfigTier.MAY_HAVE_ISSUES -> R.string.device_tier_may_have_issues_summary
        DeviceConfigTier.UNUSABLE -> R.string.device_tier_unusable_summary
    },
)

@Composable
internal fun deviceTierCriteria(tier: DeviceConfigTier): String = stringResource(
    when (tier) {
        DeviceConfigTier.OPTIMAL -> R.string.device_tier_criteria_optimal
        DeviceConfigTier.RECOMMENDED -> R.string.device_tier_criteria_recommended
        DeviceConfigTier.MAY_HAVE_ISSUES -> R.string.device_tier_criteria_may_have_issues
        DeviceConfigTier.UNUSABLE -> R.string.device_tier_criteria_unusable
    },
)

@Composable
internal fun formatDeviceMiB(mb: Long): String = when {
    mb < 0L -> stringResource(R.string.device_check_metric_unknown)
    mb < 1_024L -> "$mb MiB"
    else -> String.format(Locale.US, "%.1f GiB", mb / 1024.0)
}

@Composable
internal fun deviceBackendDisplayName(backend: RemoteBackend): String = stringResource(
    when (backend) {
        RemoteBackend.SHIZUKU -> R.string.backend_shizuku
        RemoteBackend.ROOT -> R.string.backend_root
        RemoteBackend.ACCESSIBILITY -> R.string.backend_accessibility
    },
)

@Composable
internal fun deviceBackendStatusText(snapshot: DeviceConfigSnapshot): String {
    if (snapshot.configuredBackend == RemoteBackend.ACCESSIBILITY) {
        return stringResource(R.string.device_check_backend_accessibility)
    }
    val name = deviceBackendDisplayName(snapshot.configuredBackend)
    return when {
        !snapshot.backendAvailable -> stringResource(R.string.device_check_backend_unavailable, name)
        snapshot.backendGranted || snapshot.serviceConnected -> stringResource(R.string.device_check_backend_ready, name)
        else -> stringResource(R.string.device_check_backend_installed_ungranted, name)
    }
}

@Composable
internal fun deviceIssueText(issue: DeviceConfigIssue, snapshot: DeviceConfigSnapshot): String = when (issue.code) {
    DeviceConfigIssueCode.API_BELOW_MIN ->
        stringResource(R.string.device_issue_api_below_min, snapshot.apiLevel)
    DeviceConfigIssueCode.UNSUPPORTED_32BIT_ABI ->
        stringResource(
            R.string.device_issue_abi_32bit,
            snapshot.supportedAbis.joinToString(", ").ifBlank { stringResource(R.string.device_check_metric_unknown) },
        )
    DeviceConfigIssueCode.EMULATOR_MISSING_X86_64_LIBS ->
        stringResource(R.string.device_issue_emulator_x86_64)
    DeviceConfigIssueCode.SINGLE_CORE_CPU ->
        stringResource(R.string.device_issue_single_core, snapshot.realCpuCores)
    DeviceConfigIssueCode.CRITICALLY_LOW_TOTAL_RAM ->
        stringResource(R.string.device_issue_ram_unusable, formatDeviceMiB(snapshot.totalRamMb))
    DeviceConfigIssueCode.CRITICALLY_LOW_STORAGE ->
        stringResource(R.string.device_issue_storage_unusable, formatDeviceMiB(snapshot.freeStorageMb))
    DeviceConfigIssueCode.RESOURCE_PACK_FAILED ->
        stringResource(R.string.device_issue_resource_broken)
    DeviceConfigIssueCode.API_NO_VIRTUAL_DISPLAY ->
        stringResource(R.string.device_issue_api_no_vd)
    DeviceConfigIssueCode.LOW_CPU_CORES_SERIAL_ONLY ->
        stringResource(R.string.device_issue_low_cores_serial, snapshot.realCpuCores)
    DeviceConfigIssueCode.TIGHT_TOTAL_RAM ->
        stringResource(R.string.device_issue_ram_tight, formatDeviceMiB(snapshot.totalRamMb))
    DeviceConfigIssueCode.LOW_AVAILABLE_RAM ->
        stringResource(R.string.device_issue_avail_ram_low, formatDeviceMiB(snapshot.availRamMb))
    DeviceConfigIssueCode.LOW_STORAGE_HEADROOM ->
        stringResource(R.string.device_issue_storage_tight, formatDeviceMiB(snapshot.freeStorageMb))
    DeviceConfigIssueCode.HARDWARE_PROBE_INCOMPLETE ->
        stringResource(R.string.device_issue_probe_incomplete)
    DeviceConfigIssueCode.ACCESSIBILITY_BACKEND_DEGRADED ->
        stringResource(R.string.device_issue_accessibility_degraded)
    DeviceConfigIssueCode.PRIVILEGED_BACKEND_UNAVAILABLE ->
        stringResource(R.string.device_issue_privileged_unavailable, deviceBackendDisplayName(snapshot.configuredBackend))
    DeviceConfigIssueCode.RESOURCE_PACK_INITIALIZING ->
        stringResource(R.string.device_issue_resource_initializing)
    DeviceConfigIssueCode.VISION_MODELS_MISSING ->
        stringResource(
            R.string.device_issue_models_missing,
            snapshot.installedModelsCount,
            snapshot.totalManagedModels,
        )
}

@Composable
internal fun dialogSubtleDividerColor(): Color {
    val scheme = MaterialTheme.colorScheme
    val isDark = scheme.surface.luminance() < 0.5f
    return scheme.onSurfaceVariant.copy(alpha = if (isDark) 0.22f else 0.16f)
}

/**
 * 设置页「检查本机配置」实测详情与四档硬件标准弹窗。
 */
@Composable
internal fun DeviceConfigCheckDialog(
    report: DeviceConfigReport?,
    suppressDeviceConfigWarning: Boolean,
    onRecheck: () -> Unit,
    onResetSuppressWarning: () -> Unit,
    onDismiss: () -> Unit,
) {
    OpaqueTheme {
        val colorScheme = MaterialTheme.colorScheme
        val isDark = colorScheme.surface.luminance() < 0.5f
        val cardColor = if (isDark) colorScheme.surfaceContainerHigh else colorScheme.surfaceContainerLowest
        val dividerColor = dialogSubtleDividerColor()
        val listState = rememberLazyListState()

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
                        .background(ScrimColor)
                        .clickable(
                            interactionSource = remember { MutableInteractionSource() },
                            indication = null,
                            onClick = onDismiss,
                        ),
                )
                BoxWithConstraints(
                    modifier = Modifier
                        .fillMaxSize()
                        .systemBarsPadding(),
                    contentAlignment = Alignment.Center,
                ) {
                    val dialogMaxHeight = (maxHeight * CheckDialogMaxHeightFraction)
                        .coerceAtLeast(CheckDialogMinHeight)
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth(CheckDialogWidthFraction)
                            .widthIn(max = CheckDialogMaxWidth)
                            .heightIn(max = dialogMaxHeight),
                        shape = RoundedCornerShape(CheckDialogCorner),
                        color = cardColor,
                        tonalElevation = 0.dp,
                        shadowElevation = if (isDark) 20.dp else 16.dp,
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 20.dp, vertical = 18.dp),
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.PhonelinkSetup,
                                    contentDescription = null,
                                    tint = colorScheme.primary,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.rowLeading),
                                )
                                Text(
                                    text = stringResource(R.string.device_check_dialog_title),
                                    style = MaterialTheme.typography.titleLarge.copy(
                                        fontSize = 19.sp,
                                        lineHeight = 25.sp,
                                        fontWeight = FontWeight.Bold,
                                    ),
                                    color = colorScheme.onSurface,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }

                            Spacer(Modifier.height(12.dp))
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(1.dp)
                                    .background(dividerColor),
                            )
                            Spacer(Modifier.height(12.dp))

                            if (report == null) {
                                Column(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .heightIn(min = 160.dp)
                                        .padding(vertical = 28.dp),
                                    horizontalAlignment = Alignment.CenterHorizontally,
                                    verticalArrangement = Arrangement.spacedBy(12.dp, Alignment.CenterVertically),
                                ) {
                                    CircularProgressIndicator(
                                        modifier = Modifier.size(28.dp),
                                        strokeWidth = MaaDesignTokens.Border.spinner,
                                    )
                                    Text(
                                        text = stringResource(R.string.settings_device_config_checking),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = colorScheme.onSurfaceVariant,
                                    )
                                }
                            } else {
                                LazyColumn(
                                    state = listState,
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .weight(1f, fill = false)
                                        .noticeLazyScrollbar(listState),
                                    verticalArrangement = Arrangement.spacedBy(12.dp),
                                    contentPadding = PaddingValues(end = 6.dp, bottom = 4.dp),
                                ) {
                                    item(key = "overview") {
                                        DeviceTierOverviewCard(report = report)
                                    }
                                    item(key = "metrics") {
                                        DeviceMeasuredMetricsCard(snapshot = report.snapshot)
                                    }
                                    item(key = "warning_status") {
                                        WarningSuppressionStatusCard(
                                            suppressed = suppressDeviceConfigWarning,
                                            onReset = onResetSuppressWarning,
                                        )
                                    }
                                    item(key = "tier_header") {
                                        Text(
                                            text = stringResource(R.string.device_check_section_tiers),
                                            style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.SemiBold),
                                            color = colorScheme.onSurface,
                                            modifier = Modifier.padding(top = 2.dp),
                                        )
                                    }
                                    items(
                                        count = ALL_TIERS_ORDERED.size,
                                        key = { idx -> "tier_${ALL_TIERS_ORDERED[idx].name}" },
                                    ) { idx ->
                                        val tier = ALL_TIERS_ORDERED[idx]
                                        TierReferenceCard(
                                            tier = tier,
                                            isCurrent = tier == report.tier,
                                        )
                                    }
                                }
                            }

                            Spacer(Modifier.height(14.dp))
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(1.dp)
                                    .background(dividerColor),
                            )
                            Spacer(Modifier.height(14.dp))

                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                MaaOutlinedButton(
                                    onClick = onRecheck,
                                    shape = RoundedCornerShape(DialogButtonCorner),
                                    border = BorderStroke(
                                        1.dp,
                                        colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.30f else 0.26f),
                                    ),
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(DialogButtonHeight),
                                ) {
                                    Text(
                                        text = stringResource(R.string.device_check_recheck),
                                        style = MaterialTheme.typography.labelLarge,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                MaaButton(
                                    onClick = onDismiss,
                                    shape = RoundedCornerShape(DialogButtonCorner),
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(DialogButtonHeight),
                                ) {
                                    Text(
                                        text = stringResource(R.string.dialog_ok),
                                        style = MaterialTheme.typography.labelLarge,
                                        maxLines = 1,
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

@Composable
private fun DeviceTierOverviewCard(report: DeviceConfigReport) {
    val colorScheme = MaterialTheme.colorScheme
    val tone = deviceTierTone(report.tier)
    val cardShape = RoundedCornerShape(MaaTheme.style.radii.inner)

    // 先 clip 圆角再铺底与左侧语义强调条，彻底防止圆角溢出
    Surface(
        shape = cardShape,
        color = colorScheme.surfaceContainerLow,
        border = cardBorderOf(colorScheme, MaaTheme.style),
        modifier = Modifier
            .fillMaxWidth()
            .clip(cardShape),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Min),
        ) {
            Box(
                modifier = Modifier
                    .width(AccentBarWidth)
                    .fillMaxHeight()
                    .background(tone.content),
            )
            Column(
                modifier = Modifier
                    .weight(1f)
                    .padding(horizontal = 12.dp, vertical = 10.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaToneBadge(
                        text = deviceTierLabel(report.tier),
                        tone = tone,
                    )
                }
                Text(
                    text = deviceTierSummary(report.tier),
                    style = MaterialTheme.typography.bodySmall,
                    color = colorScheme.onSurfaceVariant,
                )
                if (report.issues.isEmpty()) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.CheckCircle,
                            contentDescription = null,
                            tint = MaaTheme.palette.success.content,
                            modifier = Modifier.size(16.dp),
                        )
                        Text(
                            text = stringResource(R.string.device_check_no_issues),
                            style = MaterialTheme.typography.bodySmall,
                            color = colorScheme.onSurface,
                        )
                    }
                } else {
                    Text(
                        text = stringResource(R.string.device_check_section_issues),
                        style = MaterialTheme.typography.labelMedium.copy(fontWeight = FontWeight.SemiBold),
                        color = colorScheme.onSurface,
                    )
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        report.issues.forEach { issue ->
                            DeviceIssueBulletRow(issue = issue, snapshot = report.snapshot)
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun DeviceMeasuredMetricsCard(snapshot: DeviceConfigSnapshot) {
    val colorScheme = MaterialTheme.colorScheme
    val cardShape = RoundedCornerShape(MaaTheme.style.radii.inner)
    val dividerColor = dialogSubtleDividerColor()

    val osText = stringResource(
        R.string.device_check_metric_os_fmt,
        snapshot.androidRelease.ifBlank { "?" },
        snapshot.apiLevel,
    )
    val abiRaw = snapshot.supportedAbis.joinToString(", ")
        .ifBlank { stringResource(R.string.device_check_metric_unknown) }
    val abiText = if (snapshot.missingX8664ForIoApp) {
        stringResource(R.string.device_check_metric_abi_emulator_missing, abiRaw)
    } else {
        abiRaw
    }
    val cpuText = stringResource(
        if (snapshot.supportsParallelDualModel) {
            R.string.device_check_metric_cpu_parallel_fmt
        } else {
            R.string.device_check_metric_cpu_serial_fmt
        },
        snapshot.realCpuCores,
        snapshot.maxAllowedThreads,
    )
    val ramText = if (snapshot.totalRamMb < 0L && snapshot.availRamMb < 0L) {
        stringResource(R.string.device_check_metric_unknown)
    } else {
        stringResource(
            R.string.device_check_metric_ram_fmt,
            formatDeviceMiB(snapshot.totalRamMb),
            formatDeviceMiB(snapshot.availRamMb),
        )
    }
    val storageText = if (snapshot.freeStorageMb < 0L) {
        stringResource(R.string.device_check_metric_unknown)
    } else {
        stringResource(R.string.device_check_metric_storage_fmt, formatDeviceMiB(snapshot.freeStorageMb))
    }
    val backendText = deviceBackendStatusText(snapshot)
    val modelsText = when {
        snapshot.piInstallFailed -> stringResource(R.string.device_check_metric_models_failed)
        snapshot.piInitializing -> stringResource(R.string.device_check_metric_models_init)
        else -> stringResource(
            R.string.device_check_metric_models_fmt,
            snapshot.installedModelsCount,
            snapshot.totalManagedModels,
        )
    }

    val rows = listOf(
        Triple(stringResource(R.string.device_check_metric_os), osText, snapshot.apiLevel <= 28),
        Triple(
            stringResource(R.string.device_check_metric_abi),
            abiText,
            !snapshot.has64BitAbi || snapshot.missingX8664ForIoApp,
        ),
        Triple(stringResource(R.string.device_check_metric_cpu), cpuText, snapshot.realCpuCores <= 3),
        Triple(
            stringResource(R.string.device_check_metric_ram),
            ramText,
            snapshot.totalRamMb in 0L until 5_120L ||
                snapshot.availRamMb in 0L until 1_024L ||
                snapshot.systemLowMemory,
        ),
        Triple(
            stringResource(R.string.device_check_metric_storage),
            storageText,
            snapshot.freeStorageMb in 0L until 2_048L,
        ),
        Triple(
            stringResource(R.string.device_check_metric_backend),
            backendText,
            snapshot.configuredBackend == RemoteBackend.ACCESSIBILITY || !snapshot.backendAvailable,
        ),
        Triple(
            stringResource(R.string.device_check_metric_models),
            modelsText,
            snapshot.piInstallFailed ||
                snapshot.piInitializing ||
                (snapshot.totalManagedModels > 0 && snapshot.installedModelsCount < snapshot.totalManagedModels),
        ),
    )

    Surface(
        shape = cardShape,
        color = colorScheme.surfaceContainerLow,
        border = cardBorderOf(colorScheme, MaaTheme.style),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalArrangement = Arrangement.spacedBy(MetricRowGap),
        ) {
            Text(
                text = stringResource(R.string.device_check_section_metrics),
                style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.SemiBold),
                color = colorScheme.onSurface,
            )
            rows.forEachIndexed { idx, (label, value, highlightWarn) ->
                if (idx > 0) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(0.5.dp)
                            .background(dividerColor),
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                    verticalAlignment = Alignment.Top,
                ) {
                    Text(
                        text = label,
                        style = MaterialTheme.typography.bodySmall,
                        color = colorScheme.onSurfaceVariant,
                        modifier = Modifier.weight(0.38f),
                    )
                    Text(
                        text = value,
                        style = MaterialTheme.typography.bodySmall.copy(
                            fontFeatureSettings = "tnum",
                            fontWeight = if (highlightWarn) FontWeight.Medium else FontWeight.Normal,
                        ),
                        color = if (highlightWarn) MaaTheme.palette.warning.content else colorScheme.onSurface,
                        textAlign = TextAlign.End,
                        modifier = Modifier.weight(0.62f),
                    )
                }
            }
        }
    }
}

@Composable
private fun WarningSuppressionStatusCard(
    suppressed: Boolean,
    onReset: () -> Unit,
) {
    val colorScheme = MaterialTheme.colorScheme
    val cardShape = RoundedCornerShape(MaaTheme.style.radii.inner)

    Surface(
        shape = cardShape,
        color = colorScheme.surfaceContainerLow,
        border = cardBorderOf(colorScheme, MaaTheme.style),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Icon(
                    imageVector = if (suppressed) {
                        Icons.Outlined.NotificationsOff
                    } else {
                        Icons.Outlined.NotificationsActive
                    },
                    contentDescription = null,
                    tint = if (suppressed) MaaTheme.palette.warning.content else colorScheme.primary,
                    modifier = Modifier.size(18.dp),
                )
                Text(
                    text = stringResource(
                        if (suppressed) {
                            R.string.device_check_suppress_active
                        } else {
                            R.string.device_check_suppress_inactive
                        },
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = colorScheme.onSurface,
                    modifier = Modifier.weight(1f),
                )
            }
            if (suppressed) {
                MaaOutlinedButton(
                    onClick = onReset,
                    shape = RoundedCornerShape(10.dp),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = stringResource(R.string.device_check_reset_warning),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }
    }
}

@Composable
private fun TierReferenceCard(
    tier: DeviceConfigTier,
    isCurrent: Boolean,
) {
    val colorScheme = MaterialTheme.colorScheme
    val tone = deviceTierTone(tier)
    val cardShape = RoundedCornerShape(MaaTheme.style.radii.inner)

    Surface(
        shape = cardShape,
        color = if (isCurrent) tone.container.copy(alpha = 0.28f) else colorScheme.surfaceContainerLow,
        border = if (isCurrent) BorderStroke(1.dp, tone.content.copy(alpha = 0.55f)) else cardBorderOf(colorScheme, MaaTheme.style),
        modifier = Modifier
            .fillMaxWidth()
            .clip(cardShape),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Min),
        ) {
            Box(
                modifier = Modifier
                    .width(TierAccentBarWidth)
                    .fillMaxHeight()
                    .background(tone.content),
            )
            Column(
                modifier = Modifier
                    .weight(1f)
                    .padding(horizontal = 12.dp, vertical = 9.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        text = deviceTierLabel(tier),
                        style = MaterialTheme.typography.labelLarge.copy(fontWeight = FontWeight.SemiBold),
                        color = colorScheme.onSurface,
                        modifier = Modifier.weight(1f, fill = false),
                    )
                    if (isCurrent) {
                        MaaToneBadge(
                            text = stringResource(R.string.device_tier_current_tag),
                            tone = tone,
                        )
                    }
                }
                Text(
                    text = deviceTierCriteria(tier),
                    style = MaterialTheme.typography.bodySmall,
                    color = colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
internal fun DeviceIssueBulletRow(
    issue: DeviceConfigIssue,
    snapshot: DeviceConfigSnapshot,
) {
    val dotColor = if (issue.severity == DeviceConfigIssueSeverity.BLOCKING) {
        MaterialTheme.colorScheme.error
    } else {
        MaaTheme.palette.warning.content
    }
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalAlignment = Alignment.Top,
    ) {
        Box(
            modifier = Modifier
                .padding(top = 6.dp)
                .size(MaaDesignTokens.IconSize.dotSm)
                .clip(CircleShape)
                .background(dotColor),
        )
        Text(
            text = deviceIssueText(issue = issue, snapshot = snapshot),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier.weight(1f),
        )
    }
}

private val ALL_TIERS_ORDERED: List<DeviceConfigTier> = listOf(
    DeviceConfigTier.OPTIMAL,
    DeviceConfigTier.RECOMMENDED,
    DeviceConfigTier.MAY_HAVE_ISSUES,
    DeviceConfigTier.UNUSABLE,
)
