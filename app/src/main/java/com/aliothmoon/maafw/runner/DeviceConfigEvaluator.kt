package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode

/**
 * 本机硬件与运行环境四档评级。
 *
 * 严格遵循 `UNUSABLE > MAY_HAVE_ISSUES > OPTIMAL > RECOMMENDED` 优先级判定。
 */
enum class DeviceConfigTier {
    /** 性能最好的配置：旗舰级硬件 + 提权虚拟屏 + 全模型就绪 */
    OPTIMAL,

    /** 推荐的配置：主流稳定运行基线，满足虚拟屏与双模型并发 */
    RECOMMENDED,

    /** 可能存在问题的配置：可启动但有明显卡顿、前台受限、杀后台或模型缺失风险 */
    MAY_HAVE_ISSUES,

    /** 完全不可使用的配置：缺少必要系统/指令集或资源严重不足，强行启动极易失败 */
    UNUSABLE,
    ;

    val requiresPreStartWarning: Boolean
        get() = this == UNUSABLE || this == MAY_HAVE_ISSUES
}

/** 单条检测命中项的严重级别，用于排序（BLOCKING 永远在 WARNING 之前）与 UI 着色。 */
enum class DeviceConfigIssueSeverity {
    BLOCKING,
    WARNING,
}

/**
 * 本机配置评估命中的强类型原因码（纯数据枚举，严禁携带已解析本地化文本以守住 `UiTextBoundaryTest`）。
 */
enum class DeviceConfigIssueCode(val severity: DeviceConfigIssueSeverity) {
    // 阻断级（任意 1 项即归入 UNUSABLE）
    API_BELOW_MIN(DeviceConfigIssueSeverity.BLOCKING),
    UNSUPPORTED_32BIT_ABI(DeviceConfigIssueSeverity.BLOCKING),
    EMULATOR_MISSING_X86_64_LIBS(DeviceConfigIssueSeverity.BLOCKING),
    SINGLE_CORE_CPU(DeviceConfigIssueSeverity.BLOCKING),
    CRITICALLY_LOW_CPU_FREQ(DeviceConfigIssueSeverity.BLOCKING),
    CRITICALLY_LOW_TOTAL_RAM(DeviceConfigIssueSeverity.BLOCKING),
    CRITICALLY_LOW_STORAGE(DeviceConfigIssueSeverity.BLOCKING),
    RESOURCE_PACK_FAILED(DeviceConfigIssueSeverity.BLOCKING),

    // 风险 / 降级（未触发阻断且任意 1 项命中即归入 MAY_HAVE_ISSUES）
    API_NO_VIRTUAL_DISPLAY(DeviceConfigIssueSeverity.WARNING),
    LOW_CPU_CORES_SERIAL_ONLY(DeviceConfigIssueSeverity.WARNING),
    LOW_CPU_FREQ(DeviceConfigIssueSeverity.WARNING),
    TIGHT_TOTAL_RAM(DeviceConfigIssueSeverity.WARNING),
    LOW_AVAILABLE_RAM(DeviceConfigIssueSeverity.WARNING),
    LOW_STORAGE_HEADROOM(DeviceConfigIssueSeverity.WARNING),
    HARDWARE_PROBE_INCOMPLETE(DeviceConfigIssueSeverity.WARNING),
    ACCESSIBILITY_BACKEND_DEGRADED(DeviceConfigIssueSeverity.WARNING),
    PRIVILEGED_BACKEND_UNAVAILABLE(DeviceConfigIssueSeverity.WARNING),
    RESOURCE_PACK_INITIALIZING(DeviceConfigIssueSeverity.WARNING),
    VISION_MODELS_MISSING(DeviceConfigIssueSeverity.WARNING),
}

/** 单条评估问题记录。 */
data class DeviceConfigIssue(
    val code: DeviceConfigIssueCode,
) {
    val severity: DeviceConfigIssueSeverity
        get() = code.severity
}

/**
 * 本机硬件与运行环境采集快照（纯 Kotlin 值对象，零 Android 依赖）。
 *
 * - [totalRamMb]、[availRamMb]、[freeStorageMb] 为负值表示系统服务读取受限，
 *   评估器会将其标为 [DeviceConfigIssueCode.HARDWARE_PROBE_INCOMPLETE] 而非误判为 UNUSABLE。
 * - [maxCoreFreqMhz] / [avgCoreFreqMhz] 为 `<= 0` 表示 `cpufreq` 受 SELinux 限制不可读；
 *   此时绝不触发阻断或风险启动警告，仅阻止晋升至 [DeviceConfigTier.OPTIMAL]。
 */
