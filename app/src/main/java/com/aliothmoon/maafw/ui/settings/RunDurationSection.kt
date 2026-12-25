package com.aliothmoon.maafw.ui.settings

import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.KeyboardType
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.ui.components.ITextFieldWithFocus
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow

private val MINUTE_INPUT_MAX_LENGTH = RunDurationLimit.MAX_MINUTES.toString().length

/** 分钟数在任务受理时冻结，运行中改的只影响下一轮，所以控件不跟着运行锁定 */
@Composable
internal fun RunDurationRow(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
    activeConfigLimitMinutes: Int? = null,
    running: Boolean = false,
) {
    val saved = state.runDurationLimitMinutes
    // 失焦才钳位提交：逐键钳位会让人刚敲下「8」就被改成别的数。以已存值为 key，读盘晚到也能同步进来
    var draft by remember(saved) { mutableStateOf(saved.toString()) }
    val overrideMinutes = activeConfigLimitMinutes?.takeUnless { running }

    SettingSearchTarget(SettingAnchors.DURATION_LIMIT) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.settings_duration_limit_enabled),
            description = overrideMinutes?.let {
                stringResource(R.string.settings_duration_limit_config_override, it)
            },
            icon = MaaIcons.Timer,
            info = stringResource(
                R.string.settings_duration_limit_hint,
                RunDurationLimit.MIN_MINUTES,
                RunDurationLimit.MAX_MINUTES,
            ),
            checked = state.runDurationLimitEnabled,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetRunDurationLimitEnabled(it)) },
            footer = if (state.runDurationLimitEnabled) {
                { MinutesField(draft, onDraftChange = { draft = it }, saved = saved, onSettingsIntent = onSettingsIntent) }
            } else {
                null
            },
        )
    }
}

@Composable
private fun MinutesField(
    draft: String,
    onDraftChange: (String) -> Unit,
    saved: Int,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    ITextFieldWithFocus(
        value = draft,
        onValueChange = onDraftChange,
        onFocusLost = {
            // 清空后离开算放弃修改，回到已存值，不回落默认值
            val committed = draft.toIntOrNull()?.let(RunDurationLimit::normalize) ?: saved
            onDraftChange(committed.toString())
            if (committed != saved) {
                onSettingsIntent(SettingsIntent.SetRunDurationLimitMinutes(committed))
            }
        },
        label = stringResource(R.string.settings_duration_limit_minutes),
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.NumberPassword),
        inputFilter = { it.length <= MINUTE_INPUT_MAX_LENGTH && it.all(Char::isDigit) },
        supportingText = {
            Text(
                text = stringResource(
                    R.string.settings_duration_limit_hint,
                    RunDurationLimit.MIN_MINUTES,
                    RunDurationLimit.MAX_MINUTES,
                ),
                style = MaterialTheme.typography.bodySmall,
            )
        },
    )
}

private val FAILURE_LIMIT_MAX_LENGTH = QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES.toString().length

/** 单任务失败继续开关与连续失败熔断上限（Issue #20）；默认关闭以保持严格中断语义 */
@Composable
internal fun QueueResilienceRow(
    state: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val saved = state.maxConsecutiveTaskFailures
    var draft by remember(saved) { mutableStateOf(saved.toString()) }

    SettingSearchTarget(SettingAnchors.CONTINUE_ON_FAILURE) {
        MaaSettingSwitchRow(
            title = stringResource(R.string.queue_resilience_continue_on_failure_title),
            icon = MaaIcons.Timer,
            info = stringResource(R.string.queue_resilience_continue_on_failure_desc),
            checked = state.continueOnTaskFailure,
            onCheckedChange = { onSettingsIntent(SettingsIntent.SetContinueOnTaskFailure(it)) },
            footer = if (state.continueOnTaskFailure) {
                {
                    ITextFieldWithFocus(
                        value = draft,
                        onValueChange = { draft = it },
                        onFocusLost = {
                            val committed = draft.toIntOrNull()?.coerceIn(
                                QueueResilienceConfig.MIN_CONSECUTIVE_FAILURES,
                                QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES,
                            ) ?: saved
                            draft = committed.toString()
                            if (committed != saved) {
                                onSettingsIntent(SettingsIntent.SetMaxConsecutiveTaskFailures(committed))
                            }
                        },
                        label = stringResource(R.string.settings_max_consecutive_failures),
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.NumberPassword),
                        inputFilter = { it.length <= FAILURE_LIMIT_MAX_LENGTH && it.all(Char::isDigit) },
                        supportingText = {
                            Text(
                                text = stringResource(
                                    R.string.settings_max_consecutive_failures_hint,
                                    QueueResilienceConfig.MIN_CONSECUTIVE_FAILURES,
                                    QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES,
                                ),
                                style = MaterialTheme.typography.bodySmall,
                            )
                        },
                    )
                }
            } else {
                null
            },
        )
    }
}
