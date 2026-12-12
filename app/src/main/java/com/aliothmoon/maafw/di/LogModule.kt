package com.aliothmoon.maafw.di

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.config.passwordPlaintexts
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.log.AppLogWriter
import com.aliothmoon.maafw.log.DeviceInfoCollector
import com.aliothmoon.maafw.log.DeviceInfoText
import com.aliothmoon.maafw.log.LogExportCollector
import com.aliothmoon.maafw.log.LogExportService
import com.aliothmoon.maafw.log.PrivilegedDeathForensics
import com.aliothmoon.maafw.log.ProcessExitRecorder
import com.aliothmoon.maafw.log.ProcessForensics
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.github.huanxin886.petitmeow.core.logging.AndroidSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import org.koin.android.ext.koin.androidContext
import kotlinx.coroutines.flow.first
import org.koin.dsl.module
import java.io.File

val logModule = module {
    single { AppLogWriter() }
    single {
        SingleWriterLogStore(
            backend = AndroidSqliteLogBackend(File(AppPaths.LOG_DIR, "petit_runs.db")),
            baseDispatcher = MaaDispatchers.IO,
            appSessionId = ServiceBootLogger.appSessionId,
        )
    }
    single { ProcessExitRecorder(androidContext(), get<PrivilegedServicePort>()) }
    single {
        ProcessForensics(
            servicePort = get(),
            recorder = get(),
            forensics = PrivilegedDeathForensics(PrivilegedDeathForensics.PrefsStore(androidContext())),
            dir = { File(AppPaths.LOG_DIR, AppFiles.PRIVILEGED_DEATH_DIR) },
            processPrefix = "${BuildConfig.APPLICATION_ID}:",
        )
    }
    single {
        val context = androidContext()
        val configurationStore = get<UserConfigurationStore>()
        val settings = get<AppSettingsManager>()
        val servicePort = get<PrivilegedServicePort>()
        LogExportService(
            context = context,
            baseDir = { AppPaths.ROOT },
            roots = { listOf(AppPaths.LOG_DIR, AppPaths.DEBUG_DIR) },
            piLogs = {
                LogExportCollector.PiLogs(File(AppPaths.ROOT, AppFiles.PI_DIR), BuildConfig.MAFW_PI_LOG_INCLUDE.toList())
            },
            debugMode = settings.debugMode::value,
            deviceInfo = {
                DeviceInfoText.render(DeviceInfoCollector.collect(context, AppPaths.ROOT))
            },
            secrets = { configurationStore.data.first().passwordPlaintexts() },
            structuredLogStore = { get<SingleWriterLogStore>() },
            authoritativeSnapshotProvider = { get<RunProgressAggregator>().currentSnapshot() },
            displayJsonProvider = { executionId ->
                runCatching {
                    servicePort.serviceOrNull()?.getDisplayDiagnosticsJson(executionId.orEmpty(), "")
                }.getOrNull()?.takeIf(String::isNotBlank)
            },
            rawConfigProvider = {
                mapOf(
                    "backend" to settings.startupBackend.value.name,
                    "runMode" to settings.runMode.value.name,
                    "resolutionPreset" to settings.resolutionPreset.value.id,
                    "debugMode" to settings.debugMode.value.toString(),
                    "saveOnError" to settings.saveOnError.value.toString(),
                )
            },
        )
    }
}
