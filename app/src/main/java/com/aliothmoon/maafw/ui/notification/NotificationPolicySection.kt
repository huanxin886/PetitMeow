package com.aliothmoon.maafw.ui.notification

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.material3.HorizontalDivider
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
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.notification.NotificationUiState
import com.aliothmoon.maafw.notification.ProgressNotifyInterval
import com.aliothmoon.maafw.notification.shouldMaskNotificationScreenshotUid
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.ITextField
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.MaaSwitchRow
import io.github.huanxin886.petitmeow.core.notification.NotificationSeverity
import io.github.huanxin886.petitmeow.core.notification.QuietPeriod
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import io.github.huanxin886.petitmeow.core.notification.TaskDomains
import io.github.huanxin886.petitmeow.core.notification.TaskFilterMode

/**
 * 完成推送附图右下角 UID 自动涂黑隐私开关（默认开启，仅在启用完成附图时展开）。
 */
@Composable
internal fun NotificationScreenshotUidMaskToggle(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val attachEnabled = state.settings.attachScreenshot.toPrefBoolean()
    val maskUid = state.settings.shouldMaskNotificationScreenshotUid()
    AnimatedVisibility(visible = attachEnabled) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            MaaSwitchRow(
                label = stringResource(R.string.notification_mask_screenshot_uid),
                checked = maskUid,
                onCheckedChange = { value ->
                    onIntent(
                        NotificationIntent.UpdateSettings {
                            copy(maskNotificationScreenshotUid = value.toString())
                        },
                    )
                },
            )
            SectionHint(stringResource(R.string.notification_mask_screenshot_uid_desc))
        }
    }
}

/**
 * 星订单整点提醒配置卡。
 *
 * 完整暴露星订单整点提醒、静音、外推及免打扰时段，并对免打扰输入执行严格格式与段数校验。
 */
@Composable
internal fun StarOrderReminderCard(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val settings = state.settings
    val enabled = settings.starOrderReminderEnabled.toPrefBoolean()
    val muted = settings.starOrderReminderMuted.toPrefBoolean()
    val externalEnabled = settings.starOrderExternalNotifyEnabled.toPrefBoolean(default = true)
    val starQuietEnabled = settings.starOrderQuietEnabled.toPrefBoolean()
    val persistedQuiet = settings.starOrderQuietPeriods
    var starQuietDraft by rememberSaveable { mutableStateOf(persistedQuiet) }
    var starQuietFocused by remember { mutableStateOf(false) }

    // 聚焦编辑中不被异步 DataStore 回写覆盖，消除快输回滚竞态
    LaunchedEffect(persistedQuiet, starQuietFocused) {
        if (!starQuietFocused && starQuietDraft != persistedQuiet) {
            starQuietDraft = persistedQuiet
        }
    }
    val starQuietValidation = remember(starQuietDraft) { validateQuietPeriods(starQuietDraft) }

    MaaCard(title = stringResource(R.string.star_order_section_title)) {
        MaaSwitchRow(
            label = stringResource(R.string.star_order_enable_label),
            checked = enabled,
            onCheckedChange = { v ->
                onIntent(NotificationIntent.UpdateSettings { copy(starOrderReminderEnabled = v.toString()) })
            },
        )
        SectionHint(stringResource(R.string.star_order_enable_desc))

        AnimatedVisibility(visible = enabled) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                MaaSwitchRow(
                    label = stringResource(R.string.star_order_mute_label),
                    checked = muted,
                    onCheckedChange = { v ->
                        onIntent(NotificationIntent.UpdateSettings { copy(starOrderReminderMuted = v.toString()) })
                    },
                )
                SectionHint(stringResource(R.string.star_order_mute_desc))

                MaaSwitchRow(
                    label = stringResource(R.string.star_order_external_label),
                    checked = externalEnabled,
                    onCheckedChange = { v ->
                        onIntent(NotificationIntent.UpdateSettings { copy(starOrderExternalNotifyEnabled = v.toString()) })
                    },
                )
                SectionHint(stringResource(R.string.star_order_external_desc))

                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

                MaaSwitchRow(
                    label = stringResource(R.string.star_order_quiet_enabled_label),
                    checked = starQuietEnabled,
                    onCheckedChange = { v ->
                        onIntent(NotificationIntent.UpdateSettings { copy(starOrderQuietEnabled = v.toString()) })
                    },
                )
                SectionHint(stringResource(R.string.star_order_quiet_enabled_desc))

                AnimatedVisibility(visible = starQuietEnabled) {
                    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        ITextField(
                            value = starQuietDraft,
                            onValueChange = { raw ->
                                starQuietDraft = raw
                                val check = validateQuietPeriods(raw)
                                if (check is QuietPeriodsValidation.Valid && check.encoded != persistedQuiet) {
                                    onIntent(NotificationIntent.UpdateSettings { copy(starOrderQuietPeriods = check.encoded) })
                                }
                            },
                            modifier = Modifier.onFocusChanged { starQuietFocused = it.isFocused },
                            label = stringResource(R.string.star_order_quiet_periods_label),
                            placeholder = "23-8,12-14",
                            singleLine = true,
                        )
                        QuietPeriodsValidationHint(
                            validation = starQuietValidation,
                            defaultHint = stringResource(R.string.star_order_quiet_periods_hint),
                        )
                    }
                }
            }
        }
    }
}

