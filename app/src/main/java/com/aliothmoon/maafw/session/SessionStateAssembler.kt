package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResolvedProjectSession
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessState
import com.aliothmoon.maafw.privileged.ShizukuReadiness
import com.aliothmoon.maafw.privileged.SystemPermissionState
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.runner.RunLogVisibility
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.telemetry.TelemetryPolicy
import com.aliothmoon.maafw.theme.ThemeStyle
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.combine

/** app 设置的一次快照；combine 的元数上限是 5，几项设置得先并成一个 */
internal data class SettingsSnapshot(
    val runMode: RunMode,
    val overlayControlMode: OverlayControlMode,
    val screenSaverEnabled: Boolean,
    val resolutionPreset: ResolutionPreset,
    val debugMode: Boolean,
    val runLogVisibility: RunLogVisibility = RunLogVisibility(),
    val saveOnError: Boolean = true,
    val themeStyle: ThemeStyle = ThemeStyle.DEFAULT,
    val quick: QuickSnapshot = QuickSnapshot(),
    val runDurationLimitMinutes: Int = RunDurationLimit.DEFAULT_MINUTES,
    val disableLivePreview: Boolean = false,
)

/** 快捷面板「自动设置」那几项；同样只为压元数 */
internal data class QuickSnapshot(
    val closeAppAfterTask: Boolean = false,
    val touchPreviewEnabled: Boolean = true,
    val telemetryEnabled: Boolean = false,
    val telemetryAttachScreenshots: Boolean = false,
    val blackScreensaverAutoEnabled: Boolean = false,
)

/** 提权相关几条流的一次快照；只为把外层 combine 的元数压回 5 以内 */
internal data class PrivilegedSnapshot(
    val access: RemoteAccessState,
    val granting: Boolean,
    val readiness: ShizukuReadiness,
    val serviceState: PrivilegedServiceState,
    val systemPermissions: SystemPermissionState,
)

/**
 * 负责将项目定义、用户配置、运行器状态、提权状态与设置快照投影为只读 [SessionUiState]。
 * 对 `(project, config)` 做引用级缓存，避免高频 runner tick 重复触发重计算 `ConfigurationResolver.resolve`。
 */
