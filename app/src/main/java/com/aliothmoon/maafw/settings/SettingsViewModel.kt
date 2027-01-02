package com.aliothmoon.maafw.settings

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.SystemApkInstaller
import com.aliothmoon.maafw.domain.ProjectMetadata
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.CpuInferenceBounds
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.DeviceConfigReport
import com.aliothmoon.maafw.runner.FishDetLutConfig
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.ModelVariantScanner
import com.aliothmoon.maafw.runner.ScannedModelVariants
import com.aliothmoon.maafw.update.AndroidAbi
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.OkHttpUpdateDownloader
import com.aliothmoon.maafw.update.TransferRateMeter
import com.aliothmoon.maafw.update.UpdateCheckFailure
import com.aliothmoon.maafw.update.CdkVerification
import com.aliothmoon.maafw.update.CdkVerifyRequest
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateCheckRequest
import com.aliothmoon.maafw.update.UpdateCheckResult
import com.aliothmoon.maafw.update.UpdateDownloadResult
import com.aliothmoon.maafw.update.UpdateResolveRequest
import com.aliothmoon.maafw.update.UpdateResolveResult
import com.aliothmoon.maafw.update.UpdateService
import com.aliothmoon.maafw.update.UpdateSource
import com.aliothmoon.maafw.update.UpdateVersion
import com.aliothmoon.maafw.update.message
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.FlowPreview
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.debounce
import kotlinx.coroutines.flow.drop
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.filterIsInstance
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.receiveAsFlow
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.job
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber
import kotlin.coroutines.coroutineContext
import kotlin.time.Duration.Companion.milliseconds

/**
 * 设置页的 Activity 作用域会话
 *
 * 后端与 app 级设置在这里；运行配置仍由 SessionViewModel 持有，避免两颗状态互相抢写。
 */