/**
 * 专项任务提醒与定时播报卡：补齐无渔获、璀璨鱼、伐木与星海集市大桥定时播报 6 项开关与间隔。
 */
@Composable
internal fun TaskAlertsAndIntervalsCard(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val settings = state.settings
    val noCatchEnabled = settings.noCatchNotifyEnabled.toPrefBoolean()
    val radiantEnabled = settings.radiantCatchNotifyEnabled.toPrefBoolean(default = true)
    val woodcuttingEnabled = settings.woodcuttingIntervalNotifyEnabled.toPrefBoolean()
    val woodcuttingMinutes = ProgressNotifyInterval.parse(settings.woodcuttingIntervalMinutes)
    val bazaarEnabled = settings.bazaarFishingIntervalNotifyEnabled.toPrefBoolean()
    val bazaarMinutes = ProgressNotifyInterval.parse(settings.bazaarFishingIntervalMinutes)

    MaaCard(
        title = stringResource(R.string.notification_section_task_alerts),
        collapsible = true,
        initiallyExpanded = false,
    ) {
        MaaSwitchRow(
            label = stringResource(R.string.notification_no_catch_enabled),
            checked = noCatchEnabled,
            onCheckedChange = { v ->
                onIntent(NotificationIntent.UpdateSettings { copy(noCatchNotifyEnabled = v.toString()) })
            },
        )
        SectionHint(stringResource(R.string.notification_no_catch_enabled_desc))

        MaaSwitchRow(
            label = stringResource(R.string.notification_radiant_catch_enabled),
            checked = radiantEnabled,
            onCheckedChange = { v ->
                onIntent(NotificationIntent.UpdateSettings { copy(radiantCatchNotifyEnabled = v.toString()) })
            },
        )
        SectionHint(stringResource(R.string.notification_radiant_catch_enabled_desc))

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

        MaaSwitchRow(
            label = stringResource(R.string.notification_woodcutting_interval_enabled),
            checked = woodcuttingEnabled,
            onCheckedChange = { v ->
                onIntent(NotificationIntent.UpdateSettings { copy(woodcuttingIntervalNotifyEnabled = v.toString()) })
            },
        )
        SectionHint(stringResource(R.string.notification_woodcutting_interval_enabled_desc))

        AnimatedVisibility(visible = woodcuttingEnabled) {
            IntervalPresetSelector(
                label = stringResource(R.string.notification_woodcutting_interval_label),
                selectedMinutes = woodcuttingMinutes,
                onSelect = { mins ->
                    onIntent(
                        NotificationIntent.UpdateSettings {
                            copy(woodcuttingIntervalMinutes = ProgressNotifyInterval.normalize(mins).toString())
                        },
                    )
                },
            )
        }

        MaaSwitchRow(
            label = stringResource(R.string.notification_bazaar_fishing_interval_enabled),
            checked = bazaarEnabled,
            onCheckedChange = { v ->
                onIntent(NotificationIntent.UpdateSettings { copy(bazaarFishingIntervalNotifyEnabled = v.toString()) })
            },
        )
        SectionHint(stringResource(R.string.notification_bazaar_fishing_interval_enabled_desc))

        AnimatedVisibility(visible = bazaarEnabled) {
            IntervalPresetSelector(
                label = stringResource(R.string.notification_bazaar_fishing_interval_label),
                selectedMinutes = bazaarMinutes,
                onSelect = { mins ->
                    onIntent(
                        NotificationIntent.UpdateSettings {
                            copy(bazaarFishingIntervalMinutes = ProgressNotifyInterval.normalize(mins).toString())
                        },
                    )
                },
            )
        }
    }
}

