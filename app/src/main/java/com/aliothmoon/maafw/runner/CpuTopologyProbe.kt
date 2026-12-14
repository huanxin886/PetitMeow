package com.aliothmoon.maafw.runner

import java.io.File
import java.util.Locale

/**
 * 设备真实 CPU 总核数与本地 ORT 推理线程硬上限探测结果。
 *
 * 硬约束：[maxAllowedThreads] 严格满足 `max(1, floor(realCores * 0.50))`，
 * 与 C++ 侧 `compute_ort_hard_cap(probe_real_cpu_cores())` 保持 100% 数值一致。
 */
data class CpuInferenceBounds(
    val realCores: Int,
    val maxAllowedThreads: Int,
) {
    /** 当前设备是否允许双模型并发推理（仅当线程上限 >= 2 时放行）。 */
    val supportsParallelDualModel: Boolean
        get() = maxAllowedThreads >= 2
}

/**
 * 设备各 CPU 核心最高主频拓扑只读探测结果（纯数字/ASCII，严禁含中文以守住 i18n 边界）。
 *
 * - [maxCoreFreqMhz] / [avgCoreFreqMhz] 为 `-1` 且 [readableCoreCount] 为 `0` 表示
 *   `cpufreq` sysfs 节点受 SELinux 或内核策略限制未能读取。
 * - [highPerfCoreCount] 统计最高主频 `>= 2200 MHz` 的性能核数量。
 * - [clusterSummary] 为按主频降序排列的频簇摘要（例如 `"1×3.30GHz + 3×3.15GHz + 4×2.27GHz"`），
 *   不可读时为空字符串。
 */
data class CpuFrequencyProfile(
    val maxCoreFreqMhz: Int = -1,
    val avgCoreFreqMhz: Int = -1,
    val highPerfCoreCount: Int = 0,
    val readableCoreCount: Int = 0,
    val clusterSummary: String = "",
) {
    /** 是否至少成功读取到 1 颗核心的有效主频。 */
    val isReadable: Boolean
        get() = readableCoreCount > 0 && maxCoreFreqMhz > 0
}

/**
 * 真实 CPU 核数探测器（与 C++ `probe_real_cpu_cores_from_dir` 保持同一套逐级回退规则）。
 *
 * 不能直接依赖 `Runtime.getRuntime().availableProcessors()`：Android big.LITTLE / 温控降频时
 * 离线核心会让在线核数来回跳变，导致设置页上限抖动。优先读取内核导出的硬件拓扑 `possible` / `present`。
 */
object CpuTopologyProbe {

    const val HIGH_PERF_CORE_MIN_MHZ = 2_200

    private const val MAX_SUPPORTED_CPU_INDEX = 255
    private const val MAX_SUPPORTED_CORES = 256
    private const val MIN_VALID_FREQ_KHZ = 100_000L
    private const val MAX_VALID_FREQ_KHZ = 20_000_000L
    private val DEFAULT_SYS_CPU_DIR = File("/sys/devices/system/cpu")
    private val CPU_DIR_REGEX = Regex("^cpu[0-9]+$")

    /**
     * 解析 Linux sysfs CPU 范围列表（如 `"0-7"`、`"0-3,4-7"`、`"0"`）。
     * 对重叠区间自动去重；遇到空串、倒序区间、负号、越界（>255）或乱码返回 `null`。
     */
    fun parseCpuRangeList(text: String): Int? {
        val trimmed = text.trim()
        if (trimmed.isEmpty()) return null

        val seen = BooleanArray(MAX_SUPPORTED_CORES)
        var count = 0

        for (rawToken in trimmed.split(',')) {
            val token = rawToken.trim()
            if (token.isEmpty()) return null

            val dashIdx = token.indexOf('-')
            if (dashIdx < 0) {
                val cpu = parseBoundedUint(token) ?: return null
                if (!seen[cpu]) {
                    seen[cpu] = true
                    count++
                }
            } else {
                if (token.indexOf('-', dashIdx + 1) >= 0) return null
                val start = parseBoundedUint(token.substring(0, dashIdx).trim()) ?: return null
                val end = parseBoundedUint(token.substring(dashIdx + 1).trim()) ?: return null
                if (start > end) return null
                for (i in start..end) {
                    if (!seen[i]) {
                        seen[i] = true
                        count++
                    }
                }
            }
        }

        return count.takeIf { it in 1..MAX_SUPPORTED_CORES }
    }

