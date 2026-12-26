package com.aliothmoon.maafw.ui.settings

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.runner.FishDetLutConfig
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.CardCollapse
import com.aliothmoon.maafw.ui.components.CardExpand
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.MaaValueSlider
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken

/**
 * 全局「实验性设置」独立折叠分区（默认收起）。
 * 当前承载「鱼影暗夜 LUT 预处理」多配置折叠面板，运行中遵循 `configurationLocked` 锁定约定。
 */
@Composable
internal fun ExperimentalSettingsSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val locked = state.configurationLocked
    val lut = settingsState.fishDetLut
    var lutExpanded by rememberSaveable { mutableStateOf(false) }
    val lutRevealToken = anchorRevealToken(SettingAnchors.FISH_DET_LUT)
    LaunchedEffect(lutRevealToken) {
        if (lutRevealToken != null) {
            lutExpanded = true
        }
    }

    val experimentalTone = MaaTone(
        content = MaterialTheme.colorScheme.tertiary,
        container = MaterialTheme.colorScheme.tertiaryContainer,
    )
    val summaryText = if (!lut.enabled) {
        stringResource(R.string.settings_fish_det_lut_status_off)
    } else {
        stringResource(fishDetLutModeShortLabelRes(lut.mode))
    }

    val presetOptions = listOf(
        FishDetLutConfig.MODE_NIGHT_GAMMA to stringResource(R.string.settings_fish_det_lut_mode_night_gamma),
        FishDetLutConfig.MODE_NIGHT_GAMMA_STRONG to
            stringResource(R.string.settings_fish_det_lut_mode_night_gamma_strong),
        FishDetLutConfig.MODE_WB_AND_GAMMA to stringResource(R.string.settings_fish_det_lut_mode_wb_and_gamma),
        FishDetLutConfig.MODE_CUSTOM to stringResource(R.string.settings_fish_det_lut_mode_custom),
    )
    val intervalOptions = FishDetLutConfig.UPDATE_INTERVAL_OPTIONS.map { frames ->
        frames to stringResource(R.string.settings_fish_det_lut_interval_frames_fmt, frames)
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_experimental),
        revealToken = sectionRevealToken(SettingsSections.EXPERIMENTAL),
        initialExpanded = false,
    ) {
        SettingSearchTarget(SettingAnchors.EXPERIMENTAL_TASKS) {
            MaaSettingSwitchRow(
                title = stringResource(R.string.settings_experimental_tasks_title),
                description = stringResource(R.string.settings_experimental_tasks_desc),
                checked = settingsState.experimentalTasksEnabled,
                enabled = !locked,
                onCheckedChange = { enabled ->
                    onSettingsIntent(
                        SettingsIntent.SetExperimentalTasksEnabled(
                            enabled = enabled,
                            configurationLocked = locked,
                        ),
                    )
                },
            )
        }
        SettingSearchTarget(SettingAnchors.SHUTDOWN_AFTER_TASK) {
            MaaSettingSwitchRow(
                title = stringResource(R.string.lab_shutdown_on_task_end_title),
                description = stringResource(R.string.lab_shutdown_on_task_end_desc),
                checked = settingsState.shutdownAfterTaskEnabled,
                onCheckedChange = { enabled ->
                    onSettingsIntent(SettingsIntent.SetShutdownAfterTaskEnabled(enabled))
                },
            )
        }
        SettingSearchTarget(SettingAnchors.DISABLE_LIVE_PREVIEW) {
            MaaSettingSwitchRow(
                title = stringResource(R.string.settings_disable_live_preview_title),
                description = stringResource(R.string.settings_disable_live_preview_desc),
                checked = settingsState.disableLivePreview,
                onCheckedChange = { disabled ->
                    onSettingsIntent(SettingsIntent.SetDisableLivePreview(disabled))
                },
            )
        }
        SettingSearchTarget(SettingAnchors.FISH_DET_LUT) {
            MaaExpandableSettingRow(
                title = stringResource(R.string.settings_fish_det_lut_title),
                expanded = lutExpanded,
                onExpandedChange = { lutExpanded = it },
                icon = Icons.Outlined.Tune,
                info = stringResource(R.string.settings_fish_det_lut_info),
                value = summaryText,
                badge = {
                    MaaToneBadge(
                        text = stringResource(R.string.settings_experimental_badge),
                        tone = experimentalTone,
                    )
                },
            ) {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_fish_det_lut_enable_title),
                        description = stringResource(R.string.settings_fish_det_lut_enable_desc),
                        checked = lut.enabled,
                        enabled = !locked,
                        onCheckedChange = { enabled ->
                            onSettingsIntent(
                                SettingsIntent.SetFishDetLutEnabled(
                                    enabled = enabled,
                                    configurationLocked = locked,
                                ),
                            )
                        },
                    )

                    Text(
                        text = stringResource(R.string.settings_fish_det_lut_preset_title),
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    MaaSingleChoiceFlow(
                        options = presetOptions,
                        selected = lut.mode,
                        enabled = !locked,
                        onSelect = { mode ->
                            onSettingsIntent(
                                SettingsIntent.SetFishDetLutMode(
                                    mode = mode,
                                    configurationLocked = locked,
                                ),
                            )
                        },
                    )

                    AnimatedVisibility(
                        visible = lut.enabled,
                        enter = CardExpand,
                        exit = CardCollapse,
                    ) {
                        Column(
                            modifier = Modifier.fillMaxWidth(),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        ) {
                            MaaValueSlider(
                                label = stringResource(R.string.settings_fish_det_lut_dark_luma_title),
                                value = lut.darkLumaThresholdPct,
                                range = FishDetLutConfig.DARK_LUMA_RANGE,
                                enabled = !locked,
                                valueText = { FishDetLutConfig.formatPctDecimal(it) },
                                onValueCommit = { pct ->
                                    onSettingsIntent(
                                        SettingsIntent.SetFishDetLutDarkLumaThresholdPct(
                                            pct = pct,
                                            configurationLocked = locked,
                                        ),
                                    )
                                },
                            )

                            MaaValueSlider(
                                label = stringResource(R.string.settings_fish_det_lut_gamma_min_title),
                                value = lut.gammaMinPct,
                                range = FishDetLutConfig.GAMMA_MIN_RANGE,
                                enabled = !locked,
                                valueText = { FishDetLutConfig.formatPctDecimal(it) },
                                onValueCommit = { pct ->
                                    onSettingsIntent(
                                        SettingsIntent.SetFishDetLutGammaMinPct(
                                            pct = pct,
                                            configurationLocked = locked,
                                        ),
                                    )
                                },
                            )

                            MaaSettingSwitchRow(
                                title = stringResource(R.string.settings_fish_det_lut_wb_title),
                                description = stringResource(R.string.settings_fish_det_lut_wb_desc),
                                checked = lut.wbEnabled,
                                enabled = !locked,
                                onCheckedChange = { enabled ->
                                    onSettingsIntent(
                                        SettingsIntent.SetFishDetLutWbEnabled(
                                            enabled = enabled,
                                            configurationLocked = locked,
                                        ),
                                    )
                                },
                            )

                            AnimatedVisibility(
                                visible = lut.wbEnabled,
                                enter = CardExpand,
                                exit = CardCollapse,
                            ) {
                                MaaValueSlider(
                                    label = stringResource(R.string.settings_fish_det_lut_gain_max_title),
                                    value = lut.gainMaxPct,
                                    range = FishDetLutConfig.GAIN_MAX_RANGE,
                                    enabled = !locked && lut.wbEnabled,
                                    valueText = { "${FishDetLutConfig.formatPctDecimal(it)}×" },
                                    onValueCommit = { pct ->
                                        onSettingsIntent(
                                            SettingsIntent.SetFishDetLutGainMaxPct(
                                                pct = pct,
                                                configurationLocked = locked,
                                            ),
                                        )
                                    },
                                )
                            }

                            Text(
                                text = stringResource(R.string.settings_fish_det_lut_update_interval_title),
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            MaaSingleChoiceFlow(
                                options = intervalOptions,
                                selected = lut.updateInterval,
                                enabled = !locked,
                                onSelect = { frames ->
                                    onSettingsIntent(
                                        SettingsIntent.SetFishDetLutUpdateInterval(
                                            interval = frames,
                                            configurationLocked = locked,
                                        ),
                                    )
                                },
                            )
                        }
                    }
                }
            }
        }
        CastCalibrationResetRow(locked = locked)
        PreviewSmoothnessSettingRow(
            selectedMode = settingsState.previewSmoothnessMode,
            isPrivilegedBackend = settingsState.remoteAccess.configuredBackend != RemoteBackend.ACCESSIBILITY,
            onSelectMode = { mode ->
                onSettingsIntent(SettingsIntent.SetPreviewSmoothnessMode(mode))
            },
        )
    }
}

private fun fishDetLutModeShortLabelRes(mode: String): Int = when (mode) {
    FishDetLutConfig.MODE_NIGHT_GAMMA -> R.string.settings_fish_det_lut_mode_night_gamma_short
    FishDetLutConfig.MODE_NIGHT_GAMMA_STRONG -> R.string.settings_fish_det_lut_mode_night_gamma_strong
    FishDetLutConfig.MODE_WB_AND_GAMMA -> R.string.settings_fish_det_lut_mode_wb_and_gamma
    else -> R.string.settings_fish_det_lut_mode_custom
}
