package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.SystemApkInstaller
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ProjectMetadata
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.DeviceConfigEvaluator
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.DeviceConfigSnapshot
import com.aliothmoon.maafw.runner.DeviceConfigTier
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
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class SettingsViewModelDeviceConfigTest {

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

    private fun snapshot(
        backend: RemoteBackend = RemoteBackend.SHIZUKU,
        availRamMb: Long = 3_500L,
        maxCoreFreqMhz: Int = 3_200,
    ) = DeviceConfigEvaluator.evaluate(
        DeviceConfigSnapshot(
            apiLevel = 34,
            androidRelease = "14",
            supportedAbis = listOf("arm64-v8a"),
            realCpuCores = 8,
            maxCoreFreqMhz = maxCoreFreqMhz,
            avgCoreFreqMhz = if (maxCoreFreqMhz > 0) 2_600 else -1,
            highPerfCoreCount = if (maxCoreFreqMhz >= 2_200) 8 else 0,
            readableFreqCoreCount = if (maxCoreFreqMhz > 0) 8 else 0,
            cpuFreqClusterSummary = if (maxCoreFreqMhz > 0) "1×3.20GHz + 7×2.40GHz" else "",
            totalRamMb = 11_200L,
            availRamMb = availRamMb,
            freeStorageMb = 10_000L,
            configuredBackend = backend,
            backendAvailable = true,
            backendGranted = true,
            totalManagedModels = 3,
            installedModelsCount = 3,
        ),
    )

    @Test
    fun `device config report loads on init, refreshes on demand, and restores suppressed warning with toast`() = runTest {
        val settings = FakeAppSettingsGateway().apply {
            suppressDeviceConfigWarning.value = true
        }
        val permissions = FakePermissionGateway()
        var currentAvailRamMb = 768L
        val vm = SettingsViewModel(
            permissionGateway = permissions,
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
            deviceConfigProbe = DeviceConfigProbe {
                snapshot(
                    backend = permissions.state.value.configuredBackend,
                    availRamMb = currentAvailRamMb,
                )
            },
            ioDispatcher = dispatcher,
        )

        val effects = mutableListOf<SettingsEffect>()
        val collectUi = launch { vm.uiState.collect {} }
        val collectEffects = launch { vm.effects.collect { effects += it } }
        advanceUntilIdle()

        assertNotNull(vm.uiState.value.deviceConfigReport)
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, vm.uiState.value.deviceConfigReport?.tier)
        assertTrue(vm.uiState.value.suppressDeviceConfigWarning)

        // 释放内存后点击重新检测 -> 实时升级为 OPTIMAL
        currentAvailRamMb = 3_200L
        vm.onIntent(SettingsIntent.RefreshDeviceConfigReport)
        advanceUntilIdle()
        assertEquals(DeviceConfigTier.OPTIMAL, vm.uiState.value.deviceConfigReport?.tier)

        // 切换后端为无障碍 -> 自动重新探测并降级为 MAY_HAVE_ISSUES
        permissions.setBackend(RemoteBackend.ACCESSIBILITY)
        advanceUntilIdle()
        assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, vm.uiState.value.deviceConfigReport?.tier)

        // 点击「恢复启动前风险提示」-> 清除持久化抑制并发出反馈提示
        vm.onIntent(SettingsIntent.SetSuppressDeviceConfigWarning(false))
        advanceUntilIdle()
        assertFalse(settings.suppressDeviceConfigWarning.value)
        assertFalse(vm.uiState.value.suppressDeviceConfigWarning)
        assertTrue(
            effects.any {
                it is SettingsEffect.ShowMessage && it.message.isResource(R.string.device_check_warning_restored)
            },
        )

        collectUi.cancel()
        collectEffects.cancel()
    }
}