internal class SessionStateAssembler(
    private val buildRunPlan: (ProjectDefinition, UserConfiguration, Boolean) -> RunPlanResult =
        { definition, config, emitDebugLog -> RunPlanBuilder.build(definition, config, emitDebugLog = emitDebugLog) },
) {
    private var resolveCacheKey: Pair<ProjectState, UserConfiguration>? = null
    private var resolveCacheValue: ResolvedProjectSession? = null
    private var patrolSummaryCacheKey: Triple<ProjectState, UserConfiguration, String>? = null
    private var patrolSummaryCacheValue: List<com.aliothmoon.maafw.runner.PatrolRunSummary>? = null

    fun effectiveRunMode(requested: RunMode, backend: RemoteBackend): RunMode =
        EffectiveRunModeResolver.resolve(
            requested = requested,
            backend = backend,
            foregroundAllowed = BuildConfig.MAFW_FOREGROUND_ALLOWED,
        )

    fun buildPrivilegedFlow(
        permissionGateway: PermissionGateway,
        shownReadiness: Flow<ShizukuReadiness>,
    ): Flow<PrivilegedSnapshot> = combine(
        permissionGateway.state,
        permissionGateway.isGranting,
        shownReadiness,
        permissionGateway.serviceState,
        permissionGateway.systemPermissions,
    ) { access, granting, readiness, service, system ->
        PrivilegedSnapshot(access, granting, readiness, service, system)
    }

    fun buildSettingsFlow(appSettings: AppSettingsGateway): Flow<SettingsSnapshot> = combine(
        appSettings.runMode,
        appSettings.overlayControlMode,
        appSettings.screenSaverEnabled,
        appSettings.resolutionPreset,
        appSettings.debugMode,
    ) { runMode, overlayMode, screenSaver, resolution, debug ->
        SettingsSnapshot(runMode, overlayMode, screenSaver, resolution, debug)
    }.combine(appSettings.themeStyle) { snapshot, style ->
        snapshot.copy(themeStyle = style)
    }.combine(appSettings.runLogVisibility) { snapshot, levels ->
        snapshot.copy(runLogVisibility = levels)
    }.combine(appSettings.saveOnError) { snapshot, save ->
        snapshot.copy(saveOnError = save)
    }.combine(
        combine(
            appSettings.closeAppAfterTask,
            appSettings.touchPreviewEnabled,
            appSettings.telemetryEnabled,
            appSettings.telemetryAttachScreenshots,
            appSettings.blackScreensaverAutoEnabled,
            ::QuickSnapshot,
        ),
    ) { snapshot, quick -> snapshot.copy(quick = quick) }
        .combine(appSettings.runDurationLimitMinutes) { snapshot, minutes ->
            snapshot.copy(runDurationLimitMinutes = minutes)
        }
        .combine(appSettings.disableLivePreview) { snapshot, disabled ->
            snapshot.copy(disableLivePreview = disabled)
        }

    fun buildUiState(
        project: ProjectState,
        config: UserConfiguration,
        runner: RunnerState,
        privileged: PrivilegedSnapshot,
        settings: SettingsSnapshot,
    ): SessionUiState {
        val runMode = effectiveRunMode(settings.runMode, privileged.access.configuredBackend)
        val base = SessionUiState(
            projectState = project,
            runner = runner,
            themeMode = config.themeMode,
            debugMode = settings.debugMode,
            runLogVisibility = settings.runLogVisibility,
            saveOnError = settings.saveOnError,
            themeStyle = settings.themeStyle,
            runMode = runMode,
            overlayControlMode = settings.overlayControlMode,
            screenSaverEnabled = settings.screenSaverEnabled,
            blackScreensaverAutoEnabled = settings.quick.blackScreensaverAutoEnabled,
            closeAppAfterTask = settings.quick.closeAppAfterTask,
            touchPreviewEnabled = settings.quick.touchPreviewEnabled,
            disableLivePreview = settings.disableLivePreview,
            globalRunDurationLimitMinutes = settings.runDurationLimitMinutes,
            telemetryEnabled = false,
            telemetryAttachScreenshots = false,
            resolutionPreset = settings.resolutionPreset,
            remoteAccess = privileged.access,
            remoteAccessGranting = privileged.granting,
            shizukuReadiness = privileged.readiness,
            privilegedService = privileged.serviceState,
            systemPermissions = privileged.systemPermissions,
        )
        if (project !is ProjectState.Ready) return base
        val session = resolveCached(project, config)
        val metadata = project.definition.metadata
        val telemetryDeclared = TelemetryPolicy.isDeclared(project.definition.telemetry)
        val touchBackendTag = when (privileged.access.configuredBackend) {
            RemoteBackend.ACCESSIBILITY -> "accessibility"
            RemoteBackend.ROOT -> "root"
            RemoteBackend.SHIZUKU -> "shizuku"
        }
        val patrolSummaries = resolvePatrolSummariesCached(project, config, touchBackendTag)
        return base.copy(
            projectMetadata = metadata,
            telemetryDeclared = telemetryDeclared,
            // NET-03: 未配置受信任 DSN 时已同步撤回 DataStore 历史同意，此处再按声明态兜底门控
            telemetryEnabled = telemetryDeclared && settings.quick.telemetryEnabled,
            telemetryAttachScreenshots = telemetryDeclared &&
                settings.quick.telemetryEnabled &&
                settings.quick.telemetryAttachScreenshots,
            configurationList = session.configurationList,
            activeConfiguration = session.activeConfiguration,
            taskCatalog = session.taskCatalog,
            globalOptions = session.globalOptions,
            settingSections = session.settingSections,
            resourceOptions = session.resourceOptions,
            controllerOptions = session.controllerOptions,
            templates = session.templates,
            environment = session.environment,
            sessionDiagnostics = session.diagnostics,
            patrolRunSummaries = patrolSummaries,
            // 前台模式无后台虚拟屏画面，置 null 避免误挂载虚拟屏 SurfaceView 与纯预览 FPS 轮询
            previewResolution = if (runMode == RunMode.BACKGROUND) settings.resolutionPreset.resolution else null,
        )
    }

    private fun resolveCached(project: ProjectState.Ready, config: UserConfiguration): ResolvedProjectSession {
        val cached = resolveCacheValue
        val key = resolveCacheKey
        if (cached != null && key != null && key.first === project && key.second === config) return cached
        return ConfigurationResolver.resolve(project.definition, config).also {
            resolveCacheKey = project to config
            resolveCacheValue = it
        }
    }

    private fun resolvePatrolSummariesCached(
        project: ProjectState.Ready,
        config: UserConfiguration,
        touchBackendTag: String,
    ): List<com.aliothmoon.maafw.runner.PatrolRunSummary> {
        val cached = patrolSummaryCacheValue
        val key = patrolSummaryCacheKey
        if (cached != null && key != null &&
            key.first === project && key.second === config && key.third == touchBackendTag
        ) {
            return cached
        }
        val builtSummary = when (
            val built = buildRunPlan(project.definition, config, false)
        ) {
            is RunPlanResult.Success -> RunPlanBuilder.summarizePatrolRun(
                plan = built.plan,
                touchBackendOverride = touchBackendTag,
            )

            else -> emptyList()
        }
        patrolSummaryCacheKey = Triple(project, config, touchBackendTag)
        patrolSummaryCacheValue = builtSummary
        return builtSummary
    }
}
