package com.aliothmoon.maafw.di

import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverManager
import com.aliothmoon.maafw.overlay.screensaver.ScreenSaverOverlayManager
import com.aliothmoon.maafw.privileged.AutoConnectGate
import com.aliothmoon.maafw.privileged.DisplaySizeController
import com.aliothmoon.maafw.privileged.DisplaySizeGateway
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.PermissionManager
import com.aliothmoon.maafw.privileged.PrimaryScreenKeepOnSync
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.RemoteAccessCoordinator
import com.aliothmoon.maafw.privileged.RemoteAccessPort
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import com.aliothmoon.maafw.privileged.RootRemoteServiceConnector
import com.aliothmoon.maafw.privileged.VirtualDisplayIdTracker
import com.aliothmoon.maafw.root.RootServiceBootstrapRegistry
import com.aliothmoon.maafw.settings.AppSettingsManager
import org.koin.android.ext.koin.androidContext
import org.koin.core.qualifier.named
import org.koin.dsl.module

val privilegedModule = module {
    single<PrivilegedServicePort> { RemoteServiceManager }
    single<RemoteAccessPort> { RemoteAccessCoordinator }

    single { AutoConnectGate() }

    single {
        val settings = get<AppSettingsManager>()
        val autoConnect = get<AutoConnectGate>()
        autoConnect.onAppReady()
        RootRemoteServiceConnector.preserveRootProvider = { settings.preserveRootPrivilege.value }
        RootServiceBootstrapRegistry.virtualDisplayFocusBoostProvider = { settings.virtualDisplayFocusBoost.value }
        PermissionManager(androidContext(), settings, get(), get(), autoConnect)
    }
    single<PermissionGateway> { get<PermissionManager>() }
    single<DisplaySizeGateway> { DisplaySizeController(androidContext(), get()) }
    single {
        PrimaryScreenKeepOnSync(
            screenSaverShowing = get<ScreenSaverOverlayManager>().isShowing,
            servicePort = get(),
            scope = get(named<AppCoroutineScope>()),
            pureBlackScreensaverShowing = get<PureBlackScreensaverManager>().isShowing,
            sendKeepOn = { service, keepOn -> service.setPrimaryScreenKeepOn(keepOn) },
        )
    }
    single {
        VirtualDisplayIdTracker(
            servicePort = get(),
            startupBackend = get<AppSettingsManager>().startupBackend,
            runnerPort = get(),
            scope = get(named<AppCoroutineScope>()),
        )
    }
}