data class DeviceConfigSnapshot(
    val apiLevel: Int,
    val androidRelease: String = "",
    val supportedAbis: List<String>,
    val missingX8664ForIoApp: Boolean = false,
    val realCpuCores: Int,
    val maxCoreFreqMhz: Int = -1,
    val avgCoreFreqMhz: Int = -1,
    val highPerfCoreCount: Int = 0,
    val readableFreqCoreCount: Int = 0,
    val cpuFreqClusterSummary: String = "",
    val socModel: String = "",
    val totalRamMb: Long,
    val availRamMb: Long,
    val systemLowMemory: Boolean = false,
    val freeStorageMb: Long,
    val configuredBackend: RemoteBackend,
    val backendAvailable: Boolean,
    val backendGranted: Boolean,
    val serviceConnected: Boolean = false,
    val effectiveRunMode: RunMode = RunMode.BACKGROUND,
    val piInstallFailed: Boolean = false,
    val piInitializing: Boolean = false,
    val totalManagedModels: Int = 0,
    val installedModelsCount: Int = 0,
    val switchableModelsCount: Int = 0,
) {
    val primaryAbi: String
        get() = supportedAbis.firstOrNull().orEmpty()

    val has64BitAbi: Boolean
        get() = supportedAbis.any { it == ABI_ARM64_V8A || it == ABI_X86_64 }

    /** 是否成功读取到有效 CPU 最高主频（SELinux 限制时为 `false`）。 */
    val hasReadableCpuFreq: Boolean
        get() = maxCoreFreqMhz > 0

    /** 严格派生自 [realCpuCores] 的 `<=50%` 线程硬上限，杜绝 copy 时与核数失配。 */
    val maxAllowedThreads: Int
        get() = CpuTopologyProbe.maxAllowedThreads(realCpuCores)

    val supportsParallelDualModel: Boolean
        get() = maxAllowedThreads >= 2

    companion object {
        const val ABI_ARM64_V8A = "arm64-v8a"
        const val ABI_X86_64 = "x86_64"
    }
}

/** 一次本机配置评估的完整输出。 */
data class DeviceConfigReport(
    val tier: DeviceConfigTier,
    val snapshot: DeviceConfigSnapshot,
    val issues: List<DeviceConfigIssue>,
) {
    val blockingIssues: List<DeviceConfigIssue>
        get() = issues.filter { it.severity == DeviceConfigIssueSeverity.BLOCKING }

    val warningIssues: List<DeviceConfigIssue>
        get() = issues.filter { it.severity == DeviceConfigIssueSeverity.WARNING }

    val requiresPreStartWarning: Boolean
        get() = tier.requiresPreStartWarning
}

/**
 * 本机配置探测接口：解耦 Android 实机探针与 ViewModel/单测。
 */
fun interface DeviceConfigProbe {
    suspend fun inspect(): DeviceConfigReport

    companion object {
        /** 供未显式配置探针的既有测试使用的默认高配放行探针。 */
        val OPTIMAL_DEFAULT: DeviceConfigProbe = DeviceConfigProbe {
            DeviceConfigEvaluator.evaluate(
                DeviceConfigSnapshot(
                    apiLevel = DeviceConfigEvaluator.OPTIMAL_MIN_API,
                    androidRelease = "12",
                    supportedAbis = listOf(DeviceConfigSnapshot.ABI_ARM64_V8A),
                    realCpuCores = DeviceConfigEvaluator.OPTIMAL_MIN_CORES,
                    maxCoreFreqMhz = DeviceConfigEvaluator.OPTIMAL_MIN_CPU_FREQ_MHZ,
                    avgCoreFreqMhz = 2_400,
                    highPerfCoreCount = DeviceConfigEvaluator.OPTIMAL_MIN_CORES,
                    readableFreqCoreCount = DeviceConfigEvaluator.OPTIMAL_MIN_CORES,
                    cpuFreqClusterSummary = "8×2.80GHz",
                    totalRamMb = DeviceConfigEvaluator.OPTIMAL_MIN_TOTAL_RAM_MB,
                    availRamMb = DeviceConfigEvaluator.OPTIMAL_MIN_AVAIL_RAM_MB,
                    freeStorageMb = DeviceConfigEvaluator.OPTIMAL_MIN_STORAGE_MB,
                    configuredBackend = RemoteBackend.SHIZUKU,
                    backendAvailable = true,
                    backendGranted = true,
                    serviceConnected = true,
                    effectiveRunMode = RunMode.BACKGROUND,
                ),
            )
        }
    }
}

