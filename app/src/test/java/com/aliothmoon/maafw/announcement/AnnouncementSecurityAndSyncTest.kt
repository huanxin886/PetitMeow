package com.aliothmoon.maafw.announcement

import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.ui.components.NoticeBlock
import com.aliothmoon.maafw.ui.components.parseNoticeMarkdownBlocks
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpExchange
import com.sun.net.httpserver.HttpServer
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import okhttp3.OkHttpClient
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.net.InetAddress
import java.net.InetSocketAddress
import java.nio.charset.StandardCharsets
import java.time.Instant
import java.util.Locale
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.TimeUnit

class AnnouncementSecurityAndSyncTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private val json = Json { encodeDefaults = true }

    private lateinit var server: HttpServer
    private lateinit var baseUrl: String
    private lateinit var httpHelper: HttpClientHelper
    private lateinit var settings: FakeAppSettingsGateway
    private lateinit var store: AnnouncementStore

    private val requestLog = CopyOnWriteArrayList<RecordedRequest>()
    @Volatile
    private var serverHandler: (HttpExchange) -> Unit = { ex -> sendJson(ex, 404, """{"ok":false}""") }

    private data class RecordedRequest(
        val path: String,
        val query: String?,
        val ifNoneMatch: String?,
    )

    @Before
    fun setUp() {
        requestLog.clear()
        server = HttpServer.create(InetSocketAddress(InetAddress.getByName("127.0.0.1"), 0), 0)
        server.createContext("/") { exchange ->
            requestLog += RecordedRequest(
                path = exchange.requestURI.path,
                query = exchange.requestURI.query,
                ifNoneMatch = exchange.requestHeaders.getFirst("If-None-Match"),
            )
            serverHandler(exchange)
        }
        server.start()
        baseUrl = "http://127.0.0.1:${server.address.port}"
        val client = OkHttpClient.Builder()
            .connectTimeout(5, TimeUnit.SECONDS)
            .readTimeout(5, TimeUnit.SECONDS)
            .build()
        httpHelper = HttpClientHelper(client)
        settings = FakeAppSettingsGateway()
        store = AnnouncementStore(tempFolder.newFolder("announcements_sec"), Dispatchers.IO)
    }

    @After
    fun tearDown() {
        server.stop(0)
    }

    private fun createRepo(
        versionProvider: () -> String = { "0.3.11" },
        clockMillis: () -> Long = { Instant.parse("2026-12-23T12:00:00Z").toEpochMilli() },
    ): AnnouncementRepository = AnnouncementRepository(
        store = store,
        httpClientHelper = httpHelper,
        appSettings = settings,
        baseUrl = baseUrl,
        enforceProductionHost = false,
        currentVersionProvider = versionProvider,
        localeProvider = { Locale.SIMPLIFIED_CHINESE },
        clockMillis = clockMillis,
        ioDispatcher = Dispatchers.IO,
    )

    @Test
    fun `partial batch missingIds does not advance etag and next sync retries missed id`() = runBlocking {
        var now = Instant.parse("2026-12-23T12:00:00Z").toEpochMilli()
        val idxOk = sampleIndexItem(id = "item_ok", revision = 1, contentVersion = 1)
        val idxMiss = sampleIndexItem(id = "item_miss", revision = 1, contentVersion = 1)
        val detOk = sampleDetail(id = "item_ok", title = "Fetched OK")
        val detMiss = sampleDetail(id = "item_miss", title = "Recovered On Retry")
        var batchAttempt = 0

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    ex.responseHeaders.add("ETag", "\"etag-v2\"")
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(
                            AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idxOk, idxMiss)),
                        ),
                    )
                }
                AnnouncementRepository.BATCH_PATH -> {
                    batchAttempt++
                    if (batchAttempt == 1) {
                        sendJson(
                            ex,
                            200,
                            json.encodeToString(
                                AnnouncementBatchResponse(
                                    ok = true,
                                    schemaVersion = 1,
                                    items = listOf(detOk),
                                    missingIds = listOf("item_miss"),
                                ),
                            ),
                        )
                    } else {
                        sendJson(
                            ex,
                            200,
                            json.encodeToString(
                                AnnouncementBatchResponse(
                                    ok = true,
                                    schemaVersion = 1,
                                    items = listOf(detMiss),
                                ),
                            ),
                        )
                    }
                }
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo(clockMillis = { now })
        repo.refreshNow()

        val afterPartial = repo.uiState.value
        assertEquals(listOf("item_ok"), afterPartial.items.map { it.id })
        assertNull("ETag must NOT advance when any delta ID was missing", afterPartial.etag)
        assertEquals(now, afterPartial.lastSyncEpochMs)

        // Second sync sends no advanced ETag, retries only item_miss, then advances ETag
        now += TimeUnit.MINUTES.toMillis(1)
        repo.refreshNow()

        val indexCalls = requestLog.filter { it.path == AnnouncementRepository.INDEX_PATH }
        assertEquals(2, indexCalls.size)
        assertNull("Second index request must not send unverified etag-v2", indexCalls[1].ifNoneMatch)

        val batchCalls = requestLog.filter { it.path == AnnouncementRepository.BATCH_PATH }
        assertEquals("ids=item_miss", batchCalls[1].query)

        val afterRecovery = repo.uiState.value
        assertEquals(setOf("item_ok", "item_miss"), afterRecovery.items.map { it.id }.toSet())
        assertEquals("\"etag-v2\"", afterRecovery.etag)
    }

    @Test
    fun `304 Not Modified self-heals newly eligible startsAt and upgraded minVersion details`() = runBlocking {
        var now = Instant.parse("2026-12-23T12:00:00Z").toEpochMilli()
        var version = "0.3.10"

        val idxNow = sampleIndexItem(id = "notice_now")
        val idxFuture = sampleIndexItem(id = "notice_future", startsAt = "2026-12-23T14:00:00Z")
        val idxUpgrade = sampleIndexItem(id = "notice_v11", minVersion = "0.3.11")

        val detailsById = mapOf(
            "notice_now" to sampleDetail(id = "notice_now", title = "Active Now"),
            "notice_future" to sampleDetail(id = "notice_future", title = "Unlocked By Time"),
            "notice_v11" to sampleDetail(id = "notice_v11", title = "Unlocked By Version"),
        )

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    if (ex.requestHeaders.getFirst("If-None-Match") == "\"etag-stable\"") {
                        ex.sendResponseHeaders(304, -1)
                        ex.close()
                    } else {
                        ex.responseHeaders.add("ETag", "\"etag-stable\"")
                        sendJson(
                            ex,
                            200,
                            json.encodeToString(
                                AnnouncementIndexResponse(
                                    ok = true,
                                    schemaVersion = 1,
                                    items = listOf(idxNow, idxFuture, idxUpgrade),
                                ),
                            ),
                        )
                    }
                }
                AnnouncementRepository.BATCH_PATH -> {
                    val requestedIds = (ex.requestURI.query ?: "")
                        .substringAfter("ids=", "")
                        .split(',')
                        .filter(String::isNotBlank)
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(
                            AnnouncementBatchResponse(
                                ok = true,
                                schemaVersion = 1,
                                items = requestedIds.mapNotNull { detailsById[it] },
                            ),
                        ),
                    )
                }
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo(versionProvider = { version }, clockMillis = { now })
        repo.refreshNow()
        assertEquals(listOf("notice_now"), repo.uiState.value.items.map { it.id })
        assertEquals("\"etag-stable\"", repo.uiState.value.etag)

        // Advance time past startsAt AND upgrade version to 0.3.11 while server keeps returning 304
        now = Instant.parse("2026-12-23T15:00:00Z").toEpochMilli()
        version = "0.3.11"
        repo.syncOnStartupIfEnabled()

        val healed = repo.uiState.value
        assertEquals(AnnouncementSyncStatus.IDLE, healed.syncStatus)
        assertEquals(setOf("notice_now", "notice_future", "notice_v11"), healed.items.map { it.id }.toSet())

        val batchCalls = requestLog.filter { it.path == AnnouncementRepository.BATCH_PATH }
        assertEquals(2, batchCalls.size)
        assertEquals("ids=notice_future,notice_v11", batchCalls[1].query)
    }

    @Test
    fun `batch exceeding 256 KiB falls back to per-id fetches while single oversized detail is still rejected`() = runBlocking {
        val idxA = sampleIndexItem(id = "big_a")
        val idxB = sampleIndexItem(id = "big_b")
        val mediumBody = "M".repeat(150 * 1024)
        val detA = sampleDetail(id = "big_a", title = "Large A", bodyMarkdown = mediumBody)
        val detB = sampleDetail(id = "big_b", title = "Large B", bodyMarkdown = mediumBody)

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    ex.responseHeaders.add("ETag", "\"etag-big\"")
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idxA, idxB))),
                    )
                }
                AnnouncementRepository.BATCH_PATH -> {
                    // Combined payload > 300 KiB > 256 KiB cap
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(detA, detB))),
                    )
                }
                "${AnnouncementRepository.SINGLE_PATH_PREFIX}big_a" -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementSingleResponse(ok = true, schemaVersion = 1, item = detA)),
                )
                "${AnnouncementRepository.SINGLE_PATH_PREFIX}big_b" -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementSingleResponse(ok = true, schemaVersion = 1, item = detB)),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo()
        repo.refreshNow()

        val afterFallback = repo.uiState.value
        assertEquals(AnnouncementSyncStatus.IDLE, afterFallback.syncStatus)
        assertEquals(setOf("big_a", "big_b"), afterFallback.items.map { it.id }.toSet())
        assertEquals("\"etag-big\"", afterFallback.etag)
        assertTrue(requestLog.any { it.path == "${AnnouncementRepository.SINGLE_PATH_PREFIX}big_a" })
        assertTrue(requestLog.any { it.path == "${AnnouncementRepository.SINGLE_PATH_PREFIX}big_b" })

        // Now serve a single item exceeding 256 KiB -> must still reject with RESPONSE_TOO_LARGE and keep old ETag
        val idxHuge = sampleIndexItem(id = "huge_one")
        val detHuge = sampleDetail(
            id = "huge_one",
            title = "Too Huge",
            bodyMarkdown = "H".repeat(AnnouncementRepository.MAX_RESPONSE_BYTES + 2048),
        )
        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    ex.responseHeaders.add("ETag", "\"etag-huge\"")
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(
                            AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idxA, idxHuge)),
                        ),
                    )
                }
                AnnouncementRepository.BATCH_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(detHuge))),
                )
                "${AnnouncementRepository.SINGLE_PATH_PREFIX}huge_one" -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementSingleResponse(ok = true, schemaVersion = 1, item = detHuge)),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        repo.refreshNow()
        val afterHuge = repo.uiState.value
        assertEquals(AnnouncementSyncStatus.OFFLINE_FALLBACK, afterHuge.syncStatus)
        assertEquals(AnnouncementSyncError.RESPONSE_TOO_LARGE, afterHuge.lastError)
        assertEquals("\"etag-big\"", afterHuge.etag)
        assertEquals(listOf("big_a"), afterHuge.items.map { it.id })
    }

    @Test
    fun `remote announcement markdown parser disables RichFallback for raw html and file image payloads`() {
        val htmlWithLink = "<b>Important</b> [click here](https://evil.example/phish)"
        val fileImage = "![secret](file:///etc/hosts)"

        val remoteHtmlBlocks = parseNoticeMarkdownBlocks(htmlWithLink, allowRichFallback = false)
        assertTrue(remoteHtmlBlocks.isNotEmpty())
        assertTrue(
            "Remote HTML markdown must stay on safe Paragraph path (never RichFallback/HtmlPlugin)",
            remoteHtmlBlocks.none { it is NoticeBlock.RichFallback },
        )
        assertEquals(listOf(NoticeBlock.Paragraph(htmlWithLink)), remoteHtmlBlocks)

        val remoteImageBlocks = parseNoticeMarkdownBlocks(fileImage, allowRichFallback = false)
        assertTrue(remoteImageBlocks.isNotEmpty())
        assertTrue(
            "Remote image markdown must never route to Markwon FileSchemeHandler",
            remoteImageBlocks.none { it is NoticeBlock.RichFallback },
        )
        assertEquals(listOf(NoticeBlock.Paragraph(fileImage)), remoteImageBlocks)

        // Built-in local notices keep default RichFallback behavior intact
        val localBlocks = parseNoticeMarkdownBlocks(htmlWithLink)
        assertTrue(localBlocks.any { it is NoticeBlock.RichFallback })
    }

    @Test
    fun `backslash urls are rejected across validation, canonicalization, and trust checks`() {
        val trickyUrls = listOf(
            "https://petitmeow.cn\\@evil.com/path",
            "https://github.com/huanxin886/PetitMeow\\..\\other",
            "https://example.com\\foo",
        )
        for (url in trickyUrls) {
            assertFalse("isValidHttpsUrl must reject $url", AnnouncementRules.isValidHttpsUrl(url))
            assertFalse("isTrustedActionDomain must reject $url", AnnouncementRules.isTrustedActionDomain(url))
            assertNull("canonicalizeHttpsUrl must reject $url", AnnouncementRules.canonicalizeHttpsUrl(url))
        }
        assertEquals(
            "https://petitmeow.cn/guide",
            AnnouncementRules.canonicalizeHttpsUrl("  https://PETITMEOW.CN/guide  "),
        )
    }

    private fun sampleIndexItem(
        id: String,
        revision: Int = 1,
        contentVersion: Int = 1,
        startsAt: String? = null,
        expiresAt: String? = null,
        minVersion: String? = null,
    ) = AnnouncementIndexItem(
        id = id,
        revision = revision,
        contentVersion = contentVersion,
        publishedAt = "2026-12-23T10:00:00Z",
        startsAt = startsAt,
        expiresAt = expiresAt,
        minVersion = minVersion,
    )

    private fun sampleDetail(
        id: String,
        revision: Int = 1,
        contentVersion: Int = 1,
        title: String = "Title $id",
        bodyMarkdown: String = "Body $id",
    ) = AnnouncementDetail(
        id = id,
        revision = revision,
        contentVersion = contentVersion,
        publishedAt = "2026-12-23T10:00:00Z",
        title = title,
        summary = "Summary $id",
        bodyMarkdown = bodyMarkdown,
    )

    private fun sendJson(exchange: HttpExchange, code: Int, body: String) {
        val bytes = body.toByteArray(StandardCharsets.UTF_8)
        exchange.responseHeaders.add("Content-Type", "application/json; charset=utf-8")
        exchange.sendResponseHeaders(code, bytes.size.toLong())
        exchange.responseBody.use { it.write(bytes) }
        exchange.close()
    }
}
