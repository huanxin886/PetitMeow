package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.MiscConstants
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import okhttp3.HttpUrl.Companion.toHttpUrl
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GitHubUpdateTest {

    private fun api(gateway: RecordingHttpClientHelper) = GitHubReleasesApi(gateway.mock)

    private fun client(gateway: RecordingHttpClientHelper, mirror: MirrorChyanLatestApi.Latest? = null) =
        GitHubUpdateClient(api(gateway)) { _, _, _, _ -> mirror }

    private fun mirror(version: String) =
        MirrorChyanLatestApi.Latest(version = version, url = null, sha256 = null, releaseNote = "From Mirror")

    private fun checkRequest(
        repository: String? = "maaxyz/example",
        currentVersion: String = "1.0.0",
        abi: AndroidAbi = AndroidAbi.ARM64,
        channel: UpdateChannel = UpdateChannel.STABLE,
        githubToken: String? = null,
    ) = UpdateCheckRequest(
        source = UpdateSource.GITHUB,
        currentVersion = currentVersion,
        githubRepository = repository,
        abi = abi,
        channel = channel,
        githubToken = githubToken,
    )

    private fun resolveRequest(
        repository: String? = "maaxyz/example",
        currentVersion: String = "1.0.0",
        abi: AndroidAbi = AndroidAbi.ARM64,
        channel: UpdateChannel = UpdateChannel.STABLE,
        githubToken: String? = null,
    ) = UpdateResolveRequest(
        source = UpdateSource.GITHUB,
        currentVersion = currentVersion,
        githubRepository = repository,
        abi = abi,
        channel = channel,
        githubToken = githubToken,
    )

    @Test
    fun `check picks highest channel eligible release with an apk for the abi`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release("v2.0.0-beta.1", prerelease = true, assets = assets(asset("app.apk"))),
                    release(
                        "v1.5.0",
                        assets = assets(asset("app-arm64-v8a.apk", "https://example.com/arm64")),
                    ),
                    release("v1.2.0", assets = assets(asset("app.apk"))),
                ),
            ),
        )

        assertEquals(
            UpdateCheckResult.UpdateAvailable(
                source = UpdateSource.GITHUB,
                info = UpdateInfo(
                    version = "v1.5.0",
                    releaseNotesUrl = "https://github.com/maaxyz/example/releases/tag/v1.5.0",
                    releaseNotes = "Release 1.5.0",
                ),
            ),
            client(gateway).check(checkRequest()),
        )
        val url = gateway.requests.single().first.toHttpUrl()
        assertEquals("/repos/maaxyz/example/releases", url.encodedPath)
        assertEquals("100", url.queryParameter("per_page"))
        assertEquals("1", url.queryParameter("page"))
    }

    @Test
    fun `check drops the download section from release notes`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release(
                        "v1.5.0",
                        assets = assets(asset("app.apk")),
                        body = """<!-- downloads:start -->\r\n\r\n| Arch | Android |\r\n| --- | --- |\r\n\r\n""" +
                            """<!-- downloads:end -->\r\n\r\n## 1.5.0\r\n\r\n- Fixed things""",
                    ),
                ),
            ),
        )

        assertEquals(
            "## 1.5.0\r\n\r\n- Fixed things",
            (client(gateway).check(checkRequest()) as UpdateCheckResult.UpdateAvailable).info.releaseNotes,
        )
    }

    @Test
    fun `check request is anonymous`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, releases(release("v1.1.0", assets = assets(asset("app.apk"))))),
        )

        client(gateway).check(checkRequest())

        assertNull(gateway.requests.single().second["Authorization"])
        assertEquals("2022-11-28", gateway.requests.single().second["X-GitHub-Api-Version"])
        // 非 MirrorChyan 的请求不暴露应用身份
        assertEquals(MiscConstants.BROWSER_UA, gateway.requests.single().second["User-Agent"])
    }

    @Test
    fun `api 429 is reported as rate limited without fallback`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(429, """{"message":"rate limited"}"""),
        )

        assertEquals(
            UpdateCheckResult.SourceFailed(
                UpdateSource.GITHUB,
                UpdateCheckFailure.RATE_LIMITED,
                detail = uiTextFromFramework("rate limited"),
            ),
            client(gateway).check(checkRequest()),
        )
        assertEquals(1, gateway.requests.size)
    }

    @Test
    fun `api 403 is rate limited`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(403, """{"message":"rate limited"}"""),
        )

        assertEquals(
            UpdateCheckResult.SourceFailed(
                UpdateSource.GITHUB,
                UpdateCheckFailure.RATE_LIMITED,
                detail = uiTextFromFramework("rate limited"),
            ),
            client(gateway).check(checkRequest()),
        )
    }

    @Test
    fun `check without eligible release has no matching asset`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, releases(release("v1.1.0", prerelease = true))),
        )

        assertEquals(
            UpdateCheckResult.SourceFailed(
                UpdateSource.GITHUB,
                UpdateCheckFailure.NO_MATCHING_ASSET,
            ),
            client(gateway).check(checkRequest()),
        )
    }

    @Test
    fun `release without an apk yet is not offered and check falls back`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release("v1.6.0"),
                    release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk", "https://example.com/arm64"))),
                ),
            ),
        )

        assertEquals(
            "v1.5.0",
            (client(gateway).check(checkRequest()) as UpdateCheckResult.UpdateAvailable).info.version,
        )
    }

    @Test
    fun `release whose apk is only for another abi is skipped by check and resolve`() = runBlocking {
        val body = releases(
            release("v1.6.0", assets = assets(asset("app-x86_64.apk", "https://example.com/x86_64"))),
            release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk", "https://example.com/arm64"))),
        )

        assertEquals(
            UpdateCheckResult.UpToDate(UpdateSource.GITHUB, "v1.5.0"),
            client(RecordingHttpClientHelper(FakeHttpResponse(200, body))).check(checkRequest(currentVersion = "1.5.0")),
        )
        assertEquals(
            "v1.5.0",
            (client(RecordingHttpClientHelper(FakeHttpResponse(200, body))).resolve(resolveRequest())
                as UpdateResolveResult.Resolved).update.version,
        )
    }

    @Test
    fun `asset still uploading is ignored`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release("v1.6.0", assets = assets(asset("app-arm64-v8a.apk", state = "open"))),
                    release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk", state = "uploaded"))),
                ),
            ),
        )

        assertEquals(
            "v1.5.0",
            (client(gateway).resolve(resolveRequest()) as UpdateResolveResult.Resolved).update.version,
        )
    }

    @Test
    fun `repository must be owner slash repo`() = runBlocking {
        val gateway = RecordingHttpClientHelper()

        assertEquals(
            UpdateCheckResult.SourceFailed(
                UpdateSource.GITHUB,
                UpdateCheckFailure.MISSING_CONFIGURATION,
            ),
            client(gateway).check(checkRequest(repository = "https://github.com/owner/repo")),
        )
        assertTrue(gateway.requests.isEmpty())
    }

    @Test
    fun `pagination stops after three pages`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, page(0)),
            FakeHttpResponse(200, page(100)),
            FakeHttpResponse(200, page(200)),
        )

        client(gateway).check(checkRequest(currentVersion = "0.0.1"))

        assertEquals(3, gateway.requests.size)
        assertEquals("3", gateway.requests.last().first.toHttpUrl().queryParameter("page"))
    }

    @Test
    fun `resolve prefers the asset for the device abi`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release(
                        "v1.5.0",
                        assets = assets(
                            asset("app-x86_64.apk", "https://example.com/x86_64"),
                            asset(
                                "app-arm64-v8a.apk",
                                "https://example.com/arm64",
                                digest = "sha256:" + "a".repeat(64),
                            ),
                            asset("app-universal.apk", "https://example.com/universal"),
                        ),
                    ),
                ),
            ),
        )

        assertEquals(
            UpdateResolveResult.Resolved(
                ResolvedUpdate(
                    source = UpdateSource.GITHUB,
                    version = "v1.5.0",
                    downloadUrl = "https://example.com/app-arm64-v8a.apk",
                    sha256 = "sha256:" + "a".repeat(64),
                ),
            ),
            client(gateway).resolve(resolveRequest()),
        )
    }

    @Test
    fun `resolve falls back to universal when device abi variant is missing`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release(
                        "v1.5.0",
                        assets = assets(
                            asset("app-x86_64.apk", "https://example.com/x86_64"),
                            asset(
                                "app-universal.apk",
                                "https://example.com/universal",
                                digest = "sha256:" + "a".repeat(64),
                            ),
                        ),
                    ),
                ),
            ),
        )

        assertEquals(
            UpdateResolveResult.Resolved(
                ResolvedUpdate(
                    source = UpdateSource.GITHUB,
                    version = "v1.5.0",
                    downloadUrl = "https://example.com/app-universal.apk",
                    sha256 = "sha256:" + "a".repeat(64),
                ),
            ),
            client(gateway).resolve(resolveRequest()),
        )
    }

    @Test
    fun `resolve without device abi variant nor universal has no matching asset`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release(
                        "v1.5.0",
                        assets = assets(asset("app-x86_64.apk", "https://example.com/x86_64")),
                    ),
                ),
            ),
        )

        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            client(gateway).resolve(resolveRequest()),
        )
    }

    @Test
    fun `a single apk without abi marker is universal`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release("v2.0.0", assets = assets(asset("MaaFwApp.apk", "https://example.com/universal"))),
                ),
            ),
        )

        assertEquals(
            "https://example.com/MaaFwApp.apk",
            (client(gateway).resolve(resolveRequest(abi = AndroidAbi.X86)) as UpdateResolveResult.Resolved)
                .update.downloadUrl,
        )
    }

    @Test
    fun `universal package stays on universal when abi variants exist`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release(
                        "v1.5.0",
                        assets = assets(
                            asset("app-arm64-v8a.apk", "https://example.com/arm64"),
                            asset("app-x86_64.apk", "https://example.com/x86_64"),
                            asset("app-universal.apk", "https://example.com/universal"),
                        ),
                    ),
                ),
            ),
        )

        assertEquals(
            "https://example.com/app-universal.apk",
            (client(gateway).resolve(resolveRequest(abi = AndroidAbi.UNIVERSAL)) as UpdateResolveResult.Resolved)
                .update.downloadUrl,
        )
    }

    @Test
    fun `universal package without universal asset has no matching asset`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk", "https://example.com/arm64"))),
                ),
            ),
        )

        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            client(gateway).resolve(resolveRequest(abi = AndroidAbi.UNIVERSAL)),
        )
    }

    @Test
    fun `resolve without apk asset has no matching asset`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(
                    release("v1.1.0", assets = assets(asset("app.zip", "https://example.com/app.zip"))),
                ),
            ),
        )

        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            client(gateway).resolve(resolveRequest()),
        )
    }

    @Test
    fun `resolve picks beta channel release`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, releases(release("v2.0.0-beta.1", prerelease = true, assets = assets(asset("app.apk"))))),
        )

        assertEquals(
            "v2.0.0-beta.1",
            (client(gateway).resolve(resolveRequest(channel = UpdateChannel.BETA)) as UpdateResolveResult.Resolved)
                .update.version,
        )
    }

    private fun page(firstTag: Int): String =
        releases(*(0 until 100).map { release("${firstTag + it + 1}.0.0") }.toTypedArray())

    @Test
    fun `check takes the mirror version without calling github`() = runBlocking {
        val gateway = RecordingHttpClientHelper()

        assertEquals(
            UpdateCheckResult.UpdateAvailable(
                UpdateSource.GITHUB,
                UpdateInfo(
                    version = "v1.6.0",
                    releaseNotesUrl = "https://github.com/maaxyz/example/releases",
                    releaseNotes = "From Mirror",
                ),
            ),
            client(gateway, mirror("v1.6.0")).check(checkRequest()),
        )
        assertEquals(
            UpdateCheckResult.UpToDate(UpdateSource.GITHUB, "v1.0.0"),
            client(gateway, mirror("v1.0.0")).check(checkRequest()),
        )
        assertTrue(gateway.requests.isEmpty())
    }

    @Test
    fun `an unparsable mirror version falls back to github`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, releases(release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk"))))),
        )

        val result = client(gateway, mirror("nightly")).check(checkRequest())

        assertEquals("v1.5.0", (result as UpdateCheckResult.UpdateAvailable).info.version)
    }

    @Test
    fun `resolve queries single tag endpoint for mirror version without listing all releases`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk")))),
        )

        val result = client(gateway, mirror("1.5.0")).resolve(resolveRequest())

        assertEquals("v1.5.0", (result as UpdateResolveResult.Resolved).update.version)
        assertEquals(1, gateway.requests.size)
        assertEquals("/repos/maaxyz/example/releases/tags/v1.5.0", gateway.requests.single().first.toHttpUrl().encodedPath)
    }

    @Test
    fun `resolve falls back to release list when mirror version tag returns 404`() = runBlocking {
        val listBody = releases(
            release("1.6.0", assets = assets(asset("app-arm64-v8a.apk"))),
            release("1.5.0", assets = assets(asset("app-arm64-v8a.apk"))),
        )
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(404, """{"message":"Not Found"}"""),
            FakeHttpResponse(200, listBody),
        )

        val result = client(gateway, mirror("1.5.0")).resolve(resolveRequest())

        assertEquals("1.5.0", (result as UpdateResolveResult.Resolved).update.version)
        assertEquals(2, gateway.requests.size)
        assertEquals("/repos/maaxyz/example/releases/tags/v1.5.0", gateway.requests[0].first.toHttpUrl().encodedPath)
        assertEquals("/repos/maaxyz/example/releases", gateway.requests[1].first.toHttpUrl().encodedPath)
    }

    @Test
    fun `resolve reports no matching asset when github lacks the mirror version`() = runBlocking {
        val body = releases(release("v1.6.0", assets = assets(asset("app-arm64-v8a.apk"))))
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(404, """{"message":"Not Found"}"""),
            FakeHttpResponse(200, body),
        )

        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            client(gateway, mirror("v1.7.0")).resolve(resolveRequest()),
        )
    }

    @Test
    fun `resolve reuses memory cache from preceding check without hitting github again`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, releases(release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk"))))),
        )
        val github = client(gateway)

        val check = github.check(checkRequest())
        assertTrue(check is UpdateCheckResult.UpdateAvailable)
        val resolve = github.resolve(resolveRequest())

        assertEquals("v1.5.0", (resolve as UpdateResolveResult.Resolved).update.version)
        assertEquals(1, gateway.requests.size)
    }

    @Test
    fun `a check answered by mirror drops the older cached pick`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, releases(release("v1.1.0", assets = assets(asset("app-arm64-v8a.apk"))))),
            FakeHttpResponse(200, releases(release("v1.2.0", assets = assets(asset("app-arm64-v8a.apk"))))),
        )
        var mirrorAnswer: MirrorChyanLatestApi.Latest? = null
        val github = GitHubUpdateClient(api(gateway)) { _, _, _, _ -> mirrorAnswer }

        github.check(checkRequest())
        mirrorAnswer = mirror("1.2.0")
        val prompted = github.check(checkRequest()) as UpdateCheckResult.UpdateAvailable
        assertEquals("1.2.0", prompted.info.version)

        mirrorAnswer = null
        val resolved = github.resolve(resolveRequest()) as UpdateResolveResult.Resolved
        assertEquals("v1.2.0", resolved.update.version)
    }

    @Test
    fun `releases sends If-None-Match and reuses cached list on 304`() = runBlocking {
        val gateway = RecordingHttpClientHelper(
            FakeHttpResponse(
                200,
                releases(release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk")))),
                headers = mapOf("ETag" to """W/"etag-1""""),
            ),
            FakeHttpResponse(304, ""),
        )
        val github = client(gateway)

        val first = github.check(checkRequest()) as UpdateCheckResult.UpdateAvailable
        val second = github.check(checkRequest()) as UpdateCheckResult.UpdateAvailable

        assertEquals("v1.5.0", first.info.version)
        assertEquals("v1.5.0", second.info.version)
        assertEquals(2, gateway.requests.size)
        assertNull(gateway.requests[0].second["If-None-Match"])
        assertEquals("""W/"etag-1"""", gateway.requests[1].second["If-None-Match"])
    }

    @Test
    fun `07-01 resolve with frozen targetVersion pins exact version and enforces stable channel filter`() = runBlocking {
        val singleTag = release("v1.5.0", assets = assets(asset("app-arm64-v8a.apk", "https://example.com/150")))
        // 即使 Mirror 最新为 v1.8.0，冻结目标 v1.5.0 必须精确落位 v1.5.0 且单条 tag 查询即可完成
        val pinnedGateway = RecordingHttpClientHelper(FakeHttpResponse(200, singleTag))
        val pinnedRes = client(pinnedGateway, mirror("v1.8.0"))
            .resolve(resolveRequest(channel = UpdateChannel.STABLE).copy(targetVersion = "v1.5.0"))
        assertEquals("v1.5.0", (pinnedRes as UpdateResolveResult.Resolved).update.version)
        assertEquals(1, pinnedGateway.requests.size)

        // 稳定渠道即便指定预发布版本也必须拒绝，防止跨通道误下 prerelease（无需触发网络请求）
        val rejectGateway = RecordingHttpClientHelper()
        val stableRejectPre = client(rejectGateway, mirror("v2.0.0-beta.1"))
            .resolve(resolveRequest(channel = UpdateChannel.STABLE).copy(targetVersion = "v2.0.0-beta.1"))
        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            stableRejectPre,
        )
        assertTrue(rejectGateway.requests.isEmpty())

        // 稳定渠道下即使是稳定语义版本号，若 GitHub release 标记 prerelease=true 也必须拒绝
        val prereleaseFlagGateway = RecordingHttpClientHelper(
            FakeHttpResponse(200, release("v1.5.0", prerelease = true, assets = assets(asset("app-arm64-v8a.apk")))),
        )
        val stableRejectPrereleaseFlag = client(prereleaseFlagGateway)
            .resolve(resolveRequest(channel = UpdateChannel.STABLE).copy(targetVersion = "v1.5.0"))
        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            stableRejectPrereleaseFlag,
        )
    }

    @Test
    fun `resolve ignores nomodel apks regardless of asset ordering and when only nomodel is uploaded`() = runBlocking {
        // 1) nomodel 排在资产数组最前（模拟重传或乱序返回）-> ARM64 仍必选标准 arm64-v8a，UNIVERSAL 仍必选 universal
        val reversedAssets = releases(
            release(
                "v1.6.0",
                assets = assets(
                    asset("PetitMeow-1.6.0-arm64-nomodel.apk", "https://example.com/nomodel-arm64"),
                    asset("PetitMeow-1.6.0-arm64-v8a-nomodel.apk", "https://example.com/nomodel-v8a"),
                    asset("PetitMeow-1.6.0-arm64-v8a.apk", "https://example.com/std-arm64"),
                    asset("PetitMeow-1.6.0-x86_64.apk", "https://example.com/std-x86_64"),
                    asset("PetitMeow-1.6.0-universal.apk", "https://example.com/std-universal"),
                ),
            ),
        )
        assertEquals(
            "https://example.com/PetitMeow-1.6.0-arm64-v8a.apk",
            (client(RecordingHttpClientHelper(FakeHttpResponse(200, reversedAssets)))
                .resolve(resolveRequest(abi = AndroidAbi.ARM64)) as UpdateResolveResult.Resolved)
                .update.downloadUrl,
        )
        assertEquals(
            "https://example.com/PetitMeow-1.6.0-universal.apk",
            (client(RecordingHttpClientHelper(FakeHttpResponse(200, reversedAssets)))
                .resolve(resolveRequest(abi = AndroidAbi.UNIVERSAL)) as UpdateResolveResult.Resolved)
                .update.downloadUrl,
        )

        // 2) 若发布页仅有 nomodel 已上传（标准包仍 state="open" 上传中）-> 绝不误选 nomodel，报 NO_MATCHING_ASSET
        val onlyNomodelUploaded = releases(
            release(
                "v1.6.0",
                assets = assets(
                    asset("PetitMeow-1.6.0-arm64-nomodel.apk", state = "uploaded"),
                    asset("PetitMeow-1.6.0-arm64-v8a.apk", state = "open"),
                ),
            ),
        )
        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            client(RecordingHttpClientHelper(FakeHttpResponse(200, onlyNomodelUploaded)))
                .resolve(resolveRequest(abi = AndroidAbi.ARM64)),
        )
        assertEquals(
            UpdateResolveResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET),
            client(RecordingHttpClientHelper(FakeHttpResponse(200, onlyNomodelUploaded)))
                .resolve(resolveRequest(abi = AndroidAbi.UNIVERSAL)),
        )
    }

    @Test
    fun `optional github token attaches bearer header on check, tag resolve, and provider fallback while blank stays anonymous`() =
        runBlocking {
            val checkGateway = RecordingHttpClientHelper(
                FakeHttpResponse(200, releases(release("v1.2.0", assets = assets(asset("app-arm64-v8a.apk"))))),
            )
            val checkResult = client(checkGateway).check(
                checkRequest(githubToken = "  Bearer ghp_testToken1234567890\n"),
            )
            assertTrue(checkResult is UpdateCheckResult.UpdateAvailable)
            assertEquals(
                "Bearer ghp_testToken1234567890",
                checkGateway.requests.single().second["Authorization"],
            )

            // 空白 token 保持匿名，不发送 Authorization 头
            val blankGateway = RecordingHttpClientHelper(
                FakeHttpResponse(200, releases(release("v1.2.0", assets = assets(asset("app-arm64-v8a.apk"))))),
            )
            client(blankGateway).check(checkRequest(githubToken = "  \r\n "))
            assertNull(blankGateway.requests.single().second["Authorization"])

            // tokenProvider 为热更/模型服务共享的 GitHubReleasesApi 自动注入认证头
            val providerGateway = RecordingHttpClientHelper(
                FakeHttpResponse(200, releases(release("v1.2.0", assets = assets(asset("app-arm64-v8a.apk"))))),
                FakeHttpResponse(200, release("v1.2.0", assets = assets(asset("app-arm64-v8a.apk")))),
            )
            val sharedApi = GitHubReleasesApi(providerGateway.mock) { "github_pat_11ABC_exampleToken999" }
            assertTrue(sharedApi.releases("maaxyz/example") is UpdateSourceOutcome.Ok)
            assertTrue(sharedApi.releaseByTag("maaxyz/example", "1.2.0") is GitHubReleasesApi.TagLookupOutcome.Found)
            assertEquals(
                listOf(
                    "Bearer github_pat_11ABC_exampleToken999",
                    "Bearer github_pat_11ABC_exampleToken999",
                ),
                providerGateway.requests.map { it.second["Authorization"] },
            )
        }

    @Test
    fun `auth header guard strictly restricts token to official https api github com and rejects malformed tokens`() =
        runBlocking {
            val token = "github_pat_11VALID_0123456789abcdef"
            assertEquals(
                GitHubReleasesApi.AuthHeaderResolution.Authorized("Bearer $token"),
                GitHubReleasesApi.resolveAuthHeader("https://api.github.com/repos/o/r/releases", token),
            )
            assertEquals(
                GitHubReleasesApi.AuthHeaderResolution.Authorized("Bearer $token"),
                GitHubReleasesApi.resolveAuthHeader("https://api.github.com/repos/o/r/releases", "token $token"),
            )
            assertEquals(
                GitHubReleasesApi.AuthHeaderResolution.Anonymous,
                GitHubReleasesApi.resolveAuthHeader("https://api.github.com/repos/o/r/releases", "   "),
            )

            // 非官方 API 域名、HTTP 明文、非 443 端口、代理/镜像、CDN 与带内嵌凭证 URL 绝不附加 Authorization
            val forbiddenUrls = listOf(
                "http://api.github.com/repos/o/r/releases",
                "https://api.github.com:8443/repos/o/r/releases",
                "https://api.github.com.evil.example/repos/o/r/releases",
                "https://user:pass@api.github.com/repos/o/r/releases",
                "https://ghproxy.net/https://api.github.com/repos/o/r/releases",
                "https://github.com/o/r/releases/download/v1.0.0/app.apk",
                "https://objects.githubusercontent.com/github-production-release-asset/1",
            )
            for (url in forbiddenUrls) {
                assertEquals(
                    "Must never send GitHub token to $url",
                    GitHubReleasesApi.AuthHeaderResolution.Anonymous,
                    GitHubReleasesApi.resolveAuthHeader(url, token),
                )
            }

            // 含内部空格或非 ASCII 字符的非法 token 在发请求前即报错，绝不触发 OkHttp header 异常
            val badGateway = RecordingHttpClientHelper()
            val badOutcome = client(badGateway).check(checkRequest(githubToken = "bad token with space"))
            assertEquals(
                UpdateCheckResult.SourceFailed(UpdateSource.GITHUB, UpdateCheckFailure.GITHUB_TOKEN_INVALID),
                badOutcome,
            )
            assertTrue(badGateway.requests.isEmpty())
        }

    @Test
    fun `authorized 401 maps to GITHUB_TOKEN_INVALID and 403 distinguishes rate limit from other errors`() =
        runBlocking {
            val unauthorizedGateway = RecordingHttpClientHelper(
                FakeHttpResponse(401, """{"message":"Bad credentials"}"""),
            )
            assertEquals(
                UpdateCheckResult.SourceFailed(
                    UpdateSource.GITHUB,
                    UpdateCheckFailure.GITHUB_TOKEN_INVALID,
                    detail = uiTextFromFramework("Bad credentials"),
                ),
                client(unauthorizedGateway).check(checkRequest(githubToken = "ghp_expired_token_123456")),
            )

            val rateLimitedGateway = RecordingHttpClientHelper(
                FakeHttpResponse(
                    code = 403,
                    body = """{"message":"API rate limit exceeded"}""",
                    headers = mapOf("X-RateLimit-Remaining" to "0"),
                ),
            )
            assertEquals(
                UpdateCheckResult.SourceFailed(
                    UpdateSource.GITHUB,
                    UpdateCheckFailure.RATE_LIMITED,
                    detail = uiTextFromFramework("API rate limit exceeded"),
                ),
                client(rateLimitedGateway).check(checkRequest(githubToken = "ghp_valid_token_123456")),
            )

            val forbiddenNonRateLimitGateway = RecordingHttpClientHelper(
                FakeHttpResponse(
                    code = 403,
                    body = """{"message":"Resource not accessible by personal access token"}""",
                    headers = mapOf("X-RateLimit-Remaining" to "4999"),
                ),
            )
            assertEquals(
                UpdateCheckResult.SourceFailed(
                    UpdateSource.GITHUB,
                    UpdateCheckFailure.HTTP,
                    detail = uiTextFromFramework("Resource not accessible by personal access token"),
                ),
                client(forbiddenNonRateLimitGateway).check(checkRequest(githubToken = "ghp_valid_token_123456")),
            )
        }

    private fun releases(vararg values: String): String = "[${values.joinToString(",")}]"

    private fun release(
        tag: String,
        prerelease: Boolean = false,
        assets: String = "[]",
        body: String = "Release ${tag.substringAfter('v').substringBefore('-')}",
    ): String = """
        {
          "tag_name": "$tag",
          "prerelease": $prerelease,
          "html_url": "https://github.com/maaxyz/example/releases/tag/$tag",
          "body": "$body",
          "assets": $assets
        }
    """.trimIndent()

    private fun assets(vararg values: String): String = "[${values.joinToString(",")}]"

    private fun asset(
        name: String,
        url: String = "https://api.github.com/repos/maaxyz/example/releases/assets/1",
        digest: String? = null,
        state: String? = null,
    ): String = buildString {
        append("""{"name":"$name","url":"$url","browser_download_url":"https://example.com/$name"""")
        digest?.let { append(""","digest":"$it"""") }
        state?.let { append(""","state":"$it"""") }
        append("}")
    }
}
