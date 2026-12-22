package com.aliothmoon.maafw.di

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.ExternalNotificationService
import com.aliothmoon.maafw.notification.FishingReportSummaryCollector
import com.aliothmoon.maafw.notification.NotificationCenter
import com.aliothmoon.maafw.notification.NotificationEventBridge
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.RunEventNotifier
import com.aliothmoon.maafw.notification.StarOrderReminderScheduler
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsBus
import io.github.huanxin886.petitmeow.core.notification.NotificationRateLimiter
import com.aliothmoon.maafw.notification.live.FocusSequenceStore
import com.aliothmoon.maafw.notification.live.LiveCapabilityProbe
import com.aliothmoon.maafw.notification.live.RunNotificationFactory
import com.aliothmoon.maafw.notification.live.RunNotificationTester
import com.aliothmoon.maafw.notification.live.TrackerIconStore
import com.aliothmoon.maafw.notification.live.XmsfNetworkGate
import com.aliothmoon.maafw.notification.provider.BarkProvider
import com.aliothmoon.maafw.notification.provider.CustomWebhookProvider
import com.aliothmoon.maafw.notification.provider.DingTalkProvider
import com.aliothmoon.maafw.notification.provider.DiscordProvider
import com.aliothmoon.maafw.notification.provider.DiscordWebhookProvider
import com.aliothmoon.maafw.notification.provider.GotifyProvider
import com.aliothmoon.maafw.notification.provider.KookProvider
import com.aliothmoon.maafw.notification.provider.QmsgProvider
import com.aliothmoon.maafw.notification.provider.QmsgV3Provider
import com.aliothmoon.maafw.notification.provider.QqBotProvider
import com.aliothmoon.maafw.notification.provider.ServerChanProvider
import com.aliothmoon.maafw.notification.provider.SmtpProvider
import com.aliothmoon.maafw.notification.provider.TelegramProvider
import com.aliothmoon.maafw.notification.provider.WeChatClawBotProvider
import com.aliothmoon.maafw.notification.qqbot.AndroidQqBotGatewayForegroundBridge
import com.aliothmoon.maafw.notification.qqbot.DefaultQqBotRemoteControlPort
import com.aliothmoon.maafw.notification.qqbot.OkHttpQqBotWebSocketConnector
import com.aliothmoon.maafw.notification.qqbot.QqBotApiClient
import com.aliothmoon.maafw.notification.qqbot.QqBotApiEndpoints
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandHandler
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayForegroundBridge
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayManager
import com.aliothmoon.maafw.notification.qqbot.QqBotRemoteControlPort
import com.aliothmoon.maafw.notification.qqbot.QqBotSecretStore
import com.aliothmoon.maafw.notification.qqbot.QqBotStatusSnapshotProvider
import com.aliothmoon.maafw.notification.qqbot.QqBotTokenManager
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketConnector
import com.aliothmoon.maafw.notification.remote.DiscordCommandListener
import com.aliothmoon.maafw.notification.remote.KookCommandListener
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.notification.remote.TelegramCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatClawBotApiClient
import com.aliothmoon.maafw.notification.remote.wechat.WeChatCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSecretStore
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionController
import com.aliothmoon.maafw.util.HttpClientHelper
import org.koin.android.ext.koin.androidContext
import org.koin.core.qualifier.named
import org.koin.dsl.module
import timber.log.Timber

