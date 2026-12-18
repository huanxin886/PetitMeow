package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.SystemApkInstaller
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ProjectMetadata
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.FishDetLutConfig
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
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class SettingsViewModelFishDetLutTest {

    private val dispatcher = UnconfinedTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(dispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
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
        settings: FakeAppSettingsGateway = FakeAppSettingsGateway(),
        locked: () -> Boolean = { false },
    ): SettingsViewModel = SettingsViewModel(
        permissionGateway = FakePermissionGateway(),
        appSettings = settings,
        projectRepository = FakeProjectRepository(ProjectState.Ready(projectDef(), emptyList())),
        updateService = mockk<UpdateService> {
            coEvery { verifyCdk(any()) } returns CdkVerification.Unverified
            coEvery { check(any()) } returns UpdateCheckResult.UpToDate(UpdateSource.GITHUB, "1.0.0")
        },
        updateDownloader = mockk<OkHttpUpdateDownloader>(relaxed = true),
        apkInstaller = mockk<SystemApkInstaller>(relaxed = true),
        currentVersion = "1.0.0",
        abi = AndroidAbi.ARM64,
        buildMirrorchyanRid = "",
        isConfigurationLocked = locked,
        ioDispatcher = dispatcher,
    )

    @Test
    fun `presets apply linked parameters and fine tuning switches mode to custom when enabled`() = runTest {
        val settings = FakeAppSettingsGateway()
        val vm = buildVm(settings = settings)
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        // Default safe baseline
        assertEquals(FishDetLutConfig(), vm.uiState.value.fishDetLut)

        // Enable and switch presets
        vm.onIntent(SettingsIntent.SetFishDetLutEnabled(true))
        vm.onIntent(SettingsIntent.SetFishDetLutMode(FishDetLutConfig.MODE_NIGHT_GAMMA_STRONG))
        advanceUntilIdle()
        assertEquals(
            FishDetLutConfig(
                enabled = true,
                mode = FishDetLutConfig.MODE_NIGHT_GAMMA_STRONG,
                darkLumaThresholdPct = 32,
                gammaMinPct = 70,
                wbEnabled = false,
                gainMaxPct = 135,
                updateInterval = 45,
            ),
            vm.uiState.value.fishDetLut,
        )

        vm.onIntent(SettingsIntent.SetFishDetLutMode(FishDetLutConfig.MODE_WB_AND_GAMMA))
        advanceUntilIdle()
        assertEquals(
            FishDetLutConfig(
                enabled = true,
                mode = FishDetLutConfig.MODE_WB_AND_GAMMA,
                darkLumaThresholdPct = 36,
                gammaMinPct = 72,
                wbEnabled = true,
                gainMaxPct = 135,
                updateInterval = 45,
            ),
            vm.uiState.value.fishDetLut,
        )

        // Changing update interval keeps current preset mode
        vm.onIntent(SettingsIntent.SetFishDetLutUpdateInterval(60))
        advanceUntilIdle()
        assertEquals(FishDetLutConfig.MODE_WB_AND_GAMMA, vm.uiState.value.fishDetLut.mode)
        assertEquals(60, vm.uiState.value.fishDetLut.updateInterval)

        // Tweaking dark luma switches mode to custom
        vm.onIntent(SettingsIntent.SetFishDetLutDarkLumaThresholdPct(40))
        advanceUntilIdle()
        assertEquals(FishDetLutConfig.MODE_CUSTOM, vm.uiState.value.fishDetLut.mode)
        assertEquals(40, vm.uiState.value.fishDetLut.darkLumaThresholdPct)

        // Switching back to night_gamma resets linked sub-parameters
        vm.onIntent(SettingsIntent.SetFishDetLutMode(FishDetLutConfig.MODE_NIGHT_GAMMA))
        advanceUntilIdle()
        assertEquals(28, vm.uiState.value.fishDetLut.darkLumaThresholdPct)
        assertEquals(78, vm.uiState.value.fishDetLut.gammaMinPct)
        assertFalse(vm.uiState.value.fishDetLut.wbEnabled)
        assertEquals(135, vm.uiState.value.fishDetLut.gainMaxPct)

        // Tweaking gamma / wb / gainMax each switch mode to custom
        vm.onIntent(SettingsIntent.SetFishDetLutGammaMinPct(65))
        advanceUntilIdle()
        assertEquals(FishDetLutConfig.MODE_CUSTOM, vm.uiState.value.fishDetLut.mode)
        assertEquals(65, vm.uiState.value.fishDetLut.gammaMinPct)

        vm.onIntent(SettingsIntent.SetFishDetLutMode(FishDetLutConfig.MODE_NIGHT_GAMMA))
        vm.onIntent(SettingsIntent.SetFishDetLutWbEnabled(true))
        advanceUntilIdle()
        assertEquals(FishDetLutConfig.MODE_CUSTOM, vm.uiState.value.fishDetLut.mode)
        assertTrue(vm.uiState.value.fishDetLut.wbEnabled)

        vm.onIntent(SettingsIntent.SetFishDetLutMode(FishDetLutConfig.MODE_WB_AND_GAMMA))
        vm.onIntent(SettingsIntent.SetFishDetLutGainMaxPct(150))
        advanceUntilIdle()
        assertEquals(FishDetLutConfig.MODE_CUSTOM, vm.uiState.value.fishDetLut.mode)
        assertEquals(150, vm.uiState.value.fishDetLut.gainMaxPct)

        collectJob.cancel()
    }

    @Test
    fun `configuration lock blocks fish det lut writes`() = runTest {
        var locked = true
        val settings = FakeAppSettingsGateway()
        val vm = buildVm(settings = settings, locked = { locked })
        val collectJob = launch { vm.uiState.collect {} }
        advanceUntilIdle()

        vm.onIntent(SettingsIntent.SetFishDetLutEnabled(true))
        vm.onIntent(SettingsIntent.SetFishDetLutMode(FishDetLutConfig.MODE_WB_AND_GAMMA))
        vm.onIntent(SettingsIntent.SetFishDetLutUpdateInterval(30))
        advanceUntilIdle()
        assertEquals(FishDetLutConfig(), vm.uiState.value.fishDetLut)

        locked = false
        vm.onIntent(SettingsIntent.SetFishDetLutEnabled(true, configurationLocked = true))
        advanceUntilIdle()
        assertFalse(vm.uiState.value.fishDetLut.enabled)

        vm.onIntent(SettingsIntent.SetFishDetLutEnabled(true))
        advanceUntilIdle()
        assertTrue(vm.uiState.value.fishDetLut.enabled)

        collectJob.cancel()
    }
}
