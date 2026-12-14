package com.aliothmoon.maafw.runner

import java.io.File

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
 * 真实 CPU 核数探测器（与 C++ `probe_real_cpu_cores_from_dir` 保持同一套逐级回退规则）。
 *
 * 不能直接依赖 `Runtime.getRuntime().availableProcessors()`：Android big.LITTLE / 温控降频时
 * 离线核心会让在线核数来回跳变，导致设置页上限抖动。优先读取内核导出的硬件拓扑 `possible` / `present`。
 */
object CpuTopologyProbe {

    private const val MAX_SUPPORTED_CPU_INDEX = 255
    private const val MAX_SUPPORTED_CORES = 256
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
