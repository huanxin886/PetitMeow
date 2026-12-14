package com.aliothmoon.maafw.runner

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class CpuTopologyProbeTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun `parses valid sysfs cpu range formats and rejects malformed input`() {
        assertEquals(8, CpuTopologyProbe.parseCpuRangeList("0-7"))
        assertEquals(8, CpuTopologyProbe.parseCpuRangeList("0-3,4-7"))
        assertEquals(12, CpuTopologyProbe.parseCpuRangeList("0-11\n"))
        assertEquals(1, CpuTopologyProbe.parseCpuRangeList("0"))
        assertEquals(6, CpuTopologyProbe.parseCpuRangeList(" 0-3, 6-7 \r\n"))
        assertEquals(6, CpuTopologyProbe.parseCpuRangeList("0-3,2-5"))

        assertNull(CpuTopologyProbe.parseCpuRangeList(""))
        assertNull(CpuTopologyProbe.parseCpuRangeList("   \n"))
        assertNull(CpuTopologyProbe.parseCpuRangeList("abc"))
        assertNull(CpuTopologyProbe.parseCpuRangeList("7-3"))
        assertNull(CpuTopologyProbe.parseCpuRangeList("-1"))
        assertNull(CpuTopologyProbe.parseCpuRangeList("0,,1"))
        assertNull(CpuTopologyProbe.parseCpuRangeList("0-300"))
        assertNull(CpuTopologyProbe.parseCpuRangeList("0-1-2"))
    }

    @Test
    fun `falls back through possible present cpu directories and availableProcessors`() {
        val sysDir = temp.newFolder("sys_cpu")
        File(sysDir, "possible").writeText("0-7\n")
        File(sysDir, "present").writeText("0-3\n")
        assertEquals(8, CpuTopologyProbe.detectRealCores(sysDir, fallbackAvailableProcessors = { 4 }))

        // possible 异常时回退 present
        File(sysDir, "possible").writeText("broken-data\n")
        assertEquals(4, CpuTopologyProbe.detectRealCores(sysDir, fallbackAvailableProcessors = { 2 }))

        // possible 与 present 均失效时回退 cpu[0-9]+ 目录计数
        File(sysDir, "present").writeText("")
        repeat(6) { idx -> File(sysDir, "cpu$idx").mkdir() }
        File(sysDir, "cpufreq").mkdir()
        File(sysDir, "cpuidle").mkdir()
        assertEquals(6, CpuTopologyProbe.detectRealCores(sysDir, fallbackAvailableProcessors = { 2 }))

        // 全部 sysfs 信息缺失时回退 availableProcessors，最小保底 1
        val emptyDir = temp.newFolder("empty_sys_cpu")
        assertEquals(10, CpuTopologyProbe.detectRealCores(emptyDir, fallbackAvailableProcessors = { 10 }))
        assertEquals(1, CpuTopologyProbe.detectRealCores(emptyDir, fallbackAvailableProcessors = { 0 }))
    }

    @Test
    fun `computes strict 50 percent hard cap table and clamps configured threads`() {
        val expected = mapOf(
            1 to 1,
            2 to 1,
            3 to 1,
            4 to 2,
            6 to 3,
            8 to 4,
            9 to 4,
            10 to 5,
            12 to 6,
            16 to 8,
            20 to 10,
        )
        for ((cores, cap) in expected) {
            assertEquals("realCores=$cores", cap, CpuTopologyProbe.maxAllowedThreads(cores))
        }
        assertEquals(1, CpuTopologyProbe.maxAllowedThreads(0))
        assertEquals(1, CpuTopologyProbe.maxAllowedThreads(-8))

        assertEquals(0, CpuTopologyProbe.clampConfiguredThreads(0, maxAllowed = 4))
        assertEquals(0, CpuTopologyProbe.clampConfiguredThreads(-2, maxAllowed = 4))
        assertEquals(2, CpuTopologyProbe.clampConfiguredThreads(2, maxAllowed = 4))
        assertEquals(4, CpuTopologyProbe.clampConfiguredThreads(99, maxAllowed = 4))
        assertEquals(1, CpuTopologyProbe.clampConfiguredThreads(4, maxAllowed = 1))

        val bounds2 = CpuInferenceBounds(realCores = 2, maxAllowedThreads = CpuTopologyProbe.maxAllowedThreads(2))
        val bounds3 = CpuInferenceBounds(realCores = 3, maxAllowedThreads = CpuTopologyProbe.maxAllowedThreads(3))
        val bounds4 = CpuInferenceBounds(realCores = 4, maxAllowedThreads = CpuTopologyProbe.maxAllowedThreads(4))
        val bounds8 = CpuInferenceBounds(realCores = 8, maxAllowedThreads = CpuTopologyProbe.maxAllowedThreads(8))
        assertFalse(bounds2.supportsParallelDualModel)
        assertFalse(bounds3.supportsParallelDualModel)
        assertTrue(bounds4.supportsParallelDualModel)
        assertTrue(bounds8.supportsParallelDualModel)
    }

    @Test
    fun `detects flagship tri-cluster and Kirin 12-thread cpu frequencies with pure non-CJK summary`() {
        // Snapdragon 8 Gen 3 典型三丛集: 1×3.30GHz + 3×3.15GHz + 4×2.27GHz
        val sdDir = temp.newFolder("sys_cpu_sd8g3")
        File(sdDir, "possible").writeText("0-7\n")
        val sdKhz = listOf(
            2_265_600, 2_265_600, 2_265_600, 2_265_600,
            3_148_800, 3_148_800, 3_148_800,
            3_302_400,
        )
        sdKhz.forEachIndexed { idx, khz ->
            val freqDir = File(sdDir, "cpu$idx/cpufreq").apply { mkdirs() }
            File(freqDir, "cpuinfo_max_freq").writeText("$khz\n")
        }
        val sdProfile = CpuTopologyProbe.detectFrequencyProfile(sysCpuDir = sdDir)
        assertTrue(sdProfile.isReadable)
        assertEquals(3_302, sdProfile.maxCoreFreqMhz)
        assertEquals((sdKhz.sumOf { (it / 1_000).toLong() } / sdKhz.size).toInt(), sdProfile.avgCoreFreqMhz)
        assertEquals(8, sdProfile.highPerfCoreCount)
        assertEquals(8, sdProfile.readableCoreCount)
        assertEquals("1×3.30GHz + 3×3.15GHz + 4×2.27GHz", sdProfile.clusterSummary)
        assertFalse(sdProfile.clusterSummary.any { it.code >= 0x3000 })

        // Kirin 9010 12 线程低频高 IPC 拓扑: 2×2.30GHz + 6×2.18GHz + 4×1.55GHz
        val kirinDir = temp.newFolder("sys_cpu_kirin9010")
        File(kirinDir, "possible").writeText("0-11\n")
        val kirinKhz = listOf(
            1_550_000, 1_550_000, 1_550_000, 1_550_000,
            2_180_000, 2_180_000, 2_180_000, 2_180_000, 2_180_000, 2_180_000,
            2_300_000, 2_300_000,
        )
        kirinKhz.forEachIndexed { idx, khz ->
            val freqDir = File(kirinDir, "cpu$idx/cpufreq").apply { mkdirs() }
            File(freqDir, "cpuinfo_max_freq").writeText("$khz\n")
        }
        val kirinProfile = CpuTopologyProbe.detectFrequencyProfile(sysCpuDir = kirinDir)
        assertTrue(kirinProfile.isReadable)
        assertEquals(2_300, kirinProfile.maxCoreFreqMhz)
        assertEquals(2, kirinProfile.highPerfCoreCount)
        assertEquals(12, kirinProfile.readableCoreCount)
        assertEquals("2×2.30GHz + 6×2.18GHz + 4×1.55GHz", kirinProfile.clusterSummary)
    }

    @Test
    fun `falls back from cpuinfo_max_freq to scaling_max_freq and returns safe empty profile when unreadable`() {
        val fallbackDir = temp.newFolder("sys_cpu_freq_fallback")
        File(fallbackDir, "possible").writeText("0-3\n")
        // cpu0 仅 scaling_max_freq 存在；cpu1 cpuinfo 损坏回退 scaling；cpu2 全无效忽略；cpu3 缺失
        File(fallbackDir, "cpu0/cpufreq").mkdirs()
        File(fallbackDir, "cpu0/cpufreq/scaling_max_freq").writeText("2400000\n")

        File(fallbackDir, "cpu1/cpufreq").mkdirs()
        File(fallbackDir, "cpu1/cpufreq/cpuinfo_max_freq").writeText("0\n")
        File(fallbackDir, "cpu1/cpufreq/scaling_max_freq").writeText("1800000\n")

        File(fallbackDir, "cpu2/cpufreq").mkdirs()
        File(fallbackDir, "cpu2/cpufreq/cpuinfo_max_freq").writeText("not-a-freq\n")
        File(fallbackDir, "cpu2/cpufreq/scaling_max_freq").writeText("99999999999\n")

        val partial = CpuTopologyProbe.detectFrequencyProfile(sysCpuDir = fallbackDir)
        assertTrue(partial.isReadable)
        assertEquals(2_400, partial.maxCoreFreqMhz)
        assertEquals(2_100, partial.avgCoreFreqMhz)
        assertEquals(1, partial.highPerfCoreCount)
        assertEquals(2, partial.readableCoreCount)
        assertEquals("1×2.40GHz + 1×1.80GHz", partial.clusterSummary)

        // SELinux 不可读或空目录时绝不抛异常，返回 -1 / readableCoreCount=0
        val restrictedDir = temp.newFolder("sys_cpu_restricted")
        File(restrictedDir, "possible").writeText("0-7\n")
        val restricted = CpuTopologyProbe.detectFrequencyProfile(sysCpuDir = restrictedDir)
        assertFalse(restricted.isReadable)
        assertEquals(-1, restricted.maxCoreFreqMhz)
        assertEquals(-1, restricted.avgCoreFreqMhz)
        assertEquals(0, restricted.highPerfCoreCount)
        assertEquals(0, restricted.readableCoreCount)
        assertEquals("", restricted.clusterSummary)
    }

    @Test
    fun `formatFreqMhz prevents upward rounding across evaluation boundaries`() {
        assertEquals("900 MHz", CpuTopologyProbe.formatFreqMhz(900))
        assertEquals("900MHz", CpuTopologyProbe.formatFreqMhz(900, spaceBeforeUnit = false))
        assertEquals("1.59 GHz", CpuTopologyProbe.formatFreqMhz(1_599))
        assertEquals("1.60 GHz", CpuTopologyProbe.formatFreqMhz(1_600))
        assertEquals("2.19 GHz", CpuTopologyProbe.formatFreqMhz(2_199))
        assertEquals("2.20 GHz", CpuTopologyProbe.formatFreqMhz(2_200))
        assertEquals("2.29 GHz", CpuTopologyProbe.formatFreqMhz(2_299))
        assertEquals("2.30 GHz", CpuTopologyProbe.formatFreqMhz(2_300))
        assertEquals("2.79 GHz", CpuTopologyProbe.formatFreqMhz(2_799))
        assertEquals("2.80 GHz", CpuTopologyProbe.formatFreqMhz(2_800))
        assertEquals("3.30 GHz", CpuTopologyProbe.formatFreqMhz(3_302))
    }
}