/**
 * 任务级通知过滤配置卡：支持全通知 / 仅选定任务通知 / 排除选定任务，以及按 8 大业务域与 42 单任务精准勾选。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun TaskNotificationFilterCard(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val filter = state.unifiedPolicy.taskFilter
    var tasksExpanded by rememberSaveable { mutableStateOf(false) }

    val modeLabel = when (filter.mode) {
        TaskFilterMode.ALL -> stringResource(R.string.notification_task_filter_mode_all)
        TaskFilterMode.INCLUDE_ONLY -> stringResource(R.string.notification_task_filter_mode_include)
        TaskFilterMode.EXCLUDE -> stringResource(R.string.notification_task_filter_mode_exclude)
    }

    MaaCard(
        title = stringResource(R.string.notification_section_task_filter),
        collapsible = true,
        initiallyExpanded = filter.mode != TaskFilterMode.ALL,
        summary = modeLabel,
    ) {
        SectionHint(stringResource(R.string.notification_task_filter_desc))

        MaaSingleChoiceFlow(
            options = listOf(
                TaskFilterMode.ALL to stringResource(R.string.notification_task_filter_mode_all),
                TaskFilterMode.INCLUDE_ONLY to stringResource(R.string.notification_task_filter_mode_include),
                TaskFilterMode.EXCLUDE to stringResource(R.string.notification_task_filter_mode_exclude),
            ),
            selected = filter.mode,
            onSelect = { mode ->
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(taskFilter = policy.taskFilter.copy(mode = mode))
                    },
                )
            },
        )

        AnimatedVisibility(visible = filter.mode != TaskFilterMode.ALL) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                MaaFieldLabel(stringResource(R.string.notification_task_filter_domains_label))
                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    TaskDomains.TASK_DOMAIN_ORDER.forEach { domain ->
                        val selected = domain in filter.domains
                        MaaChoiceChip(
                            label = stringResource(domainLabelRes(domain)),
                            selected = selected,
                            onClick = {
                                onIntent(
                                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                                        val nextDomains = if (selected) {
                                            policy.taskFilter.domains - domain
                                        } else {
                                            policy.taskFilter.domains + domain
                                        }
                                        policy.copy(taskFilter = policy.taskFilter.copy(domains = nextDomains))
                                    },
                                )
                            },
                        )
                    }
                }

                MaaFieldLabel(
                    stringResource(
                        R.string.notification_task_filter_tasks_label_fmt,
                        filter.taskIds.size,
                        TaskDomainResolver.ALL_KNOWN_TASK_IDS.size,
                    ),
                )

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    MaaOutlinedButton(
                        onClick = { tasksExpanded = !tasksExpanded },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(
                            stringResource(
                                if (tasksExpanded) {
                                    R.string.notification_task_filter_collapse_tasks
                                } else {
                                    R.string.notification_task_filter_expand_tasks
                                },
                            ),
                        )
                    }
                    MaaOutlinedButton(
                        onClick = {
                            onIntent(
                                NotificationIntent.UpdateUnifiedPolicy { policy ->
                                    policy.copy(
                                        taskFilter = policy.taskFilter.copy(
                                            taskIds = emptySet(),
                                            domains = emptySet(),
                                        ),
                                    )
                                },
                            )
                        },
                        enabled = filter.taskIds.isNotEmpty() || filter.domains.isNotEmpty(),
                    ) {
                        Text(stringResource(R.string.notification_task_filter_clear))
                    }
                }

                AnimatedVisibility(visible = tasksExpanded) {
                    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                        TaskDomains.TASK_DOMAIN_ORDER.forEach { domain ->
                            val domainTasks = TaskDomainResolver.TASKS_BY_DOMAIN[domain].orEmpty()
                            if (domainTasks.isNotEmpty()) {
                                MaaFieldLabel(stringResource(domainLabelRes(domain)))
                                FlowRow(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                                ) {
                                    domainTasks.forEach { taskId ->
                                        val selected = taskId in filter.taskIds
                                        val displayLabel = state.taskCatalogLabels[taskId] ?: taskId
                                        MaaChoiceChip(
                                            label = displayLabel,
                                            selected = selected,
                                            onClick = {
                                                onIntent(
                                                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                                                        val nextIds = if (selected) {
                                                            policy.taskFilter.taskIds - taskId
                                                        } else {
                                                            policy.taskFilter.taskIds + taskId
                                                        }
                                                        policy.copy(taskFilter = policy.taskFilter.copy(taskIds = nextIds))
                                                    },
                                                )
                                            },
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
}

/**
 * 通知频率、高频合并窗口与全局免打扰配置卡。
 */
