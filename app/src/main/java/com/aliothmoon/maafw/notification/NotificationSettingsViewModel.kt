package com.aliothmoon.maafw.notification

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotTokenVault
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.live.LiveCapabilityProbe
import com.aliothmoon.maafw.notification.live.RunNotificationTester
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayManager
import com.aliothmoon.maafw.notification.qqbot.QqBotSecretStore
import com.aliothmoon.maafw.notification.qqbot.QqBotTokenManager
import com.aliothmoon.maafw.notification.remote.DiscordCommandListener
import com.aliothmoon.maafw.notification.remote.KookCommandListener
import com.aliothmoon.maafw.notification.remote.TelegramCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionController
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.settings.AppSettingsManager
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

/**
 * 通知设置页的 ViewModel
 *
 */
class NotificationSettingsViewModel(
    private val settingsManager: NotificationSettingsManager,
    private val appSettingsManager: AppSettingsManager,
    private val externalService: ExternalNotificationService,
    private val notificationCenter: NotificationCenter,
    private val eventNotifier: RunEventNotifier,
    private val liveProbe: LiveCapabilityProbe,
    private val liveTester: RunNotificationTester,
    private val qqBotSecretStore: QqBotSecretStore,
    private val qqBotGatewayManager: QqBotGatewayManager,
    private val qqBotTokenManager: QqBotTokenManager,
    private val telegramCommandListener: TelegramCommandListener,
    private val discordCommandListener: DiscordCommandListener,
    private val kookCommandListener: KookCommandListener,
    private val weChatCommandListener: WeChatCommandListener,
    private val weChatSessionController: WeChatSessionController,
    private val botTokenVault: BotTokenVault,
    private val starOrderReminderScheduler: StarOrderReminderScheduler,
    private val projectRepository: ProjectRepository,
) : ViewModel() {

    private val _uiState = MutableStateFlow(NotificationUiState())
    val uiState: StateFlow<NotificationUiState> = _uiState.asStateFlow()

    private val _effects = MutableSharedFlow<NotificationEffect>(
        extraBufferCapacity = 16,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val effects: SharedFlow<NotificationEffect> = _effects.asSharedFlow()

    init {
        viewModelScope.launch {
            settingsManager.settings.collect { settings ->
                weChatSessionController.syncFromSettings(settings)
                _uiState.update {
                    it.copy(
                        settings = settings,
                        enabledProviders = settings.enabledProviderIds().toSet(),
                        pausedAutoProviders = settings.pausedAutoProviderIds(),
                        unifiedPolicy = settings.resolvedUnifiedPolicy(),
                    )
                }
            }
        }
        viewModelScope.launch {
            appSettingsManager.eventNotificationLevel.collect { level ->
                _uiState.update { it.copy(eventLevel = level) }
            }
        }
        // 选择变了，实际生效的那一档跟着重算
        viewModelScope.launch {
            appSettingsManager.liveBackend.collect { preference ->
                _uiState.update { it.copy(livePreference = preference) }
                refreshLive()
            }
        }
        viewModelScope.launch {
            externalService.feedbackMessages.collect {
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(
                        it
                    )
                )
            }
        }
        viewModelScope.launch {
            qqBotSecretStore.hasAppSecret.collect { hasSecret ->
                _uiState.update { it.copy(qqBotHasSecret = hasSecret) }
            }
        }
        viewModelScope.launch {
            qqBotGatewayManager.state.collect { gwState ->
                _uiState.update { it.copy(qqBotGatewayState = gwState) }
            }
        }
        viewModelScope.launch {
            botTokenVault.telegramStore.hasSecret.collect { hasSecret ->
                _uiState.update { it.copy(telegramHasSecret = hasSecret) }
            }
        }
        viewModelScope.launch {
            botTokenVault.discordStore.hasSecret.collect { hasSecret ->
                _uiState.update { it.copy(discordHasSecret = hasSecret) }
            }
        }
        viewModelScope.launch {
            botTokenVault.kookStore.hasSecret.collect { hasSecret ->
                _uiState.update { it.copy(kookHasSecret = hasSecret) }
            }
        }
        viewModelScope.launch {
            qqBotGatewayManager.statusFlow.collect { snap ->
                _uiState.update { it.copy(botSessions = it.botSessions + (snap.platformId to snap)) }
            }
        }
        viewModelScope.launch {
            telegramCommandListener.statusFlow.collect { snap ->
                _uiState.update {
                    it.copy(
                        telegramListenerRunning = snap.isOnline,
                        botSessions = it.botSessions + (snap.platformId to snap),
                    )
                }
            }
        }
        viewModelScope.launch {
            discordCommandListener.statusFlow.collect { snap ->
                _uiState.update {
                    it.copy(
                        discordListenerRunning = snap.isOnline,
                        botSessions = it.botSessions + (snap.platformId to snap),
                    )
                }
            }
        }
        viewModelScope.launch {
            kookCommandListener.statusFlow.collect { snap ->
                _uiState.update {
                    it.copy(
                        kookListenerRunning = snap.isOnline,
                        botSessions = it.botSessions + (snap.platformId to snap),
                    )
                }
            }
        }
        viewModelScope.launch {
            weChatCommandListener.statusFlow.collect { snap ->
                _uiState.update { it.copy(botSessions = it.botSessions + (snap.platformId to snap)) }
            }
        }
        viewModelScope.launch {
            weChatSessionController.snapshot.collect { snap ->
                _uiState.update { it.copy(wechatSession = snap) }
            }
        }
        viewModelScope.launch {
            starOrderReminderScheduler.state.collect { st ->
                _uiState.update { it.copy(starOrderState = st) }
            }
        }
        viewModelScope.launch {
            projectRepository.state.collect { projectState ->
                if (projectState is ProjectState.Ready) {
                    val labels = projectState.definition.tasks.associate { task ->
                        task.name to task.label.ifBlank { task.name }
                    }
                    _uiState.update { it.copy(taskCatalogLabels = labels) }
                }
            }
        }
    }

    fun onIntent(intent: NotificationIntent) {
        when (intent) {
            is NotificationIntent.UpdateSettings -> viewModelScope.launch {
                settingsManager.update(intent.transform)
            }

            is NotificationIntent.UpdateUnifiedPolicy -> viewModelScope.launch {
                settingsManager.update { current -> current.withUnifiedPolicy(intent.transform) }
            }

            is NotificationIntent.ToggleProvider -> viewModelScope.launch {
                settingsManager.update { current ->
                    val ids = current.enabledProviderIds().toMutableList()
                    if (intent.enabled) {
                        if (intent.id !in ids) ids.add(intent.id)
                    } else {
                        ids.remove(intent.id)
                    }
                    current.copy(enabledProviders = ids.joinToString(","))
                }
            }

            is NotificationIntent.ToggleProviderAutoPush -> viewModelScope.launch {
                settingsManager.update { current ->
                    val paused = current.pausedAutoProviderIds().toMutableSet()
                    if (intent.autoPushEnabled) {
                        paused.remove(intent.id)
                    } else {
                        paused.add(intent.id)
                    }
                    current.copy(pausedAutoProviders = paused.sorted().joinToString(","))
                }
            }

            is NotificationIntent.SetEventLevel -> viewModelScope.launch {
                appSettingsManager.setEventNotificationLevel(intent.level)
            }

            is NotificationIntent.SendInternalTest ->
                eventNotifier.notifyTest(intent.title, intent.body)

            is NotificationIntent.SendExternalTest -> viewModelScope.launch {
                externalService.sendTestReport(notificationCenter.buildTestReportAsync(intent.title, intent.body))
            }

            is NotificationIntent.SetLiveBackend -> viewModelScope.launch {
                appSettingsManager.setLiveBackend(intent.backend)
            }

            NotificationIntent.RefreshLiveCapability -> viewModelScope.launch { refreshLive() }

            is NotificationIntent.SendLiveTest -> liveTester.send(intent.title, intent.body)

            is NotificationIntent.SaveQqBotSecret -> viewModelScope.launch {
                val ok = withContext(MaaDispatchers.IO) {
                    runCatching {
                        qqBotSecretStore.setAppSecret(intent.secret)
                        qqBotTokenManager.clear()
                    }.isSuccess
                }
                if (ok) {
                    externalService.receiptTracker.revoke("QQBot")
                }
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(
                        uiTextOf(
                            if (ok) R.string.qqbot_secret_saved_toast
                            else R.string.qqbot_secret_save_failed_toast,
                        ),
                    ),
                )
            }

            NotificationIntent.ClearQqBotSecret -> viewModelScope.launch {
                withContext(MaaDispatchers.IO) {
                    runCatching {
                        qqBotSecretStore.clearAppSecret()
                        qqBotTokenManager.clear()
                    }
                }
                externalService.receiptTracker.revoke("QQBot")
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(uiTextOf(R.string.qqbot_secret_cleared_toast)),
                )
            }

            NotificationIntent.RetryQqBotGateway -> qqBotGatewayManager.retryNow()

            is NotificationIntent.SaveWeChatToken -> viewModelScope.launch {
                val ok = withContext(MaaDispatchers.IO) {
                    weChatSessionController.saveToken(intent.token)
                }
                externalService.receiptTracker.revoke(WeChatSessionController.PROVIDER_ID)
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(
                        uiTextOf(
                            if (ok) R.string.wechat_token_saved_toast
                            else R.string.wechat_token_save_failed_toast,
                        ),
                    ),
                )
            }

            NotificationIntent.ClearWeChatToken -> viewModelScope.launch {
                withContext(MaaDispatchers.IO) {
                    weChatSessionController.clearToken()
                }
                externalService.receiptTracker.revoke(WeChatSessionController.PROVIDER_ID)
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(uiTextOf(R.string.wechat_token_cleared_toast)),
                )
            }

            NotificationIntent.BeginWeChatRebind -> {
                weChatSessionController.beginRebind()
            }

            NotificationIntent.CancelWeChatRebind -> {
                weChatSessionController.cancelRebind()
            }

            is NotificationIntent.SaveBotToken -> viewModelScope.launch {
                val saved = withContext(MaaDispatchers.IO) {
                    runCatching {
                        botTokenVault.setToken(intent.platformId, intent.token)
                    }.getOrDefault(false)
                }
                if (saved) {
                    externalService.receiptTracker.revoke(intent.platformId)
                    withContext(MaaDispatchers.IO) {
                        runCatching { clearLegacyBotTokenMirror(intent.platformId) }
                            .onFailure {
                                Timber.w(
                                    it,
                                    "NotificationSettingsViewModel: failed to clear legacy mirror for %s after secure save",
                                    intent.platformId,
                                )
                            }
                    }
                }
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(
                        uiTextOf(
                            if (saved) R.string.bot_token_saved_toast
                            else R.string.bot_token_save_failed_toast,
                        ),
                    ),
                )
            }

            is NotificationIntent.ClearBotToken -> viewModelScope.launch {
                withContext(MaaDispatchers.IO) {
                    runCatching {
                        botTokenVault.clearToken(intent.platformId)
                    }.onFailure {
                        Timber.w(it, "NotificationSettingsViewModel: failed to clear secure token for %s", intent.platformId)
                    }
                    runCatching {
                        clearLegacyBotTokenMirror(intent.platformId)
                    }.onFailure {
                        Timber.w(it, "NotificationSettingsViewModel: failed to clear legacy mirror for %s", intent.platformId)
                    }
                }
                externalService.receiptTracker.revoke(intent.platformId)
                _effects.tryEmit(
                    NotificationEffect.ShowMessage(uiTextOf(R.string.bot_token_cleared_toast)),
                )
            }

            is NotificationIntent.ReconnectBot -> when (intent.platformId) {
                BotPlatformIds.QQ -> qqBotGatewayManager.reconnect()
                BotPlatformIds.WECHAT -> weChatCommandListener.reconnect()
                BotPlatformIds.TELEGRAM -> telegramCommandListener.reconnect()
                BotPlatformIds.DISCORD -> discordCommandListener.reconnect()
                BotPlatformIds.KOOK -> kookCommandListener.reconnect()
                else -> Unit
            }
        }
    }

    private suspend fun clearLegacyBotTokenMirror(platformId: String) {
        settingsManager.update { current ->
            when (platformId) {
                BotPlatformIds.TELEGRAM -> if (current.telegramBotToken.isNotEmpty()) current.copy(telegramBotToken = "") else current
                BotPlatformIds.DISCORD -> if (current.discordBotToken.isNotEmpty()) current.copy(discordBotToken = "") else current
                BotPlatformIds.KOOK -> if (current.kookBotToken.isNotEmpty()) current.copy(kookBotToken = "") else current
                else -> current
            }
        }
    }

    /** 焦点通知权限是一次 ContentProvider 往返，不在主线程读 */
    private suspend fun refreshLive() {
        val capability = withContext(MaaDispatchers.IO) { liveProbe.refresh() }
        _uiState.update { it.copy(live = capability) }
    }
}
