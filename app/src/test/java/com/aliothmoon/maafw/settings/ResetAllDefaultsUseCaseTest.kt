package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.SystemApkInstaller
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ProjectMetadata
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.ThemeMode
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.theme.CustomThemeConfig
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.theme.UiScale
import com.aliothmoon.maafw.update.AndroidAbi
import com.aliothmoon.maafw.update.OkHttpUpdateDownloader
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateService
import com.aliothmoon.maafw.update.UpdateSource
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.mockk.mockk
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

@OptIn(ExperimentalCoroutinesApi::class)
class ResetAllDefaultsUseCaseTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private val testDispatcher = UnconfinedTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    @Test
    fun `execute resets all settings, task overrides, and ROI calibration while preserving stats and blueprints`() =
        runTest(testDispatcher) {
            val externalRoot = tempFolder.newFolder("external_root")
            val layout = StorageLayout(externalRoot = externalRoot)

            // 构造待清理的实机框选校准、模板截图与抛竿校准文件
            val profileJson = File(layout.calibrationProfilesDir, "1280x720.json").writeSample("{}")
            val profileBak = File(layout.calibrationProfilesDir, "1280x720.json.bak").writeSample("{}")
            val profileDefault = File(layout.calibrationProfilesDir, "default.json").writeSample("{}")
            val rootDefaultJson = File(layout.piOverridesDir, "default.json").writeSample("{}")
            val rootDefaultBak = File(layout.piOverridesDir, "default.json.bak").writeSample("{}")
            val imageFishing = File(layout.calibrationImagesDir, "fishing/bite_icon.png").writeSample("png")
            val imageUi = File(layout.calibrationImagesDir, "ui/close_x.png").writeSample("png")
            val castCalib = layout.castCalibrationFile.writeSample(
                """{"schema_version":1,"entries":{"v040_adaptive:1280x720":{"kx":1.2,"ky":1.1}}}""",
            )
            val castCalibBak = File(layout.piOverridesDir, "cast_calibration.json.bak").writeSample("{}")

            // 硬红线受保护数据：绝不允许被删除或改写
            val blueprintFile = File(layout.blueprintsDir, "farm_layout.json").writeSample("{\"bp\":1}")
            val piSaltFile = layout.piAccountSaltFile.writeSample("pi-salt-bytes")
            val accountIndex = layout.accountIndexFile.writeSample("{\"accounts\":[]}")
            val accountSalt = layout.accountSaltFile.writeSample("account-salt-bytes")
            val accountLedger = File(layout.accountsDir, "acct_0123456789abcdef/ledger.json")
                .writeSample("{\"catches\":42}")
            val legacyFishing = File(layout.legacyFishingStatsDir, "legacy_ledger.json")
                .writeSample("{\"legacy\":10}")
            val legacyHarvest = File(layout.legacyHarvestStatsDir, "harvest_ledger.json")
                .writeSample("{\"crops\":7}")

            // 构造已被修改的各类设置与运行配置
            val settings = FakeAppSettingsGateway().apply {
                volumeKeyEmergencyStop.value = false
                blackScreensaverAutoEnabled.value = true
                screenSaverEnabled.value = true
                debugMode.value = true
                developerModeEnabled.value = true
                telemetryEnabled.value = true
                telemetryAttachScreenshots.value = true
                aiInferenceThreads.value = 3
                aiInferenceEp.value = InferenceEp.CPU
                aiPrecisionFishDet.value = ModelPrecision.INT8
                fishDetLutEnabled.value = true
                experimentalTasksEnabled.value = true
                disableLivePreview.value = true
                previewSmoothnessMode.value = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS
                themeStyle.value = ThemeStyle.ARC
                customThemeConfig.value = CustomThemeConfig(accentHex = "#FF00AA")
                uiScale.value = 105
                autoCheckUpdate.value = true
                autoDownloadPolicy.value = AutoDownloadPolicy.ALWAYS
                updateChannel.value = UpdateChannel.BETA
                updateSource.value = UpdateSource.MIRRORCHYAN
                mirrorchyanCdk.value = "paid-cdk-keep"
                githubToken.value = "ghp_personal_keep_123456"
            }

            val configStore = InMemoryUserConfigurationStore(
                UserConfiguration(
                    initialized = true,
                    themeMode = ThemeMode.PureDark,
                    activeResourceName = "B服",
                    activeControllerName = "AdbCustom",
                    globalOptionValues = mapOf("GlobalA" to OptionValue.SingleCase("on")),
                    controllerOptionValues = mapOf("AdbCustom" to mapOf("Opt" to OptionValue.SingleCase("1"))),
                    resourceOptionValues = mapOf("B服" to mapOf("ResOpt" to OptionValue.SingleCase("2"))),
                    rememberedTaskOptions = mapOf("CoastalFish" to mapOf("Mode" to OptionValue.SingleCase("gold"))),
                    welcomeFingerprint = "welcome-v1",
                    configurations = listOf(
                        RunConfiguration(
                            id = RunConfigurationId("cfg-1"),
                            name = "Default",
                            tasks = listOf(
                                ConfiguredTask(
                                    taskName = "CoastalFish",
                                    enabled = true,
                                    optionValues = mapOf("Mode" to OptionValue.SingleCase("gold")),
                                    instanceId = "inst-1",
                                ),
                            ),
                        ),
                    ),
                    activeConfigurationId = RunConfigurationId("cfg-1"),
                ),
            )

            var idleGateEntered = false
            var wallpaperClearCalls = 0
            var localeResetCalls = 0
            var previewPrefsClearCalls = 0

            val useCase = ResetAllDefaultsUseCase(
                isRunnerBusy = { false },
                runUnderIdleGate = { block ->
                    idleGateEntered = true
                    block()
                },
                appSettings = settings,
                configurationStore = configStore,
                clearWallpaper = { wallpaperClearCalls++ },
                resetLocale = { localeResetCalls++ },
                piRootProvider = { layout.piDir },
                clearPreviewUiPrefs = { previewPrefsClearCalls++ },
                ioDispatcher = testDispatcher,
            )

            val result = useCase.execute()

            assertEquals(ResetAllDefaultsResult.Success, result)
            assertTrue(idleGateEntered)
            assertEquals(1, wallpaperClearCalls)
            assertEquals(1, localeResetCalls)
            assertEquals(1, previewPrefsClearCalls)
            assertEquals(1, settings.resetAllDefaultsCalls)

            // 全部 AppSettings 均回到出厂默认，同时保留已填 Mirror酱 CDK
            assertTrue(settings.volumeKeyEmergencyStop.value)
            assertFalse(settings.blackScreensaverAutoEnabled.value)
            assertFalse(settings.screenSaverEnabled.value)
            assertFalse(settings.debugMode.value)
            assertFalse(settings.developerModeEnabled.value)
            assertFalse(settings.telemetryEnabled.value)
            assertFalse(settings.telemetryAttachScreenshots.value)
            assertEquals(0, settings.aiInferenceThreads.value)
            assertEquals(InferenceEp.AUTO, settings.aiInferenceEp.value)
            assertEquals(ModelPrecision.AUTO, settings.aiPrecisionFishDet.value)
            assertFalse(settings.fishDetLutEnabled.value)
            assertFalse(settings.experimentalTasksEnabled.value)
            assertFalse(settings.disableLivePreview.value)
            assertEquals(PreviewSmoothnessMode.OFF, settings.previewSmoothnessMode.value)
            assertEquals(ThemeStyle.DEFAULT, settings.themeStyle.value)
            assertEquals(CustomThemeConfig.Default, settings.customThemeConfig.value)
            assertEquals(UiScale.AUTO, settings.uiScale.value)
            assertFalse(settings.autoCheckUpdate.value)
            assertEquals(AutoDownloadPolicy.OFF, settings.autoDownloadPolicy.value)
            assertEquals(UpdateChannel.STABLE, settings.updateChannel.value)
            assertEquals(UpdateSource.GITHUB, settings.updateSource.value)
            assertEquals("paid-cdk-keep", settings.mirrorchyanCdk.value)
            assertEquals("ghp_personal_keep_123456", settings.githubToken.value)

            // UserConfiguration 保留初始化与欢迎标记，清空主题/选项覆写/记住的参数
            val updatedCfg = configStore.current
            assertTrue(updatedCfg.initialized)
            assertEquals("welcome-v1", updatedCfg.welcomeFingerprint)
            assertEquals(ThemeMode.System, updatedCfg.themeMode)
            assertNull(updatedCfg.activeResourceName)
            assertNull(updatedCfg.activeControllerName)
            assertTrue(updatedCfg.globalOptionValues.isEmpty())
            assertTrue(updatedCfg.controllerOptionValues.isEmpty())
            assertTrue(updatedCfg.resourceOptionValues.isEmpty())
            assertTrue(updatedCfg.rememberedTaskOptions.isEmpty())
            assertEquals(1, updatedCfg.configurations.size)
            assertTrue(updatedCfg.configurations.first().tasks.first().optionValues.isEmpty())

            // 实机校准与抛竿校准文件全部清理完毕
            assertFalse(profileJson.exists())
            assertFalse(profileBak.exists())
            assertFalse(profileDefault.exists())
            assertFalse(rootDefaultJson.exists())
            assertFalse(rootDefaultBak.exists())
            assertFalse(imageFishing.exists())
            assertFalse(imageUi.exists())
            assertFalse(castCalib.exists())
            assertFalse(castCalibBak.exists())

            // 受保护的统计、盐值与蓝图文件必须 100% 完整保留
            assertEquals("{\"bp\":1}", blueprintFile.readText())
            assertEquals("pi-salt-bytes", piSaltFile.readText())
            assertEquals("{\"accounts\":[]}", accountIndex.readText())
            assertEquals("account-salt-bytes", accountSalt.readText())
            assertEquals("{\"catches\":42}", accountLedger.readText())
            assertEquals("{\"legacy\":10}", legacyFishing.readText())
            assertEquals("{\"crops\":7}", legacyHarvest.readText())
        }

    @Test
    fun `execute rejects safely when runner is busy without mutating any state or files`() =
        runTest(testDispatcher) {
            val externalRoot = tempFolder.newFolder("external_busy")
            val layout = StorageLayout(externalRoot = externalRoot)
            val profileJson = File(layout.calibrationProfilesDir, "1280x720.json").writeSample("{}")

            val settings = FakeAppSettingsGateway().apply {
                volumeKeyEmergencyStop.value = false
                developerModeEnabled.value = true
            }
            val configStore = InMemoryUserConfigurationStore(
                UserConfiguration(initialized = true, themeMode = ThemeMode.Dark),
            )
            var idleGateEntered = false
            var wallpaperCleared = false
            var localeReset = false
            var previewCleared = false

            val useCase = ResetAllDefaultsUseCase(
                isRunnerBusy = { true },
                runUnderIdleGate = { block ->
                    idleGateEntered = true
                    block()
                },
                appSettings = settings,
                configurationStore = configStore,
                clearWallpaper = { wallpaperCleared = true },
                resetLocale = { localeReset = true },
                piRootProvider = { layout.piDir },
                clearPreviewUiPrefs = { previewCleared = true },
                ioDispatcher = testDispatcher,
            )

            val result = useCase.execute()

            assertEquals(ResetAllDefaultsResult.Busy, result)
            assertFalse(idleGateEntered)
            assertFalse(wallpaperCleared)
            assertFalse(localeReset)
            assertFalse(previewCleared)
            assertEquals(0, settings.resetAllDefaultsCalls)
            assertFalse(settings.volumeKeyEmergencyStop.value)
            assertEquals(ThemeMode.Dark, configStore.current.themeMode)
            assertTrue(profileJson.exists())
        }

    @Test
    fun `settings viewModel wires volumeKeyEmergencyStop and ResetAllDefaults intents`() =
        runTest(testDispatcher) {
            val settings = FakeAppSettingsGateway()
            var busy = false
            val useCase = ResetAllDefaultsUseCase(
                isRunnerBusy = { busy },
                runUnderIdleGate = { block -> block() },
                appSettings = settings,
                configurationStore = InMemoryUserConfigurationStore(),
                clearWallpaper = {},
                resetLocale = {},
                piRootProvider = { null },
                clearPreviewUiPrefs = {},
                ioDispatcher = testDispatcher,
            )
            val vm = SettingsViewModel(
                permissionGateway = FakePermissionGateway(),
                appSettings = settings,
                projectRepository = FakeProjectRepository(
                    ProjectState.Ready(
                        ProjectDefinition(
                            name = "petit",
                            version = "1.0",
                            controllers = listOf(ControllerDefinition()),
                            resources = emptyList(),
                            tasks = emptyList(),
                            groups = emptyList(),
                            options = emptyMap(),
                            templates = emptyList(),
                            metadata = ProjectMetadata(),
                        ),
                        emptyList(),
                    ),
                ),
                updateService = mockk<UpdateService>(relaxed = true),
                updateDownloader = mockk<OkHttpUpdateDownloader>(relaxed = true),
                apkInstaller = mockk<SystemApkInstaller>(relaxed = true),
                currentVersion = "1.0.0",
                abi = AndroidAbi.ARM64,
                ioDispatcher = testDispatcher,
                resetAllDefaultsUseCase = useCase,
            )

            val collectJob = launch { vm.uiState.collect {} }
            val effects = mutableListOf<SettingsEffect>()
            val effectJob = launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            assertTrue(vm.uiState.value.volumeKeyEmergencyStop)
            vm.onIntent(SettingsIntent.SetVolumeKeyEmergencyStop(false))
            advanceUntilIdle()
            assertFalse(vm.uiState.value.volumeKeyEmergencyStop)

            // 运行中拒绝重置并提示忙状态文案
            busy = true
            vm.onIntent(SettingsIntent.ResetAllDefaults)
            advanceUntilIdle()
            assertTrue(
                effects.any {
                    it is SettingsEffect.ShowMessage &&
                        it.message.isResource(R.string.settings_reset_all_defaults_busy)
                },
            )
            assertEquals(0, settings.resetAllDefaultsCalls)

            // 空闲时执行全量重置并恢复默认开关与提示完成文案
            busy = false
            vm.onIntent(SettingsIntent.ResetAllDefaults)
            advanceUntilIdle()
            assertTrue(vm.uiState.value.volumeKeyEmergencyStop)
            assertEquals(1, settings.resetAllDefaultsCalls)
            assertTrue(
                effects.any {
                    it is SettingsEffect.ShowMessage &&
                        it.message.isResource(R.string.settings_reset_all_defaults_done)
                },
            )

            collectJob.cancel()
            effectJob.cancel()
        }

    private fun File.writeSample(content: String): File {
        parentFile?.mkdirs()
        writeText(content)
        return this
    }
}
