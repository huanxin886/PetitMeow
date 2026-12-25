package com.aliothmoon.maafw.di

import android.content.Context
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.log.AppLogDetailViewModel
import com.aliothmoon.maafw.log.AppLogViewModel
import com.aliothmoon.maafw.log.RunLogArchiveViewModel
import com.aliothmoon.maafw.log.RunLogDetailViewModel
import com.aliothmoon.maafw.map.IslandMapViewModel
import com.aliothmoon.maafw.notification.LiveStyleViewModel
import com.aliothmoon.maafw.notification.NotificationSettingsViewModel
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.runner.ModelVariantScanner
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.schedule.ScheduleViewModel
import com.aliothmoon.maafw.schedule.ScheduleWakeUnlockViewModel
import com.aliothmoon.maafw.schedule.ScheduleAppBlacklistViewModel
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.settings.ResetAllDefaultsUseCase
import com.aliothmoon.maafw.settings.SettingsViewModel
import com.aliothmoon.maafw.ui.SessionMessagePresenter
import com.aliothmoon.maafw.update.isActiveNetworkUnmetered
import com.aliothmoon.maafw.wallpaper.WallpaperStore
import com.aliothmoon.maafw.wallpaper.WallpaperViewModel
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.koin.android.ext.koin.androidContext
import org.koin.core.module.dsl.singleOf
import org.koin.core.module.dsl.viewModel
import org.koin.core.module.dsl.viewModelOf
import org.koin.core.qualifier.named
import org.koin.dsl.module

val viewModelModule = module {
    viewModelOf(::RunLogArchiveViewModel)
    viewModelOf(::RunLogDetailViewModel)
    viewModelOf(::AppLogViewModel)
    viewModelOf(::AppLogDetailViewModel)
    viewModelOf(::NotificationSettingsViewModel)
    viewModelOf(::LiveStyleViewModel)
    viewModelOf(::WallpaperViewModel)
    // 生产环境关闭构造期自动刷盘，由实际进入地图编辑器或「快捷工具」页签时按需 ensureLoaded() 单次触发
    viewModel { IslandMapViewModel(get(), autoLoadOnInit = false) }
    singleOf(::SessionViewModel)
    single {
        SessionMessagePresenter(
            context = androidContext() as android.app.Application,
            session = get(),
            scope = get(named<AppCoroutineScope>()),
        )
    }
    viewModelOf(::ScheduleViewModel)
    viewModelOf(::ScheduleWakeUnlockViewModel)
    viewModelOf(::ScheduleAppBlacklistViewModel)

    single {
        val context = androidContext()
        val piInstaller = get<PiInstaller>()
        val runnerPort = get<RunnerPort>()
        val runLauncher = get<RunLauncher>()
        val wallpaperStore = get<WallpaperStore>()
        ResetAllDefaultsUseCase(
            isRunnerBusy = { runnerPort.state.value.phase.isBusy },
            runUnderIdleGate = { block -> runLauncher.whenIdle { block() } },
            appSettings = get(),
            configurationStore = get(),
            clearWallpaper = { wallpaperStore.clear() },
            resetLocale = {
                withContext(Dispatchers.Main.immediate) {
                    AppLocales.apply(null)
                }
            },
            piRootProvider = {
                runCatching { piInstaller.installedDir() }.getOrNull()
                    ?: AppPaths.storageLayoutOrNull()?.piDir
            },
            clearPreviewUiPrefs = {
                context
                    .getSharedPreferences(ResetAllDefaultsUseCase.PREVIEW_UI_PREFS_NAME, Context.MODE_PRIVATE)
                    .edit()
                    .clear()
                    .commit()
            },
        )
    }

    viewModel {
        val piInstaller = get<PiInstaller>()
        val runnerPort = get<RunnerPort>()
        SettingsViewModel(
            permissionGateway = get(),
            appSettings = get(),
            projectRepository = get(),
            updateService = get(),
            updateDownloader = get(),
            apkInstaller = get(),
            isUnmeteredNetwork = { isActiveNetworkUnmetered(androidContext()) },
            modelVariantsScanner = {
                val piRoot = runCatching { piInstaller.installedDir() }.getOrNull()
                if (piRoot != null) ModelVariantScanner.scanAll(piRoot) else emptyList()
            },
            isConfigurationLocked = { runnerPort.state.value.phase.isBusy },
            deviceConfigProbe = get(),
            hotfixUpdateService = get(),
            resetAllDefaultsUseCase = get(),
        )
    }
}