val notificationModule = module {
    single { NotificationSettingsManager(androidContext()) }
    single {
        NotificationRateLimiter(
            onOverflow = { msg -> Timber.w("NotificationRateLimiter: %s", msg) },
        )
    }
    single { RunEventNotifier(androidContext(), get()) }

    // 运行通知的三种展示方式：前台服务按它们拼进度通知，通知设置页读能力、发测试
    single { LiveCapabilityProbe(androidContext(), get()) }
    single { FocusSequenceStore(androidContext()) }
    single { TrackerIconStore(androidContext(), get()) }
    single { RunNotificationFactory(androidContext(), get(), get(), get()) }
    single { XmsfNetworkGate(androidContext(), get(), get(named<AppCoroutineScope>())) }
    single { RunNotificationTester(androidContext(), get(), get(), get(), get(named<AppCoroutineScope>())) }

    // QQ 官方 Bot 加密凭据、API v2 客户端与私聊指令 WebSocket 网关
    single { QqBotSecretStore.create(androidContext()) }
    single { QqBotTokenManager(get()) }
    single { QqBotApiClient(httpClient = get(), tokenManager = get()) }
    single {
        val renderer = get<LocalizedTextRenderer>()
        val context = androidContext()
        val profitEstimator by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
            FishProfitEstimator.fromAssets(context)
        }
        QqBotStatusSnapshotProvider.create(
            progressAggregator = get(),
            runnerPort = get(),
            servicePort = get(),
            configurationStore = get(),
            projectRepository = get(),
            appSettingsManager = get(),
            profitEstimator = { sessions ->
                buildNotificationProfitEstimate(
                    sessions = sessions,
                    estimator = profitEstimator,
                    renderText = renderer::render,
                )
            },
        )
    }
    single<QqBotRemoteControlPort> {
        val renderer = get<LocalizedTextRenderer>()
        DefaultQqBotRemoteControlPort(
            configurationStore = get(),
            runLauncherProvider = { get() },
            runnerPort = get(),
            progressAggregator = get(),
            renderText = renderer::render,
        )
    }
    single<QqBotWebSocketConnector> { OkHttpQqBotWebSocketConnector(get()) }
    single<QqBotGatewayForegroundBridge> { AndroidQqBotGatewayForegroundBridge(androidContext()) }
    single {
        val renderer = get<LocalizedTextRenderer>()
        QqBotCommandHandler(
            apiClient = get(),
            statusSnapshotProvider = get(),
            appVersion = BuildConfig.VERSION_NAME,
            renderText = renderer::render,
            isGatewayOnline = { get<QqBotGatewayManager>().state.value.isOnline },
            remoteControlPort = get(),
        )
    }
    single {
        QqBotGatewayManager(
            settingsManager = get(),
            secretStore = get(),
            tokenManager = get(),
            apiClient = get(),
            commandHandler = get(),
            wsConnector = get(),
            foregroundBridge = get(),
            appScope = get(named<AppCoroutineScope>()),
        )
    }

    // 跨渠道统一远程指令引擎与 Telegram / Discord / KOOK 双向指令监听器（全部默认关闭，零静默联网）
    single {
        val renderer = get<LocalizedTextRenderer>()
        RemoteCommandEngine(
            statusSnapshotProvider = get(),
            remoteControlPort = get(),
            appVersion = BuildConfig.VERSION_NAME,
            renderText = renderer::render,
        )
    }
    single {
        TelegramCommandListener(
            httpClient = get(),
            settingsManager = get(),
            engine = get(),
            appScope = get(named<AppCoroutineScope>()),
        )
    }
    single {
        DiscordCommandListener(
            httpClient = get(),
            wsConnector = get(),
            settingsManager = get(),
            engine = get(),
            appScope = get(named<AppCoroutineScope>()),
        )
    }
    single {
        KookCommandListener(
            httpClient = get(),
            wsConnector = get(),
            settingsManager = get(),
            engine = get(),
            appScope = get(named<AppCoroutineScope>()),
        )
    }
    single { WeChatSecretStore.create(androidContext()) }
    single { WeChatClawBotApiClient(get()) }
    single { WeChatSessionController(secretStore = get()) }
    single {
        WeChatCommandListener(
            apiClient = get(),
            secretStore = get(),
            settingsManager = get(),
            engine = get(),
            appScope = get(named<AppCoroutineScope>()),
            sessionController = get(),
        )
    }

    single {
        val http = get<HttpClientHelper>()
        val settings = get<NotificationSettingsManager>()
        val qqBotSecretStore = get<QqBotSecretStore>()
        val weChatSecretStore = get<WeChatSecretStore>()
        val renderer = get<LocalizedTextRenderer>()
        ExternalNotificationService(
            settingsManager = settings,
            providerList = listOf(
                ServerChanProvider(http, settings),
                TelegramProvider(http, settings),
                DiscordProvider(http, settings),
                DingTalkProvider(http, settings),
                KookProvider(http, settings),
                DiscordWebhookProvider(http, settings),
                SmtpProvider(settings),
                BarkProvider(http, settings),
                QmsgProvider(http, settings),
                QmsgV3Provider(http, settings),
                GotifyProvider(http, settings),
                CustomWebhookProvider(http, settings),
                QqBotProvider(
                    apiClient = get(),
                    settingsManager = settings,
                    secretStore = qqBotSecretStore,
                    renderText = renderer::render,
                ),
                WeChatClawBotProvider(
                    apiClient = get(),
                    settingsManager = settings,
                    secretStore = weChatSecretStore,
                    sessionController = get(),
                ),
            ),
            scope = get(named<AppCoroutineScope>()),
            secretFingerprintProvider = { providerId ->
                when (providerId) {
                    QqBotApiEndpoints.PROVIDER_ID -> qqBotSecretStore.secretFingerprint()
                    WeChatSessionController.PROVIDER_ID -> weChatSecretStore.tokenFingerprintFlow.value
                    else -> ""
                }
            },
            rateLimiter = get(),
        )
    }

    single {
        val renderer = get<LocalizedTextRenderer>()
        val center = get<NotificationCenter>()
        StarOrderReminderScheduler(
            settingsManager = get(),
            eventNotifier = get(),
            externalService = get(),
            renderText = renderer::render,
            appScope = get(named<AppCoroutineScope>()),
            policyRevisions = center.policyRevisions,
            rateLimiter = get(),
        )
    }

    single {
        val renderer = get<LocalizedTextRenderer>()
        val context = androidContext()
        val profitEstimator by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
            FishProfitEstimator.fromAssets(context)
        }
        NotificationCenter(
            eventNotifier = get(),
            external = get(),
            settings = get(),
            recorder = get(),
            renderText = renderer::render,
            servicePort = get(),
            // 仅通过 FishingStatsBus 只读快照与 FishProfitEstimator 合规资产表汇总本轮钓鱼小结与收益估算
            fishingSummaryProvider = { runStartMs, runEndMs ->
                FishingReportSummaryCollector.collect(
                    snapshot = FishingStatsBus.state.value,
                    runStartMs = runStartMs,
                    runEndMs = runEndMs,
                    renderText = renderer::render,
                    profitEstimator = { sessions ->
                        buildNotificationProfitEstimate(
                            sessions = sessions,
                            estimator = profitEstimator,
                            renderText = renderer::render,
                        )
                    },
                    lastCatchName = AccountScopedStatsBus.hourlyState.value.lastCatch
                        ?.takeIf { rec -> rec.timestampMs in runStartMs..runEndMs }
                        ?.fishName,
                )
            },
            timingBottlenecksProvider = {
                NotificationEventBridge.extractTopBottlenecks(LiveRunMetricsBus.state.value, limit = 2)
            },
            rateLimiter = get(),
            observerScope = get(named<AppCoroutineScope>()),
        )
    }
}

internal fun buildNotificationProfitEstimate(
    sessions: List<FishingSessionRecord>,
    estimator: FishProfitEstimator,
    renderText: (UiText) -> String,
): NotificationReport.ProfitEstimate? {
    if (sessions.isEmpty() || estimator.catalogSize == 0) return null
    val est = estimator.estimateSessions(sessions)
    if (est.pricedCount <= 0 && est.unpricedCount <= 0 && est.excludedRadiantCount <= 0) return null
    return NotificationReport.ProfitEstimate(
        directWeightedCoins = est.directSellCoins,
        soupStrategyWeightedCoins = est.soupStrategyCoins.takeIf { est.soupPotCount > 0 },
        soupPotCount = est.soupPotCount,
        unpricedCount = est.unpricedCount,
        excludedRadiantCount = est.excludedRadiantCount,
        disclaimer = renderText(uiTextOf(R.string.notification_report_profit_disclaimer)),
    )
}
