package com.aliothmoon.maafw.runner

import android.app.ActivityManager
import android.content.Context
import android.os.Build
import android.os.StatFs
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.PiInstallState
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.util.AbiCompatibility

/**
 * Android 实机硬件与运行环境探针。
 *
 * 每一项系统读取均以 `runCatching` 兜底，遇到定制 ROM 权限收敛或服务异常时
 * 返回负值指标并交由 [DeviceConfigEvaluator] 标为受限，绝不抛出未捕获异常。
 */
class AndroidDeviceHardwareProbe(
    private val context: Context,
    private val permissionGateway: PermissionGateway,
    private val appSettings: AppSettingsGateway,
    private val piInstaller: PiInstaller,
    private val piInstallCoordinator: PiInstallCoordinator,
    private val projectRepository: ProjectRepository,
    private val foregroundAllowed: Boolean = BuildConfig.MAFW_FOREGROUND_ALLOWED,
) : DeviceConfigProbe {

    override suspend fun inspect(): DeviceConfigReport {
        val supportedAbis = runCatching { Build.SUPPORTED_ABIS?.toList().orEmpty() }.getOrDefault(emptyList())
        val missingX8664 = runCatching {
            AbiCompatibility.detectMissingX8664ForIoApp(context) != null
        }.getOrDefault(false)

        val cpuBounds = runCatching { CpuTopologyProbe.detectBounds() }
            .getOrElse { CpuInferenceBounds(realCores = 1, maxAllowedThreads = 1) }
        val cpuFreq = runCatching { CpuTopologyProbe.detectFrequencyProfile(realCores = cpuBounds.realCores) }
            .getOrDefault(CpuFrequencyProfile())
        val socModel = probeSocModel()

        val mem = probeMemory()
        val freeStorageMb = probeFreeStorageMb()

        val access = permissionGateway.state.value
        val backend = access.configuredBackend
        val backendAvailable = access.isAvailable(backend)
        val backendGranted = access.isGranted(backend)
        val serviceConnected = permissionGateway.serviceState.value == PrivilegedServiceState.Connected
        val effectiveRunMode = EffectiveRunModeResolver.resolve(
            requested = appSettings.runMode.value,
            backend = backend,
            foregroundAllowed = foregroundAllowed,
        )

        val piInstallState = piInstallCoordinator.state.value
        val projectState = projectRepository.state.value
        val piInstallFailed = piInstallState is PiInstallState.Failed || projectState is ProjectState.Error
        val piInitializing = !piInstallFailed && projectState !is ProjectState.Ready

        val piRoot = runCatching { piInstaller.installedDir() }.getOrNull()
        val scanned = if (piRoot != null && piRoot.isDirectory) {
            runCatching { ModelVariantScanner.scanAll(piRoot) }.getOrDefault(emptyList())
        } else {
            emptyList()
        }
        val coreScanned = scanned.filter { !it.spec.mobileExpOnly }
        val totalManagedModels = ModelVariantScanner.MANAGED_MODELS.count { !it.mobileExpOnly }
        val installedModelsCount = coreScanned.count { it.isInstalled }
        val switchableModelsCount = coreScanned.count { it.isSwitchable }

        val snapshot = DeviceConfigSnapshot(
            apiLevel = Build.VERSION.SDK_INT,
            androidRelease = Build.VERSION.RELEASE.orEmpty(),
            supportedAbis = supportedAbis,
            missingX8664ForIoApp = missingX8664,
            realCpuCores = cpuBounds.realCores,
            maxCoreFreqMhz = cpuFreq.maxCoreFreqMhz,
            avgCoreFreqMhz = cpuFreq.avgCoreFreqMhz,
            highPerfCoreCount = cpuFreq.highPerfCoreCount,
            readableFreqCoreCount = cpuFreq.readableCoreCount,
            cpuFreqClusterSummary = cpuFreq.clusterSummary,
            socModel = socModel,
            totalRamMb = mem.totalRamMb,
            availRamMb = mem.availRamMb,
            systemLowMemory = mem.lowMemory,
            freeStorageMb = freeStorageMb,
            configuredBackend = backend,
            backendAvailable = backendAvailable,
            backendGranted = backendGranted,
            serviceConnected = serviceConnected,
            effectiveRunMode = effectiveRunMode,
            piInstallFailed = piInstallFailed,
            piInitializing = piInitializing,
            totalManagedModels = totalManagedModels,
            installedModelsCount = installedModelsCount,
            switchableModelsCount = switchableModelsCount,
        )
        return DeviceConfigEvaluator.evaluate(snapshot)
    }

    private fun probeSocModel(): String = runCatching {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            Build.SOC_MODEL.orEmpty().trim().takeUnless {
                it.isBlank() || it.equals(Build.UNKNOWN, ignoreCase = true)
            }.orEmpty()
        } else {
            ""
        }
    }.getOrDefault("")

    private fun probeMemory(): MemorySnapshot = runCatching {
        val am = context.getSystemService(Context.ACTIVITY_SERVICE) as? ActivityManager
            ?: return@runCatching MemorySnapshot()
        val info = ActivityManager.MemoryInfo()
        am.getMemoryInfo(info)
        MemorySnapshot(
            totalRamMb = if (info.totalMem > 0L) info.totalMem / BYTES_PER_MIB else -1L,
            availRamMb = if (info.availMem >= 0L) info.availMem / BYTES_PER_MIB else -1L,
            lowMemory = info.lowMemory,
        )
    }.getOrDefault(MemorySnapshot())

    private fun probeFreeStorageMb(): Long = runCatching {
        val targetDir = runCatching {
            piInstaller.installedDir().takeIf { it.exists() } ?: context.filesDir
        }.getOrElse { context.filesDir }
        StatFs(targetDir.absolutePath).availableBytes / BYTES_PER_MIB
    }.getOrDefault(-1L)

    private data class MemorySnapshot(
        val totalRamMb: Long = -1L,
        val availRamMb: Long = -1L,
        val lowMemory: Boolean = false,
    )

    private companion object {
        const val BYTES_PER_MIB = 1024L * 1024L
    }
}
