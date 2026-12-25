package com.aliothmoon.maafw

import com.aliothmoon.maafw.i18n.AppLocales
import android.content.res.Configuration
import android.app.Application
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ProcessLifecycleOwner
import com.aliothmoon.maafw.ai.aiModule
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.capability.capabilityModule
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.dataset.DatasetCaptureBus
import com.aliothmoon.maafw.di.AppCoroutineScope
import com.aliothmoon.maafw.di.coreModule
import com.aliothmoon.maafw.di.logModule
import com.aliothmoon.maafw.di.notificationModule
import com.aliothmoon.maafw.di.overlayModule
import com.aliothmoon.maafw.di.privilegedModule
import com.aliothmoon.maafw.di.projectModule
import com.aliothmoon.maafw.di.runnerModule
import com.aliothmoon.maafw.di.scheduleModule
import com.aliothmoon.maafw.di.updateModule
import com.aliothmoon.maafw.di.viewModelModule
import com.aliothmoon.maafw.log.AppLogWriter
import com.aliothmoon.maafw.log.CrashHandler
import com.aliothmoon.maafw.log.LogTreeHolder
import com.aliothmoon.maafw.log.ProcessForensics
import com.aliothmoon.maafw.mcp.McpControlBridgeService
import com.aliothmoon.maafw.mcp.McpServerManager
import com.aliothmoon.maafw.mcp.mcpModule
import com.aliothmoon.maafw.memory.AppMemoryTrimCoordinator
import com.aliothmoon.maafw.bot.BotForegroundCoordinator
import com.aliothmoon.maafw.bot.BotForegroundHost
import com.aliothmoon.maafw.notification.StarOrderReminderScheduler
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayManager
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayService
import com.aliothmoon.maafw.notification.remote.DiscordCommandListener
import com.aliothmoon.maafw.notification.remote.KookCommandListener
import com.aliothmoon.maafw.notification.remote.TelegramCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatCommandListener
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.service.RunForegroundService
import com.aliothmoon.maafw.overlay.FloatingMinimapController
import com.aliothmoon.maafw.overlay.OverlayController
import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverManager
import com.aliothmoon.maafw.overlay.screensaver.ScreenSaverOverlayManager
import com.aliothmoon.maafw.privileged.PermissionManager
import com.aliothmoon.maafw.privileged.PrimaryScreenKeepOnSync
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.ScreenshotGallerySyncBus
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleMissedReporter
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.schedule.ShizukuDownMonitor
import com.aliothmoon.maafw.schedule.resyncScheduleAlarms
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.redeem.RedeemCodeSyncBus
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestStatsBus
import com.aliothmoon.maafw.stats.LegacyStatsRescueMigrator
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationEngine
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationResult
import com.aliothmoon.maafw.telemetry.TelemetryController
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import com.aliothmoon.maafw.ui.SessionMessagePresenter
import com.aliothmoon.maafw.ui.settings.ContributorsRepository
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.onStart
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import kotlin.time.Duration.Companion.seconds
import org.koin.android.ext.android.inject
import org.koin.android.ext.koin.androidContext
import org.koin.android.ext.koin.androidLogger
import org.koin.core.Koin
import org.koin.core.context.GlobalContext
import org.koin.core.context.startKoin
import org.koin.core.logger.Level
import org.koin.core.qualifier.named
import timber.log.Timber

class MaaFwApp : Application() {

    private val writer by inject<AppLogWriter>()
    private val settings by inject<AppSettingsManager>()
    @Volatile
    private var memoryTrimCoordinator: AppMemoryTrimCoordinator? = null
    private val initialScheduleSyncDone = AtomicBoolean(false)
    private val backpackStoreLock = Any()
    @Volatile
    private var cookingBackpackStoreInstance: CookingBackpackStore? = null

    /** 获取进程级做菜背包库存仓库，跟随多账号分账目录自动切换。 */
    fun getOrCreateCookingBackpackStore(): CookingBackpackStore {
        cookingBackpackStoreInstance?.let { return it }
        return synchronized(backpackStoreLock) {
            cookingBackpackStoreInstance ?: run {
                val statsRoot = AppPaths.storageLayoutOrNull()?.accountStatsDir
                    ?: File(filesDir, "account_stats")
                val defaultDir = File(statsRoot, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME)
                CookingBackpackStore(defaultDir).also { cookingBackpackStoreInstance = it }
            }
        }
    }

