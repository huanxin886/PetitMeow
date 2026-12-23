package com.aliothmoon.maafw.announcement

import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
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
import org.junit.Assert.assertNotNull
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

class AnnouncementRepositoryTest {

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
                query = exchange.requestURI.rawQuery,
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
        store = AnnouncementStore(tempFolder.newFolder("announcements"), Dispatchers.IO)
    }

    @After
    fun tearDown() {
        server.stop(0)
    }

    private fun createRepo(
        version: String = "0.3.11",
        localeProvider: () -> Locale = { Locale.SIMPLIFIED_CHINESE },
        clockMillis: () -> Long = { Instant.parse("2026-12-23T12:00:00Z").toEpochMilli() },
        customBaseUrl: String = baseUrl,
        enforceProductionHost: Boolean = false,
    ): AnnouncementRepository = AnnouncementRepository(
        store = store,
        httpClientHelper = httpHelper,
        appSettings = settings,
        baseUrl = customBaseUrl,
        enforceProductionHost = enforceProductionHost,
        currentVersionProvider = { version },
        localeProvider = localeProvider,
        clockMillis = clockMillis,
        ioDispatcher = Dispatchers.IO,
    )

    @Test
    fun `two-stage sync fetches index then delta batch, and 304 preserves cache with zero batch calls`() = runBlocking {
        var currentNow = Instant.parse("2026-12-23T12:00:00Z").toEpochMilli()
        val idx1 = sampleIndexItem(id = "notice_01", revision = 1, contentVersion = 1, popupMode = "once")
        val det1 = sampleDetail(id = "notice_01", revision = 1, contentVersion = 1, popupMode = "once", title = "V1 Title")

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    if (ex.requestHeaders.getFirst("If-None-Match") == "\"etag-v1\"") {
                        ex.sendResponseHeaders(304, -1)
                        ex.close()
                    } else {
                        ex.responseHeaders.add("ETag", "\"etag-v1\"")
                        sendJson(
                            ex,
                            200,
                            json.encodeToString(
                                AnnouncementIndexResponse(
                                    ok = true,
                                    schemaVersion = 1,
                                    generatedAt = "2026-12-23T12:00:00Z",
                                    items = listOf(idx1),
                                ),
                            ),
                        )
                    }
                }
                AnnouncementRepository.BATCH_PATH -> {
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(
                            AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(det1)),
                        ),
                    )
                }
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo(clockMillis = { currentNow })
        repo.syncOnStartupIfEnabled()

        val first = repo.uiState.value
        assertTrue(first.loaded)
        assertEquals(AnnouncementSyncStatus.IDLE, first.syncStatus)
        assertEquals(1, first.items.size)
        assertEquals("V1 Title", first.items.single().title)
        assertEquals("\"etag-v1\"", first.etag)
        assertEquals(1, first.unreadCount)
        assertEquals("notice_01", first.activePopup?.id)
        assertEquals(0, first.otherUnreadCount)
        assertEquals(
            listOf(AnnouncementRepository.INDEX_PATH, AnnouncementRepository.BATCH_PATH),
            requestLog.map { it.path },
        )

        // Cooldown (< 15 min) skips network for auto-sync
        currentNow += TimeUnit.MINUTES.toMillis(5)
        repo.syncOnStartupIfEnabled()
        assertEquals(2, requestLog.size)

        // After 15 min cooldown, auto-sync sends If-None-Match and receives 304 (no batch call)
        currentNow += TimeUnit.MINUTES.toMillis(11)
        repo.syncOnStartupIfEnabled()
        assertEquals(3, requestLog.size)
        assertEquals("\"etag-v1\"", requestLog.last().ifNoneMatch)
        assertEquals(AnnouncementSyncStatus.IDLE, repo.uiState.value.syncStatus)
        assertEquals(1, repo.uiState.value.items.size)
        assertEquals(currentNow, repo.uiState.value.lastSyncEpochMs)
    }

    @Test
    fun `silent contentVersion edit updates body without flipping read or re-popping, whereas revision bump does`() = runBlocking {
        var currentNow = Instant.parse("2026-12-23T12:00:00Z").toEpochMilli()
        var activeIdx = sampleIndexItem(id = "notice_rev", revision = 1, contentVersion = 1, popupMode = "once")
        var activeDetail = sampleDetail(
            id = "notice_rev",
            revision = 1,
            contentVersion = 1,
            popupMode = "once",
            title = "Initial Title",
            bodyMarkdown = "Initial body",
        )
        var etag = "\"etag-1\""

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    ex.responseHeaders.add("ETag", etag)
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(activeIdx))),
                    )
                }
                AnnouncementRepository.BATCH_PATH -> {
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(activeDetail))),
                    )
                }
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo(clockMillis = { currentNow })
        repo.refreshNow()
        assertEquals("notice_rev", repo.uiState.value.activePopup?.id)
        assertEquals(1, repo.uiState.value.unreadCount)

        // Acknowledge popup: marks both popupAckRevisions and readRevisions
        repo.acknowledgePopup("notice_rev", revision = 1)
        assertNull(repo.uiState.value.activePopup)
        assertEquals(0, repo.uiState.value.unreadCount)
        assertTrue(repo.uiState.value.items.single().isRead)

        // Silent content edit: contentVersion 1 -> 2, revision stays 1
        etag = "\"etag-2\""
        activeIdx = activeIdx.copy(contentVersion = 2)
        activeDetail = activeDetail.copy(contentVersion = 2, title = "Fixed Typo Title", bodyMarkdown = "Updated body")
        currentNow += 1_000L
        repo.refreshNow()

        val afterSilent = repo.uiState.value
        assertEquals("Fixed Typo Title", afterSilent.items.single().title)
        assertEquals("Updated body", afterSilent.items.single().bodyMarkdown)
        assertTrue("Silent contentVersion bump must NOT mark read item unread", afterSilent.items.single().isRead)
        assertEquals(0, afterSilent.unreadCount)
        assertNull("Silent contentVersion bump must NOT re-trigger popup", afterSilent.activePopup)

        // Important revision bump: revision 1 -> 2, contentVersion 2 -> 3
        etag = "\"etag-3\""
        activeIdx = activeIdx.copy(revision = 2, contentVersion = 3)
        activeDetail = activeDetail.copy(revision = 2, contentVersion = 3, title = "Major Update V2")
        currentNow += 1_000L
        repo.refreshNow()

        val afterRevisionBump = repo.uiState.value
        assertEquals("Major Update V2", afterRevisionBump.items.single().title)
        assertFalse("Revision bump MUST flip item back to unread", afterRevisionBump.items.single().isRead)
        assertEquals(1, afterRevisionBump.unreadCount)
        // Same session already showed 1 popup -> no chain-popping within the same session
        assertNull("Session popup cap prevents chain-popping in same session", afterRevisionBump.activePopup)

        // Next cold session MUST re-pop for the bumped revision (popupAckRevision=1 < revision=2)
        val nextSessionRepo = createRepo(clockMillis = { currentNow })
        nextSessionRepo.ensureOfflineLoaded()
        assertEquals("notice_rev", nextSessionRepo.uiState.value.activePopup?.id)
    }

    @Test
    fun `batch 404 falls back cleanly to per-id endpoint`() = runBlocking {
        val idx1 = sampleIndexItem(id = "item_a", revision = 1, contentVersion = 1)
        val idx2 = sampleIndexItem(id = "item_b", revision = 1, contentVersion = 1)
        val det1 = sampleDetail(id = "item_a", title = "Alpha")
        val det2 = sampleDetail(id = "item_b", title = "Beta")

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idx1, idx2))),
                )
                AnnouncementRepository.BATCH_PATH -> sendJson(ex, 404, """{"ok":false}""")
                "${AnnouncementRepository.SINGLE_PATH_PREFIX}item_a" -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementSingleResponse(ok = true, schemaVersion = 1, item = det1)),
                )
                "${AnnouncementRepository.SINGLE_PATH_PREFIX}item_b" -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementSingleResponse(ok = true, schemaVersion = 1, item = det2)),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo()
        repo.refreshNow()

        assertEquals(AnnouncementSyncStatus.IDLE, repo.uiState.value.syncStatus)
        assertEquals(setOf("item_a", "item_b"), repo.uiState.value.items.map { it.id }.toSet())
        assertTrue(requestLog.any { it.path == "${AnnouncementRepository.SINGLE_PATH_PREFIX}item_a" })
        assertTrue(requestLog.any { it.path == "${AnnouncementRepository.SINGLE_PATH_PREFIX}item_b" })
    }

    @Test
    fun `client-side targeting filters minVersion, maxVersion, channel, and time window accurately`() {
        val now = Instant.parse("2026-12-23T12:00:00Z").toEpochMilli()

        // SemVer comparison checks including 4-part prerelease like 0.3.11-beta.1.86
        assertTrue(AnnouncementRules.compareSemVer("0.3.11", "0.3.11-beta.6")!! > 0)
        assertTrue(AnnouncementRules.compareSemVer("0.3.11-beta.6", "0.3.11-beta.1.86")!! > 0)
        assertTrue(AnnouncementRules.compareSemVer("0.3.11-beta.1.86", "0.3.11-beta.1")!! > 0)
        assertTrue(AnnouncementRules.compareSemVer("0.3.11-beta.10", "0.3.11-beta.2")!! > 0)
        assertEquals(0, AnnouncementRules.compareSemVer("v0.3.11+build99", "0.3.11"))

        val stableOnly = sampleIndexItem(id = "stable_only", targetChannel = "stable")
        val betaOnly = sampleIndexItem(id = "beta_only", targetChannel = "beta")
        val versionBounded = sampleIndexItem(id = "bounded_ver", minVersion = "0.3.10", maxVersion = "0.3.11")
        val futureItem = sampleIndexItem(id = "future_item", startsAt = "2026-12-24T00:00:00Z")
        val expiredItem = sampleIndexItem(id = "expired_item", expiresAt = "2026-12-23T12:00:00Z")
        val activeWindow = sampleIndexItem(
            id = "active_win",
            startsAt = "2026-12-23T12:00:00Z",
            expiresAt = "2026-12-24T00:00:00Z",
        )

        assertTrue(AnnouncementRules.matchesTargeting(stableOnly, "0.3.11", now))
        assertFalse(AnnouncementRules.matchesTargeting(stableOnly, "0.3.11-beta.6", now))
        assertTrue(AnnouncementRules.matchesTargeting(betaOnly, "0.3.11-beta.1.86", now))
        assertFalse(AnnouncementRules.matchesTargeting(betaOnly, "0.3.11", now))

        assertTrue(AnnouncementRules.matchesTargeting(versionBounded, "0.3.11", now))
        assertTrue(AnnouncementRules.matchesTargeting(versionBounded, "0.3.11-beta.6", now))
        assertFalse(AnnouncementRules.matchesTargeting(versionBounded, "0.3.9", now))
        assertFalse(AnnouncementRules.matchesTargeting(versionBounded, "0.3.12", now))

        assertFalse(AnnouncementRules.matchesTargeting(futureItem, "0.3.11", now))
        assertFalse(AnnouncementRules.matchesTargeting(expiredItem, "0.3.11", now))
        assertTrue(AnnouncementRules.matchesTargeting(activeWindow, "0.3.11", now))
    }

    @Test
    fun `priority sorting selects single highest-priority popup and computes otherUnreadCount`() = runBlocking {
        val items = listOf(
            sampleIndexItem(
                id = "info_recent",
                severity = "info",
                pinned = false,
                popupMode = "once",
                publishedAt = "2026-12-23T11:00:00Z",
            ),
            sampleIndexItem(
                id = "warn_pinned",
                severity = "warning",
                pinned = true,
                popupMode = "once",
                publishedAt = "2026-12-20T09:00:00Z",
            ),
            sampleIndexItem(
                id = "crit_pinned",
                severity = "critical",
                pinned = true,
                popupMode = "once",
                publishedAt = "2026-12-21T09:00:00Z",
            ),
            sampleIndexItem(
                id = "info_nopop",
                severity = "info",
                pinned = false,
                popupMode = "none",
                publishedAt = "2026-12-23T10:00:00Z",
            ),
        )
        val details = items.map { sampleDetail(id = it.id, severity = it.severity, pinned = it.pinned, popupMode = it.popupMode, publishedAt = it.publishedAt) }

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = items)),
                )
                AnnouncementRepository.BATCH_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = details)),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo()
        repo.refreshNow()

        val state = repo.uiState.value
        assertEquals(listOf("crit_pinned", "warn_pinned", "info_recent", "info_nopop"), state.items.map { it.id })
        assertEquals("crit_pinned", state.activePopup?.id)
        assertEquals(4, state.unreadCount)
        assertEquals(3, state.otherUnreadCount)

        // Acknowledging top popup caps auto-popups to 1 per session (NO chain-popping!),
        // while keeping remaining queued notices unread on Home red dot & Announcement Center
        repo.acknowledgePopup("crit_pinned", revision = 1)
        val afterFirstAck = repo.uiState.value
        assertNull("Must NOT chain-pop a 2nd popup in the same session", afterFirstAck.activePopup)
        assertEquals(3, afterFirstAck.unreadCount)
        assertEquals(3, afterFirstAck.otherUnreadCount)

        // Next session promotes the next highest-priority unacknowledged popup
        val nextSessionRepo = createRepo()
        nextSessionRepo.ensureOfflineLoaded()
        val nextSessionState = nextSessionRepo.uiState.value
        assertEquals("warn_pinned", nextSessionState.activePopup?.id)
        assertEquals(3, nextSessionState.unreadCount)
        assertEquals(2, nextSessionState.otherUnreadCount)

        // Mark all read clears remaining unread & popup
        nextSessionRepo.markAllRead()
        val afterAllRead = nextSessionRepo.uiState.value
        assertEquals(0, afterAllRead.unreadCount)
        assertEquals(0, afterAllRead.otherUnreadCount)
        assertNull(afterAllRead.activePopup)
    }

    @Test
    fun `autoFetchAnnouncements=false skips auto-sync while manual refreshNow still works`() = runBlocking {
        settings.setAutoFetchAnnouncements(false)
        val idx = sampleIndexItem(id = "manual_01")
        val det = sampleDetail(id = "manual_01", title = "Manual Synced")

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idx))),
                )
                AnnouncementRepository.BATCH_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(det))),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo()
        repo.syncOnStartupIfEnabled()
        assertTrue("Auto-sync must make zero HTTP requests when disabled", requestLog.isEmpty())
        assertTrue(repo.uiState.value.items.isEmpty())

        repo.refreshNow()
        assertEquals(2, requestLog.size)
        assertEquals("Manual Synced", repo.uiState.value.items.single().title)
    }

    @Test
    fun `offline fallback and oversize payload rejection preserve existing cached items`() = runBlocking {
        val idx = sampleIndexItem(id = "cached_01")
        val det = sampleDetail(id = "cached_01", title = "Cached Notice")

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idx))),
                )
                AnnouncementRepository.BATCH_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(det))),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo = createRepo()
        repo.refreshNow()
        assertEquals("Cached Notice", repo.uiState.value.items.single().title)

        // > 256 KiB payload is rejected cleanly without wiping cache
        val hugePayload = """{"ok":true,"schemaVersion":1,"generatedAt":"2026-12-23T12:00:00Z","padding":"${"X".repeat(AnnouncementRepository.MAX_RESPONSE_BYTES + 1024)}","items":[]}"""
        serverHandler = { ex -> sendJson(ex, 200, hugePayload) }
        repo.refreshNow()

        val afterOversize = repo.uiState.value
        assertEquals(AnnouncementSyncStatus.OFFLINE_FALLBACK, afterOversize.syncStatus)
        assertEquals(AnnouncementSyncError.RESPONSE_TOO_LARGE, afterOversize.lastError)
        assertEquals("Cached Notice", afterOversize.items.single().title)

        // HTTP 500 error also falls back to preserved cache
        serverHandler = { ex -> sendJson(ex, 500, """{"ok":false}""") }
        repo.refreshNow()
        val afterServerErr = repo.uiState.value
        assertEquals(AnnouncementSyncStatus.OFFLINE_FALLBACK, afterServerErr.syncStatus)
        assertEquals(AnnouncementSyncError.HTTP_ERROR, afterServerErr.lastError)
        assertEquals("Cached Notice", afterServerErr.items.single().title)

        // 302 cross-host redirect is rejected without following
        serverHandler = { ex ->
            ex.responseHeaders.add("Location", "https://evil.example/payload.json")
            ex.sendResponseHeaders(302, -1)
            ex.close()
        }
        repo.refreshNow()
        assertEquals(AnnouncementSyncStatus.OFFLINE_FALLBACK, repo.uiState.value.syncStatus)
        assertEquals(AnnouncementSyncError.HTTP_ERROR, repo.uiState.value.lastError)
        assertEquals("Cached Notice", repo.uiState.value.items.single().title)
    }

    @Test
    fun `production host enforcement rejects untrusted baseUrl`() = runBlocking {
        val repo = createRepo(customBaseUrl = "https://evil.example", enforceProductionHost = true)
        repo.refreshNow()

        assertEquals(AnnouncementSyncStatus.ERROR, repo.uiState.value.syncStatus)
        assertEquals(AnnouncementSyncError.UNTRUSTED_ENDPOINT, repo.uiState.value.lastError)
        assertTrue(requestLog.isEmpty())
    }

    @Test
    fun `https url validation and trusted action domain classification enforce strict security boundaries`() {
        // Non-HTTPS or malformed URLs are rejected
        assertFalse(AnnouncementRules.isValidHttpsUrl(null))
        assertFalse(AnnouncementRules.isValidHttpsUrl(""))
        assertFalse(AnnouncementRules.isValidHttpsUrl("http://petitmeow.cn/notice"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("javascript:alert(1)"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("intent://scan/#Intent;end"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("https://petitmeow.cn@evil.com/phish"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("https://petitmeow.cn\\@evil.com/path"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("https://petitmeow.cn\\path"))
        assertFalse(AnnouncementRules.isTrustedActionDomain("https://petitmeow.cn\\@evil.com/path"))
        assertNull(AnnouncementRules.canonicalizeHttpsUrl("https://petitmeow.cn\\@evil.com/path"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("https://localhost/admin"))
        assertFalse(AnnouncementRules.isValidHttpsUrl("https://petitmeow.cn/" + "a".repeat(512)))

        // Trusted domains
        assertTrue(AnnouncementRules.isTrustedActionDomain("https://petitmeow.cn/guide"))
        assertTrue(AnnouncementRules.isTrustedActionDomain("https://docs.petitmeow.cn/faq"))
        assertTrue(AnnouncementRules.isTrustedActionDomain("https://mirrorchyan.com/zh/projects"))
        assertTrue(AnnouncementRules.isTrustedActionDomain("https://dl.mirrorchyan.com/file"))
        assertTrue(AnnouncementRules.isTrustedActionDomain("https://github.com/huanxin886/PetitMeow"))
        assertTrue(AnnouncementRules.isTrustedActionDomain("https://github.com/huanxin886/PetitMeow/releases/tag/v0.3.11"))

        // Valid HTTPS but UNTRUSTED domains (must trigger confirmation dialog in UI)
        assertTrue(AnnouncementRules.isValidHttpsUrl("https://example.com/docs"))
        assertFalse(AnnouncementRules.isTrustedActionDomain("https://example.com/docs"))
        assertFalse(AnnouncementRules.isTrustedActionDomain("https://github.com/huanxin886/PetitMeow-fake/issues"))
        assertFalse(AnnouncementRules.isTrustedActionDomain("https://github.com/otheruser/PetitMeow"))
        assertFalse(AnnouncementRules.isTrustedActionDomain("https://evilpetitmeow.cn/fake"))
        assertEquals("example.com", AnnouncementRules.extractHttpsHost("https://EXAMPLE.COM/path"))
    }

    @Test
    fun `locale resolution supports zh-TW, en, zh-CN with per-field fallback`() {
        val i18n = mapOf(
            "en" to AnnouncementLocaleOverride(
                title = "English Title",
                summary = "  ",
                bodyMarkdown = "English body",
                actionLabel = null,
            ),
            "zh-TW" to AnnouncementLocaleOverride(
                title = "繁體標題",
                summary = "繁體摘要",
                bodyMarkdown = null,
                actionLabel = "前往查看",
            ),
        )

        val zhCn = AnnouncementLocalization.resolve(
            defaultTitle = "默认标题",
            defaultSummary = "默认摘要",
            defaultBodyMarkdown = "默认正文",
            defaultActionLabel = "查看详情",
            i18n = i18n,
            locale = Locale.SIMPLIFIED_CHINESE,
        )
        assertEquals("默认标题", zhCn.title)
        assertEquals("默认摘要", zhCn.summary)
        assertEquals("默认正文", zhCn.bodyMarkdown)
        assertEquals("查看详情", zhCn.actionLabel)

        val en = AnnouncementLocalization.resolve(
            defaultTitle = "默认标题",
            defaultSummary = "默认摘要",
            defaultBodyMarkdown = "默认正文",
            defaultActionLabel = "查看详情",
            i18n = i18n,
            locale = Locale.US,
        )
        assertEquals("English Title", en.title)
        assertEquals("默认摘要", en.summary)
        assertEquals("English body", en.bodyMarkdown)
        assertEquals("查看详情", en.actionLabel)

        val zhTw = AnnouncementLocalization.resolve(
            defaultTitle = "默认标题",
            defaultSummary = "默认摘要",
            defaultBodyMarkdown = "默认正文",
            defaultActionLabel = "查看详情",
            i18n = i18n,
            locale = Locale.forLanguageTag("zh-Hant-HK"),
        )
        assertEquals("繁體標題", zhTw.title)
        assertEquals("繁體摘要", zhTw.summary)
        assertEquals("默认正文", zhTw.bodyMarkdown)
        assertEquals("前往查看", zhTw.actionLabel)
    }

    @Test
    fun `persisted cache and read state survive cold restart into a new repository instance`() = runBlocking {
        val idx = sampleIndexItem(id = "persist_01", revision = 2, contentVersion = 2, popupMode = "once")
        val det = sampleDetail(id = "persist_01", revision = 2, contentVersion = 2, popupMode = "once", title = "Persisted")

        serverHandler = { ex ->
            when (ex.requestURI.path) {
                AnnouncementRepository.INDEX_PATH -> {
                    ex.responseHeaders.add("ETag", "\"etag-persist\"")
                    sendJson(
                        ex,
                        200,
                        json.encodeToString(AnnouncementIndexResponse(ok = true, schemaVersion = 1, items = listOf(idx))),
                    )
                }
                AnnouncementRepository.BATCH_PATH -> sendJson(
                    ex,
                    200,
                    json.encodeToString(AnnouncementBatchResponse(ok = true, schemaVersion = 1, items = listOf(det))),
                )
                else -> sendJson(ex, 404, """{"ok":false}""")
            }
        }

        val repo1 = createRepo()
        repo1.refreshNow()
        repo1.acknowledgePopup("persist_01", revision = 2)

        // New repository reading same disk directory offline
        val repo2 = createRepo()
        repo2.ensureOfflineLoaded()
        val restored = repo2.uiState.value
        assertTrue(restored.loaded)
        assertEquals("Persisted", restored.items.single().title)
        assertTrue(restored.items.single().isRead)
        assertEquals(0, restored.unreadCount)
        assertNull(restored.activePopup)
        assertNotNull(restored.lastSyncEpochMs)
        assertEquals("\"etag-persist\"", restored.etag)
    }

    private fun sampleIndexItem(
        id: String,
        revision: Int = 1,
        contentVersion: Int = 1,
        severity: String = "info",
        pinned: Boolean = false,
        popupMode: String = "none",
        publishedAt: String = "2026-12-23T10:00:00Z",
        startsAt: String? = null,
        expiresAt: String? = null,
        minVersion: String? = null,
        maxVersion: String? = null,
        targetChannel: String = "all",
    ) = AnnouncementIndexItem(
        id = id,
        revision = revision,
        contentVersion = contentVersion,
        severity = severity,
        pinned = pinned,
        popupMode = popupMode,
        publishedAt = publishedAt,
        startsAt = startsAt,
        expiresAt = expiresAt,
        minVersion = minVersion,
        maxVersion = maxVersion,
        targetChannel = targetChannel,
    )

    private fun sampleDetail(
        id: String,
        revision: Int = 1,
        contentVersion: Int = 1,
        severity: String = "info",
        pinned: Boolean = false,
        popupMode: String = "none",
        publishedAt: String = "2026-12-23T10:00:00Z",
        title: String = "Notice $id",
        summary: String? = "Summary $id",
        bodyMarkdown: String = "## Heading\nBody for $id",
        actionLabel: String? = null,
        actionUrl: String? = null,
        i18n: Map<String, AnnouncementLocaleOverride> = emptyMap(),
    ) = AnnouncementDetail(
        id = id,
        revision = revision,
        contentVersion = contentVersion,
        severity = severity,
        pinned = pinned,
        popupMode = popupMode,
        publishedAt = publishedAt,
        title = title,
        summary = summary,
        bodyMarkdown = bodyMarkdown,
        actionLabel = actionLabel,
        actionUrl = actionUrl,
        i18n = i18n,
    )

    private fun sendJson(exchange: HttpExchange, code: Int, body: String) {
        val bytes = body.toByteArray(StandardCharsets.UTF_8)
        exchange.responseHeaders.add("Content-Type", "application/json; charset=utf-8")
        exchange.sendResponseHeaders(code, bytes.size.toLong())
        exchange.responseBody.use { it.write(bytes) }
        exchange.close()
    }
}
