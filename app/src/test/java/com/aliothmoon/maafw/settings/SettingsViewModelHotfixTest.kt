package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.SystemApkInstaller
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ProjectMetadata
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.update.AndroidAbi
import com.aliothmoon.maafw.update.CdkVerification
import com.aliothmoon.maafw.update.HotfixCheckRequest
import com.aliothmoon.maafw.update.HotfixCheckResult
import com.aliothmoon.maafw.update.HotfixUpdateCandidate
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.OkHttpUpdateDownloader
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateCheckFailure
import com.aliothmoon.maafw.update.UpdateService
import com.aliothmoon.maafw.update.UpdateSource
import io.mockk.coEvery
import io.mockk.coVerify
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
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class SettingsViewModelHotfixTest {

    private val dispatcher = UnconfinedTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(dispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    @Test
    fun `default autoCheckHotfix false makes zero startup network calls`() = runTest {
        val hotfixService = mockk<HotfixUpdateService>(relaxed = true)
        val settings = FakeAppSettingsGateway() // autoCheckHotfix 默认 false

        val vm = createViewModel(settings = settings, hotfixService = hotfixService)
        advanceUntilIdle()

        coVerify(exactly = 0) { hotfixService.checkForHotfix(any()) }
        coVerify(exactly = 0) { hotfixService.downloadAndInstallHotfix(any(), any(), any(), any(), any(), any(), any(), any(), any(), any(), any(), any()) }
        assertNull(vm.uiState.first().update.availableHotfix)
    }

    @Test
    fun `enabled autoCheckHotfix checks once exposes candidate and emits non-intrusive message without auto-installing`() =
        runTest {
            val captured = mutableListOf<HotfixCheckRequest>()
            val candidate = HotfixUpdateCandidate(
                source = UpdateSource.GITHUB,
                version = "v0.3.12",
                assetName = "petitmeow-hotfix-v0.3.12.zip",
                downloadUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-hotfix-v0.3.12.zip",
                sha256 = "a".repeat(64),
            )
            val hotfixService = mockk<HotfixUpdateService> {
                coEvery { checkForHotfix(any()) } coAnswers {
                    captured += firstArg<HotfixCheckRequest>()
                    HotfixCheckResult.Available(candidate)
                }
            }
            val settings = FakeAppSettingsGateway().apply {
                autoCheckHotfix.value = true
                updateChannel.value = UpdateChannel.BETA
            }

            val effects = mutableListOf<SettingsEffect>()
            val vm = createViewModel(settings = settings, hotfixService = hotfixService)
            val collectJob = backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            assertEquals(1, captured.size)
            assertEquals(UpdateSource.GITHUB, captured.single().source)
            assertEquals("0.3.11", captured.single().currentVersion)
            assertEquals(UpdateChannel.BETA, captured.single().channel)
            assertEquals("huanxin886/PetitMeow", captured.single().githubRepository)

            val panel = vm.uiState.first().update
            assertEquals(candidate, panel.availableHotfix)
            assertNull(panel.errorPrompt)
            val msg = effects.filterIsInstance<SettingsEffect.ShowMessage>().singleOrNull()
            assertTrue("Expected hotfix_available_fmt ShowMessage", msg != null && msg.message.isResource(R.string.hotfix_available_fmt))
            coVerify(exactly = 0) { hotfixService.downloadAndInstallHotfix(any(), any(), any(), any(), any(), any(), any(), any(), any(), any(), any(), any()) }
            collectJob.cancel()
        }

    @Test
    fun `enabled autoCheckHotfix with mirrorchyan rid uses mirror source and stays silent on failure`() = runTest {
        val captured = mutableListOf<HotfixCheckRequest>()
        val hotfixService = mockk<HotfixUpdateService> {
            coEvery { checkForHotfix(any()) } coAnswers {
                captured += firstArg<HotfixCheckRequest>()
                HotfixCheckResult.Failed(UpdateSource.MIRRORCHYAN, UpdateCheckFailure.NETWORK)
            }
        }
        val settings = FakeAppSettingsGateway().apply {
            autoCheckHotfix.value = true
            mirrorchyanHotfixRid.value = "PetitMeowHotfix"
        }

        val effects = mutableListOf<SettingsEffect>()
        val vm = createViewModel(settings = settings, hotfixService = hotfixService)
        val collectJob = backgroundScope.launch { vm.effects.collect { effects += it } }
        advanceUntilIdle()

        assertEquals(1, captured.size)
        assertEquals(UpdateSource.MIRRORCHYAN, captured.single().source)
        assertEquals("PetitMeowHotfix", captured.single().mirrorchyanHotfixRid)
        val panel = vm.uiState.first().update
        assertNull(panel.availableHotfix)
        assertNull(panel.errorPrompt)
        assertTrue("Startup hotfix failure must stay silent", effects.isEmpty())
        collectJob.cancel()
    }

    private fun createViewModel(
        settings: FakeAppSettingsGateway,
        hotfixService: HotfixUpdateService,
    ): SettingsViewModel = SettingsViewModel(
        permissionGateway = FakePermissionGateway(),
        appSettings = settings,
        projectRepository = FakeProjectRepository(
            ProjectState.Ready(
                ProjectDefinition(
                    name = "PetitMeow",
                    version = "0.3.11",
                    controllers = listOf(ControllerDefinition()),
                    resources = emptyList(),
                    tasks = emptyList(),
                    groups = emptyList(),
                    options = emptyMap(),
                    templates = emptyList(),
                    metadata = ProjectMetadata(githubRepository = "huanxin886/PetitMeow"),
                ),
                emptyList(),
            ),
        ),
        updateService = mockk {
            coEvery { verifyCdk(any()) } returns CdkVerification.Unverified
        },
        updateDownloader = mockk<OkHttpUpdateDownloader>(relaxed = true),
        apkInstaller = mockk<SystemApkInstaller>(relaxed = true),
        currentVersion = "0.3.11",
        abi = AndroidAbi.ARM64,
        ioDispatcher = dispatcher,
        hotfixUpdateService = hotfixService,
    )
}