    /**
     * 按 `possible -> present -> cpu[0-9]+ 目录计数 -> availableProcessors() -> 1` 逐级探测真实总核数。
     * 所有 sysfs 读取均做异常兜底，不依赖 Root / Shizuku，SELinux 拦截时无感平滑回退。
     */
    fun detectRealCores(
        sysCpuDir: File = DEFAULT_SYS_CPU_DIR,
        fallbackAvailableProcessors: () -> Int = { Runtime.getRuntime().availableProcessors() },
    ): Int {
        readSmallTextOrNull(File(sysCpuDir, "possible"))?.let { raw ->
            parseCpuRangeList(raw)?.let { return it }
        }
        readSmallTextOrNull(File(sysCpuDir, "present"))?.let { raw ->
            parseCpuRangeList(raw)?.let { return it }
        }
        runCatching {
            if (sysCpuDir.isDirectory) {
                val dirCount = sysCpuDir.listFiles()?.count { child ->
                    child.isDirectory && CPU_DIR_REGEX.matches(child.name)
                } ?: 0
                if (dirCount in 1..MAX_SUPPORTED_CORES) {
                    return dirCount
                }
            }
        }
        return runCatching { fallbackAvailableProcessors() }.getOrDefault(1).coerceAtLeast(1)
    }

    /** 按整数公式 `max(1, (realCores * 50) / 100)` 计算 <=50% 硬上限，避免浮点舍入误差。 */
    fun maxAllowedThreads(realCores: Int): Int {
        val safeCores = realCores.coerceAtLeast(1).toLong()
        return ((safeCores * 50L) / 100L).toInt().coerceAtLeast(1)
    }

    /** 将用户配置的线程数规范化：`<= 0` 表示自动取上限（存为 `0`），`> 0` 强制钳位至 `[1, maxAllowed]`。 */
    fun clampConfiguredThreads(requested: Int, maxAllowed: Int): Int {
        if (requested <= 0) return 0
        return requested.coerceIn(1, maxAllowed.coerceAtLeast(1))
    }

    /** 解析落盘的线程数字符串；非法或 `<= 0` 归零为自动档，正数按本机硬上限钳位。 */
    fun parseStoredThreads(raw: String?, maxAllowed: Int): Int {
        val parsed = raw?.trim()?.toIntOrNull() ?: return 0
        return clampConfiguredThreads(parsed, maxAllowed)
    }

    /** 一次探测真实核数并算出对应 <=50% 硬上限。 */
    fun detectBounds(
        sysCpuDir: File = DEFAULT_SYS_CPU_DIR,
        fallbackAvailableProcessors: () -> Int = { Runtime.getRuntime().availableProcessors() },
    ): CpuInferenceBounds {
        val cores = detectRealCores(sysCpuDir, fallbackAvailableProcessors)
        return CpuInferenceBounds(
            realCores = cores,
            maxAllowedThreads = maxAllowedThreads(cores),
        )
    }