    override fun onCreate() {
        super.onCreate()
        // 重启中转等子进程不初始化
        if (getProcessName() != packageName) return
        AppTaskCollapseHelper.install(this)
        AppPaths.init(this)
        AppLocales.init(this)
        // 采集目录只需建一次；真正开不开由每轮开始时的开关决定
        DatasetCaptureBus.configure(filesDir)
        ScreenshotGallerySyncBus.configure(this)
        CrashHandler(
            onBeforeSystemCrash = { thread, throwable ->
                AppShutdownCoordinator.emergencyShutdownOnCrash(
                    reason = "uncaught_exception:${thread.name}:${throwable.javaClass.simpleName}",
                )
            },
        ).install()
        val app = this
        val koin = startKoin {
            androidLogger(if (BuildConfig.DEBUG) Level.DEBUG else Level.NONE)
            androidContext(app)
            modules(
                coreModule,
                projectModule,
                privilegedModule,
                runnerModule,
                logModule,
                notificationModule,
                overlayModule,
                scheduleModule,
                updateModule,
                viewModelModule,
                capabilityModule,
                mcpModule,
                aiModule,
            )
        }.koin
        writer.setup()
        LogTreeHolder(writer, settings.debugMode::value).setup()
        if (AppPaths.rootFallback) Timber.w("getExternalFilesDir returned null, falling back to %s", AppPaths.ROOT)
        // PermissionManager 在 postCreate 里才建，但它的授权观察器构造期就可能 bind()，
        // 连接器的 context 必须先行注入（backendProvider 依赖设置加载，只能在 postCreate 里给）
        RemoteServiceManager.initializeConnectors(this)
        val appScope = koin.get<CoroutineScope>(named<AppCoroutineScope>())
        // 严禁在 onTrimMemory 中通过 koin.getOrNull<T>() 解析惰性单例（会反向构造未初始化组件），
        // 统一经各组件弱引用登记的 *IfCreated 入口按需回收，RemoteServiceManager 为既初始化对象直接转发。
        memoryTrimCoordinator = AppMemoryTrimCoordinator(
            clearAvatarCache = { ContributorsRepository.clearActiveMemoryCacheIfCreated() },
            invalidateOfflineOcr = {
                val engine = OfflineOcrEngine.activeInstanceIfCreated()
                if (engine != null && engine.hasActiveSession()) {
                    // 投递至 IO 线程等锁串行释放：既不中断进行中的 OCR，也不阻塞主线程 onTrimMemory 回调
                    appScope.launch(Dispatchers.IO) {
                        runCatching { engine.invalidate() }
                            .onFailure { Timber.w(it, "AppMemoryTrimCoordinator: async OfflineOcrEngine.invalidate failed") }
                    }
                }
            },
        )
        appScope.launch {
            settings.loaded.first { it }
            withContext(Dispatchers.Main) { postCreate(koin) }
        }
        // 每次进程启动都重排一遍：不少 ROM 不给没开自启的 app 发开机广播，撤销精确闹钟权限
        // 也会杀进程、清闹钟。只靠 ScheduleBootReceiver，这些情况下定时会一直哑到下次覆盖安装
        appScope.launch {
            resyncScheduleAlarms(koin.get(), koin.get(), reason = "process start", holdLate = true)
            initialScheduleSyncDone.set(true)
            patrolSchedules(koin)
            // 开机广播、导入备份那几次重排判出来的漏触发也在这里取走；onStart 收上个进程没来得及补记的
            val reporter = koin.get<ScheduleMissedReporter>()
            koin.get<ScheduleAlarmManager>().missedQueued
                .onStart { emit(Unit) }
                .collect { reporter.reportMissed() }
        }
        // 只靠历史页的清理入口的话，不进那一页的用户会一直攒下去
        appScope.launch {
            runCatching { koin.get<RunSessionLogStore>().cleanup() }
                .onFailure { Timber.w(it, "run session log cleanup failed") }
        }
        // 启动阶段先执行链式存储迁移与旧账本无感救回，再初始化鱼获/收获/图鉴/多账号分账总线，不阻塞主线程 onCreate
        appScope.launch(Dispatchers.IO) {
            val layout = AppPaths.storageLayout()
            runCatching {
                val migrationEngine = StorageMigrationEngine(
                    layout = layout,
                    steps = listOf(LegacyStatsRescueMigrator.createMigrationStep()),
                )
                when (val result = migrationEngine.migrateToLatest()) {
                    is StorageMigrationResult.Migrated -> {
                        Timber.i(
                            "Storage migration completed v%d->v%d: %s",
                            result.fromVersion,
                            result.toVersion,
                            result.appliedSteps.joinToString(),
                        )
                    }
                    is StorageMigrationResult.Failed -> {
                        Timber.e(
                            result.cause,
                            "Storage migration failed [%s] step=%s rolledBack=%s: %s",
                            result.errorCode,
                            result.failedStep,
                            result.rolledBack,
                            result.message,
                        )
                    }
                    is StorageMigrationResult.UpToDate -> Unit
                }
                // 幂等补救：即使版本已是最新，仍扫描可能由旧备份恢复或异常中断遗留的孤儿账本与 unrecognized/
                LegacyStatsRescueMigrator.rescueIfNeeded(layout)
                // 一次性无损合并：将历史版本误写入 account_stats/{pickup,daily_todo,neighbors}/ 的默认账号数据合回 *_default
                LegacyStatsRescueMigrator.mergeSplitDefaultStatsDirsIfNeeded(layout)
            }.onFailure { Timber.w(it, "storage migration or legacy stats rescue failed") }

            val legacyFishingDir = layout.legacyFishingStatsDir
            val legacyHarvestDir = layout.legacyHarvestStatsDir
            val statsRootDir = layout.accountStatsDir
            val sharedCatalog = runCatching { HarvestCatalog.fromAssets(app) }.getOrDefault(HarvestCatalog.EMPTY)
            val pickupNormalizer = runCatching {
                val json = app.assets.open("data/pickup_ocr_corrections.json").bufferedReader().use { it.readText() }
                com.aliothmoon.maafw.stats.PickupOcrNormalizer.fromJson(json)
            }.getOrDefault(com.aliothmoon.maafw.stats.PickupOcrNormalizer())
            runCatching { FishingStatsBus.initialize(legacyFishingDir) }
                .onFailure { Timber.w(it, "fishing stats init failed") }
            runCatching {
                HarvestStatsBus.initialize(
                    storageDir = legacyHarvestDir,
                    catalogProvider = { sharedCatalog },
                )
            }.onFailure { Timber.w(it, "harvest stats init failed") }
            runCatching {
                AlbumProgressBus.initialize(
                    storageDir = layout.defaultAlbumDir,
                    catalogProvider = { sharedCatalog },
                )
            }.onFailure { Timber.w(it, "album progress init failed") }
            runCatching {
                com.aliothmoon.maafw.stats.PickupStatsBus.initialize(
                    storageDir = File(statsRootDir, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_PICKUP_DIR_NAME),
                    normalizerProvider = { pickupNormalizer },
                )
            }.onFailure { Timber.w(it, "pickup stats init failed") }
            runCatching {
                com.aliothmoon.maafw.stats.DailyTodoBus.initialize(
                    storageDir = File(statsRootDir, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_DAILY_TODO_DIR_NAME),
                )
                com.aliothmoon.maafw.stats.NeighborHandbookBus.initialize(
                    storageDir = File(statsRootDir, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_NEIGHBORS_DIR_NAME),
                )
            }.onFailure { Timber.w(it, "neighbor/todo store init failed") }
            settings.loaded.first { it }
            runCatching {
                val backpackStore = getOrCreateCookingBackpackStore()
                AccountScopedStatsBus.initialize(
                    statsRootDir = statsRootDir,
                    legacyFishingDir = legacyFishingDir,
                    legacyHarvestDir = legacyHarvestDir,
                    isRunActive = { LiveRunMetricsBus.state.value.runId != null },
                    onSwitchAccountScopedDirs = { dirs ->
                        FishingStatsBus.switchStorageDir(dirs.fishingDir)
                        HarvestStatsBus.switchStorageDir(dirs.harvestDir)
                        AlbumProgressBus.switchStorageDir(dirs.albumDir)
                        com.aliothmoon.maafw.stats.PickupStatsBus.switchStorageDir(dirs.pickupDir)
                        com.aliothmoon.maafw.stats.DailyTodoBus.switchStorageDir(dirs.dailyTodoDir)
                        com.aliothmoon.maafw.stats.NeighborHandbookBus.switchStorageDir(dirs.neighborsDir)
                        backpackStore.switchDir(dirs.backpackDir)
                    },
                    onFirstRealAccountCreated = { accountKey, _, _, _ ->
                        // 首次识别到首个真实账号时，将旧默认账本无损合并过去，防止升级后数据看似清零
                        LegacyStatsRescueMigrator.rescueIfNeeded(
                            layout = layout,
                            targetAccountKeyOverride = accountKey,
                        )
                    },
                )
                AccountScopedStatsBus.setMultiAccountEnabled(settings.multiAccountStatsEnabled.value)
            }.onFailure { Timber.w(it, "account scoped stats init failed") }
            runCatching { RedeemCodeSyncBus.initialize(koin.get()) }
                .onFailure { Timber.w(it, "redeem code sync bus init failed") }
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        // 系统配置一变，Application 的 Resources 就被重置回系统语言
        AppLocales.syncApplicationResources(this)
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        val coordinator = memoryTrimCoordinator ?: return
        if (GlobalContext.getOrNull() == null) return
        runCatching { coordinator.onTrimMemory(level) }
            .onFailure { Timber.w(it, "MaaFwApp.onTrimMemory(level=%d) failed", level) }
    }

    @Deprecated("Deprecated in Java")
    override fun onLowMemory() {
        super.onLowMemory()
        val coordinator = memoryTrimCoordinator ?: return
        if (GlobalContext.getOrNull() == null) return
        runCatching { coordinator.onLowMemory() }
            .onFailure { Timber.w(it, "MaaFwApp.onLowMemory failed") }
    }

    fun postCreate(koin: Koin) {
        koin.get<PermissionManager>()
        val provider = koin.get<AppSettingsManager>().startupBackend::value
        RemoteServiceManager.initialize(this, provider)
        koin.get<PrimaryScreenKeepOnSync>().start()
        koin.get<OverlayController>().setup()
        koin.get<SessionMessagePresenter>().setup()
        koin.get<ScreenSaverOverlayManager>().setup()
        koin.get<TelemetryController>().setup()
        // 要在 RemoteServiceManager.initialize 之后：状态监听挂上了，Shizuku 掉线才看得见
        koin.get<ShizukuDownMonitor>().start(koin.get(named<AppCoroutineScope>()))
        // 同上：特权进程的死讯与重连都要看着
        koin.get<ProcessForensics>().start(koin.get(named<AppCoroutineScope>()))
        // 外部 MCP 控制桥默认关闭，setup() 仅订阅设置变更，未开启时不监听端口也不起 FGS
        val mcpServerManager = koin.get<McpServerManager>()
        mcpServerManager.setup()
        // QQ 官方 Bot 私聊指令监听默认关闭，setup() 仅订阅设置流，未开启时严格零联网
        val qqBotGatewayManager = koin.get<QqBotGatewayManager>()
        qqBotGatewayManager.setup()
        // 多渠道双向远程指令监听默认关闭，startWatching() 仅订阅设置流，未开启时严格零联网
        val telegramCommandListener = koin.get<TelegramCommandListener>()
        val discordCommandListener = koin.get<DiscordCommandListener>()
        val kookCommandListener = koin.get<KookCommandListener>()
        val weChatCommandListener = koin.get<WeChatCommandListener>()
        val botForegroundCoordinator = koin.get<BotForegroundCoordinator>()
        val starOrderReminderScheduler = koin.get<StarOrderReminderScheduler>()
        telegramCommandListener.startWatching()
        discordCommandListener.startWatching()
        kookCommandListener.startWatching()
        weChatCommandListener.startWatching()
        botForegroundCoordinator.start()
        starOrderReminderScheduler.startWatching()
        registerShutdownHooks(
            koin,
            mcpServerManager,
            qqBotGatewayManager,
            telegramCommandListener,
            discordCommandListener,
            kookCommandListener,
            weChatCommandListener,
            botForegroundCoordinator,
            starOrderReminderScheduler,
        )
        // 进程级守护透明小地图浮窗隔离：切回无障碍或虚拟屏停止时（即使 Activity 在后台）立即撤窗
        observeFloatingMinimapIsolation(koin)
        // App 切回前台时巡检一次已挂起/晚到的定时闹钟（避免与冷启首次重排竞争）
        val appScope = koin.get<CoroutineScope>(named<AppCoroutineScope>())
        ProcessLifecycleOwner.get().lifecycle.addObserver(object : DefaultLifecycleObserver {
            override fun onStart(owner: LifecycleOwner) {
                if (initialScheduleSyncDone.get()) {
                    appScope.launch { patrolSchedules(koin) }
                }
            }
        })
    }

    private suspend fun patrolSchedules(koin: Koin) {
        runCatching {
            val store = koin.get<ScheduleStrategyStore>()
            koin.get<ScheduleAlarmManager>().patrol { store.strategies.value }
        }.onFailure { Timber.w(it, "schedule patrol failed") }
    }

    private fun registerShutdownHooks(
        koin: Koin,
        mcpServerManager: McpServerManager,
        qqBotGatewayManager: QqBotGatewayManager,
        telegramCommandListener: TelegramCommandListener,
        discordCommandListener: DiscordCommandListener,
        kookCommandListener: KookCommandListener,
        weChatCommandListener: WeChatCommandListener,
        botForegroundCoordinator: BotForegroundCoordinator,
        starOrderReminderScheduler: StarOrderReminderScheduler,
    ) {
        val runnerPort = koin.get<RunnerPort>()
        val overlayController = koin.get<OverlayController>()
        val screenSaver = koin.get<ScreenSaverOverlayManager>()
        val pureBlackScreensaver = koin.get<PureBlackScreensaverManager>()
        val floatingMinimap = koin.get<FloatingMinimapController>()
        AppShutdownCoordinator.registerRuntimeHooks(
            AppShutdownCoordinator.RuntimeHooks(
                stopRunner = {
                    runCatching { AccessibilityHelperService.cancelActiveGestures() }
                    runBlocking { runnerPort.stop() }
                },
                stopMcpRuntime = {
                    mcpServerManager.shutdownRuntime()
                    botForegroundCoordinator.shutdownRuntime()
                    qqBotGatewayManager.shutdownRuntime()
                    telegramCommandListener.stop()
                    discordCommandListener.stop()
                    kookCommandListener.stop()
                    weChatCommandListener.stop()
                    starOrderReminderScheduler.stop()
                },
                shutdownRemote = { budgetMs ->
                    RemoteServiceManager.shutdownAndUnbind(budgetMs)
                },
                stopOverlaysAndNotifications = {
                    // 后台停机线程切回主线程撤除悬浮窗与屏保，避免在主线程 runBlocking 引发 Dispatchers.Main 死锁
                    runBlocking(Dispatchers.Main.immediate) {
                        runCatching { overlayController.hideAll() }
                        runCatching { floatingMinimap.dismiss() }
                        runCatching { screenSaver.hide() }
                        runCatching { pureBlackScreensaver.hide() }
                    }
                },
                stopForegroundServices = {
                    McpControlBridgeService.stop(this)
                    BotForegroundHost.stop(this)
                    QqBotGatewayService.stop(this)
                    RunForegroundService.stop(this)
                },
            ),
        )
    }

    private fun observeFloatingMinimapIsolation(koin: Koin) {
        val floatingMinimap = koin.get<FloatingMinimapController>()
        val servicePort = koin.get<PrivilegedServicePort>()
        val runnerPort = koin.get<RunnerPort>()
        val appScope = koin.get<CoroutineScope>(named<AppCoroutineScope>())
        appScope.launch {
            floatingMinimap.isShowing.collectLatest { showing ->
                if (!showing) return@collectLatest
                combine(
                    settings.startupBackend,
                    servicePort.serviceState,
                    runnerPort.state,
                ) { backend, svcState, _ -> backend to svcState }
                    .collectLatest { (backend, svcState) ->
                        val mode = PetitAgentEnv.backendModeValue(backend)
                        while (currentCoroutineContext().isActive &&
                            !AppShutdownCoordinator.isShuttingDown &&
                            floatingMinimap.isShowing.value
                        ) {
                            val vdId = if (svcState == PrivilegedServiceState.Connected) {
                                servicePort.callWithTimeout(2.seconds) { it.virtualDisplayId }
                                    ?: DefaultDisplayConfig.DISPLAY_NONE
                            } else {
                                DefaultDisplayConfig.DISPLAY_NONE
                            }
                            withContext(Dispatchers.Main) {
                                floatingMinimap.enforceIsolation(mode, vdId)
                            }
                            if (!floatingMinimap.isShowing.value) break
                            delay(1_500L)
                        }
                    }
            }
        }
    }
}
