package com.aliothmoon.maafw.di

import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.config.backup.ConfigBackupService
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleMissedReporter
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.schedule.ShizukuDownMonitor
import com.aliothmoon.maafw.schedule.UnlockGestureStore
import com.aliothmoon.maafw.schedule.WakeUnlockEngine
import com.aliothmoon.maafw.schedule.ScheduleTriggerLog
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.HarvestStatsBus
import com.aliothmoon.maafw.stats.NeighborHandbookBus
import com.aliothmoon.maafw.stats.NeighborReportBus
import com.aliothmoon.maafw.stats.PickupStatsBus
import kotlin.coroutines.cancellation.CancellationException
import org.koin.android.ext.koin.androidContext
import org.koin.dsl.module
import timber.log.Timber

val scheduleModule = module {
    // 定时：两个 receiver 与 FGS 都从 GlobalContext 取，必须是 single
    single { ScheduleStrategyStore(androidContext()) }
    single { ScheduleAlarmManager(androidContext()) }
    single { ScheduleTriggerLog() }
    single { ScheduleMissedReporter(alarms = get(), store = get(), triggerLog = get(), notifications = get()) }
    // 手势：解锁 hook（进程级）与唤醒解锁页共用一份，录完回来两边立刻看到
    single { UnlockGestureStore(androidContext()) }
    single { WakeUnlockEngine(get()) }
    single {
        ShizukuDownMonitor(
            context = androidContext(),
            access = get(),
            appSettings = get(),
            store = get(),
            notifications = get(),
        )
    }
    // 配置导入导出横跨运行配置、定时、app 设置与可选全量用户数据（账本 + 实机校准 + 岛屿用户覆盖）
    single {
        ConfigBackupService(
            context = androidContext(),
            configurationStore = get(),
            scheduleStore = get(),
            alarms = get(),
            appSettings = get(),
            projectRepository = get(),
            runnerPort = get(),
            storageLayoutProvider = { AppPaths.storageLayoutOrNull() },
            onFullDataRestored = {
                AccountScopedStatsBus.reload()
                // 背包与制作队列仓库由 MaaFwApp 持有（未注册进 Koin，严禁 get<...Store>()），
                // 全量恢复后即使账号目录未切换也必须强制 reload 刷新内存态并解除双损坏写保护。
                val app = androidContext().applicationContext as? MaaFwApp
                try {
                    app?.getOrCreateCookingBackpackStore()?.reload()
                } catch (e: Exception) {
                    if (e is CancellationException) throw e
                    Timber.w(e, "Failed to reload CookingBackpackStore after full backup restore")
                }
                runCatching { app?.getOrCreateRecipeCollectionStore()?.reload() }
                    .onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "Failed to reload RecipeCollectionStore after full backup restore")
                    }
                runCatching { app?.getOrCreateBackpackInventoryStore()?.reload() }
                    .onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "Failed to reload BackpackInventoryStore after full backup restore")
                    }
                runCatching { app?.getOrCreateCraftQueueRuntimeStore()?.reload() }
                    .onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "Failed to reload CraftQueueRuntimeStore after full backup restore")
                    }
                FishingStatsBus.reload()
                HarvestStatsBus.reload()
                AlbumProgressBus.reload()
                PickupStatsBus.reload()
                // 先重载 DailyTodoBus 再重载 NeighborHandbookBus：
                // NeighborHandbookBus.reload() 会调用 DailyTodoBus.syncSettledNeighbors() 并写盘，
                // 若顺序反转会用恢复前内存里的旧待办覆写刚还原的 daily_todo.json。
                DailyTodoBus.reload()
                NeighborHandbookBus.reload()
                NeighborReportBus.reload()
                // 恢复完好蓝图索引后重新读盘：解除此前因 index.json 主备双损坏触发的写阻断并清错
                runCatching { get<BlueprintPackStore>().loadIndex() }
                    .onFailure { Timber.w(it, "Failed to reload BlueprintPackStore index after full backup restore") }
            },
        )
    }
}