    /**
     * 遍历 `cpu0..cpu(N-1)` 只读探测核心最高主频（优先 `cpufreq/cpuinfo_max_freq`，回退 `scaling_max_freq`）。
     *
     * 所有 sysfs 访问均兜底捕获异常，SELinux 拦截或路径不可读时返回默认 `maxCoreFreqMhz = -1`、
     * `readableCoreCount = 0` 的安全空画像，绝不崩溃。
     */
    fun detectFrequencyProfile(
        realCores: Int? = null,
        sysCpuDir: File = DEFAULT_SYS_CPU_DIR,
        fallbackAvailableProcessors: () -> Int = { Runtime.getRuntime().availableProcessors() },
    ): CpuFrequencyProfile {
        val coreCount = (realCores ?: detectRealCores(sysCpuDir, fallbackAvailableProcessors))
            .coerceIn(1, MAX_SUPPORTED_CORES)
        val freqsMhz = ArrayList<Int>(coreCount)
        for (cpuIdx in 0 until coreCount) {
            val cpufreqDir = File(sysCpuDir, "cpu$cpuIdx/cpufreq")
            val khz = readFreqKhzOrNull(File(cpufreqDir, "cpuinfo_max_freq"))
                ?: readFreqKhzOrNull(File(cpufreqDir, "scaling_max_freq"))
            if (khz != null) {
                freqsMhz += (khz / 1_000L).toInt()
            }
        }
        if (freqsMhz.isEmpty()) return CpuFrequencyProfile()

        val maxMhz = freqsMhz.max()
        val avgMhz = (freqsMhz.sumOf { it.toLong() } / freqsMhz.size).toInt()
        val highPerfCores = freqsMhz.count { it >= HIGH_PERF_CORE_MIN_MHZ }

        val clusters = LinkedHashMap<String, Int>()
        for (mhz in freqsMhz.sortedDescending()) {
            val label = formatFreqMhz(mhz, spaceBeforeUnit = false)
            clusters[label] = (clusters[label] ?: 0) + 1
        }
        val summary = clusters.entries.joinToString(" + ") { (label, count) ->
            "${count}×$label"
        }

        return CpuFrequencyProfile(
            maxCoreFreqMhz = maxMhz,
            avgCoreFreqMhz = avgMhz,
            highPerfCoreCount = highPerfCores,
            readableCoreCount = freqsMhz.size,
            clusterSummary = summary,
        )
    }

    /**
     * 将正整数 MHz 格式化为纯 ASCII 主频字符串（例如 `3.30GHz` / `3.30 GHz` / `900MHz`）。
     *
     * 在 `1600 / 2200 / 2300 / 2800 MHz` 评估边界下方禁止向上进位，避免 `1599 MHz` 显示成
     * `1.60 GHz` 与 `< 1.6 GHz` 提示自相矛盾。
     */
    fun formatFreqMhz(freqMhz: Int, spaceBeforeUnit: Boolean = true): String {
        val safeMhz = freqMhz.coerceAtLeast(0)
        val sep = if (spaceBeforeUnit) " " else ""
        if (safeMhz < 1_000) return "${safeMhz}${sep}MHz"
        val ghzCenti = when {
            safeMhz in 1_595 until 1_600 -> 159
            safeMhz in 2_195 until 2_200 -> 219
            safeMhz in 2_295 until 2_300 -> 229
            safeMhz in 2_795 until 2_800 -> 279
            else -> (safeMhz + 5) / 10
        }
        return String.format(Locale.US, "%d.%02d%sGHz", ghzCenti / 100, ghzCenti % 100, sep)
    }

    private fun readFreqKhzOrNull(file: File): Long? {
        val raw = readSmallTextOrNull(file)?.trim() ?: return null
        val khz = raw.toLongOrNull() ?: return null
        return khz.takeIf { it in MIN_VALID_FREQ_KHZ..MAX_VALID_FREQ_KHZ }
    }

    private fun parseBoundedUint(token: String): Int? {
        if (token.isEmpty()) return null
        var value = 0
        for (ch in token) {
            if (ch !in '0'..'9') return null
            value = value * 10 + (ch - '0')
            if (value > MAX_SUPPORTED_CPU_INDEX) return null
        }
        return value
    }

    private fun readSmallTextOrNull(file: File): String? = runCatching {
        if (!file.isFile || !file.canRead()) return null
        file.bufferedReader().use { reader ->
            val buf = CharArray(1024)
            val n = reader.read(buf)
            if (n <= 0) null else String(buf, 0, n)
        }
    }.getOrNull()
}
