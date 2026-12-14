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
}