@Composable
internal fun NotificationScheduleAndQuietCard(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val throttle = state.unifiedPolicy.throttle
    val quiet = state.unifiedPolicy.quietHours
    val encodedPeriods = remember(quiet.periods) { QuietPeriod.encodeList(quiet.periods) }
    var quietPeriodsDraft by rememberSaveable { mutableStateOf(encodedPeriods) }
    var quietPeriodsFocused by remember { mutableStateOf(false) }

    // 聚焦编辑期间不被异步 DataStore 回写覆盖，失焦后再与持久化值对齐
    LaunchedEffect(encodedPeriods, quietPeriodsFocused) {
        if (!quietPeriodsFocused && quietPeriodsDraft != encodedPeriods) {
            quietPeriodsDraft = encodedPeriods
        }
    }
    val quietValidation = remember(quietPeriodsDraft) { validateQuietPeriods(quietPeriodsDraft) }

    val minIntervalPresets = remember(throttle.minIntervalMs) {
        (MIN_INTERVAL_PRESETS_MS + throttle.minIntervalMs).distinct().sorted()
    }
    val channelIntervalPresets = remember(throttle.channelMinIntervalMs) {
        (CHANNEL_INTERVAL_PRESETS_MS + throttle.channelMinIntervalMs).distinct().sorted()
    }
    val coalescePresets = remember(throttle.coalesceWindowMs) {
        (COALESCE_WINDOW_PRESETS_MS + throttle.coalesceWindowMs).distinct().sorted()
    }
    val bypassError = NotificationSeverity.ERROR in quiet.bypassSeverities

    MaaCard(
        title = stringResource(R.string.notification_section_schedule_and_quiet),
        collapsible = true,
        initiallyExpanded = quiet.enabled || throttle.minIntervalMs > 0L || throttle.coalesceWindowMs > 0L,
    ) {
        MaaFieldLabel(stringResource(R.string.notification_min_interval_label))
        SectionHint(stringResource(R.string.notification_min_interval_desc))
        MaaSingleChoiceFlow(
            options = minIntervalPresets.map { ms -> ms to formatThrottleDuration(ms) },
            selected = throttle.minIntervalMs,
            onSelect = { ms ->
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(throttle = policy.throttle.copy(minIntervalMs = ms))
                    },
                )
            },
        )

        MaaFieldLabel(stringResource(R.string.notification_channel_min_interval_label))
        MaaSingleChoiceFlow(
            options = channelIntervalPresets.map { ms -> ms to formatThrottleDuration(ms) },
            selected = throttle.channelMinIntervalMs,
            onSelect = { ms ->
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(throttle = policy.throttle.copy(channelMinIntervalMs = ms))
                    },
                )
            },
        )

        MaaFieldLabel(stringResource(R.string.notification_coalesce_window_label))
        SectionHint(stringResource(R.string.notification_coalesce_window_desc))
        MaaSingleChoiceFlow(
            options = coalescePresets.map { ms -> ms to formatThrottleDuration(ms) },
            selected = throttle.coalesceWindowMs,
            onSelect = { ms ->
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(throttle = policy.throttle.copy(coalesceWindowMs = ms))
                    },
                )
            },
        )

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

        MaaSwitchRow(
            label = stringResource(R.string.notification_quiet_hours_enabled),
            checked = quiet.enabled,
            onCheckedChange = { enabled ->
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(quietHours = policy.quietHours.copy(enabled = enabled))
                    },
                )
            },
        )
        SectionHint(stringResource(R.string.notification_quiet_hours_desc))

        AnimatedVisibility(visible = quiet.enabled) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                ITextField(
                    value = quietPeriodsDraft,
                    onValueChange = { raw ->
                        quietPeriodsDraft = raw
                        val check = validateQuietPeriods(raw)
                        if (check is QuietPeriodsValidation.Valid && check.periods != quiet.periods) {
                            onIntent(
                                NotificationIntent.UpdateUnifiedPolicy { policy ->
                                    policy.copy(quietHours = policy.quietHours.copy(periods = check.periods))
                                },
                            )
                        }
                    },
                    modifier = Modifier.onFocusChanged { quietPeriodsFocused = it.isFocused },
                    label = stringResource(R.string.notification_quiet_hours_periods_label),
                    placeholder = "23-8,12-14",
                    singleLine = true,
                )
                QuietPeriodsValidationHint(
                    validation = quietValidation,
                    defaultHint = stringResource(R.string.notification_quiet_hours_periods_hint),
                )

                MaaSwitchRow(
                    label = stringResource(R.string.notification_quiet_hours_bypass_error),
                    checked = bypassError,
                    onCheckedChange = { allow ->
                        onIntent(
                            NotificationIntent.UpdateUnifiedPolicy { policy ->
                                val nextBypass = if (allow) {
                                    policy.quietHours.bypassSeverities + NotificationSeverity.ERROR
                                } else {
                                    policy.quietHours.bypassSeverities - NotificationSeverity.ERROR
                                }
                                policy.copy(quietHours = policy.quietHours.copy(bypassSeverities = nextBypass))
                            },
                        )
                    },
                )
                SectionHint(stringResource(R.string.notification_quiet_hours_bypass_error_desc))
            }
        }
    }
}

