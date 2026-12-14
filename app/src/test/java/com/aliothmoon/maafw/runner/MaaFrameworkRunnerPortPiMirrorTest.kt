package com.aliothmoon.maafw.runner

import android.os.RemoteException
import com.aliothmoon.maafw.ITextInputSink
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.remote.internal.PathDiagnosis
import com.aliothmoon.maafw.remote.internal.PiMirror
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.atomic.AtomicInteger

@OptIn(ExperimentalCoroutinesApi::class)
class MaaFrameworkRunnerPortPiMirrorTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dispatcher = StandardTestDispatcher()
    private val textInputSink = mockk<ITextInputSink>()

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns dispatcher
        every { MaaDispatchers.Default } returns dispatcher
        mockkObject(AppPaths)
        val root = temp.newFolder("external")
        every { AppPaths.ROOT } returns root
        every { AppPaths.LOG_DIR } returns File(root, "log").apply { mkdirs() }
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        unmockkObject(AppPaths)
    }

    private fun createLocalPiRoot(withOverridesResource: Boolean = false): File {
        val piRoot = temp.newFolder("pi")
        File(piRoot, "interface.json").writeText("""{"name":"demo","version":"1"}""")
        File(piRoot, "base/pipeline/start.json").apply {
            parentFile!!.mkdirs()
            writeText("{}")
        }
        if (withOverridesResource) {
            File(piRoot, "overrides/resource/pipeline/custom.json").apply {
                parentFile!!.mkdirs()
                writeText("{}")
            }
            File(piRoot, "overrides/blueprints/pack.json").apply {
                parentFile!!.mkdirs()
                writeText("{}")
            }
        }
        return piRoot
    }

    private fun planWithAgent(localPiRoot: File): RunPlan = RunPlan(
        projectName = "demo",
        projectVersion = "1",
        controller = ControllerDefinition(attachResourcePaths = listOf("resource_adb")),
        resource = ResourceDefinition("官服", listOf("./base")),
        runConfigurationId = RunConfigurationId("c1"),
        tasks = listOf(RuntimeTask("启动游戏", "Start", emptyList())),
        agents = listOf(AgentDefinition(childExec = "agent", childArgs = emptyList())),
        // 模拟调用方在 plan.piEnv 中预填了主应用外部目录 PI_USER_DATA_DIR，镜像模式必须将其覆写
        piEnv = mapOf(
            "PI_CLIENT_NAME" to "MaaFwApp",
            PiAgentEnv.USER_DATA_DIR_KEY to localPiRoot.absolutePath,
        ),
    )

    private fun remoteEaccesReportJson(): String = PathDiagnosis.SetupDiagnosisReport(
        setupAttemptSeq = 1L,
        side = "remote",
        outcome = "FAILED",
        errorCode = PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE,
        piReady = false,
        entryReadable = false,
        logDirWritable = false,
        piDebugDirWritable = false,
        logDirDegraded = false,
        identity = PathDiagnosis.ProcessIdentity(uidRole = "shell", gidRole = "shell", userSpace = "primary", processSide = "remote"),
        piRootProbe = PathDiagnosis.PathProbeResult(
            targetRole = "pi_root",
            pathCategory = "external_app_data",
            statOk = false,
            errno = 13,
            errnoName = "EACCES",
            mountFsType = "sdcardfs",
        ),
    ).toJson()

    private fun remoteMirrorReadyReportJson(): String = PathDiagnosis.SetupDiagnosisReport(
        setupAttemptSeq = 2L,
        side = "remote",
        outcome = "SUCCEEDED",
        piReady = true,
        entryReadable = true,
        logDirWritable = true,
        piDebugDirWritable = true,
        logDirDegraded = false,
        identity = PathDiagnosis.ProcessIdentity(uidRole = "shell", gidRole = "shell", userSpace = "primary", processSide = "remote"),
        piRootProbe = PathDiagnosis.PathProbeResult(
            targetRole = "pi_root",
            pathCategory = "tmp",
            targetExists = true,
            isDirectory = true,
            statOk = true,
            readable = true,
        ),
    ).toJson()

    private fun createRunner(
        scope: TestScope,
        localPiRoot: File,
        service: FakePrivilegedService,
        mode: RunMode = RunMode.BACKGROUND,
        preset: ResolutionPreset = ResolutionPresets.builtIn.first(),
        foregroundDisplayDpi: Int = 0,
        foregroundDisplayShortSide: Int? = null,
        syncer: PiMirrorSyncer,
    ): MaaFrameworkRunnerPort {
        val installer = mockk<PiInstaller>()
        every { installer.installedDir() } returns localPiRoot
        return MaaFrameworkRunnerPort(
            installer = installer,
            apkPath = "/apk",
            nativeLibraryDir = "/lib",
            runMode = { mode },
            resolutionPreset = { preset },
            debugMode = { false },
            saveOnError = { true },
            scope = scope.backgroundScope,
            servicePort = FakePrivilegedServicePort(service),
            textInputSink = { textInputSink },
            foregroundDisplayDpi = { foregroundDisplayDpi },
            foregroundDisplayShortSide = { foregroundDisplayShortSide },
            backendProvider = { RemoteBackend.SHIZUKU },
            piMirrorSyncer = syncer,
        ).apply {
            bindRunnerCallback = { _, _ -> }
        }
    }

    @Test
    fun hotPathSuccessSkipsMirrorCompletelyZeroCopy() = runTest(dispatcher) {
        val localPiRoot = createLocalPiRoot(withOverridesResource = true)
        val syncCount = AtomicInteger(0)
        val service = FakePrivilegedService().apply {
            setupResult = true
        }
        val runner = createRunner(this, localPiRoot, service) { _, _ ->
            syncCount.incrementAndGet()
            error("hot path must never trigger PI mirror")
        }

        val result = runner.start(planWithAgent(localPiRoot), "exec-hot")
        advanceUntilIdle()

        assertEquals(RunnerCommandResult.Accepted, result)
        assertEquals(0, syncCount.get())
        assertEquals(1, service.setupCalls.size)
        assertEquals(localPiRoot.absolutePath, service.setupCalls.single().first)

        val payload = runPlanWireJson.decodeFromString(RunPlanPayload.serializer(), service.lastRunPlanJson!!)
        assertEquals(
            listOf(
                File(localPiRoot, "./base").absolutePath,
                File(localPiRoot, "resource_adb").absolutePath,
                File(localPiRoot, "overrides/resource").absolutePath,
            ),
            payload.resourcePaths,
        )
        assertEquals(localPiRoot.absolutePath, payload.piEnv[PiAgentEnv.USER_DATA_DIR_KEY])
        assertEquals(File(localPiRoot, "overrides").absolutePath, payload.piEnv[PetitAgentEnv.KEY_OVERRIDES_DIR])
    }

    @Test
    fun remoteOnlyPiUnavailableTriggersMirrorRetriesSetupAndRemapsAllPaths() = runTest(dispatcher) {
        val localPiRoot = createLocalPiRoot(withOverridesResource = true)
        // 模拟特权侧 /data/local/tmp 路径：主应用侧并不需要它真实可读，仍应完整重映射 overrides 层
        val mirroredRoot = File(temp.root, "simulated_tmp/maafw-pi/pkg/pi")
        val syncCount = AtomicInteger(0)

        val service = FakePrivilegedService().apply {
            setupHandler = { piPath, _, _ ->
                if (piPath == localPiRoot.absolutePath) {
                    lastSetupDiagnosisJson = remoteEaccesReportJson()
                    false
                } else if (piPath == mirroredRoot.absolutePath) {
                    lastSetupDiagnosisJson = remoteMirrorReadyReportJson()
                    true
                } else {
                    false
                }
            }
        }
        val runner = createRunner(this, localPiRoot, service) { _, _ ->
            syncCount.incrementAndGet()
            PiMirrorSyncResult.Success(
                effectivePiRoot = mirroredRoot,
                reused = false,
                fingerprint = "v1:testfp",
            )
        }

        val result = runner.start(planWithAgent(localPiRoot), "exec-mirror")
        advanceUntilIdle()

        assertEquals(RunnerCommandResult.Accepted, result)
        assertEquals(1, syncCount.get())
        assertEquals(
            listOf(localPiRoot.absolutePath, mirroredRoot.absolutePath),
            service.setupCalls.map { it.first },
        )

        val payload = runPlanWireJson.decodeFromString(RunPlanPayload.serializer(), service.lastRunPlanJson!!)
        // 全部资源路径（含 overrides/resource）必须指向 mirroredRoot，绝不残留 localPiRoot
        assertEquals(
            listOf(
                File(mirroredRoot, "./base").absolutePath,
                File(mirroredRoot, "resource_adb").absolutePath,
                File(mirroredRoot, "overrides/resource").absolutePath,
            ),
            payload.resourcePaths,
        )
        assertTrue(
            "镜像模式下 resourcePaths 不得残留外部 localPiRoot",
            payload.resourcePaths.none { it.startsWith(localPiRoot.absolutePath) },
        )
        // PI_USER_DATA_DIR 与 PETIT_OVERRIDES_DIR 均强制重映射到 mirroredRoot
        assertEquals(mirroredRoot.absolutePath, payload.piEnv[PiAgentEnv.USER_DATA_DIR_KEY])
        assertEquals(File(mirroredRoot, "overrides").absolutePath, payload.piEnv[PetitAgentEnv.KEY_OVERRIDES_DIR])
        assertEquals("MaaFwApp", payload.piEnv["PI_CLIENT_NAME"])
    }

    @Test
    fun localMissingPiRootNeverTriggersMirrorFallback() = runTest(dispatcher) {
        val missingLocalPiRoot = File(temp.root, "missing_pi")
        val syncCount = AtomicInteger(0)
        val service = FakePrivilegedService().apply {
            setupResult = false
            lastSetupDiagnosisJson = remoteEaccesReportJson()
        }
        val runner = createRunner(this, missingLocalPiRoot, service) { _, _ ->
            syncCount.incrementAndGet()
            error("must not trigger mirror when local PI root is missing")
        }

        val rejected = runner.start(planWithAgent(missingLocalPiRoot), "exec-missing") as RunnerCommandResult.Rejected
        advanceUntilIdle()

        assertTrue(rejected.reason.isResource(R.string.msg_reject_setup_failed))
        assertEquals(0, syncCount.get())
        assertEquals(1, service.setupCalls.size)
        assertNull(service.lastRunPlanJson)
    }

    @Test
    fun legacyRemoteWithoutDiagnosisNeverTriggersMirrorFallback() = runTest(dispatcher) {
        val localPiRoot = createLocalPiRoot()
        val syncCount = AtomicInteger(0)
        val service = FakePrivilegedService().apply {
            setupResult = false
            // 空串模拟旧版未实现 getLastSetupDiagnosis 的特权进程 -> LEGACY_REMOTE_UNKNOWN
            lastSetupDiagnosisJson = ""
        }
        val runner = createRunner(this, localPiRoot, service) { _, _ ->
            syncCount.incrementAndGet()
            error("must not trigger mirror on LEGACY_REMOTE_UNKNOWN")
        }

        val rejected = runner.start(planWithAgent(localPiRoot), "exec-legacy") as RunnerCommandResult.Rejected
        advanceUntilIdle()

        assertTrue(rejected.reason.isResource(R.string.msg_reject_setup_failed))
        assertEquals(0, syncCount.get())
        assertEquals(1, service.setupCalls.size)
    }

    @Test
    fun binderPiMirrorSyncerReusesMatchedFingerprintAndDegradesSafelyOnLegacyRemoteErrors() {
        val localPiRoot = createLocalPiRoot()
        val expectedFp = PiMirror.computeFingerprint(localPiRoot)

        // 1. 远端指纹命中：0 拷贝直接复用，不触发 stagePiFromPipe
        val matchedService = FakePrivilegedService().apply {
            stagedPiMatchHandler = { fp ->
                if (fp == expectedFp) "/data/local/tmp/maafw-pi/pkg/pi" else ""
            }
        }
        val reuseResult = BinderPiMirrorSyncer.sync(localPiRoot, matchedService)
        assertTrue(reuseResult is PiMirrorSyncResult.Success)
        reuseResult as PiMirrorSyncResult.Success
        assertTrue(reuseResult.reused)
        assertEquals("/data/local/tmp/maafw-pi/pkg/pi", reuseResult.effectivePiRoot.invariantSeparatorsPath)
        assertTrue(matchedService.stagePiFromPipeCalls.isEmpty())

        // 2. 旧版特权进程抛出 AbstractMethodError / SecurityException / RemoteException 均安全降级
        val errors: List<Pair<Throwable, String>> = listOf(
            AbstractMethodError("old remote") to "legacy_remote_unsupported",
            SecurityException("denied") to "remote_security_denied",
            RemoteException("dead") to "remote_exception",
        )
        for ((err, expectedReason) in errors) {
            val failingService = FakePrivilegedService().apply {
                stagedPiMatchHandler = { throw err }
            }
            val result = BinderPiMirrorSyncer.sync(localPiRoot, failingService)
            assertTrue("Expected Failed for ${err.javaClass.simpleName}", result is PiMirrorSyncResult.Failed)
            assertEquals(expectedReason, (result as PiMirrorSyncResult.Failed).reason)
        }
    }

    @Test
    fun runnerInjectsActualVirtualDisplayDpiAndForegroundDisplayDpiIntoPiEnv() = runTest(dispatcher) {
        val localPiRoot = createLocalPiRoot()
        val preset1080 = ResolutionPresets.builtIn.first { it.label == "1080P" }

        // 1. 后台虚拟屏优先使用建屏确认的 actualDpi / min(actualWidth, actualHeight)（其次 width/height、requested，再兜底 preset）
        val bgService = FakePrivilegedService().apply {
            setupResult = true
            virtualDisplayInfoJson = """{"displayId":2,"width":1920,"height":1080,"actualWidth":1920,"actualHeight":1080,"dpi":280,"actualDpi":280,"displayGeneration":9}"""
        }
        val bgRunner = createRunner(
            scope = this,
            localPiRoot = localPiRoot,
            service = bgService,
            syncer = { _, _ -> error("must not mirror") },
            mode = RunMode.BACKGROUND,
            preset = preset1080,
            foregroundDisplayDpi = 480,
            foregroundDisplayShortSide = 1264,
        )
        assertEquals(RunnerCommandResult.Accepted, bgRunner.start(planWithAgent(localPiRoot), "exec-dpi-bg"))
        advanceUntilIdle()
        val bgPayload = runPlanWireJson.decodeFromString(RunPlanPayload.serializer(), bgService.lastRunPlanJson!!)
        assertEquals("280", bgPayload.piEnv[PetitAgentEnv.KEY_DISPLAY_DPI])
        assertEquals("1080", bgPayload.piEnv[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])

        // 1b. 虚拟屏短边解析优先级：actualWidth/Height > width/height > requestedWidth/Height > preset 回退
        assertEquals(
            1080,
            bgRunner.parseVirtualDisplayShortSide(
                """{"actualWidth":1080,"actualHeight":1920,"width":1280,"height":720}""",
                1280,
                720,
            ),
        )
        assertEquals(
            1080,
            bgRunner.parseVirtualDisplayShortSide(
                """{"actualWidth":0,"actualHeight":0,"width":1920,"height":1080}""",
                1280,
                720,
            ),
        )
        assertEquals(
            1080,
            bgRunner.parseVirtualDisplayShortSide(
                """{"requestedWidth":1920,"requestedHeight":1080}""",
                1280,
                720,
            ),
        )
        assertEquals(1080, bgRunner.parseVirtualDisplayShortSide(null, 1920, 1080))

        // 2. 前台主屏模式透传主屏真实 foregroundDisplayDpi 与 foregroundDisplayShortSide
        val fgService = FakePrivilegedService().apply {
            setupResult = true
        }
        val fgRunner = createRunner(
            scope = this,
            localPiRoot = localPiRoot,
            service = fgService,
            syncer = { _, _ -> error("must not mirror") },
            mode = RunMode.FOREGROUND,
            preset = preset1080,
            foregroundDisplayDpi = 450,
            foregroundDisplayShortSide = 1264,
        )
        assertEquals(RunnerCommandResult.Accepted, fgRunner.start(planWithAgent(localPiRoot), "exec-dpi-fg"))
        advanceUntilIdle()
        val fgPayload = runPlanWireJson.decodeFromString(RunPlanPayload.serializer(), fgService.lastRunPlanJson!!)
        assertEquals("450", fgPayload.piEnv[PetitAgentEnv.KEY_DISPLAY_DPI])
        assertEquals("1264", fgPayload.piEnv[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])
    }
}
