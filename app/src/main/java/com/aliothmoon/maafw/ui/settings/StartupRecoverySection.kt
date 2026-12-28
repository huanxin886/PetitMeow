package com.aliothmoon.maafw.ui.settings

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.KeyboardType
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.CardCollapse
import com.aliothmoon.maafw.ui.components.CardExpand
import com.aliothmoon.maafw.ui.components.ITextFieldWithFocus
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken

private val RELAUNCH_ATTEMPTS_MAX_LENGTH = AppRecoveryPolicyConfig.MAX_RELAUNCH_ATTEMPTS.toString().length

/**
 * 「设置 → 任务」内的启动主世界短路与 L4 自动重启恢复配置段。
 * 各项均在运行开始时冻结生效，运行中修改仅作用于下一轮，风格与 [RunDurationRow] / [QueueResilienceRow] 保持一致。
 */
@Composable
internal fun StartupRecoverySection(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    SkipStartAppWhenInWorldRow(state, onSettingsIntent)
    AutoRelaunchOnInputFailureRow(state, onSettingsIntent)
    AutoRelaunchOnUnexpectedFailureRow(state, onSettingsIntent)
    AutoRelaunchSharedSubConfig(state, onSettingsIntent)
}

@Composable
private fun SkipStartAppWhenInWorldRow(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    SettingSearchTarget(SettingAnchors.SKIP_START_APP_WHEN_IN_WORLD) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.settings_skip_start_app_in_world_title),
            icon = MaaIcons.Play,
            info = stringResource(R.string.settings_skip_start_app_in_world_desc),
            checked = state.skipStartAppWhenInWorld,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetSkipStartAppWhenInWorld(it)) },
        )
    }
}

@Composable
private fun AutoRelaunchOnInputFailureRow(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    SettingSearchTarget(SettingAnchors.AUTO_RELAUNCH_RECOVERY) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.settings_auto_relaunch_recovery_title),
            icon = MaaIcons.Reinstall,
            info = stringResource(R.string.settings_auto_relaunch_recovery_desc),
            checked = state.autoRelaunchOnInputFailure,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetAutoRelaunchOnInputFailure(it)) },
        )
    }
}

@Composable
private fun AutoRelaunchOnUnexpectedFailureRow(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    SettingSearchTarget(SettingAnchors.AUTO_RELAUNCH_ON_UNEXPECTED_FAILURE) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.settings_auto_relaunch_unexpected_failure_title),
            icon = MaaIcons.WarningAmber,
            info = stringResource(R.string.settings_auto_relaunch_unexpected_failure_desc),
            checked = state.autoRelaunchOnUnexpectedTaskFailure,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetAutoRelaunchOnUnexpectedTaskFailure(it)) },
        )
    }
}

/**
 * 触控/异常重启与任务意外失败重启共享的折叠子配置区：
 * - 当任一自动重启主开关开启时展开，供配置最大重启次数（1–5）与恢复正常运行后重置开关；
 * - 支持通过设置搜索直达 [SettingAnchors.AUTO_RELAUNCH_RESET_ON_RECOVERY] 时自动展开定位。
 */
@Composable
private fun AutoRelaunchSharedSubConfig(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val anyRelaunchEnabled = state.autoRelaunchOnInputFailure || state.autoRelaunchOnUnexpectedTaskFailure
    var revealSubConfigBySearch by rememberSaveable { mutableStateOf(false) }
    val resetRevealToken = anchorRevealToken(SettingAnchors.AUTO_RELAUNCH_RESET_ON_RECOVERY)
    LaunchedEffect(resetRevealToken) {
        if (resetRevealToken != null) {
            revealSubConfigBySearch = true
        }
    }
    LaunchedEffect(anyRelaunchEnabled) {
        if (anyRelaunchEnabled) {
            revealSubConfigBySearch = false
        }
    }

    val saved = state.autoRelaunchMaxAttempts
    var draft by remember(saved) { mutableStateOf(saved.toString()) }

    AnimatedVisibility(
        visible = anyRelaunchEnabled || revealSubConfigBySearch,
        enter = CardExpand,
        exit = CardCollapse,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(
                        start = MaaDesignTokens.IconSize.md + MaaDesignTokens.Spacing.md,
                        top = MaaDesignTokens.Spacing.xs,
                        bottom = MaaDesignTokens.Spacing.xs,
                    ),
            ) {
                ITextFieldWithFocus(
                    value = draft,
                    onValueChange = { draft = it },
                    onFocusLost = {
                        val committed = draft.toIntOrNull()
                            ?.let(AppRecoveryPolicyConfig::clampMaxAttempts)
                            ?: saved
                        draft = committed.toString()
                        if (committed != saved) {
                            onSettingsIntent(SettingsIntent.SetAutoRelaunchMaxAttempts(committed))
                        }
                    },
                    label = stringResource(R.string.settings_auto_relaunch_max_attempts),
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.NumberPassword),
                    inputFilter = { it.length <= RELAUNCH_ATTEMPTS_MAX_LENGTH && it.all(Char::isDigit) },
                    supportingText = {
                        Text(
                            text = stringResource(
                                R.string.settings_auto_relaunch_max_attempts_hint,
                                AppRecoveryPolicyConfig.MIN_RELAUNCH_ATTEMPTS,
                                AppRecoveryPolicyConfig.MAX_RELAUNCH_ATTEMPTS,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                        )
                    },
                )
            }

            SettingSearchTarget(SettingAnchors.AUTO_RELAUNCH_RESET_ON_RECOVERY) {
                MaaSettingSwitchRow(
                    title = stringResource(R.string.settings_auto_relaunch_reset_on_recovery_title),
                    icon = MaaIcons.Refresh,
                    info = stringResource(R.string.settings_auto_relaunch_reset_on_recovery_desc),
                    checked = state.autoRelaunchResetAttemptsOnRecovery,
                    onCheckedChange = { onSettingsIntent(SettingsIntent.SetAutoRelaunchResetAttemptsOnRecovery(it)) },
                )
            }
        }
    }
}
