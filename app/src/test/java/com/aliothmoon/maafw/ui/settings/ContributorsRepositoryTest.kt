package com.aliothmoon.maafw.ui.settings

import android.graphics.Bitmap
import io.mockk.mockk
import kotlinx.coroutines.runBlocking
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.IOException
import java.util.concurrent.atomic.AtomicInteger

class ContributorsRepositoryTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun `real bundled assets contributors json parses non-empty and valid`() = runBlocking {
        val assetFile = locateBundledAssetFile()
        assertTrue("Expected bundled contributors.json to exist", assetFile.isFile)

        val repo = ContributorsRepository(
            cacheRootDir = tempFolder.newFolder("cache"),
            okHttpClient = OkHttpClient(),
            bundledAssetOpener = { assetFile.inputStream() },
            avatarDecoder = { null },
        )

        val snapshot = repo.loadOfflineSnapshot()
        assertNotNull(snapshot)
        snapshot!!
        assertEquals(ContributorsDataOrigin.BUNDLED, snapshot.origin)
        assertEquals(1, snapshot.payload.schemaVersion)
        assertTrue(snapshot.payload.generatedAt.isNotBlank())
        assertTrue(snapshot.payload.contributors.isNotEmpty())
        assertEquals(snapshot.payload.contributors.size, snapshot.payload.stats.total)
        assertTrue(snapshot.payload.stats.petitmeow > 0)
        assertTrue(snapshot.payload.stats.upstream > 0)

