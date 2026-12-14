package com.aliothmoon.maafw.ui.settings

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.DeviceConfigIssue
import com.aliothmoon.maafw.runner.DeviceConfigIssueCode
import com.aliothmoon.maafw.runner.DeviceConfigIssueSeverity
import com.aliothmoon.maafw.runner.DeviceConfigSnapshot
import com.aliothmoon.maafw.runner.DeviceConfigTier
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import java.util.Locale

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
internal fun formatDeviceCpuFreq(freqMhz: Int): String = if (freqMhz <= 0) {
    stringResource(R.string.device_check_metric_freq_restricted)
} else {
    CpuTopologyProbe.formatFreqMhz(freqMhz)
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
    DeviceConfigIssueCode.CRITICALLY_LOW_CPU_FREQ ->
        stringResource(R.string.device_issue_cpu_freq_unusable, formatDeviceCpuFreq(snapshot.maxCoreFreqMhz))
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
    DeviceConfigIssueCode.LOW_CPU_FREQ ->
        stringResource(R.string.device_issue_cpu_freq_low, formatDeviceCpuFreq(snapshot.maxCoreFreqMhz))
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
