package com.aliothmoon.maafw.ui.stats

import android.widget.Toast
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.FishingHourlySnapshot
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaPromptDialog

/**
 * 统计页顶部的多账号切换栏：
 * - 多账号关闭时自动隐藏；
 * - 仅显示自定义别名或「账号 1 / 账号 2」，绝不展示明文 UID；
 * - 支持重命名与「移除账号」二次确认清理全部钓鱼/采集/图鉴分账数据（对齐上游 #731）。
 */
@Composable
internal fun AccountSwitcherBar(
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val registry by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val liveMetrics by LiveRunMetricsBus.state.collectAsStateWithLifecycle()
    val isRunActive = liveMetrics.runId != null
    val switchLockedMessage = stringResource(R.string.account_switch_locked_running)
    if (!registry.multiAccountEnabled) return

    var renamingTarget by remember { mutableStateOf<AccountProfileEntry?>(null) }
    var renameInput by remember { mutableStateOf("") }
    var removeStepOneTarget by remember { mutableStateOf<AccountProfileEntry?>(null) }
    var removeStepTwoTarget by remember { mutableStateOf<AccountProfileEntry?>(null) }

    val activeEntry = remember(registry.accounts, registry.activeAccountKey) {
        registry.accounts.firstOrNull { it.accountKey == registry.activeAccountKey }
    }
    val isUnrecognizedActive = registry.activeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY
    val unrecognizedLabel = stringResource(R.string.account_unrecognized_label)
    val removableTarget = activeEntry ?: if (isUnrecognizedActive) {
        AccountProfileEntry(
            accountKey = AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY,
            slotNumber = 0,
            alias = unrecognizedLabel,
        )
    } else {
        null
    }

    MaaCard(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.account_switcher_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                if (removableTarget != null) {
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        if (activeEntry != null) {
                            TextButton(
                                onClick = {
                                    renameInput = activeEntry.alias
                                    renamingTarget = activeEntry
                                },
                            ) {
                                Text(text = stringResource(R.string.account_rename_action))
                            }
                        }
                        TextButton(
                            enabled = !isRunActive,
                            onClick = { removeStepOneTarget = removableTarget },
                        ) {
                            Text(
                                text = stringResource(R.string.account_remove_action),
                                color = if (isRunActive) {
                                    MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.38f)
                                } else {
                                    MaterialTheme.colorScheme.error
                                },
                            )
                        }
                    }
                }
            }

            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                val onSelectAccount: (String) -> Unit = { targetKey ->
                    val switched = AccountScopedStatsBus.selectAccount(targetKey)
                    if (!switched && isRunActive && targetKey != registry.activeAccountKey) {
                        Toast.makeText(context, switchLockedMessage, Toast.LENGTH_SHORT).show()
                    }
                }
                MaaChoiceChip(
                    selected = registry.activeAccountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY,
                    onClick = { onSelectAccount(AccountScopedStats.DEFAULT_ACCOUNT_KEY) },
                    label = stringResource(R.string.account_default_label),
                )
                registry.accounts.forEach { entry ->
                    val label = entry.alias.ifBlank {
                        stringResource(R.string.account_slot_label_fmt, entry.slotNumber)
                    }
                    MaaChoiceChip(
                        selected = registry.activeAccountKey == entry.accountKey,
                        onClick = { onSelectAccount(entry.accountKey) },
                        label = label,
                    )
                }
                if (registry.hasUnrecognizedData ||
                    registry.activeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY
                ) {
                    MaaChoiceChip(
                        selected = registry.activeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY,
                        onClick = { onSelectAccount(AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY) },
                        label = stringResource(R.string.account_unrecognized_label),
                    )
                }
            }
        }
    }

    // 重命名弹窗
    renamingTarget?.let { target ->
        AlertDialog(
            onDismissRequest = { renamingTarget = null },
            title = { Text(text = stringResource(R.string.account_rename_dialog_title)) },
            text = {
                OutlinedTextField(
                    value = renameInput,
                    onValueChange = { if (it.length <= 24) renameInput = it },
                    singleLine = true,
                    label = { Text(text = stringResource(R.string.account_rename_placeholder)) },
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        AccountScopedStatsBus.renameAccount(target.accountKey, renameInput)
                        renamingTarget = null
                    },
                ) {
                    Text(text = stringResource(R.string.common_save))
                }
            },
            dismissButton = {
                TextButton(onClick = { renamingTarget = null }) {
                    Text(text = stringResource(R.string.dialog_cancel))
                }
            },
        )
    }

    // 移除账号第一步确认
    removeStepOneTarget?.let { target ->
        val displayName = target.alias.ifBlank {
            stringResource(R.string.account_slot_label_fmt, target.slotNumber)
        }
        MaaPromptDialog(
            title = stringResource(R.string.account_remove_step1_title),
            message = stringResource(R.string.account_remove_step1_msg, displayName),
            icon = MaaIcons.Delete,
            confirmText = stringResource(R.string.account_remove_continue),
            dismissText = stringResource(R.string.dialog_cancel),
            onConfirm = {
                removeStepOneTarget = null
                removeStepTwoTarget = target
            },
            onDismissRequest = { removeStepOneTarget = null },
        )
    }

    // 移除账号第二步不可逆确认（清理全部钓鱼/采集/图鉴数据）
    removeStepTwoTarget?.let { target ->
        val displayName = target.alias.ifBlank {
            stringResource(R.string.account_slot_label_fmt, target.slotNumber)
        }
        MaaPromptDialog(
            title = stringResource(R.string.account_remove_step2_title),
            message = stringResource(R.string.account_remove_step2_msg, displayName),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.account_remove_confirm_final),
            dismissText = stringResource(R.string.dialog_cancel),
            onConfirm = {
                removeStepTwoTarget = null
                if (AccountScopedStatsBus.removeAccount(target.accountKey)) {
                    Toast.makeText(context, R.string.account_removed_toast, Toast.LENGTH_SHORT).show()
                }
            },
            onDismissRequest = { removeStepTwoTarget = null },
        )
    }
}

