package com.aliothmoon.maafw

import com.aliothmoon.maafw.i18n.AppLocales
import android.content.res.Configuration
import android.app.Application
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ProcessLifecycleOwner
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.aggregator.AggregatorIdentityStore
import com.aliothmoon.maafw.aggregator.AggregatorShopScanBridge
import com.aliothmoon.maafw.ai.aiModule
import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.capability.capabilityModule
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingScanBridge
import com.aliothmoon.maafw.cooking.DishDisposalScanBridge
import com.aliothmoon.maafw.cooking.RecipeCollectionStore
import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeStore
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
import com.aliothmoon.maafw.log.IdleStorageQuotaCleaner
import com.aliothmoon.maafw.log.LogTreeHolder
import com.aliothmoon.maafw.log.ProcessForensics
import com.aliothmoon.maafw.mcp.McpControlBridgeService
import com.aliothmoon.maafw.mcp.McpServerManager
import com.aliothmoon.maafw.mcp.McpSettingsStore
import com.aliothmoon.maafw.mcp.mcpModule
import com.aliothmoon.maafw.memory.AppMemoryTrimCoordinator
import com.aliothmoon.maafw.bot.BotForegroundCoordinator
import com.aliothmoon.maafw.bot.BotForegroundHost
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.StarOrderReminderScheduler
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayManager
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayService
import com.aliothmoon.maafw.notification.remote.DiscordCommandListener
import com.aliothmoon.maafw.notification.remote.KookCommandListener
import com.aliothmoon.maafw.notification.remote.TelegramCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatCommandListener
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.service.RunForegroundService
import com.aliothmoon.maafw.overlay.FloatingLiveStatsCardController
import com.aliothmoon.maafw.overlay.FloatingMinimapController
import com.aliothmoon.maafw.overlay.OverlayController
import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverManager
import com.aliothmoon.maafw.overlay.screensaver.ScreenSaverOverlayManager
import com.aliothmoon.maafw.privileged.PermissionManager
import com.aliothmoon.maafw.privileged.PrimaryScreenKeepOnSync
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import com.aliothmoon.maafw.privileged.VirtualDisplayIdTracker
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.runner.BackpackSyncBus
import com.aliothmoon.maafw.runner.CookingBackpackSyncBus
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.ScreenshotGallerySyncBus
import com.aliothmoon.maafw.runner.isBusy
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
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.onStart
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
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
    private val idleStorageCleanupRunning = AtomicBoolean(false)

    // 仅追踪实际按需激活过的后台可选组件：停机时绝不经 koin.get() 反向构造未启用的重型单例
    @Volatile
    private var activeMcpServerManager: McpServerManager? = null

    @Volatile
    private var activeQqBotGatewayManager: QqBotGatewayManager? = null

    @Volatile
    private var activeTelegramCommandListener: TelegramCommandListener? = null

    @Volatile
    private var activeDiscordCommandListener: DiscordCommandListener? = null

    @Volatile
    private var activeKookCommandListener: KookCommandListener? = null

    @Volatile
    private var activeWeChatCommandListener: WeChatCommandListener? = null

    @Volatile
    private var activeBotForegroundCoordinator: BotForegroundCoordinator? = null

    @Volatile
    private var activeStarOrderReminderScheduler: StarOrderReminderScheduler? = null

    private companion object {
        const val STOP_RUNNER_TIMEOUT_MS: Long = 3_000L
    }
    private val backpackStoreLock = Any()
    @Volatile
    private var cookingBackpackStoreInstance: CookingBackpackStore? = null
    @Volatile
    private var recipeCollectionStoreInstance: RecipeCollectionStore? = null
    @Volatile
    private var backpackInventoryStoreInstance: BackpackInventoryStore? = null
    @Volatile
    private var craftQueueRuntimeStoreInstance: CraftQueueRuntimeStore? = null

    private val aggregatorIdentityStoreLock = Any()
    @Volatile
    private var aggregatorIdentityStoreInstance: AggregatorIdentityStore? = null

    private val craftMaterialCatalogLock = Any()
    @Volatile
    private var craftMaterialCatalogInstance: CraftMaterialCatalog? = null

    /** 懒加载进程级家具制作材料与配方目录：首次收到制作批次同步或按需查询时再解析 assets，零冷启同步 IO 开销。 */
    fun getOrCreateCraftMaterialCatalog(): CraftMaterialCatalog? {
        craftMaterialCatalogInstance?.let { return it }
        return synchronized(craftMaterialCatalogLock) {
            craftMaterialCatalogInstance ?: try {
                CraftMaterialCatalog.fromAssets(assets).also {
                    craftMaterialCatalogInstance = it
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "Failed to load CraftMaterialCatalog from assets")
                null
            }
        }
    }

    /** 获取进程级聚合站身份、加密凭据与本地草稿仓库单例（统一供扫描桥与聚合站页面共享，避免双实例写盘覆写与流失步）。 */
    fun getOrCreateAggregatorIdentityStore(deferInitialLoad: Boolean = false): AggregatorIdentityStore {
        aggregatorIdentityStoreInstance?.let { existing ->
            if (!deferInitialLoad && !existing.isLoaded) {
                existing.ensureLoaded()
            }
            return existing
        }
        return synchronized(aggregatorIdentityStoreLock) {
            val current = aggregatorIdentityStoreInstance
            if (current != null) {
                if (!deferInitialLoad && !current.isLoaded) {
                    current.ensureLoaded()
                }
                current
            } else {
                AggregatorIdentityStore(this, deferInitialLoad = deferInitialLoad).also {
                    aggregatorIdentityStoreInstance = it
                }
            }
        }
    }

    /** 获取进程级做菜背包库存仓库，跟随多账号分账目录自动切换。 */
    fun getOrCreateCookingBackpackStore(deferInitialLoad: Boolean = false): CookingBackpackStore {
        cookingBackpackStoreInstance?.let { existing ->
            if (!deferInitialLoad && !existing.isLoaded) {
                existing.ensureLoaded()
            }
            return existing
        }
        return synchronized(backpackStoreLock) {
            val current = cookingBackpackStoreInstance
            if (current != null) {
                if (!deferInitialLoad && !current.isLoaded) {
                    current.ensureLoaded()
                }
                current
            } else {
                val statsRoot = AppPaths.storageLayoutOrNull()?.accountStatsDir
                    ?: File(filesDir, "account_stats")
                val defaultDir = File(statsRoot, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME)
                CookingBackpackStore(defaultDir, deferInitialLoad = deferInitialLoad).also {
                    cookingBackpackStoreInstance = it
                }
            }
        }
    }

    /** 获取进程级菜谱图鉴收集/解锁/熟练度仓库，跟随多账号分账目录自动切换并与扫描桥共享实例。 */
    fun getOrCreateRecipeCollectionStore(deferInitialLoad: Boolean = false): RecipeCollectionStore {
        recipeCollectionStoreInstance?.let { existing ->
            if (!deferInitialLoad && !existing.isLoaded) {
                existing.ensureLoaded()
            }
            return existing
        }
        return synchronized(backpackStoreLock) {
            val current = recipeCollectionStoreInstance
            if (current != null) {
                if (!deferInitialLoad && !current.isLoaded) {
                    current.ensureLoaded()
                }
                current
            } else {
                val statsRoot = AppPaths.storageLayoutOrNull()?.accountStatsDir
                    ?: File(filesDir, "account_stats")
                val defaultDir = File(statsRoot, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME)
                RecipeCollectionStore(defaultDir, deferInitialLoad = deferInitialLoad).also {
                    recipeCollectionStoreInstance = it
                }
            }
        }
    }

    /** 获取进程级六页签背包库存仓库，跟随多账号分账目录自动切换。 */
    fun getOrCreateBackpackInventoryStore(deferInitialLoad: Boolean = false): BackpackInventoryStore {
        backpackInventoryStoreInstance?.let { existing ->
            if (!deferInitialLoad && !existing.isLoaded) {
                existing.ensureLoaded()
            }
            return existing
        }
        return synchronized(backpackStoreLock) {
            val current = backpackInventoryStoreInstance
            if (current != null) {
                if (!deferInitialLoad && !current.isLoaded) {
                    current.ensureLoaded()
                }
                current
            } else {
                val statsRoot = AppPaths.storageLayoutOrNull()?.accountStatsDir
                    ?: File(filesDir, "account_stats")
                val defaultDir = File(statsRoot, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME)
                BackpackInventoryStore(defaultDir, deferInitialLoad = deferInitialLoad).also {
                    backpackInventoryStoreInstance = it
                }
            }
        }
    }

    /** 获取进程级家具制作台队列运行时仓库，跟随多账号分账目录自动切换。 */
    fun getOrCreateCraftQueueRuntimeStore(deferInitialLoad: Boolean = false): CraftQueueRuntimeStore {
        craftQueueRuntimeStoreInstance?.let { existing ->
            if (!deferInitialLoad && !existing.isLoaded) {
                existing.ensureLoaded()
            }
            return existing
        }
        return synchronized(backpackStoreLock) {
            val current = craftQueueRuntimeStoreInstance
            if (current != null) {
                if (!deferInitialLoad && !current.isLoaded) {
                    current.ensureLoaded()
                }
                current
            } else {
                val statsRoot = AppPaths.storageLayoutOrNull()?.accountStatsDir
                    ?: File(filesDir, "account_stats")
                val defaultDir = File(statsRoot, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME)
                CraftQueueRuntimeStore(defaultDir, deferInitialLoad = deferInitialLoad).also {
                    craftQueueRuntimeStoreInstance = it
                }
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
                    activeAccountKeyProvider = { AccountScopedStatsBus.registryState.value.activeAccountKey },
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
                com.aliothmoon.maafw.stats.NeighborReportBus.initialize(
                    storageDir = File(statsRootDir, com.aliothmoon.maafw.stats.AccountScopedStats.DEFAULT_NEIGHBORS_DIR_NAME),
                    preferenceStoreProvider = { com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryRuntime.preferenceStore(app) },
                    directoryStoreProvider = { com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryRuntime.directoryStore(app) },
                )
            }.onFailure { Timber.w(it, "neighbor/todo store init failed") }
            settings.loaded.first { it }
            runCatching {
                val backpackStore = getOrCreateCookingBackpackStore()
                val recipeCollectionStore = getOrCreateRecipeCollectionStore()
                val backpackInventoryStore = getOrCreateBackpackInventoryStore()
                val craftQueueRuntimeStore = getOrCreateCraftQueueRuntimeStore()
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
                        com.aliothmoon.maafw.stats.NeighborReportBus.switchStorageDir(dirs.neighborsDir)
                        backpackStore.switchDir(dirs.backpackDir)
                        recipeCollectionStore.switchDir(dirs.backpackDir)
                        backpackInventoryStore.switchDir(dirs.backpackDir)
                        craftQueueRuntimeStore.switchDir(dirs.backpackDir)
                        // 切号时清空进程级格连料理扫价与料理扫描快照，防止旧账号缓存残留导致跨账号串数据或误操作
                        DishDisposalScanBridge.clear()
                        CookingScanBridge.clear()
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
            runCatching { CookingBackpackSyncBus.initialize(::getOrCreateCookingBackpackStore) }
                .onFailure { Timber.w(it, "cooking backpack sync bus init failed") }
            runCatching {
                CookingScanBridge.initialize(
                    backpackStoreProvider = ::getOrCreateCookingBackpackStore,
                    collectionStoreProvider = ::getOrCreateRecipeCollectionStore,
                    activeAccountKeyProvider = { AccountScopedStatsBus.registryState.value.activeAccountKey },
                )
            }.onFailure { Timber.w(it, "cooking scan bridge init failed") }
            runCatching {
                BackpackSyncBus.initialize(
                    backpackStoreProvider = ::getOrCreateBackpackInventoryStore,
                    craftQueueStoreProvider = ::getOrCreateCraftQueueRuntimeStore,
                    activeAccountKeyProvider = { AccountScopedStatsBus.registryState.value.activeAccountKey },
                    cookingStoreProvider = ::getOrCreateCookingBackpackStore,
                    materialCatalogProvider = ::getOrCreateCraftMaterialCatalog,
                )
            }.onFailure { Timber.w(it, "backpack sync bus init failed") }
            runCatching { RedeemCodeSyncBus.initialize(koin.get()) }
                .onFailure { Timber.w(it, "redeem code sync bus init failed") }
            runCatching {
                AggregatorShopScanBridge.initialize(
                    identityStoreProvider = { getOrCreateAggregatorIdentityStore(deferInitialLoad = true) },
                    ioScope = appScope,
                )
            }.onFailure { Timber.w(it, "aggregator shop scan bridge init failed") }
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
        // 要在 RemoteServiceManager.initialize 之后：状态监听挂上了，Shizuku 掉线才看得见
        val appScope = koin.get<CoroutineScope>(named<AppCoroutineScope>())
        koin.get<ShizukuDownMonitor>().start(appScope)
        // 同上：特权进程的死讯与重连都要看着
        koin.get<ProcessForensics>().start(appScope)
        // 停机钩子优先挂好：后续按需激活的 MCP / Bot 组件经 @Volatile 引用登记，停机时不反向构造未启用组件
        registerShutdownHooks(koin)
        // 可选后台子系统（Telemetry / MCP 62 工具 / 5 大 Bot / 星订单整点提醒）移出冷启主线程关键路径，
        // 在后台按开关流惰性实例化与启动；默认全关闭时冷启零构造、零主线程 I/O、零联网
        startLazyOptionalServices(koin, appScope)
        // 进程级守护透明小地图与轻量实时统计悬浮卡的虚拟屏物理隔离与运行期显隐生命周期
        observeFloatingMinimapIsolation(koin)
        observeFloatingLiveStatsCard(koin)
        // 空闲态本地诊断目录配额清理：启动先扫一次，再仅在 runner 从忙转闲的边沿异步触发（严防 #631 并发冲突）
        observeIdleStorageCleanup(koin, appScope)
        // App 切回前台时巡检一次已挂起/晚到的定时闹钟（避免与冷启首次重排竞争）
        ProcessLifecycleOwner.get().lifecycle.addObserver(object : DefaultLifecycleObserver {
            override fun onStart(owner: LifecycleOwner) {
                if (initialScheduleSyncDone.get()) {
                    appScope.launch { patrolSchedules(koin) }
                }
            }
        })
    }

    /**
     * 在 IO 调度器上按开关惰性初始化可选后台子系统，避免冷启主线程同步构建重型单例图：
     * - [TelemetryController]：遥测开启时按需启动（未开启时首次派发任务由 [com.aliothmoon.maafw.telemetry.TelemetryHook] 幂等触发）；
     * - [McpServerManager]：仅当 `McpSettings.enabled == true` 时解析并启动监听；
     * - 5 大 Bot / [BotForegroundCoordinator] / [StarOrderReminderScheduler]：仅对应开关打开时各自按需启动。
     */
    private fun startLazyOptionalServices(koin: Koin, appScope: CoroutineScope) {
        appScope.launch(MaaDispatchers.IO) {
            settings.telemetryEnabled.first { it }
            if (AppShutdownCoordinator.isShuttingDown) return@launch
            koin.get<TelemetryController>().setup()
        }

        appScope.launch(MaaDispatchers.IO) {
            val mcpStore = koin.get<McpSettingsStore>()
            mcpStore.settings.first { it.enabled }
            if (AppShutdownCoordinator.isShuttingDown) return@launch
            val manager = koin.get<McpServerManager>()
            activeMcpServerManager = manager
            manager.setup()
        }

        appScope.launch(MaaDispatchers.IO) {
            val notificationSettings = koin.get<NotificationSettingsManager>()
            notificationSettings.settings.collect { ns ->
                if (AppShutdownCoordinator.isShuttingDown) return@collect
                var anyBotActivated = false

                if (activeQqBotGatewayManager == null && ns.qqBotCommandListenerEnabled.toPrefBoolean()) {
                    val manager = koin.get<QqBotGatewayManager>()
                    activeQqBotGatewayManager = manager
                    manager.setup()
                    anyBotActivated = true
                }
                if (activeTelegramCommandListener == null && ns.telegramCommandListenerEnabled.toPrefBoolean()) {
                    val listener = koin.get<TelegramCommandListener>()
                    activeTelegramCommandListener = listener
                    listener.startWatching()
                    anyBotActivated = true
                }
                if (activeDiscordCommandListener == null && ns.discordCommandListenerEnabled.toPrefBoolean()) {
                    val listener = koin.get<DiscordCommandListener>()
                    activeDiscordCommandListener = listener
                    listener.startWatching()
                    anyBotActivated = true
                }
                if (activeKookCommandListener == null && ns.kookCommandListenerEnabled.toPrefBoolean()) {
                    val listener = koin.get<KookCommandListener>()
                    activeKookCommandListener = listener
                    listener.startWatching()
                    anyBotActivated = true
                }
                if (activeWeChatCommandListener == null && ns.wechatCommandListenerEnabled.toPrefBoolean()) {
                    val listener = koin.get<WeChatCommandListener>()
                    activeWeChatCommandListener = listener
                    listener.startWatching()
                    anyBotActivated = true
                }
                if (anyBotActivated && activeBotForegroundCoordinator == null) {
                    val coordinator = koin.get<BotForegroundCoordinator>()
                    activeBotForegroundCoordinator = coordinator
                    coordinator.start()
                }
                if (activeStarOrderReminderScheduler == null && ns.starOrderReminderEnabled.toPrefBoolean()) {
                    val scheduler = koin.get<StarOrderReminderScheduler>()
                    activeStarOrderReminderScheduler = scheduler
                    scheduler.startWatching()
                }
            }
        }
    }

    private suspend fun patrolSchedules(koin: Koin) {
        runCatching {
            val store = koin.get<ScheduleStrategyStore>()
            koin.get<ScheduleAlarmManager>().patrol { store.strategies.value }
        }.onFailure { Timber.w(it, "schedule patrol failed") }
    }

    private fun registerShutdownHooks(koin: Koin) {
        val runnerPort = koin.get<RunnerPort>()
        val overlayController = koin.get<OverlayController>()
        val screenSaver = koin.get<ScreenSaverOverlayManager>()
        val pureBlackScreensaver = koin.get<PureBlackScreensaverManager>()
        val floatingMinimap = koin.get<FloatingMinimapController>()
        val floatingLiveStats = koin.get<FloatingLiveStatsCardController>()
        AppShutdownCoordinator.registerRuntimeHooks(
            AppShutdownCoordinator.RuntimeHooks(
                stopRunner = {
                    runCatching { AccessibilityHelperService.cancelActiveGestures() }
                    runBlocking {
                        // 设上界超时防止远端特权进程 Binder 挂起导致停机链路无限死锁
                        val stopped = withTimeoutOrNull(STOP_RUNNER_TIMEOUT_MS) {
                            runnerPort.stop()
                            true
                        }
                        if (stopped == null) {
                            Timber.w(
                                "MaaFwApp shutdown: runnerPort.stop() timed out after %dms",
                                STOP_RUNNER_TIMEOUT_MS,
                            )
                        }
                    }
                },
                stopMcpRuntime = {
                    activeMcpServerManager?.shutdownRuntime()
                    activeBotForegroundCoordinator?.shutdownRuntime()
                    activeQqBotGatewayManager?.shutdownRuntime()
                    activeTelegramCommandListener?.stop()
                    activeDiscordCommandListener?.stop()
                    activeKookCommandListener?.stop()
                    activeWeChatCommandListener?.stop()
                    activeStarOrderReminderScheduler?.stop()
                },
                shutdownRemote = { budgetMs ->
                    RemoteServiceManager.shutdownAndUnbind(budgetMs)
                },
                stopOverlaysAndNotifications = {
                    // 后台停机线程切回主线程撤除悬浮窗与屏保，避免在主线程 runBlocking 引发 Dispatchers.Main 死锁
                    runBlocking(Dispatchers.Main.immediate) {
                        runCatching { overlayController.hideAll() }
                        runCatching { floatingMinimap.dismiss() }
                        runCatching { floatingLiveStats.dismiss() }
                        runCatching { screenSaver.hide() }
                        runCatching { pureBlackScreensaver.hide() }
                    }
                },
                stopForegroundServices = {
                    // 应用退出时彻底释放待机保活的 MediaProjection，避免残留系统录屏图标与句柄
                    runCatching { ScreenCaptureSession.stopCapture(clearConsent = true) }
                    McpControlBridgeService.stop(this)
                    BotForegroundHost.stop(this)
                    QqBotGatewayService.stop(this)
                    RunForegroundService.stop(this)
                },
            ),
        )
    }

    /**
     * 监听 [RunnerPort] 忙闲状态：启动先按空闲门禁执行一次，再仅在 `isBusy: true -> false` 边沿触发配额清理。
     * 挂载于 [MaaFwApp] 而非 `RunLauncher.finalize`，规避 `Stopping` 超时强退时仍在忙态的窗口。
     */
    private fun observeIdleStorageCleanup(koin: Koin, appScope: CoroutineScope) {
        appScope.launch(MaaDispatchers.IO) {
            val runnerPort = koin.get<RunnerPort>()
            val piInstaller = koin.get<PiInstaller>()
            val isIdle: () -> Boolean = {
                !AppShutdownCoordinator.isShuttingDown && !runnerPort.state.value.phase.isBusy
            }

            fun runCleanupIfIdle(trigger: String) {
                if (!isIdle()) return
                if (!idleStorageCleanupRunning.compareAndSet(false, true)) return
                try {
                    val piRoot = runCatching { piInstaller.installedDir() }
                        .getOrElse { File(AppPaths.ROOT, AppFiles.PI_DIR) }
                    val summary = IdleStorageQuotaCleaner.cleanupAll(
                        logDir = AppPaths.LOG_DIR,
                        debugDir = AppPaths.DEBUG_DIR,
                        piRoot = piRoot,
                        isIdle = isIdle,
                    )
                    if (summary.deletedFiles > 0 || summary.abortedBecauseBusy) {
                        Timber.i(
                            "IdleStorageQuotaCleaner(%s): deleted=%d freedBytes=%d protected=%d symlinks=%d aborted=%s",
                            trigger,
                            summary.deletedFiles,
                            summary.freedBytes,
                            summary.skippedProtectedFiles,
                            summary.skippedSymlinks,
                            summary.abortedBecauseBusy,
                        )
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (t: Throwable) {
                    Timber.w(t, "IdleStorageQuotaCleaner(%s) failed", trigger)
                } finally {
                    idleStorageCleanupRunning.set(false)
                }
            }

            runCleanupIfIdle("startup")
            var wasBusy = runnerPort.state.value.phase.isBusy
            runnerPort.state
                .map { it.phase.isBusy }
                .distinctUntilChanged()
                .collect { busy ->
                    val settledToIdle = wasBusy && !busy
                    wasBusy = busy
                    if (settledToIdle) {
                        runCleanupIfIdle("idle_transition")
                    }
                }
        }
    }

    private fun observeFloatingMinimapIsolation(koin: Koin) {
        val floatingMinimap = koin.get<FloatingMinimapController>()
        val virtualDisplayTracker = koin.get<VirtualDisplayIdTracker>()
        val appScope = koin.get<CoroutineScope>(named<AppCoroutineScope>())
        virtualDisplayTracker.start()
        // 统一消费 VirtualDisplayIdTracker 单一数据源：消除 MaaFwApp 与 AppRoot 的双重 AIDL 轮询
        appScope.launch {
            floatingMinimap.isShowing.collect { showing ->
                virtualDisplayTracker.setPollingRequired(
                    VirtualDisplayIdTracker.OWNER_FLOATING_MINIMAP,
                    showing,
                )
            }
        }
        appScope.launch {
            combine(
                floatingMinimap.isShowing,
                settings.startupBackend,
                virtualDisplayTracker.activeDisplayId,
            ) { showing, backend, vdId ->
                Triple(showing, backend, vdId)
            }.distinctUntilChanged().collect { (showing, backend, vdId) ->
                if (!showing || AppShutdownCoordinator.isShuttingDown) return@collect
                val mode = PetitAgentEnv.backendModeValue(backend)
                withContext(Dispatchers.Main) {
                    floatingMinimap.enforceIsolation(mode, vdId)
                }
            }
        }
    }

    private data class LiveStatsOverlayPolicy(
        val enabled: Boolean,
        val busy: Boolean,
        val backend: com.aliothmoon.maafw.domain.RemoteBackend,
        val vdId: Int,
    )

    /**
     * 进程级守护轻量实时统计悬浮卡生命周期与虚拟屏物理隔离：
     * - 默认关闭，不请求任何额外前台权限；
     * - 开启且任务运行于虚拟屏时调用 [FloatingLiveStatsCardController.show]；
     * - 后端切无障碍或虚拟屏失效时立即调用 [FloatingLiveStatsCardController.enforceIsolation]；
     * - 任务停止、开关关闭或进程停机时立即调用 [FloatingLiveStatsCardController.dismiss]。
     */
    private fun observeFloatingLiveStatsCard(koin: Koin) {
        val floatingLiveStats = koin.get<FloatingLiveStatsCardController>()
        val virtualDisplayTracker = koin.get<VirtualDisplayIdTracker>()
        val runnerPort = koin.get<RunnerPort>()
        val appScope = koin.get<CoroutineScope>(named<AppCoroutineScope>())

        appScope.launch {
            combine(
                settings.floatingLiveStatsCardEnabled,
                floatingLiveStats.isShowing,
                runnerPort.state.map { it.phase.isBusy }.distinctUntilChanged(),
            ) { enabled, showing, busy ->
                showing || (enabled && busy)
            }.distinctUntilChanged().collect { needPoll ->
                virtualDisplayTracker.setPollingRequired(
                    VirtualDisplayIdTracker.OWNER_FLOATING_LIVE_STATS,
                    needPoll,
                )
            }
        }
        appScope.launch {
            combine(
                settings.floatingLiveStatsCardEnabled,
                runnerPort.state.map { it.phase.isBusy }.distinctUntilChanged(),
                settings.startupBackend,
                virtualDisplayTracker.activeDisplayId,
            ) { enabled, busy, backend, vdId ->
                LiveStatsOverlayPolicy(enabled = enabled, busy = busy, backend = backend, vdId = vdId)
            }.distinctUntilChanged().collect { policy ->
                if (AppShutdownCoordinator.isShuttingDown) {
                    withContext(Dispatchers.Main) { floatingLiveStats.dismiss() }
                    return@collect
                }
                val mode = PetitAgentEnv.backendModeValue(policy.backend)
                withContext(Dispatchers.Main) {
                    if (!policy.enabled || !policy.busy) {
                        if (floatingLiveStats.isShowing.value) {
                            floatingLiveStats.dismiss()
                        }
                    } else if (FloatingLiveStatsCardController.canShowLiveStatsCard(mode, policy.vdId)) {
                        if (!floatingLiveStats.isShowing.value) {
                            floatingLiveStats.show(policy.backend, policy.vdId)
                        }
                    } else {
                        floatingLiveStats.enforceIsolation(mode, policy.vdId)
                    }
                }
            }
        }
    }
}
