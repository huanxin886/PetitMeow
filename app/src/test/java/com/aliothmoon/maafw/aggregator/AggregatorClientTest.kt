package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.backup.NotificationBackupRedactor
import com.aliothmoon.maafw.util.ResponseTooLargeException
import java.io.File
import java.nio.file.Files
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.delay
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

class AggregatorClientTest {

    private lateinit var tempDir: File
    private var nowMs: Long = 1_767_254_400_000L // 2026-01-01T08:00:00Z (16:00 UTC+8)

    @Before
    fun setUp() {
        tempDir = Files.createTempDirectory("agg_client_test").toFile()
    }

    @After
    fun tearDown() {
        MaaDispatchers.resetForTest()
        tempDir.deleteRecursively()
    }

    @Test
    fun `single flight deduplicates concurrent requests and respects 8s cooldown`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val calls = AtomicInteger(0)
        val transport = AggregatorHttpTransport { req ->
            calls.incrementAndGet()
            delay(50)
            AggregatorHttpResponse(
                statusCode = 200,
                headers = mapOf("ETag" to "\"v1\""),
                bodyBytes = """
                    {
                      "success": true,
                      "data": {
                        "items": [
                          {
                            "id": "shop-1",
                            "item_name": "蓝色格纹裤",
                            "star_code": "AB12CD34",
                            "author_name": "Tester",
                            "price": 1200,
                            "ownerToken": "should-be-stripped",
                            "published_at": "2026-01-01 15:30:00"
                          }
                        ],
                        "pagination": { "page": 1, "limit": 24, "total": 1, "totalPages": 1 }
                      }
                    }
                """.trimIndent().toByteArray(Charsets.UTF_8),
            )
        }
        val client = AggregatorClient(transport = transport, cacheDir = tempDir, clock = { nowMs })
        val query = AggregatorFeedQuery(channel = AggregatorChannel.SHOP, source = AggregatorSource.CN)

        val results = listOf(
            async { client.fetchFeed(query) },
            async { client.fetchFeed(query) },
            async { client.fetchFeed(query) },
        ).awaitAll()

        assertEquals(1, calls.get())
        assertTrue(results.all { it.isSuccess && it.items.size == 1 && it.items[0].starCode == "AB12CD34" })

        // 8 秒冷却期内即便 forceRefresh=true 也不打上游
        nowMs += 4_000L
        val duringCooldown = client.fetchFeed(query.copy(forceRefresh = true))
        assertEquals(1, calls.get())
        assertTrue(duringCooldown.fromCache)
        assertTrue(duringCooldown.cooldownRemainingMs(nowMs) > 0L)