/**
 * 纯 Kotlin 四档本机配置评估引擎（零 Android 依赖、100% JVM 可单测）。
 *
 * 结合《星布谷地》官方安卓最低/推荐基线（最低 6 GB RAM / Android 9 / 骁龙 855 档；
 * 推荐 8 GB+ RAM / Android 16 / 骁龙 8 Gen 1 / 麒麟 9010 档；游戏另需预留 ≥ 12 GB 存储）
 * 与 PetitMeow 后台虚拟屏 + 本地多模型视觉推理开销校准：
 * - CPU 主频：`< 1.6 GHz` 阻断；`1.6–2.2 GHz` 风险；`≥ 2.2 GHz` 推荐；
 *   最优档需 `(≥ 8 核 && ≥ 2.8 GHz)` 或 `(≥ 12 线程 && ≥ 2.3 GHz)`（兼容低频高 IPC 旗舰）；
 *   SELinux 限制读不到主频（`<= 0`）时不触发任何风险警告，仅封顶至 `RECOMMENDED`。
 * - 物理内存（扣除 Android 内核 Modem/GPU carveout）：
 *   `< 4608 MiB`（≤ 4 GB 标称，低于游戏 6 GB 最低线）-> [DeviceConfigTier.UNUSABLE]；
 *   `4608..6655 MiB`（6 GB 标称，仅达游戏最低线易杀后台）-> [DeviceConfigTier.MAY_HAVE_ISSUES]；
 *   `6656..9215 MiB`（8 GB 标称，达官方推荐线）-> [DeviceConfigTier.RECOMMENDED]；
 *   `>= 9216 MiB`（12 GB+ 标称旗舰充裕）-> [DeviceConfigTier.OPTIMAL] 候选。
 * - 系统版本：沿用本工具虚拟屏实机门槛（API 29+ 推荐、API 31+ 最优，不误杀 Android 12–15 旗舰）。
 */
object DeviceConfigEvaluator {

    const val MIN_SUPPORTED_API = 28
    const val MIN_VIRTUAL_DISPLAY_API = 29
    const val OPTIMAL_MIN_API = 31

    const val MIN_DUAL_MODEL_CORES = 4
    const val OPTIMAL_MIN_CORES = 8
    const val OPTIMAL_HIGH_IPC_MIN_CORES = 12

    const val UNUSABLE_CPU_FREQ_MHZ = 1_600
    const val RECOMMENDED_MIN_CPU_FREQ_MHZ = 2_200
    const val OPTIMAL_MIN_CPU_FREQ_MHZ = 2_800
    const val OPTIMAL_HIGH_IPC_MIN_CPU_FREQ_MHZ = 2_300

    const val UNUSABLE_TOTAL_RAM_MB = 4_608L
    const val RECOMMENDED_MIN_TOTAL_RAM_MB = 6_656L
    const val OPTIMAL_MIN_TOTAL_RAM_MB = 9_216L

    const val RECOMMENDED_MIN_AVAIL_RAM_MB = 1_024L
    const val OPTIMAL_MIN_AVAIL_RAM_MB = 2_560L

    const val UNUSABLE_STORAGE_MB = 512L
    const val RECOMMENDED_MIN_STORAGE_MB = 2_048L
    const val OPTIMAL_MIN_STORAGE_MB = 6_144L

