package com.aliothmoon.maafw.ui.notification

import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.domain.EventNotificationLevel
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.notification.NOTIFICATION_PROVIDER_ORDER
import com.aliothmoon.maafw.notification.NotificationEffect
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsViewModel
import com.aliothmoon.maafw.notification.NotificationUiState
import com.aliothmoon.maafw.notification.ProgressNotifyInterval
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.ITextField
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.MaaSwitch
import com.aliothmoon.maafw.ui.components.MaaSwitchRow
import com.aliothmoon.maafw.ui.components.PetitHelpButton
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import org.koin.androidx.compose.koinViewModel

/**
 * 通知设置（二级页面）
 *
 * 四段：运行通知的展示方式、内部系统通知的档位、外部推送的触发条件、逐个渠道的凭据
 *
 * 自带 SnackbarHost 而不是把反馈甩给 `AppRoot`：测试发送的逐条结果只在这一页有意义，
 * 走 `SessionEffect` 会让用户离开页面后还在收上一页的提示
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun NotificationSettingsScreen(
    onBack: () -> Unit,
    onOpenLiveStyle: () -> Unit,
    viewModel: NotificationSettingsViewModel = koinViewModel(),
) {
    val state by viewModel.uiState.collectAsStateWithLifecycle()
    val snackbarHostState = remember { SnackbarHostState() }
    val context = LocalContext.current

    LaunchedEffect(viewModel) {
        viewModel.effects.collect { effect ->
            when (effect) {
                is NotificationEffect.ShowMessage ->
                    snackbarHostState.showSnackbar(effect.message.resolve(context))
            }
        }
    }

    Scaffold(
        modifier = Modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                ),
                title = { Text(stringResource(R.string.notification_settings_title)) },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    PetitHelpButton(workbenchId = "notifications")
                },
            )
        },
    ) { padding ->
        LazyColumn(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
            contentPadding = PaddingValues(MaaDesignTokens.Spacing.lg),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            item(key = "live") { RunNotificationCard(state, viewModel::onIntent, onOpenLiveStyle) }
            item(key = "internal") { InternalCard(state, viewModel::onIntent) }
            item(key = "star_order") { StarOrderReminderCard(state, viewModel::onIntent) }
            item(key = "triggers") { TriggerCard(state, viewModel::onIntent) }
            item(key = "task_alerts") { TaskAlertsAndIntervalsCard(state, viewModel::onIntent) }
            item(key = "task_filter") { TaskNotificationFilterCard(state, viewModel::onIntent) }
            item(key = "schedule_quiet") { NotificationScheduleAndQuietCard(state, viewModel::onIntent) }
            item(key = "template") { NotificationTemplateCard(state, viewModel::onIntent) }
            items(NOTIFICATION_PROVIDER_ORDER, key = { it }) { id ->
                ProviderCard(id, state, viewModel::onIntent)
            }
            item(key = "test") { ExternalTestCard(state, viewModel::onIntent) }
        }
    }
}

@Composable
private fun InternalCard(state: NotificationUiState, onIntent: (NotificationIntent) -> Unit) {
    val enabled = state.eventLevel != EventNotificationLevel.OFF
    MaaCard(title = stringResource(R.string.notification_section_internal)) {
        // 三档枚举摊成两个开关：关掉整档与「要不要弹横幅」是两个决定，
        // 摆成三选一会让「关」和「静默」看着像同一列的两种提醒方式
        SettingSearchTarget(SettingAnchors.NOTIFY_ENABLE) {
            MaaSwitchRow(
                label = stringResource(R.string.notification_enable),
                checked = enabled,
                onCheckedChange = {
                    onIntent(
                        NotificationIntent.SetEventLevel(
                            if (it) EventNotificationLevel.DEFAULT else EventNotificationLevel.OFF,
                        ),
                    )
                },
            )
        }
        AnimatedVisibility(visible = enabled) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_popup),
                    checked = state.eventLevel == EventNotificationLevel.HIGH,
                    onCheckedChange = {
                        onIntent(
                            NotificationIntent.SetEventLevel(
                                if (it) EventNotificationLevel.HIGH else EventNotificationLevel.DEFAULT,
                            ),
                        )
                    },
                )
                val title = stringResource(R.string.notification_test_title)
                val body = stringResource(R.string.notification_test_message)
                MaaButton(
                    onClick = { onIntent(NotificationIntent.SendInternalTest(title, body)) },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(stringResource(R.string.notification_send_test))
                }
            }
        }
    }
}

@Composable
private fun TriggerCard(state: NotificationUiState, onIntent: (NotificationIntent) -> Unit) {
    MaaCard(title = stringResource(R.string.notification_section_external)) {
        Column {
            MaaSwitchRow(
                label = stringResource(R.string.notification_send_on_start),
                checked = state.unifiedPolicy.sendOnStart,
                onCheckedChange = { value ->
                    onIntent(NotificationIntent.UpdateUnifiedPolicy { it.copy(sendOnStart = value) })
                },
            )
            Text(
                text = stringResource(R.string.notification_send_on_start_desc),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_ON_COMPLETE) {
            MaaSwitchRow(
                label = stringResource(R.string.notification_send_on_complete),
                checked = state.settings.sendOnComplete.toPrefBoolean(default = true),
                onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(sendOnComplete = value.toString()) }) },
            )
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_ON_ERROR) {
            MaaSwitchRow(
                label = stringResource(R.string.notification_send_on_error),
                checked = state.settings.sendOnError.toPrefBoolean(default = true),
                onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(sendOnError = value.toString()) }) },
            )
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_ON_SERVICE_DIED) {
            MaaSwitchRow(
                label = stringResource(R.string.notification_send_on_service_died),
                checked = state.settings.sendOnServiceDied.toPrefBoolean(),
                onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(sendOnServiceDied = value.toString()) }) },
            )
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_ON_MANUAL_STOP) {
            Column {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_send_on_manual_stop),
                    checked = state.settings.sendOnManualStop.toPrefBoolean(),
                    onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(sendOnManualStop = value.toString()) }) },
                )
                Text(
                    text = stringResource(R.string.notification_send_on_manual_stop_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        Column {
            MaaSwitchRow(
                label = stringResource(R.string.notification_external_alert_push),
                checked = state.unifiedPolicy.externalAlertPushEnabled,
                onCheckedChange = { value ->
                    onIntent(NotificationIntent.UpdateUnifiedPolicy { it.copy(externalAlertPushEnabled = value) })
                },
            )
            Text(
                text = stringResource(R.string.notification_external_alert_push_desc),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Column {
            MaaSwitchRow(
                label = stringResource(R.string.notification_external_time_limit_push),
                checked = state.unifiedPolicy.externalTimeLimitPushEnabled,
                onCheckedChange = { value ->
                    onIntent(NotificationIntent.UpdateUnifiedPolicy { it.copy(externalTimeLimitPushEnabled = value) })
                },
            )
            Text(
                text = stringResource(R.string.notification_external_time_limit_push_desc),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_PROGRESS) {
            val progressEnabled = state.settings.progressNotifyEnabled.toPrefBoolean()
            val selectedInterval = ProgressNotifyInterval.parse(state.settings.progressNotifyIntervalMinutes)
            val intervalOptions = remember(selectedInterval) {
                (ProgressNotifyInterval.PRESET_MINUTES + selectedInterval).distinct().sorted()
            }
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_progress_enabled),
                    checked = progressEnabled,
                    onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(progressNotifyEnabled = value.toString()) }) },
                )
                Text(
                    text = stringResource(R.string.notification_progress_enabled_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                AnimatedVisibility(visible = progressEnabled) {
                    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        MaaFieldLabel(stringResource(R.string.notification_progress_interval))
                        MaaSingleChoiceFlow(
                            options = intervalOptions.map { mins ->
                                mins to stringResource(R.string.notification_progress_interval_minutes_fmt, mins)
                            },
                            selected = selectedInterval,
                            onSelect = { mins ->
                                val normalized = ProgressNotifyInterval.normalize(mins)
                                onIntent(
                                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                                        policy.copy(throttle = policy.throttle.copy(progressIntervalMin = normalized))
                                    },
                                )
                            },
                        )
                    }
                }
            }
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_FISHING_SUMMARY) {
            Column {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_include_fishing_summary),
                    checked = state.settings.includeFishingSummary.toPrefBoolean(default = true),
                    onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(includeFishingSummary = value.toString()) }) },
                )
                Text(
                    text = stringResource(R.string.notification_include_fishing_summary_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_COMPACT_REPORT) {
            Column {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_compact_report),
                    checked = state.settings.compactReport.toPrefBoolean(),
                    onCheckedChange = { value ->
                        onIntent(
                            NotificationIntent.UpdateUnifiedPolicy { policy ->
                                val nextPreset = when {
                                    value -> NotificationTemplatePreset.COMPACT
                                    policy.template.preset == NotificationTemplatePreset.COMPACT ->
                                        NotificationTemplatePreset.DEFAULT
                                    else -> policy.template.preset
                                }
                                policy.copy(template = policy.template.copy(preset = nextPreset))
                            },
                        )
                    },
                )
                Text(
                    text = stringResource(R.string.notification_compact_report_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_LOG_DETAILS) {
            MaaSwitchRow(
                label = stringResource(R.string.notification_include_log_details),
                checked = state.settings.includeLogDetails.toPrefBoolean(),
                onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(includeLogDetails = value.toString()) }) },
            )
        }
        SettingSearchTarget(SettingAnchors.NOTIFY_SCREENSHOT) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_attach_screenshot),
                    checked = state.settings.attachScreenshot.toPrefBoolean(),
                    onCheckedChange = { value -> onIntent(NotificationIntent.UpdateSettings { copy(attachScreenshot = value.toString()) }) },
                )
                Text(
                    text = stringResource(R.string.notification_attach_screenshot_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                NotificationScreenshotUidMaskToggle(state = state, onIntent = onIntent)
            }
        }
    }
}

@Composable
private fun ExternalTestCard(state: NotificationUiState, onIntent: (NotificationIntent) -> Unit) {
    val title = stringResource(R.string.notification_test_title)
    val body = stringResource(R.string.notification_test_message)
    MaaCard(title = stringResource(R.string.notification_section_test)) {
        MaaButton(
            onClick = { onIntent(NotificationIntent.SendExternalTest(title, body)) },
            modifier = Modifier.fillMaxWidth(),
            enabled = state.enabledProviders.isNotEmpty(),
        ) {
            Text(stringResource(R.string.notification_send_test))
        }
    }
}

private val REMOTE_BOT_PROVIDER_IDS = setOf("Telegram", "Discord", "KOOK", "QQBot", "WeChatClawBot")

@Composable
private fun ProviderCard(
    id: String,
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val enabled = id in state.enabledProviders
    val autoPushEnabled = id !in state.pausedAutoProviders
    val isRemoteBot = id in REMOTE_BOT_PROVIDER_IDS
    MaaCard(
        title = stringResource(providerNameRes(id)),
        trailing = {
            Row(verticalAlignment = Alignment.CenterVertically) {
                if (isRemoteBot) {
                    PetitHelpButton(workbenchId = "remote_bots")
                }
                MaaSwitch(
                    checked = enabled,
                    onCheckedChange = { onIntent(NotificationIntent.ToggleProvider(id, it)) },
                )
            }
        },
    ) {
        AnimatedVisibility(visible = enabled) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                MaaSwitchRow(
                    label = stringResource(R.string.notification_provider_auto_push),
                    checked = autoPushEnabled,
                    onCheckedChange = { onIntent(NotificationIntent.ToggleProviderAutoPush(id, it)) },
                )
                if (!autoPushEnabled) {
                    Text(
                        text = stringResource(R.string.notification_provider_auto_push_paused_hint),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                ProviderConfig(id, state, onIntent)
            }
        }
    }
}

@Composable
private fun ProviderConfig(
    id: String,
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val settings = state.settings
    when (id) {
        "ServerChan" -> Field(
            value = settings.serverChanSendKey,
            label = stringResource(R.string.notification_label_send_key),
            placeholder = "SCT… / sctp… / scx-…",
            onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(serverChanSendKey = v) }) },
        )

        "Telegram" -> {
            BotTokenSecretField(
                platformId = BotPlatformIds.TELEGRAM,
                label = stringResource(R.string.notification_label_bot_token),
                hasSavedSecret = state.telegramHasSecret || settings.telegramBotToken.isNotBlank(),
                onIntent = onIntent,
            )
            Field(
                value = settings.telegramChatId,
                label = stringResource(R.string.notification_label_chat_id),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(telegramChatId = v) }) },
            )
            Field(
                value = settings.telegramTopicId,
                label = stringResource(R.string.notification_label_topic_id),
                placeholder = stringResource(R.string.notification_placeholder_optional),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(telegramTopicId = v) }) },
            )
            Field(
                value = settings.telegramAdminUserId,
                label = stringResource(R.string.notification_label_admin_user_id),
                placeholder = stringResource(R.string.notification_placeholder_admin_user_id),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(telegramAdminUserId = v) }) },
            )
            RemoteListenerSwitchBlock(
                checked = settings.telegramCommandListenerEnabled.toPrefBoolean(),
                running = state.telegramListenerRunning,
                hint = stringResource(R.string.notification_telegram_listener_hint),
                onCheckedChange = { v ->
                    onIntent(NotificationIntent.UpdateSettings { copy(telegramCommandListenerEnabled = v.toString()) })
                },
            )
        }

        "Discord" -> {
            BotTokenSecretField(
                platformId = BotPlatformIds.DISCORD,
                label = stringResource(R.string.notification_label_bot_token),
                hasSavedSecret = state.discordHasSecret || settings.discordBotToken.isNotBlank(),
                onIntent = onIntent,
            )
            Field(
                value = settings.discordUserId,
                label = stringResource(R.string.notification_label_user_id),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(discordUserId = v) }) },
            )
            RemoteListenerSwitchBlock(
                checked = settings.discordCommandListenerEnabled.toPrefBoolean(),
                running = state.discordListenerRunning,
                hint = stringResource(R.string.notification_discord_listener_hint),
                onCheckedChange = { v ->
                    onIntent(NotificationIntent.UpdateSettings { copy(discordCommandListenerEnabled = v.toString()) })
                },
            )
        }

        "DingTalk" -> {
            Field(
                value = settings.dingTalkAccessToken,
                label = stringResource(R.string.notification_label_access_token),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(dingTalkAccessToken = v) }) },
            )
            Field(
                value = settings.dingTalkSecret,
                label = stringResource(R.string.notification_label_secret),
                placeholder = stringResource(R.string.notification_placeholder_optional_signing_secret),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(dingTalkSecret = v) }) },
            )
        }

        "KOOK" -> {
            BotTokenSecretField(
                platformId = BotPlatformIds.KOOK,
                label = stringResource(R.string.notification_label_bot_token),
                hasSavedSecret = state.kookHasSecret || settings.kookBotToken.isNotBlank(),
                onIntent = onIntent,
            )
            Field(
                value = settings.kookTargetId,
                label = stringResource(R.string.notification_label_kook_target_id),
                placeholder = stringResource(R.string.notification_placeholder_kook_target_id),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(kookTargetId = v) }) },
            )
            MaaSwitchRow(
                label = stringResource(R.string.notification_kook_direct_message),
                checked = settings.kookDirectMessage.toPrefBoolean(),
                onCheckedChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(kookDirectMessage = v.toString()) }) },
            )
            Field(
                value = settings.kookAdminUserId,
                label = stringResource(R.string.notification_label_admin_user_id),
                placeholder = stringResource(R.string.notification_placeholder_admin_user_id),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(kookAdminUserId = v) }) },
            )
            RemoteListenerSwitchBlock(
                checked = settings.kookCommandListenerEnabled.toPrefBoolean(),
                running = state.kookListenerRunning,
                hint = stringResource(R.string.notification_kook_listener_hint),
                onCheckedChange = { v ->
                    onIntent(NotificationIntent.UpdateSettings { copy(kookCommandListenerEnabled = v.toString()) })
                },
            )
        }

        "Discord Webhook" -> Field(
            value = settings.discordWebhookUrl,
            label = stringResource(R.string.notification_label_webhook_url),
            placeholder = "https://discord.com/api/webhooks/…",
            onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(discordWebhookUrl = v) }) },
        )

        "SMTP" -> {
            val useSsl = settings.smtpUseSsl.toPrefBoolean()
            Field(
                value = settings.smtpServer,
                label = stringResource(R.string.notification_label_smtp_server),
                placeholder = "smtp.example.com",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpServer = v) }) },
            )
            Field(
                value = settings.smtpPort,
                label = stringResource(R.string.notification_label_smtp_port),
                placeholder = if (useSsl) "465" else "587",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpPort = v) }) },
            )
            MaaSwitchRow(
                label = stringResource(R.string.notification_use_ssl),
                checked = useSsl,
                onCheckedChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpUseSsl = v.toString()) }) },
            )
            Text(
                text = stringResource(
                    if (useSsl) R.string.notification_smtp_tls_hint_ssl
                    else R.string.notification_smtp_tls_hint_starttls,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            MaaSwitchRow(
                label = stringResource(R.string.notification_requires_auth),
                checked = settings.smtpRequireAuthentication.toPrefBoolean(),
                onCheckedChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpRequireAuthentication = v.toString()) }) },
            )
            Field(
                value = settings.smtpUser,
                label = stringResource(R.string.notification_label_smtp_user),
                placeholder = stringResource(R.string.notification_placeholder_optional_required_when_auth),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpUser = v) }) },
            )
            Field(
                value = settings.smtpPassword,
                label = stringResource(R.string.notification_label_smtp_password),
                placeholder = stringResource(R.string.notification_placeholder_optional_required_when_auth),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpPassword = v) }) },
            )
            Field(
                value = settings.smtpFrom,
                label = stringResource(R.string.notification_label_from),
                placeholder = "sender@example.com",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpFrom = v) }) },
            )
            Field(
                value = settings.smtpTo,
                label = stringResource(R.string.notification_label_to),
                placeholder = "receiver@example.com",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(smtpTo = v) }) },
            )
        }

        "Bark" -> {
            Field(
                value = settings.barkServer,
                label = stringResource(R.string.notification_label_server_url),
                placeholder = "https://api.day.app",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(barkServer = v) }) },
            )
            Field(
                value = settings.barkSendKey,
                label = stringResource(R.string.notification_label_bark_send_key),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(barkSendKey = v) }) },
            )
        }

        "Qmsg" -> {
            Field(
                value = settings.qmsgServer,
                label = stringResource(R.string.notification_label_qmsg_server),
                placeholder = "https://qmsg.zendee.cn",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qmsgServer = v) }) },
            )
            Field(
                value = settings.qmsgKey,
                label = stringResource(R.string.notification_label_qmsg_key),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qmsgKey = v) }) },
            )
            Field(
                value = settings.qmsgUser,
                label = stringResource(R.string.notification_label_user_qq),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qmsgUser = v) }) },
            )
            Field(
                value = settings.qmsgBot,
                label = stringResource(R.string.notification_label_bot_qq),
                placeholder = stringResource(R.string.notification_placeholder_optional),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qmsgBot = v) }) },
            )
        }

        "QmsgV3" -> {
            Field(
                value = settings.qmsgV3Key,
                label = stringResource(R.string.notification_label_qmsg_key),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qmsgV3Key = v) }) },
            )
            Field(
                value = settings.qmsgV3Group,
                label = stringResource(R.string.notification_label_qmsg_group),
                placeholder = stringResource(R.string.notification_placeholder_qmsg_group),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qmsgV3Group = v) }) },
            )
        }

        "Gotify" -> {
            Field(
                value = settings.gotifyServer,
                label = stringResource(R.string.notification_label_server_url),
                placeholder = "https://gotify.example.com",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(gotifyServer = v) }) },
            )
            Field(
                value = settings.gotifyToken,
                label = stringResource(R.string.notification_label_application_token),
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(gotifyToken = v) }) },
            )
        }

        "CustomWebhook" -> {
            Field(
                value = settings.customWebhookUrl,
                label = stringResource(R.string.notification_label_webhook_url),
                placeholder = "https://…",
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(customWebhookUrl = v) }) },
            )
            Field(
                value = settings.customWebhookHeaders,
                label = stringResource(R.string.notification_label_webhook_headers),
                placeholder = "Content-Type: application/json",
                singleLine = false,
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(customWebhookHeaders = v) }) },
            )
            Field(
                value = settings.customWebhookBody,
                label = stringResource(R.string.notification_label_request_body_template),
                placeholder = """{"title":"{title}","content":"{content}"}""",
                singleLine = false,
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(customWebhookBody = v) }) },
            )
            MaaSwitchRow(
                label = stringResource(R.string.notification_label_webhook_allow_local),
                checked = settings.customWebhookAllowLocalNetwork.toPrefBoolean(),
                onCheckedChange = { checked ->
                    onIntent(
                        NotificationIntent.UpdateSettings {
                            copy(customWebhookAllowLocalNetwork = checked.toString())
                        },
                    )
                },
            )
            Text(
                text = stringResource(R.string.notification_desc_webhook_allow_local),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Text(
                text = stringResource(R.string.notification_supported_placeholders_v2),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }

        "QQBot" -> QqBotConfigSection(state = state, onIntent = onIntent)

        "WeChatClawBot" -> WeChatClawBotConfigSection(state = state, onIntent = onIntent)
    }
}

@Composable
private fun RemoteListenerSwitchBlock(
    checked: Boolean,
    running: Boolean,
    hint: String,
    onCheckedChange: (Boolean) -> Unit,
) {
    MaaSwitchRow(
        label = stringResource(R.string.notification_remote_command_listener),
        checked = checked,
        onCheckedChange = onCheckedChange,
    )
    val statusText = when {
        running -> stringResource(R.string.notification_remote_listener_status_running)
        checked -> stringResource(R.string.notification_remote_listener_status_waiting)
        else -> stringResource(R.string.notification_remote_listener_status_off)
    }
    val statusColor = when {
        running -> MaterialTheme.colorScheme.primary
        checked -> MaterialTheme.colorScheme.tertiary
        else -> MaterialTheme.colorScheme.onSurfaceVariant
    }
    Text(
        text = statusText,
        style = MaterialTheme.typography.labelMedium,
        color = statusColor,
    )
    Text(
        text = hint,
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
    )
}

@Composable
private fun Field(
    value: String,
    label: String,
    placeholder: String = "",
    singleLine: Boolean = true,
    onValueChange: (String) -> Unit,
) {
    ITextField(
        value = value,
        onValueChange = onValueChange,
        label = label,
        placeholder = placeholder,
        singleLine = singleLine,
    )
}

/** 渠道名不进 [NOTIFICATION_PROVIDER_ORDER]：那份是持久化的 id，这里是展示用的译名 */
private fun providerNameRes(id: String): Int = when (id) {
    "ServerChan" -> R.string.notification_provider_server_chan
    "Telegram" -> R.string.notification_provider_telegram
    "Discord" -> R.string.notification_provider_discord
    "DingTalk" -> R.string.notification_provider_ding_talk
    "KOOK" -> R.string.notification_provider_kook
    "Discord Webhook" -> R.string.notification_provider_discord_webhook
    "SMTP" -> R.string.notification_provider_smtp
    "Bark" -> R.string.notification_provider_bark
    "Qmsg" -> R.string.notification_provider_qmsg
    "QmsgV3" -> R.string.notification_provider_qmsg_v3
    "Gotify" -> R.string.notification_provider_gotify
    "QQBot" -> R.string.notification_provider_qq_bot
    "WeChatClawBot" -> R.string.notification_provider_wechat_clawbot
    else -> R.string.notification_provider_custom_webhook
}