@Composable
private fun IntervalPresetSelector(
    label: String,
    selectedMinutes: Int,
    onSelect: (Int) -> Unit,
) {
    val options = remember(selectedMinutes) {
        (ProgressNotifyInterval.PRESET_MINUTES + selectedMinutes).distinct().sorted()
    }
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        MaaFieldLabel(label)
        MaaSingleChoiceFlow(
            options = options.map { mins ->
                mins to stringResource(R.string.notification_progress_interval_minutes_fmt, mins)
            },
            selected = selectedMinutes,
            onSelect = onSelect,
        )
    }
}

@Composable
private fun formatThrottleDuration(ms: Long): String = when {
    ms <= 0L -> stringResource(R.string.notification_interval_off)
    ms >= 60_000L && ms % 60_000L == 0L ->
        stringResource(R.string.notification_interval_minutes_fmt, (ms / 60_000L).toInt())
    else ->
        stringResource(R.string.notification_interval_seconds_fmt, (ms / 1_000L).toInt().coerceAtLeast(1))
}

@Composable
private fun SectionHint(text: String) {
    Text(
        text = text,
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
    )
}

@Composable
private fun QuietPeriodsValidationHint(
    validation: QuietPeriodsValidation,
    defaultHint: String,
) {
    when (validation) {
        is QuietPeriodsValidation.Valid -> SectionHint(defaultHint)
        QuietPeriodsValidation.InvalidFormat -> Text(
            text = stringResource(R.string.notification_quiet_periods_error_format),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.error,
        )
        is QuietPeriodsValidation.TooManyPeriods -> Text(
            text = stringResource(R.string.notification_quiet_periods_error_max_count, validation.maxPeriods),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.error,
        )
    }
}

internal sealed interface QuietPeriodsValidation {
    data class Valid(val periods: List<QuietPeriod>, val encoded: String) : QuietPeriodsValidation
    data object InvalidFormat : QuietPeriodsValidation
    data class TooManyPeriods(val maxPeriods: Int) : QuietPeriodsValidation
}

/** 严格校验逗号分隔免打扰时段（非空、每段均为合法 `0..23-0..23`、总数不超过 4 段）。 */
internal fun validateQuietPeriods(raw: String): QuietPeriodsValidation {
    val trimmed = raw.trim()
    if (trimmed.isEmpty()) return QuietPeriodsValidation.InvalidFormat
    val tokens = trimmed.split(",")
    if (tokens.size > QuietPeriod.MAX_PERIODS) {
        return QuietPeriodsValidation.TooManyPeriods(QuietPeriod.MAX_PERIODS)
    }
    val parsed = ArrayList<QuietPeriod>(tokens.size)
    for (token in tokens) {
        val period = QuietPeriod.parse(token) ?: return QuietPeriodsValidation.InvalidFormat
        parsed.add(period)
    }
    return QuietPeriodsValidation.Valid(
        periods = parsed,
        encoded = QuietPeriod.encodeList(parsed),
    )
}

private fun domainLabelRes(domain: String): Int = when (domain) {
    TaskDomains.FISHING -> R.string.notification_domain_fishing
    TaskDomains.WOODCUTTING -> R.string.notification_domain_woodcutting
    TaskDomains.FLOWER -> R.string.notification_domain_flower
    TaskDomains.CRAFT_SHOP -> R.string.notification_domain_craft_shop
    TaskDomains.ROUTINE -> R.string.notification_domain_routine
    TaskDomains.EXPLORE -> R.string.notification_domain_explore
    TaskDomains.MAPPING -> R.string.notification_domain_mapping
    else -> R.string.notification_domain_lifecycle
}

private val MIN_INTERVAL_PRESETS_MS: List<Long> = listOf(0L, 30_000L, 60_000L, 300_000L, 900_000L)
private val CHANNEL_INTERVAL_PRESETS_MS: List<Long> = listOf(0L, 5_000L, 15_000L, 30_000L, 60_000L)
private val COALESCE_WINDOW_PRESETS_MS: List<Long> = listOf(0L, 15_000L, 30_000L, 60_000L, 120_000L)