        snapshot.payload.contributors.forEach { entry ->
            assertTrue(entry.login.isNotBlank())
            assertTrue(entry.avatarUrl.startsWith("https://"))
            assertTrue(entry.htmlUrl.startsWith("https://github.com/"))
            assertEquals(entry.petitmeowCommits + entry.upstreamCommits, entry.totalCommits)
        }
    }

    @Test
    fun `sorting and group filtering enforce deterministic priority`() {
        val items = listOf(
            ContributorEntry(
                login = "charlie",
                avatarUrl = "https://avatars.githubusercontent.com/u/3?v=4",
                htmlUrl = "https://github.com/charlie",
                petitmeowCommits = 0,
                upstreamCommits = 200,
                totalCommits = 200,
                sources = listOf("upstream"),
            ),
            ContributorEntry(
                login = "bob",
                avatarUrl = "https://avatars.githubusercontent.com/u/2?v=4",
                htmlUrl = "https://github.com/bob",
                petitmeowCommits = 5,
                upstreamCommits = 10,
                totalCommits = 15,
                sources = listOf("petitmeow", "upstream"),
            ),
            ContributorEntry(
                login = "Alice",
                avatarUrl = "https://avatars.githubusercontent.com/u/1?v=4",
                htmlUrl = "https://github.com/Alice",
                petitmeowCommits = 5,
                upstreamCommits = 10,
                totalCommits = 15,
                sources = listOf("petitmeow", "upstream"),
            ),
            ContributorEntry(
                login = "alpha",
                avatarUrl = "https://avatars.githubusercontent.com/u/4?v=4",
                htmlUrl = "https://github.com/alpha",
                petitmeowCommits = 0,
                upstreamCommits = 200,
                totalCommits = 200,
                sources = listOf("upstream"),
            ),
            ContributorEntry(
                login = "core",
                avatarUrl = "https://avatars.githubusercontent.com/u/5?v=4",
                htmlUrl = "https://github.com/core",
                petitmeowCommits = 20,
                upstreamCommits = 0,
                totalCommits = 20,
                sources = listOf("petitmeow"),
            ),
        )

        val allSorted = ContributorsRepository.sortContributors(items, ContributorFilter.ALL)
        assertEquals(listOf("core", "Alice", "bob", "alpha", "charlie"), allSorted.map { it.login })

        val pmSorted = ContributorsRepository.sortContributors(items, ContributorFilter.PETITMEOW)
        assertEquals(listOf("core", "Alice", "bob"), pmSorted.map { it.login })

        val upSorted = ContributorsRepository.sortContributors(items, ContributorFilter.UPSTREAM)
        assertEquals(listOf("alpha", "charlie", "Alice", "bob"), upSorted.map { it.login })
    }

    @Test
    fun `remote refresh overwrites disk cache and respects 24h ttl`() = runBlocking {
        val cacheDir = tempFolder.newFolder("cache")
        val remoteJson = """
            {
              "schema_version": 1,
              "generated_at": "2026-12-13T12:00:00Z",
              "repos": {
                "petitmeow": "owner/petit",
                "upstream": "owner/upstream"
              },
              "stats": { "total": 1, "petitmeow": 1, "upstream": 0, "both": 0 },
              "contributors": [
                {
                  "login": "remote_dev",
                  "avatar_url": "https://avatars.githubusercontent.com/u/77?v=4",
                  "html_url": "https://github.com/remote_dev",
                  "petitmeow_commits": 77,
                  "upstream_commits": 0,
                  "total_commits": 77,
                  "sources": ["petitmeow"]
                }
              ]
            }
        """.trimIndent()

        var nowMillis = 1_700_000_000_000L
        val client = mockOkHttpClient { request ->
            Response.Builder()
                .request(request)
                .protocol(Protocol.HTTP_1_1)
                .code(200)
                .message("OK")
                .body(remoteJson.toResponseBody("application/json".toMediaType()))
                .build()
        }

        val repo = ContributorsRepository(
            cacheRootDir = cacheDir,
            okHttpClient = client,
            bundledAssetOpener = { locateBundledAssetFile().inputStream() },
            avatarDecoder = { null },
            clockMillis = { nowMillis },
        )

        assertTrue(repo.isCacheExpired())
        assertEquals(ContributorsDataOrigin.BUNDLED, repo.loadOfflineSnapshot()!!.origin)

        val refreshResult = repo.refreshFromRemote()
        assertTrue(refreshResult is ContributorsRefreshResult.Success)
        val refreshed = (refreshResult as ContributorsRefreshResult.Success).snapshot
        assertEquals(ContributorsDataOrigin.REMOTE, refreshed.origin)
        assertEquals(listOf("remote_dev"), refreshed.payload.contributors.map { it.login })
        assertFalse(repo.isCacheExpired())

        // 新建仓库实例，确认优先命中持久化磁盘缓存而非内置快照
        val reopened = ContributorsRepository(
            cacheRootDir = cacheDir,
            okHttpClient = client,
            bundledAssetOpener = { locateBundledAssetFile().inputStream() },
            avatarDecoder = { null },
            clockMillis = { nowMillis },
        )
        val offlineFromCache = reopened.loadOfflineSnapshot()!!
        assertEquals(ContributorsDataOrigin.CACHE, offlineFromCache.origin)
        assertEquals("remote_dev", offlineFromCache.payload.contributors.single().login)

        nowMillis += ContributorsRepository.CACHE_TTL_MILLIS + 1L
        assertTrue(reopened.isCacheExpired())
    }

    @Test
    fun `remote failure degrades safely to bundled or cached snapshot`() = runBlocking {
        val cacheDir = tempFolder.newFolder("cache")
        val failingClient = mockOkHttpClient { throw IOException("Simulated offline") }

        val repo = ContributorsRepository(
            cacheRootDir = cacheDir,
            okHttpClient = failingClient,
            bundledAssetOpener = { locateBundledAssetFile().inputStream() },
            avatarDecoder = { null },
        )

        val firstFailure = repo.refreshFromRemote()
        assertTrue(firstFailure is ContributorsRefreshResult.Failure)
        val fallbackBundled = (firstFailure as ContributorsRefreshResult.Failure).fallback
        assertNotNull(fallbackBundled)
        assertEquals(ContributorsDataOrigin.BUNDLED, fallbackBundled!!.origin)
        assertTrue(fallbackBundled.payload.contributors.isNotEmpty())

        // 写入磁盘缓存后再次远端失败，应降级至磁盘缓存
        val cachedFile = File(cacheDir, ContributorsRepository.BUNDLED_ASSET_NAME)
        cachedFile.writeText(
            """
            {
              "schema_version": 1,
              "generated_at": "2026-12-12T00:00:00Z",
              "contributors": [
                {
                  "login": "cached_user",
                  "avatar_url": "https://avatars.githubusercontent.com/u/88?v=4",
                  "html_url": "https://github.com/cached_user",
                  "petitmeow_commits": 3,
                  "upstream_commits": 0,
                  "total_commits": 3,
                  "sources": ["petitmeow"]
                }
              ]
            }
            """.trimIndent(),
            Charsets.UTF_8,
        )

        val secondFailure = repo.refreshFromRemote()
        assertTrue(secondFailure is ContributorsRefreshResult.Failure)
        val fallbackCache = (secondFailure as ContributorsRefreshResult.Failure).fallback
        assertNotNull(fallbackCache)
        assertEquals(ContributorsDataOrigin.CACHE, fallbackCache!!.origin)
        assertEquals("cached_user", fallbackCache.payload.contributors.single().login)
    }

    @Test
    fun `avatar memory and disk cache hits avoid repeated network requests`() = runBlocking {
        val cacheDir = tempFolder.newFolder("cache")
        val networkCalls = AtomicInteger(0)
        val seenUrls = mutableListOf<String>()
        val fakeBitmap: Bitmap = mockk(relaxed = true)

        val client = mockOkHttpClient { request ->
            networkCalls.incrementAndGet()
            seenUrls += request.url.toString()
            if (request.url.encodedPath.contains("999")) {
                Response.Builder()
                    .request(request)
                    .protocol(Protocol.HTTP_1_1)
                    .code(404)
                    .message("Not Found")
                    .body(ByteArray(0).toResponseBody(null))
                    .build()
            } else {
                Response.Builder()
                    .request(request)
                    .protocol(Protocol.HTTP_1_1)
                    .code(200)
                    .message("OK")
                    .body(byteArrayOf(1, 2, 3, 4).toResponseBody("image/png".toMediaType()))
                    .build()
            }
        }

        val repo = ContributorsRepository(
            cacheRootDir = cacheDir,
            okHttpClient = client,
            bundledAssetOpener = { null },
            avatarDecoder = { bytes -> if (bytes.isNotEmpty()) fakeBitmap else null },
        )

        val alice = ContributorEntry(
            login = "Alice",
            avatarUrl = "https://avatars.githubusercontent.com/u/100?v=4",
            htmlUrl = "https://github.com/Alice",
            petitmeowCommits = 1,
            totalCommits = 1,
            sources = listOf("petitmeow"),
        )

        // 首次加载走远端，且自动附带 &s=128
        val first = repo.loadAvatar(alice)
        assertNotNull(first)
        assertEquals(1, networkCalls.get())
        assertEquals("https://avatars.githubusercontent.com/u/100?v=4&s=128", seenUrls.single())

        // 内存缓存命中：零网络请求
        assertNotNull(repo.getCachedAvatar("alice"))
        val second = repo.loadAvatar(alice)
        assertNotNull(second)
        assertEquals(1, networkCalls.get())

        // 清空内存缓存后走磁盘缓存命中：依然零网络请求
        repo.clearMemoryAvatarCacheForTest()
        assertNull(repo.getCachedAvatar("Alice"))
        val third = repo.loadAvatar(alice)
        assertNotNull(third)
        assertEquals(1, networkCalls.get())

        // 404 失败或非受信任域名均安全降级为 null
        val missing = alice.copy(login = "ghost", avatarUrl = "https://avatars.githubusercontent.com/u/999?v=4")
        assertNull(repo.loadAvatar(missing))
        assertEquals(2, networkCalls.get())

        val untrusted = alice.copy(login = "evil", avatarUrl = "http://127.0.0.1/avatar.png")
        assertNull(repo.loadAvatar(untrusted))
        assertEquals(2, networkCalls.get())
    }

    private fun locateBundledAssetFile(): File {
        val candidates = listOf(
            File("src/main/assets/contributors.json"),
            File("app/src/main/assets/contributors.json"),
        )
        return candidates.firstOrNull { it.isFile } ?: candidates.first()
    }

    private fun mockOkHttpClient(handler: (okhttp3.Request) -> Response): OkHttpClient =
        OkHttpClient.Builder()
            .addInterceptor(Interceptor { chain -> handler(chain.request()) })
            .build()
}
