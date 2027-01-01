package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.GameServerPackageResolver
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.jsonObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class GametaAdapterTest {

    @After
    fun tearDown() {
        MaaDispatchers.resetForTest()
    }

    @Test
    fun `source maps game packages and distinct server timezones for all 4 Gameta regions`() {
        assertEquals(
            AggregatorSource.CN,
            AggregatorSource.fromGamePackage(GameServerPackageResolver.OFFICIAL_GAME_PACKAGE),
        )
        assertEquals(
            AggregatorSource.CN,
            AggregatorSource.fromGamePackage(GameServerPackageResolver.BILIBILI_GAME_PACKAGE),
        )
        assertEquals(
            AggregatorSource.GAMETA_ASIA,
            AggregatorSource.fromGamePackage(GameServerPackageResolver.GLOBAL_GAME_PACKAGE),
        )
        assertEquals(
            AggregatorSource.GAMETA_US,
            AggregatorSource.fromGamePackage(
                GameServerPackageResolver.GLOBAL_GAME_PACKAGE,
                preferredGlobalSource = AggregatorSource.GAMETA_US,
            ),
        )
        assertFalse(AggregatorSource.GAMETA_EU.isWritable)
        assertTrue(AggregatorSource.CN.isWritable)
        assertFalse(AggregatorSource.GAMETA_CHT.supportsChannel(AggregatorChannel.FEATURED_FLOWER))

        // 2026-01-01T10:00:00Z: CN/ASIA/CHT=18:00 (#12), EU=11:00 (prev day #20), US=05:00 (prev day #20)
        val ts = 1_767_261_600_000L
        assertEquals("2026-01-01#12", AggregatorChannel.VEGETABLE_PRICE.windowKey(ts, AggregatorSource.GAMETA_ASIA))
        assertEquals("2025-12-31#20", AggregatorChannel.VEGETABLE_PRICE.windowKey(ts, AggregatorSource.GAMETA_EU))
        assertEquals("2025-12-31#20", AggregatorChannel.VEGETABLE_PRICE.windowKey(ts, AggregatorSource.GAMETA_US))
    }

    @Test
    fun `extractMarketRows filters inactive planets sorts by best coin and computes premium`() {
        val raw = AppJson.Lenient.parseToJsonElement(
            """
            {
              "planets": [
                {
                  "id": "p1", "code": "AS12CD34", "planet": "StarA", "current": true,
                  "greenmarket": { "open": true, "crops": [{"item_id": 10, "coin": 44, "pct": 183}] }
                },
                {
                  "id": "p2", "code": "AS99ZZ88", "planet": "StarB", "current": true,
                  "greenmarket": { "open": true, "crops": [{"item_id": 10, "coin": 48, "pct": 200}, {"item_id": 11, "coin": 22}] }
                },
                {
                  "id": "p3", "code": "CLOSED01", "planet": "ClosedStar", "current": true,
                  "greenmarket": { "open": false, "crops": [{"item_id": 10, "coin": 48}] }
                },
                {
                  "id": "p4", "code": "OLD00001", "planet": "OldStar", "current": false,
                  "greenmarket": { "open": true, "crops": [{"item_id": 10, "coin": 48}] }
                }
              ]
            }
            """.trimIndent(),
        ).jsonObject

        val names = mapOf(10L to "番茄", 11L to "小麦")
        val (crops, rows) = GametaAdapter.extractMarketRows(raw, itemNames = names)
        assertEquals(listOf("小麦", "番茄"), crops)
        assertEquals(2, rows.size)
        assertEquals("gm-p2", rows[0].id)
        assertEquals(48.0, rows[0].price!!, 0.001)
        assertEquals(2.0, rows[0].primaryCropPrice!!.premiumMultiplier, 0.001)

        val (_, filteredAsc) = GametaAdapter.extractMarketRows(raw, cropFilter = "番茄", sortAsc = true, itemNames = names)
        assertEquals(listOf("gm-p1", "gm-p2"), filteredAsc.map { it.id })
    }

    @Test
    fun `extractConsignmentRows and extractWantedRows normalize listings and deduplicate IDs`() {
        val names = mapOf(100L to "凉草地毯", 200L to "木椅")
        val listingsJson = AppJson.Lenient.parseToJsonElement(
            """
            {
              "listings": [
                { "id": "l1", "slot": 1, "item": 100, "n": 2, "price": 500, "code": "EU12AB34", "name": "Alice", "sold": false },
                { "id": "l1", "slot": 1, "item": 100, "n": 1, "price": 450, "code": "EU12AB34", "name": "Alice" },
                { "id": "l2", "slot": 2, "item": 200, "n": 1, "price": 300, "code": "EU99ZZ11", "sold": true }
              ]
            }
            """.trimIndent(),
        ).jsonObject

        val consignment = GametaAdapter.extractConsignmentRows(listingsJson, itemNames = names)
        assertEquals(2, consignment.size)
        assertEquals("rack-l1-s1", consignment[0].id)
        assertEquals("rack-l1-s1-2", consignment[1].id)
        assertEquals("凉草地毯", consignment[0].itemName)

        val requestsJson = AppJson.Lenient.parseToJsonElement(
            """
            {
              "requests": [
                {
                  "id": "r1",
                  "uid": "700012345",
                  "name": "Bob",
                  "want": [[100, 3], [200, 1]],
                  "give": { "kind": "dough", "n": 1500 },
                  "at": "2026-01-01T10:00:00Z"
                }
              ]
            }
            """.trimIndent(),
        ).jsonObject

        val wanted = GametaAdapter.extractWantedRows(requestsJson, itemNames = names)
        assertEquals(1, wanted.size)
        assertEquals("req-r1", wanted[0].id)
        assertEquals("凉草地毯", wanted[0].itemName)
        assertEquals(3, wanted[0].itemCount)
        assertEquals(1500.0, wanted[0].price!!, 0.001)
        assertTrue(wanted[0].notes.contains("木椅 x1"))
    }

    @Test
    fun `client fetches Gameta shop catalog and drills down into sellers`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val nowMs = 1_767_261_600_000L
        val requests = AtomicInteger(0)
        val transport = AggregatorHttpTransport { req ->
            requests.incrementAndGet()
            when {
                req.url.contains("/planets/glenn?server=asia") -> AggregatorHttpResponse(
                    200,
                    """{"items":[{"id":501,"price":800,"n":5},{"id":502,"price":1200,"n":2}]}""".toByteArray(),
                )
                req.url.contains("/planets/glenn/item?server=asia&id=502") -> AggregatorHttpResponse(
                    200,
                    """{"sellers":[{"id":"s1","code":"AS11AA22","price":1200},{"id":"s2","code":"AS33BB44","price":1200}]}""".toByteArray(),
                )
                else -> AggregatorHttpResponse(404)
            }
        }
        val client = AggregatorClient(
            transport = transport,
            clock = { nowMs },
            gametaItemNames = mapOf(501L to "木桌", 502L to "星光灯"),
        )

        val catalogFeed = client.fetchFeed(
            AggregatorFeedQuery(channel = AggregatorChannel.SHOP, source = AggregatorSource.GAMETA_ASIA),
        )
        assertTrue(catalogFeed.isSuccess)
        assertEquals(2, catalogFeed.items.size)
        // 按在售星球数升序排序，稀有物品 (n=2) 排前面
        assertEquals("星光灯", catalogFeed.items[0].itemName)
        assertTrue(catalogFeed.items[0].isGametaCatalogSummary)

        val sellerFeed = client.fetchFeed(
            AggregatorFeedQuery(
                channel = AggregatorChannel.SHOP,
                source = AggregatorSource.GAMETA_ASIA,
                search = "星光灯",
            ),
        )
        assertTrue(sellerFeed.isSuccess)
        assertEquals(2, sellerFeed.items.size)
        assertEquals("AS11AA22", sellerFeed.items[0].starCode)
        // 目录应命中原始缓存，仅额外发了 1 次单品卖家请求
        assertEquals(2, requests.get())
    }
}
