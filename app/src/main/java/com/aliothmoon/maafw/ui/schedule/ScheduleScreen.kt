package com.aliothmoon.maafw.ui.schedule

import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Alarm
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.History
import androidx.compose.material.icons.outlined.LockOpen
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.schedule.ScheduleConfigurationOption
import com.aliothmoon.maafw.schedule.ScheduleHealthIssue
import com.aliothmoon.maafw.schedule.ScheduleIntent
import com.aliothmoon.maafw.schedule.ScheduleRow
import com.aliothmoon.maafw.schedule.ScheduleStrategy
import com.aliothmoon.maafw.schedule.ScheduleUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaCardSurface
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSwitch
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable

/**
 * Zero-tutorial Schedule tab: single-sentence natural-language rule cards, live relative countdown,
 * and self-explanatory scenario guard controls without requiring users to decipher icon-only submenus.
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun ScheduleScreen(
    state: ScheduleUiState,
    onIntent: (ScheduleIntent) -> Unit,
    onEdit: (String?) -> Unit,
    onOpenLog: () -> Unit,
    onFixIssue: (ScheduleHealthIssue) -> Unit,
    onOpenWakeUnlock: () -> Unit,
    onOpenAppBlacklist: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val configNameMap = remember(state.configurations) {
        state.configurations.associate { it.id to it.name }
    }

    ScheduleSetupWizard(
        pending = state.setupWizard,
        backend = state.backend,
        onFix = onFixIssue,
        onDismiss = { onIntent(ScheduleIntent.DismissSetupWizard) },
    )
    state.autoStartPrompt?.let { target ->
        ScheduleAutoStartPrompt(
            target = target,
            onDismiss = { never -> onIntent(ScheduleIntent.DismissAutoStartPrompt(never)) },
        )
    }

    Column(modifier = modifier.fillMaxSize()) {
        TopAppBar(
            title = {
                Text(
                    text = stringResource(R.string.schedule_title),
                    style = MaterialTheme.typography.headlineMedium,
                    fontWeight = FontWeight.SemiBold,
                )
            },
            actions = {
                if (state.exactAlarmConfigurable) {
                    IconButton(
                        onClick = { onIntent(ScheduleIntent.RequestExactAlarmPermission) },
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Alarm,
                            contentDescription = stringResource(R.string.schedule_exact_alarm_settings),
                        )
                    }
                }
                IconButton(onClick = { onEdit(null) }) {
                    Icon(
                        imageVector = Icons.Outlined.Add,
                        contentDescription = stringResource(R.string.schedule_add),
                    )
                }
            },
            windowInsets = WindowInsets(0, 0, 0, 0),
            colors = TopAppBarDefaults.topAppBarColors(
                containerColor = MaterialTheme.colorScheme.background,
                titleContentColor = MaterialTheme.colorScheme.onBackground,
                actionIconContentColor = MaterialTheme.colorScheme.primary,
            ),
        )
        LazyColumn(
            modifier = Modifier.weight(1f),
            contentPadding = PaddingValues(
                start = MaaDesignTokens.Spacing.lg,
                end = MaaDesignTokens.Spacing.lg,
                bottom = MaaDesignTokens.Spacing.lg,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            item(key = "scenario_quick_bar") {
                ScheduleScenarioActionStrip(
                    onAddRule = { onEdit(null) },
                    onOpenWakeUnlock = onOpenWakeUnlock,
                    onOpenAppBlacklist = onOpenAppBlacklist,
                    onOpenLog = onOpenLog,
                )
            }
            if (state.runMode == RunMode.FOREGROUND) {
                item(key = "foreground") {
                    ForegroundModeCard()
                }
            }
            if (state.healthIssues.isNotEmpty()) {
                item(key = "health") {
                    ScheduleHealthCard(
                        issues = state.healthIssues,
                        backend = state.backend,
                        onFix = onFixIssue,
                    )
                }
            }
            if (state.rows.isEmpty()) {
                item(key = "empty") {
                    ScheduleEmptyState(
                        if (state.healthIssues.isEmpty()) {
                            Modifier.fillParentMaxSize()
                        } else {
                            Modifier.padding(vertical = MaaDesignTokens.Spacing.xl)
                        },
                    )
                }
            } else {
                items(state.rows, key = { it.strategy.id }) { row ->
                    val configName = configNameMap[row.strategy.runConfigurationId]
                    ScheduleRowCard(
                        row = row,
                        boundConfigName = configName,
                        runMode = state.runMode,
                        globalCloseApp = state.globalCloseAppAfterTask,
                        onClick = { onEdit(row.strategy.id) },
                        onToggle = { onIntent(ScheduleIntent.SetEnabled(row.strategy.id, it)) },
                    )
                }
            }
        }
    }
}

@Composable
private fun ScheduleScenarioActionStrip(
    onAddRule: () -> Unit,
    onOpenWakeUnlock: () -> Unit,
    onOpenAppBlacklist: () -> Unit,
    onOpenLog: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState()),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        MaaOutlinedButton(onClick = onAddRule) {
            Icon(Icons.Outlined.Add, contentDescription = null)
            Text(
                text = "新建定时规则",
                style = MaterialTheme.typography.labelMedium,
                modifier = Modifier.padding(start = MaaDesignTokens.Spacing.xxs),
            )
        }
        MaaOutlinedButton(onClick = onOpenWakeUnlock) {
            Icon(Icons.Outlined.LockOpen, contentDescription = null)
            Text(
                text = "熄屏唤醒解锁",
                style = MaterialTheme.typography.labelMedium,
                modifier = Modifier.padding(start = MaaDesignTokens.Spacing.xxs),
            )
        }
        MaaOutlinedButton(onClick = onOpenAppBlacklist) {
            Icon(Icons.Outlined.Block, contentDescription = null)
            Text(
                text = "玩手机时避让",
                style = MaterialTheme.typography.labelMedium,
                modifier = Modifier.padding(start = MaaDesignTokens.Spacing.xxs),
            )
        }
        MaaOutlinedButton(onClick = onOpenLog) {
            Icon(Icons.Outlined.History, contentDescription = null)
            Text(
                text = stringResource(R.string.schedule_log_title),
                style = MaterialTheme.typography.labelMedium,
                modifier = Modifier.padding(start = MaaDesignTokens.Spacing.xxs),
            )
        }
    }
}

@Composable
private fun ForegroundModeCard(modifier: Modifier = Modifier) {
    MaaCard(
        modifier = modifier,
        title = stringResource(R.string.schedule_foreground_reminder_title),
    ) {
        Text(
            text = stringResource(R.string.schedule_foreground_reminder_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ScheduleRowCard(
    row: ScheduleRow,
    boundConfigName: String?,
    runMode: RunMode,
    globalCloseApp: Boolean,
    onClick: () -> Unit,
    onToggle: (Boolean) -> Unit,
) {
    val strategy = row.strategy
    val timingPhrase = strategy.asUiText().asString()
    val sentenceSummary = remember(timingPhrase, boundConfigName, strategy, globalCloseApp) {
        buildNaturalScheduleSentence(
            timingPhrase = timingPhrase,
            configName = boundConfigName,
            strategy = strategy,
            globalCloseApp = globalCloseApp,
        )
    }
    val guardPills = remember(strategy, runMode) {
        buildScenarioGuardPills(strategy, runMode)
    }

    MaaCardSurface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = MaterialTheme.shapes.medium, onClick = onClick),
    ) {
        Row(
            modifier = Modifier.padding(MaaDesignTokens.Card.innerPadding),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                if (strategy.name.isNotBlank()) {
                    Text(
                        text = strategy.name,
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                Text(
                    text = sentenceSummary,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Medium,
                )
                if (guardPills.isNotEmpty()) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                    ) {
                        for (pill in guardPills) {
                            MaaToneBadge(text = pill, tone = MaaTheme.palette.neutral)
                        }
                    }
                }
                NextTriggerLine(row)
            }
            MaaSwitch(checked = strategy.enabled, onCheckedChange = onToggle)
        }
    }
}

internal fun buildNaturalScheduleSentence(
    timingPhrase: String,
    configName: String?,
    strategy: ScheduleStrategy,
    globalCloseApp: Boolean,
): String {
    val targetLabel = configName?.takeIf { it.isNotBlank() } ?: "未绑定方案"
    val finishActions = mutableListOf<String>()
    if (globalCloseApp || strategy.closeAppAfterTask) {
        finishActions += "关闭游戏"
    }
    if (strategy.autoSleepAfterTask) {
        finishActions += "息屏锁机"
    } else if (strategy.collapseAfterTask) {
        finishActions += "收起后台"
    }
    val suffix = if (finishActions.isEmpty()) {
        "完成后保持待命"
    } else {
        "完成后${finishActions.joinToString("并")}"
    }
    return "$timingPhrase 自动执行「$targetLabel」，$suffix"
}

internal fun buildScenarioGuardPills(
    strategy: ScheduleStrategy,
    runMode: RunMode,
): List<String> {
    val pills = mutableListOf<String>()
    if (runMode == RunMode.BACKGROUND) {
        pills += if (strategy.hardwareScreenOff) "物理关屏挂机" else "熄屏虚拟屏可跑"
    }
    if (!strategy.forceStart && strategy.skipAutoSleepIfAwake) {
        pills += "玩手机自动避让"
    } else if (strategy.forceStart) {
        pills += "到点强制抢占"
    }
    pills += "温控/风控守卫"
    return pills
}

internal fun formatRelativeCountdown(nextTriggerAt: Long, nowMs: Long = System.currentTimeMillis()): String? {
    val diffMs = nextTriggerAt - nowMs
    if (diffMs <= 0L) return "即将触发"
    val totalMinutes = (diffMs + 59_999L) / 60_000L
    val days = totalMinutes / (24L * 60L)
    val hours = (totalMinutes % (24L * 60L)) / 60L
    val mins = totalMinutes % 60L
    return when {
        days > 0L -> "${days}天${hours}小时后"
        hours > 0L -> "${hours}小时${mins}分钟后"
        else -> "${mins}分钟后"
    }
}

@Composable
private fun NextTriggerLine(row: ScheduleRow) {
    when {
        row.configurationMissing -> MaaToneBadge(
            text = stringResource(R.string.schedule_configuration_missing),
            tone = MaaTone(
                MaterialTheme.colorScheme.error,
                MaterialTheme.colorScheme.errorContainer,
            ),
        )

        !row.strategy.enabled -> MaaToneBadge(
            text = stringResource(R.string.schedule_disabled),
            tone = MaaTheme.palette.neutral,
        )

        row.nextTriggerAt == null -> MaaToneBadge(
            text = stringResource(R.string.schedule_next_none),
            tone = MaaTheme.palette.warning,
        )

        else -> {
            val countdown = formatRelativeCountdown(row.nextTriggerAt)
            val formattedTime = formatTriggerTime(row.nextTriggerAt)
            val text = if (countdown != null) {
                "$countdown（$formattedTime）"
            } else {
                stringResource(R.string.schedule_next_trigger, formattedTime)
            }
            Text(
                text = text,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.primary,
            )
        }
    }
}

@Composable
private fun ScheduleEmptyState(modifier: Modifier = Modifier) {
    MaaEmptyState(
        icon = Icons.Outlined.Schedule,
        title = stringResource(R.string.schedule_empty),
        hint = stringResource(R.string.schedule_empty_hint),
        modifier = modifier,
    )
}