/** 24 小时时段出鱼柱状图 + 最佳时段提示 + 最近钓获展示卡片。 */
@Composable
internal fun FishingHourlyAndLastCatchCard(
    modifier: Modifier = Modifier,
) {
    val hourly: FishingHourlySnapshot by AccountScopedStatsBus.hourlyState.collectAsStateWithLifecycle()
    val maxCount = remember(hourly.hourlyCounts) { hourly.hourlyCounts.maxOrNull()?.coerceAtLeast(1) ?: 1 }
    val totalHourly = remember(hourly.hourlyCounts) { hourly.hourlyCounts.sum() }

    if (totalHourly == 0 && hourly.lastCatch == null) return

    MaaCard(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.account_hourly_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                hourly.bestHour?.let { best ->
                    Text(
                        text = stringResource(R.string.account_hourly_best_fmt, best, hourly.bestHourCount),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
            }

            // 24 根时段柱状条（00..23 时）
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(68.dp),
                horizontalArrangement = Arrangement.spacedBy(2.dp),
                verticalAlignment = Alignment.Bottom,
            ) {
                for (hour in 0 until 24) {
                    val count = hourly.hourlyCounts.getOrNull(hour) ?: 0
                    val ratio = (count.toFloat() / maxCount.toFloat()).coerceIn(0f, 1f)
                    val isBest = hourly.bestHour == hour && count > 0
                    Column(
                        modifier = Modifier.weight(1f),
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.Bottom,
                    ) {
                        Box(
                            modifier = Modifier
                                .fillMaxWidth()
                                .height((ratio * 50f).coerceAtLeast(if (count > 0) 4f else 2f).dp)
                                .clip(RoundedCornerShape(topStart = 2.dp, topEnd = 2.dp))
                                .background(
                                    when {
                                        isBest -> MaterialTheme.colorScheme.primary
                                        count > 0 -> MaterialTheme.colorScheme.secondary.copy(alpha = 0.72f)
                                        else -> MaterialTheme.colorScheme.surfaceVariant
                                    },
                                ),
                        )
                        Spacer(modifier = Modifier.height(2.dp))
                        Text(
                            text = if (hour % 6 == 0) hour.toString().padStart(2, '0') else "",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                    }
                }
            }

            // 最近一条渔获
            hourly.lastCatch?.let { last ->
                Surface(
                    shape = RoundedCornerShape(8.dp),
                    color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.account_last_catch_label),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.sm))
                        Text(
                            text = buildString {
                                append(last.fishName)
                                if (last.isRadiant) append(" ✨")
                                if (last.isNew) append(" NEW")
                            },
                            style = MaterialTheme.typography.bodyMedium,
                            fontWeight = FontWeight.Medium,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }
        }
    }
}