@OptIn(FlowPreview::class)
class SettingsViewModel(
    private val permissionGateway: PermissionGateway,
    private val appSettings: AppSettingsGateway,
    private val projectRepository: ProjectRepository,
    private val updateService: UpdateService,
    private val updateDownloader: OkHttpUpdateDownloader,
    private val apkInstaller: SystemApkInstaller,
    private val isWifiNetwork: () -> Boolean = { true },
    private val currentVersion: String = BuildConfig.VERSION_NAME,
    /** 按安装包自己的 ABI 更新，不按设备：装 universal 的不会被换成单 ABI 包 */
    private val abi: AndroidAbi = AndroidAbi.fromPackageAbi(BuildConfig.MAFW_PACKAGE_ABI),
    private val buildMirrorchyanRid: String = BuildConfig.MAFW_MIRRORCHYAN_RID,
    private val clockMillis: () -> Long = { System.nanoTime() / 1_000_000 },
    private val cpuBoundsProvider: () -> CpuInferenceBounds = { CpuTopologyProbe.detectBounds() },
    private val modelVariantsScanner: () -> List<ScannedModelVariants> = { emptyList() },
    private val isConfigurationLocked: () -> Boolean = { false },
    private val deviceConfigProbe: DeviceConfigProbe? = null,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
    private val hotfixUpdateService: HotfixUpdateService? = null,
    private val resetAllDefaultsUseCase: ResetAllDefaultsUseCase? = null,
    private val isArm64Device: () -> Boolean = { ModelVariantScanner.isDeviceArm64() },
) : ViewModel() {

    private val updateOperation = MutableStateFlow(UpdatePanelState())
    private val cpuBounds: CpuInferenceBounds by lazy { cpuBoundsProvider() }
    private val scannedModelVariants = MutableStateFlow<List<ScannedModelVariants>?>(null)
    private val deviceConfigReport = MutableStateFlow<DeviceConfigReport?>(null)

    private val effectChannel = Channel<SettingsEffect>(Channel.BUFFERED)
    val effects: Flow<SettingsEffect> = effectChannel.receiveAsFlow()

    /** 只在 CAS 抢到 downloading 位后登记，取消不会误伤没抢到位的空跑协程 */
    private var downloadJob: Job? = null

    /** 最近一次手动/启动更新检查任务；切换更新源或渠道时立即取消并清空旧候选 */
    private var checkJob: Job? = null
    private var checkEpoch: Long = 0L
    private var frozenCandidate: FrozenUpdateCandidate? = null

    private var cdkJob: Job? = null

    /** 多账号开关串行防抖任务：快速连续切换时取消前序未落盘操作，避免竞态 */
    private var multiAccountToggleJob: Job? = null

    /** 防止连点重复并发触发全量重置 */
    private var resetDefaultsJob: Job? = null

    private data class FrozenUpdateCandidate(
        val source: UpdateSource,
        val channel: UpdateChannel,
        val version: String,
        val abi: AndroidAbi,
        val mirrorchyanRid: String?,
        val githubRepository: String?,
    )

    /** 本进程里最近一次验成有效的 CDK 与结果 */
    private var verifiedCdk: Pair<String, CdkVerification.Valid>? = null

    init {
        viewModelScope.launch { startupUpdateCheck() }
        hotfixUpdateService?.let { service ->
            viewModelScope.launch {
                checkStartupHotfixIfEnabled(
                    hotfixUpdateService = service,
                    appSettings = appSettings,
                    projectRepository = projectRepository,
                    fallbackVersion = currentVersion,
                    ioDispatcher = ioDispatcher,
                ) { candidate ->
                    updateOperation.update { it.copy(availableHotfix = candidate) }
                    effectChannel.trySend(
                        SettingsEffect.ShowMessage(
                            uiTextOf(R.string.hotfix_available_fmt, candidate.version, candidate.assetName),
                        ),
                    )
                }
            }
        }
        // 填完 CDK 停一会儿就验一次；进设置页那次由界面发 VerifyCdk
        viewModelScope.launch {
            appSettings.loaded.first { it }
            // 先防抖再滤空：反过来时输完 1 秒内清空，空串被滤掉，防抖照样吐出清空前那份去验
            appSettings.mirrorchyanCdk.drop(1).debounce(CDK_CHECK_DEBOUNCE_MS.milliseconds)
                .filter(String::isNotBlank).collect(::verifyCdk)
        }
        // 资源包首次就绪、热导入或重装完成后自动重扫描模型变体，确保 UI 与实际文件实时自洽。
        viewModelScope.launch {
            refreshAiModelVariants()
            refreshDeviceConfigReport()
            projectRepository.state
                .filterIsInstance<ProjectState.Ready>()
                .collect {
                    refreshAiModelVariants()
                    refreshDeviceConfigReport()
                }
        }
        // 控制后端切换或权限状态更新后刷新本机配置评估徽章
        viewModelScope.launch {
            permissionGateway.state
                .drop(1)
                .collect { refreshDeviceConfigReport() }
        }
    }

    // 使用集合版 combine 突破 Kotlin Flow 最多 5 参重载限制，统一聚合全部 9 个受管模型精度偏好。
    private val storedModelPrecisions = combine(
        listOf(
            appSettings.aiPrecisionCoastalSeg,
            appSettings.aiPrecisionFishDet,
            appSettings.aiPrecisionReticleCls,
            appSettings.aiPrecisionInlandSeg,
            appSettings.aiPrecisionBeachSeg,
            appSettings.aiPrecisionBeachcombingDet,
            appSettings.aiPrecisionBeachcombingDetCrop,
            appSettings.aiPrecisionChopTileSeg,
            appSettings.aiPrecisionChopViewgenSeg,
        ),
    ) { values: Array<ModelPrecision> ->
        mapOf(
            AiModelIds.COASTAL_SEG to values[0],
            AiModelIds.FISH_DET to values[1],
            AiModelIds.RETICLE_CLS to values[2],
            AiModelIds.INLAND_SEG to values[3],
            AiModelIds.BEACH_SEG to values[4],
            AiModelIds.BEACHCOMBING_DET to values[5],
            AiModelIds.BEACHCOMBING_DET_CROP to values[6],
            AiModelIds.CHOP_TILE_SEG to values[7],
            AiModelIds.CHOP_VIEWGEN_SEG to values[8],
        )
    }

    private val inferencePanel: Flow<InferenceSettingsUiState> = combine(
        appSettings.aiInferenceThreads,
        appSettings.aiInferenceEp,
        appSettings.experimentalMobileModels,
        storedModelPrecisions,
        scannedModelVariants,
    ) { storedThreads, inferenceEp, experimentalMobileModels, precisions, scanned ->
        val bounds = cpuBounds
        val clampedThreads = CpuTopologyProbe.clampConfiguredThreads(storedThreads, bounds.maxAllowedThreads)
        val isArm64 = isArm64Device()
        val scannedById = scanned.orEmpty().associateBy { it.spec.modelId }
        val models = ModelVariantScanner.MANAGED_MODELS.map { spec ->
            val variant = scannedById[spec.modelId]
            val available = variant?.availablePrecisions.orEmpty()
            val stored = precisions[spec.modelId] ?: ModelPrecision.AUTO
            val directMobileExp = variant?.mobileExp
            val supersedingVariant = spec.mobileExpSupersededByModelId?.let { scannedById[it] }
            val supersedingMobileExp = supersedingVariant?.mobileExp
            val mobileExpSource = when {
                directMobileExp != null -> directMobileExp
                supersedingMobileExp != null -> supersedingMobileExp
                else -> null
            }
            val mobileExpAvailable = mobileExpSource?.isAvailable == true
            val resolvedMobileExpRuntime = mobileExpSource?.resolveRuntime(inferenceEp, isArm64)
            val mobileExpOverrideMode = when {
                resolvedMobileExpRuntime == null -> MobileExpOverrideMode.NONE
                spec.mobileExpOnly -> MobileExpOverrideMode.ALWAYS_ACTIVE
                !experimentalMobileModels -> MobileExpOverrideMode.NONE
                directMobileExp != null -> MobileExpOverrideMode.REPLACED
                supersedingMobileExp != null -> MobileExpOverrideMode.MERGED_INTO_UNIFIED
                else -> MobileExpOverrideMode.NONE
            }
            val mobileExpRuntime = if (mobileExpOverrideMode != MobileExpOverrideMode.NONE) {
                resolvedMobileExpRuntime
            } else {
                null
            }
            ModelPrecisionItemUiState(
                modelId = spec.modelId,
                availablePrecisions = available,
                selectedPrecision = stored,
                effectivePrecision = if (spec.builtInNative) {
                    null
                } else {
                    ModelVariantScanner.resolveEffectivePrecision(stored, available)
                },
                availableFiles = variant?.availableFiles.orEmpty(),
                fallbackNotice = !spec.builtInNative && ModelVariantScanner.didFallback(stored, available),
                showOnlyWhenMultiple = spec.showOnlyWhenMultiple,
                activeVersionTag = variant?.activeVersionTag,
                versionFellBack = variant?.versionFellBack == true,
                builtInNative = spec.builtInNative,
                resident = spec.resident,
                mobileExpOnly = spec.mobileExpOnly,
                mobileExpStem = mobileExpSource?.stem ?: spec.mobileExpStem,
                mobileExpAvailable = mobileExpAvailable,
                mobileExpOverrideMode = mobileExpOverrideMode,
                mobileExpRuntime = mobileExpRuntime,
            )
        }
        InferenceSettingsUiState(
            realCpuCores = bounds.realCores,
            maxAllowedThreads = bounds.maxAllowedThreads,
            configuredThreads = clampedThreads,
            inferenceEp = inferenceEp,
            experimentalMobileModels = experimentalMobileModels,
            models = models,
            scanned = scanned != null,
            isArm64 = isArm64,
        )
    }.combine(appSettings.aiCpuAffinity) { base, affinity ->
        base.copy(aiCpuAffinity = affinity)
    }.combine(appSettings.aiNcnnFp16) { base, ncnnFp16 ->
        base.copy(aiNcnnFp16 = ncnnFp16)
    }

    private val updatePanel = combine(
        updateOperation,
        appSettings.updateChannel,
        appSettings.updateSource,
        appSettings.mirrorchyanCdk,
        appSettings.autoCheckUpdate,
    ) { operation, channel, source, cdk, autoCheck ->
        operation.copy(
            channel = channel,
            updateSource = source,
            mirrorchyanCdk = cdk,
            autoCheckUpdate = autoCheck,
        )
    }.combine(appSettings.autoDownloadPolicy) { base, policy ->
        base.copy(autoDownloadPolicy = policy)
    }.combine(appSettings.githubToken) { base, token ->
        base.copy(githubToken = token)
    }.combine(projectRepository.state) { base, projectState ->
        val metadata = (projectState as? ProjectState.Ready)?.definition?.metadata
        base.copy(
            updateSource = resolveUpdateSource(base.updateSource, metadata),
            mirrorchyanAvailable = isMirrorchyanAvailable(metadata),
        )
    }

    private val fishDetLutPanel: Flow<FishDetLutConfig> = combine(
        appSettings.fishDetLutEnabled,
        appSettings.fishDetLutMode,
        appSettings.fishDetLutDarkLumaThresholdPct,
        appSettings.fishDetLutGammaMinPct,
        appSettings.fishDetLutWbEnabled,
    ) { enabled, mode, darkPct, gammaPct, wbEnabled ->
        FishDetLutConfig(
            enabled = enabled,
            mode = mode,
            darkLumaThresholdPct = darkPct,
            gammaMinPct = gammaPct,
            wbEnabled = wbEnabled,
        )
    }.combine(appSettings.fishDetLutGainMaxPct) { base, gainMaxPct ->
        base.copy(gainMaxPct = gainMaxPct)
    }.combine(appSettings.fishDetLutUpdateInterval) { base, interval ->
        base.copy(updateInterval = interval)
    }

    val uiState: StateFlow<SettingsUiState> = combine(
        permissionGateway.state,
        updatePanel,
        appSettings.pipOnHome,
        appSettings.runDurationLimitEnabled,
        appSettings.runDurationLimitMinutes,
    ) { remote, update, pipOnHome, durationLimitEnabled, durationLimitMinutes ->
        SettingsUiState(
            remoteAccess = remote,
            update = update,
            pipOnHome = pipOnHome,
            runDurationLimitEnabled = durationLimitEnabled,
            runDurationLimitMinutes = durationLimitMinutes,
        )
    }.combine(appSettings.uiScale) { base, uiScale ->
        base.copy(uiScale = uiScale)
    }.combine(appSettings.thermalGuardEnabled) { base, thermalGuard ->
        base.copy(thermalGuardEnabled = thermalGuard)
    }.combine(appSettings.developerModeEnabled) { base, devMode ->
        base.copy(developerModeEnabled = devMode)
    }.combine(inferencePanel) { base, inference ->
        base.copy(inferenceSettings = inference)
    }.combine(appSettings.suppressDeviceConfigWarning) { base, suppress ->
        base.copy(suppressDeviceConfigWarning = suppress)
    }.combine(deviceConfigReport) { base, report ->
        base.copy(deviceConfigReport = report)
    }.combine(appSettings.redeemAutoSyncBeforeRun) { base, autoSync ->
        base.copy(redeemAutoSyncBeforeRun = autoSync)
    }.combine(appSettings.redeemSelectedAccountHash) { base, accountHash ->
        base.copy(redeemSelectedAccountHash = accountHash)
    }.combine(appSettings.preserveRootPrivilege) { base, preserveRoot ->
        base.copy(preserveRootPrivilege = preserveRoot)
    }.combine(appSettings.virtualDisplayFocusBoost) { base, focusBoost ->
        base.copy(virtualDisplayFocusBoost = focusBoost)
    }.combine(appSettings.previewSmoothnessMode) { base, smoothness ->
        base.copy(previewSmoothnessMode = smoothness)
    }.combine(appSettings.multiAccountStatsEnabled) { base, multiAccount ->
        base.copy(multiAccountStatsEnabled = multiAccount)
    }.combine(appSettings.continueOnTaskFailure) { base, continueOnFailure ->
        base.copy(continueOnTaskFailure = continueOnFailure)
    }.combine(appSettings.maxConsecutiveTaskFailures) { base, maxFailures ->
        base.copy(maxConsecutiveTaskFailures = maxFailures)
    }.combine(appSettings.autoRelaunchOnInputFailure) { base, autoRelaunch ->
        base.copy(autoRelaunchOnInputFailure = autoRelaunch)
    }.combine(appSettings.autoRelaunchMaxAttempts) { base, maxAttempts ->
        base.copy(autoRelaunchMaxAttempts = maxAttempts)
    }.combine(appSettings.autoRelaunchOnUnexpectedTaskFailure) { base, unexpectedFailure ->
        base.copy(autoRelaunchOnUnexpectedTaskFailure = unexpectedFailure)
    }.combine(appSettings.autoRelaunchResetAttemptsOnRecovery) { base, resetOnRecovery ->
        base.copy(autoRelaunchResetAttemptsOnRecovery = resetOnRecovery)
    }.combine(appSettings.skipStartAppWhenInWorld) { base, skipStart ->
        base.copy(skipStartAppWhenInWorld = skipStart)
    }.combine(fishDetLutPanel) { base, lut ->
        base.copy(fishDetLut = lut)
    }.combine(appSettings.experimentalTasksEnabled) { base, expTasks ->
        base.copy(experimentalTasksEnabled = expTasks)
    }.combine(appSettings.shutdownAfterTaskEnabled) { base, shutdownEnabled ->
        base.copy(shutdownAfterTaskEnabled = shutdownEnabled)
    }.combine(appSettings.disableLivePreview) { base, disableLivePreview ->
        base.copy(disableLivePreview = disableLivePreview)
    }.combine(appSettings.volumeKeyEmergencyStop) { base, volumeEstop ->
        base.copy(volumeKeyEmergencyStop = volumeEstop)
    }.combine(appSettings.autoFetchAnnouncements) { base, autoFetchAnnouncements ->
        base.copy(autoFetchAnnouncements = autoFetchAnnouncements)
    }.combine(appSettings.virtualDisplayBackend) { base, virtualDisplayBackend ->
        base.copy(virtualDisplayBackend = virtualDisplayBackend)
    }.combine(appSettings.loaded) { base, loaded ->
        base.copy(settingsLoaded = loaded)
    }.combine(appSettings.firstRunWizardCompleted) { base, wizardCompleted ->
        base.copy(firstRunWizardCompleted = wizardCompleted)
    }.stateIn(
        scope = viewModelScope,
        started = SharingStarted.WhileSubscribed(5_000),
        initialValue = SettingsUiState(),
    )

    fun onIntent(intent: SettingsIntent) {
        when (intent) {
            is SettingsIntent.SetBackend -> viewModelScope.launch {
                permissionGateway.setBackend(intent.backend)
            }

            // 下载过程中锁死更新设置：UI 已禁用控件，这里是写入口的二次校验（锁定两层惯例）
            is SettingsIntent.SetUpdateChannel -> viewModelScope.launch {
                if (updateSettingsLocked()) return@launch
                if (intent.channel != appSettings.updateChannel.value) {
                    invalidateUpdateCandidate()
                }
                appSettings.setUpdateChannel(intent.channel)
            }

            is SettingsIntent.SetUpdateSource -> viewModelScope.launch {
                if (updateSettingsLocked()) return@launch
                if (intent.source == UpdateSource.MIRRORCHYAN && !isMirrorchyanAvailable(projectMetadata())) {
                    return@launch
                }
                if (intent.source != appSettings.updateSource.value) {
                    invalidateUpdateCandidate()
                }
                appSettings.setUpdateSource(intent.source)
            }

            is SettingsIntent.SetMirrorchyanCdk -> viewModelScope.launch {
                if (updateSettingsLocked()) return@launch
                // 只多敲了首尾空白：落盘值不变、不会重验，清了状态就再也回不来
                if (intent.cdk.trim() == appSettings.mirrorchyanCdk.value) return@launch
                // 旧 CDK 的结果别挂在新输入旁边
                cdkJob?.cancel()
                updateOperation.update { it.copy(cdkStatus = CdkStatus.None) }
                appSettings.setMirrorchyanCdk(intent.cdk)
            }

            is SettingsIntent.SetGithubToken -> viewModelScope.launch {
                if (updateSettingsLocked()) return@launch
                val normalized = AppSettingsManager.sanitizeGithubToken(intent.token)
                if (normalized == appSettings.githubToken.value) return@launch
                appSettings.setGithubToken(normalized)
            }

            // 首页首帧就会发：设置可能还没读盘，rid 来自 PI 时 PI 也可能还在载，这时验就是空跑一趟
            SettingsIntent.VerifyCdk -> viewModelScope.launch {
                appSettings.loaded.first { it }
                if (buildMirrorchyanRid.isBlank()) {
                    projectRepository.state.first { it !is ProjectState.Loading }
                }
                appSettings.mirrorchyanCdk.value.takeIf(String::isNotBlank)?.let(::verifyCdk)
            }

            is SettingsIntent.SetAutoCheckUpdate -> viewModelScope.launch {
                if (updateSettingsLocked()) return@launch
                appSettings.setAutoCheckUpdate(intent.enabled)
            }

            is SettingsIntent.SetAutoDownloadPolicy -> viewModelScope.launch {
                if (updateSettingsLocked()) return@launch
                appSettings.setAutoDownloadPolicy(intent.policy)
            }

            is SettingsIntent.SetAutoFetchAnnouncements -> viewModelScope.launch {
                appSettings.setAutoFetchAnnouncements(intent.enabled)
            }

            is SettingsIntent.SetPipOnHome -> viewModelScope.launch {
                appSettings.setPipOnHome(intent.enabled)
            }

            is SettingsIntent.SetVirtualDisplayBackend -> viewModelScope.launch {
                appSettings.setVirtualDisplayBackend(intent.backend)
            }

            is SettingsIntent.SetRunDurationLimitEnabled -> viewModelScope.launch {
                appSettings.setRunDurationLimitEnabled(intent.enabled)
            }

            is SettingsIntent.SetRunDurationLimitMinutes -> viewModelScope.launch {
                appSettings.setRunDurationLimitMinutes(intent.minutes)
            }

            is SettingsIntent.SetContinueOnTaskFailure -> viewModelScope.launch {
                appSettings.setContinueOnTaskFailure(intent.enabled)
            }

            is SettingsIntent.SetMaxConsecutiveTaskFailures -> viewModelScope.launch {
                appSettings.setMaxConsecutiveTaskFailures(intent.count)
            }

            is SettingsIntent.SetAutoRelaunchOnInputFailure -> viewModelScope.launch {
                appSettings.setAutoRelaunchOnInputFailure(intent.enabled)
            }

            is SettingsIntent.SetAutoRelaunchMaxAttempts -> viewModelScope.launch {
                appSettings.setAutoRelaunchMaxAttempts(intent.count)
            }

            is SettingsIntent.SetAutoRelaunchOnUnexpectedTaskFailure -> viewModelScope.launch {
                appSettings.setAutoRelaunchOnUnexpectedTaskFailure(intent.enabled)
            }

            is SettingsIntent.SetAutoRelaunchResetAttemptsOnRecovery -> viewModelScope.launch {
                appSettings.setAutoRelaunchResetAttemptsOnRecovery(intent.enabled)
            }

            is SettingsIntent.SetSkipStartAppWhenInWorld -> viewModelScope.launch {
                appSettings.setSkipStartAppWhenInWorld(intent.enabled)
            }

            is SettingsIntent.SetUiScale -> viewModelScope.launch {
                appSettings.setUiScale(intent.scale)
            }

            is SettingsIntent.SetThermalGuardEnabled -> viewModelScope.launch {
                appSettings.setThermalGuardEnabled(intent.enabled)
            }

            is SettingsIntent.SetDeveloperModeEnabled -> viewModelScope.launch {
                appSettings.setDeveloperModeEnabled(intent.enabled)
            }

            is SettingsIntent.SetInferenceThreads -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                val clamped = CpuTopologyProbe.clampConfiguredThreads(intent.threads, cpuBounds.maxAllowedThreads)
                appSettings.setAiInferenceThreads(clamped)
            }

            is SettingsIntent.SetInferenceEp -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setAiInferenceEp(intent.ep.toSelectable())
            }

            is SettingsIntent.SetAiCpuAffinity -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setAiCpuAffinity(intent.enabled)
            }

            is SettingsIntent.SetAiNcnnFp16 -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setAiNcnnFp16(intent.enabled)
            }

            is SettingsIntent.SetExperimentalMobileModels -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setExperimentalMobileModels(intent.enabled)
                // 开关切换后立即重扫本地资源目录，确保 mobile_exp/ 替换与启用状态实时刷新。
                refreshAiModelVariants()
            }

            is SettingsIntent.SetModelPrecision -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                val allScanned = scannedModelVariants.value ?: return@launch
                val scanned = allScanned
                    .firstOrNull { it.spec.modelId == intent.modelId }
                    ?: return@launch
                // 硬前提守卫：极速专属模型、已被极速模型接管的槽位，以及单精度模型均不允许写入经典精度偏好。
                if (!scanned.isSwitchable || intent.precision !in scanned.availablePrecisions) {
                    return@launch
                }
                if (appSettings.experimentalMobileModels.value && isOverriddenByMobileExp(scanned, allScanned)) {
                    return@launch
                }
                appSettings.setAiModelPrecision(intent.modelId, intent.precision)
            }

            SettingsIntent.RefreshAiModelVariants -> viewModelScope.launch {
                refreshAiModelVariants()
                refreshDeviceConfigReport()
            }

            is SettingsIntent.SetSuppressDeviceConfigWarning -> viewModelScope.launch {
                appSettings.setSuppressDeviceConfigWarning(intent.suppress)
                if (!intent.suppress) {
                    effectChannel.send(SettingsEffect.ShowMessage(uiTextOf(R.string.device_check_warning_restored)))
                }
            }

            SettingsIntent.RefreshDeviceConfigReport -> viewModelScope.launch {
                refreshDeviceConfigReport()
            }

            is SettingsIntent.SetRedeemAutoSyncBeforeRun -> viewModelScope.launch {
                appSettings.setRedeemAutoSyncBeforeRun(intent.enabled)
            }

            is SettingsIntent.SetRedeemSelectedAccountHash -> viewModelScope.launch {
                appSettings.setRedeemSelectedAccountHash(intent.accountHash)
            }

            is SettingsIntent.SetPreserveRootPrivilege -> viewModelScope.launch {
                appSettings.setPreserveRootPrivilege(intent.enabled)
            }

            is SettingsIntent.SetVirtualDisplayFocusBoost -> viewModelScope.launch {
                appSettings.setVirtualDisplayFocusBoost(intent.enabled)
            }

            is SettingsIntent.SetPreviewSmoothnessMode -> viewModelScope.launch {
                appSettings.setPreviewSmoothnessMode(intent.mode)
            }

            is SettingsIntent.SetMultiAccountStatsEnabled -> {
                multiAccountToggleJob?.cancel()
                multiAccountToggleJob = viewModelScope.launch {
                    appSettings.setMultiAccountStatsEnabled(intent.enabled)
                }
            }

            is SettingsIntent.SetFishDetLutEnabled -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setFishDetLutEnabled(intent.enabled)
            }

            is SettingsIntent.SetFishDetLutMode -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                val target = appSettings.fishDetLutConfigSnapshot().withPresetMode(intent.mode)
                appSettings.setFishDetLutMode(target.mode)
                if (target.mode != FishDetLutConfig.MODE_CUSTOM) {
                    appSettings.setFishDetLutDarkLumaThresholdPct(target.darkLumaThresholdPct)
                    appSettings.setFishDetLutGammaMinPct(target.gammaMinPct)
                    appSettings.setFishDetLutWbEnabled(target.wbEnabled)
                    appSettings.setFishDetLutGainMaxPct(target.gainMaxPct)
                }
            }

            is SettingsIntent.SetFishDetLutDarkLumaThresholdPct -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setFishDetLutDarkLumaThresholdPct(intent.pct)
                if (appSettings.fishDetLutEnabled.value) {
                    appSettings.setFishDetLutMode(FishDetLutConfig.MODE_CUSTOM)
                }
            }

            is SettingsIntent.SetFishDetLutGammaMinPct -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setFishDetLutGammaMinPct(intent.pct)
                if (appSettings.fishDetLutEnabled.value) {
                    appSettings.setFishDetLutMode(FishDetLutConfig.MODE_CUSTOM)
                }
            }

            is SettingsIntent.SetFishDetLutWbEnabled -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setFishDetLutWbEnabled(intent.enabled)
                if (appSettings.fishDetLutEnabled.value) {
                    appSettings.setFishDetLutMode(FishDetLutConfig.MODE_CUSTOM)
                }
            }

            is SettingsIntent.SetFishDetLutGainMaxPct -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setFishDetLutGainMaxPct(intent.pct)
                if (appSettings.fishDetLutEnabled.value) {
                    appSettings.setFishDetLutMode(FishDetLutConfig.MODE_CUSTOM)
                }
            }

            is SettingsIntent.SetFishDetLutUpdateInterval -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setFishDetLutUpdateInterval(intent.interval)
            }

            is SettingsIntent.SetExperimentalTasksEnabled -> viewModelScope.launch {
                if (intent.configurationLocked || isConfigurationLocked()) return@launch
                appSettings.setExperimentalTasksEnabled(intent.enabled)
            }

            is SettingsIntent.SetShutdownAfterTaskEnabled -> viewModelScope.launch {
                appSettings.setShutdownAfterTaskEnabled(intent.enabled)
            }

            is SettingsIntent.SetDisableLivePreview -> viewModelScope.launch {
                appSettings.setDisableLivePreview(intent.disabled)
            }

            is SettingsIntent.SetVolumeKeyEmergencyStop -> viewModelScope.launch {
                appSettings.setVolumeKeyEmergencyStop(intent.enabled)
            }

            is SettingsIntent.SetFirstRunWizardCompleted -> viewModelScope.launch {
                appSettings.setFirstRunWizardCompleted(intent.completed)
            }

            SettingsIntent.ResetAllDefaults -> {
                if (resetDefaultsJob?.isActive == true) return
                val useCase = resetAllDefaultsUseCase ?: return
                resetDefaultsJob = viewModelScope.launch {
                    when (val outcome = useCase.execute()) {
                        ResetAllDefaultsResult.Success -> {
                            refreshAiModelVariants()
                            refreshDeviceConfigReport()
                            effectChannel.send(
                                SettingsEffect.ShowMessage(uiTextOf(R.string.settings_reset_all_defaults_done)),
                            )
                        }

                        ResetAllDefaultsResult.Busy -> {
                            effectChannel.send(
                                SettingsEffect.ShowMessage(uiTextOf(R.string.settings_reset_all_defaults_busy)),
                            )
                        }

                        is ResetAllDefaultsResult.Failed -> {
                            effectChannel.send(SettingsEffect.ShowMessage(outcome.message))
                        }
                    }
                }
            }

            SettingsIntent.CheckUpdate -> {
                checkJob = viewModelScope.launch { checkUpdate() }
            }
            SettingsIntent.DownloadUpdate -> viewModelScope.launch { downloadUpdate() }
            SettingsIntent.CancelDownload -> downloadJob?.cancel()
            SettingsIntent.DismissUpdatePrompt -> updateOperation.update { it.copy(updatePrompt = null) }
            SettingsIntent.DismissUpdateError -> updateOperation.update { it.copy(errorPrompt = null) }
        }
    }

    /**
     * 启动自检：等设置读盘与 PI 就绪后查一次；VM 存活期内只跑这一回。
     * 不写 checkResult（首页不出现结果行）；已是最新弹 Toast（与手动检查同一句），失败照弹错误窗，
     * 发现新版本按自动下载开关走静默下载或弹「发现新版本」dialog
     *
     * 例外是「更新源缺少配置」：PI 不配更新源是合法选择，用户改不了，每次启动都弹只是噪音；手动检查照常报
     */
    private suspend fun startupUpdateCheck() {
        appSettings.loaded.first { it }
        if (!appSettings.autoCheckUpdate.value) return
        val metadata = projectRepository.state.filterIsInstance<ProjectState.Ready>()
            .first().definition.metadata
        if (updateOperation.value.checking || updateOperation.value.downloading) return
        val epoch = ++checkEpoch
        checkJob = coroutineContext.job
        updateOperation.update { it.copy(checking = true) }
        val rid = mirrorchyanRid(metadata)
        val reqSource = resolveUpdateSource(appSettings.updateSource.value, metadata)
        val reqChannel = appSettings.updateChannel.value
        val result = updateService.check(
            UpdateCheckRequest(
                source = reqSource,
                currentVersion = currentVersion,
                channel = reqChannel,
                abi = abi,
                mirrorchyanRid = rid,
                githubRepository = metadata.githubRepository,
                githubToken = appSettings.githubToken.value.takeIf { reqSource == UpdateSource.GITHUB && it.isNotBlank() },
            ),
        )
        if (epoch != checkEpoch) return
        val available = result as? UpdateCheckResult.UpdateAvailable
        if (available == null) {
            frozenCandidate = null
            Timber.tag("UpdateCheck").w("startup check found no update: %s", result)
            val unconfigured = result is UpdateCheckResult.SourceFailed &&
                result.reason == UpdateCheckFailure.MISSING_CONFIGURATION
            updateOperation.update {
                it.copy(
                    checking = false,
                    errorPrompt = result.message()?.takeUnless { unconfigured }?.let(UpdateErrorPrompt::check),
                )
            }
            if (result is UpdateCheckResult.UpToDate) {
                effectChannel.trySend(SettingsEffect.ShowMessage(uiTextOf(R.string.settings_update_up_to_date)))
            }
            return
        }
        frozenCandidate = FrozenUpdateCandidate(
            source = reqSource,
            channel = reqChannel,
            version = available.info.version,
            abi = abi,
            mirrorchyanRid = rid,
            githubRepository = metadata.githubRepository,
        )
        updateOperation.update { it.copy(checking = false, checkResult = result) }
        val policy = appSettings.autoDownloadPolicy.value
        if (policy.allowsAutoDownload(isWifiNetwork)) {
            downloadUpdate()
        } else {
            updateOperation.update { it.copy(updatePrompt = available) }
        }
    }

    private suspend fun checkUpdate() {
        if (updateOperation.value.checking || updateOperation.value.downloading) return
        val epoch = ++checkEpoch
        frozenCandidate = null
        updateOperation.update {
            it.copy(checking = true, checkResult = null, errorMessage = null, errorPrompt = null, updatePrompt = null)
        }
        val metadata = projectMetadata()
        val rid = mirrorchyanRid(metadata)
        val reqSource = resolveUpdateSource(appSettings.updateSource.value, metadata)
        val reqChannel = appSettings.updateChannel.value
        // checker 内部已把非取消异常吞成 SourceFailed，这里不需要再兜一层
        val result = updateService.check(
            UpdateCheckRequest(
                source = reqSource,
                currentVersion = currentVersion,
                channel = reqChannel,
                abi = abi,
                mirrorchyanRid = rid,
                githubRepository = metadata?.githubRepository,
                githubToken = appSettings.githubToken.value.takeIf { reqSource == UpdateSource.GITHUB && it.isNotBlank() },
            ),
        )
        if (epoch != checkEpoch) return
        frozenCandidate = (result as? UpdateCheckResult.UpdateAvailable)?.let { available ->
            FrozenUpdateCandidate(
                source = reqSource,
                channel = reqChannel,
                version = available.info.version,
                abi = abi,
                mirrorchyanRid = rid,
                githubRepository = metadata?.githubRepository,
            )
        }
        // 错误与更新走同一种呈现（弹窗），二者天然互斥：失败不可能同时是 UpdateAvailable
        updateOperation.update {
            it.copy(
                checking = false,
                checkResult = result,
                errorPrompt = result.message()?.let(UpdateErrorPrompt::check),
                updatePrompt = result as? UpdateCheckResult.UpdateAvailable,
            )
        }
        if (result is UpdateCheckResult.UpToDate) {
            effectChannel.trySend(SettingsEffect.ShowMessage(uiTextOf(R.string.settings_update_up_to_date)))
        }
    }

    private fun invalidateUpdateCandidate() {
        checkEpoch++
        checkJob?.cancel()
        checkJob = null
        frozenCandidate = null
        updateOperation.update {
            it.copy(
                checking = false,
                checkResult = null,
                updatePrompt = null,
                errorPrompt = null,
                errorMessage = null,
            )
        }
    }

    /** CAS 占 downloading 位并冻结用户已确认的候选元数据；连点与启动自检/手动并发抢不到位就静默放弃 */
    private fun claimDownload(): Pair<UpdateCheckResult.UpdateAvailable, FrozenUpdateCandidate?>? {
        val current = updateOperation.value
        val requested = current.availableUpdate ?: return null
        if (current.checking || current.downloading) return null
        val snapshot = frozenCandidate
        val claimed = current.copy(
            downloading = true,
            downloadedBytes = -1L,
            totalBytes = -1L,
            bytesPerSecond = -1L,
            errorMessage = null,
        )
        return if (updateOperation.compareAndSet(current, claimed)) requested to snapshot else null
    }

    private suspend fun refreshAiModelVariants() {
        val result = withContext(ioDispatcher) {
            runCatching { modelVariantsScanner() }.getOrDefault(emptyList())
        }
        scannedModelVariants.value = result
    }

    private fun isOverriddenByMobileExp(
        target: ScannedModelVariants,
        allScanned: List<ScannedModelVariants>,
    ): Boolean {
        val ep = appSettings.aiInferenceEp.value
        val isArm64 = isArm64Device()
        if (target.mobileExp?.resolveRuntime(ep, isArm64) != null) return true
        val supersedingId = target.spec.mobileExpSupersededByModelId ?: return false
        return allScanned.firstOrNull { it.spec.modelId == supersedingId }
            ?.mobileExp?.resolveRuntime(ep, isArm64) != null
    }

    private fun versionsMatch(expected: String, actual: String): Boolean {
        val e = UpdateVersion.parse(expected)
        val a = UpdateVersion.parse(actual)
        return if (e != null && a != null) e == a else expected.trim() == actual.trim()
    }

    private fun updateSettingsLocked(): Boolean = updateOperation.value.downloading

    /** 定时看一眼已下载字节数：网络卡住时下载器不回调，靠这里速度才会掉下来 */
    private suspend fun sampleDownloadSpeed() {
        // 头一次进度回来之前没东西可量
        updateOperation.first { it.downloadedBytes >= 0 }
        val meter = TransferRateMeter()
        while (true) {
            val rate = meter.sample(clockMillis(), updateOperation.value.downloadedBytes)
            updateOperation.update { it.copy(bytesPerSecond = rate) }
            delay(SPEED_SAMPLE_INTERVAL_MS)
        }
    }

    private suspend fun downloadUpdate() {
        // 二次触发（连点、启动自检与手动并发）不上错，CAS 抢不到位就静默快速返回
        val (requested, candidate) = claimDownload() ?: return
        downloadJob = coroutineContext.job

        val metadata = projectMetadata()
        val source = candidate?.source ?: resolveUpdateSource(appSettings.updateSource.value, metadata)
        val channel = candidate?.channel ?: appSettings.updateChannel.value
        val rid = candidate?.mirrorchyanRid ?: mirrorchyanRid(metadata)
        val githubRepository = candidate?.githubRepository ?: metadata?.githubRepository
        val targetVersion = candidate?.version ?: requested.info.version
        val cdk = appSettings.mirrorchyanCdk.value
        val githubToken = appSettings.githubToken.value
        // Mirror酱 无 CDK 必然解析失败；发请求前就地拦下，
        // 免得用户对着一个网络错误猜原因（MirrorChyanUpdateClient.resolve 有同款类型化校验兜其它调用方）
        if (source == UpdateSource.MIRRORCHYAN && cdk.isBlank()) {
            updateOperation.update {
                it.copy(
                    downloading = false,
                    updatePrompt = null,
                    errorPrompt = UpdateErrorPrompt.download(UpdateCheckFailure.CDK_REQUIRED.message),
                )
            }
            return
        }

        updateOperation.update { it.copy(updatePrompt = null) }

        try {
            // 严格按检查时冻结的源、渠道、ABI 与目标版本号解析下载端点，绝不按漂移后的新通道重解析
            val update = when (val resolved = updateService.resolve(
                UpdateResolveRequest(
                    source = source,
                    channel = channel,
                    abi = candidate?.abi ?: abi,
                    currentVersion = currentVersion,
                    mirrorchyanRid = rid,
                    mirrorchyanCdk = cdk.takeIf { source == UpdateSource.MIRRORCHYAN && it.isNotBlank() },
                    githubRepository = githubRepository,
                    githubToken = githubToken.takeIf { source == UpdateSource.GITHUB && it.isNotBlank() },
                    targetVersion = targetVersion,
                ),
            )) {
                is UpdateResolveResult.Resolved -> {
                    if (!versionsMatch(targetVersion, resolved.update.version)) {
                        Timber.tag("UpdateResolve").w(
                            "Resolved version %s drifted from confirmed target %s",
                            resolved.update.version,
                            targetVersion,
                        )
                        frozenCandidate = null
                        updateOperation.update {
                            it.copy(
                                downloading = false,
                                checkResult = null,
                                errorPrompt = UpdateErrorPrompt.download(
                                    uiTextOf(R.string.settings_update_no_downloadable_apk),
                                ),
                            )
                        }
                        return
                    }
                    resolved.update
                }

                is UpdateResolveResult.Failed -> {
                    val message = resolved.message()
                        ?: uiTextOf(R.string.settings_update_no_downloadable_apk)
                    updateOperation.update {
                        it.copy(downloading = false, errorPrompt = UpdateErrorPrompt.download(message))
                    }
                    return
                }
            }

            val result = coroutineScope {
                val speedSampler = launch { sampleDownloadSpeed() }
                try {
                    updateDownloader.download(
                        update = update,
                        onProgress = { downloaded, total ->
                            updateOperation.update {
                                it.copy(downloadedBytes = downloaded, totalBytes = total)
                            }
                        },
                    )
                } finally {
                    speedSampler.cancel()
                }
            }
            when (result) {
                is UpdateDownloadResult.Downloaded -> install(result)
                is UpdateDownloadResult.Failed -> updateOperation.update {
                    it.copy(downloading = false, errorMessage = result.message())
                }
            }
        } catch (e: CancellationException) {
            // 用户主动中断：放开 downloading 位，不上任何错误
            updateOperation.update { it.copy(downloading = false) }
            throw e
        } catch (e: Exception) {
            Timber.e(e, "download update error")
            updateOperation.update {
                it.copy(downloading = false, errorMessage = uiTextOf(R.string.update_fail_unknown))
            }
        }
    }

    private suspend fun install(result: UpdateDownloadResult.Downloaded) {
        when (val installResult = apkInstaller.install(result.update.file)) {
            SystemApkInstaller.Result.Started -> updateOperation.update {
                it.copy(downloading = false)
            }

            is SystemApkInstaller.Result.Failed -> updateOperation.update {
                it.copy(downloading = false, errorMessage = installResult.message())
            }
        }
    }

    /**
     * 验一次 [cdk]；迟到的旧 CDK 结果丢掉，已验过有效的不因一次网络失败降级
     */
    private fun verifyCdk(cdk: String) {
        cdkJob?.cancel()
        // 这个包没配 Mirror酱 rid：验不了，不能说成「请检查网络」
        val rid = mirrorchyanRid(projectMetadata()) ?: run {
            updateOperation.update { it.copy(cdkStatus = CdkStatus.None) }
            return
        }
        updateOperation.update { it.copy(cdkStatus = CdkStatus.Checking) }
        cdkJob = viewModelScope.launch {
            val result = updateService.verifyCdk(
                CdkVerifyRequest(
                    cdk = cdk,
                    currentVersion = currentVersion,
                    abi = abi,
                    channel = appSettings.updateChannel.value,
                    mirrorchyanRid = rid,
                ),
            )
            if (appSettings.mirrorchyanCdk.value != cdk) {
                // 改 CDK 时先清状态再异步落盘：防抖赶在落盘前吐出旧值的话，这一轮是在清状态之后才置的「正在验证」，
                // 不复位就一直挂着。更新一轮的验证会先取消这一轮，走到这里的不会盖掉别人的 Checking
                updateOperation.update { if (it.cdkStatus is CdkStatus.Checking) it.copy(cdkStatus = CdkStatus.None) else it }
                return@launch
            }
            val shown = when (result) {
                is CdkVerification.Valid -> result.also { verifiedCdk = cdk to it }
                is CdkVerification.Rejected -> result.also { verifiedCdk = null }
                CdkVerification.Unverified -> verifiedCdk?.takeIf { it.first == cdk }?.second ?: result
            }
            updateOperation.update { it.copy(cdkStatus = CdkStatus.Done(shown)) }
        }
    }

    private fun isMirrorchyanAvailable(metadata: ProjectMetadata?): Boolean =
        mirrorchyanRid(metadata) != null

    /**
     * 旧设备可能已落盘 MIRRORCHYAN；未配置 rid 时在读/执行层回落为 GITHUB，
     * 不覆写持久化偏好，后续补上 rid 后可自动恢复亮起与使用
     */
    private fun resolveUpdateSource(
        stored: UpdateSource,
        metadata: ProjectMetadata?,
    ): UpdateSource =
        if (stored == UpdateSource.MIRRORCHYAN && !isMirrorchyanAvailable(metadata)) {
            UpdateSource.GITHUB
        } else {
            stored
        }

    /** profile 钉的压过 PI 声明的：出包方知道自己发到哪个项目，PI 作者不一定知道 */
    private fun mirrorchyanRid(metadata: ProjectMetadata?): String? =
        buildMirrorchyanRid.trim().takeIf(String::isNotBlank)
            ?: metadata?.mirrorchyanRid?.trim()?.takeIf(String::isNotBlank)

    private suspend fun refreshDeviceConfigReport() {
        val probe = deviceConfigProbe ?: return
        val report = withContext(ioDispatcher) {
            runCatching { probe.inspect() }
                .onFailure { Timber.w(it, "device config probe failed") }
                .getOrNull()
        }
        if (report != null) {
            deviceConfigReport.value = report
        }
    }

    private fun projectMetadata(): ProjectMetadata? =
        (projectRepository.state.value as? ProjectState.Ready)?.definition?.metadata

    private companion object {
        const val CDK_CHECK_DEBOUNCE_MS = 1_000L
        const val SPEED_SAMPLE_INTERVAL_MS = 500L
    }
}