    fun evaluate(snapshot: DeviceConfigSnapshot): DeviceConfigReport {
        val blocking = mutableListOf<DeviceConfigIssue>()
        val warnings = mutableListOf<DeviceConfigIssue>()

        // 1. 收集全部阻断级问题（UNUSABLE）
        if (snapshot.apiLevel < MIN_SUPPORTED_API) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.API_BELOW_MIN)
        }
        if (!snapshot.has64BitAbi) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.UNSUPPORTED_32BIT_ABI)
        }
        if (snapshot.missingX8664ForIoApp) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.EMULATOR_MISSING_X86_64_LIBS)
        }
        if (snapshot.realCpuCores <= 1) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.SINGLE_CORE_CPU)
        }
        if (snapshot.maxCoreFreqMhz in 1 until UNUSABLE_CPU_FREQ_MHZ) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.CRITICALLY_LOW_CPU_FREQ)
        }
        if (snapshot.totalRamMb in 0L until UNUSABLE_TOTAL_RAM_MB) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.CRITICALLY_LOW_TOTAL_RAM)
        }
        if (snapshot.freeStorageMb in 0L until UNUSABLE_STORAGE_MB) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.CRITICALLY_LOW_STORAGE)
        }
        if (snapshot.piInstallFailed) {
            blocking += DeviceConfigIssue(DeviceConfigIssueCode.RESOURCE_PACK_FAILED)
        }

        // 2. 收集全部风险/降级项（MAY_HAVE_ISSUES）
        if (snapshot.apiLevel == MIN_SUPPORTED_API) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.API_NO_VIRTUAL_DISPLAY)
        }
        if (snapshot.realCpuCores in 2 until MIN_DUAL_MODEL_CORES) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.LOW_CPU_CORES_SERIAL_ONLY)
        }
        // 仅在读到有效主频时判定频率偏低；SELinux 限制导致 <= 0 绝不误报风险弹窗
        if (snapshot.maxCoreFreqMhz in UNUSABLE_CPU_FREQ_MHZ until RECOMMENDED_MIN_CPU_FREQ_MHZ) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.LOW_CPU_FREQ)
        }
        if (snapshot.totalRamMb in UNUSABLE_TOTAL_RAM_MB until RECOMMENDED_MIN_TOTAL_RAM_MB) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.TIGHT_TOTAL_RAM)
        }
        if (snapshot.availRamMb in 0L until RECOMMENDED_MIN_AVAIL_RAM_MB || snapshot.systemLowMemory) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.LOW_AVAILABLE_RAM)
        }
        if (snapshot.freeStorageMb in UNUSABLE_STORAGE_MB until RECOMMENDED_MIN_STORAGE_MB) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.LOW_STORAGE_HEADROOM)
        }
        if (snapshot.totalRamMb < 0L || snapshot.availRamMb < 0L || snapshot.freeStorageMb < 0L) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.HARDWARE_PROBE_INCOMPLETE)
        }
        if (snapshot.configuredBackend == RemoteBackend.ACCESSIBILITY) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.ACCESSIBILITY_BACKEND_DEGRADED)
        }
        // Shizuku/Root 已安装但暂未授权连接不视为硬件风险（运行期会当场引导授权），仅未安装/不可用才报警
        val isPrivileged = snapshot.configuredBackend == RemoteBackend.SHIZUKU ||
            snapshot.configuredBackend == RemoteBackend.ROOT
        if (isPrivileged && !snapshot.backendAvailable) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.PRIVILEGED_BACKEND_UNAVAILABLE)
        }
        if (snapshot.piInitializing && !snapshot.piInstallFailed) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.RESOURCE_PACK_INITIALIZING)
        }
        if (
            !snapshot.piInstallFailed &&
            !snapshot.piInitializing &&
            snapshot.totalManagedModels > 0 &&
            snapshot.installedModelsCount < snapshot.totalManagedModels
        ) {
            warnings += DeviceConfigIssue(DeviceConfigIssueCode.VISION_MODELS_MISSING)
        }

        val allIssues = blocking + warnings
        val tier = when {
            blocking.isNotEmpty() -> DeviceConfigTier.UNUSABLE
            warnings.isNotEmpty() -> DeviceConfigTier.MAY_HAVE_ISSUES
            meetsOptimalCriteria(snapshot) -> DeviceConfigTier.OPTIMAL
            else -> DeviceConfigTier.RECOMMENDED
        }
        return DeviceConfigReport(
            tier = tier,
            snapshot = snapshot,
            issues = allIssues,
        )
    }

    private fun meetsOptimalCpuCriteria(snapshot: DeviceConfigSnapshot): Boolean =
        (snapshot.realCpuCores >= OPTIMAL_MIN_CORES && snapshot.maxCoreFreqMhz >= OPTIMAL_MIN_CPU_FREQ_MHZ) ||
            (
                snapshot.realCpuCores >= OPTIMAL_HIGH_IPC_MIN_CORES &&
                    snapshot.maxCoreFreqMhz >= OPTIMAL_HIGH_IPC_MIN_CPU_FREQ_MHZ
            )

    private fun meetsOptimalCriteria(snapshot: DeviceConfigSnapshot): Boolean =
        snapshot.apiLevel >= OPTIMAL_MIN_API &&
            snapshot.has64BitAbi &&
            !snapshot.missingX8664ForIoApp &&
            meetsOptimalCpuCriteria(snapshot) &&
            snapshot.totalRamMb >= OPTIMAL_MIN_TOTAL_RAM_MB &&
            snapshot.availRamMb >= OPTIMAL_MIN_AVAIL_RAM_MB &&
            !snapshot.systemLowMemory &&
            snapshot.freeStorageMb >= OPTIMAL_MIN_STORAGE_MB &&
            (snapshot.configuredBackend == RemoteBackend.SHIZUKU || snapshot.configuredBackend == RemoteBackend.ROOT) &&
            snapshot.backendAvailable &&
            !snapshot.piInstallFailed &&
            !snapshot.piInitializing &&
            snapshot.installedModelsCount >= snapshot.totalManagedModels
}
