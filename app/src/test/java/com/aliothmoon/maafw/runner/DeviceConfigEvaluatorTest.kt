package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DeviceConfigEvaluatorTest {

    private fun optimalBaseline() = DeviceConfigSnapshot(
        apiLevel = 35,
        androidRelease = "15",
        supportedAbis = listOf("arm64-v8a"),
        missingX8664ForIoApp = false,
        realCpuCores = 8,
        maxCoreFreqMhz = 3_302,
        avgCoreFreqMhz = 2_720,
        highPerfCoreCount = 8,
        readableFreqCoreCount = 8,
        cpuFreqClusterSummary = "1×3.30GHz + 3×3.15GHz + 4×2.27GHz",
        socModel = "SM8650",
        totalRamMb = 11_400L,
        availRamMb = 3_800L,
        systemLowMemory = false,
        freeStorageMb = 12_288L,
        configuredBackend = RemoteBackend.SHIZUKU,
        backendAvailable = true,
        backendGranted = true,
        serviceConnected = true,
        effectiveRunMode = RunMode.BACKGROUND,
        piInstallFailed = false,
        piInitializing = false,
        totalManagedModels = 3,
        installedModelsCount = 3,
        switchableModelsCount = 2,
    )

    @Test
    fun `flagship snapshot meeting all thresholds evaluates to OPTIMAL with no issues`() {
        val report = DeviceConfigEvaluator.evaluate(optimalBaseline())
        assertEquals(DeviceConfigTier.OPTIMAL, report.tier)
        assertTrue(report.issues.isEmpty())
        assertFalse(report.requiresPreStartWarning)
        assertEquals(4, report.snapshot.maxAllowedThreads)
        assertTrue(report.snapshot.supportsParallelDualModel)
    }

    @Test
    fun `exact OPTIMAL lower boundaries evaluate to OPTIMAL including x86_64 and 7 models`() {
        val report = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(
                apiLevel = 31,
                supportedAbis = listOf("x86_64"),
                realCpuCores = 8,
                maxCoreFreqMhz = 2_800,
                totalRamMb = 9_216L,
                availRamMb = 2_560L,
                freeStorageMb = 6_144L,
                configuredBackend = RemoteBackend.ROOT,
                backendAvailable = true,
                backendGranted = false, // 已装待授权不视为硬件风险
                totalManagedModels = 7,
                installedModelsCount = 7,
            ),
        )
        assertEquals(DeviceConfigTier.OPTIMAL, report.tier)
        assertTrue(report.issues.isEmpty())
        assertFalse(report.requiresPreStartWarning)
    }

    @Test
    fun `api boundaries classify 27 UNUSABLE, 28 MAY_HAVE_ISSUES, 29-30 RECOMMENDED, 31 OPTIMAL`() {
        val api27 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(apiLevel = 27))
        assertEquals(DeviceConfigTier.UNUSABLE, api27.tier)
        assertEquals(listOf(DeviceConfigIssueCode.API_BELOW_MIN), api27.issues.map { it.code })
        assertTrue(api27.requiresPreStartWarning)

        val api28 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(apiLevel = 28))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, api28.tier)
        assertEquals(listOf(DeviceConfigIssueCode.API_NO_VIRTUAL_DISPLAY), api28.issues.map { it.code })
        assertTrue(api28.requiresPreStartWarning)

        val api29 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(apiLevel = 29))
        assertEquals(DeviceConfigTier.RECOMMENDED, api29.tier)
        assertTrue(api29.issues.isEmpty())
        assertFalse(api29.requiresPreStartWarning)

        val api30 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(apiLevel = 30))
        assertEquals(DeviceConfigTier.RECOMMENDED, api30.tier)
        assertTrue(api30.issues.isEmpty())

        val api31 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(apiLevel = 31))
        assertEquals(DeviceConfigTier.OPTIMAL, api31.tier)
    }

    @Test
    fun `abi boundaries classify 32-bit and missing x86_64 emulator libs as UNUSABLE`() {
        val arm32 = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(supportedAbis = listOf("armeabi-v7a", "armeabi")),
        )
        assertEquals(DeviceConfigTier.UNUSABLE, arm32.tier)
        assertEquals(listOf(DeviceConfigIssueCode.UNSUPPORTED_32BIT_ABI), arm32.issues.map { it.code })

        val emptyAbi = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(supportedAbis = emptyList()))
        assertEquals(DeviceConfigTier.UNUSABLE, emptyAbi.tier)
        assertEquals(listOf(DeviceConfigIssueCode.UNSUPPORTED_32BIT_ABI), emptyAbi.issues.map { it.code })

        val missingEmulatorLibs = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(supportedAbis = listOf("x86_64"), missingX8664ForIoApp = true),
        )
        assertEquals(DeviceConfigTier.UNUSABLE, missingEmulatorLibs.tier)
        assertEquals(
            listOf(DeviceConfigIssueCode.EMULATOR_MISSING_X86_64_LIBS),
            missingEmulatorLibs.issues.map { it.code },
        )
    }

    @Test
    fun `cpu core boundaries respect 50 percent thread cap across all four tiers`() {
        val singleCore = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 1))
        assertEquals(DeviceConfigTier.UNUSABLE, singleCore.tier)
        assertEquals(1, singleCore.snapshot.maxAllowedThreads)
        assertEquals(listOf(DeviceConfigIssueCode.SINGLE_CORE_CPU), singleCore.issues.map { it.code })

        for (cores in 2..3) {
            val lowCores = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = cores))
            assertEquals("cores=$cores", DeviceConfigTier.MAY_HAVE_ISSUES, lowCores.tier)
            assertEquals("cores=$cores", 1, lowCores.snapshot.maxAllowedThreads)
            assertFalse(lowCores.snapshot.supportsParallelDualModel)
            assertEquals(listOf(DeviceConfigIssueCode.LOW_CPU_CORES_SERIAL_ONLY), lowCores.issues.map { it.code })
        }

        for (cores in 4..7) {
            val recCores = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = cores))
            assertEquals("cores=$cores", DeviceConfigTier.RECOMMENDED, recCores.tier)
            assertEquals("cores=$cores", (cores * 50) / 100, recCores.snapshot.maxAllowedThreads)
            assertTrue(recCores.snapshot.supportsParallelDualModel)
            assertTrue(recCores.issues.isEmpty())
        }

        val eightCores = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 8))
        assertEquals(DeviceConfigTier.OPTIMAL, eightCores.tier)
        assertEquals(4, eightCores.snapshot.maxAllowedThreads)
    }

    @Test
    fun `cpu frequency boundaries enforce blocking, warning, high-IPC OPTIMAL, and SELinux anti-false-positive`() {
        // < 1600 MHz -> BLOCKING UNUSABLE
        for (freq in listOf(1, 1_200, 1_599)) {
            val crit = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(maxCoreFreqMhz = freq))
            assertEquals("freq=$freq", DeviceConfigTier.UNUSABLE, crit.tier)
            assertEquals("freq=$freq", listOf(DeviceConfigIssueCode.CRITICALLY_LOW_CPU_FREQ), crit.issues.map { it.code })
            assertTrue(crit.requiresPreStartWarning)
        }

        // 1600..2199 MHz -> WARNING MAY_HAVE_ISSUES
        for (freq in listOf(1_600, 1_950, 2_199)) {
            val low = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(maxCoreFreqMhz = freq))
            assertEquals("freq=$freq", DeviceConfigTier.MAY_HAVE_ISSUES, low.tier)
            assertEquals("freq=$freq", listOf(DeviceConfigIssueCode.LOW_CPU_FREQ), low.issues.map { it.code })
            assertTrue(low.requiresPreStartWarning)
        }

        // 8 核 2200..2799 MHz -> RECOMMENDED（阻止 8 核全小核混进 OPTIMAL）
        for (freq in listOf(2_200, 2_400, 2_799)) {
            val rec = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 8, maxCoreFreqMhz = freq))
            assertEquals("freq=$freq", DeviceConfigTier.RECOMMENDED, rec.tier)
            assertTrue(rec.issues.isEmpty())
            assertFalse(rec.requiresPreStartWarning)
        }

        // 8 核 >= 2800 MHz -> OPTIMAL
        val opt8 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 8, maxCoreFreqMhz = 2_800))
        assertEquals(DeviceConfigTier.OPTIMAL, opt8.tier)
        assertTrue(opt8.issues.isEmpty())

        // 麒麟 9010/9020 等 12 线程低频高 IPC 旗舰: >= 12 核且 >= 2300 MHz -> OPTIMAL
        val kirin9010 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 12, maxCoreFreqMhz = 2_300))
        assertEquals(DeviceConfigTier.OPTIMAL, kirin9010.tier)
        assertTrue(kirin9010.issues.isEmpty())

        val kirinBelowCutoff = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 12, maxCoreFreqMhz = 2_299))
        assertEquals(DeviceConfigTier.RECOMMENDED, kirinBelowCutoff.tier)
        assertTrue(kirinBelowCutoff.issues.isEmpty())

        val tenCores2300 = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(realCpuCores = 10, maxCoreFreqMhz = 2_300))
        assertEquals(DeviceConfigTier.RECOMMENDED, tenCores2300.tier)
        assertTrue(tenCores2300.issues.isEmpty())

        // 防误杀红线：SELinux 限制读不到主频（<= 0）绝不触发 UNUSABLE 或 MAY_HAVE_ISSUES，仅封顶 RECOMMENDED
        for (restricted in listOf(-1, 0)) {
            val capped = DeviceConfigEvaluator.evaluate(
                optimalBaseline().copy(
                    maxCoreFreqMhz = restricted,
                    avgCoreFreqMhz = -1,
                    highPerfCoreCount = 0,
                    readableFreqCoreCount = 0,
                    cpuFreqClusterSummary = "",
                ),
            )
            assertEquals("restricted=$restricted", DeviceConfigTier.RECOMMENDED, capped.tier)
            assertTrue("restricted=$restricted should have zero issues", capped.issues.isEmpty())
            assertFalse(capped.requiresPreStartWarning)
            assertFalse(capped.snapshot.hasReadableCpuFreq)
        }
    }

    @Test
    fun `total RAM boundaries align with Petit Planet official specs and Android kernel carveout`() {
        // <= 4 GB 标称（实测 < 4608 MiB，低于游戏官方 6 GB 最低线）-> UNUSABLE
        for (ramMb in listOf(0L, 3_700L, 4_607L)) {
            val lowUnusable = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(totalRamMb = ramMb))
            assertEquals("ramMb=$ramMb", DeviceConfigTier.UNUSABLE, lowUnusable.tier)
            assertEquals("ramMb=$ramMb", listOf(DeviceConfigIssueCode.CRITICALLY_LOW_TOTAL_RAM), lowUnusable.issues.map { it.code })
        }

        // 6 GB 标称（实测 4608..6655 MiB，仅达游戏官方最低线易杀后台）-> MAY_HAVE_ISSUES
        for (ramMb in listOf(4_608L, 5_600L, 6_655L)) {
            val tight = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(totalRamMb = ramMb))
            assertEquals("ramMb=$ramMb", DeviceConfigTier.MAY_HAVE_ISSUES, tight.tier)
            assertEquals("ramMb=$ramMb", listOf(DeviceConfigIssueCode.TIGHT_TOTAL_RAM), tight.issues.map { it.code })
        }

        // 8 GB 标称（实测 6656..9215 MiB，达官方推荐线稳跑基准）-> RECOMMENDED
        for (ramMb in listOf(6_656L, 7_400L, 9_215L)) {
            val rec = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(totalRamMb = ramMb))
            assertEquals("ramMb=$ramMb", DeviceConfigTier.RECOMMENDED, rec.tier)
            assertTrue(rec.issues.isEmpty())
        }

        // 12 GB+ 标称（>= 9216 MiB）-> OPTIMAL
        val opt = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(totalRamMb = 9_216L))
        assertEquals(DeviceConfigTier.OPTIMAL, opt.tier)
    }

    @Test
    fun `available RAM and systemLowMemory downgrade appropriately`() {
        val lowAvail = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(availRamMb = 1_023L))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, lowAvail.tier)
        assertEquals(listOf(DeviceConfigIssueCode.LOW_AVAILABLE_RAM), lowAvail.issues.map { it.code })

        val lowFlag = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(availRamMb = 4_096L, systemLowMemory = true))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, lowFlag.tier)
        assertEquals(listOf(DeviceConfigIssueCode.LOW_AVAILABLE_RAM), lowFlag.issues.map { it.code })

        val midAvail = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(availRamMb = 1_024L))
        assertEquals(DeviceConfigTier.RECOMMENDED, midAvail.tier)
        assertTrue(midAvail.issues.isEmpty())

        val midAvailUpper = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(availRamMb = 2_559L))
        assertEquals(DeviceConfigTier.RECOMMENDED, midAvailUpper.tier)

        val optAvail = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(availRamMb = 2_560L))
        assertEquals(DeviceConfigTier.OPTIMAL, optAvail.tier)
    }

    @Test
    fun `storage boundaries classify 511 UNUSABLE, 512-2047 MAY_HAVE_ISSUES, 2048-6143 RECOMMENDED, 6144 OPTIMAL`() {
        val crit = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = 511L))
        assertEquals(DeviceConfigTier.UNUSABLE, crit.tier)
        assertEquals(listOf(DeviceConfigIssueCode.CRITICALLY_LOW_STORAGE), crit.issues.map { it.code })

        val lowMin = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = 512L))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, lowMin.tier)
        assertEquals(listOf(DeviceConfigIssueCode.LOW_STORAGE_HEADROOM), lowMin.issues.map { it.code })

        val lowMax = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = 2_047L))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, lowMax.tier)

        val recMin = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = 2_048L))
        assertEquals(DeviceConfigTier.RECOMMENDED, recMin.tier)
        assertTrue(recMin.issues.isEmpty())

        val recMax = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = 6_143L))
        assertEquals(DeviceConfigTier.RECOMMENDED, recMax.tier)

        val opt = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = 6_144L))
        assertEquals(DeviceConfigTier.OPTIMAL, opt.tier)
    }

    @Test
    fun `negative hardware probe values degrade conservatively to MAY_HAVE_ISSUES without misclassifying UNUSABLE`() {
        val unknownRam = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(totalRamMb = -1L))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, unknownRam.tier)
        assertEquals(listOf(DeviceConfigIssueCode.HARDWARE_PROBE_INCOMPLETE), unknownRam.issues.map { it.code })

        val unknownAvail = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(availRamMb = -1L))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, unknownAvail.tier)
        assertEquals(listOf(DeviceConfigIssueCode.HARDWARE_PROBE_INCOMPLETE), unknownAvail.issues.map { it.code })

        val unknownStorage = DeviceConfigEvaluator.evaluate(optimalBaseline().copy(freeStorageMb = -1L))
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, unknownStorage.tier)
        assertEquals(listOf(DeviceConfigIssueCode.HARDWARE_PROBE_INCOMPLETE), unknownStorage.issues.map { it.code })
    }

    @Test
    fun `backend matrix distinguishes accessibility, unavailable privileged, and available-ungranted privileged`() {
        val a11y = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(
                configuredBackend = RemoteBackend.ACCESSIBILITY,
                backendAvailable = true,
                backendGranted = true,
                effectiveRunMode = RunMode.FOREGROUND,
            ),
        )
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, a11y.tier)
        assertEquals(listOf(DeviceConfigIssueCode.ACCESSIBILITY_BACKEND_DEGRADED), a11y.issues.map { it.code })

        val noShizuku = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(
                configuredBackend = RemoteBackend.SHIZUKU,
                backendAvailable = false,
                backendGranted = false,
            ),
        )
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, noShizuku.tier)
        assertEquals(listOf(DeviceConfigIssueCode.PRIVILEGED_BACKEND_UNAVAILABLE), noShizuku.issues.map { it.code })

        val shizukuPendingAuth = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(
                configuredBackend = RemoteBackend.SHIZUKU,
                backendAvailable = true,
                backendGranted = false,
                serviceConnected = false,
            ),
        )
        assertEquals(DeviceConfigTier.OPTIMAL, shizukuPendingAuth.tier)
        assertTrue(shizukuPendingAuth.issues.isEmpty())
    }

    @Test
    fun `resource pack and vision model states classify failed, initializing, and missing models`() {
        val failed = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(piInstallFailed = true, installedModelsCount = 0),
        )
        assertEquals(DeviceConfigTier.UNUSABLE, failed.tier)
        assertEquals(listOf(DeviceConfigIssueCode.RESOURCE_PACK_FAILED), failed.issues.map { it.code })

        val initializing = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(piInitializing = true, installedModelsCount = 0),
        )
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, initializing.tier)
        assertEquals(listOf(DeviceConfigIssueCode.RESOURCE_PACK_INITIALIZING), initializing.issues.map { it.code })

        val missingModels = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(totalManagedModels = 7, installedModelsCount = 5),
        )
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, missingModels.tier)
        assertEquals(listOf(DeviceConfigIssueCode.VISION_MODELS_MISSING), missingModels.issues.map { it.code })
    }

    @Test
    fun `mixed blocking and warning issues keep UNUSABLE tier and sort blocking before warning`() {
        val report = DeviceConfigEvaluator.evaluate(
            optimalBaseline().copy(
                apiLevel = 27,
                supportedAbis = listOf("armeabi-v7a"),
                maxCoreFreqMhz = 1_400,
                totalRamMb = 5_600L,
                availRamMb = 768L,
                configuredBackend = RemoteBackend.ACCESSIBILITY,
                totalManagedModels = 3,
                installedModelsCount = 1,
            ),
        )
        assertEquals(DeviceConfigTier.UNUSABLE, report.tier)
        assertTrue(report.requiresPreStartWarning)
        assertEquals(
            listOf(
                DeviceConfigIssueCode.API_BELOW_MIN,
                DeviceConfigIssueCode.UNSUPPORTED_32BIT_ABI,
                DeviceConfigIssueCode.CRITICALLY_LOW_CPU_FREQ,
            ),
            report.blockingIssues.map { it.code },
        )
        assertEquals(
            listOf(
                DeviceConfigIssueCode.TIGHT_TOTAL_RAM,
                DeviceConfigIssueCode.LOW_AVAILABLE_RAM,
                DeviceConfigIssueCode.ACCESSIBILITY_BACKEND_DEGRADED,
                DeviceConfigIssueCode.VISION_MODELS_MISSING,
            ),
            report.warningIssues.map { it.code },
        )
        // 所有 BLOCKING 必须严格排在 WARNING 之前
        val firstWarningIdx = report.issues.indexOfFirst { it.severity == DeviceConfigIssueSeverity.WARNING }
        val lastBlockingIdx = report.issues.indexOfLast { it.severity == DeviceConfigIssueSeverity.BLOCKING }
        assertTrue(lastBlockingIdx >= 0 && firstWarningIdx > lastBlockingIdx)
    }

    @Test
    fun `OPTIMAL_DEFAULT probe evaluates to OPTIMAL with zero issues`() = runBlocking {
        val report = DeviceConfigProbe.OPTIMAL_DEFAULT.inspect()
        assertEquals(DeviceConfigTier.OPTIMAL, report.tier)
        assertTrue(report.issues.isEmpty())
        assertFalse(report.requiresPreStartWarning)
    }
}
