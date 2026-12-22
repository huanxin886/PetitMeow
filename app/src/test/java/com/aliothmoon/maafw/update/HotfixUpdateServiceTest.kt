package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.project.HotfixConstants
import com.aliothmoon.maafw.project.HotfixFileEntry
import com.aliothmoon.maafw.project.HotfixInstallPolicy
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.HotfixPackageManifest
import com.aliothmoon.maafw.settings.AppSettings
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.settings.AppSettingsSchema
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class HotfixUpdateServiceTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.Default } returns Dispatchers.Unconfined
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    private fun createService(helper: HttpClientHelper): HotfixUpdateService = HotfixUpdateService(
        helper = helper,
        githubApi = GitHubReleasesApi(helper),
        mirrorApi = MirrorChyanLatestApi(helper),
        downloader = OkHttpUpdateDownloader(helper),
    )

    private fun makeHotfixZip(version: String): ByteArray {
        val pipelineContent = """{"Start":{"next":["HotfixNode"]}}""".toByteArray(Charsets.UTF_8)
        val manifest = HotfixPackageManifest(
            schemaVersion = 1,
            hotfixVersion = version,
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            files = listOf(
                HotfixFileEntry(
                    path = "resource/pipeline/main.json",
                    size = pipelineContent.size.toLong(),
                    sha256 = sha256Hex(pipelineContent),
                ),
            ),
        )
        val manifestBytes = AppJson.DefaultEncoded
            .encodeToString(HotfixPackageManifest.serializer(), manifest)
            .toByteArray(Charsets.UTF_8)
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            zos.putNextEntry(ZipEntry("resource/pipeline/main.json"))
            zos.write(pipelineContent)
            zos.closeEntry()
            zos.putNextEntry(ZipEntry(HotfixConstants.HOTFIX_MANIFEST_FILE_NAME))
            zos.write(manifestBytes)
            zos.closeEntry()
        }
        return bos.toByteArray()
    }

    @Test
    fun `github prefers petitmeow-hotfix zip over lite zip and reads api digest`() = runTest {
        val expectedSha = "a".repeat(64)
        val releasesJson = """
            [
              {
                "tag_name": "v0.3.12",
                "prerelease": false,
                "html_url": "https://github.com/huanxin886/PetitMeow/releases/tag/v0.3.12",
                "body": "Hotfix release notes",
                "assets": [
                  {
                    "name": "petitmeow-resource-v0.3.12-lite.zip",
                    "state": "uploaded",
                    "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-resource-v0.3.12-lite.zip",
                    "digest": "sha256:${"b".repeat(64)}"
                  },
                  {
                    "name": "petitmeow-hotfix-v0.3.12.zip",
                    "state": "uploaded",
                    "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-hotfix-v0.3.12.zip",
                    "digest": "sha256:$expectedSha"
                  }
                ]
              }
            ]
        """.trimIndent()

        val recording = RecordingHttpClientHelper(FakeHttpResponse(200, releasesJson))
        val service = createService(recording.mock)

        val result = service.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.GITHUB,
                currentVersion = "0.3.11",
                channel = UpdateChannel.STABLE,
                githubRepository = "huanxin886/PetitMeow",
            ),
        ) as HotfixCheckResult.Available

        assertEquals("v0.3.12", result.candidate.version)
        assertEquals("petitmeow-hotfix-v0.3.12.zip", result.candidate.assetName)
        assertEquals(expectedSha, result.candidate.sha256)
        assertFalse(result.candidate.isLiteFallback)
        assertFalse(result.candidate.digestMissing)
    }

    @Test
    fun `github falls back to lite zip and companion sha256 asset text`() = runTest {
        val companionSha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        val releasesJson = """
            [
              {
                "tag_name": "v0.3.12-beta.1",
                "prerelease": true,
                "assets": [
                  {
                    "name": "petitmeow-resource-v0.3.12-beta.1-lite.zip",
                    "state": "uploaded",
                    "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12-beta.1/petitmeow-resource-v0.3.12-beta.1-lite.zip"
                  },
                  {
                    "name": "petitmeow-resource-v0.3.12-beta.1-lite.zip.sha256",
                    "state": "uploaded",
                    "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12-beta.1/petitmeow-resource-v0.3.12-beta.1-lite.zip.sha256"
                  }
                ]
              }
            ]
        """.trimIndent()
        val shaFileBody = "${companionSha.uppercase()}  petitmeow-resource-v0.3.12-beta.1-lite.zip\n"

        // STABLE 渠道忽略 prerelease -> NO_MATCHING_ASSET
        val stableService = createService(RecordingHttpClientHelper(FakeHttpResponse(200, releasesJson)).mock)
        val stableRes = stableService.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.GITHUB,
                currentVersion = "0.3.11",
                channel = UpdateChannel.STABLE,
                githubRepository = "huanxin886/PetitMeow",
            ),
        ) as HotfixCheckResult.Failed
        assertEquals(UpdateCheckFailure.NO_MATCHING_ASSET, stableRes.reason)

        // BETA 渠道命中 lite 回退并解析伴随 .sha256 文件
        val betaRecording = RecordingHttpClientHelper(
            FakeHttpResponse(200, releasesJson),
            FakeHttpResponse(200, shaFileBody),
        )
        val betaService = createService(betaRecording.mock)
        val betaRes = betaService.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.GITHUB,
                currentVersion = "0.3.11",
                channel = UpdateChannel.BETA,
                githubRepository = "huanxin886/PetitMeow",
            ),
        ) as HotfixCheckResult.Available

        assertEquals("petitmeow-resource-v0.3.12-beta.1-lite.zip", betaRes.candidate.assetName)
        assertTrue(betaRes.candidate.isLiteFallback)
        assertEquals(companionSha, betaRes.candidate.sha256)
        assertFalse(betaRes.candidate.digestMissing)
    }

    @Test
    fun `github marks missing sha256 and refuses automatic installation`() = runTest {
        val releasesJson = """
            [
              {
                "tag_name": "v0.3.12",
                "prerelease": false,
                "assets": [
                  {
                    "name": "petitmeow-hotfix-v0.3.12.zip",
                    "state": "uploaded",
                    "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-hotfix-v0.3.12.zip"
                  }
                ]
              }
            ]
        """.trimIndent()
        val recording = RecordingHttpClientHelper(FakeHttpResponse(200, releasesJson))
        val service = createService(recording.mock)

        val checked = service.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.GITHUB,
                currentVersion = "0.3.11",
                channel = UpdateChannel.STABLE,
                githubRepository = "huanxin886/PetitMeow",
            ),
        ) as HotfixCheckResult.Available

        assertTrue(checked.candidate.digestMissing)
        assertNull(checked.candidate.sha256)

        val installOutcome = service.downloadAndInstallHotfix(
            candidate = checked.candidate,
            currentVersion = "0.3.11",
            baseDir = temp.newFolder("no_digest_base"),
        ) as HotfixInstallOutcome.DownloadFailed
        assertEquals(UpdateDownloadFailure.INVALID_DIGEST, installOutcome.failure)
    }

    @Test
    fun `mirrorchyan queries universal abi without arch param and validates sha256`() = runTest {
        val mirrorSha = "c".repeat(64)
        val mirrorJson = """
            {
              "code": 0,
              "msg": "success",
              "data": {
                "version_name": "0.3.12",
                "sha256": "$mirrorSha",
                "release_note": "Mirror hotfix"
              }
            }
        """.trimIndent()
        val recording = RecordingHttpClientHelper(FakeHttpResponse(200, mirrorJson))
        val service = createService(recording.mock)

        // 未配置 RID 返回 MISSING_CONFIGURATION
        val missing = service.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.MIRRORCHYAN,
                currentVersion = "0.3.11",
                mirrorchyanHotfixRid = "",
            ),
        ) as HotfixCheckResult.Failed
        assertEquals(UpdateCheckFailure.MISSING_CONFIGURATION, missing.reason)

        val available = service.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.MIRRORCHYAN,
                currentVersion = "0.3.11",
                channel = UpdateChannel.STABLE,
                mirrorchyanHotfixRid = "PetitMeowHotfix",
            ),
        ) as HotfixCheckResult.Available

        assertEquals("0.3.12", available.candidate.version)
        assertEquals(mirrorSha, available.candidate.sha256)
        assertFalse(available.candidate.digestMissing)
        // AndroidAbi.UNIVERSAL 不带 arch 参数且匿名检查不带 cdk
        val requestedUrl = recording.requests.single().first
        assertTrue(requestedUrl.contains("/api/resources/PetitMeowHotfix/latest"))
        assertFalse("UNIVERSAL hotfix query must not carry arch parameter", requestedUrl.contains("arch="))
        assertFalse("Anonymous hotfix check must not carry cdk parameter", requestedUrl.contains("cdk="))
    }

    @Test
    fun `downloadAndInstallHotfix executes under idle gate verifies sha256 installs overlay and refreshes`() = runTest {
        val baseDir = temp.newFolder("e2e_base")
        val cacheDir = temp.newFolder("e2e_cache")
        val zipBytes = makeHotfixZip("0.3.12")
        val zipSha = sha256Hex(zipBytes)
        val downloadUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-hotfix-v0.3.12.zip"

        val okHttp = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    val req = chain.request()
                    assertEquals(downloadUrl, req.url.toString())
                    Response.Builder()
                        .request(req)
                        .protocol(Protocol.HTTP_1_1)
                        .code(200)
                        .message("OK")
                        .body(zipBytes.toResponseBody("application/zip".toMediaType()))
                        .build()
                },
            )
            .build()
        val helper = HttpClientHelper(okHttp)
        val service = createService(helper)

        val idleGateEntered = AtomicBoolean(false)
        val refreshCalled = AtomicBoolean(false)
        val candidate = HotfixUpdateCandidate(
            source = UpdateSource.GITHUB,
            version = "0.3.12",
            assetName = "petitmeow-hotfix-v0.3.12.zip",
            downloadUrl = downloadUrl,
            sha256 = zipSha,
        )

        val outcome = service.downloadAndInstallHotfix(
            candidate = candidate,
            currentVersion = "0.3.11",
            baseDir = baseDir,
            baseBundledManifestSha256 = "base-sha-1",
            policy = HotfixInstallPolicy(currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV),
            downloadCacheDir = cacheDir,
            runUnderIdleGate = { block ->
                idleGateEntered.set(true)
                block()
            },
            onInstalledRefresh = { refreshCalled.set(true) },
        ) as HotfixInstallOutcome.Installed

        assertTrue(idleGateEntered.get())
        assertTrue(refreshCalled.get())
        assertEquals("0.3.12", outcome.result.meta.hotfixVersion)
        assertEquals(zipSha, outcome.result.meta.archiveSha256)
        assertTrue(File(baseDir, "pi/hotfix/resource/pipeline/main.json").isFile)
        assertEquals(zipSha, HotfixOverlayManager.currentFingerprint(File(baseDir, "pi")))
        // 临时下载包已自动清理
        assertTrue(cacheDir.listFiles().orEmpty().isEmpty())
    }

    @Test
    fun `hotfix settings default to zero silent networking and stay excluded from portable export`() {
        val defaults = AppSettings()
        assertEquals("false", defaults.autoCheckHotfix)
        assertEquals("", defaults.mirrorchyanHotfixRid)
        assertEquals("", defaults.mirrorchyanModelRid)

        val portable = AppSettingsManager.portableSettingKeyNames()
        assertFalse(AppSettingsSchema.autoCheckHotfix.name in portable)
        assertFalse(AppSettingsSchema.mirrorchyanHotfixRid.name in portable)
        assertFalse(AppSettingsSchema.mirrorchyanModelRid.name in portable)
    }

    @Test
    fun `parseSha256Text is fail-closed for non-matching named lines and accepts bare 64-hex fallback`() {
        val hashA = "a".repeat(64)
        val hashB = "b".repeat(64)
        val hashBare = "c".repeat(64)

        val multiNamed = """
            $hashA  other-asset.zip
            SHA256 (another-asset.zip) = $hashB
        """.trimIndent()
        assertNull(HotfixUpdateService.parseSha256Text(multiNamed, "petitmeow-hotfix-v0.3.12.zip"))
        assertEquals(hashA, HotfixUpdateService.parseSha256Text(multiNamed, "other-asset.zip"))
        assertEquals(hashB, HotfixUpdateService.parseSha256Text(multiNamed, "another-asset.zip"))

        // 仅无文件名的纯 64 位 hex 裸摘要行允许作为 fallback，且精确匹配优先于裸摘要
        val bareOnly = "$hashBare\n"
        assertEquals(hashBare, HotfixUpdateService.parseSha256Text(bareOnly, "petitmeow-hotfix-v0.3.12.zip"))
        val bareThenExact = "$hashBare\n$hashA  petitmeow-hotfix-v0.3.12.zip\n"
        assertEquals(hashA, HotfixUpdateService.parseSha256Text(bareThenExact, "petitmeow-hotfix-v0.3.12.zip"))
    }

    @Test
    fun `mirrorchyan rejects illegal hotfix rid before making any network request`() = runTest {
        val recording = RecordingHttpClientHelper(FakeHttpResponse(200, "{}"))
        val service = createService(recording.mock)

        for (badRid in listOf("../admin", "..", ".", "foo/bar", "rid?cdk=1", "rid with space", "a".repeat(65))) {
            val res = service.checkForHotfix(
                HotfixCheckRequest(
                    source = UpdateSource.MIRRORCHYAN,
                    currentVersion = "0.3.11",
                    mirrorchyanHotfixRid = badRid,
                ),
            ) as HotfixCheckResult.Failed
            assertEquals("Expected INVALID_RESPONSE for rid=$badRid", UpdateCheckFailure.INVALID_RESPONSE, res.reason)
        }
        assertTrue("Illegal RID must never trigger HTTP requests", recording.requests.isEmpty())
    }

    @Test
    fun `mirrorchyan missing sha256 marks digestMissing and refuses installation`() = runTest {
        val noShaJson = """
            {
              "code": 0,
              "msg": "success",
              "data": {
                "version_name": "0.3.12",
                "url": "https://mirror.example.com/hotfix.zip",
                "sha256": ""
              }
            }
        """.trimIndent()
        val recording = RecordingHttpClientHelper(
            FakeHttpResponse(200, noShaJson),
            FakeHttpResponse(200, noShaJson),
        )
        val service = createService(recording.mock)

        val checked = service.checkForHotfix(
            HotfixCheckRequest(
                source = UpdateSource.MIRRORCHYAN,
                currentVersion = "0.3.11",
                mirrorchyanHotfixRid = "PetitMeowHotfix",
            ),
        ) as HotfixCheckResult.Available
        assertTrue(checked.candidate.digestMissing)
        assertNull(checked.candidate.sha256)

        val outcome1 = service.downloadAndInstallHotfix(
            candidate = checked.candidate,
            currentVersion = "0.3.11",
            mirrorchyanHotfixRid = "PetitMeowHotfix",
            mirrorchyanCdk = "test-cdk",
            baseDir = temp.newFolder("mirror_nosha_1"),
        ) as HotfixInstallOutcome.DownloadFailed
        assertEquals(UpdateDownloadFailure.INVALID_DIGEST, outcome1.failure)

        // 即便绕过 digestMissing 标记在 resolve 阶段再次缺 sha256 也必须拒装
        val outcome2 = service.downloadAndInstallHotfix(
            candidate = checked.candidate.copy(downloadUrl = null, digestMissing = false),
            currentVersion = "0.3.11",
            mirrorchyanHotfixRid = "PetitMeowHotfix",
            mirrorchyanCdk = "test-cdk",
            baseDir = temp.newFolder("mirror_nosha_2"),
        ) as HotfixInstallOutcome.DownloadFailed
        assertEquals(UpdateDownloadFailure.INVALID_DIGEST, outcome2.failure)
    }

    @Test
    fun `mirrorchyan hotfix resolve requires cdk before calling network`() = runTest {
        val recording = RecordingHttpClientHelper(FakeHttpResponse(200, "{}"))
        val service = createService(recording.mock)
        val candidate = HotfixUpdateCandidate(
            source = UpdateSource.MIRRORCHYAN,
            version = "0.3.12",
            assetName = "PetitMeowHotfix-0.3.12.zip",
            downloadUrl = null,
            sha256 = "d".repeat(64),
            digestMissing = false,
        )

        val outcome = service.downloadAndInstallHotfix(
            candidate = candidate,
            currentVersion = "0.3.11",
            mirrorchyanHotfixRid = "PetitMeowHotfix",
            mirrorchyanCdk = "",
            baseDir = temp.newFolder("mirror_no_cdk"),
        ) as HotfixInstallOutcome.Failed

        assertEquals(UpdateCheckFailure.CDK_REQUIRED.message, outcome.message)
        assertTrue(recording.requests.isEmpty())
    }
}
