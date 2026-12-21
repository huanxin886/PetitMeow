package com.aliothmoon.maafw.ui.settings

import android.widget.Toast
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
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
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.stats.CastCalibrationEntry
import com.aliothmoon.maafw.stats.CastCalibrationRepository
import com.aliothmoon.maafw.stats.CastCalibrationSummary
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject

private sealed interface PendingCalibrationReset {
    data object All : PendingCalibrationReset
    data class ByStrategy(val strategy: String, val label: String) : PendingCalibrationReset
}

/**
 * 抛竿自适应倍率校准状态与重置抽屉行（对齐上游 PR #679）：
 * - 默认收起，行尾显示已学习条目数徽章，标题旁 `!` 图标可展开说明；
 * - 展开后展示各抛竿策略已学习的 kx / ky 倍率，支持按策略单独重置或一键重置全部。
 */
@Composable
internal fun CastCalibrationResetRow(locked: Boolean) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val runLauncher: RunLauncher = koinInject()

    var summary by remember { mutableStateOf(CastCalibrationSummary()) }
    var expanded by rememberSaveable { mutableStateOf(false) }
    var resetting by remember { mutableStateOf(false) }
    var pendingReset by remember { mutableStateOf<PendingCalibrationReset?>(null) }

    LaunchedEffect(locked) {
        summary = withContext(Dispatchers.IO) { CastCalibrationRepository.readSummary() }
    }

    MaaExpandableSettingRow(
        title = stringResource(R.string.calib_reset_title),
        expanded = expanded,
        onExpandedChange = { expanded = it },
        icon = Icons.Outlined.Tune,
        info = stringResource(R.string.calib_reset_info),
        badge = {
            MaaToneBadge(
                text = if (summary.isEmpty) {
                    stringResource(R.string.calib_reset_badge_none)
                } else {
                    stringResource(R.string.calib_reset_badge_count_fmt, summary.totalCount)
                },
                tone = if (summary.isEmpty) MaaTheme.palette.neutral else MaaTheme.palette.info,
            )
        },
    ) {
        if (summary.isEmpty) {
            Text(
                text = stringResource(R.string.calib_reset_empty),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                val grouped = remember(summary.entries) { summary.entries.groupBy { it.strategy } }
                grouped.forEach { (strategy, entries) ->
                    val strategyLabel = castStrategyDisplayLabel(strategy)
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(
                            modifier = Modifier.weight(1f),
                            verticalArrangement = Arrangement.spacedBy(2.dp),
                        ) {
                            Text(
                                text = "$strategyLabel (${entries.size})",
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            entries.forEach { entry ->
                                Text(
                                    text = formatCalibrationEntryLine(entry),
                                    style = MaterialTheme.typography.bodySmall,
                                    fontFamily = FontFamily.Monospace,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                        TextButton(
                            enabled = !locked && !resetting,
                            onClick = {
                                pendingReset = PendingCalibrationReset.ByStrategy(strategy, strategyLabel)
                            },
                        ) {
                            Text(stringResource(R.string.calib_reset_strategy_action))
                        }
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaOutlinedButton(
                        enabled = !locked && !resetting,
                        onClick = { pendingReset = PendingCalibrationReset.All },
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Restore,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                        Spacer(modifier = Modifier.width(6.dp))
                        Text(stringResource(R.string.calib_reset_all_action))
                    }
                    if (locked) {
                        Text(
                            text = stringResource(R.string.calib_reset_running_guard),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }
    }

    pendingReset?.let { target ->
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { pendingReset = null },
                title = {
                    Text(
                        text = when (target) {
                            PendingCalibrationReset.All -> stringResource(R.string.calib_reset_confirm_all_title)
                            is PendingCalibrationReset.ByStrategy -> stringResource(
                                R.string.calib_reset_confirm_strategy_title_fmt,
                                target.label,
                            )
                        },
                    )
                },
                text = {
                    Text(
                        text = when (target) {
                            PendingCalibrationReset.All -> stringResource(
                                R.string.calib_reset_confirm_all_msg_fmt,
                                summary.totalCount,
                            )
                            is PendingCalibrationReset.ByStrategy -> stringResource(
                                R.string.calib_reset_confirm_strategy_msg_fmt,
                                target.label,
                            )
                        },
                    )
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            pendingReset = null
                            if (locked || resetting) return@TextButton
                            resetting = true
                            scope.launch {
                                try {
                                    val outcome = runLauncher.whenIdle {
                                        withContext(Dispatchers.IO) {
                                            runCatching {
                                                val removed = when (target) {
                                                    PendingCalibrationReset.All ->
                                                        CastCalibrationRepository.resetAll()
                                                    is PendingCalibrationReset.ByStrategy ->
                                                        CastCalibrationRepository.resetByStrategy(target.strategy)
                                                }
                                                removed to CastCalibrationRepository.readSummary()
                                            }
                                        }
                                    }
                                    if (outcome.isFailure) {
                                        Toast.makeText(
                                            context,
                                            context.getString(R.string.calib_reset_failed),
                                            Toast.LENGTH_SHORT,
                                        ).show()
                                    } else {
                                        val (removed, refreshed) = outcome.getOrThrow()
                                        summary = refreshed
                                        val msg = when (target) {
                                            PendingCalibrationReset.All -> context.getString(
                                                R.string.calib_reset_done_all_fmt,
                                                removed,
                                            )
                                            is PendingCalibrationReset.ByStrategy -> context.getString(
                                                R.string.calib_reset_done_strategy_fmt,
                                                target.label,
                                                removed,
                                            )
                                        }
                                        Toast.makeText(context, msg, Toast.LENGTH_SHORT).show()
                                    }
                                } finally {
                                    resetting = false
                                }
                            }
                        },
                    ) {
                        Text(stringResource(R.string.dialog_confirm))
                    }
                },
                dismissButton = {
                    TextButton(onClick = { pendingReset = null }) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

@Composable
private fun castStrategyDisplayLabel(strategy: String): String = when (strategy) {
    "v034_classic" -> stringResource(R.string.calib_reset_strategy_v034_classic)
    "mobile_refined" -> stringResource(R.string.calib_reset_strategy_mobile_refined)
    "center_recheck" -> stringResource(R.string.calib_reset_strategy_center_recheck)
    "flick_cast" -> stringResource(R.string.calib_reset_strategy_flick_cast)
    "v037_fast_precise" -> stringResource(R.string.calib_reset_strategy_v037_fast_precise)
    "v040_adaptive" -> stringResource(R.string.calib_reset_strategy_v040_adaptive)
    else -> strategy
}

private fun formatCalibrationEntryLine(entry: CastCalibrationEntry): String {
    val kxStr = entry.kx?.let { String.format(Locale.US, "kx=%.2f", it) } ?: "kx=-"
    val kyStr = entry.ky?.let { String.format(Locale.US, "ky=%.2f", it) } ?: "ky=-"
    return "${entry.resolutionLabel} · $kxStr, $kyStr"
}