        // 过 8 秒冷却后强制刷新应再次访问上游
        nowMs += 5_000L
        val afterCooldown = client.fetchFeed(query.copy(forceRefresh = true))
        assertEquals(2, calls.get())
        assertEquals(AggregatorSyncSource.NETWORK_FRESH, afterCooldown.syncSource)
    }

    @Test
    fun `etag 304 renews cache and stale fallback serves cached data on 503`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        var step = 0
        var seenIfNoneMatch: String? = null
        val transport = AggregatorHttpTransport { req ->
            step += 1
            seenIfNoneMatch = req.headers["If-None-Match"]
            when (step) {
                1 -> AggregatorHttpResponse(
                    statusCode = 200,
                    headers = mapOf("ETag" to "\"etag-veg-1\""),
                    bodyBytes = """
                        {
                          "success": true,
                          "data": {
                            "tickets": [
                              {
                                "id": "veg-1",
                                "star_code": "XY98ZT12",
                                "related_name": "番茄",
                                "related_value": 46,
                                "published_at": "2026-01-01 15:00:00"
                              }
                            ],
                            "pagination": { "page": 1, "limit": 30, "total": 1, "totalPages": 1 }
                          }
                        }
                    """.trimIndent().toByteArray(Charsets.UTF_8),
                )
                2 -> AggregatorHttpResponse(statusCode = 304)
                else -> AggregatorHttpResponse(statusCode = 503, headers = mapOf("Retry-After" to "20"))
            }
        }
        val client = AggregatorClient(transport = transport, cacheDir = tempDir, clock = { nowMs })
        val query = AggregatorFeedQuery(channel = AggregatorChannel.VEGETABLE_PRICE)

        val first = client.fetchFeed(query)
        assertTrue(first.isSuccess)
        assertEquals(1, first.items.size)
        assertEquals("番茄", first.items[0].primaryCropPrice?.crop)
        assertEquals(46, first.items[0].primaryCropPrice?.priceInt)

        // 超过 90s TTL 后发送 If-None-Match 并命中 304
        nowMs += 95_000L
        val second = client.fetchFeed(query)
        assertEquals("\"etag-veg-1\"", seenIfNoneMatch)
        assertEquals(AggregatorSyncSource.NETWORK_304, second.syncSource)
        assertFalse(second.stale)
        assertEquals(1L, client.cacheStatus().totalNotModifiedHits)

        // 再次过期后上游返回 503，应降级返回 stale_fallback
        nowMs += 95_000L
        val degraded = client.fetchFeed(query)
        assertTrue(degraded.isSuccess)
        assertTrue(degraded.stale)
        assertEquals(AggregatorSyncSource.STALE_FALLBACK, degraded.syncSource)
        assertEquals(1, degraded.items.size)
    }

    @Test
    fun `response exceeding 16MB fails with RESPONSE_TOO_LARGE and disk snapshot strips tokens`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val oversizedClient = AggregatorClient(
            transport = AggregatorHttpTransport { throw ResponseTooLargeException(AggregatorClient.MAX_RESPONSE_BYTES) },
            clock = { nowMs },
        )
        val res = oversizedClient.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.CONSIGNMENT))
        assertFalse(res.isSuccess)
        assertEquals(AggregatorErrorCode.RESPONSE_TOO_LARGE, res.error?.code)

        // 验证磁盘快照落盘、敏感 token 被剥离且可被新客户端重载
        val diskClient = AggregatorClient(
            transport = AggregatorHttpTransport {
                AggregatorHttpResponse(
                    statusCode = 200,
                    bodyBytes = """
                        {
                          "success": true,
                          "data": {
                            "items": [
                              { "id": "fl-1", "flower": "月季", "star_code": "AA11BB22", "ownerToken": "secret_leak_test" }
                            ],
                            "pagination": { "page": 1, "limit": 30, "total": 1, "totalPages": 1 }
                          }
                        }
                    """.trimIndent().toByteArray(Charsets.UTF_8),
                )
            },
            cacheDir = tempDir,
            clock = { nowMs },
        )
        val first = diskClient.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.FEATURED_FLOWER))
        assertTrue(first.isSuccess)
        val snapshotFile = File(tempDir, AggregatorClient.SNAPSHOT_FILE_NAME)
        assertTrue(snapshotFile.isFile)
        val rawSnapshot = snapshotFile.readText(Charsets.UTF_8)
        assertFalse("Token must be stripped from disk snapshot", rawSnapshot.contains("secret_leak_test"))

        val reloadedClient = AggregatorClient(
            transport = AggregatorHttpTransport { error("Network should not be called when disk cache is fresh") },
            cacheDir = tempDir,
            clock = { nowMs + 10_000L },
        )
        val fromDisk = reloadedClient.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.FEATURED_FLOWER))
        assertTrue(fromDisk.isSuccess)
        assertEquals(AggregatorSyncSource.DISK_CACHE, fromDisk.syncSource)
        assertEquals(1, fromDisk.items.size)
        assertEquals("月季", fromDisk.items[0].flower)
    }

    @Test
    fun `all CN auxiliary endpoints and mutations invalidate cache and encrypt owner tokens`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val identityStore = AggregatorIdentityStore(rootDir = File(tempDir, "id_store"), clock = { nowMs })
        val clientToken = identityStore.getOrCreateClientToken()
        val seenRequests = ArrayList<Pair<String, String>>()

        val transport = AggregatorHttpTransport { req ->
            seenRequests.add(req.method to req.url)
            when {
                req.url.endsWith("/api/shop/shop/items/hot") -> AggregatorHttpResponse(
                    200,
                    """{"success":true,"data":{"searched":[{"keyword":"沙发","count":12}],"copied":[{"itemName":"沙发","starCode":"AA11BB22","count":5}]}}""".toByteArray(),
                )
                req.url.endsWith("/api/shop/item-catalog/search") -> AggregatorHttpResponse(
                    200,
                    """{"success":true,"data":{"items":[{"id":"101","itemName":"白色沙发","usageCount":9}]}}""".toByteArray(),
                )
                req.url.endsWith("/api/admin/vegetable-preset/public") -> AggregatorHttpResponse(
                    200,
                    """{"success":true,"data":{"crops":["小麦","番茄"],"locked":true}}""".toByteArray(),
                )
                req.url.endsWith("/api/tickets/vegetable-prices/export") -> AggregatorHttpResponse(
                    200,
                    """{"success":true,"data":{"text":"番茄 48碎钱 AB12CD34"}}""".toByteArray(),
                )
                req.url.endsWith("/api/shop/shop/items/batch") -> AggregatorHttpResponse(
                    200,
                    """{"success":true,"ownerToken":"own_tok_xyz","data":{"items":[{"id":"p-100"}]}}""".toByteArray(),
                )
                req.url.endsWith("/api/my-posts") -> AggregatorHttpResponse(
                    200,
                    """{"success":true,"data":{"items":[{"id":"p-100","type":"shop","item_name":"蓝色格纹裤","status":"active","star_code":"AB12CD34"}]}}""".toByteArray(),
                )
                req.url.endsWith("/api/shop/shop/items/p-100/close") -> AggregatorHttpResponse(
                    200,
                    """{"success":true}""".toByteArray(),
                )
                else -> AggregatorHttpResponse(200, """{"success":true,"data":{"items":[]}}""".toByteArray())
            }
        }
        val client = AggregatorClient(
            transport = transport,
            cacheDir = tempDir,
            clock = { nowMs },
            identityStore = identityStore,
        )

        val hot = client.fetchShopHot()
        assertEquals(1, hot.searched.size)
        assertEquals("沙发", hot.searched[0].keyword)

        val catalogHits = client.searchShopItemCatalog("沙发")
        assertEquals(1, catalogHits.size)
        assertEquals("白色沙发", catalogHits[0].itemName)

        val preset = client.fetchVegetablePreset()
        assertTrue(preset.locked)
        assertEquals(listOf("小麦", "番茄"), preset.crops)

        val export = client.fetchVegetableExport()
        assertTrue(export.text.contains("48"))

        val publishRes = client.publishShopItems(
            identity = AggregatorPublishIdentity(starCode = "ab12cd34", authorName = "Meow", authorUid = "123456789"),
            itemNames = listOf("蓝色格纹裤"),
            clientToken = clientToken,
        )
        assertTrue(publishRes.ok)
        assertEquals("own_tok_xyz", publishRes.ownerToken)
        assertEquals(listOf("p-100"), publishRes.createdIds)

        // 磁盘上的 tokens.json 必须加密且不含明文 clientToken 或 ownerToken
        val tokenFileRaw = File(File(tempDir, "id_store"), AggregatorIdentityStore.TOKENS_FILE).readText(Charsets.UTF_8)
        assertFalse(tokenFileRaw.contains(clientToken))
        assertFalse(tokenFileRaw.contains("own_tok_xyz"))
        assertTrue(tokenFileRaw.contains(DefaultAggregatorSecretCipher.SEALED_PREFIX))

        // my_posts 检索并下架后应清除本地 ownerToken
        val owned = identityStore.getAllOwnerTokens(nowMs)
        val myPosts = client.fetchMyPosts(owned).getOrThrow()
        assertEquals(1, myPosts.size)
        assertEquals("own_tok_xyz", myPosts[0].ownerToken)

        val delistRes = client.delistPost(AggregatorChannel.SHOP, "p-100", "own_tok_xyz")
        assertTrue(delistRes.ok)
        assertNull(identityStore.getOwnerToken(AggregatorChannel.SHOP, "p-100", nowMs))

        // 验证 NotificationBackupRedactor 彻底剥离聚合站发布凭据字段
        val sampleBackup = buildJsonObject {
            put("ownerToken", "own_tok_xyz")
            put("authorClientToken", clientToken)
            put("clientToken", clientToken)
            put("sealedClientToken", "enc:v1:abc")
            put("safeField", "keep-me")
        }
        val redacted = NotificationBackupRedactor.stripCredentialFields(sampleBackup).value as JsonObject
        assertEquals(1, redacted.size)
        assertEquals(JsonPrimitive("keep-me"), redacted["safeField"])
    }

    @Test
    fun `icon cache validates path and magic bytes and caches on disk`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val pngHeader = byteArrayOf(
            0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x01, 0x02,
        )
        val downloads = AtomicInteger(0)
        val cache = AggregatorIconCache(
            transport = AggregatorHttpTransport {
                downloads.incrementAndGet()
                AggregatorHttpResponse(statusCode = 200, bodyBytes = pngHeader)
            },
            iconPaths = mapOf(
                "番茄" to "a/ab/tomato_icon.png",
                "bad" to "../etc/passwd.png",
            ),
            cacheDir = tempDir,
        )

        assertNull(cache.resolveIconUrl("bad"))
        assertNotNull(cache.resolveIconUrl("番茄"))

        val first = cache.getIcon("番茄")
        assertNotNull(first)
        assertEquals("image/png", first?.mimeType)
        assertEquals(1, downloads.get())

        val second = cache.getIcon("番茄")
        assertEquals(first, second)
        assertEquals(1, downloads.get())
    }

    @Test
    fun `parseRetryAfterMs clamps integer overflow and RFC-1123 future dates to MAX_RETRY_AFTER_MS`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val client = AggregatorClient(
            transport = AggregatorHttpTransport {
                AggregatorHttpResponse(
                    statusCode = 429,
                    headers = mapOf("Retry-After" to Long.MAX_VALUE.toString()),
                )
            },
            clock = { nowMs },
        )

        assertEquals(0L, client.parseRetryAfterMs(null, nowMs))
        assertEquals(0L, client.parseRetryAfterMs("   ", nowMs))
        assertEquals(0L, client.parseRetryAfterMs("-15", nowMs))
        assertEquals(20_000L, client.parseRetryAfterMs("20", nowMs))
        assertEquals(AggregatorClient.MAX_RETRY_AFTER_MS, client.parseRetryAfterMs("3600", nowMs))
        assertEquals(
            AggregatorClient.MAX_RETRY_AFTER_MS,
            client.parseRetryAfterMs(Long.MAX_VALUE.toString(), nowMs),
        )
        // nowMs = 2026-01-01T08:00:00Z
        assertEquals(45_000L, client.parseRetryAfterMs("Thu, 01 Jan 2026 08:00:45 GMT", nowMs))
        assertEquals(0L, client.parseRetryAfterMs("Thu, 01 Jan 2026 07:59:00 GMT", nowMs))
        assertEquals(
            AggregatorClient.MAX_RETRY_AFTER_MS,
            client.parseRetryAfterMs("Fri, 01 Jan 2027 08:00:00 GMT", nowMs),
        )
        assertEquals(0L, client.parseRetryAfterMs("not-a-date", nowMs))

        val rateLimited = client.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.CONSIGNMENT))
        assertFalse(rateLimited.isSuccess)
        assertEquals(AggregatorErrorCode.RATE_LIMITED, rateLimited.error?.code)
        assertEquals(AggregatorClient.MAX_RETRY_AFTER_MS, rateLimited.error?.retryAfterMs)
    }

    @Test
    fun `snapshot persistence bounds entries by actual UTF-8 byte length for CJK payloads`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        // 单条响应约 300,000 个汉字（UTF-16 字符数约 300K，但 UTF-8 实际约 900KB）；
        // 写入 3 条不同缓存键时，若按 .length 会全部保留（~900K < 1536KB），按 UTF-8 字节数则最多保留 1 条（2 条约 1.8MB > 1536KB）。
        val cjkBlob = "汉".repeat(300_000)
        val client = AggregatorClient(
            transport = AggregatorHttpTransport { req ->
                val page = req.query["page"] ?: "1"
                val json = """{"success":true,"data":{"items":[{"id":"c-$page","item_name":"商品$page","notes":"$cjkBlob","star_code":"AB12CD34"}],"pagination":{"page":$page,"limit":24,"total":1,"totalPages":3}}}"""
                AggregatorHttpResponse(statusCode = 200, bodyBytes = json.toByteArray(Charsets.UTF_8))
            },
            cacheDir = tempDir,
            clock = { nowMs },
        )

        assertTrue(client.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.CONSIGNMENT, page = 1)).isSuccess)
        assertTrue(client.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.CONSIGNMENT, page = 2)).isSuccess)
        assertTrue(client.fetchFeed(AggregatorFeedQuery(channel = AggregatorChannel.CONSIGNMENT, page = 3)).isSuccess)

        assertEquals(1, client.cacheStatus().diskEntries)
        val snapshotFile = File(tempDir, AggregatorClient.SNAPSHOT_FILE_NAME)
        assertTrue(snapshotFile.isFile)
        assertTrue(
            "Snapshot file should stay bounded near SNAPSHOT_MAX_BYTES, actual=${snapshotFile.length()}",
            snapshotFile.length() <= AggregatorClient.SNAPSHOT_MAX_BYTES.toLong(),
        )
    }

    @Test
    fun `backup and data extraction rules exclude aggregator_identity directory`() {
        val backupRules = File("src/main/res/xml/backup_rules.xml")
        val extractionRules = File("src/main/res/xml/data_extraction_rules.xml")
        assertTrue(backupRules.isFile)
        assertTrue(extractionRules.isFile)

        val backupXml = backupRules.readText(Charsets.UTF_8)
        assertTrue(backupXml.contains("""<exclude domain="file" path="aggregator_identity/" />"""))

        val extractionXml = extractionRules.readText(Charsets.UTF_8)
        val cloudBlock = extractionXml.substringAfter("<cloud-backup>").substringBefore("</cloud-backup>")
        val transferBlock = extractionXml.substringAfter("<device-transfer>").substringBefore("</device-transfer>")
        assertTrue(cloudBlock.contains("""<exclude domain="file" path="aggregator_identity/" />"""))
        assertTrue(transferBlock.contains("""<exclude domain="file" path="aggregator_identity/" />"""))
    }
}
