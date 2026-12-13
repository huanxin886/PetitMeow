package com.aliothmoon.maafw.di

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.config.passwordPlaintexts
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.UserConfiguration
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
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.github.huanxin886.petitmeow.core.logging.AndroidSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import kotlinx.coroutines.flow.first
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import org.koin.android.ext.koin.androidContext
import org.koin.dsl.module
import java.io.File

private const val DEFAULT_DISPLAY_TARGET_PACKAGE = "com.miHoYo.Planet"

private val displayDiagnosticsOverlayJson = Json {
    ignoreUnknownKeys = true
    prettyPrint = false
}

/**
 * 解析导出 `display.json` 时传给特权服务的目标游戏包名：
 * 优先采用看门狗实时锁定的目标包名，其次回退当前活跃配置中的 `StartApp_Package`，
 * 最终兜底默认游戏包名，彻底消除 `TARGET_PACKAGE_UNSPECIFIED` / `TOUCH_MAPPING_UNVERIFIED` 误报。
 */
internal fun resolveDisplayTargetPackage(
    watchdogPackage: String?,
    userConfig: UserConfiguration? = null,
    defaultPackage: String = DEFAULT_DISPLAY_TARGET_PACKAGE,
): String {
    watchdogPackage?.trim()?.takeIf { it.isNotEmpty() }?.let { return it.substringBefore('/') }
    val activeConfig = userConfig?.configuration(userConfig.activeConfigurationId)
    val startAppPkg = activeConfig?.tasks
        ?.firstOrNull { it.enabled && it.taskName == "PetitStartApp" }
        ?.optionValues?.get("StartApp_Package")
        ?.let { (it as? OptionValue.Inputs)?.values?.get("package") }
        ?.trim()
        ?.takeIf { it.isNotEmpty() }
    if (startAppPkg != null) return startAppPkg.substringBefore('/')
    return defaultPackage
}

/**
 * 将 App 侧持久化的分辨率策略（`manual` / `follow_resource`）回填至远端 `display.json` 的 `requested.source`。
 * 特权进程仅持有尺寸/DPI 而未感知 `AppSettingsManager.resolutionPolicy`，因此由 App 侧统一诊断导出入口补齐真实来源。
 */
internal fun applyDisplayPolicySource(rawDisplayJson: String, policySource: String): String {
    val normalizedSource = policySource.trim()
    if (rawDisplayJson.isBlank() || normalizedSource.isEmpty()) return rawDisplayJson
    val root = runCatching {
        displayDiagnosticsOverlayJson.parseToJsonElement(rawDisplayJson) as? JsonObject
    }.getOrNull() ?: return rawDisplayJson
    val requested = root["requested"] as? JsonObject ?: return rawDisplayJson
    if ((requested["source"] as? JsonPrimitive)?.content == normalizedSource) return rawDisplayJson
    val updatedRequested = JsonObject(requested + ("source" to JsonPrimitive(normalizedSource)))
    val updatedRoot = JsonObject(root + ("requested" to updatedRequested))
    return displayDiagnosticsOverlayJson.encodeToString(JsonObject.serializer(), updatedRoot)
}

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
                    val service = servicePort.serviceOrNull() ?: return@runCatching null
                    val watchdogPkg = runCatching { service.watchdogTargetPackage() }.getOrNull()
                    val userConfig = runCatching { configurationStore.data.first() }.getOrNull()
                    val targetPkg = resolveDisplayTargetPackage(watchdogPkg, userConfig)
                    service.getDisplayDiagnosticsJson(executionId.orEmpty(), targetPkg)
                }.getOrNull()
                    ?.takeIf(String::isNotBlank)
                    ?.let { raw -> applyDisplayPolicySource(raw, settings.resolutionPolicy.value.wire) }
            },
            rawConfigProvider = {
                val policy = settings.resolutionPolicy.value
                mapOf(
                    "backend" to settings.startupBackend.value.name,
                    "runMode" to settings.runMode.value.name,
                    "resolutionPreset" to settings.resolutionPreset.value.id,
                    "displayPolicySource" to policy.wire,
                    "manualResolutionPinned" to (policy == DisplayResolutionPolicy.MANUAL_FIXED).toString(),
                    "debugMode" to settings.debugMode.value.toString(),
                    "saveOnError" to settings.saveOnError.value.toString(),
                )
            },
        )
    }
}
