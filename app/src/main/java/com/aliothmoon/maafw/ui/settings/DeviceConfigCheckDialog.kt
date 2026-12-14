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
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Info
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
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.DeviceConfigEvaluator
import com.aliothmoon.maafw.runner.DeviceConfigReport
import com.aliothmoon.maafw.runner.DeviceConfigSnapshot
import com.aliothmoon.maafw.runner.DeviceConfigTier
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.noticeLazyScrollbar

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
                                    item(key = "official_baseline") {
                                        OfficialGameBaselineNoteCard()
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
                    if (!report.snapshot.hasReadableCpuFreq) {
                        Row(
                            verticalAlignment = Alignment.Top,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Info,
                                contentDescription = null,
                                tint = MaaTheme.palette.info.content,
                                modifier = Modifier
                                    .padding(top = 1.dp)
                                    .size(16.dp),
                            )
                            Text(
                                text = stringResource(R.string.device_check_freq_restricted_cap_note),
                                style = MaterialTheme.typography.bodySmall,
                                color = colorScheme.onSurfaceVariant,
                                modifier = Modifier.weight(1f),
                            )
                        }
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
    val cpuFreqText = if (snapshot.hasReadableCpuFreq) {
        val peak = CpuTopologyProbe.formatFreqMhz(snapshot.maxCoreFreqMhz)
        val headline = if (snapshot.socModel.isNotBlank()) {
            stringResource(R.string.device_check_metric_cpu_freq_with_soc_fmt, snapshot.socModel, peak)
        } else {
            stringResource(R.string.device_check_metric_cpu_freq_fmt, peak)
        }
        if (snapshot.cpuFreqClusterSummary.isNotBlank()) {
            "$headline\n${snapshot.cpuFreqClusterSummary}"
        } else {
            headline
        }
    } else {
        val restricted = stringResource(R.string.device_check_metric_freq_restricted)
        if (snapshot.socModel.isNotBlank()) {
            "${snapshot.socModel}\n$restricted"
        } else {
            restricted
        }
    }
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
        Triple(
            stringResource(R.string.device_check_metric_os),
            osText,
            snapshot.apiLevel < DeviceConfigEvaluator.MIN_VIRTUAL_DISPLAY_API,
        ),
        Triple(
            stringResource(R.string.device_check_metric_abi),
            abiText,
            !snapshot.has64BitAbi || snapshot.missingX8664ForIoApp,
        ),
        Triple(
            stringResource(R.string.device_check_metric_cpu),
            cpuText,
            snapshot.realCpuCores < DeviceConfigEvaluator.MIN_DUAL_MODEL_CORES,
        ),
        Triple(
            stringResource(R.string.device_check_metric_cpu_freq),
            cpuFreqText,
            snapshot.maxCoreFreqMhz in 1 until DeviceConfigEvaluator.RECOMMENDED_MIN_CPU_FREQ_MHZ,
        ),
        Triple(
            stringResource(R.string.device_check_metric_ram),
            ramText,
            snapshot.totalRamMb in 0L until DeviceConfigEvaluator.RECOMMENDED_MIN_TOTAL_RAM_MB ||
                snapshot.availRamMb in 0L until DeviceConfigEvaluator.RECOMMENDED_MIN_AVAIL_RAM_MB ||
                snapshot.systemLowMemory,
        ),
        Triple(
            stringResource(R.string.device_check_metric_storage),
            storageText,
            snapshot.freeStorageMb in 0L until DeviceConfigEvaluator.RECOMMENDED_MIN_STORAGE_MB,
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
private fun OfficialGameBaselineNoteCard() {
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
                .padding(horizontal = 12.dp, vertical = 9.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Info,
                    contentDescription = null,
                    tint = colorScheme.primary,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    text = stringResource(R.string.device_check_official_baseline_title),
                    style = MaterialTheme.typography.labelLarge.copy(fontWeight = FontWeight.SemiBold),
                    color = colorScheme.onSurface,
                )
            }
            Text(
                text = stringResource(R.string.device_check_official_baseline_body),
                style = MaterialTheme.typography.bodySmall,
                color = colorScheme.onSurfaceVariant,
            )
        }
    }
}

private val ALL_TIERS_ORDERED: List<DeviceConfigTier> = listOf(
    DeviceConfigTier.OPTIMAL,
    DeviceConfigTier.RECOMMENDED,
    DeviceConfigTier.MAY_HAVE_ISSUES,
    DeviceConfigTier.UNUSABLE,
)
