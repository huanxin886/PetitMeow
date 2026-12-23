package com.aliothmoon.maafw.ui.home

import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.update.HotfixCheckRequest
import com.aliothmoon.maafw.update.HotfixCheckResult
import com.aliothmoon.maafw.update.HotfixUpdateCandidate
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.ModelLocalSource
import com.aliothmoon.maafw.update.ModelUpdateCheckReport
import com.aliothmoon.maafw.update.ModelUpdateCheckResult
import com.aliothmoon.maafw.update.ModelUpdateStatus
import com.aliothmoon.maafw.update.RemoteModelUpdateItem
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateCheckFailure
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class HomeResourceCheckHelperTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setUp() {
        mockkObject(AppPaths)
        every { AppPaths.ROOT } returns temp.root
    }

    @After
    fun tearDown() {
        unmockkObject(AppPaths)
    }

    @Test
    fun `checkHomeBuiltinResourceUpdates aggregates github hotfix and model updates`() = runTest {
        val capturedRequests = mutableListOf<HotfixCheckRequest>()
        val hotfixService = mockk<HotfixUpdateService> {
            coEvery { checkForHotfix(any()) } coAnswers {
                capturedRequests += firstArg<HotfixCheckRequest>()
                HotfixCheckResult.Available(
                    HotfixUpdateCandidate(
                        version = "v0.3.12",
                        assetName = "petitmeow-hotfix-v0.3.12.zip",
                        downloadUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-hotfix-v0.3.12.zip",
                        sha256 = "a".repeat(64),
                    ),
                )
            }
        }
        val modelItem = RemoteModelUpdateItem(
            id = "fish_det_int8",
            role = "fish_shadow_detector_int8",
            group = ModelHotfixGroup.FISHING,
            relativePath = "model/detect/fishing/fish_det_int8.onnx",
            precision = "int8",
            version = "0.3.12",
            sizeBytes = 1024L,
            remoteSha256 = "b".repeat(64),
            localSha256 = null,
            localSource = ModelLocalSource.BUNDLED,
            minAgentAbiRev = 1L,
            status = ModelUpdateStatus.UPDATE_AVAILABLE,
        )
        val modelService = mockk<ModelHotfixUpdateService> {
            coEvery { checkModelUpdates(any(), any(), any(), any()) } returns ModelUpdateCheckResult.Ready(
                ModelUpdateCheckReport(
                    releaseVersion = "0.3.12",
                    manifestAssetName = "petitmeow-models-manifest-v0.3.12.json",
                    items = listOf(modelItem),
                    itemsByGroup = mapOf(ModelHotfixGroup.FISHING to listOf(modelItem)),
                ),
            )
        }

        val outcome = checkHomeBuiltinResourceUpdates(
            hotfixUpdateService = hotfixService,
            modelUpdateService = modelService,
            projectVersion = "0.3.11",
            githubRepository = "huanxin886/PetitMeow",
            channel = UpdateChannel.BETA,
        )

        assertEquals(BuiltinResourceCheckOutcome.UpdatesAvailable(2), outcome)
        assertEquals(
            HotfixCheckRequest(
                currentVersion = "0.3.11",
                channel = UpdateChannel.BETA,
                githubRepository = "huanxin886/PetitMeow",
            ),
            capturedRequests.single(),
        )
    }

    @Test
    fun `checkHomeBuiltinResourceUpdates returns UpToDate when one channel succeeds and Failed when both fail`() = runTest {
        val hotfixUpToDate = mockk<HotfixUpdateService> {
            coEvery { checkForHotfix(any()) } returns HotfixCheckResult.UpToDate("v0.3.11")
        }
        val modelFailed = mockk<ModelHotfixUpdateService> {
            coEvery { checkModelUpdates(any(), any(), any(), any()) } returns
                ModelUpdateCheckResult.Failed(UpdateCheckFailure.NETWORK)
        }
        assertEquals(
            BuiltinResourceCheckOutcome.UpToDate,
            checkHomeBuiltinResourceUpdates(
                hotfixUpdateService = hotfixUpToDate,
                modelUpdateService = modelFailed,
                projectVersion = "0.3.11",
                githubRepository = "huanxin886/PetitMeow",
                channel = UpdateChannel.STABLE,
            ),
        )

        val hotfixFailed = mockk<HotfixUpdateService> {
            coEvery { checkForHotfix(any()) } returns HotfixCheckResult.Failed(UpdateCheckFailure.NETWORK)
        }
        assertEquals(
            BuiltinResourceCheckOutcome.Failed(reason = UpdateCheckFailure.NETWORK.message, detail = null),
            checkHomeBuiltinResourceUpdates(
                hotfixUpdateService = hotfixFailed,
                modelUpdateService = modelFailed,
                projectVersion = "0.3.11",
                githubRepository = "huanxin886/PetitMeow",
                channel = UpdateChannel.STABLE,
            ),
        )
    }
}
