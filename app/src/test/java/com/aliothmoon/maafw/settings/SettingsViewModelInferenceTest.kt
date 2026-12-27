package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.SystemApkInstaller
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ProjectMetadata
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.CpuInferenceBounds
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.MobileExpRuntimeKind
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.ModelVariantScanner
import com.aliothmoon.maafw.update.AndroidAbi
import com.aliothmoon.maafw.update.CdkVerification
import com.aliothmoon.maafw.update.OkHttpUpdateDownloader
import com.aliothmoon.maafw.update.UpdateCheckResult
import com.aliothmoon.maafw.update.UpdateService
import com.aliothmoon.maafw.update.UpdateSource
import io.mockk.coEvery
import io.mockk.mockk
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

@OptIn(ExperimentalCoroutinesApi::class)
class SettingsViewModelInferenceTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dispatcher = UnconfinedTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(dispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    private fun writeModel(file: File) {
        file.parentFile?.mkdirs()
        file.writeBytes(ByteArray(32) { idx -> (idx + 1).toByte() })
    }

    private fun projectDef() = ProjectDefinition(
        name = "PetitMeow",
        version = "1.0.0",
        controllers = listOf(ControllerDefinition()),
        resources = emptyList(),
        tasks = emptyList(),
        groups = emptyList(),
        options = emptyMap(),
        templates = emptyList(),
        metadata = ProjectMetadata(githubRepository = "huanxin886/PetitMeow"),
    )

    private fun buildVm(
        piRoot: File,
        realCores: Int,
        settings: FakeAppSettingsGateway = FakeAppSettingsGateway(),
        projectRepository: FakeProjectRepository = FakeProjectRepository(
            ProjectState.Ready(projectDef(), emptyList()),
        ),
        locked: () -> Boolean = { false },
        isArm64: () -> Boolean = { true },
    ): SettingsViewModel {
        val cap = CpuTopologyProbe.maxAllowedThreads(realCores)
        settings.maxAllowedInferenceThreads = cap
        return SettingsViewModel(
            permissionGateway = FakePermissionGateway(),
            appSettings = settings,
            projectRepository = projectRepository,
            updateService = mockk {
                coEvery { verifyCdk(any()) } returns CdkVerification.Unverified
                coEvery { check(any()) } returns UpdateCheckResult.UpToDate(UpdateSource.GITHUB, "1.0.0")
            },
            updateDownloader = mockk<OkHttpUpdateDownloader>(relaxed = true),
            apkInstaller = mockk<SystemApkInstaller>(relaxed = true),
            currentVersion = "1.0.0",
            abi = AndroidAbi.ARM64,
            buildMirrorchyanRid = "",
            cpuBoundsProvider = { CpuInferenceBounds(realCores = realCores, maxAllowedThreads = cap) },
            modelVariantsScanner = { ModelVariantScanner.scanAll(piRoot) },
            isConfigurationLocked = locked,
            ioDispatcher = dispatcher,
            isArm64Device = isArm64,
        )
    }

    @Test
    fun `single precision pack hides switch controls and rejects nonexistent precision writes`() = runTest {
        val piRoot = temp.newFolder("pi_single")
        writeModel(File(piRoot, "resource/model/coastal/coastal_seg.onnx"))
        writeModel(File(piRoot, "resource/model/coastal/reticle_cls.onnx"))
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))

        val settings = FakeAppSettingsGateway()
        val vm = buildVm(piRoot = piRoot, realCores = 8, settings = settings)
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        val inf = vm.uiState.value.inferenceSettings
        assertTrue(inf.scanned)
        assertEquals(8, inf.realCpuCores)
        assertEquals(4, inf.maxAllowedThreads)
        assertTrue(inf.supportsParallelDualModel)

        assertEquals(11, inf.models.size)
        val fish = inf.models.first { it.modelId == AiModelIds.FISH_DET }
        assertTrue(fish.isInstalled)
        assertFalse("Single-precision model must not expose switch", fish.isSwitchable)
        assertEquals(ModelPrecision.FP32, fish.effectivePrecision)
        assertTrue(inf.models.all { it.shouldDisplay })

        // 强行请求切换到包里不存在的 INT8 必须被拦截
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.FISH_DET, ModelPrecision.INT8))
        advanceUntilIdle()
        assertEquals(ModelPrecision.AUTO, settings.aiPrecisionFishDet.value)

        collectJob.cancel()
    }

    @Test
    fun `two-core device locks single-thread serial protection and clamps writes`() = runTest {
        val piRoot = temp.newFolder("pi_two_core")
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))

        val settings = FakeAppSettingsGateway()
        val vm = buildVm(piRoot = piRoot, realCores = 2, settings = settings)
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        val inf = vm.uiState.value.inferenceSettings
        assertTrue(inf.scanned)
        assertEquals(2, inf.realCpuCores)
        assertEquals(1, inf.maxAllowedThreads)
        assertFalse(inf.supportsParallelDualModel)

        vm.onIntent(SettingsIntent.SetInferenceThreads(4))
        advanceUntilIdle()
        assertEquals(1, settings.aiInferenceThreads.value)
        assertEquals(1, vm.uiState.value.inferenceSettings.effectiveThreads)

        collectJob.cancel()
    }

    @Test
    fun `locked runtime state blocks thread and precision writes`() = runTest {
        val piRoot = temp.newFolder("pi_locked")
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))
        writeModel(File(piRoot, "overrides/model/detect/fishing/fish_det_int8_qdq_balanced.onnx"))

        var isRunning = true
        val settings = FakeAppSettingsGateway()
        val vm = buildVm(piRoot = piRoot, realCores = 16, settings = settings, locked = { isRunning })
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        assertEquals(8, vm.uiState.value.inferenceSettings.maxAllowedThreads)
        assertTrue(vm.uiState.value.inferenceSettings.supportsParallelDualModel)
        assertTrue(vm.uiState.value.inferenceSettings.models.first { it.modelId == AiModelIds.FISH_DET }.isSwitchable)

        // 运行中锁定态拦截所有写操作
        vm.onIntent(SettingsIntent.SetInferenceThreads(2))
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.FISH_DET, ModelPrecision.INT8))
        advanceUntilIdle()
        assertEquals(0, settings.aiInferenceThreads.value)
        assertEquals(ModelPrecision.AUTO, settings.aiPrecisionFishDet.value)

        // 停止运行解除锁定后恢复写入，且严格按 16 核上限 8 钳位
        isRunning = false
        vm.onIntent(SettingsIntent.SetInferenceThreads(99))
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.FISH_DET, ModelPrecision.INT8))
        advanceUntilIdle()
        assertEquals(8, settings.aiInferenceThreads.value)
        assertEquals(ModelPrecision.INT8, settings.aiPrecisionFishDet.value)
        assertEquals(
            ModelPrecision.INT8,
            vm.uiState.value.inferenceSettings.models.first { it.modelId == AiModelIds.FISH_DET }.effectivePrecision,
        )

        // Intent 层显式传 configurationLocked=true 同样拦截
        vm.onIntent(SettingsIntent.SetInferenceThreads(1, configurationLocked = true))
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.FISH_DET, ModelPrecision.FP32, configurationLocked = true))
        advanceUntilIdle()
        assertEquals(8, settings.aiInferenceThreads.value)
        assertEquals(ModelPrecision.INT8, settings.aiPrecisionFishDet.value)

        collectJob.cancel()
    }

    @Test
    fun `resource pack reload rescans model variants and gracefully falls back missing precision`() = runTest {
        val piRoot = temp.newFolder("pi_rescan")
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))
        val overrideInt8 = File(piRoot, "overrides/model/detect/fishing/fish_det_int8_qdq_balanced.onnx")
        writeModel(overrideInt8)

        val settings = FakeAppSettingsGateway()
        val repo = FakeProjectRepository(ProjectState.Ready(projectDef(), emptyList()))
        val vm = buildVm(piRoot = piRoot, realCores = 12, settings = settings, projectRepository = repo)
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.FISH_DET, ModelPrecision.INT8))
        advanceUntilIdle()
        val before = vm.uiState.value.inferenceSettings.models.first { it.modelId == AiModelIds.FISH_DET }
        assertTrue(before.isSwitchable)
        assertEquals(ModelPrecision.INT8, before.effectivePrecision)
        assertFalse(before.fallbackNotice)

        // 模拟资源包重装/切换或删除 overrides 中的 INT8 变体，随后 ProjectRepository 重载就绪
        assertTrue(overrideInt8.delete())
        repo.emit(ProjectState.Loading)
        repo.emit(ProjectState.Ready(projectDef(), emptyList()))
        advanceUntilIdle()

        val after = vm.uiState.value.inferenceSettings.models.first { it.modelId == AiModelIds.FISH_DET }
        assertFalse(after.isSwitchable)
        assertEquals(listOf(ModelPrecision.FP32), after.availablePrecisions)
        assertEquals(ModelPrecision.FP32, after.effectivePrecision)
        assertTrue("Missing previously selected precision should surface fallback notice", after.fallbackNotice)

        collectJob.cancel()
    }

    @Test
    fun `all 8 disk models with fp32 and int8 variants expose switches while built-in reticle_cls stays ready without disk onnx`() = runTest {
        val piRoot = temp.newFolder("pi_all_8_vm")
        val pairs = listOf(
            "resource/model/coastal/coastal_seg",
            "resource/model/detect/fishing/fish_det",
            "resource/model/inland/inland_seg",
            "resource/model/coastal/beach_seg",
            "resource/model/detect/beachcombing/beachcombing_det",
            "resource/model/detect/beachcombing/beachcombing_det_crop",
            "resource/model/tree/chop_tile_seg",
            "resource/model/tree/chop_viewgen_seg",
        )
        for (base in pairs) {
            writeModel(File(piRoot, "$base.onnx"))
            writeModel(File(piRoot, "${base}_int8.onnx"))
        }

        val settings = FakeAppSettingsGateway()
        val vm = buildVm(piRoot = piRoot, realCores = 8, settings = settings)
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        val initial = vm.uiState.value.inferenceSettings.models
        assertEquals(11, initial.size)
        val classic = initial.filter { !it.mobileExpOnly && !it.builtInNative }
        assertEquals(8, classic.size)
        assertTrue(classic.all { it.isInstalled && it.isSwitchable && it.shouldDisplay })
        assertTrue(classic.all { it.availablePrecisions == listOf(ModelPrecision.FP32, ModelPrecision.INT8) })

        val reticle = initial.first { it.modelId == AiModelIds.RETICLE_CLS }
        assertTrue(reticle.builtInNative)
        assertFalse(reticle.resident)
        assertTrue("Built-in reticle_cls must be installed with zero disk files", reticle.isInstalled)
        assertFalse("Built-in reticle_cls must not be switchable", reticle.isSwitchable)
        assertTrue(reticle.shouldDisplay)

        val hudIcon = initial.first { it.modelId == AiModelIds.HUD_ICON_TINY }
        assertTrue(hudIcon.builtInNative)
        assertTrue(hudIcon.resident)
        assertTrue("Resident hud_icon_tiny must be installed with zero disk files", hudIcon.isInstalled)
        assertFalse("Resident hud_icon_tiny must not be switchable", hudIcon.isSwitchable)
        assertTrue(hudIcon.shouldDisplay)

        // Built-in reticle_cls & resident hud_icon_tiny reject classic precision writes
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.RETICLE_CLS, ModelPrecision.INT8))
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.HUD_ICON_TINY, ModelPrecision.FP32))

        val diskClassicIds = listOf(
            AiModelIds.COASTAL_SEG,
            AiModelIds.FISH_DET,
            AiModelIds.INLAND_SEG,
            AiModelIds.BEACH_SEG,
            AiModelIds.BEACHCOMBING_DET,
            AiModelIds.BEACHCOMBING_DET_CROP,
            AiModelIds.CHOP_TILE_SEG,
            AiModelIds.CHOP_VIEWGEN_SEG,
        )
        for (modelId in diskClassicIds) {
            vm.onIntent(SettingsIntent.SetModelPrecision(modelId, ModelPrecision.INT8))
        }
        advanceUntilIdle()

        val updated = vm.uiState.value.inferenceSettings.models.associateBy { it.modelId }
        val snap = settings.aiModelPrecisionsSnapshot()
        assertEquals(ModelPrecision.AUTO, settings.aiPrecisionReticleCls.value)
        for (modelId in diskClassicIds) {
            assertEquals("$modelId persisted precision", ModelPrecision.INT8, snap.getValue(modelId))
            assertEquals("$modelId effective precision", ModelPrecision.INT8, updated.getValue(modelId).effectivePrecision)
        }
        assertEquals(ModelPrecision.INT8, settings.aiPrecisionChopTileSeg.value)
        assertEquals(ModelPrecision.INT8, settings.aiPrecisionChopViewgenSeg.value)

        val envMap = ModelVariantScanner.resolveEffectiveEnvMap(piRoot, snap)
        assertEquals(8, envMap.size)
        assertFalse(AiModelIds.RETICLE_CLS in envMap)
        assertFalse(AiModelIds.HUD_ICON_TINY in envMap)
        assertTrue(envMap.values.all { it == "int8" })

        collectJob.cancel()
    }

    @Test
    fun `toggling experimentalMobileModels auto-rescans and marks replaced, merged, and backpack_item models`() = runTest {
        val piRoot = temp.newFolder("pi_mobile_exp_vm")
        val classicPairs = listOf(
            "resource/model/coastal/coastal_seg",
            "resource/model/detect/fishing/fish_det",
            "resource/model/coastal/reticle_cls",
            "resource/model/inland/inland_seg_v7",
            "resource/model/coastal/beach_seg",
            "resource/model/detect/beachcombing/beachcombing_det",
            "resource/model/detect/beachcombing/beachcombing_det_crop",
            "resource/model/tree/chop_tile_seg",
            "resource/model/tree/chop_viewgen_seg",
        )
        for (base in classicPairs) {
            writeModel(File(piRoot, "$base.onnx"))
            writeModel(File(piRoot, "${base}_int8.onnx"))
        }

        var scanCalls = 0
        val settings = FakeAppSettingsGateway()
        val cap = CpuTopologyProbe.maxAllowedThreads(8)
        settings.maxAllowedInferenceThreads = cap
        val vm = SettingsViewModel(
            permissionGateway = FakePermissionGateway(),
            appSettings = settings,
            projectRepository = FakeProjectRepository(ProjectState.Ready(projectDef(), emptyList())),
            updateService = mockk {
                coEvery { verifyCdk(any()) } returns CdkVerification.Unverified
                coEvery { check(any()) } returns UpdateCheckResult.UpToDate(UpdateSource.GITHUB, "1.0.0")
            },
            updateDownloader = mockk<OkHttpUpdateDownloader>(relaxed = true),
            apkInstaller = mockk<SystemApkInstaller>(relaxed = true),
            currentVersion = "1.0.0",
            abi = AndroidAbi.ARM64,
            buildMirrorchyanRid = "",
            cpuBoundsProvider = { CpuInferenceBounds(realCores = 8, maxAllowedThreads = cap) },
            modelVariantsScanner = {
                scanCalls += 1
                ModelVariantScanner.scanAll(piRoot)
            },
            isConfigurationLocked = { false },
            ioDispatcher = dispatcher,
        )
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()
        val scansBeforeToggle = scanCalls

        // 在开关开启前向磁盘写入 mobile_exp/ 资源，验证点击开关会自动重扫并刷新替换状态
        for (stem in listOf("coastal_unified_seg", "fish_det_mobile", "inland_seg_lite", "backpack_item")) {
            writeModel(File(piRoot, "resource/model/mobile_exp/$stem.ncnn.param"))
            writeModel(File(piRoot, "resource/model/mobile_exp/$stem.ncnn.bin"))
            writeModel(File(piRoot, "resource/model/mobile_exp/${stem}_int8.onnx"))
        }
        writeModel(File(piRoot, "resource/model/mobile_exp/backpack_item_bank.bin"))

        vm.onIntent(SettingsIntent.SetExperimentalMobileModels(true))
        advanceUntilIdle()

        assertTrue("Toggling experimentalMobileModels must trigger rescan", scanCalls > scansBeforeToggle)
        val infOn = vm.uiState.value.inferenceSettings
        assertTrue(infOn.experimentalMobileModels)
        assertEquals(4, infOn.mobileExpActiveCount)

        val onById = infOn.models.associateBy { it.modelId }
        val coastal = onById.getValue(AiModelIds.COASTAL_SEG)
        assertEquals(MobileExpOverrideMode.REPLACED, coastal.mobileExpOverrideMode)
        assertEquals("coastal_unified_seg", coastal.mobileExpStem)
        assertEquals(MobileExpRuntimeKind.NCNN, coastal.mobileExpRuntime)
        assertFalse("Replaced classic model must lock classic precision switch", coastal.isSwitchable)

        val beach = onById.getValue(AiModelIds.BEACH_SEG)
        assertEquals(MobileExpOverrideMode.MERGED_INTO_UNIFIED, beach.mobileExpOverrideMode)
        assertEquals("coastal_unified_seg", beach.mobileExpStem)
        assertEquals(MobileExpRuntimeKind.NCNN, beach.mobileExpRuntime)
        assertFalse(beach.isSwitchable)

        val fish = onById.getValue(AiModelIds.FISH_DET)
        assertEquals(MobileExpOverrideMode.REPLACED, fish.mobileExpOverrideMode)
        assertEquals("fish_det_mobile", fish.mobileExpStem)

        val inland = onById.getValue(AiModelIds.INLAND_SEG)
        assertEquals(MobileExpOverrideMode.REPLACED, inland.mobileExpOverrideMode)
        assertEquals("inland_seg_lite", inland.mobileExpStem)

        val backpack = onById.getValue(AiModelIds.BACKPACK_ITEM)
        assertTrue(backpack.mobileExpOnly)
        assertTrue(backpack.isInstalled)
        assertTrue(backpack.shouldDisplay)
        assertTrue(backpack.mobileExpAlwaysActive)
        assertFalse("Resident backpack_item is not gated by experimental toggle", backpack.mobileExpActive)
        assertEquals(MobileExpOverrideMode.ALWAYS_ACTIVE, backpack.mobileExpOverrideMode)
        assertEquals(MobileExpRuntimeKind.NCNN, backpack.mobileExpRuntime)

        // 未被极速接管的经典模型保持可切换；纯 C++ 内嵌 reticle_cls 恒就绪且不可切换
        assertTrue(onById.getValue(AiModelIds.CHOP_TILE_SEG).isSwitchable)
        assertEquals(MobileExpOverrideMode.NONE, onById.getValue(AiModelIds.CHOP_TILE_SEG).mobileExpOverrideMode)
        val reticleOn = onById.getValue(AiModelIds.RETICLE_CLS)
        assertTrue(reticleOn.builtInNative)
        assertTrue(reticleOn.isInstalled)
        assertFalse(reticleOn.isSwitchable)
        assertEquals(MobileExpOverrideMode.NONE, reticleOn.mobileExpOverrideMode)

        val hudIconOn = onById.getValue(AiModelIds.HUD_ICON_TINY)
        assertTrue(hudIconOn.builtInNative)
        assertTrue(hudIconOn.resident)
        assertTrue(hudIconOn.isInstalled)
        assertFalse(hudIconOn.isSwitchable)
        assertTrue(hudIconOn.shouldDisplay)
        assertEquals(MobileExpOverrideMode.NONE, hudIconOn.mobileExpOverrideMode)

        // 被极速接管的模型及 backpack_item 拒绝经典精度写入
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.COASTAL_SEG, ModelPrecision.FP32))
        vm.onIntent(SettingsIntent.SetModelPrecision(AiModelIds.BACKPACK_ITEM, ModelPrecision.INT8))
        advanceUntilIdle()
        assertEquals(ModelPrecision.AUTO, settings.aiPrecisionCoastalSeg.value)

        // 切换至 NCNN 极速后端后继续保持 NCNN 运行时；中核亲和性与 NCNN FP16 开关正常响应并尊重锁定态
        vm.onIntent(SettingsIntent.SetInferenceEp(InferenceEp.NCNN))
        vm.onIntent(SettingsIntent.SetAiCpuAffinity(false))
        vm.onIntent(SettingsIntent.SetAiNcnnFp16(false))
        advanceUntilIdle()
        val ncnnInf = vm.uiState.value.inferenceSettings
        assertEquals(InferenceEp.NCNN, ncnnInf.inferenceEp)
        assertFalse(ncnnInf.aiCpuAffinity)
        assertFalse(ncnnInf.aiNcnnFp16)
        assertEquals(
            MobileExpRuntimeKind.NCNN,
            ncnnInf.models.first { it.modelId == AiModelIds.COASTAL_SEG }.mobileExpRuntime,
        )
        vm.onIntent(SettingsIntent.SetAiCpuAffinity(true, configurationLocked = true))
        vm.onIntent(SettingsIntent.SetAiNcnnFp16(true, configurationLocked = true))
        advanceUntilIdle()
        assertFalse(settings.aiCpuAffinity.value)
        assertFalse(settings.aiNcnnFp16.value)

        // 切换至 CPU 后端后极速模型运行时立即切换为 ORT INT8
        vm.onIntent(SettingsIntent.SetInferenceEp(InferenceEp.CPU))
        advanceUntilIdle()
        val cpuById = vm.uiState.value.inferenceSettings.models.associateBy { it.modelId }
        assertEquals(MobileExpRuntimeKind.ORT_INT8, cpuById.getValue(AiModelIds.COASTAL_SEG).mobileExpRuntime)
        assertEquals(MobileExpRuntimeKind.ORT_INT8, cpuById.getValue(AiModelIds.BACKPACK_ITEM).mobileExpRuntime)

        // 关闭开关后立即恢复经典精度切换，而 backpack_item 仍常驻保持生效（CPU 模式下走 ORT INT8）
        vm.onIntent(SettingsIntent.SetExperimentalMobileModels(false))
        advanceUntilIdle()
        val offById = vm.uiState.value.inferenceSettings.models.associateBy { it.modelId }
        assertEquals(0, vm.uiState.value.inferenceSettings.mobileExpActiveCount)
        assertTrue(offById.getValue(AiModelIds.COASTAL_SEG).isSwitchable)
        assertTrue(offById.getValue(AiModelIds.BEACH_SEG).isSwitchable)
        val backpackOff = offById.getValue(AiModelIds.BACKPACK_ITEM)
        assertTrue(backpackOff.isInstalled)
        assertTrue(backpackOff.mobileExpAvailable)
        assertTrue(backpackOff.mobileExpAlwaysActive)
        assertFalse(backpackOff.mobileExpActive)
        assertEquals(MobileExpOverrideMode.ALWAYS_ACTIVE, backpackOff.mobileExpOverrideMode)
        assertEquals(MobileExpRuntimeKind.ORT_INT8, backpackOff.mobileExpRuntime)

        // 切回 AUTO 后端且极速开关仍关闭时，常驻 backpack_item 自动切回 NCNN
        vm.onIntent(SettingsIntent.SetInferenceEp(InferenceEp.AUTO))
        advanceUntilIdle()
        val backpackOffAuto = vm.uiState.value.inferenceSettings.models.first { it.modelId == AiModelIds.BACKPACK_ITEM }
        assertEquals(MobileExpOverrideMode.ALWAYS_ACTIVE, backpackOffAuto.mobileExpOverrideMode)
        assertEquals(MobileExpRuntimeKind.NCNN, backpackOffAuto.mobileExpRuntime)

        collectJob.cancel()
    }

    @Test
    fun `x86_64 emulator exposes ORT_INT8 under AUTO and NCNN under explicit NCNN mode`() = runTest {
        val piRoot = temp.newFolder("pi_mobile_exp_x86_64")
        for (stem in listOf("coastal_unified_seg", "fish_det_mobile", "inland_seg_lite", "backpack_item")) {
            writeModel(File(piRoot, "resource/model/mobile_exp/$stem.ncnn.param"))
            writeModel(File(piRoot, "resource/model/mobile_exp/$stem.ncnn.bin"))
            writeModel(File(piRoot, "resource/model/mobile_exp/${stem}_int8.onnx"))
        }
        writeModel(File(piRoot, "resource/model/mobile_exp/backpack_item_bank.bin"))

        val settings = FakeAppSettingsGateway()
        val vm = buildVm(piRoot = piRoot, realCores = 8, settings = settings, isArm64 = { false })
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        vm.onIntent(SettingsIntent.SetExperimentalMobileModels(true))
        advanceUntilIdle()

        val autoInf = vm.uiState.value.inferenceSettings
        assertFalse(autoInf.isArm64)
        val autoById = autoInf.models.associateBy { it.modelId }
        assertEquals(MobileExpRuntimeKind.ORT_INT8, autoById.getValue(AiModelIds.COASTAL_SEG).mobileExpRuntime)
        assertEquals(MobileExpRuntimeKind.ORT_INT8, autoById.getValue(AiModelIds.BEACH_SEG).mobileExpRuntime)
        assertEquals(MobileExpRuntimeKind.ORT_INT8, autoById.getValue(AiModelIds.BACKPACK_ITEM).mobileExpRuntime)

        // 显式切至 NCNN 后，x86_64 模拟器同样如实展示 NCNN
        vm.onIntent(SettingsIntent.SetInferenceEp(InferenceEp.NCNN))
        advanceUntilIdle()
        val ncnnById = vm.uiState.value.inferenceSettings.models.associateBy { it.modelId }
        assertEquals(MobileExpRuntimeKind.NCNN, ncnnById.getValue(AiModelIds.COASTAL_SEG).mobileExpRuntime)
        assertEquals(MobileExpRuntimeKind.NCNN, ncnnById.getValue(AiModelIds.BACKPACK_ITEM).mobileExpRuntime)

        collectJob.cancel()
    }
}
